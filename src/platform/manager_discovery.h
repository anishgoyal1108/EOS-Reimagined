#ifndef EOSR_PLATFORM_MANAGER_DISCOVERY_H
#define EOSR_PLATFORM_MANAGER_DISCOVERY_H

#include <string>
#include <vector>

#include "manager/steam_discovery.h"
#include "manager/target_inspection.h"

namespace eosr {
namespace platform {

// Only reads files and resolves paths; the VDF text is read elsewhere.
class manager_discovery_filesystem : public manager::discovery_filesystem,
                                     public manager::target_filesystem {
public:
    bool canonical_directory(const std::string& path, std::string& out) override;
    manager::discovery_read read_file(const std::string& path, std::size_t max_bytes,
                                      std::string& out) override;
    bool list_file_names(const std::string& path, std::vector<std::string>& out) override;
    bool list_directory(const std::string& path,
                        std::vector<manager::target_directory_entry>& out);
    manager::discovery_read read_prefix(const std::string& path, std::size_t max_bytes,
                                        std::string& out) override;
    bool canonical_file(const std::string& path, std::string& out) override;
};

// Candidates only: discovery checks each one before it is used.
std::vector<manager::steam_root_candidate> platform_steam_root_candidates();

} // namespace platform
} // namespace eosr

#endif
