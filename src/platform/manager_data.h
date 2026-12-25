#ifndef EOSR_PLATFORM_MANAGER_DATA_H
#define EOSR_PLATFORM_MANAGER_DATA_H

#include <string>

namespace eosr {
namespace platform {

// The folder of the manager and the companion, one per user. Empty if the system names none.
std::string manager_data_root();
bool manager_ensure_private_directory(const std::string& path, std::string& error);
std::string manager_random_id(std::string& error); // 128 random bits as 32 lowercase hex

} // namespace platform
} // namespace eosr

#endif
