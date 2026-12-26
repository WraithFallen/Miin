// history.hpp -- has this crash happened before? The kept reports are read once at launch into a plain table; at a crash
// the table is only compared with. Engine-independent, so test/test_core.cpp runs it without the game.
#pragma once
#include "format.hpp"
#include "limits.hpp"

#include <algorithm>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace miin {

// Code of Windows and of the C++ runtime: very different crashes end in the same few places there, so such a place says
// nothing about whether two crashes are the same one. The first code outside it does. A new report says itself which place
// it goes by (kGoesBy), decided by where the file really lies; this list serves reports written before that.
inline bool isWindowsModule(std::string_view a_name) noexcept {
    static constexpr std::string_view kNames[] = {
        "ntdll.dll", "kernel32.dll", "kernelbase.dll", "ucrtbase.dll", "vcruntime140.dll", "vcruntime140_1.dll",
        "msvcp140.dll", "msvcrt.dll", "user32.dll", "win32u.dll", "gdi32.dll", "gdi32full.dll", "combase.dll",
        "ole32.dll", "rpcrt4.dll", "ws2_32.dll", "d3d11.dll", "dxgi.dll", "d3dcompiler_47.dll", "advapi32.dll" };
    for (const auto n : kNames) {
        if (n.size() == a_name.size() &&
            std::equal(n.begin(), n.end(), a_name.begin(), [](char x, char y) {
                return x == (y >= 'A' && y <= 'Z' ? static_cast<char>(y + 32) : y);
            })) {
            return true;
        }
    }
    return false;
}

inline char foldCase(char c) noexcept { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; }
inline bool samePlace(std::string_view a, std::string_view b) noexcept {   // Windows' file names have no case
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) { return foldCase(x) == foldCase(y); });
}

struct PastCrash {
    std::string spot;    // "SomePlugin.dll+4C1A": the crash, or its first caller outside Windows; may be empty
    std::string build;   // "65A1B2C3-00123000" of that file, when the report has it
    std::string when;    // " 21:47:48"
    bool closing = false;
    bool predicted = false;   // "Windows will probably end the game here", and nothing after it says more
};

// "Some Plugin.dll+4C1A  x3" -> "Some Plugin.dll+4C1A"; empty for a bare address
inline std::string_view moduleOffset(std::string_view a_s) noexcept {
    while (!a_s.empty() && a_s.front() == ' ') a_s.remove_prefix(1);
    const auto dot = a_s.rfind('+');
    if (dot == std::string_view::npos || dot == 0) return {};
    std::size_t end = dot + 1;
    while (end < a_s.size() && ((a_s[end] >= '0' && a_s[end] <= '9') || (a_s[end] >= 'A' && a_s[end] <= 'F'))) ++end;
    if (end == dot + 1 || (end < a_s.size() && a_s[end] != ' ' && a_s[end] != '\r')) return {};
    return a_s.substr(0, end);
}

inline std::string_view moduleOf(std::string_view a_spot) noexcept { return a_spot.substr(0, a_spot.rfind('+')); }

inline constexpr std::string_view kReportHead = "=== Miin crash report ===";
inline constexpr std::string_view kCodeHead = "--- Code that was running";
inline constexpr std::string_view kOwnerHead = "--- Whose code that is ---";
inline constexpr std::string_view kGoesBy = "  Compared by: ";
inline constexpr std::string_view kGuesses = "  (its callers could not be read";
inline constexpr std::string_view kPredicted = "(Windows will probably end the game here";

// One report of a kept file, line by line. a_code receives every "module+offset" of the code list, the crash first.
struct ParsedReport : PastCrash {
    std::string goesBy;
    std::vector<std::string> code;
    std::vector<std::pair<std::string, std::string>> builds;   // module, build
};

inline std::vector<ParsedReport> parseReports(std::string_view a_text) {
    std::vector<ParsedReport> out;
    enum { kSummary, kCode, kOwner, kOther } part = kOther;
    std::string where;
    const auto close = [&] {
        if (out.empty()) return;
        auto& r = out.back();
        const auto fits = [&](std::string_view s) { return !s.empty() && !isWindowsModule(moduleOf(s)); };
        if (!r.goesBy.empty()) {
            r.spot = r.goesBy;
        } else if (fits(where)) {
            r.spot = where;
        } else {
            for (const auto& c : r.code) {
                if (fits(c)) { r.spot = c; break; }
            }
        }
        for (const auto& [m, b] : r.builds) {
            if (!r.spot.empty() && samePlace(m, moduleOf(r.spot))) r.build = b;
        }
    };
    while (!a_text.empty()) {
        const auto nl = a_text.find('\n');
        auto line = a_text.substr(0, nl);
        a_text.remove_prefix(nl == std::string_view::npos ? a_text.size() : nl + 1);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (line == kReportHead) {
            close();
            out.emplace_back();
            where.clear();
            part = kSummary;
        } else if (out.empty()) {
            continue;
        } else if (line.starts_with("---") || line.starts_with("===")) {
            part = line.starts_with(kCodeHead) ? kCode : line == kOwnerHead ? kOwner : kOther;
        } else if (part == kSummary) {
            const auto value = [&](std::string_view label) {
                auto v = line.substr(label.size());
                while (!v.empty() && v.front() == ' ') v.remove_prefix(1);
                return v;
            };
            if (line.starts_with("When:")) {
                out.back().when = value("When:");
            } else if (line.starts_with("Where:")) {
                const auto v = value("Where:");
                where = moduleOffset(v.substr(0, v.find(", on ")));
            } else if (line.starts_with("Closing:")) {
                out.back().closing = value("Closing:").starts_with("yes");
            } else if (line.starts_with(kPredicted)) {
                out.back().predicted = true;
            }
        } else if (part == kCode) {
            if (line.starts_with(kGuesses)) {   // from here on: addresses lying on the stack, not all of them callers
                part = kOther;
            } else if (const auto m = moduleOffset(line); !m.empty()) {
                out.back().code.emplace_back(m);
            }
        } else if (part == kOwner && line.starts_with(kGoesBy)) {
            out.back().goesBy = moduleOffset(line.substr(kGoesBy.size()));
        } else if (part == kOwner) {   // "  SomePlugin.dll: ... [build 65A1B2C3-00123000]"
            const auto at = line.rfind("[build ");
            const auto colon = line.find(": ");
            if (at != std::string_view::npos && colon != std::string_view::npos && colon > 2 && line.back() == ']') {
                out.back().builds.emplace_back(line.substr(2, colon - 2), line.substr(at + 7, line.size() - at - 8));
            }
        }
    }
    close();
    // A predicted end with another report after it was survived: no crash.
    for (std::size_t i = out.size(); i-- > 0;) {
        if (out[i].predicted && i + 1 < out.size()) out.erase(out.begin() + static_cast<std::ptrdiff_t>(i));
    }
    return out;
}

// What the fault path reads: plain arrays, filled before the crash handler is in.
struct CrashHistory {
    struct Entry {
        char spot[96]{};
        char build[24]{};
        char first[24]{};
        char last[24]{};
        std::uint32_t times = 0;
        std::uint32_t closing = 0;
        std::uint32_t predicted = 0;
    };
    static constexpr std::size_t kMax = 32;
    Entry e[kMax];   // one per place and build; an unknown build (reports before 0.1.14) has an entry of its own
    std::size_t count = 0;
    std::uint32_t reports = 0;
    bool partial = false;   // a report could not be read whole, or the table was full: "no" would claim too much

    const Entry* find(std::string_view a_spot, std::string_view a_build) const noexcept {
        for (std::size_t i = 0; i < count; ++i) {
            if (a_build == e[i].build && samePlace(a_spot, e[i].spot)) return &e[i];
        }
        return nullptr;
    }

    void add(const PastCrash& a_c) noexcept {   // any order
        ++reports;
        if (a_c.spot.empty()) return;
        if (a_c.spot.size() >= sizeof(e[0].spot) || a_c.when.size() >= sizeof(e[0].first) || a_c.build.size() >= sizeof(e[0].build)) {
            partial = true;
            return;
        }
        auto* x = const_cast<Entry*>(find(a_c.spot, a_c.build));
        if (!x) {
            if (count == kMax) {
                partial = true;
                return;
            }
            x = &e[count++];
            a_c.spot.copy(x->spot, sizeof(x->spot) - 1);
            a_c.build.copy(x->build, sizeof(x->build) - 1);
        }
        if (!x->first[0] || a_c.when < x->first) set(x->first, a_c.when);
        if (a_c.when > x->last) set(x->last, a_c.when);
        ++x->times;
        x->closing += a_c.closing;
        x->predicted += a_c.predicted;
    }

private:
    static void set(char (&a_dst)[24], const std::string& a_s) noexcept {
        std::memset(a_dst, 0, sizeof(a_dst));
        a_s.copy(a_dst, sizeof(a_dst) - 1);
    }
};

// "Seen before: ..." Nothing when there is nothing to compare with. No heap.
inline bool writeSeen(Appender& a, const CrashHistory& h, const char* a_spot, const char* a_build, bool a_isCaller) noexcept {
    if (!h.reports || !a_spot[0]) return false;
    const auto* same = h.find(a_spot, a_build);
    const auto* old = a_build[0] ? h.find(a_spot, "") : nullptr;   // the same place, in a file whose build nobody noted
    a.str("Seen before: ");
    if (same || old) {
        const auto sum = [&](auto m) { return (same ? same->*m : 0u) + (old ? old->*m : 0u); };
        const auto* first = !old || (same && std::strcmp(same->first, old->first) < 0) ? same : old;
        const auto* last = !old || (same && std::strcmp(same->last, old->last) > 0) ? same : old;
        const auto times = sum(&CrashHistory::Entry::times), closing = sum(&CrashHistory::Entry::closing), predicted = sum(&CrashHistory::Entry::predicted);
        a.str(same ? "yes, " : "probably, ");
        a.dec(times);
        a.str(times == 1 ? " kept report ends" : " kept reports end");
        a.str(" in the same place, ");
        if (times > 1) {
            a.str("from ");
            a.str(first->first);
            a.str(" to ");
        }
        a.str(last->last);
        const auto also = [&](std::uint32_t n, const char* what) {
            if (!n) return;
            a.str("; ");
            a.dec(n);
            a.str(what);
        };
        also(closing, " while the game was closing");
        also(predicted, " only predicted");
        also(old ? old->times : 0, " without the file's build noted");
    } else {
        a.str("no, not in the ");
        a.dec(h.reports);
        a.str(h.reports == 1 ? " kept report" : " kept reports");
        if (h.partial) a.str(" (not all of them could be read whole)");
    }
    if (a_isCaller) {
        a.str(" (compared by ");
        a.str(a_spot);
        a.str(", the first code outside Windows and the C++ runtime)");
    }
    return true;
}

}  // namespace miin
