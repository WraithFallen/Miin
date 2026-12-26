// report.hpp -- the readable part of Miin's crash report and hang dump.
// Same rules as format.hpp: no heap, no CRT formatting, no engine calls, caller-owned buffers. Everything it names
// (plugins, modules, the player's cell) was copied into plain tables while the game was healthy. Engine-independent,
// so test/test_core.cpp runs it without the game.
#pragma once
#include "format.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace miin {

inline constexpr std::uint32_t kPlayerRef = 0x14;

// Where the player was: one record per cell the player entered.
struct Place {
    std::uint64_t tick;
    std::uint32_t formId;
    std::uint32_t exterior;
    char name[48];
};
static_assert(sizeof(Place) % 8 == 0, "the ring copies whole 64-bit words");

template <std::size_t N>
inline void copyName(char (&dst)[N], const char* src) noexcept {
    std::size_t i = 0;
    for (; src && i + 1 < N && src[i]; ++i) dst[i] = src[i];
    for (; i < N; ++i) dst[i] = '\0';
}

// Load order -> plugin file name. Filled once at kDataLoaded, then `ready` is set and it never changes.
struct PluginNames {
    static constexpr std::size_t kLen = 72;
    char full[256][kLen]{};
    char light[4096][kLen]{};
    std::atomic<bool> ready{false};

    const char* of(std::uint32_t a_form) const noexcept {
        if (!ready.load(std::memory_order_acquire)) return nullptr;
        const std::uint32_t top = a_form >> 24;
        if (top == 0xFF) return nullptr;
        const char* s = top == 0xFE ? light[(a_form >> 12) & 0xFFF] : full[top];
        return s[0] ? s : nullptr;
    }
};

inline constexpr std::size_t kModName = 96;

struct ModuleRange {
    std::uint64_t base = 0;
    std::uint64_t size = 0;
    char name[64]{};
    char mod[kModName]{};    // the mod's folder; empty when unknown
    char plugin[kModName]{}; // what the plugin calls itself; empty when it says nothing
    bool system = false;     // a file of Windows or of the C++ runtime
    char version[24]{};
    std::uint32_t stamp = 0;   // build: link time and image size
    std::uint32_t image = 0;
};

struct ModuleTable {
    static constexpr std::size_t kMax = 768;
    ModuleRange m[kMax];
    std::size_t count = 0;

    const ModuleRange* find(std::uint64_t a_addr) const noexcept {
        for (std::size_t i = 0; i < count; ++i) {
            if (a_addr >= m[i].base && a_addr - m[i].base < m[i].size) return &m[i];
        }
        return nullptr;
    }
};

struct ReportCtx {
    std::uint64_t nowTick = 0;       // GetTickCount64 at the crash or dump
    std::uint32_t nowMsOfDay = 0;    // local time of day at that same moment
    const PluginNames* plugins = nullptr;
    const ModuleTable* modules = nullptr;
    void (*line)(const char*) noexcept = nullptr;
};

inline std::uint32_t msOfDay(unsigned h, unsigned m, unsigned s, unsigned ms) noexcept {
    return ((h * 60u + m) * 60u + s) * 1000u + ms;
}

inline void padded(Appender& a, std::uint64_t v, int width) noexcept {
    std::uint64_t p = 1;
    for (int i = 1; i < width; ++i) p *= 10;
    for (; p; p /= 10) a.ch(static_cast<char>('0' + (v / p) % 10));
}

// "12.345 s"
inline void appendSeconds(Appender& a, std::uint64_t ms) noexcept {
    a.dec(ms / 1000);
    a.ch('.');
    padded(a, ms % 1000, 3);
    a.str(" s");
}

// "4.2 s", "3 min 05 s", "2 h 07 min": for sentences
inline void appendSpan(Appender& a, std::uint64_t ms) noexcept {
    const std::uint64_t s = ms / 1000;
    if (s < 60) {
        a.dec(s);
        a.ch('.');
        a.dec(ms % 1000 / 100);
        a.str(" s");
    } else if (s < 3600) {
        a.dec(s / 60);
        a.str(" min ");
        padded(a, s % 60, 2);
        a.str(" s");
    } else {
        a.dec(s / 3600);
        a.str(" h ");
        padded(a, s / 60 % 60, 2);
        a.str(" min");
    }
}

inline void appendClock(Appender& a, const ReportCtx& c, std::uint64_t a_tick) noexcept {
    constexpr std::uint64_t kDay = 86400000ull;
    const std::uint64_t back = (c.nowTick > a_tick ? c.nowTick - a_tick : 0) % kDay;
    const std::uint64_t t = (c.nowMsOfDay + kDay - back) % kDay;
    padded(a, t / 3600000, 2);
    a.ch(':');
    padded(a, t / 60000 % 60, 2);
    a.ch(':');
    padded(a, t / 1000 % 60, 2);
    a.ch('.');
    padded(a, t % 1000, 3);
}

inline std::uint64_t ago(const ReportCtx& c, std::uint64_t a_tick) noexcept {
    return c.nowTick > a_tick ? c.nowTick - a_tick : 0;
}

// "0001A26F Skyrim.esm"
inline void appendForm(Appender& a, const ReportCtx& c, std::uint32_t a_form) noexcept {
    a.hex(a_form, 8);
    if ((a_form >> 24) == 0xFF) {
        a.str(" made in game");
    } else if (const char* p = c.plugins ? c.plugins->of(a_form) : nullptr) {
        a.ch(' ');
        a.str(p);
    }
}

// "SkyrimSE.exe+123456", or the bare address when no module holds it
inline void appendAddr(Appender& a, const ReportCtx& c, std::uint64_t a_addr) noexcept {
    const ModuleRange* m = c.modules ? c.modules->find(a_addr) : nullptr;
    if (!m) {
        a.hex(a_addr, 16);
        return;
    }
    a.str(m->name);
    a.ch('+');
    const std::uint64_t off = a_addr - m->base;
    int digits = 1;
    while (digits < 16 && (off >> (digits * 4))) ++digits;
    a.hex(off, digits);
}

// "65A1B2C3-00123000", link time and size: tells one build of a file from another in all but contrived cases
inline void appendBuild(Appender& a, const ModuleRange& m) noexcept {
    a.hex(m.stamp, 8);
    a.ch('-');
    a.hex(m.image, 8);
}

// "SomePlugin.dll: from the mod "Some Mod", version 1.2.3 [build 65A1B2C3-00123000]"
inline void appendOwner(Appender& a, const ModuleRange& m, bool a_game) noexcept {
    a.str(m.name);
    a.str(": ");
    if (a_game) {
        a.str("the game");
    } else if (m.mod[0]) {
        a.str("from the mod \"");
        a.str(m.mod);
        a.ch('"');
    } else if (m.plugin[0]) {
        a.str("the plugin \"");
        a.str(m.plugin);
        a.ch('"');
    } else {
        a.str("mod not known");
    }
    if (m.version[0]) {
        a.str(", version ");
        a.str(m.version);
    }
    a.str(" [build ");
    appendBuild(a, m);
    a.ch(']');
}

inline const char* crashKind(std::uint32_t a_code) noexcept {
    switch (a_code) {
        case 0xC0000005: return "bad memory access";
        case 0xC0000006: return "a file could not be read from disk";
        case 0xC000001D: return "illegal instruction";
        case 0xC0000025: return "the game could not continue after an error";
        case 0xC0000094: return "division by zero";
        case 0xC0000096: return "forbidden instruction";
        case 0xC00000FD: return "stack overflow (too many nested calls, often code that kept calling itself)";
        case 0xC0000374: return "damaged heap memory";
        case 0xC0000409: return "the program stopped itself (fail-fast)";
        case 0xC0000602: return "the program stopped itself (fail-fast)";
        case 0xE06D7363: return "a C++ error nobody handled";
        default:         return "error";
    }
}

inline void appendCrumbName(Appender& a, const Breadcrumb& b) noexcept {
    if (!b.name[0]) {
        a.str("(no name)");
        return;
    }
    a.field(b.name, sizeof(b.name));
    if (b.name[sizeof(b.name) - 2]) a.str("...");   // the record holds 23 characters
}

inline bool isCell(std::uint16_t k) noexcept {
    const auto c = static_cast<Crumb>(k);
    return c == Crumb::CellAttach || c == Crumb::CellDetach || c == Crumb::CellLoaded;
}

inline bool sameName(const Breadcrumb& x, const Breadcrumb& y) noexcept {
    for (std::size_t i = 0; i < sizeof(x.name); ++i) {
        if (x.name[i] != y.name[i]) return false;
        if (!x.name[i]) return true;
    }
    return true;
}

// May b join the line that starts with a? What the player did, loads and local events always get their own line.
inline bool folds(const Breadcrumb& a, const Breadcrumb& b) noexcept {
    if (a.kind != b.kind) return false;
    if (isCell(a.kind)) return true;
    const auto k = static_cast<Crumb>(a.kind);
    if (k == Crumb::Activate) return a.aux != kPlayerRef && b.aux != kPlayerRef;
    if (k == Crumb::MenuOpen || k == Crumb::MenuClose) return b.tick - a.tick < 100;   // HUD parts come and go together
    return k == Crumb::PapyrusError && sameName(a, b);
}

// "Wilderness x12, VMSpot4 and 3 more": distinct names of one folded line
inline void appendNames(Appender& a, const Breadcrumb* b, std::size_t n, bool a_counts = true) noexcept {
    constexpr std::size_t kShow = 8;
    std::size_t shown = 0, rest = 0;
    for (std::size_t i = 0; i < n; ++i) {
        bool seen = false;
        for (std::size_t j = 0; j < i && !seen; ++j) seen = sameName(b[j], b[i]);
        if (seen) continue;
        if (shown == kShow) {
            ++rest;
            continue;
        }
        std::size_t times = 0;
        for (std::size_t j = i; j < n; ++j) times += sameName(b[j], b[i]);
        if (shown++) a.str(", ");
        appendCrumbName(a, b[i]);
        if (a_counts && times > 1) {
            a.str(" x");
            a.dec(times);
        }
    }
    if (rest) {
        a.str(" and ");
        a.dec(rest);
        a.str(" more");
    }
}

// The text of one line for b[0..n), which all fold together.
inline void appendEvent(Appender& a, const ReportCtx& c, const Breadcrumb* b, std::size_t n) noexcept {
    const Breadcrumb& f = b[0];
    const Breadcrumb& last = b[n - 1];
    const auto k = static_cast<Crumb>(f.kind);
    const auto id = [&](std::uint32_t form) {
        a.str(" (");
        appendForm(a, c, form);
        a.ch(')');
    };
    switch (k) {
        case Crumb::CellLoaded:
            a.str(n > 1 ? "Cells loaded: " : "Cell loaded: ");
            appendNames(a, b, n);
            if (n > 1) a.str("; last");
            id(last.formId);
            break;
        case Crumb::CellAttach:
        case Crumb::CellDetach:
            a.str(n > 1 ? "Objects " : "Object ");
            a.str(k == Crumb::CellAttach ? "added to the world in: " : "removed from the world in: ");
            appendNames(a, b, n, false);   // only the newest of these are kept, so a count would be wrong
            if (n > 1) a.str("; last");
            id(last.formId);
            break;
        case Crumb::Activate:
            if (n > 1) {
                a.str("Used by others: ");
                appendNames(a, b, n);
                a.str("; last");
                id(last.formId);
                break;
            }
            a.str(f.aux == kPlayerRef ? "The player used " : "Used by another: ");
            appendCrumbName(a, f);
            id(f.formId);
            if (f.aux && f.aux != kPlayerRef) {
                a.str(" by ");
                appendForm(a, c, f.aux);
            }
            break;
        case Crumb::MenuOpen:
        case Crumb::MenuClose:
            a.str(n > 1 ? "Menus " : "Menu ");
            a.str(k == Crumb::MenuOpen ? "opened: " : "closed: ");
            appendNames(a, b, n);
            break;
        case Crumb::LoadGame:
            a.str("A save was loaded");
            break;
        case Crumb::LocalEvent:
            a.str("Local event: ");
            appendCrumbName(a, f);
            a.str(" x");
            a.dec(f.aux);
            break;
        case Crumb::PapyrusError:
            a.str("Papyrus error: ");
            appendCrumbName(a, f);
            if (n > 1) {
                a.str(" x");
                a.dec(n);
            }
            break;
        default:
            a.str("Unknown event");
            break;
    }
}

// Merge two snapshots, each oldest first, into one (out holds an + bn).
inline std::size_t mergeByTick(const Breadcrumb* a, std::size_t an, const Breadcrumb* b, std::size_t bn,
                               Breadcrumb* out) noexcept {
    std::size_t i = 0, j = 0, n = 0;
    while (i < an || j < bn) {
        out[n++] = j == bn || (i < an && a[i].tick <= b[j].tick) ? a[i++] : b[j++];
    }
    return n;
}

// Newest a_maxLines lines of the timeline, oldest first. Line shape (oculory.py reads it back):
//   "  -12.345 s  00:56:01.234  Menu opened: Loading Menu"
inline void writeTimeline(const ReportCtx& c, const Breadcrumb* b, std::size_t n, std::size_t a_maxLines) noexcept {
    std::size_t groups = 0;
    for (std::size_t i = 0; i < n; ++groups) {
        std::size_t j = i + 1;
        while (j < n && folds(b[i], b[j])) ++j;
        i = j;
    }
    if (!n) {
        c.line("  (nothing recorded yet)");
        return;
    }
    std::size_t g = 0;
    for (std::size_t i = 0; i < n; ++g) {
        std::size_t j = i + 1;
        while (j < n && folds(b[i], b[j])) ++j;
        if (groups - g <= a_maxLines) {
            char buf[320];
            Appender a(buf, sizeof(buf));
            a.str("  -");
            appendSeconds(a, ago(c, b[i].tick));
            a.str("  ");
            appendClock(a, c, b[i].tick);
            a.str("  ");
            appendEvent(a, c, b + i, j - i);
            if (b[j - 1].tick > b[i].tick + 1000) {
                a.str(" (over ");
                appendSpan(a, b[j - 1].tick - b[i].tick);
                a.ch(')');
            }
            a.finish();
            c.line(buf);
        }
        i = j;
    }
}

// The few lines a player needs first. a_places and a_loads are oldest first, like every ring snapshot.
inline void writeSummary(const ReportCtx& c, const Breadcrumb* b, std::size_t n, const Place* a_places,
                         std::size_t a_placeCount, const Breadcrumb* a_loads, std::size_t a_loadCount) noexcept {
    char buf[256];
    const auto when = [&](Appender& a, std::uint64_t tick) {
        appendSpan(a, ago(c, tick));
        a.str(" before");
    };
    {
        Appender a(buf, sizeof(buf));
        a.str("Last place:  ");
        if (!a_placeCount) {
            a.str("none recorded (normal before a save is loaded)");
        } else {
            const Place& p = a_places[a_placeCount - 1];
            a.field(p.name, sizeof(p.name));
            if (p.formId) {
                a.str(p.exterior ? ", outdoors (cell " : " (cell ");
                appendForm(a, c, p.formId);
                a.ch(')');
            }
            a.str(", entered ");
            when(a, p.tick);
        }
        a.finish();
        c.line(buf);
    }
    {
        Appender a(buf, sizeof(buf));
        a.str("Loading:     ");
        if (!a_loadCount) {
            a.str("no loading screen recorded");
        } else {
            const Breadcrumb& l = a_loads[a_loadCount - 1];
            if (static_cast<Crumb>(l.kind) == Crumb::MenuOpen) {
                a.str("YES, a loading screen had been up for ");
                appendSpan(a, ago(c, l.tick));
            } else {
                a.str("no, the last loading screen closed ");
                when(a, l.tick);
            }
        }
        a.finish();
        c.line(buf);
    }
    const auto last = [&](const char* a_label, auto a_match) {
        for (std::size_t i = n; i-- > 0;) {
            if (!a_match(b[i])) continue;
            Appender a(buf, sizeof(buf));
            a.str(a_label);
            appendEvent(a, c, b + i, 1);
            a.str(", ");
            when(a, b[i].tick);
            a.finish();
            c.line(buf);
            return;
        }
    };
    last("Last menu:   ", [](const Breadcrumb& x) {
        return static_cast<Crumb>(x.kind) == Crumb::MenuOpen || static_cast<Crumb>(x.kind) == Crumb::MenuClose;
    });
    last("Last used:   ", [](const Breadcrumb& x) {
        return static_cast<Crumb>(x.kind) == Crumb::Activate && x.aux == kPlayerRef;
    });
    last("Last script: ", [](const Breadcrumb& x) { return static_cast<Crumb>(x.kind) == Crumb::PapyrusError; });
}

}  // namespace miin
