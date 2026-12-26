#include "PCH.h"
#include "SymbolPass.h"

#include "DiagnosticCore.h"
#include "miin/history.hpp"

#include <DbgHelp.h>

#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <map>
#include <thread>

namespace miin {

namespace {
    // Windows' own DbgHelp, from the system folder: the game folder may hold another one. It is one per process and not
    // thread-safe, and another plugin may use it too, so it is only opened when there is a .pdb that fits, for as short as can
    // be, and its options are put back. A crash logger of this process works only during a crash; fatalInProgress ends this.
    struct DbgHelp {
        HMODULE dll = ::LoadLibraryExW(L"dbghelp.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        const HANDLE key = reinterpret_cast<HANDLE>(this);
        template <class F>
        F* get(const char* a_name) const noexcept { return dll ? reinterpret_cast<F*>(::GetProcAddress(dll, a_name)) : nullptr; }
        decltype(&::SymGetOptions) getOptions = get<std::remove_pointer_t<decltype(&::SymGetOptions)>>("SymGetOptions");
        decltype(&::SymSetOptions) setOptions = get<std::remove_pointer_t<decltype(&::SymSetOptions)>>("SymSetOptions");
        decltype(&::SymInitializeW) init = get<std::remove_pointer_t<decltype(&::SymInitializeW)>>("SymInitializeW");
        decltype(&::SymCleanup) cleanup = get<std::remove_pointer_t<decltype(&::SymCleanup)>>("SymCleanup");
        decltype(&::SymLoadModuleExW) load = get<std::remove_pointer_t<decltype(&::SymLoadModuleExW)>>("SymLoadModuleExW");
        decltype(&::SymGetModuleInfoW64) info = get<std::remove_pointer_t<decltype(&::SymGetModuleInfoW64)>>("SymGetModuleInfoW64");
        decltype(&::SymFromAddr) name = get<std::remove_pointer_t<decltype(&::SymFromAddr)>>("SymFromAddr");
        decltype(&::SymGetLineFromAddr64) line = get<std::remove_pointer_t<decltype(&::SymGetLineFromAddr64)>>("SymGetLineFromAddr64");
        decltype(&::SymSrvGetFileIndexInfoW) index = get<std::remove_pointer_t<decltype(&::SymSrvGetFileIndexInfoW)>>("SymSrvGetFileIndexInfoW");
        DbgHelp() = default;
        DbgHelp(const DbgHelp&) = delete;
        DbgHelp& operator=(const DbgHelp&) = delete;
        ~DbgHelp() {
            if (open) cleanup(key);
            if (set) setOptions(had);
            if (dll) ::FreeLibrary(dll);
        }
        DWORD had = 0;
        bool set = false, open = false;
        bool begin() noexcept {
            had = getOptions();
            set = true;
            setOptions((had | SYMOPT_UNDNAME | SYMOPT_LOAD_LINES | SYMOPT_EXACT_SYMBOLS | SYMOPT_FAIL_CRITICAL_ERRORS |
                        SYMOPT_NO_PROMPTS) & ~SYMOPT_DEFERRED_LOADS);
            return open = init(key, L"", FALSE) != FALSE;
        }
        bool ok() const noexcept { return index && getOptions && setOptions && init && cleanup && load && info && name && line; }
    };

    std::string buildText(const ModuleRange& m) {
        char b[24];
        Appender a(b, sizeof(b));
        appendBuild(a, m);
        a.finish();
        return b;
    }

    // The identity of the .pdb a loaded file was built with, as the file itself says. No C++ objects in this frame.
    bool pdbOf(std::uint64_t a_base, GUID& a_id) noexcept {
        __try {
            const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(a_base + static_cast<std::uint32_t>(reinterpret_cast<const IMAGE_DOS_HEADER*>(a_base)->e_lfanew));
            const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DEBUG];
            const auto* e = reinterpret_cast<const IMAGE_DEBUG_DIRECTORY*>(a_base + dir.VirtualAddress);
            for (DWORD i = 0; dir.VirtualAddress && i < dir.Size / sizeof(*e) && i < 32; ++i) {
                const auto* p = reinterpret_cast<const DWORD*>(a_base + e[i].AddressOfRawData);
                if (e[i].Type == IMAGE_DEBUG_TYPE_CODEVIEW && e[i].AddressOfRawData && e[i].SizeOfData >= 24 && *p == 0x53445352) {   // "RSDS"
                    std::memcpy(&a_id, p + 1, sizeof(a_id));
                    return true;
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
        return false;
    }

    // Append without changing the file's time: it is the time of the crash, and the newest reports are the ones kept.
    bool appendKeepingTime(const std::filesystem::path& a_file, const std::string& a_text) {
        const HANDLE h = ::CreateFileW(a_file.c_str(), FILE_APPEND_DATA | FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES,
                                       FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        FILETIME t{};
        const bool timed = ::GetFileTime(h, nullptr, nullptr, &t);
        DWORD n = 0;
        const bool ok = ::WriteFile(h, a_text.data(), static_cast<DWORD>(a_text.size()), &n, nullptr) && n == a_text.size();
        if (timed) ::SetFileTime(h, nullptr, nullptr, &t);
        ::CloseHandle(h);
        return ok;
    }

    void run(const std::filesystem::path& a_report) {
        const auto& core = DiagnosticCore::Get();
        const auto* mods = core.modules();
        std::ifstream f(a_report, std::ios::binary);
        std::string text(256 * 1024, '\0');   // a report is 5 to 20 KB
        f.read(text.data(), static_cast<std::streamsize>(text.size()));
        text.resize(static_cast<std::size_t>(f.gcount()));
        f.close();
        const auto reports = parseReports(text);
        if (!mods || reports.empty()) return;
        const auto& r = reports.back();

        DbgHelp dbg;
        if (!dbg.ok()) return;
        std::string out;
        std::size_t named = 0, other = 0;
        std::map<std::string, DWORD64> loaded;   // 0 = no names for this file
        const auto load = [&](const std::string& a_mod) -> DWORD64 {
            const auto was = std::find_if(r.builds.begin(), r.builds.end(), [&](auto& b) { return b.first == a_mod; });
            const ModuleRange* m = nullptr;
            for (std::size_t i = 0; i < mods->count && !m; ++i) {
                if (a_mod == mods->m[i].name) m = &mods->m[i];
            }
            if (!m || m->system || was == r.builds.end() || m->base == core.exeBase()) return 0;
            if (was->second != buildText(*m)) {
                ++other;   // the file changed since the crash: its names would be wrong
                return 0;
            }
            wchar_t path[1024];
            const DWORD n = ::GetModuleFileNameW(reinterpret_cast<HMODULE>(m->base), path, 1024);
            if (!n || n >= 1024) return 0;
            // Only the .pdb beside the DLL, and only the one it was built with. DbgHelp gets that file itself and never the
            // DLL, which names a place on the author's machine it would look at first.
            const auto pdb = std::filesystem::path(path).replace_extension(L".pdb");
            std::error_code ec;
            GUID want{};
            SYMSRV_INDEX_INFOW have{};
            have.sizeofstruct = sizeof(have);
            if (!std::filesystem::exists(pdb, ec) || !pdbOf(m->base, want) || !dbg.index(pdb.c_str(), &have, 0) ||
                std::memcmp(&want, &have.guid, sizeof(want)) != 0) {
                return 0;
            }
            if ((!dbg.open && !dbg.begin()) || !dbg.load(dbg.key, nullptr, pdb.c_str(), nullptr, m->base, static_cast<DWORD>(m->size), nullptr, 0)) return 0;
            IMAGEHLP_MODULEW64 mi{};
            mi.SizeOfStruct = sizeof(mi);
            return dbg.info(dbg.key, m->base, &mi) && mi.SymType == SymPdb ? m->base : 0;
        };
        for (std::size_t i = 0; i < r.code.size() && i < 64 && !core.fatalInProgress(); ++i) {
            const std::string mod(moduleOf(r.code[i]));
            auto it = loaded.find(mod);
            if (it == loaded.end()) it = loaded.emplace(mod, load(mod)).first;
            const auto digits = r.code[i].substr(mod.size() + 1);
            if (!it->second || digits.size() > 8) continue;   // no file is that large: a report edited by hand
            const DWORD64 at = it->second + std::stoull(digits, nullptr, 16);
            const DWORD64 ask = i ? at - 1 : at;   // a caller's address is the one it returns to: ask for the call itself
            alignas(SYMBOL_INFO) char buf[sizeof(SYMBOL_INFO) + 512]{};
            auto* s = reinterpret_cast<SYMBOL_INFO*>(buf);
            s->SizeOfStruct = sizeof(SYMBOL_INFO);
            s->MaxNameLen = 512;
            DWORD64 into = 0;
            if (!dbg.name(dbg.key, ask, &into, s)) continue;
            out += std::format("  {} = {}+{:X}", r.code[i], s->Name, at - s->Address);
            IMAGEHLP_LINE64 l{};
            l.SizeOfStruct = sizeof(l);
            DWORD past = 0;
            if (dbg.line(dbg.key, ask, &past, &l) && l.FileName) {
                const std::string_view file = l.FileName;   // the last part only: the rest is the author's own folders
                const auto cut = file.find_last_of("\\/");
                out += std::format(", {} line {}", file.substr(cut == file.npos ? 0 : cut + 1), l.LineNumber);
            }
            out += "\r\n";
            ++named;
        }
        if (named) {
            const bool ok = appendKeepingTime(a_report, "--- Functions (added at the next launch, from the mods' own .pdb files) ---\r\n" + out);
            logger::info("Miin: {} function names {} {}", named, ok ? "added to" : "could not be written to", a_report.filename().string());
        } else {
            logger::info("Miin: no function names for {}: no .pdb file fits its code", a_report.filename().string());
        }
        if (other) {
            logger::info("Miin: {} files changed since that crash; their functions are not named", other);
        }
    }
}

void nameKeptReport() noexcept {
    const auto& report = DiagnosticCore::Get().keptReport;
    if (report.empty()) return;
    try {
        std::thread([&report] {
            ::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            try {
                run(report);
            } catch (...) {
            }
        }).detach();
    } catch (...) {
    }
}

} // namespace miin
