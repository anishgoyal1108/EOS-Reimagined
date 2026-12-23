#ifndef EOSR_MANAGER_MANAGER_SESSION_SHARED_H
#define EOSR_MANAGER_MANAGER_SESSION_SHARED_H

#include <chrono>
#include <cstddef>

#include "common/types.h"

namespace eosr {
namespace manager {

// Announce cadence and how long a silent peer stays. The first advertisement goes out immediately;
// the timeout is several intervals so a single lost datagram never drops a live peer.
const std::chrono::milliseconds advertise_interval(500);
const std::chrono::milliseconds peer_timeout(10000);
const std::chrono::milliseconds dial_timeout(5000);
const std::chrono::milliseconds handshake_timeout(5000);

const std::size_t frame_prefix_len = 4;

// A UDP datagram on the session port is discovery in the clear, believed about nothing.
const u8 datagram_discovery = 0x01;

// Bound the strings we take off the wire so a peer cannot make us hold arbitrary memory.
const std::size_t max_wire_string = 512;

void write_be32(u8 out[4], u32 value);

} // namespace manager
} // namespace eosr

#endif
