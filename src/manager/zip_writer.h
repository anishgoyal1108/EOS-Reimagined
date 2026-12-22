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

// Pack `entries` into an in-memory zip using the STORE method (no compression) with a CRC-32 per
// file, per the PKZIP layout (local file headers, then the central directory, then the
// end-of-central-directory record). All multi-byte fields are little-endian. The result extracts
// with a stock Info-ZIP `unzip`. Deterministic and bounded: false if there are too many entries, an
// entry is too large, an entry name is empty/too long, or the archive would exceed the size cap.
// STORE (not deflate) is deliberate for this stage -- ADR 0003 §5 says store + CRC32 is sufficient,
// deflate is deferred.
bool build_zip(const std::vector<zip_entry>& entries, std::vector<u8>& out);

// The standard CRC-32 (polynomial 0xEDB88320, the one PKZIP uses). Implemented here rather than
// reusing the SDK's CRC-32C, which is a different polynomial and would produce archives no unzip
// can verify.
u32 zip_crc32(const u8* data, std::size_t len);

// Walk the regular files under `root` (through the injected, bounded filesystem -- never a raw OS
// call) into zip_entry's whose names are forward-slash relative paths under `root`. Bounded by a
// maximum file count, a per-file byte cap, and a directory-recursion depth cap; false if any bound
// is exceeded or a directory cannot be listed. Symlinks and non-regular entries are skipped.
bool gather_zip_entries(run_filesystem& filesystem, const std::string& root, std::size_t max_files,
                        std::size_t max_file_bytes, std::size_t max_depth,
                        std::vector<zip_entry>& out);

} // namespace manager
} // namespace eosr

#endif
