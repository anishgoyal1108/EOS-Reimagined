#include "manager/manager_session.h"

#include <map>
#include <utility>

#include "manager/manager_session/shared.h"
#include "net/wire.h"

namespace eosr {
namespace manager {

using namespace platform;

namespace {

const int listen_backlog = 16;

} // namespace

bool manager_session::open_listener() {
    if (!listener_.open_tcp() || !listener_.set_listener_options()) {
        return false;
    }
    if (!listener_.bind(endpoint(ip_any, 0))) { // ephemeral; peers learn it from our advertisement
        return false;
    }
    endpoint local;
    if (!listener_.local_endpoint(local)) {
        return false;
    }
    listen_port_ = local.port;
    if (!listener_.listen(listen_backlog)) {
        return false;
    }
    return listener_.set_nonblocking(true);
}

void manager_session::accept_peers() {
    while (true) {
        socket incoming;
        endpoint from;
        if (!listener_.accept(incoming, from)) {
            break;
        }
        if (!incoming.set_nonblocking(true)) {
            continue;
        }
        handshaking_peer entry;
        entry.connection = std::move(incoming);
        entry.channel.reset(new peer_channel(false, static_priv_, static_pub_, prologue_));
        entry.remote = from;
        entry.started_at = std::chrono::steady_clock::now();
        handshaking_.push_back(std::move(entry));
    }
}

void manager_session::finish_dialing() {
    std::vector<std::string> done;
    std::vector<std::string> failed;
    const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();

    std::map<std::string, dialing_peer>::iterator it = dialing_.begin();
    for (; it != dialing_.end(); ++it) {
        const connect_state state = it->second.connection.poll_connect();
        if (state == connect_state::connected) {
            done.push_back(it->first);
        } else if (state == connect_state::failed) {
            failed.push_back(it->first);
        } else if (now - it->second.started_at > dial_timeout) {
            failed.push_back(it->first);
        }
    }

    for (std::size_t i = 0; i < failed.size(); i++) {
        dialing_.erase(failed[i]); // the peer's next advertisement starts a fresh attempt
    }
    for (std::size_t i = 0; i < done.size(); i++) {
        std::map<std::string, dialing_peer>::iterator entry = dialing_.find(done[i]);
        socket connection = std::move(entry->second.connection);
        const std::string expected = entry->second.member_id;
        dialing_.erase(entry);

        // The connection is up; the dialer is the Noise initiator and speaks first.
        handshaking_peer shaking;
        shaking.connection = std::move(connection);
        shaking.channel.reset(new peer_channel(true, static_priv_, static_pub_, prologue_));
        shaking.expected_id = expected;
        shaking.started_at = now;

        std::vector<u8> opening;
        if (!shaking.channel->open(opening)) {
            continue; // no secure randomness; we must not proceed with a guessable ephemeral
        }
        const std::vector<u8> framed = frame_message(opening);
        shaking.outbox.insert(shaking.outbox.end(), framed.begin(), framed.end());
        if (!flush_outbox(shaking.connection, shaking.outbox)) {
            continue;
        }
        handshaking_.push_back(std::move(shaking));
    }
}

void manager_session::drain_handshaking() {
    std::size_t i = 0;
    while (i < handshaking_.size()) {
        handshaking_peer& entry = handshaking_[i];

        bool failed = !flush_outbox(entry.connection, entry.outbox);
        const stream_health health =
            failed ? stream_closed : read_stream(entry.connection, entry.buffer);

        // One frame at a time, stopping the moment the handshake completes: a peer may pipeline its
        // first sealed frame behind its last handshake message, and that frame is not a handshake
        // message -- it stays in the buffer for the established path.
        std::string proved;
        while (!failed && !entry.channel->established()) {
            std::vector<u8> message;
            const frame_state state = take_frame(entry.buffer, message);
            if (state == frame_refused) {
                failed = true;
                break;
            }
            if (state == frame_none) {
                break;
            }
            std::vector<u8> reply;
            const peer_channel::step result =
                entry.channel->read_handshake(message.data(), message.size(), reply);
            if (result == peer_channel::step_failed) {
                failed = true; // wrong token (prologue), wrong version, or a bad tag: no session here
                break;
            }
            if (!reply.empty()) {
                const std::vector<u8> framed = frame_message(reply);
                entry.outbox.insert(entry.outbox.end(), framed.begin(), framed.end());
                if (!flush_outbox(entry.connection, entry.outbox)) {
                    failed = true;
                    break;
                }
            }
            if (result == peer_channel::step_done) {
                proved = id_of_key(entry.channel->remote_static());
            }
        }

        // The advertisement said who would answer; the key says who did. If they disagree, we want
        // no part of the connection.
        if (!failed && !proved.empty() && !entry.expected_id.empty() &&
            entry.expected_id != proved) {
            failed = true;
        }

        // A closed socket cannot carry a frame, so an EOF ends it whether or not the handshake
        // finished first -- adopting a peer that is already unreachable would announce it and then
        // drop it on the next tick.
        if (failed || health == stream_closed) {
            handshaking_.erase(handshaking_.begin() + i);
            continue;
        }
        if (proved.empty()) {
            i++; // still shaking hands
            continue;
        }

        socket connection = std::move(entry.connection);
        std::unique_ptr<peer_channel> channel = std::move(entry.channel);
        const std::vector<u8> leftover = entry.buffer;
        const std::vector<u8> unsent = entry.outbox;
        handshaking_.erase(handshaking_.begin() + i);
        adopt_peer(proved, std::move(connection), std::move(channel), leftover, unsent);
    }
}

bool manager_session::adopt_peer(const std::string& id, socket connection,
                                 std::unique_ptr<peer_channel> channel,
                                 const std::vector<u8>& leftover, const std::vector<u8>& unsent) {
    if (id.empty() || id == local_member_id_ || !channel) {
        return false;
    }
    if (peers_.find(id) != peers_.end()) {
        // Already connected: refuse a second connection under this id rather than displacing the
        // live one. A genuinely dead peer is dropped when its stream next reads closed.
        return false;
    }
    peer& entry = peers_[id];
    entry.connection = std::move(connection);
    entry.channel = std::move(channel);
    entry.buffer = leftover;
    entry.outbox = unsent;
    entry.member = session_member();
    entry.member.member_id = id;
    entry.member.last_seen = std::chrono::steady_clock::now();

    emit(session_event_type::peer_joined, entry.member);

    // Tell the peer who we are and our current state, over the sealed channel. Both ends do this on
    // connect, so a state set before the peer arrived still reaches it.
    send_hello(entry);
    return true;
}

void manager_session::expire_handshaking() {
    const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
    std::size_t i = 0;
    while (i < handshaking_.size()) {
        if (now - handshaking_[i].started_at > handshake_timeout) {
            handshaking_.erase(handshaking_.begin() + i);
            continue;
        }
        i++;
    }
}

bool manager_session::is_connecting_to(const std::string& id) const {
    if (dialing_.find(id) != dialing_.end()) {
        return true;
    }
    for (std::size_t i = 0; i < handshaking_.size(); i++) {
        if (handshaking_[i].expected_id == id) {
            return true;
        }
    }
    return false;
}

} // namespace manager
} // namespace eosr
