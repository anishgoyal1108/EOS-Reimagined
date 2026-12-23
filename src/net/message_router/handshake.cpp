#include "net/message_router.h"

#include <utility>

#include "common/log.h"
#include "net/message_router/shared.h"
#include "net/message_router/trace.h"
#include "net/wire.h"

namespace eosr {

using namespace platform;

namespace {

constexpr std::chrono::milliseconds direct_dial_interval(2000);

bool same_endpoint(const endpoint& a, const endpoint& b) {
    return a.ip == b.ip && a.port == b.port;
}

} // namespace

std::size_t message_router::handshaking_peer_capacity() {
    return max_handshaking_peers;
}

std::size_t message_router::dialing_peer_capacity() {
    return max_dialing_peers;
}

void message_router::stop_dialing_directly(const endpoint& address) {
    for (std::size_t i = dialing_.size(); i-- > 0;) {
        if (dialing_[i].expected_id.empty() && same_endpoint(dialing_[i].address, address)) {
            dialing_.erase(dialing_.begin() + i);
        }
    }
    for (std::size_t i = handshaking_.size(); i-- > 0;) {
        if (handshaking_[i].direct && same_endpoint(handshaking_[i].remote, address)) {
            handshaking_.erase(handshaking_.begin() + i);
        }
    }
}

void message_router::accept_peers() {
    // A peer dials our mesh listener after hearing our advertisement. It is nobody yet: it has to
    // prove which key it holds before it is a peer, so it goes straight into a handshake.
    for (std::size_t accepted = 0; accepted < max_accepts_per_tick; ++accepted) {
        socket incoming;
        endpoint from;
        if (!mesh_.accept(incoming, from)) {
            break;
        }
        if (!incoming.set_nonblocking(true)) {
            continue;
        }
        if (handshaking_.size() >= max_handshaking_peers ||
            peers_.size() >= max_live_peers) {
            net_reason("handshake", std::string(), "capacity", false, true);
            continue;
        }
        handshaking_peer entry;
        entry.connection = std::move(incoming);
        entry.channel.reset(new peer_channel(false, static_priv_, static_pub_, prologue_));
        entry.remote = from;
        entry.started_at = std::chrono::steady_clock::now();
        handshaking_.push_back(std::move(entry));
        net_reason("handshake", std::string(), "responder_started", false);
    }
}

message_router::direct_peer* message_router::find_direct_peer(const endpoint& address) {
    for (std::size_t i = 0; i < direct_peers_.size(); i++) {
        if (same_endpoint(direct_peers_[i].address, address)) {
            return &direct_peers_[i];
        }
    }
    return 0;
}

bool message_router::is_dialing_directly(const endpoint& address) const {
    for (std::size_t i = 0; i < dialing_.size(); i++) {
        if (dialing_[i].expected_id.empty() && same_endpoint(dialing_[i].address, address)) {
            return true;
        }
    }
    for (std::size_t i = 0; i < handshaking_.size(); i++) {
        if (handshaking_[i].direct && same_endpoint(handshaking_[i].remote, address)) {
            return true;
        }
    }
    return false;
}

void message_router::record_connect_failure(const std::string& expected_id,
                                            const endpoint& address, bool direct,
                                            const char* reason) {
    if (direct) {
        direct_peer* target = find_direct_peer(address);
        if (target != 0 && target->failure_recorded) {
            return;
        }
        if (target != 0) {
            target->failure_recorded = true;
        }
    }
    net_reason("handshake", expected_id, reason, false, true);
}

void message_router::dial_direct_peers() {
    const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
    for (std::size_t i = 0; i < direct_peers_.size(); i++) {
        direct_peer& target = direct_peers_[i];
        // Two peers can share one address, so the id proved there says whether it is connected.
        const std::map<std::string, peer>::iterator known = peers_.find(target.proved_id);
        if (known != peers_.end() && !is_silent(known->second)) {
            target.failure_recorded = false;
            continue;
        }
        if (target.own_address || now - target.last_attempt < direct_dial_interval ||
            is_dialing_directly(target.address) || is_connecting_to(target.proved_id)) {
            continue;
        }
        if (dialing_.size() >= max_dialing_peers || handshaking_.size() >= max_handshaking_peers ||
            peers_.size() >= max_live_peers) {
            return;
        }
        target.last_attempt = now;
        if (!begin_dial(target.address, std::string())) {
            record_connect_failure(std::string(), target.address, true, "dial_failed");
        }
    }
}

bool message_router::begin_dial(const endpoint& address, const std::string& expected_id) {
    dialing_peer dial;
    // Non-blocking, so a stale or filtered port cannot stall the game; a later tick finishes it.
    if (!dial.connection.open_tcp() || !dial.connection.set_nonblocking(true) ||
        !dial.connection.connect(address)) {
        return false;
    }
    dial.address = address;
    dial.expected_id = expected_id;
    dial.started_at = std::chrono::steady_clock::now();
    dialing_.push_back(std::move(dial));
    return true;
}

void message_router::finish_dialing() {
    const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
    std::size_t i = 0;
    while (i < dialing_.size()) {
        const connect_state state = dialing_[i].connection.poll_connect();
        const bool expired = now - dialing_[i].started_at > config_.dial_timeout;
        if (state == connect_state::pending && !expired) {
            i++;
            continue;
        }
        dialing_peer dialed = std::move(dialing_[i]);
        dialing_.erase(dialing_.begin() + i); // the next advertisement or direct dial tries afresh
        if (state != connect_state::connected) {
            record_connect_failure(dialed.expected_id, dialed.address, dialed.expected_id.empty(),
                                   state == connect_state::failed ? "dial_failed" : "timeout");
            continue;
        }
        start_handshake(std::move(dialed));
    }
}

void message_router::start_handshake(dialing_peer dialed) {
    const std::string& expected_id = dialed.expected_id;
    const bool direct = expected_id.empty();
    if (handshaking_.size() >= max_handshaking_peers || peers_.size() >= max_live_peers) {
        record_connect_failure(expected_id, dialed.address, direct, "capacity");
        return;
    }

    // The connection is up. We speak first: the dialer is the Noise initiator.
    handshaking_peer shaking;
    shaking.connection = std::move(dialed.connection);
    shaking.channel.reset(new peer_channel(true, static_priv_, static_pub_, prologue_));
    shaking.expected_id = expected_id;
    shaking.direct = direct;
    shaking.remote = dialed.address;
    shaking.started_at = std::chrono::steady_clock::now();
    const direct_peer* target = direct ? find_direct_peer(dialed.address) : 0;
    if (target == 0 || !target->failure_recorded) {
        net_reason("handshake", expected_id, "initiator_started", false);
    }

    std::vector<u8> opening;
    if (!shaking.channel->open(opening)) {
        // Without secure randomness we must not proceed with a guessable ephemeral.
        record_connect_failure(expected_id, dialed.address, direct, "random_failed");
        return;
    }
    const std::vector<u8> framed = frame_message(opening);
    if (!can_queue_output(shaking.outbox.size(), framed.size(), max_handshake_outbox_bytes)) {
        record_connect_failure(expected_id, dialed.address, direct, "output_capacity");
        return;
    }
    shaking.outbox.insert(shaking.outbox.end(), framed.begin(), framed.end());
    if (!flush_outbox(shaking.connection, shaking.outbox)) {
        record_connect_failure(expected_id, dialed.address, direct, "send_failed");
        return;
    }
    handshaking_.push_back(std::move(shaking));
}

void message_router::read_handshake_frames(handshaking_peer& entry, bool& failed,
                                           const char*& failure_reason) {
    // One frame at a time, and we stop the moment the handshake completes: a peer may well
    // pipeline its first sealed frame behind its last handshake message, and that frame is not
    // a handshake message. It stays in the buffer for the established path to open.
    std::size_t frames = 0;
    while (!failed && !entry.channel->established() &&
           frames < max_stream_frames_per_tick) {
        std::vector<u8> message;
        const frame_state state = take_frame(entry.buffer, message);
        if (state == frame_refused) {
            failed = true;
            failure_reason = "frame_too_large";
            break;
        }
        if (state == frame_none) {
            break;
        }
        ++frames;
        std::vector<u8> reply;
        const peer_channel::step result =
            entry.channel->read_handshake(message.data(), message.size(), reply);
        if (result == peer_channel::step_failed) {
            failed = true;
            failure_reason = "authentication_failed";
            break;
        }
        if (!reply.empty()) {
            const std::vector<u8> framed = frame_message(reply);
            if (!can_queue_output(entry.outbox.size(), framed.size(),
                                  max_handshake_outbox_bytes)) {
                failed = true;
                failure_reason = "output_capacity";
                break;
            }
            entry.outbox.insert(entry.outbox.end(), framed.begin(), framed.end());
            if (!flush_outbox(entry.connection, entry.outbox)) {
                failed = true;
                failure_reason = "send_failed";
                break;
            }
        }
        if (result == peer_channel::step_done) {
            entry.proved_id = id_of_key(entry.channel->remote_static());
        }
    }
}

bool message_router::admit_proved_id(handshaking_peer& entry, const std::string& proved) {
    direct_peer* target =
        entry.direct && !proved.empty() ? find_direct_peer(entry.remote) : 0;
    if (target != 0) {
        target->proved_id = proved;
    }

    // A list shared by all players holds our own address too. Both ends of that dial are ours.
    if (proved == product_user_id_) {
        if (target != 0) {
            target->own_address = true;
        }
        net_reason("handshake", std::string(), "own_identity", false);
        return false;
    }

    if (removed_peers_.count(proved) != 0) {
        if (target == 0 || !target->readmits) {
            record_connect_failure(proved, entry.remote, entry.direct, "removed");
            return false;
        }
        removed_peers_.erase(proved);
    }
    return true;
}

void message_router::drain_handshaking() {
    std::size_t i = 0;
    while (i < handshaking_.size()) {
        handshaking_peer& entry = handshaking_[i];

        bool failed = !flush_outbox(entry.connection, entry.outbox);
        const char* failure_reason = failed ? "send_failed" : 0;
        const stream_health health =
            failed ? stream_closed : read_stream(entry.connection, entry.buffer);

        read_handshake_frames(entry, failed, failure_reason);
        const std::string proved = entry.proved_id;
        if (!admit_proved_id(entry, proved)) {
            handshaking_.erase(handshaking_.begin() + i);
            continue;
        }

        // The advertisement said who would answer here. The key says who actually did. If they
        // disagree, the advertisement was not telling the truth about who lives at this address,
        // and we want no part of the connection -- we do not quietly adopt whoever turned up.
        if (!failed && !proved.empty() && !entry.expected_id.empty() &&
            entry.expected_id != proved) {
            log_warn("net: the peer that answered is not the one that was advertised");
            failed = true;
            failure_reason = "identity_mismatch";
        }

        // A peer that hung up is gone, and a valid proof arriving in the same read does not bring it
        // back: a closed socket cannot carry a frame. Adopting one would announce a peer that is
        // already unreachable -- every interface would take it onto a roster, and then take it off
        // again on the very next tick when the dead stream reads closed. So the EOF decides,
        // whether or not the handshake finished first.
        if (failed || health == stream_closed) {
            if (failure_reason == 0) {
                const bool duplicate = peers_.find(entry.proved_id) != peers_.end();
                failure_reason = duplicate ? "duplicate_peer" : "stream_closed";
            }
            record_connect_failure(entry.expected_id, entry.remote, entry.direct, failure_reason);
            handshaking_.erase(handshaking_.begin() + i);
            continue;
        }
        if (proved.empty()) {
            i++; // still shaking hands
            continue;
        }

        // The peer is alive at the far end of this one, so a silent older connection is dead.
        const std::map<std::string, peer>::iterator older = peers_.find(proved);
        if (older != peers_.end() && !peer_drop_pending(proved) && is_silent(older->second)) {
            drop_peer(proved, true, "replaced");
        }

        // Both may have dialed: the lower id picks one, the higher waits for its first sealed frame.
        if (product_user_id_ > proved && !has_buffered_frame_work(entry.buffer)) {
            i++;
            continue;
        }
        if (must_wait_for_older(entry)) {
            i++;
            continue;
        }

        // Take everything out of the entry before it is erased, so the peer inherits the bytes that
        // arrived behind the handshake and any reply the socket would not take yet.
        socket connection = std::move(entry.connection);
        std::unique_ptr<peer_channel> channel = std::move(entry.channel);
        const endpoint remote = entry.remote;
        const std::vector<u8> leftover = entry.buffer;
        const std::vector<u8> unsent = entry.outbox;
        handshaking_.erase(handshaking_.begin() + i);
        net_reason("handshake", proved, "complete", true);
        adopt_peer(proved, std::move(connection), std::move(channel), remote, leftover, unsent);
    }
}

bool message_router::must_wait_for_older(handshaking_peer& entry) const {
    const std::map<std::string, peer>::const_iterator older = peers_.find(entry.proved_id);
    const bool leaving = pending_peer_drops_.find(entry.proved_id) != pending_peer_drops_.end();
    // The lower id refuses a second connection beside a live one; adopt_peer does that.
    if (!leaving && (older == peers_.end() || product_user_id_ < entry.proved_id)) {
        return false;
    }
    if (entry.waiting_since == std::chrono::steady_clock::time_point()) {
        entry.waiting_since = std::chrono::steady_clock::now();
    }
    // The lower id chose this one, so the older falls silent, unless another game uses the same key.
    return leaving || older->second.last_seen <= entry.waiting_since;
}

bool message_router::is_connecting_to(const std::string& id) const {
    if (id.empty()) {
        return false;
    }
    for (std::size_t i = 0; i < dialing_.size(); i++) {
        if (dialing_[i].expected_id == id) {
            return true;
        }
    }
    for (std::size_t i = 0; i < handshaking_.size(); i++) {
        if (handshaking_[i].expected_id == id || handshaking_[i].proved_id == id) {
            return true;
        }
    }
    return false;
}

void message_router::expire_handshaking() {
    const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
    std::size_t i = 0;
    while (i < handshaking_.size()) {
        const bool waiting =
            handshaking_[i].waiting_since != std::chrono::steady_clock::time_point();
        if (!waiting && now - handshaking_[i].started_at > config_.handshake_timeout) {
            record_connect_failure(handshaking_[i].expected_id, handshaking_[i].remote,
                                   handshaking_[i].direct, "timeout");
            handshaking_.erase(handshaking_.begin() + i);
            continue;
        }
        i++;
    }
}

} // namespace eosr
