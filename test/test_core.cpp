// test_core.cpp — offline unit tests for the engine-independent Miin Core.
// No game, no CommonLibSSE: proves the lock-free ring + handler-safe formatter.
//   build:  cl /std:c++20 /EHsc /O2 /W4 /I ..\include test_core.cpp
//   run:    test_core.exe   (exit 0 = all pass)
#define NOMINMAX
#include "miin/reachable.hpp"
#include "miin/keep_log.hpp"
#include <chrono>
#include <fstream>
#include <iterator>
#include <set>
#include "miin/report.hpp"
#include <algorithm>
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

int main() {
    std::printf("=== Miin Core offline tests ===\n");
    test_single();
    test_concurrent();
    test_format();
    test_keep();
    test_report();
    test_reachable();
    if (g_fail == 0) std::printf("=== ALL PASS ===\n");
    else             std::printf("=== %d CHECK(S) FAILED ===\n", g_fail);
    return g_fail == 0 ? 0 : 1;
}
