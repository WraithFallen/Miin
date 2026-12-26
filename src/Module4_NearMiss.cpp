#include "PCH.h"
#include "Module4_NearMiss.h"

#include "DiagnosticCore.h"
#include "MiinIni.h"
#include "miin/format.hpp"

namespace miin {

namespace {
    // Default-OFF, opt-IN: a priority-1 VEH is the most invasive observer, so M4 ships
    // inert. `NearMissMonitor=1`/`true` in Miin.ini arms it. Shared reader.
    bool readM4Enabled() {
        return miin::ini::truthy(miin::ini::readFlat(), "nearmissmonitor");
    }

    const char* accessStr(std::uint32_t a) noexcept {
        switch (a) {
            case 0:  return "read";
            case 1:  return "write";
            case 8:  return "execute";
            default: return "?";
        }
    }
}

Module4_NearMiss& Module4_NearMiss::Get() noexcept {
    static Module4_NearMiss s_mod;
    return s_mod;
}

void Module4_NearMiss::sinkThunk(EXCEPTION_POINTERS* a_xp) noexcept {
    Get().recordFirstChanceAV(a_xp);
}

void Module4_NearMiss::onPostLoad() noexcept {
    m_enabled.store(readM4Enabled(), std::memory_order_relaxed);
    const bool on = m_enabled.load(std::memory_order_relaxed);
    logger::info("Miin M4: NearMiss enabled={} (enable via Data/SKSE/Plugins/Miin.ini NearMissMonitor=1)", on);
    if (on) {
        // Arm the Core's first-chance sink. The Core installs the VEH itself (installExceptionChain,
        // kPostLoad); we only supply the recorder, so a disabled M4 costs the VEH nothing.
        DiagnosticCore::Get().setFirstChanceSink(&Module4_NearMiss::sinkThunk);
    }
}

void Module4_NearMiss::recordFirstChanceAV(EXCEPTION_POINTERS* a_xp) noexcept {
    // Reentrancy guard: should this recorder ever fault, the resulting first-chance AV
    // would re-enter us through the same VEH — bail instead of recursing.
    static thread_local bool s_inHandler = false;
    if (s_inHandler || !a_xp || !a_xp->ExceptionRecord) {
        return;
    }
    s_inHandler = true;

    const EXCEPTION_RECORD* er = a_xp->ExceptionRecord;
    NearMiss m{};
    m.tick = ::GetTickCount64();
    m.threadId = ::GetCurrentThreadId();
    m.faultIp = reinterpret_cast<std::uint64_t>(er->ExceptionAddress);
    // AV records carry [0]=access kind (0 read / 1 write / 8 execute), [1]=inaccessible address.
    if (er->NumberParameters >= 2) {
        m.access = static_cast<std::uint32_t>(er->ExceptionInformation[0]);
        m.targetAddr = static_cast<std::uint64_t>(er->ExceptionInformation[1]);
    } else {
        m.access = 0xFFFFFFFFu;
        m.targetAddr = 0;
    }
    m_total.fetch_add(1, std::memory_order_relaxed);
    m_ring.push(m);  // allocation-free, lock-free

    s_inHandler = false;
}

void Module4_NearMiss::onCrash(EXCEPTION_POINTERS* a_xp) noexcept {
    if (!m_enabled.load(std::memory_order_relaxed)) {
        return;
    }
    auto& core = DiagnosticCore::Get();
    const std::uint64_t total = m_total.load(std::memory_order_relaxed);
    // The VEH sees this fatal AV first-chance too, so the newest near-miss is usually it — tag it
    // so it is not mistaken for an EARLIER swallowed AV.
    const auto* fatal = a_xp ? a_xp->ExceptionRecord : nullptr;
    const std::uint64_t fatalIp = fatal ? reinterpret_cast<std::uint64_t>(fatal->ExceptionAddress) : 0;
    const std::uint64_t fatalTarget = fatal && fatal->NumberParameters >= 2 ? fatal->ExceptionInformation[1] : 0;

    char hdr[96];
    Appender h(hdr, sizeof(hdr));
    h.str("--- Access errors seen this session: ");
    h.dec(total);
    h.str(" (the crash itself included; the newest 32 below) ---");
    h.finish();
    core.writeLine(hdr);
    if (total == 0) {
        core.writeLine("  (none)");
        return;
    }

    // The newest near-miss is typically THIS fatal AV (the VEH saw it first-chance before
    // the UEF fired) — expected, not a duplicate-bug. The interesting ones are the EARLIER
    // swallowed AVs on any thread.
    static NearMiss scratch[32];  // static: no heap in the handler
    const std::size_t n = m_ring.snapshot(scratch, 32);
    const auto exeBase = core.exeBase();  // cached; no loader lock on the fault path
    char line[160];
    std::size_t own = n;   // the newest entry of this thread, instruction and address: most likely the crash itself
    for (std::size_t i = n; i-- > 0 && own == n;) {
        if (fatalIp && scratch[i].faultIp == fatalIp && scratch[i].threadId == ::GetCurrentThreadId() && scratch[i].targetAddr == fatalTarget) {
            own = i;
        }
    }
    for (std::size_t i = 0; i < n; ++i) {
        const NearMiss& m = scratch[i];
        Appender a(line, sizeof(line));
        a.ch('[');
        a.dec(m.tick);
        a.str("] tid=");
        a.dec(m.threadId);
        a.str(" ip=");
        a.hex(m.faultIp, 16);
        if (core.inExeImage(m.faultIp)) {  // base AND size bounded
            a.str(" SkyrimSE.exe+");
            a.hex(m.faultIp - exeBase, 8);
        }
        a.ch(' ');
        a.str(accessStr(m.access));
        a.str(" addr=");
        a.hex(m.targetAddr, 16);
        if (i == own) {
            a.str("  <- probably the crash itself");
        }
        a.finish();
        core.writeLine(line);
    }
}

} // namespace miin
