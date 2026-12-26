// reachable.hpp -- will Windows find anybody to ask about this exception? Engine-independent.
// Windows finds exception handlers, the last-chance one included, by unwinding the stack. Code made at run time (hook
// trampolines) often has no unwind data. Windows then guesses, and if the guess goes nowhere it ends the process at once:
// no crash handler runs and no crash logger writes anything. This makes the same walk first. It answers "reachable"
// whenever it is not sure, so an error that somebody handles is not taken for a crash.
#pragma once
#include <Windows.h>

namespace miin {

inline bool handlersReachable(const CONTEXT& a_ctx) noexcept {
    const auto* tib = reinterpret_cast<const NT_TIB*>(::NtCurrentTeb());
    const auto low = reinterpret_cast<DWORD64>(tib->StackLimit), high = reinterpret_cast<DWORD64>(tib->StackBase);
    CONTEXT c = a_ctx;
    __try {
        for (int i = 0; i < 4096; ++i) {
            if (c.Rsp < low || c.Rsp + 8 > high || (c.Rsp & 7)) {
                return false;
            }
            const DWORD64 rip = c.Rip;
            DWORD64 base = 0, frame = 0;
            PVOID data = nullptr;
            if (auto* fn = ::RtlLookupFunctionEntry(rip, &base, nullptr)) {
                if (::RtlVirtualUnwind(UNW_FLAG_EHANDLER, base, rip, fn, &c, &data, &frame, nullptr)) {
                    return true;   // somebody gets asked
                }
                // The same return address again is ordinary here: a function that called itself.
            } else {
                c.Rip = *reinterpret_cast<const DWORD64*>(c.Rsp);
                c.Rsp += 8;
                if (c.Rip == rip) {
                    return false;  // no progress: Windows stops here too
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return true;
}

}  // namespace miin
