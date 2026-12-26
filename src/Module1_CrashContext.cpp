#include "PCH.h"
#include "Module1_CrashContext.h"

#include "DiagnosticCore.h"
#include "Module5_HangDump.h"
#include "Module6_FrameProfiler.h"
#include "miin/format.hpp"

namespace miin {

namespace {
    // Push one breadcrumb into the Core ring. Event-thread context (engine calls OK here).
    void pushCrumb(Crumb a_kind, std::uint16_t a_flag, std::uint32_t a_formId,
                   std::uint32_t a_aux, const char* a_name) noexcept {
        Breadcrumb b{};
        b.tick = ::GetTickCount64();
        b.threadId = ::GetCurrentThreadId();
        b.kind = static_cast<std::uint16_t>(a_kind);
        b.flag = a_flag;
        b.formId = a_formId;
        b.aux = a_aux;
        if (a_name) {
            setName(b.name, a_name);
        }
        auto& core = DiagnosticCore::Get();
        if (a_kind == Crumb::CellAttach || a_kind == Crumb::CellDetach) {
            core.attaches.push(b);
        } else {
            core.ring.push(b);
        }
    }

    void fillPluginNames() noexcept {
        auto* data = RE::TESDataHandler::GetSingleton();
        auto& names = DiagnosticCore::Get().plugins;
        if (!data || names.ready.load(std::memory_order_relaxed)) {
            return;
        }
        const auto put = [](auto& a_table, std::size_t a_max, const RE::TESFile* const* a_files, std::size_t a_count) {
            std::size_t n = 0;
            for (std::size_t i = 0; a_files && i < a_count && i < a_max; ++i) {
                if (a_files[i]) {
                    copyName(a_table[i], a_files[i]->fileName);
                    ++n;
                }
            }
            return n;
        };
        const auto full = put(names.full, 254, data->GetLoadedMods(), data->GetLoadedModCount());
        const auto light = put(names.light, 4096, data->GetLoadedLightMods(), data->GetLoadedLightModCount());
        names.ready.store(true, std::memory_order_release);
        logger::info("Miin M1: names of {} full and {} light plugins kept for reports", full, light);
    }

    // Walk the stack from the CRASH's own registers, so the first entry is the crash and no handler frame is in it.
    // (RtlCaptureStackBackTrace can return nothing on a real crash.) Windows does
    // the same lookups to dispatch the exception, so this adds no new lock risk. A bad stack ends the walk.
    std::size_t unwindFrom(const CONTEXT& a_ctx, std::uint64_t* a_out, std::size_t a_max, bool& a_cut) noexcept {
        static CONTEXT s_ctx;   // 1.2 KB: not on what may be the last pages of an overflowed stack
        std::size_t n = 0;
        __try {
            s_ctx = a_ctx;
            while (n < a_max && s_ctx.Rip) {
                a_out[n++] = s_ctx.Rip;
                const DWORD64 rsp = s_ctx.Rsp;
                DWORD64 base = 0, frame = 0;
                PVOID handler = nullptr;
                if (auto* fn = ::RtlLookupFunctionEntry(s_ctx.Rip, &base, nullptr)) {
                    ::RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, s_ctx.Rip, fn, &s_ctx, &handler, &frame, nullptr);
                } else {   // a leaf function: the return address is on top
                    s_ctx.Rip = *reinterpret_cast<const DWORD64*>(s_ctx.Rsp);
                    s_ctx.Rsp += 8;
                }
                if (s_ctx.Rsp <= rsp) {
                    break;
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            a_cut = true;
        }
        return n;
    }

    bool gameClosing() noexcept {
        __try {
            const auto* p = DiagnosticCore::Get().closing.load(std::memory_order_acquire);
            return p && *reinterpret_cast<const volatile std::uint8_t*>(p) == 1;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    bool isGame(const ModuleRange& m) noexcept { return m.base == DiagnosticCore::Get().exeBase(); }

    void crashLine(const char* a_s) noexcept { DiagnosticCore::Get().writeLine(a_s); }
}

Module1_CrashContext& Module1_CrashContext::Get() noexcept {
    static Module1_CrashContext s_mod;
    return s_mod;
}

void Module1_CrashContext::onDataLoaded() noexcept {
    if (auto* holder = RE::ScriptEventSourceHolder::GetSingleton()) {
        holder->AddEventSink<RE::TESCellAttachDetachEvent>(this);
        holder->AddEventSink<RE::TESCellFullyLoadedEvent>(this);
        holder->AddEventSink<RE::TESActivateEvent>(this);
        holder->AddEventSink<RE::TESLoadGameEvent>(this);
        logger::info("Miin M1: cell attach/detach + fully-loaded + activate + load-game sinks registered");
    }
    if (auto* ui = RE::UI::GetSingleton()) {
        ui->AddEventSink<RE::MenuOpenCloseEvent>(this);
        logger::info("Miin M1: MenuOpenCloseEvent sink registered");
    }
    if (auto* player = RE::PlayerCharacter::GetSingleton()) {
        player->AsBGSActorCellEventSource()->AddEventSink(this);
        logger::info("Miin M1: player cell sink registered");
    }
    fillPluginNames();
    if (const auto* game = RE::Main::GetSingleton()) {
        DiagnosticCore::Get().closing.store(&game->quitGame, std::memory_order_release);
    }
}

RE::BSEventNotifyControl Module1_CrashContext::ProcessEvent(
    const RE::TESCellAttachDetachEvent* a_event,
    RE::BSTEventSource<RE::TESCellAttachDetachEvent>*) {
    if (a_event) {
        std::uint32_t formId = 0;
        const char* edid = nullptr;
        if (a_event->reference) {
            formId = a_event->reference->GetFormID();
            if (auto* cell = a_event->reference->GetParentCell()) {
                edid = cell->GetFormEditorID();
            }
        }
        pushCrumb(a_event->attached ? Crumb::CellAttach : Crumb::CellDetach,
                  a_event->attached ? 1 : 0, formId, 0, edid);
    }
    return RE::BSEventNotifyControl::kContinue;
}

RE::BSEventNotifyControl Module1_CrashContext::ProcessEvent(
    const RE::TESCellFullyLoadedEvent* a_event,
    RE::BSTEventSource<RE::TESCellFullyLoadedEvent>*) {
    if (a_event && a_event->cell) {
        pushCrumb(Crumb::CellLoaded, 0, a_event->cell->GetFormID(), 0,
                  a_event->cell->GetFormEditorID());
    }
    return RE::BSEventNotifyControl::kContinue;
}

RE::BSEventNotifyControl Module1_CrashContext::ProcessEvent(
    const RE::TESActivateEvent* a_event,
    RE::BSTEventSource<RE::TESActivateEvent>*) {
    if (a_event && a_event->objectActivated) {
        const std::uint32_t actor =
            a_event->actionRef ? a_event->actionRef->GetFormID() : 0;
        pushCrumb(Crumb::Activate, 0, a_event->objectActivated->GetFormID(), actor,
                  a_event->objectActivated->GetName());
    }
    return RE::BSEventNotifyControl::kContinue;
}

RE::BSEventNotifyControl Module1_CrashContext::ProcessEvent(
    const RE::TESLoadGameEvent*,
    RE::BSTEventSource<RE::TESLoadGameEvent>*) {
    // Timeline MARKER, not a reset: pre-load crumbs stay in the ring (resetting an MPSC ring
    // under live producers is racy; the marker gives triage the reload boundary instead).
    pushCrumb(Crumb::LoadGame, 0, 0, 0, "load-boundary");
    return RE::BSEventNotifyControl::kContinue;
}

RE::BSEventNotifyControl Module1_CrashContext::ProcessEvent(
    const RE::MenuOpenCloseEvent* a_event,
    RE::BSTEventSource<RE::MenuOpenCloseEvent>*) {
    if (a_event) {
        pushCrumb(a_event->opening ? Crumb::MenuOpen : Crumb::MenuClose,
                  a_event->opening ? 1 : 0, 0, 0, a_event->menuName.c_str());
        if (a_event->menuName == RE::LoadingMenu::MENU_NAME) {   // load awareness for M5's stall watch
            Module5_HangDump::Get().noteLoading(a_event->opening);
            Breadcrumb l{};
            l.tick = ::GetTickCount64();
            l.kind = static_cast<std::uint16_t>(a_event->opening ? Crumb::MenuOpen : Crumb::MenuClose);
            DiagnosticCore::Get().loads.push(l);
        } else if (a_event->opening && a_event->menuName == RE::MainMenu::MENU_NAME) {   // back to the title screen: no cell
            Place p{};
            p.tick = ::GetTickCount64();
            copyName(p.name, "the main menu");
            DiagnosticCore::Get().places.push(p);
        }
    }
    return RE::BSEventNotifyControl::kContinue;
}

RE::BSEventNotifyControl Module1_CrashContext::ProcessEvent(
    const RE::BGSActorCellEvent* a_event,
    RE::BSTEventSource<RE::BGSActorCellEvent>*) {
    if (a_event && a_event->flags == RE::BGSActorCellEvent::CellFlag::kEnter) {
        Place p{};
        p.tick = ::GetTickCount64();
        p.formId = a_event->cellID;
        const char* name = nullptr;
        if (auto* cell = RE::TESForm::LookupByID<RE::TESObjectCELL>(a_event->cellID)) {
            p.exterior = cell->IsExteriorCell() ? 1 : 0;
            name = cell->GetName();
            const char* edid = cell->GetFormEditorID();
            const bool unnamed = !name || !*name;
            if (unnamed && edid && *edid && std::string_view(edid) != "Wilderness") {
                name = edid;
            } else if (unnamed && p.exterior) {
                const auto* world = cell->GetRuntimeData().worldSpace;
                name = world ? world->GetName() : nullptr;
            }
        }
        copyName(p.name, name && *name ? name : "an unnamed cell");
        DiagnosticCore::Get().places.push(p);
    }
    return RE::BSEventNotifyControl::kContinue;
}

void Module1_CrashContext::onCrash(EXCEPTION_POINTERS* a_xp) noexcept {
    // Statics only: no heap on the fault path, and after a stack overflow almost no stack either.
    static Breadcrumb s_crumbs[DiagnosticCore::kTimelineMax];
    static Breadcrumb s_x[DiagnosticCore::kRingCapacity];
    static Breadcrumb s_y[DiagnosticCore::kAttachCapacity];
    static Breadcrumb s_loads[4];
    static Place s_places[4];
    static std::uint64_t frames[64];
    static char sl[384];
    auto& core = DiagnosticCore::Get();
    const ReportCtx ctx = core.reportCtx(&crashLine);
    const auto* rec = a_xp ? a_xp->ExceptionRecord : nullptr;
    const std::uint64_t at = rec ? reinterpret_cast<std::uint64_t>(rec->ExceptionAddress) : 0;
    {
        SYSTEMTIME lt;
        ::GetLocalTime(&lt);
        Appender a(sl, sizeof(sl));
        a.str("When:        ");
        padded(a, lt.wYear, 4); a.ch('-'); padded(a, lt.wMonth, 2); a.ch('-'); padded(a, lt.wDay, 2); a.ch(' ');
        padded(a, lt.wHour, 2); a.ch(':'); padded(a, lt.wMinute, 2); a.ch(':'); padded(a, lt.wSecond, 2);
        a.finish();
        core.writeLine(sl);
    }
    if (rec) {
        Appender a(sl, sizeof(sl));
        a.str("What:        ");
        a.str(crashKind(rec->ExceptionCode));
        if (rec->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && rec->NumberParameters >= 2) {
            const auto op = rec->ExceptionInformation[0];
            const std::uint64_t target = rec->ExceptionInformation[1];
            a.str(op == 1 ? ", writing to " : op == 8 ? ", running code at " : ", reading ");
            a.hex(target, target >> 32 ? 16 : 8);
            if (target < 0x10000) {
                a.str(" (close to zero: usually an empty pointer)");
            }
        }
        a.finish();
        core.writeLine(sl);
        Appender w(sl, sizeof(sl));
        w.str("Where:       ");
        appendAddr(w, ctx, at);
        const auto mainTid = Module6_FrameProfiler::Get().mainThreadId();
        if (mainTid) {
            w.str(mainTid == ::GetCurrentThreadId() ? ", on the game's main thread" : ", on a background thread");
        }
        w.finish();
        core.writeLine(sl);
    }
    // The mod, and whether this crash is an old acquaintance. A crash inside Windows is known by its first caller outside,
    // and that needs the walk, so it waits until everything that needs none is written.
    static char s_place[96], s_build[24];
    const auto seen = [&](const ModuleRange& m, std::uint64_t a_spot, bool a_caller) {
        Appender p(s_place, sizeof(s_place));
        appendAddr(p, ctx, a_spot);
        p.finish();
        Appender b(s_build, sizeof(s_build));
        appendBuild(b, m);
        b.finish();
        Appender a(sl, sizeof(sl));
        if (writeSeen(a, core.history, s_place, s_build, a_caller)) {
            a.finish();
            core.writeLine(sl);
        }
    };
    const auto* here = ctx.modules && at ? ctx.modules->find(at) : nullptr;
    const bool known = here && !here->system;
    if (known) {
        if (!isGame(*here) && (here->mod[0] || here->plugin[0] || here->version[0])) {
            Appender a(sl, sizeof(sl));
            a.str(here->mod[0] ? "Mod:         " : here->plugin[0] ? "Plugin:      " : "File:        ");
            a.str(here->mod[0] ? here->mod : here->plugin[0] ? here->plugin : here->name);
            if (here->version[0]) {
                a.str(", version ");
                a.str(here->version);
            }
            a.finish();
            core.writeLine(sl);
        }
        seen(*here, at, false);
    }
    if (gameClosing()) {
        core.writeLine("Closing:     yes, the game was already shutting down");
    }
    const std::size_t n = core.timeline(s_crumbs, s_x, s_y);
    const std::size_t pn = core.places.snapshot(s_places, 4);
    const std::size_t ln = core.loads.snapshot(s_loads, 4);
    writeSummary(ctx, s_crumbs, n, s_places, pn, s_loads, ln);

    core.writeLine("--- What happened before the crash (oldest first) ---");
    writeTimeline(ctx, s_crumbs, n, 40);

    core.writeLine("--- Code that was running (crash first, then its callers) ---");
    bool cut = false;
    const std::size_t got = a_xp && a_xp->ContextRecord ? unwindFrom(*a_xp->ContextRecord, frames, 64, cut) : 0;
    const auto exeBase = core.exeBase();  // cached; no loader lock on the fault path
    for (std::size_t i = 0; i < got;) {
        std::size_t j = i + 1;
        while (j < got && frames[j] == frames[i]) ++j;
        Appender a(sl, sizeof(sl));
        a.str("  ");
        appendAddr(a, ctx, frames[i]);
        if (j - i > 1) {
            a.str("  x");
            a.dec(j - i);
            if (j == 64) a.str(" or more");
        }
        i = j;
        a.finish();
        core.writeLine(sl);
    }
    if (cut && got > 1) {
        core.writeLine("  (the list ends here because the stack could not be read any further)");
    }
    if (ctx.modules && got) {   // the owner of each file above, once; Windows' own files are left out
        const ModuleRange* by = known ? here : nullptr;
        std::uint64_t spot = at;
        for (std::size_t i = 0; i < got && !by; ++i) {
            const auto* f = ctx.modules->find(frames[i]);
            if (f && !f->system) {
                by = f;
                spot = frames[i];
            }
        }
        bool head = false;
        for (std::size_t i = 0; i < got; ++i) {
            const auto* m = ctx.modules->find(frames[i]);
            bool skip = !m || m->system;
            for (std::size_t j = 0; j < i && !skip; ++j) skip = ctx.modules->find(frames[j]) == m;
            if (skip) continue;
            if (!head) {
                head = true;
                core.writeLine(kOwnerHead.data());
            }
            Appender a(sl, sizeof(sl));
            a.str("  ");
            appendOwner(a, *m, isGame(*m));
            a.finish();
            core.writeLine(sl);
        }
        if (by) {
            Appender a(sl, sizeof(sl));
            a.str(kGoesBy.data());
            appendAddr(a, ctx, spot);
            a.finish();
            core.writeLine(sl);
            if (!known) seen(*by, spot, true);
        }
    }
    // RSP manual-scan fallback : when the unwinder
    // returns nothing (broken unwind info at the fault), scan stack qwords for values that
    // land inside the exe image — return-address CANDIDATES, not a true unwind, but enough
    // to place the fault. Bounded: one VirtualQuery'd region, <=0x4000 bytes, <=24 hits.
    if (got <= 1 && a_xp && a_xp->ContextRecord) {
        core.writeLine("  (its callers could not be read; game code found on the stack, not all of it real callers:)");
        const auto rip = static_cast<std::uint64_t>(a_xp->ContextRecord->Rip);
        {
            Appender a(sl, sizeof(sl));
            a.str("  rip=");
            a.hex(rip, 16);
            if (core.inExeImage(rip)) {
                a.str("  SkyrimSE.exe+");
                a.hex(rip - exeBase, 8);
            }
            a.finish();
            core.writeLine(sl);
        }
        const auto rsp = static_cast<std::uintptr_t>(a_xp->ContextRecord->Rsp);
        MEMORY_BASIC_INFORMATION mbi{};
        if (::VirtualQuery(reinterpret_cast<LPCVOID>(rsp), &mbi, sizeof(mbi)) == sizeof(mbi) &&
            mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS))) {
            const auto regionEnd =
                reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
            const auto scanEnd = (regionEnd < rsp + 0x4000) ? regionEnd : rsp + 0x4000;
            int shown = 0;
            for (std::uintptr_t p = rsp; p + 8 <= scanEnd && shown < 24; p += 8) {
                const auto v = *reinterpret_cast<const std::uintptr_t*>(p);
                if (core.inExeImage(v)) {
                    Appender a(sl, sizeof(sl));
                    a.str("  [rsp+");
                    a.hex(p - rsp, 4);
                    a.str("] SkyrimSE.exe+");
                    a.hex(static_cast<std::uint64_t>(v) - exeBase, 8);
                    a.finish();
                    core.writeLine(sl);
                    ++shown;
                }
            }
        }
    }
}

} // namespace miin
