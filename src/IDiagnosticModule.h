#pragma once
#include <Windows.h>
#include <string>

#include "MiinIni.h"

namespace miin {

// A swappable diagnostic module hosted by DiagnosticCore. Lifecycle calls run on
// the main thread at SKSE phases; onCrash() runs in the fatal UEF and MUST be
// allocation-free / engine-call-free.
class IDiagnosticModule {
public:
    virtual ~IDiagnosticModule() = default;

    virtual const char* name() const noexcept = 0;
    virtual bool enabled() const noexcept { return true; }

    virtual void onPostLoad() noexcept {}     // read settings; talk to other plugins

    // append this module's live counters as JSON members ("k":v,"k2":v2, no braces) for the exported
    // Miin_Stats. Called from another plugin's thread (Conduit's pipe thread), NEVER from the crash handler: it may
    // allocate. Reads relaxed atomics only. Default: no counters.
    virtual void appendStats(std::string& /*a_out*/) const {}
    virtual void onDataLoaded() noexcept {}   // install engine hooks / event sinks
    virtual void onGameLoaded() noexcept {}   // a save was loaded or a new game started (every time)
    virtual void onWatchdogTick() noexcept {} // HangDump's thread, about every 150 ms; must not touch the heap

    // Miin.ini changed while the game runs. Called on Miin's config thread (never the crash handler);
    // apply ONLY values that are safe to change live (thresholds, limits, output switches) by storing atomics, and
    // leave every enable/hook-install gate alone: those take effect at the next launch. Default: nothing reloads.
    // Not noexcept: the core catches whatever a module throws here.
    virtual void onConfigReload(const ini::FlatMap& /*a_ini*/) {}

    // Allocation-free: read the pre-recorded ring, format into static scratch,
    // write via DiagnosticCore's handler-safe log. No heap, no locks, no engine calls.
    virtual void onCrash(EXCEPTION_POINTERS* a_xp) noexcept = 0;
};
// Poison (auto-disable a module that faulted in its onCrash) is tracked by the core in
// core-owned storage, NOT on the module — so the fatal handler never writes through a
// possibly-corrupt module pointer at crash time.

} // namespace miin
