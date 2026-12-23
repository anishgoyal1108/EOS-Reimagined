#include "platform/manager_runs.h"

#include <cstdint>
#include <vector>

#include <windows.h>

#include "platform/wide_text_win32.h"

namespace eosr {
namespace platform {

namespace {

manager::run_io_result error_result(DWORD error) {
    if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND)
        return manager::run_io_result::missing;
    if (error == ERROR_FILE_EXISTS || error == ERROR_ALREADY_EXISTS)
        return manager::run_io_result::exists;
    if (error == ERROR_ACCESS_DENIED || error == ERROR_WRITE_PROTECT ||
        error == ERROR_SHARING_VIOLATION) return manager::run_io_result::denied;
    return manager::run_io_result::io_error;
}

std::wstring search_pattern(const std::wstring& path) {
    if (!path.empty() && path[path.size() - 1] != L'\\' && path[path.size() - 1] != L'/')
        return path + L"\\*";
    return path + L"*";
}

u64 file_time(const FILETIME& time) {
    ULARGE_INTEGER value;
    value.LowPart = time.dwLowDateTime;
    value.HighPart = time.dwHighDateTime;
    return static_cast<u64>(value.QuadPart);
}

} // namespace

manager::run_io_result manager_run_filesystem::list_directory(
    const std::string& path, std::vector<manager::run_entry>& out) {
    out.clear();
    std::wstring wide;
    if (!nonempty_utf8_to_wide(path, wide)) return manager::run_io_result::io_error;
    WIN32_FIND_DATAW native;
    HANDLE find = FindFirstFileW(search_pattern(wide).c_str(), &native);
    if (find == INVALID_HANDLE_VALUE) return error_result(GetLastError());
    bool ok = true;
    do {
        const std::wstring wide_name = native.cFileName;
        if (wide_name == L"." || wide_name == L"..") continue;
        manager::run_entry entry;
        if (!wide_to_utf8(wide_name, entry.name)) {
            ok = false;
            break;
        }
        if ((native.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
            entry.kind = manager::run_entry_kind::symlink;
        else if ((native.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
            entry.kind = manager::run_entry_kind::directory;
        else if ((native.dwFileAttributes & FILE_ATTRIBUTE_DEVICE) == 0)
            entry.kind = manager::run_entry_kind::file;
        else
            entry.kind = manager::run_entry_kind::other;
        if (entry.kind == manager::run_entry_kind::file)
            entry.size = (static_cast<u64>(native.nFileSizeHigh) << 32U) | native.nFileSizeLow;
        entry.modified = file_time(native.ftLastWriteTime);
        out.push_back(entry);
        if (out.size() > 4096) break;
    } while (FindNextFileW(find, &native));
    const DWORD last = GetLastError();
    if (!FindClose(find)) ok = false;
    if (out.size() > 4096) return manager::run_io_result::too_large;
    if (!ok || last != ERROR_NO_MORE_FILES) return manager::run_io_result::io_error;
    return manager::run_io_result::ok;
}

manager::run_io_result manager_run_filesystem::create_private_directory(const std::string& path) {
    std::wstring wide;
    if (!nonempty_utf8_to_wide(path, wide)) return manager::run_io_result::io_error;
    return CreateDirectoryW(wide.c_str(), 0) ? manager::run_io_result::ok :
                                              error_result(GetLastError());
}

manager::run_io_result manager_run_filesystem::remove_empty_directory(const std::string& path) {
    std::wstring wide;
    if (!nonempty_utf8_to_wide(path, wide)) return manager::run_io_result::io_error;
    return RemoveDirectoryW(wide.c_str()) ? manager::run_io_result::ok :
                                           error_result(GetLastError());
}

} // namespace platform
} // namespace eosr
