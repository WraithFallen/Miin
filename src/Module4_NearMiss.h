#pragma once
#include <format>
#include <string>
#include "IDiagnosticModule.h"
#include "miin/ring.hpp"

#include <atomic>
#include <cstdint>

// ─────────────────────────────────────────────────────────────────────────────
//  Miin Module 4 — Near-miss / first-chance AV monitor.
//
//  Some access violations are handled and the game goes on, so a crash log never
//  sees them. One of those moments before a fatal one is a strong lead: memory was
//  already going wrong on some thread. At first chance nobody knows yet whether an
//  error will be handled, so the fatal one is in the list too, and marked. This module rides the Core's single first-chance VEH (the Core
//  hard-filters to EXCEPTION_ACCESS_VIOLATION and routes the event here), records
//  a lightweight near-miss breadcrumb, and ALWAYS continues the search — it never
//  swallows an exception or perturbs engine recovery.
//
//  Records into a PRIVATE 32-slot ring (NOT the Core's shared breadcrumb ring), so
//  a burst of near-misses can never evict Module 1's cell-transition crumbs — the
//  two timelines stay independent. A session-total atomic counter is dumped too, so
//  even a flood is summarised in one line.
//
//  DEFAULT-OFF (opt-in): a priority-1 VEH sees EVERY first-chance exception in the
//  process, so this is the most invasive observer in the framework — it ships inert
//  and is armed only for an active investigation. Enable with the flat key
//  `NearMissMonitor=1` in Data/SKSE/Plugins/Miin.ini . When disabled it registers NO sink, so the VEH's AV branch is a
//  single null-pointer load — zero recording cost.
// ─────────────────────────────────────────────────────────────────────────────

namespace miin {

// One swallowed first-chance access violation. Trivially-copyable POD, 32 bytes
// (4 x 64-bit words) so the MpscRing can byte-copy it with no heap.
struct NearMiss {
    std::uint64_t tick;        // GetTickCount64() at capture
    std::uint64_t faultIp;     // ExceptionAddress (absolute; resolved exe-relative at dump)
    std::uint64_t targetAddr;  // the inaccessible address (ExceptionInformation[1])
    std::uint32_t threadId;    // faulting thread
    std::uint32_t access;      // 0=read, 1=write, 8=execute (ExceptionInformation[0]); 0xFFFFFFFF=unknown
};

class Module4_NearMiss : public IDiagnosticModule {
public:
    static Module4_NearMiss& Get() noexcept;

    const char* name() const noexcept override { return "NearMiss"; }
    // live counters for Miin_Stats (JSON members, no braces)
    void appendStats(std::string& a_out) const override { a_out += std::format("\"firstChanceAVs\":{}", static_cast<unsigned long long>(m_total.load(std::memory_order_relaxed))); }
    bool enabled() const noexcept override { return m_enabled.load(std::memory_order_relaxed); }

    void onPostLoad() noexcept override;  // read the INI gate; if armed, register the Core first-chance sink
    void onCrash(EXCEPTION_POINTERS* a_xp) noexcept override;  // dump session total + recent near-misses

    // Called from DiagnosticCore::VehHandler on a first-chance ACCESS VIOLATION (already
    // hard-filtered by the Core). MUST be allocation-free / lock-free / engine-call-free:
    // it runs on an arbitrary game thread inside the exception dispatcher. Recursion-guarded.
    void recordFirstChanceAV(EXCEPTION_POINTERS* a_xp) noexcept;

private:
    Module4_NearMiss() = default;

    static void sinkThunk(EXCEPTION_POINTERS* a_xp) noexcept;  // plain-fn-ptr adaptor for the Core sink

    std::atomic<bool>          m_enabled{false};  // default-OFF (opt-in)
    std::atomic<std::uint64_t> m_total{0};        // every first-chance AV seen this session
    MpscRing<NearMiss, 32>     m_ring;            // recent near-misses (private; never evicts M1 crumbs)
};

} // namespace miin
