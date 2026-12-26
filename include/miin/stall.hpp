// stall.hpp -- has the game stopped drawing? The decisions of the freeze log, without a clock, a thread or the game: Env
// supplies those, so test/test_core.cpp can play hours of frames and loads in a moment.
#pragma once
#include "format.hpp"

#include <algorithm>
#include <cstdint>

namespace miin {

// The stall watch (idea: TheWatcher and Hitch Hunter): runs on the watchdog every ~150 ms, heap-free.
//  * A STALL EPISODE starts when no frame has finished for StallMs (LoadStallMs while a load is open: a long load is
//    "slow, not frozen") and ENDS with a "recovered" line when frames resume.
// * Lengths are EXACT, not poll-sampled: M6 keeps the largest frame-end-to-frame-end gap since the
//    last take, and this function takes it every poll. A recovered episode's length is the largest gap taken since it
//    began; a load's longest gap is the largest taken while it was open (plus the gap still open at its end).
// * Loads come from M1 as COUNTED open/close events with their own ticks, so a load that opens and
//    closes between two polls is still recorded, with its true duration, and still marks the stall as during_load.
// * A load whose close never arrives stops raising the threshold after kLoadStuckMs, logged once.
//  * Detail is capped per session (StallLogMax episodes); later episodes are counted, and the total is written on every
// load end and every 10th uncapped episode. The optional auto hang dump (StallAutoDump=1) is the caller's: tick() returns true when an episode starts, and it is capped by
// StallDumpMax and skips the dump's spdlog note.
//  * Each start line says whether the game window had focus: an alt-tabbed game may stop updating, which is not a
//    freeze. It is reported, never suppressed.
struct StallWatch {
    static constexpr std::uint64_t kLoadStuckMs = 600000;   // 10 min open with no close = treat as a missed close

    std::uint64_t stallMs = 2000, loadStallMs = 60000, armTick = 0;

    bool inStall = false, loadingNow = false;
    bool skipped = false;   // this poll could judge nothing (no frame hook, no frame yet, a hook that passes nothing on)
    std::uint64_t stalls = 0, stallFrom = 0;

    // One poll. True when a freeze starts.
    template <class Env>
    bool tick(Env& env, std::uint64_t a_logMax) noexcept {
        bool started = false;
        skipped = true;
        char text[200];
        const std::uint64_t now = env.now();

        // Loads first, even before the first frame.
        const std::uint32_t opens = env.loadOpens();
        const std::uint32_t closes = env.loadCloses();
        const std::uint64_t taken = env.hooked() ? env.takeMaxGap() : 0;   // ONE reader: every consumer shares this take
        if (taken > stallGap) stallGap = taken;
        if (taken > loadGap) loadGap = taken;
        const bool loadSeen = opens != seenOpens;   // a load opened since the last poll (maybe already closed again)
        if (opens != seenOpens) {
            Appender a(text, sizeof(text));
            a.str("load #"); a.dec(opens); a.str(" start at_tick="); a.dec(env.loadOpenTick());
            if (opens - seenOpens > 1) { a.str(" (loads since last poll: "); a.dec(opens - seenOpens); a.ch(')'); }
            a.finish();
            env.line(text);
            seenOpens = opens;
            loadGap = taken;
            stuckNoted = false;
        }
        if (closes != seenCloses && env.loadOpenTick() == 0) {
            seenCloses = closes;   // the game closes a loading menu at startup that never reported opening
        }
        if (closes != seenCloses) {
            const std::uint64_t o = env.loadOpenTick();
            const std::uint64_t c = env.loadCloseTick();
            const std::uint64_t last = env.lastFrameTick();
            const std::uint64_t openGap = (last && c > last) ? c - last : 0;   // a gap still open when the load ended
            Appender a(text, sizeof(text));
            a.str("load #"); a.dec(opens); a.str(" end at_tick="); a.dec(c); a.str(": duration_ms="); a.dec(c > o ? c - o : 0);
            a.str(" longest_frame_gap_ms="); a.dec(loadGap > openGap ? loadGap : openGap);
            a.str(" stalls_total="); a.dec(stalls); a.str(" stalls_over_cap="); a.dec(unlogged);
            a.finish();
            env.line(text);
            seenCloses = closes;
        }

        if (!env.hooked()) {
            if (!armedNoted && env.lastFrameTick() == 0 && now > armTick + 60000) {
                armedNoted = true;   // a minute after arming with no frame: say plainly that nothing is being watched
                env.line("stall watch INERT: no frame hook (FrameProfiler hook not installed); no stalls can be seen");
            }
            return started;
        }
        if (!armedNoted) {
            armedNoted = true;
            env.line("stall watch live: frame hook installed");
        }
        const std::uint64_t last = env.lastFrameTick();
        if (last == 0) {
            if (!noFrameNoted && now > armTick + 60000) {
                noFrameNoted = true;
                env.line(env.hookReplaced() ? "no frame seen for a minute: another plugin replaced Miin's frame hook; no freezes can be seen"
                                            : "no frame seen for a minute; no freezes can be seen until one is");
            }
            return started;  // no frame yet
        }
        // Another plugin can change the same call after Miin. Most pass the call on, and frames keep coming. If none came since
        // the change, silence says nothing about the game, so no freeze is reported.
        if (!passedOn && env.hookReplaced()) {
            if (!replacedAt) {
                replacedAt = last;
            } else if (last != replacedAt) {
                passedOn = true;
            } else if (!inStall && now - last >= stallMs) {
                if (!replacedNoted) {
                    replacedNoted = true;
                    env.line("another plugin replaced Miin's frame hook and no frame came since: freezes can no longer be seen");
                }
                return started;
            }
        }
        skipped = false;
        // The game draws no frame behind a loading screen, so after one the clock starts when it closed. Counting from the
        // last frame before it made every load over StallMs look like a freeze.
        const std::uint64_t since = (std::max)(last, env.loadCloseTick());
        const std::uint64_t age = now > since ? now - since : 0;
        bool loading = env.loading();
        if (loading && now - env.loadOpenTick() > kLoadStuckMs) {
            if (!stuckNoted) {
                stuckNoted = true;
                env.line("loading menu open for over 600 s with no close: using StallMs again until the next load");
            }
            loading = false;
        }
        loadingNow = loading;

        // Recovery first, then a fresh threshold check in the SAME poll.
        if (inStall && last != stallFrom) {
            inStall = false;
            if (stalls <= a_logMax) {
                Appender a(text, sizeof(text));
                a.str("stall #"); a.dec(stalls); a.str(" recovered: longest_frame_gap_ms="); a.dec(stallGap);
                a.finish();
                env.line(text);
            } else if (unlogged % 10 == 0) {
                Appender a(text, sizeof(text));
                a.str("stalls over the StallLogMax cap so far: "); a.dec(unlogged); a.str(" (total "); a.dec(stalls); a.ch(')');
                a.finish();
                env.line(text);
            }
        }
        const std::uint64_t thr = (loading || loadSeen) ? loadStallMs : stallMs;
        if (!inStall && age >= thr) {
            inStall = true;
            stallFrom = last;
            stallGap = 0;
            ++stalls;
            if (stalls <= a_logMax) {
                const bool fg = env.foreground();
                Appender a(text, sizeof(text));
                a.str("stall #"); a.dec(stalls); a.str(" start: no frame for "); a.dec(age); a.str(" ms (threshold ");
                a.dec(thr); a.str(") during_load="); a.dec((loading || loadSeen) ? 1 : 0); a.str(" foreground=");
                a.dec(fg ? 1 : 0);
                a.finish();
                env.line(text);
            } else {
                ++unlogged;
                if (!capNoted) {
                    capNoted = true;
                    env.line("stall log cap reached (StallLogMax): further episodes are counted only");
                }
            }
            started = true;
        }
        return started;
    }

private:
    bool armedNoted = false, stuckNoted = false, capNoted = false, noFrameNoted = false, passedOn = false, replacedNoted = false;
    std::uint32_t seenOpens = 0, seenCloses = 0;
    std::uint64_t stallGap = 0, loadGap = 0, unlogged = 0, replacedAt = 0;
};

}  // namespace miin
