#ifndef EOSR_MANAGER_ZIP_WRITER_H
#define EOSR_MANAGER_ZIP_WRITER_H

#include <cstddef>
#include <string>
#include <vector>

#include "common/types.h"

namespace eosr {
namespace manager {

class run_filesystem; // forward: the injectable, bounded filesystem surface from run_service.h

// One member of an archive: a forward-slash relative name and the raw bytes to store under it.
struct zip_entry {
    std::string name;
    std::vector<u8> data;
};

// Stored and not compressed. False when an entry or the archive is over its limit.
bool build_zip(const std::vector<zip_entry>& entries, std::vector<u8>& out);

// PKZIP's polynomial; the SDK's own CRC-32C is another one.
u32 zip_crc32(const u8* data, std::size_t len);

// False when a limit is passed or a folder cannot be read. Links are skipped.
bool gather_zip_entries(run_filesystem& filesystem, const std::string& root, std::size_t max_files,
                        std::size_t max_file_bytes, std::size_t max_depth,
                        std::vector<zip_entry>& out);

} // namespace manager
} // namespace eosr

#endif
