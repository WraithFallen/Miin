#pragma once
#include <format>
#include <string>
#include "IDiagnosticModule.h"
#include "miin/ring.hpp"

#include <atomic>
#include <cstdint>

// ─────────────────────────────────────────────────────────────────────────────
//  Miin Module 6 — frame-time / hitch profiler.
//
//  Hooks the engine's per-frame simulation tick (Main::Update, write_call<5>) and
//  times each frame. Frames over a threshold are counted as HITCHES, and a rolling
//  ring of recent frame records is kept for a Perfetto / Chrome-trace export. At a
//  crash it dumps frame-count / worst-frame / hitch-count + the recent hitches — so a
//  log shows whether the game was stuttering into the fault. Module 5's watchdog
//  writes the Perfetto trace on demand (Miin_frames.json).
//
//  On by default: `FrameProfiler=0` in Data/SKSE/Plugins/Miin.ini installs no hook. The
//  hitch threshold is `FrameHitchMs=<ms>` (default 50 = below 20 fps).
// ─────────────────────────────────────────────────────────────────────────────

namespace miin {

// One timed frame. POD, 16 bytes (2 x 64-bit words) for the MpscRing.
struct FrameRec {
    std::uint64_t ts_us;   // frame start, microseconds since M6 install
    std::uint64_t dur_us;  // Main::Update duration, microseconds
};

// One stutter with what held it up. POD, 5 words. (The split into run/blocked/disk/memory is Hitch Hunter's idea.)
struct HitchRec {
    std::uint64_t ts_us;        // frame start, us since M6 install (same base as FrameRec)
    std::uint64_t dur_us;       // frame duration
    std::uint64_t run_permille; // main-thread cycles / TSC cycles over the frame, x1000: how much of it the thread RAN
    std::uint64_t io_bytes;     // process read+write+other bytes during the frame
    std::uint64_t faults;       // process page faults during the frame (soft + hard: paging when memory runs short)
};

// What the thunk read around one Main::Update when attribution is on.
struct FrameAttrib {
    std::uint64_t tsc0, tsc1, cyc0, cyc1, io0, io1, pf0, pf1;
};

class Module6_FrameProfiler final : public IDiagnosticModule {
public:
    static Module6_FrameProfiler& Get() noexcept;

    const char* name() const noexcept override { return "FrameProfiler"; }
    // live counters for Miin_Stats (JSON members, no braces)
    void appendStats(std::string& a_out) const override { a_out += std::format("\"frames\":{}", static_cast<unsigned long long>(m_frames.load(std::memory_order_relaxed))); a_out += std::format(",\"hitches\":{}", static_cast<unsigned long long>(m_hitches.load(std::memory_order_relaxed))); a_out += std::format(",\"maxFrameUs\":{}", static_cast<unsigned long long>(m_maxDurUs.load(std::memory_order_relaxed))); a_out += std::format(",\"maxGapMs\":{}", static_cast<unsigned long long>(m_maxGapMs.load(std::memory_order_relaxed))); a_out += std::format(",\"attributedHitches\":{}", static_cast<unsigned long long>(m_attribHitches.load(std::memory_order_relaxed))); }
    bool enabled() const noexcept override { return m_enabled.load(std::memory_order_relaxed); }

    void onPostLoad() noexcept override;    // INI gate + hitch threshold
    void onConfigReload(const miin::ini::FlatMap& a_ini) override;  // FrameHitchMs
    void onDataLoaded() noexcept override;  // install the Main::Update hook
    void onCrash(EXCEPTION_POINTERS*) noexcept override;  // frame-stats summary (handler-safe)

    void record(std::uint64_t a_qpc0, std::uint64_t a_qpc1, const FrameAttrib* a_attr = nullptr) noexcept;  // hot path

    // HitchAttribution=1 (opt-in: 4 extra cheap calls per frame), and the watchdog's stats window.
    bool attribution() const noexcept { return m_attrib.load(std::memory_order_relaxed); }
    std::size_t snapshotHitches(HitchRec* a_out, std::size_t a_max) const noexcept { return m_hitchRing.snapshot(a_out, a_max); }
    std::size_t snapshotFrames(FrameRec* a_out, std::size_t a_max) const noexcept { return m_ring.snapshot(a_out, a_max); }
    std::uint64_t nowUs() const noexcept;           // current time on the FrameRec clock
    std::uint64_t hitchUs() const noexcept { return m_hitchUs.load(std::memory_order_relaxed); }
    void writePerfetto(bool a_note = true) noexcept;  // a_note=false: no spdlog line (stall dumps) // dump the recent-frame ring as a Chrome/Perfetto trace (off hot path)

    // Periodic-export cadence in ms (0 = off). M5's watchdog calls writePerfetto() this often, giving a
    // continuously-refreshed Miin_frames.json with no hotkey/focus dependency (the export is cheap -- a
    // ring snapshot + file write, no thread suspension). Set via Miin.ini FrameTraceSec=<seconds>.
    std::uint32_t traceIntervalMs() const noexcept { return m_traceIntervalMs.load(std::memory_order_relaxed); }

    // For stall episodes: is the frame hook live, and GetTickCount64 at the end of the last frame (0 = no
    // frame yet). M5's watchdog reads these to tell "frames stopped" from "frames slow".
    bool hooked() const noexcept { return m_hooked.load(std::memory_order_relaxed); }
    bool hookReplaced() const noexcept;   // another plugin changed the same call after Miin did
    std::uint64_t lastFrameTick() const noexcept { return m_lastFrameTick.load(std::memory_order_relaxed); }
    // Largest frame-end-to-frame-end gap (ms) since the last take, then reset: exact stall and load lengths.
    // ONE reader (M5's watchdog). The per-frame tick/gap work runs only when M5 turns it on.
    std::uint64_t takeMaxGap() noexcept { return m_maxGapMs.exchange(0, std::memory_order_relaxed); }
    void setGapTracking(bool a_on) noexcept { m_trackGaps.store(a_on, std::memory_order_relaxed); }
    // The thread that runs Main::Update (0 until the first hooked frame). M5 samples it during a stall.
    std::uint32_t mainThreadId() const noexcept { return m_mainTid.load(std::memory_order_relaxed); }

private:
    Module6_FrameProfiler() = default;
    bool installHook() noexcept;

    std::atomic<bool>          m_enabled{false};       // set from Miin.ini
    std::atomic<std::uint64_t> m_hitchUs{50000};       // >= 50 ms = a hitch (default)
    std::atomic<std::uint32_t> m_traceIntervalMs{0};   // periodic Perfetto export cadence, ms (0 = off)
    std::atomic<bool>          m_hooked{false};
    std::atomic<std::uint64_t> m_frames{0};
    std::atomic<std::uint64_t> m_maxDurUs{0};
    std::atomic<std::uint64_t> m_hitches{0};
    std::atomic<std::uint64_t> m_lastFrameTick{0};     // GetTickCount64 at the last frame's end
    std::atomic<std::uint64_t> m_maxGapMs{0};
    std::atomic<bool>          m_trackGaps{false};
    std::atomic<std::uint32_t> m_mainTid{0};          // set once by the first hooked frame
    std::atomic<bool>          m_attrib{false};       // HitchAttribution=1
    MpscRing<HitchRec, 512>    m_hitchRing;           // attributed hitches, drained by M5's watchdog
    std::atomic<std::uint64_t> m_attribHitches{0};    // every attributed hitch pushed (overrun = pushed - drained)
public:
    // live per-window frame stats, counted when each frame COMPLETES (no ring, nothing lost at
    // any fps). 1 ms histogram buckets 0..254 plus an overflow bucket; M5 takes and resets them once a minute.
    static constexpr std::size_t kHistBuckets = 256;
    struct WindowStats { std::uint64_t frames, sumUs, maxUs, hitches; std::uint32_t hist[kHistBuckets]; };
    void setWindowStats(bool a_on) noexcept { m_statsOn.store(a_on, std::memory_order_relaxed); }
    void takeWindowStats(WindowStats& a_out) noexcept;
    std::uint64_t attribHitchesPushed() const noexcept { return m_attribHitches.load(std::memory_order_relaxed); }
private:
    std::atomic<bool>          m_statsOn{false};
    std::atomic<std::uint64_t> m_wFrames{0}, m_wSumUs{0}, m_wMaxUs{0}, m_wHitches{0};
    std::atomic<std::uint32_t> m_wHist[kHistBuckets]{};
    MpscRing<FrameRec, 4096>   m_ring;                 // recent frames (~64 KB)
};

} // namespace miin
