#ifndef EOSR_PLATFORM_NET_IFACE_H
#define EOSR_PLATFORM_NET_IFACE_H

#include <vector>

#include "common/types.h"

namespace eosr {
namespace platform {

// One for each local IPv4 interface, in host byte order.
std::vector<u32> broadcast_addresses();

} // namespace platform
} // namespace eosr

#endif
