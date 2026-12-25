#ifndef EOSR_NET_PEER_ADDRESS_H
#define EOSR_NET_PEER_ADDRESS_H

#include <string>

#include "platform/socket.h"

namespace eosr {

// "address" or "address:port"; the port of a bare address is 0.
bool parse_peer_seed(const std::string& text, platform::endpoint& out);
// With a port, as a player gives it to another.
bool parse_peer_address(const std::string& text, platform::endpoint& out);

} // namespace eosr

#endif
