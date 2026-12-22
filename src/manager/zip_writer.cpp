#include "manager/zip_writer.h"

#include "manager/run_service.h"

namespace eosr {
namespace manager {

namespace {

// Bounds so a malformed or hostile input can never make us build an unbounded archive.
const std::size_t max_zip_entries = 8192;
const std::size_t max_entry_bytes = 64u * 1024u * 1024u; // one file
const std::size_t max_name_len = 4096;
const std::size_t max_archive_bytes = 128u * 1024u * 1024u;

// PKZIP record signatures.
const u32 local_file_header_sig = 0x04034b50;
const u32 central_dir_header_sig = 0x02014b50;
const u32 end_of_central_dir_sig = 0x06054b50;

// A store-only, no-encryption archive that any 2.0 unzip reads. The DOS timestamp is a fixed valid
// value (1980-01-01 00:00:00): store carries no data descriptor, so no general-purpose flags are set.
const u16 version_needed = 20;
const u16 gp_flags = 0;
const u16 method_store = 0;
const u16 dos_time = 0;
const u16 dos_date = 0x0021; // 1980-01-01; a literal 0 date trips warnings in some tools

void put_le16(std::vector<u8>& out, u16 value) {
    out.push_back(static_cast<u8>(value & 0xff));
    out.push_back(static_cast<u8>((value >> 8) & 0xff));
}

void put_le32(std::vector<u8>& out, u32 value) {
    out.push_back(static_cast<u8>(value & 0xff));
    out.push_back(static_cast<u8>((value >> 8) & 0xff));
    out.push_back(static_cast<u8>((value >> 16) & 0xff));
    out.push_back(static_cast<u8>((value >> 24) & 0xff));
}

} // namespace

u32 zip_crc32(const u8* data, std::size_t len) {
    // Standard CRC-32 with the reflected polynomial 0xEDB88320. The 256-entry table is built once on
    // first use; a function-local static is initialized in a thread-safe way under C++11.
    static u32 table[256];
    static bool ready = false;
    if (!ready) {
        for (u32 i = 0; i < 256; i++) {
            u32 crc = i;
            for (int bit = 0; bit < 8; bit++) {
                crc = (crc & 1u) ? (0xEDB88320u ^ (crc >> 1)) : (crc >> 1);
            }
            table[i] = crc;
        }
        ready = true;
    }
    u32 crc = 0xFFFFFFFFu;
    for (std::size_t i = 0; i < len; i++) {
        crc = table[(crc ^ data[i]) & 0xffu] ^ (crc >> 8);
    }
    return crc ^ 0xFFFFFFFFu;
}

bool build_zip(const std::vector<zip_entry>& entries, std::vector<u8>& out) {
    if (entries.size() > max_zip_entries) {
        return false;
    }
    out.clear();

    // The central directory is assembled alongside the local records so each entry's local-header
    // offset is captured as it is written, then appended after all file data.
    std::vector<u8> central;

    for (std::size_t i = 0; i < entries.size(); i++) {
        const zip_entry& entry = entries[i];
        if (entry.name.empty() || entry.name.size() > max_name_len ||
            entry.data.size() > max_entry_bytes) {
            return false;
        }
        const u32 offset = static_cast<u32>(out.size());
        const u32 crc = zip_crc32(entry.data.empty() ? 0 : entry.data.data(), entry.data.size());
        const u32 size = static_cast<u32>(entry.data.size());
        const u16 name_len = static_cast<u16>(entry.name.size());

        // Local file header, then the file name, then the stored (uncompressed) bytes.
        put_le32(out, local_file_header_sig);
        put_le16(out, version_needed);
        put_le16(out, gp_flags);
        put_le16(out, method_store);
        put_le16(out, dos_time);
        put_le16(out, dos_date);
        put_le32(out, crc);
        put_le32(out, size); // compressed size == uncompressed size under STORE
        put_le32(out, size);
        put_le16(out, name_len);
        put_le16(out, 0); // extra field length
        out.insert(out.end(), entry.name.begin(), entry.name.end());
        out.insert(out.end(), entry.data.begin(), entry.data.end());

        // Matching central-directory record.
        put_le32(central, central_dir_header_sig);
        put_le16(central, version_needed); // version made by
        put_le16(central, version_needed); // version needed to extract
        put_le16(central, gp_flags);
        put_le16(central, method_store);
        put_le16(central, dos_time);
        put_le16(central, dos_date);
        put_le32(central, crc);
        put_le32(central, size);
        put_le32(central, size);
        put_le16(central, name_len);
        put_le16(central, 0); // extra field length
        put_le16(central, 0); // file comment length
        put_le16(central, 0); // disk number start
        put_le16(central, 0); // internal file attributes
        put_le32(central, 0); // external file attributes
        put_le32(central, offset);
        central.insert(central.end(), entry.name.begin(), entry.name.end());

        if (out.size() + central.size() > max_archive_bytes) {
            out.clear();
            return false;
        }
    }

    const u32 central_offset = static_cast<u32>(out.size());
    const u32 central_size = static_cast<u32>(central.size());
    out.insert(out.end(), central.begin(), central.end());

    // End-of-central-directory record: a single-disk archive with `count` entries.
    const u16 count = static_cast<u16>(entries.size());
    put_le32(out, end_of_central_dir_sig);
    put_le16(out, 0);     // number of this disk
    put_le16(out, 0);     // disk where the central directory starts
    put_le16(out, count); // central-directory records on this disk
    put_le16(out, count); // total central-directory records
    put_le32(out, central_size);
    put_le32(out, central_offset);
    put_le16(out, 0); // .zip file comment length

    if (out.size() > max_archive_bytes) {
        out.clear();
        return false;
    }
    return true;
}

namespace {

std::string join_path(const std::string& base, const std::string& child) {
    if (base.empty()) {
        return child;
    }
    const char last = base[base.size() - 1];
    if (last == '/' || last == '\\') {
        return base + child;
    }
    return base + "/" + child;
}

std::string join_rel(const std::string& base, const std::string& child) {
    return base.empty() ? child : base + "/" + child;
}

} // namespace

bool gather_zip_entries(run_filesystem& filesystem, const std::string& root, std::size_t max_files,
                        std::size_t max_file_bytes, std::size_t max_depth,
                        std::vector<zip_entry>& out) {
    out.clear();
    if (max_file_bytes > max_entry_bytes) {
        max_file_bytes = max_entry_bytes;
    }

    // A frontier of directories to walk, each with its os path, forward-slash relative prefix, and
    // depth. Bounded breadth-first so a deep or wide tree cannot run away.
    struct frame {
        std::string path;
        std::string rel;
        std::size_t depth;
    };
    std::vector<frame> frontier;
    frame start;
    start.path = root;
    start.rel = std::string();
    start.depth = 0;
    frontier.push_back(start);

    std::size_t head = 0;
    while (head < frontier.size()) {
        const frame current = frontier[head++];
        std::vector<run_entry> listing;
        if (filesystem.list_directory(current.path, listing) != run_io_result::ok) {
            return false;
        }
        for (std::size_t i = 0; i < listing.size(); i++) {
            const run_entry& item = listing[i];
            if (item.name.empty() || item.name == "." || item.name == "..") {
                continue;
            }
            const std::string child_path = join_path(current.path, item.name);
            const std::string child_rel = join_rel(current.rel, item.name);
            if (item.kind == run_entry_kind::directory) {
                if (current.depth + 1 > max_depth) {
                    return false;
                }
                frame next;
                next.path = child_path;
                next.rel = child_rel;
                next.depth = current.depth + 1;
                frontier.push_back(next);
                continue;
            }
            if (item.kind != run_entry_kind::file) {
                continue; // symlinks and specials never enter a shareable archive
            }
            if (out.size() >= max_files) {
                return false;
            }
            std::string contents;
            if (filesystem.read_file(child_path, max_file_bytes, contents) != run_io_result::ok) {
                return false;
            }
            zip_entry entry;
            entry.name = child_rel;
            entry.data.assign(contents.begin(), contents.end());
            out.push_back(entry);
        }
    }
    return true;
}

} // namespace manager
} // namespace eosr
