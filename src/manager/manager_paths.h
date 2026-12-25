#ifndef EOSR_MANAGER_MANAGER_PATHS_H
#define EOSR_MANAGER_MANAGER_PATHS_H

#include <string>

namespace eosr {
namespace manager {

// A path of Linux or of Windows, whatever system this runs on.
bool manager_absolute_path(const std::string& value);
// Joins with the separator that `left` uses itself.
std::string join_path(const std::string& left, const std::string& right);
std::string parent_path(const std::string& path);
std::string base_name(const std::string& path);
// Joins with a slash whatever `left` uses, unless `left` ends in a separator already.
std::string join_with_slash(const std::string& left, const std::string& right);

} // namespace manager
} // namespace eosr

#endif
