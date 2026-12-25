#include "platform/net_iface.h"

#include <algorithm>

#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>

namespace eosr {
namespace platform {

namespace {

struct adapter_address {
    u32 ip;
    u32 mask;
};

// Without any adapter GetAdaptersInfo reports ERROR_NO_DATA, and the list is empty.
std::vector<adapter_address> adapter_addresses() {
    std::vector<adapter_address> out;
    ULONG size = 0;
    if (GetAdaptersInfo(0, &size) != ERROR_BUFFER_OVERFLOW || size == 0) {
        return out;
    }
    std::vector<u8> storage(size);
    IP_ADAPTER_INFO* adapters = reinterpret_cast<IP_ADAPTER_INFO*>(storage.data());
    if (GetAdaptersInfo(adapters, &size) != NO_ERROR) {
        return out;
    }

    for (IP_ADAPTER_INFO* adapter = adapters; adapter != 0; adapter = adapter->Next) {
        for (const IP_ADDR_STRING* address = &adapter->IpAddressList; address != 0;
             address = address->Next) {
            const u32 ip = ntohl(inet_addr(address->IpAddress.String));
            const u32 mask = ntohl(inet_addr(address->IpMask.String));
            if (ip == 0 || ip == INADDR_NONE || mask == 0) {
                continue;
            }
            const adapter_address entry = {ip, mask};
            out.push_back(entry);
        }
    }
    return out;
}

} // namespace

std::vector<u32> broadcast_addresses() {
    std::vector<u32> out;
    const std::vector<adapter_address> adapters = adapter_addresses();
    for (std::size_t i = 0; i < adapters.size(); i++) {
        const u32 broadcast = adapters[i].ip | ~adapters[i].mask;
        if (std::find(out.begin(), out.end(), broadcast) == out.end()) {
            out.push_back(broadcast);
        }
    }

    // Added even without an adapter, so the instances on this machine meet offline too.
    const u32 loopback = 0x7f000001u;
    bool has_loopback = false;
    for (std::size_t i = 0; i < out.size(); i++) {
        if (out[i] == loopback) {
            has_loopback = true;
            break;
        }
    }
    if (!has_loopback) {
        out.push_back(loopback);
    }
    return out;
}

std::vector<u32> local_addresses() {
    std::vector<u32> out;
    const std::vector<adapter_address> adapters = adapter_addresses();
    for (std::size_t i = 0; i < adapters.size(); i++) {
        if ((adapters[i].ip >> 24) != 127) {
            out.push_back(adapters[i].ip);
        }
    }
    return out;
}

} // namespace platform
} // namespace eosr
