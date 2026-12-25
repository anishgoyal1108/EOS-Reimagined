#ifndef EOSR_MANAGER_TRANSACTION_FILESYSTEM_H
#define EOSR_MANAGER_TRANSACTION_FILESYSTEM_H

#include <cstddef>
#include <string>

#include "common/types.h"

namespace eosr {
namespace manager {

typedef u64 transaction_handle;

enum class transaction_io_result {
    ok,
    missing,
    exists,
    denied,
    end_of_file,
    io_error
};

struct transaction_file_info {
    transaction_file_info();
    bool exists;
    bool regular;
    bool symlink;
    bool writable;
    unsigned int mode;
};

class transaction_filesystem {
public:
    virtual ~transaction_filesystem() {}
    virtual transaction_io_result inspect(const std::string& path,
                                          transaction_file_info& out) = 0;
    virtual transaction_io_result canonical_file(const std::string& path, std::string& out) = 0;
    virtual transaction_io_result in_use(const std::string& path, bool& out) = 0;
    virtual transaction_io_result open_read(const std::string& path, transaction_handle& out) = 0;
    virtual transaction_io_result create_new(const std::string& path, transaction_handle& out) = 0;
    virtual transaction_io_result read(transaction_handle handle, unsigned char* data,
                                       std::size_t capacity, std::size_t& count) = 0;
    virtual transaction_io_result write(transaction_handle handle, const unsigned char* data,
                                        std::size_t size, std::size_t& count) = 0;
    virtual transaction_io_result flush(transaction_handle handle) = 0;
    virtual transaction_io_result close(transaction_handle handle) = 0;
    virtual transaction_io_result set_mode(const std::string& path, unsigned int mode) = 0;
    virtual transaction_io_result rename_no_replace(const std::string& from,
                                                     const std::string& to) = 0;
    virtual transaction_io_result rename_replace(const std::string& from,
                                                  const std::string& to) = 0;
    virtual transaction_io_result remove(const std::string& path) = 0;
    virtual transaction_io_result flush_parent(const std::string& path) = 0;
};

} // namespace manager
} // namespace eosr

#endif
