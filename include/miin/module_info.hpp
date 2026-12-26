// module_info.hpp -- which mod a loaded DLL belongs to, its version and its build. Reads the loaded image and the name of
// the file behind it; no file is opened. Runs while the game is healthy, never on the fault path.
#pragma once
#include "report.hpp"

#include <Windows.h>
#include <Psapi.h>

#include <algorithm>
#include <cwchar>
#include <cwctype>
#include <string>
#include <string_view>

namespace miin {

// "\Device\HarddiskVolume3\MO2\mods\Some Mod\SKSE\Plugins\Some.dll" -> "Some Mod". Mod Organizer keeps each mod in a folder
// of its own and Windows knows the real file, so the folder name is the mod's. Installed straight into Data: empty.
inline std::wstring modFolder(std::wstring_view a_path) {
    std::wstring low(a_path);
    std::transform(low.begin(), low.end(), low.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    const auto at = low.rfind(L"\\skse\\plugins\\");
    if (at == std::wstring::npos || at == 0) return {};
    const auto from = low.rfind(L'\\', at - 1);
    if (from == std::wstring::npos || low.substr(from + 1, at - from - 1) == L"data") return {};
    return std::wstring(a_path.substr(from + 1, at - from - 1));
}

template <std::size_t N>
inline void copyUtf8(char (&a_dst)[N], std::wstring a_s) noexcept {
    int n = 0;
    for (; !a_s.empty(); a_s.pop_back()) {   // cut whole characters, never half of one
        n = ::WideCharToMultiByte(CP_UTF8, 0, a_s.data(), static_cast<int>(a_s.size()), a_dst, static_cast<int>(N) - 1, nullptr, nullptr);
        if (n > 0) break;
    }
    a_dst[n > 0 ? n : 0] = '\0';
}

namespace detail {
    // The parts that read another module's memory. No C++ objects in these frames.
    inline bool fileVersion(HMODULE a_mod, std::uint16_t (&a_v)[4]) noexcept {
        __try {
            const HRSRC r = ::FindResourceW(a_mod, MAKEINTRESOURCEW(1), MAKEINTRESOURCEW(16) /* RT_VERSION */);
            const HGLOBAL g = r ? ::LoadResource(a_mod, r) : nullptr;
            const auto* p = static_cast<const std::uint8_t*>(g ? ::LockResource(g) : nullptr);
            const DWORD size = r ? ::SizeofResource(a_mod, r) : 0;
            for (DWORD i = 0; p && i + sizeof(VS_FIXEDFILEINFO) <= size && i < 256; i += 4) {
                const auto* f = reinterpret_cast<const VS_FIXEDFILEINFO*>(p + i);
                if (f->dwSignature == 0xFEEF04BD) {
                    a_v[0] = HIWORD(f->dwFileVersionMS);
                    a_v[1] = LOWORD(f->dwFileVersionMS);
                    a_v[2] = HIWORD(f->dwFileVersionLS);
                    a_v[3] = LOWORD(f->dwFileVersionLS);
                    return a_v[0] || a_v[1] || a_v[2] || a_v[3];
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
        return false;
    }

    // What an SKSE plugin says about itself (SKSEPlugin_Version: data version, plugin version, name[256]).
    inline bool pluginSays(HMODULE a_mod, std::uint16_t (&a_v)[4], char (&a_name)[kModName]) noexcept {
        __try {
            const auto* d = reinterpret_cast<const std::uint32_t*>(::GetProcAddress(a_mod, "SKSEPlugin_Version"));
            if (!d || d[0] != 1) return false;
            a_v[0] = static_cast<std::uint16_t>(d[1] >> 24);
            a_v[1] = static_cast<std::uint16_t>(d[1] >> 16 & 0xFF);
            a_v[2] = static_cast<std::uint16_t>(d[1] >> 4 & 0xFFF);
            a_v[3] = static_cast<std::uint16_t>(d[1] & 0xF);
            const auto* n = reinterpret_cast<const char*>(d + 2);
            std::size_t i = 0;
            for (; i + 1 < sizeof(a_name) && i < 256 && n[i]; ++i) a_name[i] = n[i];
            a_name[i] = '\0';
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
        return false;
    }

    inline bool buildOf(std::uint64_t a_base, std::uint32_t& a_stamp, std::uint32_t& a_image) noexcept {
        __try {
            const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(a_base);
            const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(a_base + static_cast<std::uint32_t>(dos->e_lfanew));
            if (dos->e_magic != IMAGE_DOS_SIGNATURE || nt->Signature != IMAGE_NT_SIGNATURE) return false;
            a_stamp = nt->FileHeader.TimeDateStamp;
            a_image = nt->OptionalHeader.SizeOfImage;
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
        return false;
    }
}

inline void describeModule(ModuleRange& a_r) {
    const auto mod = reinterpret_cast<HMODULE>(a_r.base);
    detail::buildOf(a_r.base, a_r.stamp, a_r.image);
    wchar_t path[1024];
    if (const DWORD n = ::K32GetMappedFileNameW(::GetCurrentProcess(), mod, path, 1024); n && n < 1024) {
        copyUtf8(a_r.mod, modFolder(std::wstring_view(path, n)));
    }
    std::uint16_t v[4]{}, own[4]{};
    char says[kModName]{};
    const bool file = detail::fileVersion(mod, v);
    const bool plugin = detail::pluginSays(mod, own, says);
    if (plugin && !a_r.mod[0]) copyName(a_r.mod, says);
    if (file || plugin) {
        const auto& u = file ? v : own;
        Appender a(a_r.version, sizeof(a_r.version));
        for (int i = 0; i < (u[3] ? 4 : 3); ++i) {
            if (i) a.ch('.');
            a.dec(u[i]);
        }
        a.finish();
    }
}

}  // namespace miin
