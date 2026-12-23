#ifndef EOSR_MANAGER_TRANSACTION_FILES_H
#define EOSR_MANAGER_TRANSACTION_FILES_H

#include <string>

#include "manager/install_transaction.h"

namespace eosr {
namespace manager {

bool hash_file(const std::string& path, transaction_filesystem& filesystem, std::string& out);
bool write_all(transaction_handle handle, const std::string& bytes,
               transaction_filesystem& filesystem);
// Both refuse a path that exists, and flush before they close.
bool write_new_file(const std::string& path, const std::string& bytes,
                    transaction_filesystem& filesystem);
bool copy_to_new_file(const std::string& from, const std::string& to,
                      transaction_filesystem& filesystem);
bool path_is_missing(const std::string& path, transaction_filesystem& filesystem);

} // namespace manager
} // namespace eosr

#endif
