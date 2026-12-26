#include "PCH.h"

#include "DiagnosticCore.h"
#include "Module1_CrashContext.h"
#include "Module4_NearMiss.h"
#include "Module5_HangDump.h"
#include "Module6_FrameProfiler.h"
#include "Module7_PapyrusAlerts.h"
#include "SymbolPass.h"
// Your own modules: put registerLocalModules(DiagnosticCore&) in src/LocalModules.h and their sources in local.cmake.
#if __has_include("LocalModules.h")
#include "LocalModules.h"
#define MIIN_LOCAL_MODULES 1
#endif

#include <filesystem>
#include <set>
#include <sstream>
#include <thread>
#include <spdlog/sinks/basic_file_sink.h>

namespace {
    // Miin.ini is re-read when it changes while the game runs. Only these keys apply live (each module's
    // onConfigReload says why); a change to any other key is logged as taking effect at the next launch.
    const std::set<std::string> kLiveKeys = {
        "hangdumpkey", "stalldumpmax", "stalllogmax", "hitchlogmax", "stallsamplems", "stallsamplemax",
        "framehitchms", "papyrusalertsnotify", "papyrusalertswarnings", "papyrusalertsrepeatsec",
#ifdef MIIN_LOCAL_LIVE_KEYS
        MIIN_LOCAL_LIVE_KEYS
#endif
    };

    miin::ini::FlatMap g_loadedIni;   // what the modules read at kPostLoad: the watcher's first baseline

    // Polls every 2 s (a directory change notification would not see through MO2's virtual file system reliably) and
    // compares the file's CONTENT, not its size and write time. A change is applied once two reads 0.5 s
    // apart agree. A file that cannot be read right now (missing, locked by an editor) is retried, never taken as empty,
    // so deleting Miin.ini keeps the current values. The first pass compares against what the modules actually
    // loaded, so an edit saved between kPostLoad and the watcher's start is not lost. Known: an editor that writes
    // the file in two separate saves more than 0.5 s apart is applied in two steps.
    void ConfigWatch() noexcept {
        try {
            auto& core = miin::DiagnosticCore::Get();
            auto prev = g_loadedIni;
            std::string lastRaw;
            bool haveRaw = false;
            for (bool first = true;; first = false) {
                if (!first) {
                    ::Sleep(2000);
                }
                if (core.fatalInProgress()) {
                    continue;   // the game may survive a predicted end
                }
                std::string raw;
                if (!miin::ini::readRaw(raw) || (haveRaw && raw == lastRaw)) {
                    continue;
                }
                ::Sleep(500);
                std::string again;
                if (!miin::ini::readRaw(again) || again != raw) {
                    continue;   // still being written; lastRaw is unchanged, so the next poll retries
                }
                lastRaw = std::move(raw);
                haveRaw = true;
                std::istringstream in(lastRaw);
                auto now = miin::ini::parseFlat(in);
                std::set<std::string> keys;
                for (const auto& [k, v] : prev) keys.insert(k);
                for (const auto& [k, v] : now) keys.insert(k);
                bool live = false;
                for (const auto& k : keys) {
                    const auto a = prev.find(k);
                    const auto b = now.find(k);
                    const std::string ov = a == prev.end() ? "(unset)" : a->second;
                    const std::string nv = b == now.end() ? "(unset)" : b->second;
                    if (ov == nv) {
                        continue;
                    }
                    const bool isLive = kLiveKeys.contains(k);
                    live = live || isLive;
                    logger::info("Miin: Miin.ini {} {} -> {} ({})", k, ov, nv, isLive ? "applied now" : "takes effect at the next launch");
                }
                if (live && !core.onConfigReload(now)) {
                    haveRaw = false;   // not everything was applied: read and apply again
                    continue;
                }
                prev = std::move(now);
            }
        } catch (...) {
            try {   // the logger itself must not throw out of a noexcept function
                logger::warn("Miin: the Miin.ini watcher stopped after an error; changes now need a relaunch");
            } catch (...) {
            }
        }
    }
}  // namespace

// ─────────────────────────────────────────────────────────────────────────────
//  Miin: in-process diagnostics for Skyrim. This file is the SKSE side: it registers the modules and passes them
//  SKSE's messages. The ring, the formatter and the report text are engine-independent and tested offline (test/).
// ─────────────────────────────────────────────────────────────────────────────

static void InitializeLogging() {
    auto path = SKSE::log::log_directory();
    if (!path) {
        return;
    }
    *path /= "Miin.log";
    auto sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(path->string(), true);
    auto log = std::make_shared<spdlog::logger>("global log", std::move(sink));
    log->set_level(spdlog::level::info);
    log->flush_on(spdlog::level::info);
    spdlog::set_default_logger(std::move(log));
}

SKSEPluginInfo(
    .Version              = { MIIN_MAJOR, MIIN_MINOR, MIIN_PATCH, 0 },
    .Name                 = "Miin",
    .Author               = "Vahlok",
    .RuntimeCompatibility = SKSE::VersionIndependence::AddressLibrary)

SKSEPluginLoad(const SKSE::LoadInterface* a_skse) {
    InitializeLogging();
    SKSE::Init(a_skse);
    const auto v = SKSEPlugin_Version.GetVersion();
    logger::info("Miin {}.{}.{} loading", v.major(), v.minor(), v.patch());

    auto& core = miin::DiagnosticCore::Get();
    core.registerModule(&miin::Module1_CrashContext::Get());
    core.registerModule(&miin::Module4_NearMiss::Get());       // opt-in; first-chance AV monitor
    core.registerModule(&miin::Module6_FrameProfiler::Get());  // on by default; Main::Update hitch profiler
    core.registerModule(&miin::Module5_HangDump::Get());       // on by default; after M6: it asks whether M6's hook went in
    core.registerModule(&miin::Module7_PapyrusAlerts::Get());  // opt-in; VM LogEvent sink -> Miin_papyrus.jsonl + HUD
#ifdef MIIN_LOCAL_MODULES
    miin::registerLocalModules(core);
#endif
    core.preOpenLog();  // open the raw crash-log HANDLE before anything can crash

    SKSE::GetMessagingInterface()->RegisterListener([](SKSE::MessagingInterface::Message* a_msg) {
        if (!a_msg) {
            return;
        }
        auto& c = miin::DiagnosticCore::Get();
        switch (a_msg->type) {
            case SKSE::MessagingInterface::kPostLoad:
                c.buildModules();
                c.installExceptionChain();
                g_loadedIni = miin::ini::readFlat();   // the reload watcher's baseline
                c.onPostLoad();
                {
                    std::string on, off;   // from the modules themselves, so this line cannot go stale
                    for (std::size_t i = 0; i < c.moduleCount(); ++i) {
                        auto& s = c.module(i)->enabled() ? on : off;
                        s += s.empty() ? "" : ", ";
                        s += c.module(i)->name();
                    }
                    logger::info("Miin: on: {}; off: {}", on, off.empty() ? "none" : off);
                }
                break;
            case SKSE::MessagingInterface::kDataLoaded:
                c.buildModules();           // DLLs that loaded late
                c.onDataLoaded();           // modules install engine event sinks
                c.verifyChain();            // the game replaces the filter during startup: take it back
                miin::nameKeptReport();     // function names for the previous launch's crash report
                // live Miin.ini reload, on unless ConfigReload=0.
                if (!miin::ini::falsy(g_loadedIni, "configreload")) {
                    try {   // a thread-creation failure must not throw across the SKSE callback
                        std::thread(ConfigWatch).detach();
                        logger::info("Miin: watching Miin.ini for live changes (ConfigReload=0 turns this off)");
                    } catch (...) {
                    }
                }
                break;
            case SKSE::MessagingInterface::kPostLoadGame:
            case SKSE::MessagingInterface::kNewGame:
                c.onGameLoaded();
                break;
            default:
                break;
        }
    });

    return true;
}

// Miin's published read interface for other plugins. Writes UTF-8 JSON into a_buf
// (a_len bytes, NUL-terminated):
//   {"api":1,"plugin":"Miin","version":"0.1.8","modules":[{"name","enabled","poisoned","stats":{...}}...]}
// Returns the length the JSON needs, excluding the NUL; when that is >= a_len nothing usable was written (byte 0 is
// cleared) and the caller retries with a larger buffer; -1 if building it threw. Safe on any thread: modules are
// registered before any caller exists, and stats are relaxed atomic loads. Never call it from a crash handler.
extern "C" __declspec(dllexport) int Miin_Stats(char* a_buf, int a_len)
{
    try {
        const auto& core = miin::DiagnosticCore::Get();
        // the version comes from SKSEPluginInfo's own declaration, so a bump can't leave this stale.
        const auto v = SKSEPlugin_Version.GetVersion();
        std::string out = std::format(R"({{"api":1,"plugin":"Miin","version":"{}.{}.{}")", v.major(), v.minor(), v.patch());
        // while the fatal handler runs it may be poisoning a slot whose object is corrupt; calling into
        // modules then could fault this thread too. Report that and stop.
        if (core.fatalInProgress()) {
            out += R"(,"fatalInProgress":true,"modules":[]})";
        } else {
            out += R"(,"modules":[)";
            for (std::size_t i = 0; i < core.moduleCount(); ++i) {
                const auto* mod = core.module(i);
                if (!mod) continue;
                if (out.back() == '}') out += ',';
                // a poisoned slot faulted inside its own callback; never call into it again.
                if (core.modulePoisoned(i)) {
                    out += std::format(R"({{"slot":{},"poisoned":true}})", i);
                    continue;
                }
                out += std::format(R"({{"name":"{}","enabled":{},"poisoned":false,"stats":{{)", mod->name(),
                                   mod->enabled() ? "true" : "false");
                mod->appendStats(out);
                out += "}}";
            }
            out += "]}";
        }
        if (a_buf && a_len > 0 && out.size() < static_cast<std::size_t>(a_len)) {
            std::memcpy(a_buf, out.c_str(), out.size() + 1);
        } else if (a_buf && a_len > 0) {
            a_buf[0] = '\0';
        }
        return static_cast<int>(out.size());
    } catch (...) {
        if (a_buf && a_len > 0) a_buf[0] = '\0';
        return -1;
    }
}
