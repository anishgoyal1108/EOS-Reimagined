#ifndef EOSR_CONTROL_CONTROL_PROTOCOL_H
#define EOSR_CONTROL_CONTROL_PROTOCOL_H

#include <cstddef>
#include <string>
#include <vector>

#include "common/types.h"

namespace eosr {
namespace control {

// The local control channel between a running SDK instance and its companion. It is deliberately
// nothing like the peer mesh: a distinct four-byte magic, its own version, a bounded frame length,
// and a per-run nonce the SDK mints at startup. The magic is not the mesh magic and does not begin
// with an HTTP method, so a browser-originated request or a stray mesh frame is refused rather than
// misparsed. The channel never carries a profile key; the trust boundary is the local desktop user.
// Spec: wiki/developers/internals/companion-client.qmd (Local control channel)

// 'E','O','R','C' -- EOS Reimagined Control. Not "GET ", "POST", or the mesh prologue domain.
const u8 magic_0 = 'E';
const u8 magic_1 = 'O';
const u8 magic_2 = 'R';
const u8 magic_3 = 'C';

const u16 protocol_version = 1;

// Loopback only: each local instance listens on the first of these that is free.
const u16 control_port_first = 55830;
const u16 control_port_last = 55839;

// magic(4) + version(2) + command(2) + nonce(8) + body-length(4).
const std::size_t frame_header_size = 20;

// A single control frame body may not exceed this; a larger declared length is refused outright so a
// malicious or confused peer cannot make us buffer without bound.
const u32 max_frame_body = 65536;

enum command_id {
    cmd_error = 0, // response only: a bounded reason string, then the connection is dropped
    cmd_hello = 1, // companion->SDK handshake; SDK returns identity, run nonce, supported routes
    cmd_list  = 2, // companion->SDK list current join candidates
    cmd_join  = 3, // companion->SDK accept a candidate or room by its opaque id; answers the outcome
    cmd_rooms = 4, // companion->SDK list what can be joined at every connected peer
    cmd_add_peer = 5,   // companion->SDK dial an address, or let a removed peer in again
    cmd_remove_peer = 6 // companion->SDK disconnect a peer and keep it out for this run
};

enum route_id {
    route_lobby = 1,
    route_session = 2,
    route_presence = 3
};

// Append one framed message (header + raw body) to `out`.
void encode_frame(std::vector<u8>& out, u16 command, u64 nonce, const std::vector<u8>& body);

struct frame {
    u16 command;
    u64 nonce;
    std::vector<u8> body;
};

enum parse_state {
    parse_incomplete, // not a whole frame yet -- wait for more bytes
    parse_ok,         // one whole frame taken; the consumed bytes are erased from `buffer`
    parse_bad         // bad magic/version or an oversized length -- the caller drops the connection
};

// Pull one whole frame off the front of `buffer`. Bounded: it never reads past what has arrived and
// never accepts a body larger than max_frame_body.
parse_state decode_frame(std::vector<u8>& buffer, frame& out);

} // namespace control
} // namespace eosr

#endif
