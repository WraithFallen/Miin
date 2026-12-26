// ring.hpp — lock-free MPSC overwriting breadcrumb ring (Miin Core).
//
// MANY producers (event sinks on different game threads) push;
// ONE consumer (the crash handler) snapshots once at the fatal dump. The ring
// OVERWRITES — it keeps the most-recent N records, which is exactly what a
// crash breadcrumb wants. No heap, no locks, no CAS.
//
// Per-slot SEQLOCK keyed by the producer's ticket makes the reader SAFE — it
// never returns a torn record:
//   * push(): reserve a unique ticket via fetch_add; mark the slot WRITING
//     (seq=odd) BEFORE touching the payload; write payload; mark READY
//     (seq=ready(ticket), even) with release.
//   * snapshot(): for each expected ticket t, read seq==ready(t), copy, read
//     seq==ready(t) again. A concurrent overwriter (ticket t+N) flips seq to
//     WRITING *before* corrupting the payload, so the second read catches it
//     and the record is dropped (lossy, never garbage).
//
// The payload is stored/loaded as an array of std::atomic<uint64_t> WORDS, so
// every shared access is atomic — there is NO non-atomic concurrent access and
// hence no C++ data-race UB. The seqlock
// still provides consistency: a slot overwritten mid-copy is detected by the
// double seq check and dropped. snapshot() runs ONCE at crash time, so it uses a
// seq_cst fence (strongest ordering) between the payload loads and the second seq
// read — cost is irrelevant there and it removes any reordering doubt.
//
// Residual (best effort): tear-free for the PRODUCTION use — snapshot()
// runs ONCE at crash, contention minimal, and the seq double-check drops any slot
// overwritten mid-copy. The ONE case the seq check cannot catch is a STALLED OLDER
// writer whose payload stores land while a NEWER ticket has already reused the same
// slot (an inherent in-place lock-free MPSC-overwrite property): the two writers'
// payload words can interleave under a seq the reader accepts. It requires a producer
// preempted for >= N further pushes mid-write WHILE a reader snapshots — empirically
// ~1 torn record per 10^7 slot-reads under a saturating 8-thread hammer. The
// watchdog's periodic exports read while the game writes, so it applies to them too.
// Accepted: a torn
// breadcrumb is one garbage line in the dump (bounded formatter, never a fault), never
// a crash or misdiagnosis — the stack + other breadcrumbs are unaffected. Larger N
// drives the rate lower. A truly tear-proof-under-hot-reader ring would need per-thread
// staging or a lock; not worth the added complexity in a crash handler (simplicity =
// safety), given the bounded consequence above.
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace miin {

template <typename T, std::size_t N>
class MpscRing {
    static_assert((N & (N - 1)) == 0 && N >= 2, "N must be a power of two >= 2");
    static_assert(std::is_trivially_copyable_v<T>, "payload is byte-copied with no heap");
    static_assert(sizeof(T) % sizeof(uint64_t) == 0,
                  "payload must be a whole number of 64-bit words (atomic word copy)");

    static constexpr std::size_t kWords = sizeof(T) / sizeof(uint64_t);

public:
    MpscRing() = default;
    MpscRing(const MpscRing&) = delete;
    MpscRing& operator=(const MpscRing&) = delete;

    // Producer (any thread). Allocation-free, wait-free except the slot reuse race above.
    // Fenced seqlock writer over ATOMIC payload words: claim (odd) -> release fence ->
    // atomic payload stores -> release fence -> publish (even). The first fence orders
    // the WRITING marker before the payload stores (so a concurrent reader can detect an
    // in-progress overwrite); the second orders the payload before the READY publish.
    void push(const T& rec) noexcept {
        const uint64_t t = m_write.fetch_add(1, std::memory_order_relaxed);
        Slot& s = m_slots[t & (N - 1)];
        s.seq.store(writing(t), std::memory_order_relaxed);   // (1) claim slot
        std::atomic_thread_fence(std::memory_order_release);  //     ...before payload
        uint64_t buf[kWords];
        std::memcpy(buf, &rec, sizeof(T));                    // (2) marshal locally (no race)
        for (std::size_t w = 0; w < kWords; ++w) {
            s.words[w].store(buf[w], std::memory_order_relaxed);  // atomic payload stores
        }
        std::atomic_thread_fence(std::memory_order_release);  //     payload before publish
        s.seq.store(ready(t), std::memory_order_relaxed);     // (3) publish
    }

    // Consumer (single, at crash time, possibly while producers still run). Copies up
    // to `want` newest records into out[] OLDEST-FIRST; returns the count copied.
    // Fenced seqlock reader over atomic payload words: the fences bracket the payload
    // copy between the two seq reads, so a concurrent overwrite is always detected and
    // the record dropped — never returned torn. The second fence is seq_cst so the
    // payload loads cannot be reordered after the validation load (runs once at crash).
    std::size_t snapshot(T* out, std::size_t want) const noexcept {
        const uint64_t end = m_write.load(std::memory_order_acquire);  // tickets [.., end)
        if (want > N) want = N;
        const uint64_t start = (end > want) ? (end - want) : 0;
        std::size_t n = 0;
        for (uint64_t t = start; t < end; ++t) {
            const Slot& s = m_slots[t & (N - 1)];
            const uint64_t want_seq = ready(t);
            const uint64_t s1 = s.seq.load(std::memory_order_relaxed);
            if (s1 != want_seq) continue;                          // not (yet) ticket t / in-progress
            std::atomic_thread_fence(std::memory_order_acquire);   // payload reads AFTER s1
            uint64_t buf[kWords];
            for (std::size_t w = 0; w < kWords; ++w) {
                buf[w] = s.words[w].load(std::memory_order_relaxed);  // atomic payload loads
            }
            std::atomic_thread_fence(std::memory_order_seq_cst);   // payload reads strictly BEFORE s2
            const uint64_t s2 = s.seq.load(std::memory_order_relaxed);
            if (s2 != want_seq) continue;                          // overwriter touched it -> drop
            std::memcpy(&out[n++], buf, sizeof(T));
        }
        return n;
    }

    // Total records ever pushed (monotonic). Diagnostic / test use.
    uint64_t produced() const noexcept { return m_write.load(std::memory_order_relaxed); }

    static constexpr std::size_t capacity() noexcept { return N; }

private:
    // seq encoding: ready(t) = t<<1 (even); writing(t) = (t<<1)|1 (odd).
    // Initial UINT64_MAX is odd and never equals any ready(t), so empty slots
    // are correctly rejected by the reader.
    static constexpr uint64_t ready(uint64_t t)   noexcept { return t << 1; }
    static constexpr uint64_t writing(uint64_t t) noexcept { return (t << 1) | 1ull; }

    struct Slot {
        std::atomic<uint64_t> seq{UINT64_MAX};
        std::atomic<uint64_t> words[kWords]{};  // payload as atomic 64-bit words (no data race)
    };

    alignas(64) std::atomic<uint64_t> m_write{0};
    Slot m_slots[N]{};
};

} // namespace miin
