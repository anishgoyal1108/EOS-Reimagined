#include "net/message_router.h"

#include <utility>

#include "common/crypto.h"
#include "core/runtime.h"
#include "core/trace_event.h"
#include "core/tracer.h"
#include "net/message_router/shared.h"
#include "net/message_router/trace.h"

namespace eosr {

using namespace platform;

namespace {

const std::size_t max_direct_peers = 16; // as many as peer_seeds takes

} // namespace

bool peer_id_is_valid(const std::string& id) {
    if (id.empty() || id.size() > max_peer_id_length) {
        return false;
    }
    for (std::size_t i = 0; i < id.size(); ++i) {
        const unsigned char value = static_cast<unsigned char>(id[i]);
        if (value < 0x21 || value > 0x7e) {
            return false;
        }
    }
    return true;
}

std::vector<std::string> message_router::peer_ids() const {
    std::vector<std::string> out;
    std::map<std::string, peer>::const_iterator it = peers_.begin();
    for (; it != peers_.end(); ++it) {
        out.push_back(it->first);
    }
    return out;
}

std::string message_router::peer_epic_id(const std::string& peer_id) const {
    std::map<std::string, peer>::const_iterator it = peers_.find(peer_id);
    return (it != peers_.end()) ? it->second.epic_id : std::string();
}

std::size_t message_router::peer_capacity() {
    return max_live_peers;
}

void message_router::disconnect_peer_for_backpressure(const std::string& peer_id) {
    drop_peer(peer_id, true, "lobby_publication_backpressure");
}

peer_change message_router::add_direct_peer(const endpoint& address) {
    if (!running_) {
        return peer_change::not_running;
    }
    if (find_direct_peer(address) != 0) {
        return peer_change::already_listed;
    }
    if (direct_peers_.size() >= max_direct_peers) {
        return peer_change::list_full;
    }
    direct_peer target;
    target.address = address;
    target.readmits = true;
    direct_peers_.push_back(target);
    return peer_change::done;
}

peer_change message_router::remove_direct_peer(const endpoint& address) {
    const direct_peer* target = find_direct_peer(address);
    if (target == 0) {
        return running_ ? peer_change::unknown_peer : peer_change::not_running;
    }
    const std::string id = target->proved_id;
    direct_peers_.erase(direct_peers_.begin() + (target - &direct_peers_[0]));
    stop_dialing_directly(address);
    remove_peer(id);
    return peer_change::done;
}

peer_change message_router::remove_peer(const std::string& id) {
    if (!running_) {
        return peer_change::not_running;
    }
    if (id.empty() || id == product_user_id_) {
        return peer_change::unknown_peer;
    }
    bool known = peers_.find(id) != peers_.end() || is_connecting_to(id);
    for (std::size_t i = direct_peers_.size(); i-- > 0;) {
        if (direct_peers_[i].proved_id == id) {
            known = true;
            stop_dialing_directly(direct_peers_[i].address);
            direct_peers_.erase(direct_peers_.begin() + i);
        }
    }
    if (!known) {
        return peer_change::unknown_peer;
    }
    removed_peers_.insert(id);
    for (std::size_t i = dialing_.size(); i-- > 0;) {
        if (dialing_[i].expected_id == id) {
            dialing_.erase(dialing_.begin() + i);
        }
    }
    for (std::size_t i = handshaking_.size(); i-- > 0;) {
        if (handshaking_[i].expected_id == id || handshaking_[i].proved_id == id) {
            handshaking_.erase(handshaking_.begin() + i);
        }
    }
    drop_peer(id, true, "removed");
    return peer_change::done;
}

peer_change message_router::readmit_peer(const std::string& id) {
    if (!running_) {
        return peer_change::not_running;
    }
    return removed_peers_.erase(id) != 0 ? peer_change::done : peer_change::unknown_peer;
}

std::vector<message_router::dialed_address> message_router::dialed_addresses() const {
    std::vector<dialed_address> out;
    for (std::size_t i = 0; i < direct_peers_.size(); i++) {
        const direct_peer& target = direct_peers_[i];
        const bool connected = peers_.find(target.proved_id) != peers_.end();
        const dialed_address entry = {target.address, connected ? target.proved_id : std::string(),
                                      target.readmits, target.own_address};
        out.push_back(entry);
    }
    return out;
}

bool message_router::adopt_peer(const std::string& id, socket connection,
                                std::unique_ptr<peer_channel> channel, const endpoint& remote,
                                const std::vector<u8>& leftover, const std::vector<u8>& unsent) {
    if (!peer_id_is_valid(id) || id == product_user_id_ || !channel) {
        net_reason("handshake", id, "invalid_identity", !id.empty(), true);
        return false;
    }
    if (peers_.find(id) != peers_.end() || pending_peer_drops_.find(id) != pending_peer_drops_.end()) {
        // Connected and heard from, or its peer_disconnected has not reached every listener yet.
        net_reason("handshake", id, "duplicate_peer", true, true);
        return false;
    }
    if (peers_.size() >= max_live_peers || unsent.size() > max_outbox_bytes) {
        net_reason("handshake", id, "capacity", true, true);
        return false;
    }
    peer& entry = peers_[id];
    entry.connection = std::move(connection);
    entry.channel = std::move(channel);
    // From the same key as the product user id, so no interface has to take the peer's word for it.
    entry.epic_id = derive_epic_account_id(entry.channel->remote_static());
    entry.buffer = leftover;
    entry.outbox = unsent;
    // The port follows in the peer's first sealed advertisement.
    entry.datagram_addr = endpoint(remote.ip, 0);
    entry.last_seen = std::chrono::steady_clock::now();

    if (global_tracer().enabled()) {
        // The first moment at which the fingerprint is that of a proved key.
        std::vector<trace_field> fields;
        fields.push_back(peer_field(id));
        fields.push_back(peer_fp_field(id));
        net_record("adopt", fields);
    }

    // Before the interfaces hear of the peer, because a listener may send at once.
    const queue_result announced = announce_to(id);
    if (announced != queue_ok) {
        peers_.erase(id);
        net_reason("handshake", id,
                   announced == queue_rejected ? "output_capacity" : "announce_failed",
                   true, true);
        return false;
    }
    dispatch_peer_event(message_type::peer_connected, id);
    return true;
}

bool message_router::is_silent(peer& entry) const {
    return std::chrono::steady_clock::now() - entry.last_seen > config_.replace_after &&
           entry.connection.bytes_available() == 0;
}

void message_router::drop_peer(const std::string& id, bool notify, const char* reason) {
    std::map<std::string, peer>::iterator it = peers_.find(id);
    if (it == peers_.end()) {
        return;
    }

    // No more sends, but one last read: a failed write does not mean that nothing has arrived.
    pending_peer_drop& pending = pending_peer_drops_[id];
    pending.notify = pending.notify || notify;
    if (pending.reason.empty()) {
        pending.reason = reason;
    }
    pending.retired = false;
    it->second.outbox.clear();
}

bool message_router::peer_drop_pending(const std::string& id) const {
    std::map<std::string, pending_peer_drop>::const_iterator it =
        pending_peer_drops_.find(id);
    return it != pending_peer_drops_.end() && !it->second.retired;
}

void message_router::retire_peer(const std::string& id, bool notify, const char* reason) {
    std::map<std::string, peer>::iterator peer_it = peers_.find(id);
    if (peer_it == peers_.end()) {
        return;
    }

    std::string final_reason = reason;
    std::map<std::string, pending_peer_drop>::iterator pending_it =
        pending_peer_drops_.find(id);
    if (pending_it != pending_peer_drops_.end()) {
        notify = notify || pending_it->second.notify;
        if (!pending_it->second.reason.empty()) {
            final_reason = pending_it->second.reason;
        }
    }
    peers_.erase(peer_it);

    if (global_tracer().enabled()) {
        std::vector<trace_field> fields;
        fields.push_back(peer_field(id));
        fields.push_back(peer_fp_field(id));
        fields.push_back(make_field(field_id::reason, tv_enum(final_reason)));
        net_record("drop", fields, final_reason != "local_shutdown");
    }

    if (!notify) {
        pending_peer_drops_.erase(id);
        return;
    }

    pending_peer_drop& pending = pending_peer_drops_[id];
    pending.notify = true;
    pending.retired = true;
    pending.reason = final_reason;
    std::map<std::string, std::size_t>::const_iterator cached =
        cached_peer_messages_.find(id);
    if (cached == cached_peer_messages_.end() || cached->second == 0) {
        // Kept through every disconnect listener, or a nested tick could announce the peer again too early.
        const u64 notification_epoch = run_epoch_;
        dispatch_peer_event(message_type::peer_disconnected, id);
        if (run_epoch_ == notification_epoch) {
            pending_peer_drops_.erase(id);
        }
    }
}

void message_router::finish_cached_peer_message(const std::string& id) {
    std::map<std::string, std::size_t>::iterator cached = cached_peer_messages_.find(id);
    if (cached == cached_peer_messages_.end()) {
        return; // stop() may have cleared the batch from inside the callback
    }
    if (cached->second > 1) {
        --cached->second;
        return;
    }
    cached_peer_messages_.erase(cached);

    std::map<std::string, pending_peer_drop>::iterator pending =
        pending_peer_drops_.find(id);
    if (pending == pending_peer_drops_.end() || !pending->second.retired ||
        !pending->second.notify) {
        return;
    }
    const u64 notification_epoch = run_epoch_;
    dispatch_peer_event(message_type::peer_disconnected, id);
    if (run_epoch_ == notification_epoch) {
        pending_peer_drops_.erase(id);
    }
}

void message_router::expire_peers() {
    const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
    std::vector<std::string> dead;
    std::map<std::string, peer>::iterator it = peers_.begin();
    for (; it != peers_.end(); ++it) {
        if (now - it->second.last_seen > config_.peer_timeout) {
            dead.push_back(it->first);
        }
    }
    for (std::size_t i = 0; i < dead.size(); i++) {
        drop_peer(dead[i], true, "timeout");
    }
}

} // namespace eosr
