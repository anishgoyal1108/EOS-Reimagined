#include "net/message_router.h"

#include <algorithm>

#include "common/byte_buffer.h"
#include "common/log.h"
#include "net/message_router/shared.h"
#include "net/wire.h"

namespace eosr {

using namespace platform;

bool is_wire_transport_control(u16 type_tag) {
    return type_tag == static_cast<u16>(message_type::net_advertise) ||
           type_tag == static_cast<u16>(message_type::peer_connected) ||
           type_tag == static_cast<u16>(message_type::peer_disconnected);
}

void write_be32(u8 out[4], u32 value) {
    out[0] = static_cast<u8>((value >> 24) & 0xff);
    out[1] = static_cast<u8>((value >> 16) & 0xff);
    out[2] = static_cast<u8>((value >> 8) & 0xff);
    out[3] = static_cast<u8>(value & 0xff);
}

u32 read_be32(const u8* data) {
    return (static_cast<u32>(data[0]) << 24) | (static_cast<u32>(data[1]) << 16) |
           (static_cast<u32>(data[2]) << 8) | static_cast<u32>(data[3]);
}

std::size_t message_router::stream_frame_capacity_per_tick() {
    return max_stream_frames_per_tick;
}

bool message_router::accept_inbound(const net_envelope& msg) const {
    // The Noise transcript has already bound this connection to our title. Preserve the existing
    // empty-game envelope form for interface/test compatibility, but reject any explicit mismatch;
    // a frame addressed to a peer other than us is likewise not ours to deliver.
    if (!msg.game_id.empty() && msg.game_id != game_id_) {
        return false;
    }
    if (!msg.dest_id.empty() && msg.dest_id != product_user_id_) {
        return false;
    }
    return true;
}

void message_router::receive_from_peers(const std::vector<std::string>& ids,
                                        std::vector<net_envelope>& messages,
                                        std::vector<std::string>& dead,
                                        std::vector<std::string>& drop_reasons) {
    for (std::size_t i = 0; i < ids.size(); i++) {
        std::map<std::string, peer>::iterator it = peers_.find(ids[i]);
        if (it == peers_.end()) {
            continue;
        }
        peer& entry = it->second;
        bool terminal = peer_drop_pending(ids[i]);
        std::string terminal_reason;
        if (terminal) {
            terminal_reason = pending_peer_drops_[ids[i]].reason;
        }
        stream_health health = stream_closed;
        bool arrived = false;
        if (!terminal || !pending_peer_drops_.find(ids[i])->second.receive_done) {
            const std::size_t held = entry.buffer.size();
            health = read_stream(entry.connection, entry.buffer);
            arrived = entry.buffer.size() > held;
            if (terminal) {
                pending_peer_drops_[ids[i]].receive_done = true;
            }
        }

        bool broken = false;
        std::size_t frames = 0;
        while (frames < max_stream_frames_per_tick) {
            std::vector<u8> sealed;
            const frame_state state = take_frame(entry.buffer, sealed);
            if (state == frame_refused) {
                broken = true;
                terminal_reason = "frame_too_large";
                break;
            }
            if (state == frame_none) {
                break;
            }
            ++frames;
            u8 prefix[frame_prefix_len];
            write_be32(prefix, static_cast<u32>(sealed.size()));
            std::vector<u8> plain;
            if (!entry.channel->unseal(sealed.data(), sealed.size(), prefix, sizeof(prefix),
                                       plain)) {
                // The tag did not verify. That is a forged, tampered, replayed, or reordered frame,
                // and there is no way to resynchronize a counter -- the connection ends here.
                log_warn("net: a frame from a peer failed to authenticate; dropping the connection");
                broken = true;
                terminal_reason = "authentication_failed";
                break;
            }
            byte_reader reader(plain.data(), plain.size());
            net_envelope msg;
            if (!deserialize(reader, msg) || reader.remaining() != 0) {
                broken = true;
                terminal_reason = "malformed_envelope";
                break;
            }
            // The key that opened this frame is who it is from -- not the source_id the sender
            // wrote. Every ownership check downstream rests on that, so a peer cannot speak as
            // another even if it says it is.
            msg.source_id = ids[i];
            if (msg.type_tag == static_cast<u16>(message_type::net_advertise)) {
                // Sealed, this is the peer telling us where to aim its datagrams. It is also the
                // keepalive, and it is not for the interfaces.
                if (accept_inbound(msg) && learn_datagram_port(ids[i], msg)) {
                    entry.last_seen = std::chrono::steady_clock::now();
                }
                continue;
            }
            // Connection lifecycle tags are synthesized only after a successful authenticated
            // adoption/drop. A peer cannot manufacture either transition on the wire.
            if (msg.type_tag == static_cast<u16>(message_type::peer_connected) ||
                msg.type_tag == static_cast<u16>(message_type::peer_disconnected)) {
                continue;
            }
            if (accept_inbound(msg)) {
                entry.last_seen = std::chrono::steady_clock::now();
                messages.push_back(msg);
            }
        }

        // A large frame takes many ticks to arrive, and its sender is not silent meanwhile.
        if (arrived && frames == 0) {
            entry.last_seen = std::chrono::steady_clock::now();
        }

        if (broken) {
            terminal = true;
            std::map<std::string, pending_peer_drop>::iterator pending =
                pending_peer_drops_.find(ids[i]);
            if (pending != pending_peer_drops_.end()) {
                pending->second.reason = terminal_reason;
            }
        } else if (!terminal && health == stream_closed) {
            terminal = true;
            terminal_reason = "stream_closed";
        } else if (!terminal && !flush_outbox(entry.connection, entry.outbox)) {
            terminal = true;
            terminal_reason = "send_failed";
        }

        if (!terminal) {
            continue;
        }
        if (!broken && has_buffered_frame_work(entry.buffer)) {
            // The per-tick frame budget was exhausted before already-buffered input. Keep the peer
            // quarantined and drain another bounded batch next tick rather than discarding valid
            // frames that arrived before EOF or the outbound failure.
            drop_peer(ids[i], true, terminal_reason.c_str());
            pending_peer_drops_[ids[i]].receive_done = true;
        } else {
            dead.push_back(ids[i]);
            drop_reasons.push_back(terminal_reason);
        }
    }
}

bool message_router::retire_dead_peers(const std::vector<std::string>& dead,
                                       const std::vector<std::string>& drop_reasons, u64 drain_epoch) {
    for (std::size_t i = 0; i < dead.size(); i++) {
        try {
            retire_peer(dead[i], true, drop_reasons[i].c_str());
        } catch (...) {
            if (run_epoch_ == drain_epoch) {
                stop();
            }
            throw;
        }
        if (!running_ || run_epoch_ != drain_epoch) {
            return false;
        }
    }
    return true;
}

bool message_router::dispatch_cached_messages(const std::vector<net_envelope>& messages,
                                              u64 drain_epoch) {
    for (std::size_t i = 0; i < messages.size(); i++) {
        try {
            dispatch(messages[i]);
            if (run_epoch_ != drain_epoch) {
                return false;
            }
            finish_cached_peer_message(messages[i].source_id);
        } catch (...) {
            if (run_epoch_ == drain_epoch) {
                stop();
            }
            throw;
        }
        if (!running_ || run_epoch_ != drain_epoch) {
            return false;
        }
    }
    return true;
}

void message_router::drain_self_pipe(std::vector<net_envelope>& messages, u64 drain_epoch) {
    // The self-pipe is our own trusted loopback; its frames stay in the clear, but still obey the
    // same framing/parser and per-tick work limits as a remote stream.
    const stream_health self_health = read_stream(self_recv_, self_buffer_);
    std::size_t self_frames = 0;
    while (self_frames < max_stream_frames_per_tick) {
        std::vector<u8> body;
        const frame_state state = take_frame(self_buffer_, body);
        if (state == frame_none) {
            break;
        }
        if (state == frame_refused) {
            stop();
            return;
        }
        ++self_frames;
        byte_reader reader(body.data(), body.size());
        net_envelope msg;
        if (!deserialize(reader, msg) || reader.remaining() != 0) {
            stop();
            return;
        }
        if (msg.source_id == product_user_id_ && msg.game_id == game_id_ &&
            (msg.dest_id.empty() || msg.dest_id == product_user_id_) &&
            !is_wire_transport_control(msg.type_tag)) {
            messages.push_back(msg);
        }
    }
    if (self_health == stream_closed) {
        stop();
        return;
    }

    for (std::size_t i = 0; i < messages.size(); i++) {
        try {
            dispatch(messages[i]);
        } catch (...) {
            if (run_epoch_ == drain_epoch) {
                stop();
            }
            throw;
        }
        if (!running_ || run_epoch_ != drain_epoch) {
            return;
        }
    }
}

void message_router::drain_peers(const std::vector<std::string>& ids) {
    if (draining_peers_) {
        return;
    }
    struct drain_scope {
        explicit drain_scope(bool& value) : flag(value) { flag = true; }
        ~drain_scope() { flag = false; }
        bool& flag;
    } scope(draining_peers_);
    const u64 drain_epoch = run_epoch_;

    // Drain each peer in turn, and push out anything a full send buffer made us hold back. Complete
    // the socket traversal before invoking listeners so a callback cannot invalidate the peer table
    // underneath us. Cache a count for every source before retiring any transport; a disconnect is
    // then deferred until that source's count reaches zero. This preserves ordering even when a
    // callback for peer A drops peer B or reenters cb_run_frame while B still has cached messages.
    std::vector<net_envelope> messages;
    std::vector<std::string> dead;
    std::vector<std::string> drop_reasons;
    receive_from_peers(ids, messages, dead, drop_reasons);

    // Publish every source count before any retirement can emit a lifecycle callback. A listener
    // handling an unrelated disconnect can therefore drop another source without overtaking that
    // source's accepted envelopes later in this vector.
    for (std::size_t i = 0; i < messages.size(); i++) {
        ++cached_peer_messages_[messages[i].source_id];
    }
    if (!retire_dead_peers(dead, drop_reasons, drain_epoch)) {
        return;
    }

    if (!dispatch_cached_messages(messages, drain_epoch)) {
        return;
    }
    messages.clear();

    drain_self_pipe(messages, drain_epoch);
}

message_router::frame_state message_router::take_frame(std::vector<u8>& buffer,
                                                       std::vector<u8>& body) const {
    // Refuse a connection that declares an absurd frame length rather than buffering it.
    if (buffer.size() >= frame_prefix_len) {
        const u32 declared = (static_cast<u32>(buffer[0]) << 24) |
                             (static_cast<u32>(buffer[1]) << 16) |
                             (static_cast<u32>(buffer[2]) << 8) |
                             static_cast<u32>(buffer[3]);
        if (declared > max_message_size) {
            buffer.clear();
            return frame_refused;
        }
    }
    std::size_t consumed = 0;
    if (!try_deframe(buffer.data(), buffer.size(), body, consumed)) {
        return frame_none;
    }
    buffer.erase(buffer.begin(), buffer.begin() + consumed);
    return frame_ready;
}

bool message_router::has_buffered_frame_work(const std::vector<u8>& buffer) const {
    if (buffer.size() < frame_prefix_len) {
        return false;
    }
    const u32 declared = read_be32(buffer.data());
    if (declared > max_message_size) {
        return true; // the next bounded pass rejects the declaration without buffering its body
    }
    return buffer.size() >= frame_prefix_len + static_cast<std::size_t>(declared);
}

message_router::stream_health message_router::read_stream(socket& sock, std::vector<u8>& buffer) {
    const std::size_t max_buffer_bytes = static_cast<std::size_t>(max_message_size) +
                                         frame_prefix_len;
    if (buffer.size() > max_buffer_bytes) {
        return stream_closed;
    }
    u8 temp[stream_chunk];
    std::size_t received = 0;
    std::size_t calls = 0;
    while (received < max_stream_bytes_per_tick && calls < max_stream_reads_per_tick) {
        if (buffer.size() == max_buffer_bytes) {
            return stream_alive; // necessarily one complete maximum-sized frame
        }
        const std::size_t buffer_room = max_buffer_bytes - buffer.size();
        const std::size_t tick_room = max_stream_bytes_per_tick - received;
        const std::size_t request = std::min(sizeof(temp), std::min(buffer_room, tick_room));
        const int count = sock.recv(temp, request);
        ++calls;
        if (count > 0) {
            buffer.insert(buffer.end(), temp, temp + count);
            received += static_cast<std::size_t>(count);
            continue;
        }
        // Zero is an orderly hangup, and any error other than "nothing to read yet" means the
        // connection is finished. Either way the peer is gone and we should not wait out its
        // advertisement timeout to notice.
        if (count == 0 || sock.last_error() != sock_error::would_block) {
            return stream_closed;
        }
        return stream_alive;
    }
    return stream_alive;
}

} // namespace eosr
