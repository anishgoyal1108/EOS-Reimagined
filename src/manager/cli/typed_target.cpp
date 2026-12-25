#include "manager/cli/typed_target.h"

namespace eosr {
namespace manager {

std::string typed_target_path(const std::string& typed, transaction_filesystem& filesystem) {
    transaction_file_info info;
    std::string canonical;
    if (filesystem.inspect(typed, info) != transaction_io_result::ok || info.symlink ||
        filesystem.canonical_file(typed, canonical) != transaction_io_result::ok) {
        return typed;
    }
    return canonical;
}

} // namespace manager
} // namespace eosr
