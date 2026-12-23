#include "platform/net_iface.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>

namespace eosr {
namespace platform {

namespace {

// Adds the broadcast address of every adapter with an IPv4 address to `out`. With no adapter at
// all (every one disabled, or none installed) GetAdaptersInfo reports ERROR_NO_DATA, and there is
// nothing to add.
void add_adapter_broadcasts(std::vector<u32>& out) {
    // GetAdaptersInfo tells us how much room it needs, and the table can grow between the two
    // calls, so we retry with the size it reports.
    ULONG size = 0;
    if (GetAdaptersInfo(0, &size) != ERROR_BUFFER_OVERFLOW || size == 0) {
        return;
    }
    std::vector<u8> storage(size);
    IP_ADAPTER_INFO* adapters = reinterpret_cast<IP_ADAPTER_INFO*>(storage.data());
    if (GetAdaptersInfo(adapters, &size) != NO_ERROR) {
        return;
    }

    for (IP_ADAPTER_INFO* adapter = adapters; adapter != 0; adapter = adapter->Next) {
        for (const IP_ADDR_STRING* address = &adapter->IpAddressList; address != 0;
             address = address->Next) {
            const u32 ip = ntohl(inet_addr(address->IpAddress.String));
            const u32 mask = ntohl(inet_addr(address->IpMask.String));
            if (ip == 0 || ip == INADDR_NONE || mask == 0) {
                continue;
            }
            const u32 broadcast = ip | ~mask;

            bool known = false;
            for (std::size_t i = 0; i < out.size(); i++) {
                if (out[i] == broadcast) {
                    known = true;
                    break;
                }
            }
            if (!known) {
                out.push_back(broadcast);
            }
        }
    }
}

} // namespace

std::vector<u32> broadcast_addresses() {
    std::vector<u32> out;
    add_adapter_broadcasts(out);

    // Other instances on this machine reach us over loopback, which has no broadcast address.
    // It is added even when no adapter was found, so they still find each other offline.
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

} // namespace platform
} // namespace eosr
