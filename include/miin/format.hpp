// format.hpp — handler-safe breadcrumb formatting (Miin Core).
// Hand-rolled append into a caller-owned fixed buffer: NO heap, NO CRT format
// (snprintf can touch locale/CRT locks), NO iostream — safe on the fault path.
// Bounds-checked; always nul-terminated.
#pragma once
#include "record.hpp"
#include <cstddef>
#include <cstdint>

namespace miin {

// Bounded append cursor over a fixed char buffer. Over-long output is truncated,
// never overflowed; `len()` reports the would-be length so truncation is visible.
class Appender {
public:
    Appender(char* buf, std::size_t cap) noexcept : m_buf(buf), m_cap(cap) {}

    void ch(char c) noexcept { if (m_n + 1 < m_cap) m_buf[m_n] = c; ++m_n; }

    void str(const char* s) noexcept { if (s) while (*s) ch(*s++); }

    // up to `max` chars from a possibly-non-terminated fixed field
    void field(const char* s, std::size_t max) noexcept {
        for (std::size_t i = 0; i < max && s[i]; ++i) ch(s[i]);
    }

    void dec(uint64_t v) noexcept {
        char t[20];
        int k = 0;
        if (v == 0) { ch('0'); return; }
        while (v) { t[k++] = char('0' + (v % 10)); v /= 10; }
        while (k--) ch(t[k]);
    }

    void hex(uint64_t v, int digits) noexcept {
        static const char* H = "0123456789ABCDEF";
        for (int i = digits - 1; i >= 0; --i) ch(H[(v >> (i * 4)) & 0xF]);
    }

    // nul-terminate within bounds; returns chars that WOULD have been written.
    std::size_t finish() noexcept {
        if (m_cap) m_buf[m_n < m_cap ? m_n : m_cap - 1] = '\0';
        return m_n;
    }

    std::size_t len() const noexcept { return m_n; }

private:
    char* m_buf;
    std::size_t m_cap;
    std::size_t m_n = 0;
};

inline const char* crumbName(uint16_t k) noexcept {
    switch (static_cast<Crumb>(k)) {
        case Crumb::CellAttach: return "CellAttach";
        case Crumb::CellDetach: return "CellDetach";
        case Crumb::CellLoaded: return "CellLoaded";
        case Crumb::Activate:   return "Activate";
        case Crumb::MenuOpen:   return "MenuOpen";
        case Crumb::MenuClose:  return "MenuClose";
        case Crumb::LoadGame:   return "LoadGame";
        case Crumb::LocalEvent: return "LocalEvent";
        case Crumb::PapyrusError: return "PapyrusError";
        default:                return "None";
    }
}

// Format one breadcrumb as a single line into buf; returns the would-be length.
// Shape: "[<tick>] tid=<id> <Kind> flag=<f> form=<HEX8> aux=<n> name=<name>"
inline std::size_t formatCrumb(char* buf, std::size_t cap, const Breadcrumb& b) noexcept {
    Appender a(buf, cap);
    a.ch('['); a.dec(b.tick); a.str("] tid=");
    a.dec(b.threadId);
    a.ch(' '); a.str(crumbName(b.kind));
    a.str(" flag=");  a.dec(b.flag);
    a.str(" form=");  a.hex(b.formId, 8);
    a.str(" aux=");   a.dec(b.aux);
    a.str(" name=");  a.field(b.name, sizeof(b.name));
    return a.finish();
}

} // namespace miin
