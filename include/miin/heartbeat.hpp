// heartbeat.hpp -- the shared-memory block Miin's watchdog writes and MiinWatch.exe reads.
// One named file mapping per game process: "Local\Miin.Heartbeat.<pid>". Every field is a lock-free 64-bit atomic in
// the mapping. `seq` is a SEQLOCK: odd while the watchdog is mid-update, even when the fields are a
// consistent snapshot; a reader keeps a snapshot only if seq was even and unchanged across its reads. Miin refuses a
// name that already exists, and `createTime` is the game process's own creation FILETIME, so a reader can prove the
// mapping belongs to the process it opened (GetProcessTimes) and not to an earlier process with the same pid.
#pragma once
#include <atomic>
#include <cstdint>

namespace miin {

inline constexpr std::uint64_t kHeartbeatMagic = 0x3154424E49494D00ull;   // "\0MIINBT1"
inline constexpr std::uint64_t kHeartbeatVersion = 2;

struct Heartbeat {
    std::atomic<std::uint64_t> magic;
    std::atomic<std::uint64_t> version;
    std::atomic<std::uint64_t> pid;
    std::atomic<std::uint64_t> seq;             // seqlock: +1 before an update (odd), +1 after (even)
    std::atomic<std::uint64_t> watchdogTick;    // GetTickCount64 of the last watchdog write (~150 ms cadence)
    std::atomic<std::uint64_t> watchdogWall;    // epoch ms of the same write
    std::atomic<std::uint64_t> lastFrameTick;   // M6: tick at the end of the last frame (0 = none yet)
    std::atomic<std::uint64_t> loading;         // 1 while the Loading Menu is open
    std::atomic<std::uint64_t> inStall;         // 1 while Miin's stall watch has an open episode
    std::atomic<std::uint64_t> stallNo;         // the open (or last) episode number
    std::atomic<std::uint64_t> stallStartTick;  // tick of the last frame before the open episode
    std::atomic<std::uint64_t> mainTid;         // the Main::Update thread (0 until the first frame)
    std::atomic<std::uint64_t> stallMs;         // the thresholds in force, so the reader can explain a verdict
    std::atomic<std::uint64_t> loadStallMs;
    std::atomic<std::uint64_t> createTime;      // v2: the game process's creation FILETIME (identity)
};
static_assert(std::atomic<std::uint64_t>::is_always_lock_free, "heartbeat fields must be lock-free across processes");

inline void heartbeatName(wchar_t* out, std::size_t cap, std::uint32_t pid) noexcept {
    const wchar_t* pre = L"Local\\Miin.Heartbeat.";
    std::size_t n = 0;
    for (; pre[n] && n + 1 < cap; ++n) out[n] = pre[n];
    wchar_t d[11];
    int k = 0;
    do { d[k++] = static_cast<wchar_t>(L'0' + pid % 10); pid /= 10; } while (pid && k < 10);
    while (k && n + 1 < cap) out[n++] = d[--k];
    out[n] = L'\0';
}

}  // namespace miin
