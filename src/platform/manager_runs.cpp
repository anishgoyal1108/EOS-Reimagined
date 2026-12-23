#include "platform/manager_runs.h"

namespace eosr {
namespace platform {

namespace {

manager::run_io_result map_result(manager::transaction_io_result result) {
    switch (result) {
        case manager::transaction_io_result::ok: return manager::run_io_result::ok;
        case manager::transaction_io_result::missing: return manager::run_io_result::missing;
        case manager::transaction_io_result::exists: return manager::run_io_result::exists;
        case manager::transaction_io_result::denied: return manager::run_io_result::denied;
        case manager::transaction_io_result::end_of_file:
            return manager::run_io_result::end_of_file;
        case manager::transaction_io_result::io_error: return manager::run_io_result::io_error;
    }
    return manager::run_io_result::io_error;
}

} // namespace

manager::run_io_result manager_run_filesystem::read_file(const std::string& path,
                                                          std::size_t cap, std::string& out) {
    out.clear();
    manager::run_handle handle = 0;
    manager::run_io_result result = open_read(path, handle);
    if (result != manager::run_io_result::ok) return result;
    unsigned char buffer[8192];
    while (out.size() <= cap) {
        std::size_t count = 0;
        result = read(handle, buffer, sizeof(buffer), count);
        if (result == manager::run_io_result::end_of_file) {
            result = manager::run_io_result::ok;
            break;
        }
        if (result != manager::run_io_result::ok || count == 0) break;
        if (count > cap - (out.size() > cap ? cap : out.size())) {
            result = manager::run_io_result::too_large;
            break;
        }
        out.append(reinterpret_cast<const char*>(buffer), count);
    }
    if (close(handle) != manager::run_io_result::ok && result == manager::run_io_result::ok)
        result = manager::run_io_result::io_error;
    if (result != manager::run_io_result::ok) out.clear();
    return result;
}

manager::run_io_result manager_run_filesystem::open_read(const std::string& path,
                                                          manager::run_handle& out) {
    return map_result(files_.open_read(path, out));
}

manager::run_io_result manager_run_filesystem::create_new(const std::string& path,
                                                           manager::run_handle& out) {
    return map_result(files_.create_new(path, out));
}

manager::run_io_result manager_run_filesystem::read(manager::run_handle handle,
                                                     unsigned char* data, std::size_t capacity,
                                                     std::size_t& count) {
    return map_result(files_.read(handle, data, capacity, count));
}

manager::run_io_result manager_run_filesystem::write(manager::run_handle handle,
                                                      const unsigned char* data, std::size_t size,
                                                      std::size_t& count) {
    return map_result(files_.write(handle, data, size, count));
}

manager::run_io_result manager_run_filesystem::flush(manager::run_handle handle) {
    return map_result(files_.flush(handle));
}

manager::run_io_result manager_run_filesystem::close(manager::run_handle handle) {
    return map_result(files_.close(handle));
}

manager::run_io_result manager_run_filesystem::remove_file(const std::string& path) {
    return map_result(files_.remove(path));
}

manager::run_io_result manager_run_filesystem::flush_parent(const std::string& path) {
    return map_result(files_.flush_parent(path));
}

} // namespace platform
} // namespace eosr
