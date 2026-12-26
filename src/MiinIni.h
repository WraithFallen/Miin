#pragma once
// MiinIni.h — the one reader for Data/SKSE/Plugins/Miin.ini. A UTF-8 BOM and
// a trailing `# comment` or `; comment` on a key line are both fine. The file must be ANSI/UTF-8 —
// UTF-16 is still unsupported (NUL bytes break line matching; keep the INI plain).
// Load-time only (heap/streams are fine at onPostLoad) — NEVER call on the fault path.
#include <cctype>
#include <fstream>
#include <iterator>
#include <string>
#include <unordered_map>

namespace miin::ini {

using FlatMap = std::unordered_map<std::string, std::string>;

inline constexpr const char* kPath = "Data/SKSE/Plugins/Miin.ini";

// Parse INI text into lowercase, whitespace-stripped key -> value pairs.
inline FlatMap parseFlat(std::istream& f) {
    FlatMap m;
    std::string line;
    bool first = true;
    while (std::getline(f, line)) {
        if (first) {
            first = false;
            if (line.size() >= 3 && static_cast<unsigned char>(line[0]) == 0xEF &&
                static_cast<unsigned char>(line[1]) == 0xBB &&
                static_cast<unsigned char>(line[2]) == 0xBF) {
                line.erase(0, 3);  // strip a UTF-8 BOM
            }
        }
        // Strip comments: '#'/';' anywhere on the line (flat keys/values never contain them).
        const auto cpos = line.find_first_of("#;");
        if (cpos != std::string::npos) {
            line.resize(cpos);
        }
        std::string l;
        for (char c : line) {
            if (!std::isspace(static_cast<unsigned char>(c))) {
                l += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            }
        }
        const auto eq = l.find('=');
        if (eq == std::string::npos || eq == 0) {
            continue;
        }
        m[l.substr(0, eq)] = l.substr(eq + 1);  // duplicate keys: the last one wins
    }
    return m;
}

inline FlatMap readFlat() {
    std::ifstream f(kPath);
    if (!f) {
        return {};
    }
    return parseFlat(f);
}

// the whole file as bytes, and whether that read succeeded, so the live watcher can tell
// "unreadable right now" (retry later) from "changed" and never treats a sharing-denied open as an empty file.
inline bool readRaw(std::string& a_out) {
    std::ifstream f(kPath, std::ios::binary);
    if (!f) {
        return false;
    }
    a_out.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    return !f.bad();
}

inline bool truthy(const FlatMap& m, const char* key) {
    const auto it = m.find(key);
    return it != m.end() && (it->second == "1" || it->second == "true");
}

// Explicit =0/=false — for default-ON gates, where absence must stay ON.
inline bool falsy(const FlatMap& m, const char* key) {
    const auto it = m.find(key);
    return it != m.end() && (it->second == "0" || it->second == "false");
}

// An on/off setting with its default: absent or unreadable keeps the default. Miin.ini in the project root lists every
// public setting at these defaults, so Miin runs the same with and without the file.
inline bool flag(const FlatMap& m, const char* key, bool a_default) {
    return a_default ? !falsy(m, key) : truthy(m, key);
}

// Numeric value (decimal, or hexadecimal with 0x; 010 is ten); `fallback` on absent/garbage.
inline unsigned long long number(const FlatMap& m, const char* key, unsigned long long fallback) {
    const auto it = m.find(key);
    if (it == m.end()) {
        return fallback;
    }
    try {
        const auto& v = it->second;
        const bool hex = v.size() > 2 && v[0] == '0' && (v[1] == 'x' || v[1] == 'X');
        return std::stoull(v, nullptr, hex ? 16 : 10);
    } catch (...) {
        return fallback;
    }
}

} // namespace miin::ini
