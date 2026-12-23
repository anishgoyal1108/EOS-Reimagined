#include "net/message_router.h"

#include <algorithm>

#include "common/byte_buffer.h"
#include "common/crypto.h"
#include "net/message_router/shared.h"
#include "net/wire.h"

namespace eosr {

using namespace platform;

std::size_t message_router::pending_output_bytes() const {
    std::size_t total = self_outbox_.size();
    std::map<std::string, peer>::const_iterator it = peers_.begin();
    for (; it != peers_.end(); ++it) {
        total += it->second.outbox.size();
    }
    for (std::size_t i = 0; i < handshaking_.size(); ++i) {
        total += handshaking_[i].outbox.size();
    }
    return total;
}

std::size_t message_router::aggregate_output_capacity() {
    return max_aggregate_outbox_bytes;
}

bool message_router::flush_outbox(socket& connection, std::vector<u8>& outbox) {
    std::size_t sent = 0;
    std::size_t calls = 0;
    while (!outbox.empty() && sent < max_output_bytes_per_flush &&
           calls < max_output_sends_per_flush) {
        const std::size_t offered =
            std::min(outbox.size(), max_output_bytes_per_flush - sent);
        const int count = connection.send(outbox.data(), offered);
        ++calls;
        if (count > 0) {
            outbox.erase(outbox.begin(), outbox.begin() + count);
            sent += static_cast<std::size_t>(count);
            continue;
        }
        // The kernel buffer is full. That is the peer reading slower than we are writing, not a
        // broken connection, so we keep what is left and try again as the socket drains.
        if (count < 0 && connection.last_error() == sock_error::would_block) {
            return true;
        }
        return false;
    }
    return true;
}

bool message_router::can_queue_output(std::size_t current, std::size_t added,
                                      std::size_t per_connection_limit) const {
    if (added > per_connection_limit || current > per_connection_limit - added ||
        added > max_aggregate_outbox_bytes) {
        return false;
    }
    const std::size_t total = pending_output_bytes();
    return total <= max_aggregate_outbox_bytes - added;
}

message_router::queue_result message_router::queue_and_flush(
    peer& entry, const std::vector<u8>& framed) {
    if (!can_queue_output(entry.outbox.size(), framed.size(), max_outbox_bytes)) {
        return queue_rejected;
    }
    entry.outbox.insert(entry.outbox.end(), framed.begin(), framed.end());
    return flush_outbox(entry.connection, entry.outbox) ? queue_ok : queue_socket_failed;
}

bool message_router::seal_frame(peer_channel& channel, const std::vector<u8>& plain,
                                std::vector<u8>& framed) const {
    const std::size_t sealed_len = plain.size() + aead_tag_len;
    if (sealed_len > max_message_size) {
        return false;
    }
    u8 prefix[frame_prefix_len];
    write_be32(prefix, static_cast<u32>(sealed_len));
    // The length rides along as associated data, so a frame cannot be re-cut to a different length
    // without failing its tag.
    std::vector<u8> sealed;
    if (!channel.seal(plain, prefix, sizeof(prefix), sealed)) {
        return false;
    }
    framed.clear();
    framed.reserve(sizeof(prefix) + sealed.size());
    framed.insert(framed.end(), prefix, prefix + sizeof(prefix));
    framed.insert(framed.end(), sealed.begin(), sealed.end());
    return true;
}

bool message_router::send(const net_envelope& msg) {
    if (!running_ && !test_outbound_transport_) {
        return false;
    }
    byte_writer writer;
    serialize(writer, msg);
    const std::vector<u8>& plain = writer.data();
    if (plain.size() > static_cast<std::size_t>(max_message_size) - aead_tag_len) {
        return false;
    }
    if (test_outbound_transport_) {
        return test_outbound_transport_(msg, plain);
    }
    const std::size_t framed_size = frame_prefix_len + plain.size() + aead_tag_len;

    if (!msg.dest_id.empty()) {
        std::map<std::string, peer>::iterator it = peers_.find(msg.dest_id);
        if (it == peers_.end() || peer_drop_pending(msg.dest_id)) {
            return false;
        }
        // Capacity is checked before sealing. Sealing advances the authenticated stream counter;
        // rejecting those bytes afterwards would leave the peer waiting for a nonce we skipped.
        if (!can_queue_output(it->second.outbox.size(), framed_size, max_outbox_bytes)) {
            return false;
        }
        std::vector<u8> framed;
        if (!seal_frame(*it->second.channel, plain, framed)) {
            drop_peer(msg.dest_id, true, "seal_failed");
            return false;
        }
        const queue_result queued = queue_and_flush(it->second, framed);
        if (queued == queue_socket_failed) {
            drop_peer(msg.dest_id, true, "send_failed");
            return false;
        }
        return queued == queue_ok;
    }

    // A broadcast reaches every peer in the mesh, but each gets its own sealed copy: they hold
    // different keys and their own counters, so one set of bytes could not open at two of them. We
    // admit capacity for the entire fan-out before sealing any copy. A capacity rejection therefore
    // cannot advance only some channels or leave an authoritative state broadcast half-delivered.
    // We collect genuinely dead peers and drop them after the loop so traversal is not invalidated.
    std::size_t recipients = 0;
    std::map<std::string, peer>::const_iterator active = peers_.begin();
    for (; active != peers_.end(); ++active) {
        if (!peer_drop_pending(active->first)) {
            ++recipients;
        }
    }
    const std::size_t retained = pending_output_bytes();
    if (recipients != 0 &&
        (retained > max_aggregate_outbox_bytes || framed_size > max_aggregate_outbox_bytes ||
         recipients > (max_aggregate_outbox_bytes - retained) / framed_size)) {
        return false;
    }
    std::map<std::string, peer>::const_iterator capacity = peers_.begin();
    for (; capacity != peers_.end(); ++capacity) {
        if (peer_drop_pending(capacity->first)) {
            continue;
        }
        if (framed_size > max_outbox_bytes ||
            capacity->second.outbox.size() > max_outbox_bytes - framed_size) {
            return false;
        }
    }

    std::vector<std::string> dead;
    std::vector<const char*> dead_reasons;
    bool accepted_by_all = true;
    std::map<std::string, peer>::iterator it = peers_.begin();
    for (; it != peers_.end(); ++it) {
        if (peer_drop_pending(it->first)) {
            continue;
        }
        if (!can_queue_output(it->second.outbox.size(), framed_size, max_outbox_bytes)) {
            accepted_by_all = false;
            continue;
        }
        std::vector<u8> framed;
        if (!seal_frame(*it->second.channel, plain, framed)) {
            dead.push_back(it->first);
            dead_reasons.push_back("seal_failed");
            accepted_by_all = false;
            continue;
        }
        const queue_result queued = queue_and_flush(it->second, framed);
        if (queued == queue_socket_failed) {
            dead.push_back(it->first);
            dead_reasons.push_back("send_failed");
            accepted_by_all = false;
        } else if (queued == queue_rejected) {
            accepted_by_all = false;
        }
    }
    for (std::size_t i = 0; i < dead.size(); i++) {
        drop_peer(dead[i], true, dead_reasons[i]);
    }
    return accepted_by_all;
}

bool message_router::send_to_self(const net_envelope& msg) {
    // The self-pipe is our own loopback, not a peer: there is nobody to authenticate to and nothing
    // to hide from, so it stays in the clear and simply reuses the dispatch path.
    if (!running_ || is_wire_transport_control(msg.type_tag)) {
        return false;
    }
    net_envelope outgoing = msg;
    outgoing.source_id = product_user_id_;
    outgoing.game_id = game_id_;
    if (!outgoing.dest_id.empty() && outgoing.dest_id != product_user_id_) {
        return false;
    }
    byte_writer writer;
    serialize(writer, outgoing);
    if (writer.data().size() > max_message_size) {
        return false;
    }
    const std::vector<u8> framed = frame_message(writer.data());
    if (!can_queue_output(self_outbox_.size(), framed.size(), max_self_outbox_bytes)) {
        return false;
    }
    self_outbox_.insert(self_outbox_.end(), framed.begin(), framed.end());
    return true;
}

bool message_router::flush_self_outbox() {
    return flush_outbox(self_send_, self_outbox_);
}

message_router::queue_result message_router::announce_to(const std::string& id) {
    std::map<std::string, peer>::iterator entry = peers_.find(id);
    if (entry == peers_.end() || !entry->second.channel) {
        return queue_socket_failed;
    }
    net_envelope hello = self_advertisement();
    hello.dest_id = id;
    byte_writer writer;
    serialize(writer, hello);
    if (writer.data().size() > static_cast<std::size_t>(max_message_size) - aead_tag_len) {
        return queue_rejected;
    }
    const std::size_t framed_size = frame_prefix_len + writer.data().size() + aead_tag_len;
    if (!can_queue_output(entry->second.outbox.size(), framed_size, max_outbox_bytes)) {
        return queue_rejected;
    }
    std::vector<u8> framed;
    if (!seal_frame(*entry->second.channel, writer.data(), framed)) {
        return queue_socket_failed;
    }
    return queue_and_flush(entry->second, framed);
}

// Broadcast, this is in the clear, and it is a hint about where to look and nothing more.
std::vector<u8> message_router::discovery_datagram() const {
    byte_writer writer;
    serialize(writer, self_advertisement());
    std::vector<u8> datagram(1, datagram_discovery);
    datagram.insert(datagram.end(), writer.data().begin(), writer.data().end());
    return datagram;
}

} // namespace eosr
