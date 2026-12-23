#include "net/message_router.h"

#include "common/byte_buffer.h"
#include "common/crypto.h"
#include "net/message_router/shared.h"
#include "net/wire.h"

namespace eosr {

using namespace platform;

namespace {

const std::size_t udp_buffer_size = 4096;

// [kind][u32 tag][u64 sequence], then the sealed body.
const std::size_t datagram_header_len = 1 + 4 + 8;

void write_be64(u8 out[8], u64 value) {
    for (int i = 0; i < 8; i++) {
        out[i] = static_cast<u8>((value >> (56 - 8 * i)) & 0xff);
    }
}

u64 read_be64(const u8* data) {
    u64 value = 0;
    for (int i = 0; i < 8; i++) {
        value = (value << 8) | data[i];
    }
    return value;
}

} // namespace

bool message_router::send_datagram(const std::string& peer_id, const std::vector<u8>& payload) {
    if (!running_) {
        return false;
    }
    std::map<std::string, peer>::iterator it = peers_.find(peer_id);
    if (it == peers_.end() || peer_drop_pending(peer_id) ||
        it->second.datagram_addr.port == 0 || !it->second.channel) {
        return false; // no peer, or it has not yet told us where its datagrams go
    }
    if (payload.size() > udp_buffer_size - datagram_header_len - aead_tag_len) {
        return false;
    }
    u64 seq = 0;
    std::vector<u8> sealed;
    if (!it->second.channel->seal_datagram(product_user_id_, peer_id, payload, seq, sealed)) {
        return false;
    }

    std::vector<u8> datagram;
    datagram.reserve(datagram_header_len + sealed.size());
    datagram.push_back(datagram_p2p);
    u8 header[12];
    write_be32(header, it->second.channel->udp_send_tag());
    write_be64(header + 4, seq);
    datagram.insert(datagram.end(), header, header + sizeof(header));
    datagram.insert(datagram.end(), sealed.begin(), sealed.end());

    // A datagram that the socket will not take is a datagram that was lost, which is exactly what
    // the caller signed up for. We do not queue it, because holding it would be the head-of-line
    // blocking they asked us to avoid.
    if (udp_.send_to(datagram.data(), datagram.size(), it->second.datagram_addr) <= 0) {
        return false;
    }
    datagrams_sent_++;
    return true;
}

void message_router::handle_datagram(const u8* data, std::size_t len) {
    if (len < datagram_header_len + aead_tag_len) {
        return;
    }
    const u32 tag = read_be32(data + 1);
    const u64 seq = read_be64(data + 5);

    // The tag says whose key this was sealed with. Only the two ends hold that key, so finding the
    // peer by it is not trusting anybody: a datagram we cannot then open is simply not from them.
    std::map<std::string, peer>::iterator it = peers_.begin();
    for (; it != peers_.end(); ++it) {
        if (!peer_drop_pending(it->first) && it->second.channel &&
            it->second.channel->udp_recv_tag() == tag) {
            break;
        }
    }
    if (it == peers_.end()) {
        return;
    }

    std::vector<u8> plain;
    if (!it->second.channel->open_datagram(it->first, product_user_id_, seq,
                                           data + datagram_header_len,
                                           len - datagram_header_len, plain)) {
        // It did not authenticate, or we have already had it. Either way it is dropped, and quietly:
        // unlike the mesh, an unreliable path has no session to tear down, and a peer that can send
        // us rubbish over UDP must not be able to end a working connection by doing so.
        return;
    }

    // From here it is the same message the mesh would have carried. Who it is from is the key that
    // opened it, never anything inside it.
    net_envelope msg;
    msg.type_tag = static_cast<u16>(message_type::p2p_data);
    msg.source_id = it->first;
    msg.dest_id = product_user_id_;
    msg.game_id = game_id_;
    msg.payload = plain;
    it->second.last_seen = std::chrono::steady_clock::now();
    datagrams_received_++;
    ++cached_peer_messages_[msg.source_id];
    const u64 dispatch_epoch = run_epoch_;
    try {
        dispatch(msg);
        if (run_epoch_ != dispatch_epoch) {
            return;
        }
        finish_cached_peer_message(msg.source_id);
    } catch (...) {
        if (run_epoch_ == dispatch_epoch) {
            stop();
        }
        throw;
    }
}

// A peer's sealed advertisement is the only thing that tells us where to aim a datagram at it. The
// port comes from a frame its key sealed; the address comes from the connection that key
// authenticated. Neither is anyone else's to redirect.
bool message_router::learn_datagram_port(const std::string& peer_id, const net_envelope& msg) {
    net_advertise infos;
    byte_reader reader(msg.payload.data(), msg.payload.size());
    if (!deserialize(reader, infos) || reader.remaining() != 0 || infos.udp_port == 0 ||
        infos.product_user_id != peer_id || infos.game_id != game_id_) {
        return false;
    }
    std::map<std::string, peer>::iterator it = peers_.find(peer_id);
    if (it != peers_.end()) {
        it->second.datagram_addr.port = infos.udp_port;
        return true;
    }
    return false;
}

void message_router::drain_datagrams() {
    u8 temp[udp_buffer_size];
    for (std::size_t received = 0; received < max_datagrams_per_tick; ++received) {
        endpoint from;
        const int count = udp_.recv_from(temp, sizeof(temp), from);
        if (count < 0 && udp_.last_error() == sock_error::would_block) {
            break;
        }
        // Empty, oversized, or an error left by an earlier send: the next datagram may be fine.
        if (count <= 0) {
            continue;
        }
        const std::size_t len = static_cast<std::size_t>(count);

        // A sealed datagram is P2P gameplay data, and the key that opens it is the only thing that
        // says who sent it.
        if (temp[0] == datagram_p2p) {
            handle_datagram(temp, len);
            if (!running_) {
                return;
            }
            continue;
        }
        if (temp[0] != datagram_discovery) {
            continue;
        }

        // Discovery is the only thing that arrives here in the clear, and it is believed about
        // nothing: all it can do is start a handshake that decides for itself who is there.
        byte_reader reader(temp + 1, len - 1);
        net_envelope msg;
        if (!deserialize(reader, msg) || reader.remaining() != 0) {
            continue;
        }
        if (msg.type_tag == static_cast<u16>(message_type::net_advertise)) {
            handle_advertise(msg, from);
        }
    }
}

} // namespace eosr
