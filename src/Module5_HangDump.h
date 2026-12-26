#pragma once
#include <format>
#include <string>
#include "IDiagnosticModule.h"

#include <Windows.h>
#include <atomic>
#include <cstdint>

// ─────────────────────────────────────────────────────────────────────────────
//  Miin Module 5 — on-demand hang / state dump.
//
//  When the game FREEZES (rather than crashes) there is no exception, so a crash
//  logger sees nothing — M5 captures that
//  frozen state on demand.
//
//  Crucially it runs on a dedicated WATCHDOG THREAD, NOT a main-thread input sink:
//  the common freeze IS the main thread stuck, and a main-thread input handler would
//  never dispatch in that state. The watchdog polls a hotkey via GetAsyncKeyState
//  (alive regardless of the main thread), and on an edge suspends every OTHER thread
//  one at a time, snapshots each thread's instruction pointer (resolved to
//  module+offset against a table built BEFORE suspending — no loader lock held while a
//  thread is frozen), grabs the breadcrumb ring, and writes Miin_dump.log.
//
//  On by default: the watchdog only polls a key and the frame clock until it is
//  needed. `HangDump=0` in Data/SKSE/Plugins/Miin.ini turns it off; the trigger key is the
//  Win32 virtual-key code `HangDumpKey=<dec-or-0xHEX>` (default 0x7A = VK_F11).
// ─────────────────────────────────────────────────────────────────────────────

namespace miin {

class Module5_HangDump final : public IDiagnosticModule {
public:
    static Module5_HangDump& Get() noexcept;

    const char* name() const noexcept override { return "HangDump"; }
    // live counters for Miin_Stats (JSON members, no braces)
    void appendStats(std::string& a_out) const override { a_out += std::format("\"dumps\":{}", static_cast<unsigned long long>(m_dumpCount.load(std::memory_order_relaxed))); a_out += std::format(",\"loadScreensOpened\":{}", static_cast<unsigned long long>(m_loadOpens.load(std::memory_order_relaxed))); a_out += std::format(",\"loadScreensClosed\":{}", static_cast<unsigned long long>(m_loadCloses.load(std::memory_order_relaxed))); }
    // True if HangDump is on OR M6 wants a periodic frame-trace export -- the one watchdog thread serves
    // both, and the Core only calls onDataLoaded() for an enabled() module. Defined in the .cpp (needs M6).
    bool enabled() const noexcept override;

    void onPostLoad() noexcept override;    // INI gate + hotkey VK
    void onConfigReload(const miin::ini::FlatMap& a_ini) override;  // limits + hotkey
    void onDataLoaded() noexcept override;  // spawn the watchdog thread
    void onCrash(EXCEPTION_POINTERS*) noexcept override {}  // on-demand only; no crash-path role

    // M1's MenuOpenCloseEvent sink reports the Loading Menu here (main thread; one atomic store).
    // Counted with their own ticks, so a load that opens and closes between two watchdog polls is kept.
    void noteLoading(bool a_open) noexcept {
        if (a_open) {
            m_loadOpenTick.store(::GetTickCount64(), std::memory_order_relaxed);
            m_loadOpens.fetch_add(1, std::memory_order_release);
        } else {
            // The game closes a loading menu at startup that never opened; it must not restart the freeze clock.
            if (!m_loading.load(std::memory_order_relaxed)) return;
            m_loadCloseTick.store(::GetTickCount64(), std::memory_order_relaxed);
            m_loadCloses.fetch_add(1, std::memory_order_release);
        }
        m_loading.store(a_open, std::memory_order_relaxed);
    }

private:
    Module5_HangDump() = default;

    void watchdogLoop() noexcept;  // the background poll loop
    void doDump(bool a_fromStall = false) noexcept;   // suspend-walk all threads + ring -> Miin_dump.log
    void stallTick() noexcept;     // stall episodes + load records -> Miin_stalls.log (heap-free)
    void hitchTick() noexcept;     // attributed hitches from M6 -> Miin_stalls.log
    void statsTick() noexcept;     // one row a minute -> Miin_framestats.csv
    // During a logged stall, sample the main thread (Rip + call-checked stack candidates) and write a
    // top-N summary to Miin_stalls.log (interim while frozen, final on recovery or at the sample cap). Heap-free.
    void sampleTick(bool a_inStall, std::uint64_t a_stallNo, bool a_logged) noexcept;

    std::atomic<bool>          m_enabled{false};   // set from Miin.ini
    std::atomic<std::uint32_t> m_vk{0x7A};         // VK_F11 (GetAsyncKeyState virtual-key)
    std::atomic<bool>          m_running{false};
    std::atomic<std::uint32_t> m_dumpCount{0};
    // stall watch (needs M6's frame hook). StallWatch=1, StallMs (2000), LoadStallMs (60000),
    // StallAutoDump=1 (off by default: a dump suspends every thread), StallDumpMax (3), StallLogMax (50).
    std::atomic<bool>          m_stallWatch{false};
    std::atomic<bool>          m_loading{false};
    std::atomic<std::uint32_t> m_loadOpens{0}, m_loadCloses{0};
    std::atomic<std::uint64_t> m_loadOpenTick{0}, m_loadCloseTick{0};
    std::uint64_t              m_armTick{0};       // when the stall watch armed (watchdog start)
    std::uint32_t              m_stallMs{2000};
    std::uint32_t              m_loadStallMs{60000};
    // the atomics below are re-read from Miin.ini while the game runs (onConfigReload, Miin's config
    // thread) and read on the watchdog thread. StallMs/LoadStallMs stay load-time: MiinWatch.exe reads them from
    // the heartbeat published at arm time, so changing them live would split the two watchers.
    std::atomic<bool>          m_autoDump{false};
    std::atomic<std::uint32_t> m_dumpMax{3};
    std::atomic<std::uint32_t> m_logMax{50};
    bool                       m_frameCsv{false};    // FrameStatsCsv=1 (needs FrameProfiler=1)
    std::atomic<std::uint32_t> m_hitchLogMax{500};   // HitchLogMax: attributed hitch lines per session
    // StallSample=1 (needs StallWatch=1), StallSampleMs (100), StallSampleMax (600 samples per episode).
    bool                       m_sample{false};
    std::atomic<std::uint32_t> m_sampleMs{100};
    std::atomic<std::uint32_t> m_sampleMax{600};
    std::atomic<bool>          m_sampling{false};    // an episode is being sampled: the watchdog polls at m_sampleMs
};

} // namespace miin
