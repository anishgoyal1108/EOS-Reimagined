#ifndef EOSR_MANAGER_MANAGER_PATHS_H
#define EOSR_MANAGER_MANAGER_PATHS_H

#include <string>

namespace eosr {
namespace manager {

// Joins with the separator that `left` uses itself.
std::string join_path(const std::string& left, const std::string& right);
std::string parent_path(const std::string& path);

} // namespace manager
} // namespace eosr

#endif
