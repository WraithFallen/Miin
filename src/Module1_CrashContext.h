#pragma once
#include <RE/Skyrim.h>

#include "IDiagnosticModule.h"

namespace miin {

// Module 1 — crash-context capture. Records gameplay breadcrumbs during play (area
// changes, activations, menus, save loads) and, at the fatal dump, writes the ring
// + the crashing thread's callers to the Miin crash log.
//
// Sinks : cell attach/detach, cell fully-loaded (transition completed vs died mid-attach), activate
// (load-door a frame before the load), menu open/close ("Loading Menu" coarse bracket),
// and load-game (a timeline MARKER — the ring is deliberately NOT reset on load: a
// concurrent-producer-safe reset would need ring surgery, and the marker gives the
// triage the same reload boundary for free). BGSActorCellEvent on the player gives the
// report its "Player in" line.
class Module1_CrashContext final :
    public IDiagnosticModule,
    public RE::BSTEventSink<RE::TESCellAttachDetachEvent>,
    public RE::BSTEventSink<RE::TESCellFullyLoadedEvent>,
    public RE::BSTEventSink<RE::TESActivateEvent>,
    public RE::BSTEventSink<RE::TESLoadGameEvent>,
    public RE::BSTEventSink<RE::BGSActorCellEvent>,
    public RE::BSTEventSink<RE::MenuOpenCloseEvent> {
public:
    static Module1_CrashContext& Get() noexcept;

    const char* name() const noexcept override { return "CrashContext"; }
    void onDataLoaded() noexcept override;
    void onCrash(EXCEPTION_POINTERS* a_xp) noexcept override;

    RE::BSEventNotifyControl ProcessEvent(
        const RE::TESCellAttachDetachEvent* a_event,
        RE::BSTEventSource<RE::TESCellAttachDetachEvent>* a_source) override;
    RE::BSEventNotifyControl ProcessEvent(
        const RE::TESCellFullyLoadedEvent* a_event,
        RE::BSTEventSource<RE::TESCellFullyLoadedEvent>* a_source) override;
    RE::BSEventNotifyControl ProcessEvent(
        const RE::TESActivateEvent* a_event,
        RE::BSTEventSource<RE::TESActivateEvent>* a_source) override;
    RE::BSEventNotifyControl ProcessEvent(
        const RE::TESLoadGameEvent* a_event,
        RE::BSTEventSource<RE::TESLoadGameEvent>* a_source) override;
    RE::BSEventNotifyControl ProcessEvent(
        const RE::MenuOpenCloseEvent* a_event,
        RE::BSTEventSource<RE::MenuOpenCloseEvent>* a_source) override;

    RE::BSEventNotifyControl ProcessEvent(
        const RE::BGSActorCellEvent* a_event,
        RE::BSTEventSource<RE::BGSActorCellEvent>* a_source) override;

private:
    Module1_CrashContext() = default;
};

} // namespace miin
