#pragma once
// Keeps the previous launch's crash record. Miin_crash.log is opened fresh at every launch, so a record nobody had
// copied yet was wiped by the next launch. Runs at plugin load only, never on the fault path.
#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cwchar>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

namespace miin {

enum class KeepResult { kNothing, kKept, kFailed };

// "Miin_crash-20261222-213057.log", or with "-2".."-99" when two records share a second. Nothing else is ever pruned.
inline bool isKeptName(const std::wstring& a_name, const std::wstring& a_stem, const std::wstring& a_ext) {
    if (a_name.size() < a_stem.size() + 16 + a_ext.size() || a_name.compare(0, a_stem.size(), a_stem) != 0 ||
        a_name.compare(a_name.size() - a_ext.size(), a_ext.size(), a_ext) != 0) {
        return false;
    }
    const auto mid = a_name.substr(a_stem.size(), a_name.size() - a_stem.size() - a_ext.size());
    const auto digit = [](wchar_t c) { return c >= L'0' && c <= L'9'; };
    for (std::size_t i = 0; i < 16; ++i) {
        if (i == 0 || i == 9 ? mid[i] != L'-' : !digit(mid[i])) {
            return false;
        }
    }
    if (mid.size() == 16) {
        return true;
    }
    // "-2" to "-99", never "-1" or "-01": the writer makes no such name, so such a file is somebody else's
    const auto tail = mid.substr(16);
    return tail.size() >= 2 && tail.size() <= 3 && tail[0] == L'-' && std::all_of(tail.begin() + 1, tail.end(), digit) &&
           tail[1] != L'0' && tail != L"-1";
}

// Moves a non-empty a_path aside under its own last-write time and keeps the newest a_keep of those.
// kFailed = the old record is still at a_path: the caller must append to it, not truncate it.
// a_kept receives the record's new path.
inline KeepResult keepPreviousLog(const std::filesystem::path& a_path, std::size_t a_keep, std::filesystem::path* a_kept = nullptr) {
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!::GetFileAttributesExW(a_path.c_str(), GetFileExInfoStandard, &data)) {
        const auto e = ::GetLastError();
        return e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND ? KeepResult::kNothing : KeepResult::kFailed;
    }
    if (data.nFileSizeLow == 0 && data.nFileSizeHigh == 0) {
        return KeepResult::kNothing;
    }
    SYSTEMTIME utc{}, t{};
    if (!::FileTimeToSystemTime(&data.ftLastWriteTime, &utc) || !::SystemTimeToTzSpecificLocalTime(nullptr, &utc, &t)) {
        return KeepResult::kFailed;
    }
    wchar_t stamp[32];
    std::swprintf(stamp, 32, L"-%04u%02u%02u-%02u%02u%02u", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    const auto stem = a_path.stem().wstring();
    const auto ext = a_path.extension().wstring();
    const auto dir = a_path.parent_path();
    bool moved = false;
    for (int i = 1; i < 100 && !moved; ++i) {
        const auto to = dir / (stem + stamp + (i > 1 ? L"-" + std::to_wstring(i) : L"") + ext);
        moved = ::MoveFileExW(a_path.c_str(), to.c_str(), 0) != 0;   // no replace flag: never overwrites a record
        if (moved && a_kept) {
            *a_kept = to;
        }
        if (!moved && ::GetLastError() != ERROR_ALREADY_EXISTS && ::GetLastError() != ERROR_FILE_EXISTS) {
            break;
        }
    }
    if (!moved) {
        return KeepResult::kFailed;
    }
    std::error_code ec;
    std::vector<std::pair<std::filesystem::file_time_type, std::filesystem::path>> kept;
    for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code te;
        if (isKeptName(it->path().filename().wstring(), stem, ext) && it->is_regular_file(te) && !te) {
            const auto when = it->last_write_time(te);
            if (!te) {
                kept.emplace_back(when, it->path());
            }
        }
    }
    if (!ec && kept.size() > a_keep) {
        std::sort(kept.begin(), kept.end());
        for (std::size_t i = 0; i < kept.size() - a_keep; ++i) {
            std::error_code re;
            std::filesystem::remove(kept[i].second, re);
        }
    }
    return KeepResult::kKept;
}

// The kept records, any order.
inline std::vector<std::filesystem::path> keptLogs(const std::filesystem::path& a_path) {
    std::vector<std::filesystem::path> out;
    std::error_code ec;
    for (std::filesystem::directory_iterator it(a_path.parent_path(), ec), end; !ec && it != end; it.increment(ec)) {
        if (isKeptName(it->path().filename().wstring(), a_path.stem().wstring(), a_path.extension().wstring())) {
            out.push_back(it->path());
        }
    }
    return out;
}

// A log that is kept across sessions starts afresh once it is over a_max bytes.
inline bool dropIfOver(const std::filesystem::path& a_path, std::uint64_t a_max) noexcept {
    WIN32_FILE_ATTRIBUTE_DATA d{};
    if (!::GetFileAttributesExW(a_path.c_str(), GetFileExInfoStandard, &d) ||
        (static_cast<std::uint64_t>(d.nFileSizeHigh) << 32 | d.nFileSizeLow) <= a_max) {
        return false;
    }
    return ::DeleteFileW(a_path.c_str()) != 0;
}

}  // namespace miin
