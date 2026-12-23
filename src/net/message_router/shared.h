#ifndef EOSR_NET_MESSAGE_ROUTER_SHARED_H
#define EOSR_NET_MESSAGE_ROUTER_SHARED_H

#include <cstddef>
#include <string>

#include "common/types.h"
#include "net/wire.h"

namespace eosr {

const std::size_t stream_chunk = 4096;
const std::size_t frame_prefix_len = 4;

// What a datagram is. Discovery is in the clear and believed about nothing; P2P data is sealed and
// is the only thing on this socket that carries any weight. The byte is what tells them apart, so
// neither has to be guessed at from its shape.
const u8 datagram_discovery = 0x01;
const u8 datagram_p2p = 0x02;

// Hard bounds keep a silent peer, handshake flood, or busy local producer from turning one game
// tick into unbounded work or process memory growth.
const std::size_t max_outbox_bytes = 4 * 1024 * 1024;
const std::size_t max_handshake_outbox_bytes = 64 * 1024;
const std::size_t max_aggregate_outbox_bytes = 16 * 1024 * 1024;
const std::size_t max_self_outbox_bytes = static_cast<std::size_t>(max_message_size) +
                                          frame_prefix_len;
const std::size_t max_live_peers = 64;
const std::size_t max_handshaking_peers = 32;
const std::size_t max_dialing_peers = 64;
const std::size_t max_stream_bytes_per_tick = 256 * 1024;
const std::size_t max_stream_frames_per_tick = 1024;
const std::size_t max_stream_reads_per_tick = 256;
const std::size_t max_output_bytes_per_flush = 256 * 1024;
const std::size_t max_output_sends_per_flush = 64;
const std::size_t max_datagrams_per_tick = 256;
const std::size_t max_accepts_per_tick = 64;
const std::size_t max_peer_id_length = 128;
const std::size_t max_discovery_ports = 64;
const std::size_t max_discovery_targets = 64;

bool peer_id_is_valid(const std::string& id);
bool is_wire_transport_control(u16 type_tag);
void write_be32(u8 out[4], u32 value);
u32 read_be32(const u8* data);

} // namespace eosr

#endif
