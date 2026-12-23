#include "manager/manager_paths.h"

namespace eosr {
namespace manager {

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

} // namespace manager
} // namespace eosr
