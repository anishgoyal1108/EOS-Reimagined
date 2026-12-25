#include "platform/manager_data.h"

#include <cerrno>
#include <cstdlib>

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "common/crypto.h"

namespace eosr {
namespace platform {

namespace {

bool absolute_path(const std::string& path) {
    return !path.empty() && path[0] == '/' && path.find('\0') == std::string::npos;
}

bool secure_component(const std::string& path) {
    struct stat info;
    if (lstat(path.c_str(), &info) != 0) return false;
    return S_ISDIR(info.st_mode) && !S_ISLNK(info.st_mode);
}

} // namespace

std::string manager_data_root() {
    const char* xdg = std::getenv("XDG_DATA_HOME");
    if (xdg != 0 && absolute_path(xdg)) return std::string(xdg) + "/eos-reimagined-manager";
    const char* home = std::getenv("HOME");
    return home != 0 && absolute_path(home) ?
        std::string(home) + "/.local/share/eos-reimagined-manager" : std::string();
}

bool manager_ensure_private_directory(const std::string& path, std::string& error) {
    error.clear();
    if (!absolute_path(path)) {
        error = "manager directory path is not absolute";
        return false;
    }
    std::size_t at = 1;
    while (at <= path.size()) {
        const std::size_t slash = path.find('/', at);
        const std::string part = path.substr(0, slash == std::string::npos ? path.size() : slash);
        if (!secure_component(part)) {
            if (errno != ENOENT || mkdir(part.c_str(), 0700) != 0 || !secure_component(part)) {
                error = "manager directory component is missing, unsafe, or unwritable: " + part;
                return false;
            }
        }
        if (slash == std::string::npos) break;
        at = slash + 1;
        while (at < path.size() && path[at] == '/') at++;
    }
    if (chmod(path.c_str(), 0700) != 0) {
        error = "manager directory permissions could not be restricted";
        return false;
    }
    return true;
}

std::string manager_random_id(std::string& error) {
    error.clear();
    unsigned char bytes[16];
    const int file = open("/dev/urandom", O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (file < 0) {
        error = "system random source could not be opened";
        return std::string();
    }
    std::size_t offset = 0;
    while (offset < sizeof(bytes)) {
        const ssize_t count = read(file, bytes + offset, sizeof(bytes) - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) break;
        offset += static_cast<std::size_t>(count);
    }
    const bool closed = close(file) == 0;
    if (offset != sizeof(bytes) || !closed) {
        error = "system random source read failed";
        return std::string();
    }
    return to_hex(bytes, sizeof(bytes));
}

} // namespace platform
} // namespace eosr
