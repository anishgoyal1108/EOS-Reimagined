#include "manager/manager_session.h"

#include <utility>

#include "common/byte_buffer.h"
#include "manager/manager_session/shared.h"
#include "platform/net_iface.h"

namespace eosr {
namespace manager {

using namespace platform;

bool manager_session::open_discovery() {
    if (!udp_.open_udp() || !udp_.set_broadcast(true)) {
        return false;
    }
    // Take the first free slot in the range; a slot another local manager holds is not an error, we
    // move to the next. No SO_REUSEADDR: the slot must be exclusive so two local managers do not
    // split the datagrams sent to one port.
    for (u32 port = config_.session_port_first; port <= config_.session_port_last; port++) {
        if (udp_.bind(endpoint(ip_any, static_cast<u16>(port)))) {
            session_port_ = static_cast<u16>(port);
            return udp_.set_nonblocking(true);
        }
    }
    return false;
}

void manager_session::advertise() {
    const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
    if (now - last_advertise_ < advertise_interval) {
        return;
    }
    last_advertise_ = now;

    byte_writer info;
    info.put_string(local_member_id_); // a hint only; the key has the last word
    info.put_string(config_.app_id);
    info.put_u16(listen_port_);
    info.put_u16(session_port_);

    std::vector<u8> datagram;
    datagram.reserve(1 + info.size());
    datagram.push_back(datagram_discovery);
    datagram.insert(datagram.end(), info.data().begin(), info.data().end());

    std::vector<u32> targets = broadcast_addresses();
    for (std::size_t i = 0; i < config_.peer_addresses.size(); i++) {
        const u32 seed = config_.peer_addresses[i];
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
    for (std::size_t i = 0; i < targets.size(); i++) {
        for (u32 port = config_.session_port_first; port <= config_.session_port_last; port++) {
            udp_.send_to(datagram.data(), datagram.size(),
                         endpoint(targets[i], static_cast<u16>(port)));
        }
    }

    // A sealed keepalive keeps quiet peers alive on liveness the peer's key sealed, never on a
    // broadcast anyone could have sent.
    send_keepalive();
}

void manager_session::handle_advertise(const u8* data, std::size_t len,
                                       const endpoint& from) {
    byte_reader reader(data, len);
    std::string member_id;
    std::string app_id;
    u16 tcp_port = 0;
    u16 udp_port = 0;
    if (!reader.get_string(member_id) || !reader.get_string(app_id) ||
        !reader.get_u16(tcp_port) || !reader.get_u16(udp_port)) {
        return;
    }
    if (member_id.empty() || member_id.size() > max_wire_string || member_id == local_member_id_) {
        return;
    }
    if (app_id != config_.app_id || tcp_port == 0) {
        return; // a manager watching a different app is not part of this session
    }
    if (peers_.find(member_id) != peers_.end() || is_connecting_to(member_id)) {
        return;
    }
    // Both ends hear each other, so both would dial. The lower id dials, the higher accepts, leaving
    // exactly one connection between any two managers.
    if (local_member_id_ > member_id) {
        return;
    }

    socket connection;
    if (!connection.open_tcp() || !connection.set_nonblocking(true)) {
        return;
    }
    dialing_peer dial;
    dial.address = endpoint(from.ip, tcp_port);
    dial.member_id = member_id;
    dial.started_at = std::chrono::steady_clock::now();
    dial.connection = std::move(connection);
    if (!dial.connection.connect(dial.address)) {
        return; // finished-or-in-progress reports through last_error; an outright failure drops here
    }
    dialing_[member_id] = std::move(dial);
}

} // namespace manager
} // namespace eosr
