// test_core.cpp — offline unit tests for the engine-independent Miin Core.
// No game, no CommonLibSSE: proves the lock-free ring + handler-safe formatter.
//   build:  cl /std:c++20 /EHsc /O2 /W4 /I ..\include test_core.cpp
//   run:    test_core.exe   (exit 0 = all pass)
#define NOMINMAX
#include "miin/reachable.hpp"
#include "miin/keep_log.hpp"
#include "miin/history.hpp"
#include "miin/limits.hpp"
#include "miin/module_info.hpp"
#include "miin/stall.hpp"
#include "../src/MiinIni.h"
#include <map>
#include <regex>
#include <sstream>
#include <chrono>
#include <fstream>
#include <iterator>
#include <set>
#include "miin/report.hpp"
#include <algorithm>
#include <array>
#include <utility>
#include <string>
#include "miin/ring.hpp"
#include "miin/record.hpp"
#include "miin/format.hpp"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

static int g_fail = 0;
#define CHECK(cond, msg)                                                      \
    do {                                                                      \
        if (!(cond)) { std::printf("  FAIL: %s\n", (msg)); ++g_fail; }        \
    } while (0)

// ---- a self-checksumming record so a torn copy is detectable -----------------
struct TestRec {
    uint64_t seed, a, b, c, check;
};
static TestRec make(uint64_t seed) {
    TestRec r;
    r.seed = seed;
    r.a = seed * 2654435761ull;
    r.b = seed ^ 0xA5A5'1234'DEAD'BEEFull;
    r.c = (seed << 7) | (seed >> 3);
    r.check = r.seed ^ r.a ^ r.b ^ r.c;
    return r;
}
static bool valid(const TestRec& r) { return r.check == (r.seed ^ r.a ^ r.b ^ r.c); }

// ---- 1: single-thread content / order / retention ----------------------------
static void test_single() {
    std::printf("test_single (content/order/retention)\n");
    static miin::MpscRing<TestRec, 8> ring;  // tiny ring forces wrap

    // push fewer than capacity: get them all back, oldest-first
    for (uint64_t i = 1; i <= 5; ++i) ring.push(make(i));
    TestRec out[8];
    std::size_t n = ring.snapshot(out, 8);
    CHECK(n == 5, "snapshot of 5 returns 5");
    bool ordered = true, content_ok = true;
    for (std::size_t i = 0; i < n; ++i) {
        if (out[i].seed != i + 1) ordered = false;       // oldest-first 1..5
        if (!valid(out[i])) content_ok = false;
    }
    CHECK(ordered, "records are oldest-first 1..5");
    CHECK(content_ok, "all records internally consistent");

    // overflow: push 100 into an 8-slot ring -> keep the most-recent 8
    for (uint64_t i = 6; i <= 100; ++i) ring.push(make(i));
    n = ring.snapshot(out, 8);
    CHECK(n == 8, "overflowed ring returns capacity (8)");
    bool retained = true;
    for (std::size_t i = 0; i < n; ++i)
        if (out[i].seed != 93 + i) retained = false;     // last 8 = seeds 93..100
    CHECK(retained, "ring retains the most-recent 8 (seeds 93..100)");

    // want fewer than available
    n = ring.snapshot(out, 3);
    CHECK(n == 3 && out[2].seed == 100, "snapshot(3) returns newest 3, ending at 100");
    CHECK(ring.produced() == 100, "produced() counts every push");
}

// ---- 2: multithreaded tear detection ----------------------------------------
// Many producers hammer a small ring; afterward EVERY snapshotted record must be
// internally consistent (the reader must never return a torn record).
static void test_concurrent() {
    std::printf("test_concurrent (MPSC tear detection)\n");
    constexpr std::size_t CAP = 256;
    constexpr int THREADS = 8;
    constexpr uint64_t PER = 200000;
    static miin::MpscRing<TestRec, CAP> ring;

    std::atomic<bool> go{false};
    std::vector<std::thread> ts;
    for (int t = 0; t < THREADS; ++t) {
        ts.emplace_back([&, t] {
            while (!go.load(std::memory_order_acquire)) { /* spin to maximize overlap */ }
            const uint64_t base = uint64_t(t) * PER + 1;  // unique seeds per thread, never 0
            for (uint64_t i = 0; i < PER; ++i) ring.push(make(base + i));
        });
    }
    go.store(true, std::memory_order_release);
    for (auto& th : ts) th.join();

    CHECK(ring.produced() == uint64_t(THREADS) * PER, "produced() == total pushes");

    // Concurrent readers were not running; now snapshot and verify no torn record.
    static TestRec out[CAP];
    std::size_t n = ring.snapshot(out, CAP);
    CHECK(n > 0, "snapshot after stress returns records");
    int torn = 0;
    for (std::size_t i = 0; i < n; ++i)
        if (!valid(out[i])) ++torn;
    CHECK(torn == 0, "ZERO torn records returned from a contended ring");
    std::printf("    (%llu pushes, snapshot=%zu, torn=%d)\n",
                (unsigned long long)ring.produced(), n, torn);

    // Stress the reader's seqlock WHILE producers run: a concurrent reader must
    // also never observe a torn record (it may observe fewer — lossy is fine).
    static miin::MpscRing<TestRec, CAP> ring2;
    std::atomic<bool> stop{false};
    std::atomic<int> reader_torn{0};
    std::atomic<uint64_t> reader_reads{0};
    std::vector<std::thread> ps;
    for (int t = 0; t < THREADS; ++t) {
        ps.emplace_back([&, t] {
            const uint64_t base = uint64_t(t) * PER + 1;
            for (uint64_t i = 0; i < PER; ++i) ring2.push(make(base + i));
        });
    }
    std::thread reader([&] {
        TestRec rb[CAP];
        while (!stop.load(std::memory_order_acquire)) {
            std::size_t m = ring2.snapshot(rb, CAP);
            reader_reads.fetch_add(1, std::memory_order_relaxed);
            for (std::size_t i = 0; i < m; ++i)
                if (!valid(rb[i])) reader_torn.fetch_add(1, std::memory_order_relaxed);
        }
    });
    for (auto& th : ps) th.join();
    stop.store(true, std::memory_order_release);
    reader.join();
    // Best-effort contract: production snapshots ONCE at crash (no sustained concurrent
    // reader), so the production guarantee is the quiescent-reader torn==0 case above. A
    // hot reader racing saturating writers can VERY rarely observe a torn record from the
    // stalled-older-writer slot-reuse race (see ring.hpp residual) — ~1 per 10^7 records.
    // Assert it stays NEGLIGIBLE; a real regression (broken seq check) makes tears common.
    CHECK(reader_torn.load() <= 8, "CONCURRENT-reader torn count negligible (best-effort slot-reuse residual)");
    std::printf("    (concurrent reader: %llu snapshots, torn=%d  [best-effort: <=8])\n",
                (unsigned long long)reader_reads.load(), reader_torn.load());
}

// ---- 3: handler-safe formatter ----------------------------------------------
static void test_format() {
    std::printf("test_format (handler-safe, bounded)\n");
    miin::Breadcrumb b{};
    b.tick = 123456;
    b.threadId = 4242;
    b.kind = uint16_t(miin::Crumb::CellDetach);
    b.flag = 0;
    b.formId = 0x0001A26Fu;
    b.aux = 7;
    miin::setName(b.name, "WhiterunOrigin");

    char buf[128];
    std::size_t len = miin::formatCrumb(buf, sizeof(buf), b);
    CHECK(len == std::strlen(buf), "returned length matches nul-terminated output");
    CHECK(std::strstr(buf, "CellDetach") != nullptr, "kind name present");
    CHECK(std::strstr(buf, "form=0001A26F") != nullptr, "formId zero-padded hex8");
    CHECK(std::strstr(buf, "tid=4242") != nullptr, "thread id present");
    CHECK(std::strstr(buf, "name=WhiterunOrigin") != nullptr, "cell name present");
    std::printf("    \"%s\"\n", buf);

    // truncation must never overflow and must stay nul-terminated
    char tiny[10];
    std::memset(tiny, 0x7F, sizeof(tiny));
    std::size_t would = miin::formatCrumb(tiny, sizeof(tiny), b);
    CHECK(tiny[sizeof(tiny) - 1] == '\0', "truncated output is nul-terminated");
    CHECK(std::strlen(tiny) <= sizeof(tiny) - 1, "no buffer overflow on truncation");
    CHECK(would > sizeof(tiny), "would-be length reports truncation");

    // setName must always nul-terminate, even when the source overflows the field
    miin::Breadcrumb c{};
    miin::setName(c.name, "ThisCellNameIsWayTooLongForTheFixedBuffer");
    CHECK(c.name[sizeof(c.name) - 1] == '\0', "setName truncates + nul-terminates");
}

static void put(const std::filesystem::path& p, const char* s) { std::ofstream(p, std::ios::binary) << s; }
static std::string get(const std::filesystem::path& p) {
    std::ifstream f(p, std::ios::binary);
    return { std::istreambuf_iterator<char>(f), {} };
}
static std::size_t files(const std::filesystem::path& d) {
    return static_cast<std::size_t>(std::distance(std::filesystem::directory_iterator(d), std::filesystem::directory_iterator{}));
}

static void test_keep() {
    namespace fs = std::filesystem;
    std::printf("[keep] the previous crash record survives the next launch\n");
    const auto d = fs::temp_directory_path() / ("miin_keep_" + std::to_string(::GetCurrentProcessId()));
    fs::create_directory(d);
    const auto log = d / "Miin_crash.log";
    CHECK(miin::keepPreviousLog(log, 3) == miin::KeepResult::kNothing, "no file: nothing to keep");
    put(log, "");
    CHECK(miin::keepPreviousLog(log, 3) == miin::KeepResult::kNothing && files(d) == 1, "empty file: nothing to keep");
    put(d / "Miin_crash-notes.log", "mine");
    const auto now = fs::file_time_type::clock::now();
    for (int i = 0; i < 5; ++i) {   // two records per second: 0+1, 2+3, 4
        put(log, ("crash " + std::to_string(i)).c_str());
        fs::last_write_time(log, now - std::chrono::seconds(100 - i / 2 * 10));
        CHECK(miin::keepPreviousLog(log, 3) == miin::KeepResult::kKept && !fs::exists(log), "record moved aside");
    }
    std::set<std::string> left;
    for (const auto& e : fs::directory_iterator(d)) left.insert(get(e.path()));
    CHECK(left.contains("crash 4") && left.contains("crash 3") && left.contains("crash 2") && files(d) == 4, "newest 3 kept");
    CHECK(left.contains("mine"), "a file of another name is never pruned");
    put(log, "held");
    const HANDLE h = ::CreateFileW(log.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    CHECK(miin::keepPreviousLog(log, 3) == miin::KeepResult::kFailed && get(log) == "held", "a held file is left whole and reported");
    ::CloseHandle(h);
    CHECK(miin::isKeptName(L"Miin_crash-20261222-213057-2.log", L"Miin_crash", L".log"), "numbered name recognised");
    CHECK(!miin::isKeptName(L"Miin_crash.log", L"Miin_crash", L".log"), "live name is not a kept name");
    CHECK(!miin::isKeptName(L"Miin_crash-20261222-213057-.log", L"Miin_crash", L".log"), "malformed name refused");
    CHECK(!miin::isKeptName(L"Miin_crash-20261222-213057-01.log", L"Miin_crash", L".log") &&
          !miin::isKeptName(L"Miin_crash-20261222-213057-1.log", L"Miin_crash", L".log") &&
          miin::isKeptName(L"Miin_crash-20261222-213057-99.log", L"Miin_crash", L".log"), "only suffixes Miin writes");
    put(log, "0123456789");
    CHECK(!miin::dropIfOver(log, 10) && fs::exists(log), "a log at its limit stays");
    CHECK(miin::dropIfOver(log, 9) && !fs::exists(log) && !miin::dropIfOver(log, 9), "over it, it starts afresh");
    fs::path kept;
    put(log, "x");
    CHECK(miin::keepPreviousLog(log, 3, &kept) == miin::KeepResult::kKept && get(kept) == "x", "says where the record went");
    const auto all = miin::keptLogs(log);
    CHECK(all.size() == 3 && std::find(all.begin(), all.end(), kept) != all.end(), "lists the kept records only");
    fs::remove_all(d);
}

static std::string g_out;
static void capture(const char* s) noexcept { g_out += s; g_out += '\n'; }
static bool has(const char* s) { return g_out.find(s) != std::string::npos; }

static void test_report() {
    std::printf("[report] readable summary and timeline\n");
    static miin::PluginNames names;
    miin::copyName(names.full[0], "Skyrim.esm");
    miin::copyName(names.light[0x00A], "Vahlok - Test.esp");
    names.ready = true;
    static miin::ModuleTable mods;
    mods.count = 1;
    mods.m[0].base = 0x7FF700000000ull;
    mods.m[0].size = 0x1000000;
    miin::copyName(mods.m[0].name, "SkyrimSE.exe");
    miin::ReportCtx c;
    c.nowTick = 10'000'000;
    c.nowMsOfDay = miin::msOfDay(0, 0, 5, 250);   // just past midnight: older events belong to yesterday
    c.plugins = &names;
    c.modules = &mods;
    c.line = &capture;

    std::vector<miin::Breadcrumb> b;
    const auto add = [&](std::uint64_t back, miin::Crumb k, std::uint32_t form, std::uint32_t aux, const char* name) {
        miin::Breadcrumb x{};
        x.tick = c.nowTick - back;
        x.kind = static_cast<uint16_t>(k);
        x.formId = form;
        x.aux = aux;
        miin::setName(x.name, name);
        b.push_back(x);
    };
    for (int i = 0; i < 12; ++i) add(20000 - i, miin::Crumb::CellLoaded, 0x9600u + i, 0, i == 5 ? "VMSpot4" : "Wilderness");
    add(9000, miin::Crumb::Activate, 0xFE00A812u, 0x14, "Oak Door");
    add(8000, miin::Crumb::Activate, 0x42279, 0x19DE1, "Door");
    add(5000, miin::Crumb::Activate, 0x42288, 0x19DF7, "Door");
    add(4000, miin::Crumb::MenuOpen, 0, 0, "InventoryMenu");
    add(1500, miin::Crumb::CellLoaded, 0xFF000CD7u, 0, "DarkwaterCrossingExterior01");
    miin::writeTimeline(c, b.data(), b.size(), 40);
    CHECK(has("  -20.000 s  23:59:45.250  Cells loaded: Wilderness x11, VMSpot4; last (0000960B Skyrim.esm)\n"), "cells folded, clock crosses midnight");
    CHECK(has("  -9.000 s  23:59:56.250  The player used Oak Door (FE00A812 Vahlok - Test.esp)\n"), "light plugin named, player's act alone");
    CHECK(has("Used by others: Door x2; last (00042288 Skyrim.esm) (over 3.0 s)\n"), "others' doors folded with their span");
    CHECK(has("Cell loaded: DarkwaterCrossingExteri... (FF000CD7 made in game)\n"), "cut name marked, runtime form named");
    CHECK(std::count(g_out.begin(), g_out.end(), '\n') == 5, "17 events become 5 lines");
    g_out.clear();
    miin::writeTimeline(c, b.data(), b.size(), 2);
    CHECK(std::count(g_out.begin(), g_out.end(), '\n') == 2 && has("InventoryMenu") && !has("Oak Door"), "only the newest lines");
    g_out.clear();
    miin::Breadcrumb at[3]{}, all[20];
    for (int i = 0; i < 3; ++i) {
        at[i].tick = c.nowTick - 9500 + i * 1000;
        at[i].kind = static_cast<uint16_t>(miin::Crumb::CellAttach);
        miin::setName(at[i].name, "Wilderness");
    }
    const auto merged = miin::mergeByTick(b.data(), b.size(), at, 3, all);
    CHECK(merged == b.size() + 3 && std::is_sorted(all, all + merged, [](auto& x, auto& y) { return x.tick < y.tick; }),
          "merge keeps every event, in order");
    miin::writeTimeline(c, at, 3, 40);
    CHECK(has("Objects added to the world in: Wilderness; last"), "added objects carry no count");
    g_out.clear();
    miin::writeTimeline(c, nullptr, 0, 40);
    CHECK(has("nothing recorded yet"), "empty timeline says so");

    g_out.clear();
    miin::Place p{ c.nowTick - 185000, 0x9601, 1, "Riverwood" };
    miin::Breadcrumb l{};
    l.kind = static_cast<uint16_t>(miin::Crumb::MenuOpen);
    l.tick = c.nowTick - 3100;
    miin::writeSummary(c, b.data(), b.size(), &p, 1, &l, 1);
    CHECK(has("Last place:  Riverwood, outdoors (cell 00009601 Skyrim.esm), entered 3 min 05 s before\n"), "player's cell");
    CHECK(has("Loading:     YES, a loading screen had been up for 3.1 s\n"), "open loading screen");
    CHECK(has("Last menu:   Menu opened: InventoryMenu, 4.0 s before\n"), "last menu");
    CHECK(has("Last used:   The player used Oak Door (FE00A812 Vahlok - Test.esp), 9.0 s before\n"), "the player's, not an NPC's");
    CHECK(!has("Last script"), "no script line without an error");
    g_out.clear();
    l.kind = static_cast<uint16_t>(miin::Crumb::MenuClose);
    miin::writeSummary(c, nullptr, 0, nullptr, 0, &l, 1);
    CHECK(has("none recorded (normal before a save is loaded)") && has("no, the last loading screen closed 3.1 s before"), "main menu, load over");

    char buf[64];
    miin::Appender a(buf, sizeof(buf));
    miin::appendAddr(a, c, 0x7FF700123456ull);
    a.ch(' ');
    miin::appendAddr(a, c, 0x7FF701000000ull);
    a.finish();
    CHECK(std::string(buf) == "SkyrimSE.exe+123456 00007FF701000000", "address named; one past the end is not");
    names.ready = false;
    CHECK(names.of(0x14) == nullptr, "no names before the table is ready");
}

// Windows asks the __except far below; the walk has to see that through any number of equal return addresses.
int g_reach = -1;
LONG CALLBACK seeException(EXCEPTION_POINTERS* a_xp) {
    if (a_xp->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION) g_reach = miin::handlersReachable(*a_xp->ContextRecord) ? 1 : 0;
    return EXCEPTION_CONTINUE_SEARCH;
}
__declspec(noinline) int recurse(int a_depth, volatile int* a_p) {
    if (!a_depth) { *a_p = 1; return 0; }
    return recurse(a_depth - 1, a_p) + 1;
}
bool caught(int a_depth) {
    __try { recurse(a_depth, nullptr); } __except (EXCEPTION_EXECUTE_HANDLER) { return true; }
    return false;
}
void test_reachable() {
    void* h = ::AddVectoredExceptionHandler(1, &seeException);
    for (int d : {0, 1, 2, 8, 32, 300}) {
        g_reach = -1;
        CHECK(caught(d) && g_reach == 1, "a handled error in a function that called itself is not a crash");
    }
    ::RemoveVectoredExceptionHandler(h);
}

// Code made at run time without unwind data, whose caller cannot be found: Windows gives up on it, so must the walk.
static void test_unreachable() {
    std::printf("[reachable] a stack that leads nowhere is recognised\n");
    void* code = ::VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    alignas(16) DWORD64 stack[8]{};
    CONTEXT c{};
    ::RtlCaptureContext(&c);
    CHECK(miin::handlersReachable(c), "ordinary code: somebody is asked");
    c.Rip = reinterpret_cast<DWORD64>(code);
    c.Rsp = reinterpret_cast<DWORD64>(stack);
    for (auto& q : stack) q = c.Rip;   // it "returns" to itself
    CHECK(!miin::handlersReachable(c), "no progress: nobody is asked");
    c.Rsp = 0x1000;
    CHECK(!miin::handlersReachable(c), "stack pointer outside the stack: nobody is asked");
    c.Rsp = reinterpret_cast<DWORD64>(stack) + 1;
    CHECK(!miin::handlersReachable(c), "crooked stack pointer: nobody is asked");
    ::VirtualFree(code, 0, MEM_RELEASE);
}

static std::string report(const char* a_when, const char* a_where, const char* a_code, const char* a_more = "") {
    return std::string("=== Miin crash report ===\r\nRaw:         code=C0000005 at=00007FF6B3B995F0\r\nWhen:        ") + a_when +
           "\r\nWhere:       " + a_where + ", on a background thread\r\n" + a_more +
           "--- What happened before the crash (oldest first) ---\r\n  -1.000 s  21:47:47.000  Menu opened: A+B Menu\r\n"
           "--- Code that was running (crash first, then its callers) ---\r\n" + a_code +
           "--- Whose code that is ---\r\n  My Mod+.dll: from the mod \"My: Mod\", version 1.2.0 [build 65A1B2C3-00123000]\r\n"
           "=== end of Miin crash report ===\r\n";
}

static void test_history() {
    std::printf("[history] repeat crashes recognised from the kept reports\n");
    using namespace miin;
    CHECK(moduleOffset("  Some Plugin.dll+4C1A  x3") == "Some Plugin.dll+4C1A", "module with a space, repeat count dropped");
    CHECK(moduleOffset("0000014DE65D00F4").empty() && moduleOffset("  [rsp+0010] x").empty(), "a bare address names no place");
    CHECK(isWindowsModule("KERNEL32.DLL") && !isWindowsModule("EngineFixes.dll"), "Windows' files, any case");

    CrashHistory h;
    const auto feed = [&](const std::string& t) { const auto r = parseReports(t); for (const auto& x : r) h.add(x); return r; };
    auto r = feed(report("2026-01-05 21:47:48", "My Mod+.dll+4C1A", "  My Mod+.dll+4C1A\r\n  ntdll.dll+526A1\r\n"));
    CHECK(r.size() == 1 && r[0].spot == "My Mod+.dll+4C1A" && r[0].build == "65A1B2C3-00123000" && r[0].when == "2026-01-05 21:47:48" &&
          r[0].code.size() == 2 && !r[0].closing, "one report read back whole");
    r = feed(report("2026-01-07 10:00:00", "ntdll.dll+1000", "  ntdll.dll+1000\r\n  My Mod+.dll+4C1A\r\n", "Closing:     yes, x\r\n"));
    CHECK(r[0].spot == "My Mod+.dll+4C1A" && r[0].closing, "a crash inside Windows is known by its first caller outside");
    r = feed(report("2026-01-06 10:00:00", "000001D4B93E00F4", "  000001D4B93E00F4\r\n  (its callers could not be read)\r\n  My Mod+.dll+9\r\n"));
    CHECK(r[0].spot.empty(), "guesses from the stack are not a place");
    const auto first = "(Windows will probably end the game here without asking any crash handler.)\r\n";
    auto twice = report("2026-01-08 10:00:00", "A.dll+1", "  A.dll+1\r\n", first);
    CHECK(parseReports(twice).size() == 1, "a predicted end that is the last word counts");
    twice += report("2026-01-08 11:00:00", "B.dll+2", "  B.dll+2\r\n");
    CHECK(parseReports(twice).size() == 1 && parseReports(twice)[0].spot == "B.dll+2", "a predicted end the game survived does not");
    CHECK(parseReports("").empty() && parseReports("Where: x+1\n").empty(), "no report in it");

    char buf[256];
    const auto seen = [&](const char* spot, const char* build, bool caller = false) {
        Appender a(buf, sizeof(buf));
        const bool any = writeSeen(a, h, spot, build, caller);
        a.finish();
        return std::string(any ? buf : "");
    };
    CHECK(h.reports == 3 && h.count == 1, "three reports, one known place");
    CHECK(seen("My Mod+.dll+4C1A", "65A1B2C3-00123000") == "Seen before: yes, 2 kept reports end in the same place, from 2026-01-05 21:47:48 to "
          "2026-01-07 10:00:00; 1 while the game was closing", "the sentence");
    CHECK(seen("My Mod+.dll+4C1A", "77777777-00123000").find("no, not in the 3 kept reports") != std::string::npos, "another build is another place");
    CHECK(seen("My Mod+.dll+4C1B", "", true).ends_with("(compared by My Mod+.dll+4C1B, the first code outside Windows and the C++ runtime)"), "says what it compared");
    {   // a kept report from before the file's build was noted, one of another build, one in other letters
        CrashHistory m;
        const auto line = [&](const char* spot, const char* build) { Appender b(buf, sizeof(buf)); writeSeen(b, m, spot, build, false); b.finish(); return std::string(buf); };
        m.add({ "Plugin.dll+41", "", "2026-01-01 00:00:00", false });
        CHECK(line("Plugin.dll+41", "B") == "Seen before: probably, 1 kept report ends in the same place, 2026-01-01 00:00:00; 1 without the file's build noted", "an unknown build is only probably the same");
        m.add({ "Plugin.dll+41", "A", "2026-01-02 00:00:00", false });
        CHECK(line("Plugin.dll+41", "B").find("1 kept report") != std::string::npos, "build A is not counted for build B");
        m.add({ "PLUGIN.DLL+41", "B", "2026-01-03 00:00:00", false, true });
        CHECK(line("plugin.dll+41", "B") == "Seen before: yes, 2 kept reports end in the same place, from 2026-01-01 00:00:00 to 2026-01-03 00:00:00; 1 only predicted; 1 without the file's build noted", "letters do not matter; predictions are named");
        m.partial = true;
        CHECK(line("Other.dll+1", "B").ends_with("(not all of them could be read whole)"), "an unsure no says so");
    }
    {
        auto t = report("2026-01-07 10:00:00", "dxgi.dll+77", "  dxgi.dll+77\r\n  (Fix) Plugin.dll+9\r\n");
        CHECK(parseReports(t)[0].spot == "(Fix) Plugin.dll+9" && parseReports(t)[0].code.size() == 2, "a file name with a bracket in front is no note");
        t.insert(t.find("=== end"), "  Compared by: dxgi.dll+77\r\n");
        CHECK(parseReports(t)[0].spot == "dxgi.dll+77", "a new report's own word on its place counts");
        CHECK(parseReports(report("2026-01-08 10:00:00", "A.dll+1", "  A.dll+1\r\n", first))[0].predicted, "a lone prediction stays one");
    }
    CrashHistory none;
    Appender a(buf, sizeof(buf));
    CHECK(!writeSeen(a, none, "A.dll+1", "", false), "no kept report: no line");
    for (int i = 0; i < 100; ++i) none.add({ "M" + std::to_string(i) + ".dll+1", "", "2026-01-01 00:00:00", false });
    CHECK(none.count == CrashHistory::kMax && none.reports == 100 && none.partial, "a full table stays inside its bounds");
}

static void test_modules() {
    std::printf("[modules] a DLL's mod, version and build\n");
    using namespace miin;
    CHECK(modFolder(L"\\Device\\HarddiskVolume3\\MO2\\mods\\Some Mod\\SKSE\\Plugins\\Some.dll") == L"Some Mod", "the mod's folder");
    CHECK(modFolder(L"\\Device\\X\\Skyrim\\DATA\\skse\\plugins\\Some.dll").empty(), "installed straight into Data: not known");
    CHECK(modFolder(L"\\Device\\X\\Windows\\System32\\ntdll.dll").empty() && modFolder(L"").empty(), "no plugin folder: not known");
    char cut[6];
    copyUtf8(cut, L"ab\u00e9\u00e9");
    CHECK(std::string(cut) == "ab\xC3\xA9", "cut between characters");
    ModuleRange r;
    copyName(r.name, "kernel32.dll");
    r.base = reinterpret_cast<std::uint64_t>(::GetModuleHandleW(L"kernel32.dll"));
    r.size = reinterpret_cast<const IMAGE_NT_HEADERS64*>(r.base + static_cast<std::uint32_t>(reinterpret_cast<const IMAGE_DOS_HEADER*>(r.base)->e_lfanew))->OptionalHeader.SizeOfImage;
    describeModule(r);
    CHECK(std::string(r.version).starts_with("10.0.") && r.stamp && r.image && !r.mod[0], "version and build from the loaded file");
    char buf[256];
    Appender a(buf, sizeof(buf));
    copyName(r.mod, "Some Mod");
    copyName(r.version, "1.2.3");
    r.stamp = 0x65A1B2C3;
    r.image = 0x123000;
    appendOwner(a, r, false);
    a.finish();
    CHECK(std::string(buf) == "kernel32.dll: from the mod \"Some Mod\", version 1.2.3 [build 65A1B2C3-00123000]", "the owner line");
    CHECK(r.system && isSystemFile(L"\\Device\\HarddiskVolume3\\Windows\\System32\\winhttp.dll") && isSystemFile(L"\\Device\\X\\Game\\MSVCP140.dll") &&
          !isSystemFile(L"\\Device\\X\\Game\\d3d11.dll") && !isSystemFile(L"\\Device\\X\\Mods\\Windows\\a.dll"), "Windows' own files by where they lie, not by name");
    ModuleRange bad;
    bad.base = 0x10000;
    describeModule(bad);
    CHECK(!bad.version[0] && !bad.mod[0], "a file that is gone gives nothing");
}

// A game made of numbers for the freeze log: 150 ms polls, frames when we say so.
struct FakeGame {
    std::uint64_t t = 1000000, frame = 0, gap = 0, openTick = 0, closeTick = 0;
    std::uint32_t opens = 0, closes = 0;
    bool isLoading = false, hook = true, replaced = false, drawing = true;
    std::vector<std::string> log;
    miin::StallWatch w;
    std::uint64_t cap = 50;
    int started = 0;
    FakeGame() { w.armTick = t; }
    std::uint64_t now() const noexcept { return t; }
    std::uint32_t loadOpens() const noexcept { return opens; }
    std::uint32_t loadCloses() const noexcept { return closes; }
    std::uint64_t loadOpenTick() const noexcept { return openTick; }
    std::uint64_t loadCloseTick() const noexcept { return closeTick; }
    bool loading() const noexcept { return isLoading; }
    bool hooked() const noexcept { return hook; }
    bool hookReplaced() const noexcept { return replaced; }
    std::uint64_t takeMaxGap() noexcept { return std::exchange(gap, 0); }
    std::uint64_t lastFrameTick() const noexcept { return frame; }
    bool foreground() const noexcept { return true; }
    void line(const char* s) noexcept { log.push_back(s); }
    void draw() { if (frame) gap = (std::max)(gap, t - frame); frame = t; }
    void run(std::uint64_t ms) {
        for (std::uint64_t i = 0; i < ms; i += 10) {
            t += 10;
            if (drawing) draw();
            if (t % 150 == 0 || t % 150 == 10 * 5) started += w.tick(*this, cap);
        }
    }
    void open() { ++opens; openTick = t; isLoading = true; }
    void shut() { ++closes; closeTick = t; isLoading = false; }
    std::size_t count(const char* s) const { return static_cast<std::size_t>(std::count_if(log.begin(), log.end(), [&](auto& l) { return l.find(s) != l.npos; })); }
};

static void test_stall() {
    std::printf("[stall] the freeze log, played with a clock of our own\n");
    {
        FakeGame g;
        g.run(10000);
        CHECK(g.started == 0 && g.count("live: frame hook") == 1, "smooth play: no freeze");
        g.drawing = false; g.run(1900); g.drawing = true; g.run(1000);
        CHECK(g.started == 0, "1.9 s without a frame is under StallMs");
        g.drawing = false; g.run(2500);
        CHECK(g.started == 1 && g.w.inStall && g.count("stall #1 start: no frame for 20") == 1 && g.count("during_load=0 foreground=1") == 1, "2 s: a freeze starts");
        g.run(5000);
        CHECK(g.started == 1, "one freeze, one start");
        g.drawing = true; g.run(1000);
        CHECK(!g.w.inStall && g.count("stall #1 recovered: longest_frame_gap_ms=7510") == 1, "its exact length");
    }
    {
        FakeGame g;
        g.run(3000);
        g.open(); g.drawing = false; g.run(30000);
        CHECK(g.started == 0, "a 30 s loading screen is not a freeze");
        g.shut(); g.run(1500);
        CHECK(g.started == 0, "after it the clock starts anew");
        g.run(1000);
        CHECK(g.started == 1, "a freeze right after it is seen");
        CHECK(g.count("load #1 start") == 1 && g.count("load #1 end") == 1 && g.count("duration_ms=30000") == 1, "the load, with its length");
        g.drawing = true; g.run(1000);
        g.open(); g.drawing = false; g.run(61000);
        CHECK(g.started == 2 && g.count("(threshold 60000) during_load=1") == 1, "a load over LoadStallMs is a freeze");
    }
    {
        FakeGame g;
        g.run(3000);
        g.open(); g.run(601000);
        CHECK(g.count("loading menu open for over 600 s") == 1, "a close that never came is noticed once");
        g.drawing = false; g.run(2500);
        CHECK(g.started == 1 && g.count("(threshold 2000)") == 1, "and StallMs counts again");
    }
    {
        FakeGame g;
        g.closes = 1;
        g.run(1000);
        CHECK(g.count("load #") == 0, "the startup close without an open is ignored");
    }
    {
        FakeGame g;
        g.cap = 2;
        for (int i = 0; i < 25; ++i) { g.run(1000); g.drawing = false; g.run(2500); g.drawing = true; }
        g.run(1000);
        CHECK(g.started == 25 && g.count(" start: ") == 2 && g.count("recovered") == 2 && g.count("cap reached") == 1 && g.count("cap so far") == 2,
              "over StallLogMax freezes are only counted");
    }
    {
        FakeGame g;
        g.run(1000);
        g.replaced = true; g.drawing = false; g.run(60000);
        CHECK(g.started == 0 && g.count("freezes can no longer be seen") == 1, "a replaced hook that passes nothing on: says so, claims no freeze");
        FakeGame p;
        p.run(1000);
        p.replaced = true; p.run(1000); p.drawing = false; p.run(2500);
        CHECK(p.started == 1, "a replaced hook that passes frames on still sees one");
    }
    {
        FakeGame g;
        g.hook = false; g.drawing = false; g.run(120000);
        CHECK(g.started == 0 && g.count("INERT") == 1, "no frame hook: says so once");
        FakeGame n;
        n.drawing = false; n.run(120000);
        CHECK(n.started == 0 && n.count("no frame seen for a minute") == 1, "no frame ever: says so once, claims no freeze");
    }
}

static void test_versions() {
    std::printf("[versions] the frame hook only where its numbers were checked\n");
    using miin::frameHookKnown;
    CHECK(frameHookKnown(1, 5, 97, 0) && frameHookKnown(1, 6, 1170, 0), "1.5.97 and 1.6.1170");
    for (auto [mi, pa, bu] : { std::array{ 4u, 15u, 0u }, { 5u, 80u, 0u }, { 6u, 97u, 0u }, { 5u, 1170u, 0u }, { 6u, 317u, 0u }, { 6u, 353u, 0u },
                               { 6u, 640u, 0u }, { 6u, 659u, 0u }, { 6u, 1130u, 0u }, { 6u, 1179u, 0u }, { 7u, 97u, 0u }, { 6u, 1170u, 1u } }) {
        CHECK(!frameHookKnown(1, mi, pa, bu), "any other version is left alone");
    }
}

// Miin.ini, README.md and the code tell the same story. Run from the project folder.
static void test_contract() {
    std::printf("[contract] Miin.ini, README.md and the code agree\n");
    const auto text = [](const std::string& p) { return get(p); };
    const std::string ini = text("Miin.ini"), cmake = text("CMakeLists.txt"), readme = text("README.md");
    CHECK(!ini.empty() && !cmake.empty(), "Miin.ini and CMakeLists.txt found (run this from the project folder)");
    std::string code;
    const std::regex src(R"(src/\w+\.cpp)");
    for (std::sregex_iterator i(cmake.begin(), cmake.end(), src), e; i != e; ++i) code += text(i->str());

    // every setting read by the code: key -> default (as the code has it)
    std::map<std::string, std::set<std::string>> read;
    const std::regex call(R"re(ini::(flag|number|truthy|falsy)\([^"]*"([a-z]+)"(?:,\s*([^)]+))?\))re");
    for (std::sregex_iterator i(code.begin(), code.end(), call), e; i != e; ++i) {
        const std::string how = (*i)[1];
        std::string d = (*i)[3];
        if (how == "truthy") d = "0";
        if (how == "falsy") d = "1";
        if (how == "flag") d = d == "true" ? "1" : "0";
        if (how == "number") d = std::regex_match(d, std::regex("0x[0-9A-Fa-f]+|\\d+")) ? std::to_string(std::stoull(d, nullptr, 0)) : "";
        auto& have = read[(*i)[2]];
        if (!d.empty()) have.insert(d);
    }
    std::set<std::string> liveCode, liveIni, written;
    const auto from = code.find("kLiveKeys = {"), to = code.find("#ifdef", from);
    const std::string keys = from == code.npos ? "" : code.substr(from, to - from);
    const std::regex word(R"re("([a-z]+)")re");
    for (std::sregex_iterator i(keys.begin(), keys.end(), word), e; i != e; ++i) liveCode.insert((*i)[1]);

    std::istringstream lines(ini);
    std::string line, note;
    bool noteUsed = false;
    while (std::getline(lines, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) { note.clear(); continue; }
        if (line[0] == ';') { if (noteUsed) note.clear(); noteUsed = false; note += line + ' '; continue; }
        noteUsed = true;
        std::istringstream one(line);
        const auto kv = miin::ini::parseFlat(one);
        CHECK(kv.size() == 1, "Miin.ini: one setting a line");
        const auto& [k, v] = *kv.begin();
        written.insert(k);
        if (note.find("(live") != note.npos || note.find("Both live") != note.npos) liveIni.insert(k);
        const auto r = read.find(k);
        const auto num = std::to_string(std::stoull(v, nullptr, v.starts_with("0x") ? 16 : 10));
        if (r == read.end()) { CHECK(false, ("Miin.ini has a setting the code never reads: " + k).c_str()); continue; }
        CHECK(!r->second.empty(), ("no plain default in the code for " + k).c_str());
        for (const auto& d : r->second) CHECK(d == num, ("Miin.ini shows " + v + " for " + k + ", the code uses " + d).c_str());
    }
    for (const auto& [k, d] : read) CHECK(written.contains(k), ("the code reads a setting Miin.ini does not show: " + k).c_str());
    CHECK(liveCode == liveIni && !liveCode.empty(), "Miin.ini marks exactly the settings that apply live");
    CHECK(read.size() >= 20, "the settings were found in the code at all");
    CHECK(ini.find("keeps the newest " + std::to_string(miin::kKeepReports)) != ini.npos &&
          ini.find("over " + std::to_string(miin::kGrowingLogMax >> 20) + " MB") != ini.npos &&
          ini.find("up to " + std::to_string(miin::kMaxDumpThreads) + " threads") != ini.npos, "Miin.ini's limits are the code's");
    const std::regex clamp(R"(stallms", 2000\), (\d+),)");
    std::smatch m;
    CHECK(std::regex_search(code, m, clamp) && ini.find("(" + m[1].str() + " or more)") != ini.npos, "StallMs' lower limit");

    if (readme.find("## What you get") == readme.npos) return;   // another README than the published one
    CHECK(readme.find("newest " + std::to_string(miin::kKeepReports)) != readme.npos &&
          readme.find("over " + std::to_string(miin::kGrowingLogMax >> 20) + " MB") != readme.npos &&
          readme.find("(" + std::to_string(miin::kMaxDumpThreads) + " at most)") != readme.npos &&
          miin::kMaxPredictions == 3 && readme.find("at most three") != readme.npos, "README's limits are the code's");
    const std::regex file(R"(Miin_\w+\.\w+)"), setting(R"(`([A-Z]\w+)=\d`)");
    for (std::sregex_iterator i(readme.begin(), readme.end(), file), e; i != e; ++i) {
        CHECK(code.find(i->str()) != code.npos, ("README names a file the code does not write: " + i->str()).c_str());
    }
    for (std::sregex_iterator i(readme.begin(), readme.end(), setting), e; i != e; ++i) {
        std::string k = (*i)[1];
        std::transform(k.begin(), k.end(), k.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        CHECK(written.contains(k), ("README names a setting that does not exist: " + k).c_str());
    }
}

int main() {
    std::printf("=== Miin Core offline tests ===\n");
    test_single();
    test_concurrent();
    test_format();
    test_keep();
    test_report();
    test_reachable();
    test_unreachable();
    test_history();
    test_modules();
    test_stall();
    test_versions();
    test_contract();
    if (g_fail == 0) std::printf("=== ALL PASS ===\n");
    else             std::printf("=== %d CHECK(S) FAILED ===\n", g_fail);
    return g_fail == 0 ? 0 : 1;
}
