// limits.hpp -- the numbers README.md and Miin.ini promise. test/test_core.cpp checks the texts against these.
#pragma once
#include <cstddef>
#include <cstdint>

namespace miin {

inline constexpr std::size_t kKeepReports = 20;                      // Miin_crash-<date>-<time>.log files kept
inline constexpr std::uint64_t kGrowingLogMax = 8ull * 1024 * 1024;  // a log kept across sessions starts afresh above this
inline constexpr int kMaxPredictions = 3;                            // "nobody will be asked" reports in one session
inline constexpr std::size_t kMaxDumpThreads = 512;                  // threads in one freeze capture

// Where the frame hook's numbers have been checked. Miin leaves the hook out on every other version.
constexpr bool frameHookKnown(unsigned a_major, unsigned a_minor, unsigned a_patch, unsigned a_build) noexcept {
    return a_build == 0 && a_major == 1 && ((a_minor == 5 && a_patch == 97) || (a_minor == 6 && a_patch == 1170));
}

}  // namespace miin
