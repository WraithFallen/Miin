// record.hpp — Miin breadcrumb record (fixed-size POD, handler-safe).
// Engine-independent: no CommonLibSSE, no heap. Written by event sinks from many
// game threads into the MPSC ring; read once in the crash handler.
#pragma once
#include <cstdint>
#include <type_traits>

namespace miin {

// Event kinds, stored in records, so never renumber them.
enum class Crumb : uint16_t {
    None = 0,
    CellAttach,    // TESCellAttachDetachEvent, attached = load boundary
    CellDetach,    // TESCellAttachDetachEvent, detaching = unload boundary 
    CellLoaded,    // TESCellFullyLoadedEvent  — transition completed
    Activate,      // TESActivateEvent         — load-door a frame before the load
    MenuOpen,      // MenuOpenCloseEvent open   — "Loading Menu" coarse bracket
    MenuClose,     // MenuOpenCloseEvent close
    LoadGame,      // TESLoadGameEvent          — marks the load in the timeline
    LocalEvent,    // written by a module of your own (LocalModules.h): name and a count in aux
    PapyrusError,  // Module 7: a VM error/fatal (flag = severity, name = signature prefix)
};

// One breadcrumb. Trivially copyable so the ring can byte-copy it with no heap.
// Strings are copied into the fixed `name` buffer before the push (no std::string).
struct Breadcrumb {
    uint64_t tick;       // GetTickCount64() at capture
    uint32_t threadId;   // producing thread
    uint16_t kind;       // Crumb
    uint16_t flag;       // kind-specific (e.g. attached=1 / menu-open=1)
    uint32_t formId;     // cell / actor / menu-owner form
    uint32_t aux;        // kind-specific extra (e.g. nearby-actor count)
    char     name[24];   // cell EditorID / menu name, nul-padded, may be truncated
};

static_assert(std::is_trivially_copyable_v<Breadcrumb>, "ring copies records byte-wise");
static_assert(sizeof(Breadcrumb) <= 64, "keep breadcrumb records cache-line small");

// Copy a C-string into a fixed name buffer, always nul-terminated, no heap.
inline void setName(char (&dst)[24], const char* src) noexcept {
    std::size_t i = 0;
    if (src) {
        for (; i + 1 < sizeof(dst) && src[i]; ++i) dst[i] = src[i];
    }
    dst[i] = '\0';
    for (std::size_t j = i + 1; j < sizeof(dst); ++j) dst[j] = '\0';  // zero-pad (stable byte image)
}

} // namespace miin
