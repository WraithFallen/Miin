#include "PCH.h"
#include "Module6_FrameProfiler.h"

#include "DiagnosticCore.h"
#include "MiinIni.h"
#include "miin/format.hpp"
#include "miin/limits.hpp"

#include <intrin.h>   // __rdtsc
#include <psapi.h>    // K32GetProcessMemoryInfo (kernel32 export, PSAPI_VERSION 2)

namespace miin {

namespace {
    using Update_t = void (*)(RE::Main*, float);
    Update_t g_origUpdate = nullptr;
    Module6_FrameProfiler* g_self = nullptr;  // cached for the hot-path thunk (avoids the Get() init guard)
    std::uint64_t g_qpcFreq = 0;
    std::uint64_t g_qpcBase = 0;
    // Cached at onDataLoaded so writePerfetto never calls log_directory() (heap) on the
    // watchdog — it shares M5's deadlock-freeze exposure.
    const wchar_t* g_framesPath = nullptr;   // any length; never freed
    const std::uint8_t* g_site = nullptr;     // the call Miin replaced, and what it wrote there
    std::uint8_t g_siteBytes[5]{};

    // QPC ticks -> microseconds, overflow-safe over long uptimes. The naive `ticks * 1e6`
    // overflows uint64 after ~6.7 days; MSVC has no __int128, so split
    // into whole-seconds + remainder — neither sub-product can overflow.
    inline std::uint64_t ticksToUs(std::uint64_t a_ticks, std::uint64_t a_freq) noexcept {
        return (a_ticks / a_freq) * 1000000ull + (a_ticks % a_freq) * 1000000ull / a_freq;
    }

    // Is `a` committed, executable memory? Used to tell a legitimately pre-hooked call site (target =
    // another plugin's trampoline/thunk, which is committed+executable -> safe to chain onto via
    // write_call) from a garbage target (a wrong offset on some other build -> skip). VirtualQuery is
    // fine here (onDataLoaded, not a crash handler).
    bool isExecAddr(std::uintptr_t a) noexcept {
        MEMORY_BASIC_INFORMATION mbi{};
        if (::VirtualQuery(reinterpret_cast<LPCVOID>(a), &mbi, sizeof(mbi)) != sizeof(mbi)) {
            return false;
        }
        if (mbi.State != MEM_COMMIT) {
            return false;
        }
        constexpr DWORD kExec = PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
        return (mbi.Protect & kExec) != 0;
    }

    // Per-frame thunk: time the original Main::Update (the whole simulation tick). Hot path —
    // a QPC pair + one ring push; no heap, no lock.
    // What the main thread was doing during the frame. Thread cycles (QueryThreadCycleTime, counted in
    // TSC reference cycles) over the TSC delta = the share of the frame it actually RAN; the rest it was blocked
    // (locks, waits, the GPU, the OS). Process I/O bytes and page faults over the same frame tell disk and paging
    // apart. All four are cheap kernel/user reads, no heap; only taken when HitchAttribution=1.
    void readAttrib(std::uint64_t& tsc, std::uint64_t& cyc, std::uint64_t& io, std::uint64_t& pf) noexcept {
        tsc = __rdtsc();
        ULONG64 c = 0;
        ::QueryThreadCycleTime(::GetCurrentThread(), &c);
        cyc = c;
        IO_COUNTERS ioc{};
        io = ::GetProcessIoCounters(::GetCurrentProcess(), &ioc)
                 ? ioc.ReadTransferCount + ioc.WriteTransferCount + ioc.OtherTransferCount : 0;
        PROCESS_MEMORY_COUNTERS pmc{};
        pf = ::K32GetProcessMemoryInfo(::GetCurrentProcess(), &pmc, sizeof(pmc)) ? pmc.PageFaultCount : 0;
    }

    void Update_thunk(RE::Main* a_main, float a_delta) {
        const bool attr = g_self && g_self->attribution();
        FrameAttrib fa;
        LARGE_INTEGER t0;
        ::QueryPerformanceCounter(&t0);
        if (attr) {   // inside the timed window, so the frame time includes the probes' own cost
            readAttrib(fa.tsc0, fa.cyc0, fa.io0, fa.pf0);
        }
        g_origUpdate(a_main, a_delta);
        if (attr) {
            readAttrib(fa.tsc1, fa.cyc1, fa.io1, fa.pf1);
        }
        LARGE_INTEGER t1;
        ::QueryPerformanceCounter(&t1);
        if (g_self) {
            g_self->record(static_cast<std::uint64_t>(t0.QuadPart), static_cast<std::uint64_t>(t1.QuadPart),
                           attr ? &fa : nullptr);
        }
    }

    bool readM6(std::uint64_t& a_hitchUs, std::uint32_t& a_traceMs) {
        // Shared flat-INI reader. The defaults stand here in full, so test_core can compare them with Miin.ini.
        const auto ini = miin::ini::readFlat();
        a_hitchUs = miin::ini::number(ini, "framehitchms", 50) * 1000ull;
        const unsigned long long sec = miin::ini::number(ini, "frametracesec", 0);
        a_traceMs = (sec > 4294967ull) ? 4294967000u                       // clamp: no u32 *1000 wrap
                                       : static_cast<std::uint32_t>(sec * 1000ull);  // 0 = off
        return miin::ini::flag(ini, "frameprofiler", true);
    }
}  // namespace

Module6_FrameProfiler& Module6_FrameProfiler::Get() noexcept {
    static Module6_FrameProfiler s_mod;
    return s_mod;
}

void Module6_FrameProfiler::onPostLoad() noexcept {
    std::uint64_t hitchUs = m_hitchUs.load(std::memory_order_relaxed);
    std::uint32_t traceMs = m_traceIntervalMs.load(std::memory_order_relaxed);
    const bool en = readM6(hitchUs, traceMs);
    m_enabled.store(en, std::memory_order_relaxed);
    m_attrib.store(en && miin::ini::truthy(miin::ini::readFlat(), "hitchattribution"), std::memory_order_relaxed);
    m_hitchUs.store(hitchUs, std::memory_order_relaxed);
    m_traceIntervalMs.store(traceMs, std::memory_order_relaxed);
    logger::info("Miin M6: FrameProfiler enabled={} hitch>={}ms trace-export={}s HitchAttribution={} (Miin.ini "
                 "FrameProfiler/FrameHitchMs/FrameTraceSec/HitchAttribution)", en, hitchUs / 1000, traceMs / 1000,
                 m_attrib.load(std::memory_order_relaxed));
}

bool Module6_FrameProfiler::installHook() noexcept {
    LARGE_INTEGER freq;
    ::QueryPerformanceFrequency(&freq);
    g_qpcFreq = static_cast<std::uint64_t>(freq.QuadPart);
    LARGE_INTEGER now;
    ::QueryPerformanceCounter(&now);
    g_qpcBase = static_cast<std::uint64_t>(now.QuadPart);
    g_self = this;

    // Hook the `call Main::Update` in the main loop. Ids and offsets are the ones hdtSMP64 (FSMP) publishes for its own
    // UpdateHook1: github.com/DaymareOn/hdtSMP64, src/Hooks.h, VariantID(35551, 36544) + VariantOffset(0x11F, 0x160),
    // and (35565, 36564) for Main::Update. Nothing is patched blind: the site must be a near call (E8, what
    // write_call<5> needs) whose target is Main::Update, or code another plugin already put there. Anything else, such
    // as another game version, skips the hook and says so in the log.
    // Asked first: on a version without these ids the lookup itself would end the game.
    const auto ver = REL::Module::get().version();
    if (!frameHookKnown(ver[0], ver[1], ver[2], ver[3])) {
        logger::warn("Miin M6: game version {} is not supported by the frame hook (1.5.97 and 1.6.1170 are). Hook SKIPPED, "
                     "so there is no frame timing or freeze log.", ver.string("."));
        return false;
    }
    std::uintptr_t addr = 0;
    std::uintptr_t updateAddr = 0;
    try {
        addr = REL::Relocation<std::uintptr_t>{ REL::RelocationID(35551, 36544),
                                                REL::Relocate(0x11F, 0x160) }.address();
        updateAddr = REL::Relocation<std::uintptr_t>{ REL::RelocationID(35565, 36564) }.address();
    } catch (...) {
        logger::error("Miin M6: AddrLib ID 35551/35565 not found -- hook NOT installed");
        return false;
    }

    const auto* site = reinterpret_cast<const std::uint8_t*>(addr);
    if (site[0] != 0xE8) {  // E8 = near call rel32, the only 5-byte direct call write_call<5> can patch
        logger::warn("Miin M6: site @ 0x{:X} is not a near call (op=0x{:02X}): this game version is not "
                     "supported. Hook SKIPPED, so there is no frame timing or freeze log.",
                     addr, site[0]);
        return false;
    }
    const auto rel = *reinterpret_cast<const std::int32_t*>(site + 1);
    const auto callTarget = addr + 5 + static_cast<std::uintptr_t>(static_cast<std::intptr_t>(rel));
    // The target is Main::Update itself, or another plugin's code if the call was already hooked (FSMP does that). Both
    // are fine: the displaced call still runs, so the other hook keeps working.
    const bool chained = (callTarget != updateAddr);
    if (chained && !isExecAddr(callTarget)) {
        logger::warn("Miin M6: call @ 0x{:X} targets 0x{:X} -- neither Main::Update (0x{:X}) nor "
                     "code: this game version is not supported. Hook SKIPPED, so there is no frame timing or freeze log.", addr, callTarget, updateAddr);
        return false;
    }

    try {
        SKSE::AllocTrampoline(14);
        auto& tr = SKSE::GetTrampoline();
        g_origUpdate = reinterpret_cast<Update_t>(tr.write_call<5>(addr, &Update_thunk));
    } catch (...) {
        logger::error("Miin M6: write_call FAILED -- profiler inert");
        return false;
    }
    g_site = reinterpret_cast<const std::uint8_t*>(addr);
    std::memcpy(g_siteBytes, g_site, sizeof(g_siteBytes));
    const bool ae = REL::Module::IsAE();
    if (chained) {
        logger::info("Miin M6: Main::Update call @ 0x{:X} was already changed by another plugin (target 0x{:X}; "
                     "FSMP does this) -- Miin calls it in turn.", addr, callTarget);
    }
    logger::info("Miin M6: Main::Update frame hook ARMED @ 0x{:X} (fn {} +0x{:X}){}", addr, ae ? 36544 : 35551,
                 ae ? 0x160 : 0x11F, chained ? " [chained]" : "");
    return true;
}

// FrameHitchMs only. FrameProfiler/HitchAttribution install hooks and FrameTraceSec decides whether
// the export runs at all, so those wait for the next launch.
void Module6_FrameProfiler::onConfigReload(const miin::ini::FlatMap& a_ini) {
    // exactly what a fresh launch gives for this file: the 50 ms default when the key is absent or
    // invalid (not the current value), and no cap onPostLoad does not have. Known: a crash summary after a live
    // change labels the lifetime hitch count with the CURRENT threshold.
    m_hitchUs.store(miin::ini::number(a_ini, "framehitchms", 50) * 1000ull, std::memory_order_relaxed);
    logger::info("Miin M6: reloaded FrameHitchMs={}", m_hitchUs.load(std::memory_order_relaxed) / 1000);
}

void Module6_FrameProfiler::onDataLoaded() noexcept {
    if (!m_enabled.load(std::memory_order_relaxed)) {
        return;  // turned off: install no hook
    }
    // Cache the trace path NOW (heap fine here) so writePerfetto stays heap-free.
    if (auto dir = SKSE::log::log_directory()) {
        const auto p = (*dir / "Miin_frames.json").wstring();
        g_framesPath = (new std::wstring(p))->c_str();
    }
    m_hooked.store(installHook(), std::memory_order_relaxed);
}

bool Module6_FrameProfiler::hookReplaced() const noexcept {
    return g_site && std::memcmp(g_site, g_siteBytes, sizeof(g_siteBytes)) != 0;
}

// Take-and-reset by exchange: a frame completing during the take lands in this window or the next, never in neither.
void Module6_FrameProfiler::takeWindowStats(WindowStats& a_out) noexcept {
    a_out.frames = m_wFrames.exchange(0, std::memory_order_relaxed);
    a_out.sumUs = m_wSumUs.exchange(0, std::memory_order_relaxed);
    a_out.maxUs = m_wMaxUs.exchange(0, std::memory_order_relaxed);
    a_out.hitches = m_wHitches.exchange(0, std::memory_order_relaxed);
    for (std::size_t i = 0; i < kHistBuckets; ++i) {
        a_out.hist[i] = m_wHist[i].exchange(0, std::memory_order_relaxed);
    }
}

std::uint64_t Module6_FrameProfiler::nowUs() const noexcept {
    LARGE_INTEGER now;
    ::QueryPerformanceCounter(&now);
    return g_qpcFreq ? ticksToUs(static_cast<std::uint64_t>(now.QuadPart) - g_qpcBase, g_qpcFreq) : 0;
}

void Module6_FrameProfiler::record(std::uint64_t a_qpc0, std::uint64_t a_qpc1, const FrameAttrib* a_attr) noexcept {
    if (!g_qpcFreq || a_qpc1 < a_qpc0) {
        return;
    }
    const std::uint64_t durUs = ticksToUs(a_qpc1 - a_qpc0, g_qpcFreq);
    const std::uint64_t tsUs = ticksToUs(a_qpc0 - g_qpcBase, g_qpcFreq);
    FrameRec r{tsUs, durUs};
    m_ring.push(r);
    if (m_mainTid.load(std::memory_order_relaxed) == 0) {   // the hooked frame runs on the main thread (TEB read)
        std::uint32_t zero = 0;                              // first writer wins, never overwritten
        m_mainTid.compare_exchange_strong(zero, ::GetCurrentThreadId(), std::memory_order_relaxed);
    }
    if (m_trackGaps.load(std::memory_order_relaxed)) {   // off unless StallWatch armed
        const std::uint64_t now = ::GetTickCount64();      // reads KUSER_SHARED_DATA: no syscall
        const std::uint64_t prev = m_lastFrameTick.exchange(now, std::memory_order_relaxed);
        if (prev && now > prev) {
            const std::uint64_t gap = now - prev;
            if (gap > m_maxGapMs.load(std::memory_order_relaxed)) {   // rare: single writer (the game thread)
                m_maxGapMs.store(gap, std::memory_order_relaxed);
            }
        }
    }
    m_frames.fetch_add(1, std::memory_order_relaxed);
    std::uint64_t cur = m_maxDurUs.load(std::memory_order_relaxed);
    while (durUs > cur && !m_maxDurUs.compare_exchange_weak(cur, durUs, std::memory_order_relaxed)) {
        // retry until we install the new max or someone beat us to a larger one
    }
    if (durUs >= m_hitchUs.load(std::memory_order_relaxed)) {
        m_hitches.fetch_add(1, std::memory_order_relaxed);
        if (a_attr && a_attr->tsc1 > a_attr->tsc0) {   // keep the attribution of every hitch (drained by M5)
            const std::uint64_t tsc = a_attr->tsc1 - a_attr->tsc0;
            const std::uint64_t cyc = a_attr->cyc1 > a_attr->cyc0 ? a_attr->cyc1 - a_attr->cyc0 : 0;
            std::uint64_t pm = (cyc >= tsc) ? 1000 : (cyc * 1000) / tsc;
            HitchRec h{tsUs, durUs, pm, a_attr->io1 > a_attr->io0 ? a_attr->io1 - a_attr->io0 : 0,
                       a_attr->pf1 > a_attr->pf0 ? a_attr->pf1 - a_attr->pf0 : 0};
            m_hitchRing.push(h);
            m_attribHitches.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (m_statsOn.load(std::memory_order_relaxed)) {   // counted at completion (single writer: the game thread)
        m_wFrames.fetch_add(1, std::memory_order_relaxed);
        m_wSumUs.fetch_add(durUs, std::memory_order_relaxed);
        if (durUs > m_wMaxUs.load(std::memory_order_relaxed)) {
            m_wMaxUs.store(durUs, std::memory_order_relaxed);
        }
        if (durUs >= m_hitchUs.load(std::memory_order_relaxed)) {
            m_wHitches.fetch_add(1, std::memory_order_relaxed);
        }
        const std::uint64_t b = durUs / 1000;
        m_wHist[b < kHistBuckets - 1 ? b : kHistBuckets - 1].fetch_add(1, std::memory_order_relaxed);
    }
}

void Module6_FrameProfiler::onCrash(EXCEPTION_POINTERS* /*a_xp*/) noexcept {
    if (!m_enabled.load(std::memory_order_relaxed) || !m_hooked.load(std::memory_order_relaxed)) {
        return;
    }
    auto& core = DiagnosticCore::Get();
    const std::uint64_t frames = m_frames.load(std::memory_order_relaxed);
    const std::uint64_t maxMs = m_maxDurUs.load(std::memory_order_relaxed) / 1000;
    const std::uint64_t hitches = m_hitches.load(std::memory_order_relaxed);
    const std::uint64_t thr = m_hitchUs.load(std::memory_order_relaxed);

    char hdr[128];
    Appender a(hdr, sizeof(hdr));
    a.str("--- Frames: ");
    a.dec(frames);
    a.str(" drawn, slowest ");
    a.dec(maxMs);
    a.str(" ms, ");
    a.dec(hitches);
    a.str(" slow (now: ");
    a.dec(thr / 1000);
    a.str(" ms or more) ---");
    a.finish();
    core.writeLine(hdr);

    static FrameRec scratch[256];  // static: no heap in the handler
    const std::size_t n = m_ring.snapshot(scratch, 256);
    int shown = 0;
    char line[96];
    for (std::size_t i = n; i-- > 0 && shown < 12;) {  // newest-first
        if (scratch[i].dur_us >= thr) {
            Appender l(line, sizeof(line));
            const std::uint64_t now = nowUs();
            l.str("  -");
            appendSeconds(l, now > scratch[i].ts_us ? (now - scratch[i].ts_us) / 1000 : 0);
            l.str("  a frame took ");
            l.dec(scratch[i].dur_us / 1000);
            l.str(" ms");
            l.finish();
            core.writeLine(line);
            ++shown;
        }
    }
    if (shown == 0) {
        core.writeLine("  (none of the last 256 frames was slow)");
    }
}

void Module6_FrameProfiler::writePerfetto(bool a_note) noexcept {
    // Raw Win32 + Appender only: this runs on M5's watchdog, which must be
    // able to export even while the game is frozen in a heap/CRT-lock deadlock. CreateFileW/
    // WriteFile are kernel calls (no CRT heap); the path was cached at onDataLoaded.
    // without the hook there are no frames, and an empty file would replace the last good one
    if (!m_enabled.load(std::memory_order_relaxed) || !m_hooked.load(std::memory_order_relaxed) || !g_framesPath) {
        return;
    }
    static FrameRec buf[4096];  // single-caller (M5 watchdog) -> static is safe
    const std::size_t n = m_ring.snapshot(buf, 4096);
    HANDLE h = ::CreateFileW(g_framesPath, GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                             CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return;
    }
    const auto put = [h](const char* s, std::size_t len) noexcept {
        DWORD w = 0;
        ::WriteFile(h, s, static_cast<DWORD>(len), &w, nullptr);
    };
    // Chrome/Perfetto trace-event format: one complete ("X") event per frame.
    put("{\"traceEvents\":[\n", 17);
    char line[112];
    for (std::size_t i = 0; i < n; ++i) {
        Appender a(line, sizeof(line));
        a.str("{\"name\":\"frame\",\"ph\":\"X\",\"pid\":1,\"tid\":1,\"ts\":");
        a.dec(buf[i].ts_us);
        a.str(",\"dur\":");
        a.dec(buf[i].dur_us);
        a.str(i + 1 < n ? "},\n" : "}\n");
        put(line, a.finish() < sizeof(line) ? a.len() : sizeof(line) - 1);
    }
    put("]}\n", 3);
    ::CloseHandle(h);
    // Best-effort note, AFTER the trace is on disk (spdlog allocates/locks).
    if (a_note) {
        logger::info("Miin M6: wrote Perfetto trace ({} frames) -> Miin_frames.json", n);
    }
}

} // namespace miin
