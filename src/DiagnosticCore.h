#pragma once
#include "IDiagnosticModule.h"
#include "miin/history.hpp"
#include "miin/record.hpp"
#include "miin/report.hpp"
#include "miin/ring.hpp"

#include <Windows.h>
#include <atomic>
#include <cstddef>
#include <filesystem>

namespace miin {

// The always-on diagnostic core. Owns the breadcrumb ring, a pre-opened crash-log
// HANDLE, the module table, and the exception chain (VEH first-chance + a chained
// top-level UEF for the fatal dump). Singleton.
class DiagnosticCore {
public:
    static constexpr std::size_t kRingCapacity = 1024;
    static constexpr std::size_t kMaxModules = 16;
    using Ring = MpscRing<Breadcrumb, kRingCapacity>;

    // First-chance sink: a module (Module 4) supplies a recorder that the single VEH
    // invokes on first-chance ACCESS VIOLATIONS only. Plain fn-ptr (not the module table)
    // so the VEH hot path is one atomic load + an optional call, never a virtual
    // walk. MUST be allocation-free / lock-free / engine-call-free.
    using FirstChanceFn = void (*)(EXCEPTION_POINTERS*) noexcept;

    static DiagnosticCore& Get() noexcept;

    void registerModule(IDiagnosticModule* a_mod) noexcept;
    void setFirstChanceSink(FirstChanceFn a_fn) noexcept;  // null = no recorder (default)

    void preOpenLog() noexcept;          // open the crash-log file HANDLE (SKSEPlugin_Load)
    void installExceptionChain() noexcept;  // VEH + chained UEF (kPostLoad, after CrashLogger)
    void verifyChain() noexcept;         // kDataLoaded: take the top-level filter back and log who had it
    void onPostLoad() noexcept;          // modules' onPostLoad
    void onDataLoaded() noexcept;        // modules install sinks
    void onGameLoaded() noexcept;
    void onWatchdogTick() noexcept;

    // Handler-safe raw log writers (no heap, no CRT format). Safe on the fault path.
    void writeRaw(const char* a_str, std::size_t a_len) noexcept;
    void writeLine(const char* a_cstr) noexcept;  // appends CRLF

    // SkyrimSE.exe base + image size, cached at init so onCrash can resolve exe-relative
    // addresses WITHOUT GetModuleHandleW on the fault path (it can take the loader lock).
    // The size bounds the label: without it, DLLs loaded above the exe would be named as part of it.
    // the registered modules, for Miin_Stats. Registration ends in SKSEPluginLoad, before any reader exists.
    std::size_t moduleCount() const noexcept { return m_moduleCount; }
    const IDiagnosticModule* module(std::size_t a_i) const noexcept { return a_i < m_moduleCount ? m_modules[a_i] : nullptr; }
    bool modulePoisoned(std::size_t a_i) const noexcept { return a_i < m_moduleCount && m_poisoned[a_i]; }
    bool fatalInProgress() const noexcept { return m_fatalTaken.load(std::memory_order_acquire); }
    // hand a re-read Miin.ini to every unpoisoned module (Miin's config thread; never during a crash).
    bool onConfigReload(const ini::FlatMap& a_ini) noexcept;   // false: a crash report was being written, try again

    std::uint64_t exeBase() const noexcept { return m_exeBase; }
    std::uint64_t exeSize() const noexcept { return m_exeSize; }
    // Is `a` inside the exe image? (size==0 = header read failed → fall back to base-only.)
    bool inExeImage(std::uint64_t a) const noexcept {
        return a >= m_exeBase && (m_exeSize == 0 || a - m_exeBase < m_exeSize);
    }

    Ring ring;  // breadcrumbs (74 KB static)

    // For the readable report. The two small rings outlive a busy breadcrumb ring; the tables are filled
    // while the game is healthy, so the fault path only reads.
    // One area change adds or removes ~1,000 objects, which used to push everything else out of `ring`.
    static constexpr std::size_t kAttachCapacity = 256;
    MpscRing<Breadcrumb, kAttachCapacity> attaches;
    static constexpr std::size_t kTimelineMax = kRingCapacity + kAttachCapacity;
    // Both breadcrumb rings in time order into three caller-owned static buffers; returns the count in a_out.
    std::size_t timeline(Breadcrumb (&a_out)[kTimelineMax], Breadcrumb (&a_x)[kRingCapacity],
                         Breadcrumb (&a_y)[kAttachCapacity]) const noexcept {
        const auto x = ring.snapshot(a_x, kRingCapacity);
        const auto y = attaches.snapshot(a_y, kAttachCapacity);
        return mergeByTick(a_x, x, a_y, y, a_out);
    }
    MpscRing<Place, 4> places;        // cells the player entered
    MpscRing<Breadcrumb, 4> loads;    // Loading Menu open/close
    PluginNames plugins;
    void buildModules() noexcept;     // kPostLoad and kDataLoaded: which DLL owns an address
    const ModuleTable* modules() const noexcept { return m_modules2.load(std::memory_order_acquire); }
    CrashHistory history;             // the kept reports, read once when the log is opened
    std::filesystem::path keptReport; // the previous launch's report, when there was one (SymbolPass names its code)
    std::atomic<const bool*> closing{nullptr};   // the game's own "quit" flag, set at kDataLoaded
    // "now" on both clocks plus the tables; a_line receives the report's lines
    ReportCtx reportCtx(void (*a_line)(const char*) noexcept) const noexcept;

private:
    DiagnosticCore() = default;

    LONG onFatal(EXCEPTION_POINTERS* a_xp) noexcept;
    static LONG WINAPI FatalFilter(EXCEPTION_POINTERS* a_xp) noexcept;
    static LONG WINAPI VehHandler(EXCEPTION_POINTERS* a_xp) noexcept;
    static LONG WINAPI LastVehHandler(EXCEPTION_POINTERS* a_xp) noexcept;
    // Make FatalFilter the top-level filter; whoever had it becomes the filter we chain to. Returns that filter.
    LPTOP_LEVEL_EXCEPTION_FILTER takeTopFilter() noexcept;
    // Write the crash record, once per process. a_predicted: the process is only expected to end; the next crash still gets one.
    void recordFatal(EXCEPTION_POINTERS* a_xp, bool a_predicted = false) noexcept;
    static bool validFilter(LPTOP_LEVEL_EXCEPTION_FILTER a_f) noexcept;

    IDiagnosticModule* m_modules[kMaxModules]{};
    bool m_poisoned[kMaxModules]{};  // core-owned per-slot poison (faulted-in-onCrash) flags
    std::size_t m_moduleCount = 0;
    HANDLE m_log = INVALID_HANDLE_VALUE;
    std::atomic<const ModuleTable*> m_modules2{nullptr};
    std::atomic<LPTOP_LEVEL_EXCEPTION_FILTER> m_prevFilter{nullptr};
    std::atomic<EXCEPTION_POINTERS*> m_chaining{nullptr};  // the fatal being chained: a filter that calls us back stops here
    PVOID m_veh = nullptr;
    PVOID m_lastVeh = nullptr;
    std::atomic<FirstChanceFn> m_fcSink{nullptr};  // Module 4 near-miss recorder, or null
    std::uint64_t m_exeBase = 0;  // cached SkyrimSE.exe base (set at preOpenLog, read in handlers)
    std::uint64_t m_exeSize = 0;  // cached SizeOfImage
    std::atomic<bool> m_reloadActive{false};  // a live Miin.ini reload is inside module code
    std::atomic<int> m_predictions{0};
    std::atomic<bool> m_fatalTaken{false};  // once-gate: concurrent fatals must not interleave the dump
};

} // namespace miin
