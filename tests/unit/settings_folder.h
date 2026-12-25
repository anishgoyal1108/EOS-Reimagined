#ifndef EOSR_TESTS_SETTINGS_FOLDER_H
#define EOSR_TESTS_SETTINGS_FOLDER_H

#include <cstdlib>
#include <string>

#include "manager/manager_paths.h"
#include "platform/manager_data.h"

namespace eosr {

// companion.json in a folder that no other test has; the folder does not exist yet.
inline std::string fresh_settings_path(const std::string& name) {
    std::string root = EOSR_TEST_PROFILE_DIR;
#ifdef _WIN32
    char full[1024] = {0}; // a build for Wine knows the folder without its drive
    if (_fullpath(full, root.c_str(), sizeof(full)) != 0) {
        root = full;
    }
#endif
    std::string error;
    const std::string folder = name + "-" + platform::manager_random_id(error);
    return manager::join_path(manager::join_path(root, folder), "companion.json");
}

} // namespace eosr

#endif
