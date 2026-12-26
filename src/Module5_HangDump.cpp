#include "PCH.h"
#include "Module5_HangDump.h"

#include <algorithm>

#include "DiagnosticCore.h"
#include "MiinIni.h"
#include "Module6_FrameProfiler.h"
#include "miin/format.hpp"
#include "miin/record.hpp"
#include "miin/heartbeat.hpp"

#include <TlHelp32.h>

#include <filesystem>
#include <thread>

namespace miin {

namespace {
    // ── INI: HangDump=1 + HangDumpKey=<dec|0xHEX> ──
    struct M5Cfg {
        bool enabled = true;
        std::uint32_t vk = 0x7A;  // VK_F11
    };
    M5Cfg readM5Cfg() {
        M5Cfg c;
        const auto ini = miin::ini::readFlat();
        c.enabled = miin::ini::flag(ini, "hangdump", true);
        c.vk = static_cast<std::uint32_t>(miin::ini::number(ini, "hangdumpkey", 0x7A));
        return c;
    }

    // ── the dump log: a PRE-OPENED raw append HANDLE ────────────────
    // The write phase must not touch the CRT heap / iostream / spdlog: the freeze being
    // dumped may BE a deadlock holding those locks (two threads waiting for
    // each other), and a blocked watchdog writes nothing — silently, in the tool's headline
    // scenario. Opened once at watchdog start (heap fine there), then Appender + WriteFile.
    HANDLE g_dumpLog = INVALID_HANDLE_VALUE;

    void rawWrite(const char* s, std::size_t n) noexcept {
        DWORD w = 0;
        ::WriteFile(g_dumpLog, s, static_cast<DWORD>(n), &w, nullptr);
    }
    void rawLine(const char* s) noexcept {
        std::size_t n = 0;
        while (s[n]) ++n;
        rawWrite(s, n);
        rawWrite("\r\n", 2);
    }

    // ── wall clock + the stall log (same heap-free rules as the dump log) ──
    // Epoch ms from the kernel's system time: no CRT, no heap. Lets a log reader such as Oculory place a dump or stall on one clock
    // (a tick alone restarts every boot, so it cannot be anchored after the fact).
    std::uint64_t wallMs() noexcept {
        FILETIME ft;
        ::GetSystemTimeAsFileTime(&ft);
        const std::uint64_t t = (static_cast<std::uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
        return (t - 116444736000000000ull) / 10000ull;
    }

    // ── the heartbeat MiinWatch.exe reads (miin/heartbeat.hpp). Created at arming (heap fine there),
    //    written heap-free by the watchdog every poll. ──
    Heartbeat* g_hb = nullptr;
    bool g_hbInStall = false, g_hbLoading = false;
    std::uint64_t g_hbStallNo = 0, g_hbStallFrom = 0;

    void heartbeatOpen(std::uint64_t a_stallMs, std::uint64_t a_loadStallMs) noexcept {
        wchar_t name[64];
        heartbeatName(name, 64, ::GetCurrentProcessId());
        HANDLE m = ::CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(Heartbeat), name);
        if (!m) return;
        if (::GetLastError() == ERROR_ALREADY_EXISTS) {   // never write into someone else's object
            ::CloseHandle(m);
            return;
        }
        void* v = ::MapViewOfFile(m, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Heartbeat));
        if (!v) { ::CloseHandle(m); return; }   // the mapping handle stays open for the process lifetime otherwise
        g_hb = static_cast<Heartbeat*>(v);      // zero-filled by the OS
        g_hb->pid.store(::GetCurrentProcessId());
        g_hb->stallMs.store(a_stallMs);
        g_hb->loadStallMs.store(a_loadStallMs);
        FILETIME c{}, e{}, k{}, u{};
        if (::GetProcessTimes(::GetCurrentProcess(), &c, &e, &k, &u)) {
            g_hb->createTime.store((static_cast<std::uint64_t>(c.dwHighDateTime) << 32) | c.dwLowDateTime);
        }
        g_hb->version.store(kHeartbeatVersion);
        g_hb->magic.store(kHeartbeatMagic);     // last: a reader trusts nothing before the magic
    }

    HANDLE g_stallLog = INVALID_HANDLE_VALUE;
    HANDLE g_statsCsv = INVALID_HANDLE_VALUE;
    HWND   g_gameWnd = nullptr;   // cached at kDataLoaded; tags whether the game had focus when frames stopped

    void pad(Appender& a, std::uint64_t v, int width) noexcept {
        char d[8];
        for (int i = width - 1; i >= 0; --i) { d[i] = static_cast<char>('0' + v % 10); v /= 10; }
        for (int i = 0; i < width; ++i) a.ch(d[i]);
    }

    // One stall-log line: "[YYYY-MM-DD HH:MM:SS.mmm] [info] Miin <text> tick=<t> wall=<w>". The stamp is the
    // spdlog shape Oculory already parses; tick/wall make it exact on the shared clock.
    void stallLine(const char* a_text) noexcept {
        if (g_stallLog == INVALID_HANDLE_VALUE) {
            return;
        }
        SYSTEMTIME lt;
        ::GetLocalTime(&lt);
        char line[320];   // room for a 200-byte text + prefix + tick + wall
        Appender a(line, sizeof(line));
        a.ch('['); pad(a, lt.wYear, 4); a.ch('-'); pad(a, lt.wMonth, 2); a.ch('-'); pad(a, lt.wDay, 2); a.ch(' ');
        pad(a, lt.wHour, 2); a.ch(':'); pad(a, lt.wMinute, 2); a.ch(':'); pad(a, lt.wSecond, 2); a.ch('.');
        pad(a, lt.wMilliseconds, 3);
        a.str("] [info] Miin ");
        a.str(a_text);
        a.str(" tick=");
        a.dec(::GetTickCount64());
        a.str(" wall=");
        a.dec(wallMs());
        const std::size_t n = a.finish() < sizeof(line) ? a.len() : sizeof(line) - 1;
        DWORD w = 0;
        ::WriteFile(g_stallLog, line, static_cast<DWORD>(n), &w, nullptr);
        ::WriteFile(g_stallLog, "\r\n", 2, &w, nullptr);
    }

    HANDLE openRotated(const wchar_t* a_name) {   // heap fine: called once at watchdog start
        auto dir = SKSE::log::log_directory();
        if (!dir) {
            return INVALID_HANDLE_VALUE;
        }
        const auto path = (*dir / a_name).wstring();
        WIN32_FILE_ATTRIBUTE_DATA fad{};
        if (::GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) {
            const ULONGLONG sz = (static_cast<ULONGLONG>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
            if (sz > 8ull * 1024 * 1024) {
                ::DeleteFileW(path.c_str());
            }
        }
        return ::CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr, OPEN_ALWAYS,
                             FILE_ATTRIBUTE_NORMAL, nullptr);
    }

    // ── module table (built BEFORE any thread is suspended; resolve holds no loader lock) ──
    struct ModEntry {
        std::uint64_t base = 0;
        std::uint64_t size = 0;
        char name[64]{};
    };
    constexpr std::size_t kMaxMods = 768;
    constexpr std::size_t kMaxThreads = 512;

    // File-scope statics: only the single watchdog thread ever calls doDump(), serially,
    // so no synchronization is needed and we avoid large stack frames / heap in the walk.
    ModEntry g_mods[kMaxMods];
    std::size_t g_modCount = 0;

    struct ThreadRip {
        std::uint32_t tid = 0;
        std::uint64_t rip = 0;
        bool suspended_ok = false;
    };
    ThreadRip g_rips[kMaxThreads];
    std::size_t g_ripCount = 0;

    void buildModuleTable() noexcept {
        g_modCount = 0;
        HANDLE snap = ::CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32,
                                                 ::GetCurrentProcessId());
        if (snap == INVALID_HANDLE_VALUE) {
            return;
        }
        MODULEENTRY32W me{};
        me.dwSize = sizeof(me);
        if (::Module32FirstW(snap, &me)) {
            do {
                if (g_modCount >= kMaxMods) {
                    break;
                }
                ModEntry& e = g_mods[g_modCount];
                e.base = reinterpret_cast<std::uint64_t>(me.modBaseAddr);
                e.size = me.modBaseSize;
                // narrow the wide module name into the fixed buffer
                std::size_t k = 0;
                for (; k + 1 < sizeof(e.name) && me.szModule[k]; ++k) {
                    e.name[k] = static_cast<char>(me.szModule[k]);
                }
                e.name[k] = '\0';
                ++g_modCount;
            } while (::Module32NextW(snap, &me));
        }
        ::CloseHandle(snap);
    }

    // Resolve an address to "<module>+<hexoffset>" or a raw hex address. No allocation.
    void resolveAddr(std::uint64_t addr, char* out, std::size_t cap) noexcept {
        for (std::size_t i = 0; i < g_modCount; ++i) {
            const ModEntry& e = g_mods[i];
            if (addr >= e.base && addr < e.base + e.size) {
                Appender a(out, cap);
                a.str(e.name);
                a.ch('+');
                a.hex(addr - e.base, 8);
                a.finish();
                return;
            }
        }
        Appender a(out, cap);
        a.hex(addr, 16);
        a.finish();
    }

    // Suspend every OTHER thread one at a time, capture Rip, resume. NEVER allocates while a
    // thread is suspended (so a thread holding the heap/loader lock cannot deadlock the dump):
    // the only call between Suspend and Resume is GetThreadContext.
    void walkThreads() noexcept {
        g_ripCount = 0;
        const DWORD pid = ::GetCurrentProcessId();
        const DWORD cur = ::GetCurrentThreadId();
        HANDLE snap = ::CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (snap == INVALID_HANDLE_VALUE) {
            return;
        }
        THREADENTRY32 te{};
        te.dwSize = sizeof(te);
        if (::Thread32First(snap, &te)) {
            do {
                if (te.th32OwnerProcessID != pid || te.th32ThreadID == cur) {
                    continue;
                }
                if (g_ripCount >= kMaxThreads) {
                    break;
                }
                ThreadRip& r = g_rips[g_ripCount];
                r.tid = te.th32ThreadID;
                r.rip = 0;
                r.suspended_ok = false;
                HANDLE h = ::OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, te.th32ThreadID);
                if (h) {
                    if (::SuspendThread(h) != static_cast<DWORD>(-1)) {
                        alignas(16) CONTEXT ctx{};  // x64 GetThreadContext requires 16-byte alignment
                        ctx.ContextFlags = CONTEXT_CONTROL;
                        if (::GetThreadContext(h, &ctx)) {
                            r.rip = ctx.Rip;
                            r.suspended_ok = true;
                        }
                        ::ResumeThread(h);  // resume BEFORE any further allocation/handle work
                    }
                    ::CloseHandle(h);
                }
                ++g_ripCount;
            } while (::Thread32Next(snap, &te));
        }
        ::CloseHandle(snap);
    }
}  // namespace

Module5_HangDump& Module5_HangDump::Get() noexcept {
    static Module5_HangDump s_mod;
    return s_mod;
}

bool Module5_HangDump::enabled() const noexcept {
    // The watchdog thread serves BOTH M5's hang dump and M6's periodic frame-trace export. The Core only
    // dispatches onDataLoaded() to an enabled() module, so report enabled if EITHER is wanted -- else a
    // HangDump=0 + FrameTraceSec>0 config would never spin the thread. (M6::onPostLoad has set its
    // interval before any onDataLoaded runs.) The hotkey/trigger path inside the loop still gates on the
    // raw HangDump flag, so it stays off when HangDump=0.
    return m_enabled.load(std::memory_order_relaxed) || m_stallWatch.load(std::memory_order_relaxed) || Module6_FrameProfiler::Get().traceIntervalMs() > 0 ||
           Module6_FrameProfiler::Get().attribution() || m_frameCsv ||
           m_sample;   // so StallSample=1 alone still reaches onDataLoaded and its "NOT armed" warning
}

void Module5_HangDump::onPostLoad() noexcept {
    const M5Cfg c = readM5Cfg();
    m_enabled.store(c.enabled, std::memory_order_relaxed);
    m_vk.store(c.vk, std::memory_order_relaxed);
    const auto ini = miin::ini::readFlat();
    // stall watch. Values are clamped so a typo cannot make every frame a stall or never fire.
    const auto clampMs = [](unsigned long long v, unsigned long long lo, unsigned long long hi) {
        return static_cast<std::uint32_t>(v < lo ? lo : v > hi ? hi : v);
    };
    m_stallWatch.store(miin::ini::flag(ini, "stallwatch", true), std::memory_order_relaxed);
    m_stallMs = clampMs(miin::ini::number(ini, "stallms", 2000), 500, 600000);
    m_loadStallMs = clampMs(miin::ini::number(ini, "loadstallms", 60000), m_stallMs, 3600000);
    m_autoDump = miin::ini::truthy(ini, "stallautodump");
    m_dumpMax = clampMs(miin::ini::number(ini, "stalldumpmax", 3), 0, 100);
    m_logMax = clampMs(miin::ini::number(ini, "stalllogmax", 50), 1, 100000);
    m_frameCsv = miin::ini::truthy(ini, "framestatscsv");
    m_hitchLogMax = clampMs(miin::ini::number(ini, "hitchlogmax", 500), 0, 1000000);
    m_sample = miin::ini::truthy(ini, "stallsample");
    m_sampleMs = clampMs(miin::ini::number(ini, "stallsamplems", 100), 20, 1000);
    m_sampleMax = clampMs(miin::ini::number(ini, "stallsamplemax", 600), 10, 100000);
    logger::info("Miin M5: StallSample={} StallSampleMs={} StallSampleMax={} (needs StallWatch=1)", m_sample,
                 m_sampleMs.load(), m_sampleMax.load());
    logger::info("Miin M5: StallWatch={} StallMs={} LoadStallMs={} StallAutoDump={} StallDumpMax={} StallLogMax={} "
                 "(needs FrameProfiler=1)", m_stallWatch.load(std::memory_order_relaxed), m_stallMs, m_loadStallMs,
                 m_autoDump.load(), m_dumpMax.load(), m_logMax.load());
    logger::info("Miin M5: HangDump enabled={} key=0x{:X} (Miin.ini HangDump, HangDumpKey=<VK>)", c.enabled, c.vk);
}

// same keys and clamps as onPostLoad, limits and the hotkey only. The gates (HangDump, StallWatch,
// StallSample, FrameStatsCsv) decide what is armed at kDataLoaded, and StallMs/LoadStallMs are in
// MiinWatch.exe's heartbeat, so all of those wait for the next launch.
void Module5_HangDump::onConfigReload(const miin::ini::FlatMap& a_ini) {
    const auto clampMs = [](unsigned long long v, unsigned long long lo, unsigned long long hi) {
        return static_cast<std::uint32_t>(v < lo ? lo : v > hi ? hi : v);
    };
    m_vk.store(static_cast<std::uint32_t>(miin::ini::number(a_ini, "hangdumpkey", 0x7A)), std::memory_order_relaxed);
    // StallAutoDump is NOT reloaded: turning it on needs the dump log, which is opened only at arm time.
    // Known edges: a changed sample cap or log cap applies at the sampler's/logger's next decision,
    // so an episode in progress can end one sample late or have a start line without a recovery line; a new hotkey
    // can swallow its first press if the old key was held at the change.
    m_dumpMax.store(clampMs(miin::ini::number(a_ini, "stalldumpmax", 3), 0, 100), std::memory_order_relaxed);
    m_logMax.store(clampMs(miin::ini::number(a_ini, "stalllogmax", 50), 1, 100000), std::memory_order_relaxed);
    m_hitchLogMax.store(clampMs(miin::ini::number(a_ini, "hitchlogmax", 500), 0, 1000000), std::memory_order_relaxed);
    m_sampleMs.store(clampMs(miin::ini::number(a_ini, "stallsamplems", 100), 20, 1000), std::memory_order_relaxed);
    m_sampleMax.store(clampMs(miin::ini::number(a_ini, "stallsamplemax", 600), 10, 100000), std::memory_order_relaxed);
    logger::info("Miin M5: reloaded HangDumpKey=0x{:X} StallAutoDump={} StallDumpMax={} StallLogMax={} HitchLogMax={} "
                 "StallSampleMs={} StallSampleMax={}", m_vk.load(), m_autoDump.load(), m_dumpMax.load(),
                 m_logMax.load(), m_hitchLogMax.load(), m_sampleMs.load(), m_sampleMax.load());
}

void Module5_HangDump::onDataLoaded() noexcept {
    // The watchdog runs if EITHER the hang dump is enabled (hotkey/file trigger) OR M6 wants a periodic
    // frame-trace export -- it's the one background tick that drives both. (M6's onPostLoad has already
    // run by kDataLoaded, so its interval is known here.)
    const bool m5 = m_enabled.load(std::memory_order_relaxed);
    const auto& m6 = Module6_FrameProfiler::Get();
    // "enabled" is only the setting. Without the frame hook no frame is ever seen, so nothing that needs
    // frames may arm or say it does. main.cpp registers M6 before M5, so its hook is in (or has failed) by now.
    const bool m6on = m6.enabled() && m6.hooked();
    const bool m6trace = m6on && m6.traceIntervalMs() > 0;
    const bool stall = m_stallWatch.load(std::memory_order_relaxed);
    const bool attrib = m6on && m6.attribution();   // false unless FrameProfiler=1 too
    const char* const why = m6.enabled() ? "the frame hook could not be installed (see the M6 lines above)"
                                         : "it needs FrameProfiler=1";
    if (m_sample && !stall) {   // checked before any early return
        logger::warn("Miin M5: StallSample=1 needs StallWatch=1 (and FrameProfiler=1) -- stall sampling NOT armed");
        m_sample = false;
    }
    if (m_frameCsv && !m6on) {
        logger::warn("Miin M5: frame stats CSV NOT written: {}", why);
        m_frameCsv = false;
    }
    if (!m5 && !m6trace && !stall && !attrib && !m_frameCsv) {
        return;  // nothing to do: no hang-dump hotkey, no periodic export, no stall watch, no hitch log, no CSV
    }
    if (stall && !m6on) {
        // without M6's frame hook nothing can be seen, so do not arm, open a log or claim to watch
        logger::warn("Miin M5: NOT watching for freezes: {}", why);
        m_stallWatch.store(false, std::memory_order_relaxed);
        if (!m5 && !m6trace && !attrib && !m_frameCsv) {
            return;
        }
    }
    const bool stallOn = m_stallWatch.load(std::memory_order_relaxed);
    if (m_sample && !stallOn) {   // StallWatch was disarmed above (no frame hook)
        logger::warn("Miin M5: stall sampling NOT armed: {}", why);
        m_sample = false;
    }
    if (stallOn || attrib) {   // attributed hitches share the stall log (one file Oculory reads for frame trouble)
        g_stallLog = openRotated(L"Miin_stalls.log");
        if (g_stallLog == INVALID_HANDLE_VALUE) {
            logger::warn("Miin M5: could not open Miin_stalls.log -- stall/hitch lines are lost this session");
        }
    }
    if (stallOn) {
        Module6_FrameProfiler::Get().setGapTracking(true);   // the per-frame tick/gap work runs only for this
        m_armTick = ::GetTickCount64();
        if (auto* mainObj = RE::Main::GetSingleton()) {
            g_gameWnd = reinterpret_cast<HWND>(mainObj->wnd);
        }
        stallLine("stall watch armed (session start)");
        heartbeatOpen(m_stallMs, m_loadStallMs);
        stallLine(g_hb ? "heartbeat published for MiinWatch.exe"
                       : "heartbeat NOT published (mapping failed, or the name already existed: refused)");
    }
    if (attrib) {
        stallLine("hitch attribution armed (session start)");
    }
    if (m_frameCsv) {
        Module6_FrameProfiler::Get().setWindowStats(true);
        g_statsCsv = openRotated(L"Miin_framestats.csv");
        static constexpr char kHeader[] =
            "wall_ms,local_time,frames,avg_ms,p99_ms,max_ms,low1_fps,hitches,load_seen\r\n";
        LARGE_INTEGER size{};
        if (g_statsCsv != INVALID_HANDLE_VALUE && ::GetFileSizeEx(g_statsCsv, &size) && size.QuadPart == 0) {   // kept across sessions
            DWORD w = 0;
            ::WriteFile(g_statsCsv, kHeader, sizeof(kHeader) - 1, &w, nullptr);
        }
    }
    if (m_running.exchange(true, std::memory_order_acq_rel)) {
        return;  // already running
    }
    // Pre-open Miin_dump.log as a raw append HANDLE, with session-start
    // rotation over 8 MB.
    if (m5 || (stallOn && m_autoDump)) {   // the dump log is needed by the hotkey AND by a stall auto-dump
        g_dumpLog = openRotated(L"Miin_dump.log");
        if (g_dumpLog == INVALID_HANDLE_VALUE) {
            logger::warn("Miin M5: could not pre-open Miin_dump.log -- hang dumps disabled this session");
        }
    }
    // Process-lifetime background thread (the plugin never unloads). Detached.
    std::thread([this] { watchdogLoop(); }).detach();
    logger::info("Miin M5: watchdog armed (hang dump via hotkey/Miin_dump.trigger: {}; periodic "
                 "frame-trace export: {})", m5 ? "on" : "off", m6trace ? "on" : "off");
}

void Module5_HangDump::watchdogLoop() noexcept {
    bool prevDown = false;
    // External file-trigger: dropping this file in the SKSE log dir fires a dump, then it's
    // consumed. The reliable headless path — remote/streamed setups may not deliver the hotkey
    // at all, and a script can `touch` the file to capture state on demand while unfocused.
    std::error_code ec;
    std::filesystem::path trigPath;
    if (auto dir = SKSE::log::log_directory()) {
        trigPath = *dir / "Miin_dump.trigger";
        if (m_enabled.load(std::memory_order_relaxed)) {
            std::filesystem::remove(trigPath, ec);  // clear any stale trigger from a prior session
        }
    }
    ::GetAsyncKeyState(static_cast<int>(m_vk.load(std::memory_order_relaxed)));   // forget a press from before the watch
    std::uint64_t lastTraceTick = ::GetTickCount64();
    std::uint64_t lastDumpTick = 0;
    while (m_running.load(std::memory_order_acquire)) {
        if (m_enabled.load(std::memory_order_relaxed)) {  // HangDump=0 keeps only the watchdog's other jobs
            const int vk = static_cast<int>(m_vk.load(std::memory_order_relaxed));
            // GetAsyncKeyState is SYSTEM-WIDE, not focus-scoped: the key pressed in a browser while the game runs fires it too. The
            // shared 1/sec floor below bounds accidental/rapid triggers from either path.
            const bool down = (::GetAsyncKeyState(vk) & 0x8001) != 0;   // held now, or tapped since the last look
            if (down && !prevDown) {
                const std::uint64_t now = ::GetTickCount64();
                if (now - lastDumpTick >= 1000) {
                    doDump();
                    lastDumpTick = now;
                }
            }
            prevDown = down;
            // remove() returns true ONLY if THIS poll atomically deleted an existing file -> a clean
            // one-shot consume: no re-fire if the delete fails, no TOCTOU with an external deleter.
            // Within a second of the last capture the file is left for the next look.
            if (::GetTickCount64() - lastDumpTick >= 1000 && !trigPath.empty() && std::filesystem::remove(trigPath, ec)) {
                doDump();
                lastDumpTick = ::GetTickCount64();
            }
        }
        DiagnosticCore::Get().onWatchdogTick();
        if (m_stallWatch.load(std::memory_order_relaxed)) {
            stallTick();
            if (g_hb) {
                auto& m6 = Module6_FrameProfiler::Get();
                g_hb->seq.fetch_add(1, std::memory_order_acq_rel);   // odd: mid-update (seqlock)
                g_hb->watchdogTick.store(::GetTickCount64(), std::memory_order_relaxed);
                g_hb->watchdogWall.store(wallMs(), std::memory_order_relaxed);
                g_hb->lastFrameTick.store(m6.lastFrameTick(), std::memory_order_relaxed);
                g_hb->loading.store(g_hbLoading ? 1 : 0, std::memory_order_relaxed);
                g_hb->stallNo.store(g_hbStallNo, std::memory_order_relaxed);
                g_hb->stallStartTick.store(g_hbStallFrom, std::memory_order_relaxed);
                g_hb->mainTid.store(m6.mainThreadId(), std::memory_order_relaxed);
                g_hb->inStall.store(g_hbInStall ? 1 : 0, std::memory_order_relaxed);
                g_hb->seq.fetch_add(1, std::memory_order_release);   // even: a consistent snapshot
            }
        }
        if (Module6_FrameProfiler::Get().attribution()) {
            hitchTick();
        }
        if (m_frameCsv) {
            statsTick();
        }
        // Periodic frame-trace export (M6): cheap -- ring snapshot + file write, NO thread suspension --
        // so it is safe on a timer. Gives a continuously-refreshed Miin_frames.json with no hotkey/focus
        // dependency and no stutter. Runs even when the hang-dump hotkey is off.
        const std::uint64_t iv = Module6_FrameProfiler::Get().traceIntervalMs();
        if (iv != 0) {
            const std::uint64_t now = ::GetTickCount64();
            if (now - lastTraceTick >= iv) {
                Module6_FrameProfiler::Get().writePerfetto();
                lastTraceTick = now;
            }
        }
        // while an episode is being sampled, poll at StallSampleMs (sampleTick rate-limits itself if it is > 150).
        const bool fast = m_sampling.load(std::memory_order_relaxed);
        const std::uint32_t sampleMs = m_sampleMs.load(std::memory_order_relaxed);
        ::Sleep(fast && sampleMs < 150 ? sampleMs : 150);
    }
}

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
// load end and every 10th uncapped episode. The optional auto hang dump (StallAutoDump=1) is capped by
// StallDumpMax and skips the dump's spdlog note.
//  * Each start line says whether the game window had focus: an alt-tabbed game may stop updating, which is not a
//    freeze. It is reported, never suppressed.
void Module5_HangDump::stallTick() noexcept {
    constexpr std::uint64_t kLoadStuckMs = 600000;   // 10 min open with no close = treat as a missed close
    static bool inStall = false, armedNoted = false, stuckNoted = false, capNoted = false;
    static std::uint32_t seenOpens = 0, seenCloses = 0;
    static std::uint64_t stallFrom = 0, stallGap = 0, loadGap = 0, stalls = 0, dumps = 0, unlogged = 0;
    char text[200];
    auto& m6 = Module6_FrameProfiler::Get();
    const std::uint64_t now = ::GetTickCount64();

    // Loads first, even before the first frame.
    const std::uint32_t opens = m_loadOpens.load(std::memory_order_acquire);
    const std::uint32_t closes = m_loadCloses.load(std::memory_order_acquire);
    const std::uint64_t taken = m6.hooked() ? m6.takeMaxGap() : 0;   // ONE reader: every consumer shares this take
    if (taken > stallGap) stallGap = taken;
    if (taken > loadGap) loadGap = taken;
    const bool loadSeen = opens != seenOpens;   // a load opened since the last poll (maybe already closed again)
    if (opens != seenOpens) {
        Appender a(text, sizeof(text));
        a.str("load #"); a.dec(opens); a.str(" start at_tick="); a.dec(m_loadOpenTick.load(std::memory_order_relaxed));
        if (opens - seenOpens > 1) { a.str(" (loads since last poll: "); a.dec(opens - seenOpens); a.ch(')'); }
        a.finish();
        stallLine(text);
        seenOpens = opens;
        loadGap = taken;
        stuckNoted = false;
    }
    if (closes != seenCloses && m_loadOpenTick.load(std::memory_order_relaxed) == 0) {
        seenCloses = closes;   // the game closes a loading menu at startup that never reported opening
    }
    if (closes != seenCloses) {
        const std::uint64_t o = m_loadOpenTick.load(std::memory_order_relaxed);
        const std::uint64_t c = m_loadCloseTick.load(std::memory_order_relaxed);
        const std::uint64_t last = m6.lastFrameTick();
        const std::uint64_t openGap = (last && c > last) ? c - last : 0;   // a gap still open when the load ended
        Appender a(text, sizeof(text));
        a.str("load #"); a.dec(opens); a.str(" end at_tick="); a.dec(c); a.str(": duration_ms="); a.dec(c > o ? c - o : 0);
        a.str(" longest_frame_gap_ms="); a.dec(loadGap > openGap ? loadGap : openGap);
        a.str(" stalls_total="); a.dec(stalls); a.str(" stalls_over_cap="); a.dec(unlogged);
        a.finish();
        stallLine(text);
        seenCloses = closes;
    }

    if (!m6.hooked()) {
        if (!armedNoted && m6.lastFrameTick() == 0 && now > m_armTick + 60000) {
            armedNoted = true;   // a minute after arming with no frame: say plainly that nothing is being watched
            stallLine("stall watch INERT: no frame hook (FrameProfiler hook not installed); no stalls can be seen");
        }
        return;
    }
    if (!armedNoted) {
        armedNoted = true;
        stallLine("stall watch live: frame hook installed");
    }
    const std::uint64_t last = m6.lastFrameTick();
    if (last == 0) {
        static bool noFrameNoted = false;
        if (!noFrameNoted && now > m_armTick + 60000) {
            noFrameNoted = true;
            stallLine(m6.hookReplaced() ? "no frame seen for a minute: another plugin replaced Miin's frame hook; no freezes can be seen"
                                        : "no frame seen for a minute; no freezes can be seen until one is");
        }
        return;  // no frame yet
    }
    // Another plugin can change the same call after Miin. Most pass the call on, and frames keep coming. If none came since
    // the change, silence says nothing about the game, so no freeze is reported.
    static std::uint64_t replacedAt = 0;
    static bool passedOn = false, replacedNoted = false;
    if (!passedOn && m6.hookReplaced()) {
        if (!replacedAt) {
            replacedAt = last;
        } else if (last != replacedAt) {
            passedOn = true;
        } else if (!inStall && now - last >= m_stallMs) {
            if (!replacedNoted) {
                replacedNoted = true;
                stallLine("another plugin replaced Miin's frame hook and no frame came since: freezes can no longer be seen");
            }
            return;
        }
    }
    // The game draws no frame behind a loading screen, so after one the clock starts when it closed. Counting from the
    // last frame before it made every load over StallMs look like a freeze.
    const std::uint64_t since = (std::max)(last, m_loadCloseTick.load(std::memory_order_relaxed));
    const std::uint64_t age = now > since ? now - since : 0;
    bool loading = m_loading.load(std::memory_order_relaxed);
    if (loading && now - m_loadOpenTick.load(std::memory_order_relaxed) > kLoadStuckMs) {
        if (!stuckNoted) {
            stuckNoted = true;
            stallLine("loading menu open for over 600 s with no close: using StallMs again until the next load");
        }
        loading = false;
    }
    g_hbLoading = loading;

    // Recovery first, then a fresh threshold check in the SAME poll.
    if (inStall && last != stallFrom) {
        inStall = false;
        if (stalls <= m_logMax) {
            Appender a(text, sizeof(text));
            a.str("stall #"); a.dec(stalls); a.str(" recovered: longest_frame_gap_ms="); a.dec(stallGap);
            a.finish();
            stallLine(text);
        } else if (unlogged % 10 == 0) {
            Appender a(text, sizeof(text));
            a.str("stalls over the StallLogMax cap so far: "); a.dec(unlogged); a.str(" (total "); a.dec(stalls); a.ch(')');
            a.finish();
            stallLine(text);
        }
    }
    const std::uint64_t thr = (loading || loadSeen) ? m_loadStallMs : m_stallMs;
    if (!inStall && age >= thr) {
        inStall = true;
        stallFrom = last;
        stallGap = 0;
        ++stalls;
        if (stalls <= m_logMax) {
            const bool fg = g_gameWnd && ::GetForegroundWindow() == g_gameWnd;
            Appender a(text, sizeof(text));
            a.str("stall #"); a.dec(stalls); a.str(" start: no frame for "); a.dec(age); a.str(" ms (threshold ");
            a.dec(thr); a.str(") during_load="); a.dec((loading || loadSeen) ? 1 : 0); a.str(" foreground=");
            a.dec(fg ? 1 : 0);
            a.finish();
            stallLine(text);
        } else {
            ++unlogged;
            if (!capNoted) {
                capNoted = true;
                stallLine("stall log cap reached (StallLogMax): further episodes are counted only");
            }
        }
        if (m_autoDump && dumps < m_dumpMax && g_dumpLog != INVALID_HANDLE_VALUE) {
            ++dumps;
            doDump(true);   // suspends every thread one at a time: opt-in and capped; no spdlog note
        }
    }
    if (m_sample) {
        sampleTick(inStall, stalls, stalls <= m_logMax);
    }
    g_hbInStall = inStall;   // published on every watchdog poll
    g_hbStallNo = stalls;
    g_hbStallFrom = stallFrom;
}

// ── sampling the main thread during a stall (idea: TheWatcher) ──
namespace {
    struct Bin { std::uint64_t addr; std::uint32_t n; };
    constexpr std::size_t kRipBins = 256, kCallBins = 512, kStackBytes = 2048, kTop = 8, kMaxExec = 2048;
    Bin g_ripBin[kRipBins];
    Bin g_callBin[kCallBins];
    std::uint64_t g_stackCopy[kStackBytes / 8];
    std::uint32_t g_sampleOverflow = 0;
    struct ExecRange { std::uint64_t lo, hi; };
    ExecRange g_exec[kMaxExec];   // executable sections of every loaded image
    std::size_t g_execCount = 0;

    void binAdd(Bin* a_bins, std::size_t a_cap, std::uint64_t a_addr) noexcept {
        std::size_t i = static_cast<std::size_t>((a_addr >> 4) * 0x9E3779B97F4A7C15ull >> 40) % a_cap;
        for (std::size_t k = 0; k < a_cap; ++k, i = (i + 1) % a_cap) {
            if (a_bins[i].n == 0) { a_bins[i] = {a_addr, 1}; return; }
            if (a_bins[i].addr == a_addr) { ++a_bins[i].n; return; }
        }
        ++g_sampleOverflow;   // table full: counted, reported
    }

    // One image's executable sections from its in-memory PE headers. Runs with no thread suspended.
    void addExecRanges(std::uint64_t a_base) noexcept {
        __try {
            const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(a_base);
            if (dos->e_magic != IMAGE_DOS_SIGNATURE) return;
            const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(a_base + dos->e_lfanew);
            if (nt->Signature != IMAGE_NT_SIGNATURE) return;
            const auto* sec = IMAGE_FIRST_SECTION(nt);
            for (WORD s = 0; s < nt->FileHeader.NumberOfSections && g_execCount < kMaxExec; ++s) {
                if (sec[s].Characteristics & IMAGE_SCN_MEM_EXECUTE) {
                    const std::uint64_t lo = a_base + sec[s].VirtualAddress;
                    g_exec[g_execCount++] = {lo, lo + sec[s].Misc.VirtualSize};
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    void buildExecRanges() noexcept {
        g_execCount = 0;
        for (std::size_t i = 0; i < g_modCount; ++i) addExecRanges(g_mods[i].base);
    }
    bool inExec(std::uint64_t a) noexcept {
        for (std::size_t i = 0; i < g_execCount; ++i) {
            if (a > g_exec[i].lo && a <= g_exec[i].hi) return true;   // a return address may sit at the very end
        }
        return false;
    }

    // Length of an `FF /2` (call r/m64) whose ModRM is m and SIB s: opcode + ModRM + SIB + displacement.
    std::size_t ffCallLen(std::uint8_t m, std::uint8_t s) noexcept {
        const std::uint8_t mod = m >> 6, rm = m & 7;
        if (mod == 3) return 2;
        std::size_t n = 2;
        if (rm == 4) ++n;   // SIB
        if (mod == 1) n += 1;
        else if (mod == 2) n += 4;
        else if (rm == 5) n += 4;                       // RIP-relative disp32
        else if (rm == 4 && (s & 7) == 5) n += 4;       // SIB with no base: disp32
        return n;
    }
    // A stack word is a caller CANDIDATE only if it lies in an executable section AND the bytes before it decode, at
    // their exact length, as a call: E8 rel32, or FF /2 with or without a REX prefix. Still a heuristic:
    // a stale return address passes too, so these lines say "inferred", never "stack".
    bool afterCallRaw(const std::uint8_t* p) noexcept {
        if (p[-5] == 0xE8) return true;
        for (std::size_t L = 2; L <= 7; ++L) {
            const std::uint8_t* q = p - L;
            if (q[0] == 0xFF && ((q[1] >> 3) & 7) == 2 && ffCallLen(q[1], L >= 3 ? q[2] : 0) == L) return true;
        }
        for (std::size_t L = 3; L <= 8; ++L) {   // REX prefix + FF /2
            const std::uint8_t* q = p - L;
            if ((q[0] & 0xF0) == 0x40 && q[1] == 0xFF && ((q[2] >> 3) & 7) == 2 &&
                ffCallLen(q[2], L >= 4 ? q[3] : 0) + 1 == L) return true;
        }
        return false;
    }
    bool afterCall(std::uint64_t a) noexcept {   // runs after the resume: not in the suspend window
        __try {
            return afterCallRaw(reinterpret_cast<const std::uint8_t*>(a));
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    // Copy up to kStackBytes from Rsp while the thread is suspended. ReadProcessMemory on our own process
    // copies in the kernel and FAILS instead of faulting, so no exception is raised and no other module's vectored
    // handler can run while the main thread is frozen. No heap, no user-mode lock. Returns qwords copied (0 = failed).
    std::size_t copyStack(std::uint64_t a_rsp) noexcept {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!a_rsp || ::VirtualQuery(reinterpret_cast<void*>(a_rsp), &mbi, sizeof(mbi)) != sizeof(mbi) ||
            mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) {
            return 0;
        }
        const std::uint64_t end = reinterpret_cast<std::uint64_t>(mbi.BaseAddress) + mbi.RegionSize;
        std::size_t bytes = end > a_rsp ? static_cast<std::size_t>(end - a_rsp) : 0;
        if (bytes > kStackBytes) bytes = kStackBytes;
        bytes &= ~static_cast<std::size_t>(7);
        SIZE_T got = 0;
        if (!bytes || !::ReadProcessMemory(::GetCurrentProcess(), reinterpret_cast<const void*>(a_rsp), g_stackCopy,
                                           bytes, &got)) {
            return 0;
        }
        return static_cast<std::size_t>(got) / 8;
    }

    enum class SampleResult { kFailed, kRipOnly, kFull };

    // One sample: suspend the main thread, read Rip/Rsp, copy its stack top, resume. Between Suspend and Resume only
    // GetThreadContext, VirtualQuery and ReadProcessMemory run (nothing that can take a lock the frozen
    // thread holds, and nothing that can raise an exception). Classification happens after the resume.
    SampleResult sampleOnce(HANDLE a_h) noexcept {
        if (::SuspendThread(a_h) == static_cast<DWORD>(-1)) return SampleResult::kFailed;
        alignas(16) CONTEXT ctx{};
        ctx.ContextFlags = CONTEXT_CONTROL;
        const bool ok = ::GetThreadContext(a_h, &ctx) != 0;
        const std::size_t words = ok ? copyStack(ctx.Rsp) : 0;
        ::ResumeThread(a_h);
        if (!ok) return SampleResult::kFailed;
        binAdd(g_ripBin, kRipBins, ctx.Rip);
        std::uint64_t seen[3] = {};
        std::size_t got = 0;
        for (std::size_t i = 0; i < words && got < 3; ++i) {   // first three distinct call-checked candidates
            const std::uint64_t v = g_stackCopy[i];
            if (v == seen[0] || v == seen[1] || v == ctx.Rip || !inExec(v) || !afterCall(v)) continue;
            seen[got++] = v;
            binAdd(g_callBin, kCallBins, v);
        }
        return words ? SampleResult::kFull : SampleResult::kRipOnly;   // a failed stack copy is reported apart
    }

    // Top-N of a bin table by count (selection; N is 8). Writes one line per entry.
    void writeTop(const Bin* a_bins, std::size_t a_cap, std::uint64_t a_samples, std::uint64_t a_stallNo,
                  const char* a_kind) noexcept {
        static bool used[kCallBins];
        for (std::size_t i = 0; i < a_cap; ++i) used[i] = false;
        char text[200], loc[96];
        for (std::size_t r = 0; r < kTop; ++r) {
            std::size_t best = a_cap;
            for (std::size_t i = 0; i < a_cap; ++i) {
                if (!used[i] && a_bins[i].n && (best == a_cap || a_bins[i].n > a_bins[best].n)) best = i;
            }
            if (best == a_cap) break;
            used[best] = true;
            resolveAddr(a_bins[best].addr, loc, sizeof(loc));
            Appender a(text, sizeof(text));
            a.str("stall #"); a.dec(a_stallNo); a.ch(' '); a.str(a_kind); a.ch(' '); a.str(loc);
            a.str(" count="); a.dec(a_bins[best].n);
            a.str(" pct="); a.dec(a_samples ? (a_bins[best].n * 100ull) / a_samples : 0);
            a.finish();
            stallLine(text);
        }
    }
}  // namespace

// Called from stallTick every watchdog poll when StallSample=1. Samples only LOGGED episodes (StallLogMax), at most
// StallSampleMax attempts per episode, every StallSampleMs. Summaries are keyed on ATTEMPTS: interim
// at 5 (so a freeze the user ends by killing the game within the first second still leaves evidence), at 30 and every
// 150 after; final on recovery / a new episode / the cap, even when every attempt failed.
void Module5_HangDump::sampleTick(bool a_inStall, std::uint64_t a_stallNo, bool a_logged) noexcept {
    static std::uint64_t episode = 0, samples = 0, ripOnly = 0, failed = 0, lastTick = 0, openFailEpisode = 0;
    static bool active = false, explained = false;
    static HANDLE h = nullptr;
    static std::uint32_t hTid = 0;
    char text[200];

    const auto summary = [&](const char* a_phase) noexcept {
        if (!explained) {   // the legend once per session, so each header stays short
            explained = true;
            stallLine("stall sampling legend: rip = the main thread's instruction pointer (confirmed); caller = a stack "
                      "word in an executable section preceded by a call (inferred); pct = of successful samples");
        }
        Appender a(text, sizeof(text));
        a.str("stall #"); a.dec(episode); a.str(" samples ("); a.str(a_phase); a.str("): ok="); a.dec(samples);
        a.str(" rip_only="); a.dec(ripOnly); a.str(" failed="); a.dec(failed); a.str(" interval_ms="); a.dec(m_sampleMs.load(std::memory_order_relaxed));
        a.str(" overflow="); a.dec(g_sampleOverflow);
        a.finish();
        stallLine(text);
        writeTop(g_ripBin, kRipBins, samples + ripOnly, episode, "rip");
        writeTop(g_callBin, kCallBins, samples + ripOnly, episode, "caller");
    };
    const auto finish = [&](const char* a_phase) noexcept {
        if (active && samples + ripOnly + failed) summary(a_phase);
        active = false;
        m_sampling.store(false, std::memory_order_relaxed);
    };

    if (active && (!a_inStall || a_stallNo != episode)) {
        finish(a_inStall ? "final, next episode" : "final, recovered");
    }
    if (!a_inStall || !a_logged) {
        return;
    }
    if (!active) {
        if (a_stallNo == episode) {
            return;   // this episode already finished (hit the cap)
        }
        const std::uint32_t tid = Module6_FrameProfiler::Get().mainThreadId();
        if (tid == 0) {
            return;
        }
        if (h && ::WaitForSingleObject(h, 0) == WAIT_OBJECT_0) {   // the cached thread has exited
            ::CloseHandle(h);
            h = nullptr;
            hTid = 0;
            stallLine("stall sampling: the recorded main thread has exited -- reopening by id");
        }
        if (!h || tid != hTid) {
            if (h) ::CloseHandle(h);
            h = ::OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | SYNCHRONIZE, FALSE, tid);
            hTid = h ? tid : 0;
            if (!h) {   // retry on the next poll; say so once per episode
                if (openFailEpisode != a_stallNo) {
                    openFailEpisode = a_stallNo;
                    stallLine("stall sampling: could not open the main thread -- retrying every poll");
                }
                return;
            }
        }
        buildModuleTable();   // threads are NOT suspended here (same order as doDump)
        buildExecRanges();
        for (auto& b : g_ripBin) b = {};
        for (auto& b : g_callBin) b = {};
        g_sampleOverflow = 0;
        episode = a_stallNo;
        samples = ripOnly = failed = lastTick = 0;
        active = true;
        m_sampling.store(true, std::memory_order_relaxed);
    }
    const std::uint64_t now = ::GetTickCount64();
    if (lastTick && now - lastTick + 5 < m_sampleMs) {   // 5 ms slack for Sleep granularity
        return;
    }
    lastTick = now;
    switch (sampleOnce(h)) {
        case SampleResult::kFull: ++samples; break;
        case SampleResult::kRipOnly: ++ripOnly; break;
        default: ++failed; break;
    }
    const std::uint64_t attempts = samples + ripOnly + failed;
    if (attempts >= m_sampleMax) {
        finish("final, StallSampleMax reached");
    } else if (attempts == 5 || attempts == 30 || (attempts > 30 && (attempts - 30) % 150 == 0)) {
        summary("interim, still frozen");
    }
}

// Write each attributed hitch M6 recorded since the last poll. at_wall = the frame START on the epoch
// clock, computed from one QPC + one wall sample taken back to back. Hints, not causes: the I/O and
// fault counters are PROCESS-wide, so only "cpu" (the main thread's own run share >= 70%) is about the main thread;
// process_io (>= 1 MB during the frame), process_faults (>= 5000) and blocked say what was going on around it.
// Ring overrun is counted from M6's push total and reported; HitchLogMax=0 says so once.
void Module5_HangDump::hitchTick() noexcept {
    static HitchRec buf[512];
    static std::uint64_t lastTs = 0, logged = 0, drained = 0, over = 0;
    static bool zeroNoted = false;
    auto& m6 = Module6_FrameProfiler::Get();
    if (m_hitchLogMax == 0) {
        if (!zeroNoted) {
            zeroNoted = true;
            stallLine("hitch lines disabled (HitchLogMax=0): attributed hitches are counted only");
        }
        return;
    }
    const std::size_t n = m6.snapshotHitches(buf, 512);
    const std::uint64_t nowUs = m6.nowUs();
    const std::uint64_t nowWall = wallMs();
    char text[220];
    std::uint64_t seen = 0;
    for (std::size_t i = 0; i < n; ++i) {
        const HitchRec& h = buf[i];
        if (h.ts_us <= lastTs) {
            continue;
        }
        lastTs = h.ts_us;
        ++seen;
        if (logged >= m_hitchLogMax) {
            ++over;
            continue;
        }
        ++logged;
        const char* hint = h.run_permille >= 700 ? "cpu" : h.io_bytes >= 1048576 ? "process_io"
                           : h.faults >= 5000 ? "process_faults" : "blocked";
        const std::uint64_t agoMs = nowUs > h.ts_us ? (nowUs - h.ts_us) / 1000 : 0;
        Appender a(text, sizeof(text));
        a.str("hitch dur_ms="); a.dec(h.dur_us / 1000);
        a.str(" ran_pct="); a.dec(h.run_permille / 10);
        a.str(" process_io_kb="); a.dec(h.io_bytes / 1024);
        a.str(" process_faults="); a.dec(h.faults);
        a.str(" hint="); a.str(hint);
        a.str(" at_wall="); a.dec(nowWall > agoMs ? nowWall - agoMs : 0);
        if (logged == m_hitchLogMax) { a.str(" (HitchLogMax reached; later hitches are counted only)"); }
        a.finish();
        stallLine(text);
    }
    drained += seen;
    const std::uint64_t pushed = m6.attribHitchesPushed();
    if (pushed > drained) {   // pushed while the ring had already overwritten them: say how many were never seen
        Appender a(text, sizeof(text));
        a.str("hitch ring overrun: "); a.dec(pushed - drained); a.str(" attributed hitches lost before the watchdog read them");
        a.finish();
        stallLine(text);
        drained = pushed;
    }
}

// One CSV row a minute from M6's LIVE window counters (counted as each frame completes, so nothing is
// lost at any fps and a frame belongs to the minute it ENDED in). p99 and the 1%-low come from a
// 1 ms histogram (nearest rank: the ceil(0.99 k)-th frame; 1%-low = mean of the slowest ceil(k/100) frames, each at its
// bucket's upper edge, so it is a resolution-1 ms bound). load_seen = a load was open at any point in the minute.
// The overflow bucket (>= 255 ms) counts at 255 ms for the 1%-low; max_ms is exact.
void Module5_HangDump::statsTick() noexcept {
    static Module6_FrameProfiler::WindowStats w;
    static std::uint64_t lastTick = 0;
    static std::uint32_t lastOpens = 0, lastCloses = 0;
    const std::uint64_t tick = ::GetTickCount64();
    if (lastTick == 0) {
        lastTick = tick;
        lastOpens = m_loadOpens.load(std::memory_order_relaxed);
        lastCloses = m_loadCloses.load(std::memory_order_relaxed);
        Module6_FrameProfiler::Get().takeWindowStats(w);   // discard the partial first window
        return;
    }
    if (tick - lastTick < 60000 || g_statsCsv == INVALID_HANDLE_VALUE) {
        return;
    }
    lastTick = tick;
    Module6_FrameProfiler::Get().takeWindowStats(w);
    const std::uint32_t opens = m_loadOpens.load(std::memory_order_relaxed);
    const std::uint32_t closes = m_loadCloses.load(std::memory_order_relaxed);   // a load that began a minute earlier
    const bool loadSeen = opens != lastOpens || closes != lastCloses || m_loading.load(std::memory_order_relaxed);
    lastOpens = opens;
    lastCloses = closes;
    const std::uint64_t k = w.frames;
    std::uint64_t p99ms = 0, low1 = 0;
    if (k) {
        const std::uint64_t rank = (k * 99 + 99) / 100;         // ceil(0.99 k), 1-based
        std::uint64_t cum = 0;
        for (std::size_t b = 0; b < Module6_FrameProfiler::kHistBuckets; ++b) {
            cum += w.hist[b];
            if (cum >= rank) { p99ms = b + 1; break; }           // upper edge of the bucket, ms
        }
        std::uint64_t want = (k + 99) / 100, got = 0, sumMs = 0; // slowest ceil(k/100) frames
        for (std::size_t b = Module6_FrameProfiler::kHistBuckets; b-- > 0 && got < want;) {
            const std::uint64_t take = w.hist[b] < want - got ? w.hist[b] : want - got;
            got += take;
            sumMs += take * (b + 1);
        }
        low1 = sumMs ? (got * 1000000ull) / sumMs : 0;           // milli-fps
    }
    SYSTEMTIME lt;
    ::GetLocalTime(&lt);
    char line[256];
    Appender a(line, sizeof(line));
    a.dec(wallMs()); a.ch(',');
    pad(a, lt.wYear, 4); a.ch('-'); pad(a, lt.wMonth, 2); a.ch('-'); pad(a, lt.wDay, 2); a.ch(' ');
    pad(a, lt.wHour, 2); a.ch(':'); pad(a, lt.wMinute, 2); a.ch(':'); pad(a, lt.wSecond, 2); a.ch(',');
    a.dec(k); a.ch(',');
    const std::uint64_t avg = k ? w.sumUs / k : 0;
    a.dec(avg / 1000); a.ch('.'); pad(a, avg % 1000, 3); a.ch(',');
    a.dec(p99ms); a.ch(',');
    a.dec(w.maxUs / 1000); a.ch('.'); pad(a, w.maxUs % 1000, 3); a.ch(',');
    a.dec(low1 / 1000); a.ch('.'); pad(a, low1 % 1000, 3); a.ch(',');
    a.dec(w.hitches); a.ch(',');
    a.dec(loadSeen ? 1 : 0);
    a.str("\r\n");
    const std::size_t len = a.finish() < sizeof(line) ? a.len() : sizeof(line) - 1;
    DWORD wr = 0;
    ::WriteFile(g_statsCsv, line, static_cast<DWORD>(len), &wr, nullptr);
}

void Module5_HangDump::doDump(bool a_fromStall) noexcept {
    const std::uint32_t n = m_dumpCount.fetch_add(1, std::memory_order_relaxed) + 1;

    // Gather the suspend-sensitive data FIRST, with no heap use while threads are frozen:
    //   1) module table (no threads suspended yet)   2) breadcrumb ring (static buffer)
    //   3) the per-thread Rip walk (suspend one-at-a-time, no allocation in the window)
    buildModuleTable();
    static Breadcrumb crumbs[DiagnosticCore::kTimelineMax];  // single-caller (watchdog) -> static is safe
    static Breadcrumb cx[DiagnosticCore::kRingCapacity];
    static Breadcrumb cy[DiagnosticCore::kAttachCapacity];
    static Breadcrumb loads[4];
    static Place places[4];
    auto& core = DiagnosticCore::Get();
    const std::size_t cn = core.timeline(crumbs, cx, cy);
    const std::size_t ln = core.loads.snapshot(loads, 4);
    const std::size_t pn = core.places.snapshot(places, 4);
    const ReportCtx ctx = core.reportCtx(&rawLine);
    const std::uint64_t wall = wallMs();
    walkThreads();

    // WRITE PHASE — pre-opened raw HANDLE + Appender ONLY. No heap, no
    // iostream, no spdlog: the freeze being dumped may be a deadlock HOLDING those locks,
    // and the resumed threads stay stuck in it — an ofstream here would join the deadlock
    // and the dump would silently never land.
    if (g_dumpLog == INVALID_HANDLE_VALUE) {
        return;
    }
    char line[192];
    {
        Appender a(line, sizeof(line));
        a.str("=== Miin hang dump #");
        a.dec(n);
        a.str("  tick=");
        a.dec(ctx.nowTick);
        a.str(" wall=");          // epoch ms, so the dump lands on the shared clock
        a.dec(wall);
        a.str("  threads=");
        a.dec(g_ripCount);
        a.str(" ===");
        a.finish();
        rawLine(line);
    }

    writeSummary(ctx, crumbs, cn, places, pn, loads, ln);
    const auto& m6 = Module6_FrameProfiler::Get();
    char loc[96];
    const std::uint32_t mainTid = m6.mainThreadId();
    for (std::size_t i = 0; mainTid && i < g_ripCount; ++i) {
        if (g_rips[i].tid == mainTid && g_rips[i].suspended_ok) {
            Appender a(line, sizeof(line));
            a.str("Main thread: at ");
            resolveAddr(g_rips[i].rip, loc, sizeof(loc));
            a.str(loc);
            a.finish();
            rawLine(line);
        }
    }
    rawLine("--- What happened before (oldest first) ---");
    writeTimeline(ctx, crumbs, cn, 60);

    // Threads standing at the same instruction share a line: most of them only wait for work.
    rawLine("--- Where every thread is ---");
    for (std::size_t i = 0; i < g_ripCount; ++i) {
        const ThreadRip& r = g_rips[i];
        const auto same = [&](std::size_t j) {
            return g_rips[j].suspended_ok == r.suspended_ok && (!r.suspended_ok || g_rips[j].rip == r.rip);
        };
        bool done = false;
        for (std::size_t j = 0; j < i && !done; ++j) done = same(j);
        if (done) {
            continue;
        }
        std::size_t count = 0;
        for (std::size_t j = i; j < g_ripCount; ++j) count += same(j);
        Appender a(line, sizeof(line));
        a.str("  ");
        if (r.suspended_ok) {
            resolveAddr(r.rip, loc, sizeof(loc));
            a.str(loc);
        } else {
            a.str("(could not be read)");
        }
        a.str("  ");
        a.dec(count);
        a.str(count == 1 ? " thread: " : " threads: ");
        std::size_t shown = 0;
        for (std::size_t j = i; j < g_ripCount && shown < 6; ++j) {
            if (same(j)) {
                a.str(shown++ ? ", " : "");
                a.dec(g_rips[j].tid);
                if (g_rips[j].tid == mainTid) a.str(" (main)");
            }
        }
        if (count > shown) a.str(", ...");
        a.finish();
        rawLine(line);
    }
    {
        Appender a(line, sizeof(line));
        a.str("=== end hang dump #");
        a.dec(n);
        a.str(" ===");
        a.finish();
        rawLine(line);
        rawLine("");
    }

    // M6's frame-trace export (raw Win32 too), then the spdlog note —
    // the note is the one heap user left, deliberately LAST: if it blocks on the frozen
    // lock, everything above already survived on disk.
    Module6_FrameProfiler::Get().writePerfetto(!a_fromStall);
    if (!a_fromStall) {   // a stall dump must not wait on a frozen spdlog lock
        logger::info("Miin M5: hang dump #{} written ({} threads)", n, g_ripCount);
    }
}

} // namespace miin
