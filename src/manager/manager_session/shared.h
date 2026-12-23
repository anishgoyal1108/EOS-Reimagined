#ifndef EOSR_MANAGER_MANAGER_SESSION_SHARED_H
#define EOSR_MANAGER_MANAGER_SESSION_SHARED_H

#include <chrono>
#include <cstddef>

#include "common/types.h"
#include "net/wire.h"

namespace eosr {
namespace manager {

// The timeout is several intervals, so one lost datagram drops nobody.
constexpr std::chrono::milliseconds advertise_interval(500);
constexpr std::chrono::milliseconds peer_timeout(10000);
constexpr std::chrono::milliseconds dial_timeout(5000);
constexpr std::chrono::milliseconds handshake_timeout(5000);

// Connections that have not proved a key, ours and theirs together; one more is closed at once.
const std::size_t max_handshaking_peers = 32;

// A UDP datagram on the session port is discovery in the clear, believed about nothing.
const u8 datagram_discovery = 0x01;

// Bound the strings we take off the wire so a peer cannot make us hold arbitrary memory.
const std::size_t max_wire_string = 512;

} // namespace manager
} // namespace eosr

#endif
