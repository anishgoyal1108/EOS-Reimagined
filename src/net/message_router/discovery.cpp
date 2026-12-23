#include "net/message_router.h"

#include <algorithm>

#include "common/byte_buffer.h"
#include "core/runtime.h"
#include "core/trace_event.h"
#include "core/tracer.h"
#include "net/message_router/shared.h"
#include "net/message_router/trace.h"
#include "net/wire.h"
#include "platform/net_iface.h"

namespace eosr {

using namespace platform;

namespace {

// How often we announce ourselves, beginning at once; every peer timeout is several intervals.
constexpr std::chrono::milliseconds advertise_interval(2000);

} // namespace

bool message_router::open_discovery() {
    if (!udp_.open_udp()) {
        return false;
    }
    if (!udp_.set_broadcast(true)) {
        return false;
    }
    // Take the first free slot in the range; a slot already held by another local instance is not
    // an error, it just means that instance got there first, and we move to the next one. The
    // slot has to be exclusive for that to work, so we deliberately do not set SO_REUSEADDR here:
    // with it, a second instance would happily bind the same port and the two would then split
    // the datagrams sent to it instead of each holding its own slot.
    for (u32 port = config_.discovery_port_first; port <= config_.discovery_port_last; port++) {
        if (udp_.bind(endpoint(ip_any, static_cast<u16>(port)))) {
            discovery_port_ = static_cast<u16>(port);
            return udp_.set_nonblocking(true);
        }
    }
    return false;
}

// The message that says who we are, where our mesh listens, and where our datagrams should be sent.
net_envelope message_router::self_advertisement() const {
    net_advertise infos;
    infos.product_user_id = product_user_id_;
    infos.game_id = game_id_;
    infos.tcp_port = mesh_port_;
    infos.udp_port = discovery_port_;
    byte_writer payload;
    serialize(payload, infos);

    net_envelope envelope;
    envelope.type_tag = static_cast<u16>(message_type::net_advertise);
    envelope.source_id = product_user_id_;
    envelope.game_id = game_id_;
    envelope.payload = payload.data();
    return envelope;
}

void message_router::advertise() {
    const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
    if (now - last_advertise_ < advertise_interval) {
        return;
    }
    last_advertise_ = now;

    const std::vector<u8> datagram = discovery_datagram();

    std::vector<u32> targets = config_.broadcast_addresses;
    if (targets.empty()) {
        targets = broadcast_addresses();
        // Adapter enumeration can fail or return enough interfaces to hit the target cap. Keep
        // loopback first so same-PC discovery remains guaranteed in both cases.
        const std::vector<u32>::iterator loopback =
            std::find(targets.begin(), targets.end(), platform::ip_loopback);
        if (loopback != targets.end()) {
            targets.erase(loopback);
        }
        targets.insert(targets.begin(), platform::ip_loopback);
    }
    // The cap applies before the seeds join, so many adapters cannot push out a configured peer.
    if (targets.size() > max_discovery_targets) {
        targets.resize(max_discovery_targets);
    }
    for (std::size_t i = 0; i < config_.peer_seed_addresses.size(); i++) {
        const u32 seed = config_.peer_seed_addresses[i];
        bool duplicate = false;
        for (std::size_t k = 0; k < targets.size(); k++) {
            if (targets[k] == seed) {
                duplicate = true;
                break;
            }
        }
        if (!duplicate) {
            targets.push_back(seed);
        }
    }
    // Reach every slot on every attached network, since we do not know which one a peer holds.
    for (std::size_t i = 0; i < targets.size(); i++) {
        for (u32 port = config_.discovery_port_first; port <= config_.discovery_port_last; port++) {
            udp_.send_to(datagram.data(), datagram.size(),
                         endpoint(targets[i], static_cast<u16>(port)));
        }
    }

    // The same announcement goes to every established peer over the sealed mesh, where it means
    // something. Send it independently: one backpressured peer must not suppress keepalives to every
    // healthy peer through the all-or-none application-broadcast admission rule. Liveness rests on
    // a frame the peer's key sealed, never on a UDP broadcast anyone could have sent.
    const std::vector<std::string> peers = peer_ids();
    for (std::size_t i = 0; i < peers.size(); ++i) {
        net_envelope sealed_announcement = self_advertisement();
        sealed_announcement.dest_id = peers[i];
        send(sealed_announcement);
    }
}

void message_router::handle_advertise(const net_envelope& msg, const endpoint& from) {
    net_advertise infos;
    byte_reader reader(msg.payload.data(), msg.payload.size());
    if (!deserialize(reader, infos) || reader.remaining() != 0) {
        return;
    }
    // Ignore ourselves, a malformed advertisement, and instances of a different game.
    if (!peer_id_is_valid(infos.product_user_id) ||
        infos.product_user_id == product_user_id_ ||
        removed_peers_.count(infos.product_user_id) != 0) {
        return;
    }
    if (msg.source_id != infos.product_user_id || msg.dest_id.size() != 0 ||
        msg.game_id != game_id_ || infos.game_id != game_id_ || infos.tcp_port == 0) {
        return;
    }

    // An advertisement is a hint about where to look and nothing more. It cannot refresh a peer's
    // liveness -- that rests on frames the peer's key sealed -- and it cannot introduce anyone: all
    // it does is start a handshake that will decide for itself who is there.
    const std::map<std::string, peer>::iterator known = peers_.find(infos.product_user_id);
    if (known != peers_.end() && !is_silent(known->second)) {
        return;
    }

    // Both hear each other, so only the lower id dials, but a silent peer is dialed by who notices.
    if (product_user_id_ > infos.product_user_id && known == peers_.end()) {
        // It may have opened its port after our last one. The lower id never answers, so this ends.
        const std::vector<u8> datagram = discovery_datagram();
        udp_.send_to(datagram.data(), datagram.size(), from);
        return;
    }
    if (is_connecting_to(infos.product_user_id)) {
        return; // already on our way there
    }
    if (dialing_.size() >= max_dialing_peers ||
        handshaking_.size() >= max_handshaking_peers || peers_.size() >= max_live_peers) {
        net_reason("handshake", infos.product_user_id, "capacity", false, true);
        return;
    }

    if (global_tracer().enabled()) {
        std::vector<trace_field> fields;
        fields.push_back(peer_field(infos.product_user_id));
        fields.push_back(make_field(field_id::port, tv_uint(infos.tcp_port)));
        net_record("discover", fields);
    }

    if (!begin_dial(endpoint(from.ip, infos.tcp_port), infos.product_user_id)) {
        net_reason("handshake", infos.product_user_id, "dial_failed", false, true);
    }
}

} // namespace eosr
