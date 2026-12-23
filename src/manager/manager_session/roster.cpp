#include "manager/manager_session.h"

#include <map>

#include "common/byte_buffer.h"
#include "manager/manager_session/shared.h"

namespace eosr {
namespace manager {

namespace {

bool valid_state(u8 raw) { return raw <= static_cast<u8>(launch_state::launch_failed); }

} // namespace

std::vector<session_member> manager_session::roster() const {
    std::vector<session_member> out;
    std::map<std::string, peer>::const_iterator it = peers_.begin();
    for (; it != peers_.end(); ++it) {
        out.push_back(it->second.member);
    }
    return out;
}

void manager_session::emit(session_event_type type, const session_member& member) {
    session_event event;
    event.type = type;
    event.member = member;
    events_.push_back(event);
}

void manager_session::send_hello(peer& entry) {
    byte_writer body;
    body.put_u8(static_cast<u8>(session_msg::hello));
    body.put_u8(1); // message version
    body.put_string(config_.display_name);
    body.put_string(config_.app_id);
    body.put_string(config_.session_token); // token-proof echo (the real proof is the handshake)
    body.put_u8(static_cast<u8>(local_state_));
    body.put_u16(local_reason_);
    std::vector<u8> framed;
    if (!seal_frame(*entry.channel, body.data(), framed)) {
        return;
    }
    queue_and_flush(entry, framed);
}

void manager_session::send_state_to(peer& entry) {
    byte_writer body;
    body.put_u8(static_cast<u8>(session_msg::state_update));
    body.put_u8(1);
    body.put_u8(static_cast<u8>(local_state_));
    body.put_u16(local_reason_);
    std::vector<u8> framed;
    if (!seal_frame(*entry.channel, body.data(), framed)) {
        return;
    }
    queue_and_flush(entry, framed);
}

void manager_session::broadcast_state() {
    std::vector<std::string> dead;
    std::map<std::string, peer>::iterator it = peers_.begin();
    for (; it != peers_.end(); ++it) {
        byte_writer body;
        body.put_u8(static_cast<u8>(session_msg::state_update));
        body.put_u8(1);
        body.put_u8(static_cast<u8>(local_state_));
        body.put_u16(local_reason_);
        std::vector<u8> framed;
        if (!seal_frame(*it->second.channel, body.data(), framed) ||
            !queue_and_flush(it->second, framed)) {
            dead.push_back(it->first);
        }
    }
    for (std::size_t i = 0; i < dead.size(); i++) {
        drop_peer(dead[i], true);
    }
}

void manager_session::send_keepalive() {
    std::vector<std::string> dead;
    std::map<std::string, peer>::iterator it = peers_.begin();
    for (; it != peers_.end(); ++it) {
        byte_writer body;
        body.put_u8(static_cast<u8>(session_msg::keepalive));
        std::vector<u8> framed;
        if (!seal_frame(*it->second.channel, body.data(), framed) ||
            !queue_and_flush(it->second, framed)) {
            dead.push_back(it->first);
        }
    }
    for (std::size_t i = 0; i < dead.size(); i++) {
        drop_peer(dead[i], true);
    }
}

void manager_session::set_local_state(launch_state state, u16 reason_code) {
    local_state_ = state;
    local_reason_ = reason_code;
    if (running_) {
        broadcast_state();
    }
}

void manager_session::drop_peer(const std::string& id, bool notify) {
    std::map<std::string, peer>::iterator it = peers_.find(id);
    if (it == peers_.end()) {
        return;
    }
    const session_member snapshot = it->second.member;
    peers_.erase(it);
    if (notify) {
        emit(session_event_type::peer_left, snapshot);
    }
}

void manager_session::handle_message(const std::string& id, const std::vector<u8>& plain) {
    std::map<std::string, peer>::iterator it = peers_.find(id);
    if (it == peers_.end()) {
        return;
    }
    peer& entry = it->second;

    byte_reader reader(plain.data(), plain.size());
    u8 tag = 0;
    if (!reader.get_u8(tag)) {
        return;
    }
    switch (static_cast<session_msg>(tag)) {
    case session_msg::hello: {
        u8 version = 0;
        std::string name;
        std::string app;
        std::string token;
        u8 state = 0;
        u16 reason = 0;
        if (!reader.get_u8(version) || !reader.get_string(name) || !reader.get_string(app) ||
            !reader.get_string(token) || !reader.get_u8(state) || !reader.get_u16(reason)) {
            return;
        }
        if (name.size() > max_wire_string || app.size() > max_wire_string || !valid_state(state)) {
            return;
        }
        entry.member.display_name = name;
        entry.member.app_id = app;
        entry.member.state = static_cast<launch_state>(state);
        entry.member.reason_code = reason;
        entry.member.hello_seen = true;
        emit(session_event_type::peer_state_changed, entry.member);
        break;
    }
    case session_msg::state_update: {
        u8 version = 0;
        u8 state = 0;
        u16 reason = 0;
        if (!reader.get_u8(version) || !reader.get_u8(state) || !reader.get_u16(reason)) {
            return;
        }
        if (!valid_state(state)) {
            return;
        }
        const launch_state next = static_cast<launch_state>(state);
        if (entry.member.state != next || entry.member.reason_code != reason) {
            entry.member.state = next;
            entry.member.reason_code = reason;
            emit(session_event_type::peer_state_changed, entry.member);
        }
        break;
    }
    case session_msg::keepalive:
        break; // liveness only; last_seen is already refreshed by the caller
    case session_msg::log_offer:
        on_log_offer(entry, reader);
        break;
    case session_msg::log_accept:
        on_log_decision(entry, true, reader);
        break;
    case session_msg::log_decline:
        on_log_decision(entry, false, reader);
        break;
    case session_msg::log_chunk:
        on_log_chunk(entry, reader);
        break;
    case session_msg::log_complete:
        on_log_complete(id, entry, reader);
        break;
    default:
        break; // an unknown type is ignored, not fatal
    }
}

void manager_session::drain_peers() {
    const std::vector<session_member> members = roster();
    std::vector<std::string> ids;
    for (std::size_t i = 0; i < members.size(); i++) {
        ids.push_back(members[i].member_id);
    }

    struct decoded {
        std::string id;
        std::vector<u8> plain;
    };
    std::vector<decoded> messages;
    std::vector<std::string> dead;

    for (std::size_t i = 0; i < ids.size(); i++) {
        std::map<std::string, peer>::iterator it = peers_.find(ids[i]);
        if (it == peers_.end()) {
            continue;
        }
        peer& entry = it->second;
        const stream_health health = read_stream(entry.connection, entry.buffer);

        bool broken = false;
        while (true) {
            std::vector<u8> sealed;
            const frame_state state = take_frame(entry.buffer, sealed);
            if (state == frame_refused) {
                broken = true;
                break;
            }
            if (state == frame_none) {
                break;
            }
            u8 prefix[frame_prefix_len];
            write_be32(prefix, static_cast<u32>(sealed.size()));
            std::vector<u8> plain;
            if (!entry.channel->unseal(sealed.data(), sealed.size(), prefix, sizeof(prefix),
                                       plain)) {
                broken = true; // forged, tampered, replayed, or reordered: the connection ends here
                break;
            }
            entry.member.last_seen = std::chrono::steady_clock::now();
            decoded d;
            d.id = ids[i];
            d.plain = plain;
            messages.push_back(d);
        }

        if (broken || health == stream_closed) {
            dead.push_back(ids[i]);
        } else if (!flush_outbox(entry.connection, entry.outbox)) {
            dead.push_back(ids[i]);
        }
    }

    // Apply decoded messages after the read pass so a handler cannot invalidate the peer table
    // underneath the traversal above.
    for (std::size_t i = 0; i < messages.size(); i++) {
        handle_message(messages[i].id, messages[i].plain);
    }
    for (std::size_t i = 0; i < dead.size(); i++) {
        drop_peer(dead[i], true);
    }
}

void manager_session::expire_peers() {
    const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
    std::vector<std::string> dead;
    std::map<std::string, peer>::iterator it = peers_.begin();
    for (; it != peers_.end(); ++it) {
        if (now - it->second.member.last_seen > peer_timeout) {
            dead.push_back(it->first);
        }
    }
    for (std::size_t i = 0; i < dead.size(); i++) {
        drop_peer(dead[i], true);
    }
}

} // namespace manager
} // namespace eosr
