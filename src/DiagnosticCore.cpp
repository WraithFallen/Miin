#include "PCH.h"
#include "DiagnosticCore.h"
#include "miin/reachable.hpp"

#include <TlHelp32.h>
#include "miin/format.hpp"
#include "miin/keep_log.hpp"
#include "miin/limits.hpp"
#include "miin/module_info.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>

namespace miin {

namespace {
    // A report is 5 to 20 KB; the cap only keeps a strange file from slowing the launch.
    std::string readHead(const std::filesystem::path& a_path, bool& a_whole) {
        std::ifstream f(a_path, std::ios::binary);
        std::string s(256 * 1024, '\0');
        f.read(s.data(), static_cast<std::streamsize>(s.size()));
        s.resize(static_cast<std::size_t>(f.gcount()));
        a_whole = !s.empty() && f.eof();
        return s;
    }
}

DiagnosticCore& DiagnosticCore::Get() noexcept {
    static DiagnosticCore s_core;  // constructed on first use
    return s_core;
}

void DiagnosticCore::registerModule(IDiagnosticModule* a_mod) noexcept {
    if (a_mod && m_moduleCount < kMaxModules) {
        m_modules[m_moduleCount++] = a_mod;
    } else if (a_mod) {
        // a dropped module must never go unnoticed
        logger::error("Miin: module table full ({} slots) -- a module was NOT registered and will not run", kMaxModules);
    }
}

void DiagnosticCore::setFirstChanceSink(FirstChanceFn a_fn) noexcept {
    m_fcSink.store(a_fn, std::memory_order_release);
}

void DiagnosticCore::preOpenLog() noexcept {
    // Cache the exe base now (normal init) so handlers resolve exe-relative addresses without
    // GetModuleHandleW on the fault path.
    m_exeBase = reinterpret_cast<std::uint64_t>(::GetModuleHandleW(nullptr));
    // Cache SizeOfImage too, so handlers can UPPER-bound exe-relative labels.
    if (m_exeBase) {
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(m_exeBase);
        if (dos->e_magic == IMAGE_DOS_SIGNATURE) {
            const auto* nt =
                reinterpret_cast<const IMAGE_NT_HEADERS64*>(m_exeBase + static_cast<std::uint32_t>(dos->e_lfanew));
            if (nt->Signature == IMAGE_NT_SIGNATURE) {
                m_exeSize = nt->OptionalHeader.SizeOfImage;
            }
        }
    }
    // Open the crash log next to the SKSE logs, as a raw HANDLE we can WriteFile to
    // from the fault path (no buffered CRT, no allocation at crash time).
    auto dir = SKSE::log::log_directory();
    if (!dir) {
        return;
    }
    auto path = *dir / "Miin_crash.log";
    // A record of the previous launch is moved aside first (the newest are kept). If it cannot be moved, append to it.
    auto kept = KeepResult::kFailed;
    try {
        kept = keepPreviousLog(path, kKeepReports, &keptReport);
        for (const auto& old : keptLogs(path)) {
            bool whole = false;
            const auto reports = parseReports(readHead(old, whole));
            history.partial = history.partial || !whole;
            for (const auto& r : reports) {
                history.add(r);
                if (old == keptReport && !r.spot.empty()) {
                    logger::warn("Miin: the previous launch {} at {}{}", r.predicted ? "possibly crashed" : "crashed", r.spot, r.closing ? ", while closing" : "");
                }
            }
        }
        if (history.reports) {
            logger::info("Miin: {} kept crash reports, {} different places", history.reports, history.count);
        }
    } catch (...) {
    }
    if (kept == KeepResult::kKept) {
        logger::warn("Miin: the previous launch left a crash record; it is kept as Miin_crash-<date>-<time>.log");
    } else if (kept == KeepResult::kFailed) {
        logger::warn("Miin: could not move the previous crash record aside; this launch appends to Miin_crash.log");
    }
    const bool append = kept == KeepResult::kFailed;
    m_log = ::CreateFileW(path.wstring().c_str(), append ? FILE_APPEND_DATA : GENERIC_WRITE, FILE_SHARE_READ,
                          nullptr, append ? OPEN_ALWAYS : CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (m_log == INVALID_HANDLE_VALUE) {
        logger::warn("Miin: could not pre-open crash log");
    }
}

void DiagnosticCore::buildModules() noexcept {
    static ModuleTable s_tables[2];   // a crash may be reading the live one: fill the other, then swap
    static int s_next = 0;
    if (s_next > 1) {
        return;
    }
    const auto t0 = std::chrono::steady_clock::now();
    const ModuleTable* before = s_next ? &s_tables[0] : nullptr;
    ModuleTable& t = s_tables[s_next++];
    HANDLE snap = ::CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, ::GetCurrentProcessId());
    if (snap == INVALID_HANDLE_VALUE) {
        return;
    }
    MODULEENTRY32W me{};
    me.dwSize = sizeof(me);
    for (BOOL ok = ::Module32FirstW(snap, &me); ok && t.count < ModuleTable::kMax; ok = ::Module32NextW(snap, &me)) {
        ModuleRange& r = t.m[t.count++];
        r.base = reinterpret_cast<std::uint64_t>(me.modBaseAddr);
        r.size = me.modBaseSize;
        for (std::size_t k = 0; k + 1 < sizeof(r.name) && me.szModule[k]; ++k) {
            r.name[k] = me.szModule[k] < 128 ? static_cast<char>(me.szModule[k]) : '?';
        }
        const auto* known = before ? before->find(r.base) : nullptr;
        if (known && known->base == r.base && known->size == r.size && !std::strcmp(known->name, r.name) &&
            detail::buildOf(r.base, r.stamp, r.image) && r.stamp == known->stamp && r.image == known->image) {
            r = *known;
        } else {
            try {
                describeModule(r);
            } catch (...) {
            }
        }
    }
    ::CloseHandle(snap);
    logger::info("Miin: {} loaded files looked up in {} ms", t.count, std::chrono::duration_cast<std::chrono::milliseconds>(
                                                                          std::chrono::steady_clock::now() - t0).count());
    if (t.count) {
        m_modules2.store(&t, std::memory_order_release);
    }
}

ReportCtx DiagnosticCore::reportCtx(void (*a_line)(const char*) noexcept) const noexcept {
    SYSTEMTIME lt;
    ::GetLocalTime(&lt);
    ReportCtx c;
    c.nowTick = ::GetTickCount64();
    c.nowMsOfDay = msOfDay(lt.wHour, lt.wMinute, lt.wSecond, lt.wMilliseconds);
    c.plugins = &plugins;
    c.modules = modules();
    c.line = a_line;
    return c;
}

void DiagnosticCore::writeRaw(const char* a_str, std::size_t a_len) noexcept {
    if (m_log == INVALID_HANDLE_VALUE || !a_str) {
        return;
    }
    while (a_len) {
        DWORD written = 0;
        if (!::WriteFile(m_log, a_str, static_cast<DWORD>(a_len), &written, nullptr) || !written || written > a_len) {
            return;
        }
        a_str += written;
        a_len -= written;
    }
}

void DiagnosticCore::writeLine(const char* a_cstr) noexcept {
    if (!a_cstr) {
        return;
    }
    std::size_t n = 0;
    while (a_cstr[n]) {
        ++n;
    }
    writeRaw(a_cstr, n);
    writeRaw("\r\n", 2);
}

bool DiagnosticCore::validFilter(LPTOP_LEVEL_EXCEPTION_FILTER a_f) noexcept {
    if (!a_f) {
        return false;
    }
    // Fatal-path safe: VirtualQuery takes NO loader lock (unlike GetModuleHandleEx), so it
    // cannot deadlock against a thread holding the loader lock at crash time.
    // Confirm the saved previous filter points into committed,
    // executable memory before we chain to it.
    MEMORY_BASIC_INFORMATION mbi{};
    if (::VirtualQuery(reinterpret_cast<LPCVOID>(a_f), &mbi, sizeof(mbi)) == 0) {
        return false;
    }
    if (mbi.State != MEM_COMMIT || (mbi.Protect & PAGE_GUARD)) {
        return false;
    }
    constexpr DWORD kExec =
        PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    return (mbi.Protect & kExec) != 0;
}

LPTOP_LEVEL_EXCEPTION_FILTER DiagnosticCore::takeTopFilter() noexcept {
    const auto prev = ::SetUnhandledExceptionFilter(&DiagnosticCore::FatalFilter);
    if (prev != &DiagnosticCore::FatalFilter) {   // null too: a filter that was taken out must not be called any more
        m_prevFilter.store(prev, std::memory_order_release);
    }
    return prev;
}

void DiagnosticCore::installExceptionChain() noexcept {
    // The top-level filter is last-writer-wins, and one early install never holds:
    // the game sets its own filter after kPostLoad, and CrashLogger sets its own again from its vectored handler on
    // every exception, then ends the process. So a second vectored handler, registered
    // LAST, takes the filter back after everyone else has run, just before Windows calls it.
    m_veh = ::AddVectoredExceptionHandler(1, &DiagnosticCore::VehHandler);
    m_lastVeh = ::AddVectoredExceptionHandler(0, &DiagnosticCore::LastVehHandler);
    takeTopFilter();
    logger::info("Miin: exception chain installed (veh={}, lastVeh={}, prevUEF={})", m_veh != nullptr,
                 m_lastVeh != nullptr, m_prevFilter.load() != nullptr);
}

void DiagnosticCore::onPostLoad() noexcept {
    // Call EVERY module's onPostLoad UNCONDITIONALLY — this is the config-read phase where an
    // module reads its INI gate to SET enabled(), so it cannot depend on enabled(). That is consulted only later, to
    // gate onDataLoaded() (the hook/sink install), after configuration has been read.
    for (std::size_t i = 0; i < m_moduleCount; ++i) {
        if (m_modules[i]) {
            m_modules[i]->onPostLoad();
        }
    }
}

void DiagnosticCore::verifyChain() noexcept {
    const auto had = takeTopFilter();
    if (had == &DiagnosticCore::FatalFilter) {
        return;
    }
    char path[MAX_PATH] = "no module";
    HMODULE mod = nullptr;
    if (had && ::GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                        GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                    reinterpret_cast<LPCSTR>(had), &mod)) {
        ::GetModuleFileNameA(mod, path, MAX_PATH);
        path[MAX_PATH - 1] = 0;
    }
    logger::info("Miin: the crash handler had been replaced by {} ({}); Miin is first again and passes crashes on to it",
                 path, reinterpret_cast<const void*>(had));
}

void DiagnosticCore::onDataLoaded() noexcept {
    for (std::size_t i = 0; i < m_moduleCount; ++i) {
        if (m_modules[i] && m_modules[i]->enabled()) {
            m_modules[i]->onDataLoaded();
        }
    }
}

void DiagnosticCore::onGameLoaded() noexcept {
    for (std::size_t i = 0; i < m_moduleCount; ++i) {
        if (m_modules[i] && m_modules[i]->enabled()) {
            m_modules[i]->onGameLoaded();
        }
    }
}

void DiagnosticCore::onWatchdogTick() noexcept {
    for (std::size_t i = 0; i < m_moduleCount; ++i) {
        if (m_modules[i] && !m_poisoned[i]) {
            m_modules[i]->onWatchdogTick();
        }
    }
}

bool DiagnosticCore::onConfigReload(const ini::FlatMap& a_ini) noexcept {
    // announce the reload, THEN check for a fatal (both seq_cst, mirrored in onFatal). Either this sees
    // the fatal and stops, or the handler sees m_reloadActive and waits (bounded) for it to finish.
    m_reloadActive.store(true, std::memory_order_seq_cst);
    bool all = true;
    for (std::size_t i = 0; i < m_moduleCount; ++i) {
        if (m_fatalTaken.load(std::memory_order_seq_cst)) {
            all = false;
            break;   // the crash handler owns the modules from here
        }
        if (m_modules[i] && !m_poisoned[i]) {
            try {
                m_modules[i]->onConfigReload(a_ini);   // a throw here must not reach a noexcept frame
            } catch (...) {
            }
        }
    }
    m_reloadActive.store(false, std::memory_order_seq_cst);
    return all;
}

void DiagnosticCore::recordFatal(EXCEPTION_POINTERS* a_xp, bool a_predicted) noexcept {
    // HANDLER PATH — almost nothing: static buffers, WriteFile, faulting-thread only.
    // ONCE-gate: Windows does NOT serialize top-level filters, so two threads
    // faulting together would interleave writeLine()s and race the modules' static scratch
    // buffers. First fatal thread does the dump; every later one skips straight to the chain.
    // seq_cst (not acq_rel): pairs with onConfigReload's store-then-load so the two cannot both miss each other.
    if (a_predicted && m_predictions.fetch_add(1, std::memory_order_relaxed) >= kMaxPredictions) {
        return;   // the game keeps surviving these: stop filling the file
    }
    const bool firstFatal = !m_fatalTaken.exchange(true, std::memory_order_seq_cst);
    if (firstFatal) {
        // a live Miin.ini reload already past its fatal check may be inside a module callback. Give it a
        // bounded moment to finish so module fields and poison flags are not touched from two threads at once.
        for (int i = 0; i < 250 && m_reloadActive.load(std::memory_order_seq_cst); ++i) {
            ::Sleep(1);
        }
    }
    if (firstFatal && m_log != INVALID_HANDLE_VALUE && a_xp && a_xp->ExceptionRecord) {
        writeLine("=== Miin crash report ===");
        if (a_predicted) {
            writeLine("(Windows will probably end the game here without asking any crash handler. If the game went on, the error was handled.)");
        }
        char buf[256];
        Appender a(buf, sizeof(buf));
        a.str("Raw:         code=");
        a.hex(a_xp->ExceptionRecord->ExceptionCode, 8);
        a.str(" at=");
        a.hex(reinterpret_cast<std::uint64_t>(a_xp->ExceptionRecord->ExceptionAddress), 16);
        a.finish();
        writeLine(buf);

        // Each enabled module formats its slice (breadcrumbs, stack). SEH-isolated.
        // ALL dereferences of the module pointer happen INSIDE __try — a corrupt module at
        // crash time must not fault outside the guard — and poison is written to core-owned
        // storage, never through the possibly-faulting module pointer.
        for (std::size_t i = 0; i < m_moduleCount; ++i) {
            if (!m_modules[i] || m_poisoned[i]) {  // pointer-value check only, no deref
                continue;
            }
            __try {
                IDiagnosticModule* m = m_modules[i];
                if (m->enabled()) {
                    m->onCrash(a_xp);
                }
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                m_poisoned[i] = true;  // core-owned: safe even if the module is corrupt
                // Say so in the dump, by slot INDEX only: the module
                // pointer may be corrupt, so it is never read for a name here.
                char pb[64];
                Appender pa(pb, sizeof(pb));
                pa.str("!! module slot ");
                pa.dec(i);
                pa.str(" faulted mid-dump; skipped");
                pa.finish();
                writeLine(pb);
            }
        }
        writeLine("=== end of Miin crash report ===");
        // NO FlushFileBuffers on the fatal path: it can block in kernel/filter-driver I/O
        // and delay the chain to CrashLogger. WriteFile already handed the bytes to the OS
        // file cache, which survives the process crash, so the flush is unnecessary and
        // harmful here.
    }
    if (firstFatal && a_predicted) {
        m_fatalTaken.store(false, std::memory_order_seq_cst);   // a prediction must not use up the report of a real crash
    }
}

LONG DiagnosticCore::onFatal(EXCEPTION_POINTERS* a_xp) noexcept {
    // A filter that saved OUR pointer calls us back with the same exception: end the circle here.
    if (a_xp && m_chaining.load(std::memory_order_acquire) == a_xp) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    recordFatal(a_xp);
    // Chain to the previous (CrashLogger's or the game's) filter so the user still gets their log.
    const auto prev = m_prevFilter.load(std::memory_order_acquire);
    if (validFilter(prev)) {
        m_chaining.store(a_xp, std::memory_order_release);
        return prev(a_xp);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

LONG WINAPI DiagnosticCore::FatalFilter(EXCEPTION_POINTERS* a_xp) noexcept {
    return Get().onFatal(a_xp);
}

LONG WINAPI DiagnosticCore::VehHandler(EXCEPTION_POINTERS* a_xp) noexcept {
    // HARD-FILTER first-chance: only access violations are of interest; never touch
    // module state on routine first-chance events. When Module 4 is armed it supplies a
    // recorder (allocation-free, recursion-guarded); when disarmed the sink is null and
    // this is a single relaxed load.
    if (a_xp && a_xp->ExceptionRecord &&
        a_xp->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION) {
        if (FirstChanceFn fn = Get().m_fcSink.load(std::memory_order_acquire)) {
            fn(a_xp);  // Module 4 near-miss recorder
        }
    }
    // Always fatal, and CrashLogger ends the process from its own vectored handler: record before it runs.
    // A stack overflow is recorded here too: too little stack is left for Windows to reach the top-level filter.
    if (a_xp && a_xp->ExceptionRecord &&
        (a_xp->ExceptionRecord->ExceptionCode == EXCEPTION_STACK_OVERFLOW ||
         a_xp->ExceptionRecord->ExceptionCode == 0xC0000409 ||    // stack cookie failure / fast-fail
         a_xp->ExceptionRecord->ExceptionCode == 0xC0000602)) {   // fail-fast exception
        Get().recordFatal(a_xp);
    }
    return EXCEPTION_CONTINUE_SEARCH;  // never swallow — let the engine/CrashLogger proceed
}

LONG WINAPI DiagnosticCore::LastVehHandler(EXCEPTION_POINTERS* a_xp) noexcept {
    // Runs after every other vectored handler, on handled exceptions too, so it changes nothing but the top filter.
    if (a_xp && a_xp->ExceptionRecord) {
        const DWORD code = a_xp->ExceptionRecord->ExceptionCode;
        if (code != 0x40010006 && code != 0x4001000A && code != 0x406D1388) {  // debug prints, thread naming
            const DWORD err = ::GetLastError();
            Get().takeTopFilter();
            switch (code) {
                case EXCEPTION_ACCESS_VIOLATION:
                case EXCEPTION_IN_PAGE_ERROR:
                case EXCEPTION_ILLEGAL_INSTRUCTION:
                case EXCEPTION_PRIV_INSTRUCTION:
                case EXCEPTION_INT_DIVIDE_BY_ZERO:
                    if (a_xp->ContextRecord && !handlersReachable(*a_xp->ContextRecord)) {
                        Get().recordFatal(a_xp, true);
                    }
                    break;
                default:
                    break;
            }
            ::SetLastError(err);
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

} // namespace miin
