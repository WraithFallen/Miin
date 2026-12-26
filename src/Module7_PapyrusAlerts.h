#pragma once
#include <format>
#include <string>
#include <RE/Skyrim.h>

#include "IDiagnosticModule.h"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string_view>
#include <string>
#include <unordered_map>

// ─────────────────────────────────────────────────────────────────────────────
// Miin Module 7 — live Papyrus error alerts.
//
//  NO HOOK, NO ADDRESS-LIBRARY ID. The VM posts every message it logs as a BSScript::LogEvent;
//  we register through `IVirtualMachine::RegisterForLogEvent` (the path CommonLib's own SKSE
//  Papyrus logger uses). Severity arrives classified, so nothing parses log text.
//
//  Per error it records what the log line lacks — player cell, position, game time, wall
//  time — to `Miin_papyrus.jsonl` beside the SKSE logs, and (optionally) a HUD notification.
//
//  SAFETY:
//   - The sink runs under the event source's spinlock, so it NEVER waits on I/O: its own lock
//     guards only the signature map, and file output takes a separate lock on the main thread.
//   - Nothing can throw out of the sink (try/catch -> counted as dropped).
//   - Bounded: message copy capped, signature map capped (cleared when full, folds counted as
//     lost), pending main-thread tasks capped (excess counted as dropped).
//   - Accounting is explicit: seen = written + folded + dropped + writeFailed + (pending). A
//     `summary` record with every counter is written at each save load, and the counters are in
//     the crash dump. Folds still pending when the game exits cleanly are only in the last
//     summary; that is the known limit.
//
//  DEFAULT-OFF (opt-in): `PapyrusAlerts=1` in Data/SKSE/Plugins/Miin.ini.
//    PapyrusAlertsNotify=1       HUD notification per new signature (default 0)
//    PapyrusAlertsWarnings=1     include warnings, not just errors/fatals (default 0)
//    PapyrusAlertsRepeatSec=N    per-signature window (default 300)
//    PapyrusAlertsBootSec=N      no HUD until N s after a save loads (default 90; the
//                                JSONL still records boot errors, flagged after_load=false)
// ─────────────────────────────────────────────────────────────────────────────

namespace miin {

class Module7_PapyrusAlerts final :
    public IDiagnosticModule,
    public RE::BSTEventSink<RE::BSScript::LogEvent>,
    public RE::BSTEventSink<RE::TESLoadGameEvent> {
public:
    static Module7_PapyrusAlerts& Get() noexcept;

    const char* name() const noexcept override { return "PapyrusAlerts"; }
    // live counters for Miin_Stats (JSON members, no braces)
    void appendStats(std::string& a_out) const override { a_out += std::format("\"seen\":{}", static_cast<unsigned long long>(m_seen.load(std::memory_order_relaxed))); a_out += std::format(",\"written\":{}", static_cast<unsigned long long>(m_written.load(std::memory_order_relaxed))); a_out += std::format(",\"folded\":{}", static_cast<unsigned long long>(m_folded.load(std::memory_order_relaxed))); a_out += std::format(",\"foldsLost\":{}", static_cast<unsigned long long>(m_foldsLost.load(std::memory_order_relaxed))); a_out += std::format(",\"dropped\":{}", static_cast<unsigned long long>(m_dropped.load(std::memory_order_relaxed))); a_out += std::format(",\"writeFailed\":{}", static_cast<unsigned long long>(m_writeFailed.load(std::memory_order_relaxed))); a_out += std::format(",\"pending\":{}", static_cast<unsigned long long>(m_pending.load(std::memory_order_relaxed))); a_out += std::format(",\"tailed\":{}", static_cast<unsigned long long>(m_tailed.load(std::memory_order_relaxed))); }
    bool enabled() const noexcept override { return m_enabled.load(std::memory_order_relaxed); }

    void onPostLoad() noexcept override;    // INI gate
    void onConfigReload(const miin::ini::FlatMap& a_ini) override;  // notify/warnings/repeat
    void onDataLoaded() noexcept override;  // register the LogEvent + load-game sinks
    void onCrash(EXCEPTION_POINTERS*) noexcept override;  // counters only (handler-safe)

    RE::BSEventNotifyControl ProcessEvent(
        const RE::BSScript::LogEvent* a_event,
        RE::BSTEventSource<RE::BSScript::LogEvent>* a_source) override;
    RE::BSEventNotifyControl ProcessEvent(
        const RE::TESLoadGameEvent* a_event,
        RE::BSTEventSource<RE::TESLoadGameEvent>* a_source) override;

    // Pure: first line, capped; only hex runs of 6+ chars that contain a digit (form ids, handles)
    // and 0x-prefixed numbers fold to '#'. Plain small numbers stay, so "Error 42" and "Error 43"
    // remain distinct.
    static std::string signature(const char* a_msg);

    static constexpr std::size_t kMaxMessage = 4096;
    static constexpr std::size_t kMaxSigs = 4096;
    static constexpr std::uint32_t kMaxPending = 256;

private:
    Module7_PapyrusAlerts() = default;

    struct SigState {
        std::uint64_t windowStart = 0;  // tick of the last emitted record
        std::uint32_t suppressed = 0;   // repeats since then
    };

    void writeRecord(std::uint64_t a_tick, int a_severity, const std::string& a_msg,
                     const std::string& a_sig, std::uint32_t a_suppressed, bool a_notify, bool a_afterLoad);
    void writeSummary(const char* a_reason);
    void install();  // onDataLoaded body; may throw, caught by the noexcept caller
    bool appendLine(const std::string& a_line);

    // Shared by the LogEvent sink and the log tailer: filter, fold, breadcrumb, queue (ANY thread, never throws).
    void handle(RE::BSScript::ErrorLogger::Severity a_sev, const char* a_msg) noexcept;
    // Open Papyrus fallback: OP writes errors to Papyrus.0.log
    // without firing LogEvent, so while OpenPapyrus.dll is loaded a background thread tails the log and feeds the same
    // path. It stops for good the first time a real LogEvent arrives, so a fixed OP never double-counts.
    void tailLoop(std::filesystem::path a_log);
    void tailLine(std::string_view a_line);
    std::atomic<bool> m_sinkLive{ false };
    std::atomic<std::uint64_t> m_tailed{ 0 };       // lines fed by the tailer (a subset of seen-candidates)

    std::atomic<bool> m_enabled{ false };
    std::atomic<bool> m_notify{ false };          // reloadable, so atomic
    std::atomic<bool> m_warnings{ false };
    std::atomic<std::uint64_t> m_repeatMs{ 300'000 };
    std::uint64_t m_bootMs = 90'000;
    std::atomic<std::uint64_t> m_loadTick{ 0 };

    std::mutex m_sigLock;  // guards m_sigs ONLY; never held across I/O or engine calls
    std::unordered_map<std::string, SigState> m_sigs;
    std::mutex m_ioLock;   // main-thread file output
    std::wstring m_path;

    std::atomic<std::uint64_t> m_seen{ 0 };
    std::atomic<std::uint64_t> m_written{ 0 };
    std::atomic<std::uint64_t> m_folded{ 0 };       // repeats inside a window (reported on the next record)
    std::atomic<std::uint64_t> m_foldsLost{ 0 };    // folds discarded when the signature map was cleared
    std::atomic<std::uint64_t> m_dropped{ 0 };      // no task interface, queue full, or an exception
    std::atomic<std::uint64_t> m_writeFailed{ 0 };  // record built but the append failed
    std::atomic<std::uint32_t> m_pending{ 0 };
    std::atomic<std::uint64_t> m_lastSummary{ 0 };
    std::atomic<std::uint64_t> m_summaryFailed{ 0 };
};

} // namespace miin
