// MiinWatch.exe -- an out-of-process freeze helper:
// it reads Miin's heartbeat (miin/heartbeat.hpp) from the game, and when Miin's stall watch opens an episode -- or when
// the heartbeat itself goes silent while the game had been rendering frames and is not loading, which means Miin's own
// watchdog is stuck too -- it writes, once per episode:
//   1. a Wait Chain Traversal report for every game thread (who waits on whom, deadlock cycles), and
//   2. a minidump (threads + stacks by default; full memory only with --full and enough free disk), staged as
//      .dmp.partial and renamed when complete (never over an existing dump).
// It never writes into the game, never suspends it on its own (MiniDumpWriteDump does, for the dump's duration), and is
// launched beside the game, never by it. WCT sees kernel waits, critical sections, mutexes, ALPC, COM; it
// does NOT see spin-waits or user-mode locks the OS does not know about, and the report says so. A heartbeat can also
// fall silent because a debugger suspended the game; the report says that too.
//
// Usage: MiinWatch.exe (--pid N | --wait [exe name]) --out DIR [--full] [--max-dumps N] [--max-reports N]
//                      [--silent-ms N] [--once]
#include <windows.h>
#include <dbghelp.h>
#include <tlhelp32.h>
#include <wct.h>
#include <psapi.h>
#include <realtimeapiset.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "miin/heartbeat.hpp"

namespace {
    struct Args {
        DWORD pid = 0;
        std::wstring waitExe;
        std::wstring out;
        bool full = false, once = false;
        unsigned long long maxDumps = 2, maxReports = 5, silentMs = 10000;
    };

    std::uint64_t wallMs() {
        FILETIME ft;
        ::GetSystemTimeAsFileTime(&ft);
        const std::uint64_t t = (static_cast<std::uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
        return (t - 116444736000000000ull) / 10000ull;
    }

    // time that does NOT advance while the PC sleeps or hibernates, so a sleep is never a "silent heartbeat".
    std::uint64_t awakeMs() {
        ULONGLONG t = 0;
        ::QueryUnbiasedInterruptTime(&t);   // 100 ns units, excludes sleep/hibernate
        return t / 10000ull;
    }

    FILE* g_log = nullptr;
    void say(const char* fmt, ...) {
        char buf[1024];
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(buf, sizeof(buf), fmt, ap);
        va_end(ap);
        std::printf("[MiinWatch] %s\n", buf);
        if (g_log) {
            std::fprintf(g_log, "wall=%llu %s\n", static_cast<unsigned long long>(wallMs()), buf);
            std::fflush(g_log);
        }
    }

    std::vector<DWORD> findPids(const std::wstring& exe) {
        std::vector<DWORD> out;
        HANDLE snap = ::CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snap == INVALID_HANDLE_VALUE) return out;
        PROCESSENTRY32W pe{sizeof(pe)};
        for (BOOL ok = ::Process32FirstW(snap, &pe); ok; ok = ::Process32NextW(snap, &pe)) {
            if (_wcsicmp(pe.szExeFile, exe.c_str()) == 0) out.push_back(pe.th32ProcessID);
        }
        ::CloseHandle(snap);
        return out;
    }

    bool hasHeartbeat(DWORD pid) {
        wchar_t name[64];
        miin::heartbeatName(name, 64, pid);
        HANDLE m = ::OpenFileMappingW(FILE_MAP_READ, FALSE, name);
        if (!m) return false;
        ::CloseHandle(m);
        return true;
    }

    std::vector<DWORD> threadsOf(DWORD pid) {
        std::vector<DWORD> out;
        HANDLE snap = ::CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (snap == INVALID_HANDLE_VALUE) return out;
        THREADENTRY32 te{sizeof(te)};
        for (BOOL ok = ::Thread32First(snap, &te); ok; ok = ::Thread32Next(snap, &te)) {
            if (te.th32OwnerProcessID == pid) out.push_back(te.th32ThreadID);
        }
        ::CloseHandle(snap);
        return out;
    }

    const char* objType(WCT_OBJECT_TYPE t) {
        switch (t) {
            case WctCriticalSectionType: return "critical_section";
            case WctSendMessageType: return "send_message";
            case WctMutexType: return "mutex";
            case WctAlpcType: return "alpc";
            case WctComType: return "com";
            case WctThreadWaitType: return "thread_wait";
            case WctProcessWaitType: return "process_wait";
            case WctThreadType: return "thread";
            case WctComActivationType: return "com_activation";
            case WctUnknownType: return "unknown";
            case WctSocketIoType: return "socket_io";
            case WctSmbIoType: return "smb_io";
            default: return "other";
        }
    }
    const char* objStatus(WCT_OBJECT_STATUS s) {
        switch (s) {
            case WctStatusNoAccess: return "no_access";
            case WctStatusRunning: return "running";
            case WctStatusBlocked: return "blocked";
            case WctStatusPidOnly: return "pid_only";
            case WctStatusPidOnlyRpcss: return "pid_only_rpcss";
            case WctStatusOwned: return "owned";
            case WctStatusNotOwned: return "not_owned";
            case WctStatusAbandoned: return "abandoned";
            case WctStatusUnknown: return "unknown";
            case WctStatusError: return "error";
            default: return "other";
        }
    }

    struct Chain {
        DWORD tid = 0;
        bool ok = false, cycle = false;
        DWORD err = 0;
        std::vector<WAITCHAIN_NODE_INFO> nodes;
        std::set<DWORD> threads;   // every thread named in the chain after node 0
    };

    // One WCT pass over every thread of the process. Synchronous session; each chain is "waits-for" order: node 0 is
    // the thread itself, then what it waits on, then that object's owner, and so on.
    bool writeWct(DWORD pid, DWORD mainTid, const std::wstring& path, int& cycles, int& objWaits, int& blockedNoObj) {
        FILE* f = _wfopen(path.c_str(), L"w");
        if (!f) return false;
        std::fprintf(f, "MiinWatch wait-chain report  pid=%lu  main_tid=%lu  wall=%llu\n", pid, mainTid,
                     static_cast<unsigned long long>(wallMs()));
        std::fprintf(f, "Each chain: the thread, what it waits on, who owns that, ... (WCT). Spin-waits and user-mode "
                        "locks the OS does not know about do NOT appear: a thread shown 'running' may still be stuck.\n"
                        "wct_wait_time is WCT's raw WaitTime field; Microsoft does not document it as an elapsed "
                        "duration, so it is not one here.\n\n");
        HWCT s = ::OpenThreadWaitChainSession(0, nullptr);
        if (!s) {
            std::fprintf(f, "OpenThreadWaitChainSession failed (error %lu)\n", ::GetLastError());
            std::fclose(f);
            return false;
        }
        std::vector<Chain> chains;
        for (DWORD tid : threadsOf(pid)) {
            Chain c;
            c.tid = tid;
            WAITCHAIN_NODE_INFO nodes[WCT_MAX_NODE_COUNT];
            DWORD count = WCT_MAX_NODE_COUNT;
            BOOL cycle = FALSE;
            const DWORD flags = WCT_OUT_OF_PROC_FLAG | WCT_OUT_OF_PROC_COM_FLAG | WCT_OUT_OF_PROC_CS_FLAG;
            c.ok = ::GetThreadWaitChain(s, 0, flags, tid, &count, nodes, &cycle) != 0;
            if (!c.ok) {
                c.err = ::GetLastError();
            } else {
                c.cycle = cycle != 0;
                c.nodes.assign(nodes, nodes + std::min<DWORD>(count, WCT_MAX_NODE_COUNT));
                for (std::size_t i = 1; i < c.nodes.size(); ++i) {
                    if (c.nodes[i].ObjectType == WctThreadType) c.threads.insert(c.nodes[i].ThreadObject.ThreadId);
                }
            }
            chains.push_back(std::move(c));
        }
        ::CloseThreadWaitChainSession(s);

        // a thread is IN a deadlock cycle only if it and another cycle-flagged thread each appear in the other's
        // chain; a thread whose chain merely leads into a cycle (WCT flags it too) "waits into" it. Cycles are counted
        // as connected groups of participants, not once per flagged thread.
        std::map<DWORD, const Chain*> byTid;
        for (const auto& c : chains) byTid[c.tid] = &c;
        std::set<DWORD> participants;
        std::map<DWORD, std::set<DWORD>> adj;
        for (const auto& c : chains) {
            if (!c.cycle) continue;
            for (DWORD o : c.threads) {
                auto it = byTid.find(o);
                if (o != c.tid && it != byTid.end() && it->second->cycle && it->second->threads.count(c.tid)) {
                    participants.insert(c.tid);
                    adj[c.tid].insert(o);
                }
            }
            if (c.threads.count(c.tid)) participants.insert(c.tid);   // a self-loop through an object
        }
        std::set<DWORD> seen;
        cycles = 0;
        for (DWORD p : participants) {
            if (seen.count(p)) continue;
            ++cycles;
            std::vector<DWORD> st{p};
            while (!st.empty()) {
                const DWORD x = st.back();
                st.pop_back();
                if (!seen.insert(x).second) continue;
                for (DWORD y : adj[x]) st.push_back(y);
            }
        }

        objWaits = blockedNoObj = 0;
        for (const auto& c : chains) {
            if (!c.ok) {
                std::fprintf(f, "tid=%lu%s  (no chain: error %lu)\n", c.tid, c.tid == mainTid ? " [MAIN]" : "", c.err);
                continue;
            }
            const bool hasObj = c.nodes.size() > 1;
            const bool blockedOnly = !hasObj && !c.nodes.empty() && c.nodes[0].ObjectStatus == WctStatusBlocked;
            if (hasObj) ++objWaits;
            if (blockedOnly) ++blockedNoObj;   // blocked, but on nothing WCT can name
            const char* tag = participants.count(c.tid) ? "  IN DEADLOCK CYCLE" : c.cycle ? "  WAITS INTO A DEADLOCK CYCLE" : "";
            std::fprintf(f, "tid=%lu%s%s%s\n", c.tid, c.tid == mainTid ? " [MAIN]" : "", tag,
                         hasObj ? "" : blockedOnly ? "  (blocked on nothing WCT can name)" : "  (not waiting on anything WCT can see)");
            for (std::size_t i = 0; i < c.nodes.size(); ++i) {
                const auto& n = c.nodes[i];
                if (n.ObjectType == WctThreadType) {
                    std::fprintf(f, "    %s thread pid=%lu tid=%lu status=%s wct_wait_time=%lu ctx_switches=%lu\n",
                                 i ? "-> owned by" : "  ", n.ThreadObject.ProcessId, n.ThreadObject.ThreadId,
                                 objStatus(n.ObjectStatus), n.ThreadObject.WaitTime, n.ThreadObject.ContextSwitches);
                } else {
                    char name[WCT_OBJNAME_LENGTH * 4] = {};   // room for any UTF-8 expansion, and checked
                    const int w = ::WideCharToMultiByte(CP_UTF8, 0, n.LockObject.ObjectName, -1, name, sizeof(name) - 1,
                                                        nullptr, nullptr);
                    std::fprintf(f, "    -> waits on %s status=%s%s%s%s\n", objType(n.ObjectType), objStatus(n.ObjectStatus),
                                 name[0] ? " name=" : "", w ? name : "", (!w && n.LockObject.ObjectName[0]) ? "(name not convertible)" : "");
                }
            }
        }
        std::fprintf(f, "\nsummary: threads_waiting_on_a_named_object=%d blocked_on_nothing_nameable=%d "
                        "deadlock_cycles=%d (participants=%zu)\n", objWaits, blockedNoObj, cycles, participants.size());
        std::fclose(f);
        return true;
    }

    // what a full-memory dump would hold: every committed, accessible region, not just private commit.
    std::uint64_t committedBytes(HANDLE proc) {
        std::uint64_t total = 0;
        MEMORY_BASIC_INFORMATION mbi{};
        for (std::uint8_t* p = nullptr;
             ::VirtualQueryEx(proc, p, &mbi, sizeof(mbi)) == sizeof(mbi);
             p = static_cast<std::uint8_t*>(mbi.BaseAddress) + mbi.RegionSize) {
            if (mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) total += mbi.RegionSize;
            if (mbi.RegionSize == 0) break;
        }
        return total;
    }

    bool writeDump(HANDLE proc, DWORD pid, const std::wstring& base, bool full, std::string& note) {
        MINIDUMP_TYPE type = static_cast<MINIDUMP_TYPE>(MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules |
                                                        MiniDumpWithHandleData | MiniDumpWithProcessThreadData);
        if (full) {
            ULARGE_INTEGER freeBytes{};
            const std::wstring dir = base.substr(0, base.find_last_of(L"\\/") + 1);
            const std::uint64_t mem = committedBytes(proc);
            const std::uint64_t need = mem + mem / 5 + (1ull << 30);
            if (::GetDiskFreeSpaceExW(dir.c_str(), &freeBytes, nullptr, nullptr) && freeBytes.QuadPart > need) {
                type = static_cast<MINIDUMP_TYPE>(type | MiniDumpWithFullMemory | MiniDumpWithFullMemoryInfo);
                note = "full memory (" + std::to_string(mem >> 20) + " MB committed)";
            } else {
                note = "full memory REFUSED (needs ~" + std::to_string(need >> 20) + " MB free); threads and stacks only";
            }
        } else {
            note = "threads and stacks";
        }
        const std::wstring partial = base + L".dmp.partial", final_ = base + L".dmp";
        HANDLE f = ::CreateFileW(partial.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f == INVALID_HANDLE_VALUE) {
            note += " -- cannot create the dump file (error " + std::to_string(::GetLastError()) + ")";
            return false;
        }
        const BOOL ok = ::MiniDumpWriteDump(proc, pid, f, type, nullptr, nullptr, nullptr);
        const DWORD err = ok ? 0 : ::GetLastError();
        ::CloseHandle(f);
        if (!ok) {
            note += " -- MiniDumpWriteDump failed (error " + std::to_string(err) + "); the .partial is kept";
            return false;
        }
        if (!::MoveFileExW(partial.c_str(), final_.c_str(), 0)) {   // never replace an existing dump
            note += " -- written but the rename failed (error " + std::to_string(::GetLastError()) + "); it is the .partial";
            return false;
        }
        return true;
    }

    bool number(const wchar_t* v, unsigned long long& out) {   // digits only, or the argument is refused
        if (!v || !*v) return false;
        wchar_t* end = nullptr;
        errno = 0;
        const unsigned long long n = std::wcstoull(v, &end, 10);
        if (errno || !end || *end || v[0] == L'-') return false;
        out = n;
        return true;
    }

    bool parse(int argc, wchar_t** argv, Args& a) {
        for (int i = 1; i < argc; ++i) {
            const std::wstring k = argv[i];
            auto next = [&]() -> const wchar_t* { return i + 1 < argc ? argv[++i] : nullptr; };
            unsigned long long n = 0;
            if (k == L"--pid") { if (!number(next(), n) || !n || n > 0xFFFFFFFFull) return false; a.pid = static_cast<DWORD>(n); }
            else if (k == L"--wait") { a.waitExe = (i + 1 < argc && argv[i + 1][0] != L'-') ? argv[++i] : L"SkyrimSE.exe"; }
            else if (k == L"--out") { const wchar_t* v = next(); if (!v) return false; a.out = v; }
            else if (k == L"--full") a.full = true;
            else if (k == L"--once") a.once = true;
            else if (k == L"--max-dumps") { if (!number(next(), a.maxDumps)) return false; }
            else if (k == L"--max-reports") { if (!number(next(), a.maxReports) || !a.maxReports) return false; }
            else if (k == L"--silent-ms") { if (!number(next(), a.silentMs) || a.silentMs < 2000) return false; }
            else return false;
        }
        return !a.out.empty() && (a.pid || !a.waitExe.empty());
    }

    struct Snap {
        std::uint64_t seq, lastFrame, loading, inStall, stallNo, mainTid, loadStallMs;
    };
    // a consistent snapshot or none: seq even and unchanged across the reads.
    bool snapshot(const miin::Heartbeat* hb, Snap& s) {
        for (int tries = 0; tries < 8; ++tries) {
            const std::uint64_t a = hb->seq.load(std::memory_order_acquire);
            if (a & 1) { ::Sleep(1); continue; }
            s.lastFrame = hb->lastFrameTick.load(std::memory_order_acquire);
            s.loading = hb->loading.load(std::memory_order_acquire);
            s.inStall = hb->inStall.load(std::memory_order_acquire);
            s.stallNo = hb->stallNo.load(std::memory_order_acquire);
            s.mainTid = hb->mainTid.load(std::memory_order_acquire);
            s.loadStallMs = hb->loadStallMs.load(std::memory_order_acquire);
            if (hb->seq.load(std::memory_order_acquire) == a) { s.seq = a; return true; }
        }
        return false;
    }
}

int wmain(int argc, wchar_t** argv) {
    Args a;
    if (!parse(argc, argv, a)) {
        std::printf("usage: MiinWatch.exe (--pid N | --wait [exe]) --out DIR [--full] [--max-dumps N] [--max-reports N] "
                    "[--silent-ms N>=2000] [--once]\n");
        return 2;
    }
    ::CreateDirectoryW(a.out.c_str(), nullptr);
    g_log = _wfopen((a.out + L"\\MiinWatch.log").c_str(), L"a");
    bool ambiguityNoted = false;
    while (!a.pid) {   // one candidate, or the one candidate that publishes a heartbeat; never a guess
        std::vector<DWORD> pids = findPids(a.waitExe), live;
        for (DWORD p : pids) if (hasHeartbeat(p)) live.push_back(p);
        if (pids.size() == 1) a.pid = pids[0];
        else if (live.size() == 1) a.pid = live[0];
        else if (pids.size() > 1 && !ambiguityNoted) {
            ambiguityNoted = true;
            say("%zu processes named %ls and %zu publish a heartbeat: waiting until exactly one does (or pass --pid)",
                pids.size(), a.waitExe.c_str(), live.size());
        }
        if (!a.pid) ::Sleep(1000);
    }
    say("watching pid %lu; out=%ls; full=%d max_dumps=%llu max_reports=%llu silent_ms=%llu", a.pid, a.out.c_str(),
        a.full, a.maxDumps, a.maxReports, a.silentMs);
    HANDLE proc = ::OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ | PROCESS_DUP_HANDLE | SYNCHRONIZE, FALSE,
                                a.pid);
    if (!proc) {
        say("cannot open pid %lu (error %lu)", a.pid, ::GetLastError());
        return 3;
    }
    std::uint64_t procCreate = 0;
    {
        FILETIME c{}, e{}, k{}, u{};
        if (::GetProcessTimes(proc, &c, &e, &k, &u)) procCreate = (static_cast<std::uint64_t>(c.dwHighDateTime) << 32) | c.dwLowDateTime;
    }

    wchar_t name[64];
    miin::heartbeatName(name, 64, a.pid);
    HANDLE map = nullptr;
    const miin::Heartbeat* hb = nullptr;
    std::uint64_t lastSeq = 0, lastSeqChange = awakeMs(), handledEpisode = 0, reports = 0, dumps = 0;
    bool silentHandled = false, hbNoted = false, capNoted = false;
    const std::wstring helper = std::to_wstring(::GetCurrentProcessId());
    while (::WaitForSingleObject(proc, 250) == WAIT_TIMEOUT) {
        if (!hb) {   // Miin publishes it when its stall watch arms (kDataLoaded); until then there is nothing to read
            map = ::OpenFileMappingW(FILE_MAP_READ, FALSE, name);
            if (map) {
                hb = static_cast<const miin::Heartbeat*>(::MapViewOfFile(map, FILE_MAP_READ, 0, 0, sizeof(miin::Heartbeat)));
                const bool good = hb && hb->magic.load() == miin::kHeartbeatMagic &&
                                  hb->version.load() == miin::kHeartbeatVersion && hb->pid.load() == a.pid &&
                                  (!procCreate || hb->createTime.load() == procCreate);   // this process's own block
                if (!good) {
                    say("heartbeat mapping present but not this process's (magic/version/pid/creation time differ); ignoring");
                    if (hb) ::UnmapViewOfFile(hb);
                    ::CloseHandle(map);
                    hb = nullptr;
                    map = nullptr;
                    ::Sleep(5000);
                    continue;
                }
                say("heartbeat found (Miin stall watch armed): StallMs=%llu LoadStallMs=%llu",
                    static_cast<unsigned long long>(hb->stallMs.load()),
                    static_cast<unsigned long long>(hb->loadStallMs.load()));
                lastSeq = hb->seq.load();
                lastSeqChange = awakeMs();
            } else if (!hbNoted) {
                hbNoted = true;
                say("no heartbeat yet (needs Miin with FrameProfiler=1 StallWatch=1); waiting");
            }
            continue;
        }
        const std::uint64_t now = awakeMs();
        const std::uint64_t seqNow = hb->seq.load(std::memory_order_acquire);
        if (seqNow != lastSeq) {
            lastSeq = seqNow;
            lastSeqChange = now;
            silentHandled = false;
        }
        Snap s{};
        const bool haveSnap = snapshot(hb, s);
        if (!haveSnap) {
            // The writer is stuck mid-update (odd seq) or racing; use the raw fields only for the silence rule below.
            s.lastFrame = hb->lastFrameTick.load();
            s.loading = hb->loading.load();
            s.inStall = 0;
            s.stallNo = hb->stallNo.load();
            s.mainTid = hb->mainTid.load();
            s.loadStallMs = hb->loadStallMs.load();
        }
        // silence counts only once the game has rendered frames, and a load gets its own (longer) threshold.
        const std::uint64_t silentFor = now - lastSeqChange;
        const std::uint64_t silentNeed = s.loading ? std::max<std::uint64_t>(a.silentMs, s.loadStallMs) : a.silentMs;
        const bool silent = s.lastFrame != 0 && silentFor >= silentNeed;
        const bool stall = haveSnap && s.inStall != 0 && s.stallNo != handledEpisode;
        if (!stall && !(silent && !silentHandled)) continue;

        const char* why = stall ? "miin_stall" : "heartbeat_silent";
        if (stall) handledEpisode = s.stallNo; else silentHandled = true;
        if (reports >= a.maxReports) {   // every artifact is bounded, not just dumps
            if (!capNoted) {
                capNoted = true;
                say("%s ignored: --max-reports %llu reached (later triggers are counted in this log only)", why, a.maxReports);
            } else {
                say("%s (over the report cap)", why);
            }
            continue;
        }
        ++reports;
        const DWORD mainTid = static_cast<DWORD>(s.mainTid);
        // the name is built, never truncated, and carries this helper's pid so two helpers never collide.
        const std::wstring base = a.out + L"\\MiinWatch_" + std::to_wstring(wallMs()) + L"_" +
                                  std::wstring(why, why + std::strlen(why)) + L"_" +
                                  std::to_wstring(stall ? s.stallNo : 0) + L"_h" + helper;
        say("%s: stall #%llu loading=%llu frame_age_ms=%llu heartbeat_silent_ms=%llu%s", why,
            static_cast<unsigned long long>(s.stallNo), static_cast<unsigned long long>(s.loading),
            static_cast<unsigned long long>(s.lastFrame ? ::GetTickCount64() - s.lastFrame : 0),
            static_cast<unsigned long long>(silentFor),
            stall ? "" : " (Miin's watchdog stopped writing: a frozen process, or a debugger holding it)");
        int cycles = 0, objWaits = 0, blockedNoObj = 0;
        const std::wstring wct = base + L".wct.txt";
        if (writeWct(a.pid, mainTid, wct, cycles, objWaits, blockedNoObj)) {
            say("wait chains -> %ls (named waits: %d, blocked on nothing nameable: %d, deadlock cycles: %d)", wct.c_str(),
                objWaits, blockedNoObj, cycles);
        } else {
            say("wait chain report FAILED (error %lu)", ::GetLastError());
        }
        if (dumps < a.maxDumps) {
            ++dumps;
            std::string note;
            const bool ok = writeDump(proc, a.pid, base, a.full, note);
            say("minidump %llu/%llu %s: %s", dumps, a.maxDumps, ok ? "written" : "NOT written", note.c_str());
        } else {
            say("minidump skipped: --max-dumps %llu reached", a.maxDumps);
        }
        lastSeqChange = awakeMs();   // our own dump froze the game: restart the silence clock after it
        if (a.once) break;
    }
    DWORD code = 0;
    ::GetExitCodeProcess(proc, &code);
    say("done (game %s, exit code 0x%lX)", code == STILL_ACTIVE ? "still running" : "exited", code);
    if (hb) ::UnmapViewOfFile(hb);
    if (map) ::CloseHandle(map);
    ::CloseHandle(proc);
    if (g_log) std::fclose(g_log);
    return 0;
}
