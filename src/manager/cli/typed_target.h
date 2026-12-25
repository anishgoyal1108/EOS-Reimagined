#ifndef EOSR_MANAGER_CLI_TYPED_TARGET_H
#define EOSR_MANAGER_CLI_TYPED_TARGET_H

#include <string>

#include "manager/install_transaction.h"

namespace eosr {
namespace manager {

// The canonical form of a typed target. A link or an unreadable path stays as typed.
std::string typed_target_path(const std::string& typed, transaction_filesystem& filesystem);

} // namespace manager
} // namespace eosr

#endif
