#include "platform/manager_data.h"

#include <vector>

#include <windows.h>
#include <bcrypt.h>

#include "common/crypto.h"
#include "platform/wide_text_win32.h"

namespace eosr {
namespace platform {

namespace {

bool absolute_path(const std::wstring& path) {
    return (path.size() >= 3 && ((path[0] >= L'A' && path[0] <= L'Z') ||
           (path[0] >= L'a' && path[0] <= L'z')) && path[1] == L':' &&
           (path[2] == L'\\' || path[2] == L'/')) ||
           (path.size() >= 3 && path[0] == L'\\' && path[1] == L'\\');
}

} // namespace

std::string manager_data_root() {
    const DWORD needed = GetEnvironmentVariableW(L"LOCALAPPDATA", 0, 0);
    if (needed == 0 || needed > 32768) return std::string();
    std::vector<wchar_t> value(needed, 0);
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", &value[0], needed) == 0) return std::string();
    std::string utf8;
    return wide_to_utf8(std::wstring(&value[0]) + L"\\eos-reimagined-manager", utf8) ?
        utf8 : std::string();
}

bool manager_ensure_private_directory(const std::string& path, std::string& error) {
    error.clear();
    std::wstring wide;
    if (!nonempty_utf8_to_wide(path, wide) || !absolute_path(wide)) {
        error = "manager directory path is invalid or not absolute";
        return false;
    }
    std::size_t start = wide.size() >= 2 && wide[1] == L':' ? 3 : 2;
    for (std::size_t i = start; i <= wide.size(); i++) {
        if (i != wide.size() && wide[i] != L'\\' && wide[i] != L'/') continue;
        const std::wstring part = wide.substr(0, i);
        if (part.empty()) continue;
        DWORD attributes = GetFileAttributesW(part.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES) {
            if (!CreateDirectoryW(part.c_str(), 0)) {
                error = "manager directory could not be created (Win32 " +
                        std::to_string(GetLastError()) + ")";
                return false;
            }
            attributes = GetFileAttributesW(part.c_str());
        }
        if (attributes == INVALID_FILE_ATTRIBUTES ||
            (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0 ||
            (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
            error = "manager directory contains an unsafe component";
            return false;
        }
    }
    return true;
}

std::string manager_random_id(std::string& error) {
    error.clear();
    unsigned char bytes[16];
    if (BCryptGenRandom(0, bytes, sizeof(bytes), BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) {
        error = "Windows system random source failed";
        return std::string();
    }
    return to_hex(bytes, sizeof(bytes));
}

} // namespace platform
} // namespace eosr
