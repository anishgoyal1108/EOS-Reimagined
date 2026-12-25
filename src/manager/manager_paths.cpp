#include "manager/manager_paths.h"

namespace eosr {
namespace manager {

bool manager_absolute_path(const std::string& value) {
    if (value.empty() || value.find('\0') != std::string::npos) {
        return false;
    }
    if (value[0] == '/') {
        return true;
    }
    if (value.size() >= 3 && ((value[0] >= 'a' && value[0] <= 'z') ||
        (value[0] >= 'A' && value[0] <= 'Z')) && value[1] == ':' &&
        (value[2] == '/' || value[2] == '\\')) {
        return true;
    }
    return value.size() >= 3 && value[0] == '\\' &&
           (value[1] == '/' || value[1] == '\\');
}

std::string join_path(const std::string& left, const std::string& right) {
    if (left.empty()) return right;
    const bool windows = left.find('\\') != std::string::npos && left.find('/') == std::string::npos;
    const char separator = windows ? '\\' : '/';
    const char last = left[left.size() - 1];
    return last == '/' || last == '\\' ? left + right : left + separator + right;
}

std::string parent_path(const std::string& path) {
    const std::string::size_type at = path.find_last_of("/\\");
    if (at == std::string::npos) return std::string();
    return at == 0 ? path.substr(0, 1) : path.substr(0, at);
}

std::string base_name(const std::string& path) {
    const std::string::size_type at = path.find_last_of("/\\");
    return at == std::string::npos ? path : path.substr(at + 1);
}

std::string join_with_slash(const std::string& left, const std::string& right) {
    if (left.empty()) return right;
    const char last = left[left.size() - 1];
    return (last == '/' || last == '\\') ? left + right : left + "/" + right;
}

} // namespace manager
} // namespace eosr
