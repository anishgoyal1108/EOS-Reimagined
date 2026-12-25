#include "manager/transaction_files.h"

#include "manager/sha256.h"

namespace eosr {
namespace manager {

namespace {

const std::size_t io_buffer_size = 64 * 1024;

} // namespace

transaction_file_info::transaction_file_info()
    : exists(false), regular(false), symlink(false), writable(false), mode(0) {}

bool hash_file(const std::string& path, transaction_filesystem& filesystem, std::string& out) {
    out.clear();
    transaction_handle handle = 0;
    if (filesystem.open_read(path, handle) != transaction_io_result::ok) {
        return false;
    }
    sha256_hasher hasher;
    unsigned char buffer[io_buffer_size];
    bool ok = true;
    while (ok) {
        std::size_t count = 0;
        const transaction_io_result read = filesystem.read(handle, buffer, sizeof(buffer), count);
        if (read == transaction_io_result::end_of_file) {
            break;
        }
        if (read != transaction_io_result::ok || count == 0) {
            ok = false;
            break;
        }
        hasher.update(buffer, count);
    }
    if (filesystem.close(handle) != transaction_io_result::ok) {
        ok = false;
    }
    if (ok) {
        out = hasher.final_hex();
    }
    return ok;
}

bool write_all(transaction_handle handle, const std::string& bytes,
               transaction_filesystem& filesystem) {
    std::size_t offset = 0;
    while (offset < bytes.size()) {
        std::size_t written = 0;
        if (filesystem.write(handle,
                reinterpret_cast<const unsigned char*>(bytes.data()) + offset,
                bytes.size() - offset, written) != transaction_io_result::ok || written == 0 ||
            written > bytes.size() - offset) {
            return false;
        }
        offset += written;
    }
    return true;
}

bool write_new_file(const std::string& path, const std::string& bytes,
                    transaction_filesystem& filesystem) {
    transaction_handle handle = 0;
    if (filesystem.create_new(path, handle) != transaction_io_result::ok) {
        return false;
    }
    bool ok = write_all(handle, bytes, filesystem);
    if (ok && filesystem.flush(handle) != transaction_io_result::ok) {
        ok = false;
    }
    if (filesystem.close(handle) != transaction_io_result::ok) {
        ok = false;
    }
    return ok;
}

bool copy_to_new_file(const std::string& from, const std::string& to,
                      transaction_filesystem& filesystem) {
    transaction_handle input = 0;
    transaction_handle output = 0;
    if (filesystem.open_read(from, input) != transaction_io_result::ok) {
        return false;
    }
    if (filesystem.create_new(to, output) != transaction_io_result::ok) {
        filesystem.close(input);
        return false;
    }
    unsigned char buffer[io_buffer_size];
    bool ok = true;
    while (ok) {
        std::size_t count = 0;
        const transaction_io_result read = filesystem.read(input, buffer, sizeof(buffer), count);
        if (read == transaction_io_result::end_of_file) {
            break;
        }
        if (read != transaction_io_result::ok || count == 0) {
            ok = false;
            break;
        }
        std::size_t offset = 0;
        while (offset < count) {
            std::size_t written = 0;
            if (filesystem.write(output, buffer + offset, count - offset, written) !=
                    transaction_io_result::ok || written == 0 || written > count - offset) {
                ok = false;
                break;
            }
            offset += written;
        }
    }
    if (ok && filesystem.flush(output) != transaction_io_result::ok) {
        ok = false;
    }
    if (filesystem.close(input) != transaction_io_result::ok) {
        ok = false;
    }
    if (filesystem.close(output) != transaction_io_result::ok) {
        ok = false;
    }
    return ok;
}

bool path_is_missing(const std::string& path, transaction_filesystem& filesystem) {
    transaction_file_info info;
    return filesystem.inspect(path, info) == transaction_io_result::missing;
}

} // namespace manager
} // namespace eosr
