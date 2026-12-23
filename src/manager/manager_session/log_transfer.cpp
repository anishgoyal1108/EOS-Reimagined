#include "manager/manager_session.h"

#include <cstdio>
#include <map>

#include "common/byte_buffer.h"
#include "common/crypto.h"
#include "manager/manager_session/shared.h"
#include "platform/paths.h"

namespace eosr {
namespace manager {

namespace {

// Log transfer bounds (ADR 0003 §4-5). A shared zip is capped so a peer can never make us hold or
// reassemble arbitrary memory; chunks are a fixed small payload; a peer is fed more chunks only once
// its outbox has drained below the backpressure mark, so streaming never blocks or drops a live peer.
const std::size_t max_share_bytes = 64u * 1024u * 1024u;
const std::size_t log_chunk_payload = 32u * 1024u;
const std::size_t send_backpressure_mark = 1u * 1024u * 1024u;
const std::size_t sha256_len = 32;

// The parent directory of a path (everything before the last separator), or empty if it has none.
std::string parent_directory(const std::string& path) {
    const std::size_t slash = path.find_last_of("/\\");
    return (slash == std::string::npos) ? std::string() : path.substr(0, slash);
}

// Reduce a wire-supplied label to a safe single path component: alphanumerics, dash and underscore
// survive; everything else (separators, dots, spaces) becomes '_'. Never empty -- a fully stripped
// value falls back to "peer". This keeps a received-log filename from escaping its directory.
std::string safe_component(const std::string& raw) {
    std::string out;
    for (std::size_t i = 0; i < raw.size() && out.size() < 64; i++) {
        const char c = raw[i];
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '-' || c == '_';
        out.push_back(ok ? c : '_');
    }
    return out.empty() ? std::string("peer") : out;
}

} // namespace

void manager_session::emit_log(session_event_type type, const session_member& member, u32 content_id,
                               u64 size, const std::string& label, const std::string& path) {
    session_event event;
    event.type = type;
    event.member = member;
    event.content_id = content_id;
    event.log_size = size;
    event.log_label = label;
    event.log_path = path;
    events_.push_back(event);
}

std::string manager_session::received_logs_root() const {
    // The configured directory, or "<manager-root>/received-logs" derived from the identity key's
    // directory when none was given -- the same manager root the per-manager key lives under.
    if (!config_.received_logs_dir.empty()) {
        return config_.received_logs_dir;
    }
    const std::string dir = parent_directory(config_.identity_key_path);
    return dir.empty() ? std::string("received-logs") : dir + "/received-logs";
}

void manager_session::share_log(const std::vector<u8>& zip_bytes,
                                const std::string& content_label) {
    // A disabled member offers nothing; an empty or oversized zip is refused rather than started, so
    // a transfer is always bounded and every share is an explicit, consented push.
    if (!running_ || !config_.log_sharing_enabled) {
        return;
    }
    if (zip_bytes.empty() || zip_bytes.size() > max_share_bytes) {
        return;
    }
    share_.active = true;
    share_.content_id = next_content_id_++;
    share_.label = content_label.size() > max_wire_string
                       ? content_label.substr(0, max_wire_string)
                       : content_label;
    share_.bytes = zip_bytes;
    share_.sha = sha256(zip_bytes.data(), zip_bytes.size());

    // Offer it to every currently-authenticated peer. New peers arriving later are not retroactively
    // offered -- a share targets the members present when the owner clicked "Share my log".
    std::map<std::string, peer>::iterator it = peers_.begin();
    for (; it != peers_.end(); ++it) {
        it->second.send = send_state();
        it->second.send.content_id = share_.content_id;
        send_log_offer(it->second);
    }
}

void manager_session::send_log_offer(peer& entry) {
    byte_writer body;
    body.put_u8(static_cast<u8>(session_msg::log_offer));
    body.put_u8(1); // message version
    body.put_u32(share_.content_id);
    body.put_u64(static_cast<u64>(share_.bytes.size()));
    body.put_bytes(share_.sha.data(), share_.sha.size());
    body.put_string(share_.label);
    std::vector<u8> framed;
    if (!seal_frame(*entry.channel, body.data(), framed)) {
        return;
    }
    if (queue_and_flush(entry, framed)) {
        entry.send.offered = true;
    }
}

void manager_session::send_log_decision(peer& entry, bool accept, u32 content_id) {
    byte_writer body;
    body.put_u8(static_cast<u8>(accept ? session_msg::log_accept : session_msg::log_decline));
    body.put_u8(1);
    body.put_u32(content_id);
    std::vector<u8> framed;
    if (!seal_frame(*entry.channel, body.data(), framed)) {
        return;
    }
    queue_and_flush(entry, framed);
}

void manager_session::pump_transfers() {
    if (!share_.active) {
        return;
    }
    std::vector<std::string> dead;
    std::map<std::string, peer>::iterator it = peers_.begin();
    for (; it != peers_.end(); ++it) {
        peer& entry = it->second;
        if (!entry.send.accepted || entry.send.complete ||
            entry.send.content_id != share_.content_id) {
            continue;
        }
        // Stream ordered chunks only while this peer's outbox is below the backpressure mark, so a
        // slow peer throttles us instead of forcing an unbounded queue or a spurious drop.
        bool broken = false;
        while (entry.send.sent < share_.bytes.size() &&
               entry.outbox.size() < send_backpressure_mark) {
            const std::size_t remaining = share_.bytes.size() - entry.send.sent;
            const std::size_t take = remaining < log_chunk_payload ? remaining : log_chunk_payload;
            byte_writer body;
            body.put_u8(static_cast<u8>(session_msg::log_chunk));
            body.put_u8(1);
            body.put_u32(share_.content_id);
            body.put_u64(static_cast<u64>(entry.send.sent));
            body.put_bytes(share_.bytes.data() + entry.send.sent, take);
            std::vector<u8> framed;
            if (!seal_frame(*entry.channel, body.data(), framed) ||
                !queue_and_flush(entry, framed)) {
                broken = true;
                break;
            }
            entry.send.sent += take;
        }
        if (broken) {
            dead.push_back(it->first);
            continue;
        }
        if (entry.send.sent == share_.bytes.size()) {
            byte_writer body;
            body.put_u8(static_cast<u8>(session_msg::log_complete));
            body.put_u8(1);
            body.put_u32(share_.content_id);
            body.put_bytes(share_.sha.data(), share_.sha.size());
            std::vector<u8> framed;
            if (!seal_frame(*entry.channel, body.data(), framed) ||
                !queue_and_flush(entry, framed)) {
                dead.push_back(it->first);
                continue;
            }
            entry.send.complete = true;
            emit_log(session_event_type::log_send_complete, entry.member, share_.content_id,
                     static_cast<u64>(share_.bytes.size()), share_.label, std::string());
        }
    }
    for (std::size_t i = 0; i < dead.size(); i++) {
        drop_peer(dead[i], true);
    }
}

void manager_session::on_log_offer(peer& entry, byte_reader& reader) {
    u8 version = 0;
    u32 content_id = 0;
    u64 total = 0;
    std::vector<u8> sha;
    std::string label;
    if (!reader.get_u8(version) || !reader.get_u32(content_id) || !reader.get_u64(total) ||
        !reader.get_bytes(sha) || !reader.get_string(label)) {
        return;
    }
    if (sha.size() != sha256_len || label.size() > max_wire_string) {
        return;
    }
    // A disabled member accepts nothing; an empty/oversized offer, or one colliding with a receive
    // already in flight, is declined rather than started.
    if (!config_.log_sharing_enabled || total == 0 || total > max_share_bytes ||
        (entry.recv.active && entry.recv.content_id != content_id)) {
        send_log_decision(entry, false, content_id);
        return;
    }
    entry.recv = recv_state();
    entry.recv.active = true;
    entry.recv.content_id = content_id;
    entry.recv.label = label;
    entry.recv.total = static_cast<std::size_t>(total);
    entry.recv.sha = sha;
    emit_log(session_event_type::log_offer_received, entry.member, content_id, total, label,
             std::string());
    send_log_decision(entry, true, content_id);
}

void manager_session::on_log_decision(peer& entry, bool accept, byte_reader& reader) {
    u8 version = 0;
    u32 content_id = 0;
    if (!reader.get_u8(version) || !reader.get_u32(content_id)) {
        return;
    }
    if (!share_.active || content_id != share_.content_id ||
        entry.send.content_id != share_.content_id) {
        return; // a decision about a share we are not running
    }
    if (accept) {
        entry.send.accepted = true; // streaming begins on the next pump_transfers
    } else {
        entry.send.declined = true;
        entry.send.complete = true; // nothing more to send this peer
        emit_log(session_event_type::log_declined, entry.member, content_id, 0, share_.label,
                 std::string());
    }
}

void manager_session::on_log_chunk(peer& entry, byte_reader& reader) {
    u8 version = 0;
    u32 content_id = 0;
    u64 offset = 0;
    std::vector<u8> chunk;
    if (!reader.get_u8(version) || !reader.get_u32(content_id) || !reader.get_u64(offset) ||
        !reader.get_bytes(chunk)) {
        return;
    }
    if (!entry.recv.active || content_id != entry.recv.content_id) {
        return;
    }
    // Ordered, bounded, non-overflowing. A chunk out of sequence, larger than the payload cap, or
    // past the declared total discards the whole partial transfer rather than trusting it.
    if (chunk.size() > log_chunk_payload || offset != entry.recv.bytes.size() ||
        entry.recv.bytes.size() + chunk.size() > entry.recv.total) {
        entry.recv = recv_state();
        return;
    }
    entry.recv.bytes.insert(entry.recv.bytes.end(), chunk.begin(), chunk.end());
}

void manager_session::on_log_complete(const std::string& id, peer& entry, byte_reader& reader) {
    u8 version = 0;
    u32 content_id = 0;
    std::vector<u8> sha;
    if (!reader.get_u8(version) || !reader.get_u32(content_id) || !reader.get_bytes(sha)) {
        return;
    }
    if (!entry.recv.active || content_id != entry.recv.content_id) {
        return;
    }
    const recv_state finished = entry.recv;
    entry.recv = recv_state(); // the transfer is consumed whatever the outcome

    // End-to-end verification: the reassembled size must match the declared total, the final sha must
    // match the offer's sha, and a fresh hash of the bytes must match both. Any mismatch discards the
    // bytes and writes nothing.
    if (sha.size() != sha256_len || finished.bytes.size() != finished.total ||
        sha != finished.sha) {
        return;
    }
    const std::vector<u8> actual = sha256(finished.bytes.data(), finished.bytes.size());
    if (actual != finished.sha) {
        return;
    }

    // Save under <received-dir>/<session>/<peer-alias>-<content-id>.zip through the same private-file
    // helpers Stage 2 used for the identity key -- never a raw OS path. Every component is sanitized
    // so a wire-supplied label cannot escape the directory.
    const std::string dir = received_logs_root() + "/" + safe_component(config_.session_token);
    const std::string alias =
        safe_component((entry.member.hello_seen && !entry.member.display_name.empty())
                           ? entry.member.display_name
                           : id);
    char idbuf[16];
    std::snprintf(idbuf, sizeof(idbuf), "%lu", static_cast<unsigned long>(content_id));
    const std::string path = dir + "/" + alias + "-" + idbuf + ".zip";
    if (!platform::make_directories(dir)) {
        return;
    }
    const std::string blob(reinterpret_cast<const char*>(finished.bytes.data()),
                           finished.bytes.size());
    if (!platform::write_private_file(path, blob)) {
        return;
    }
    emit_log(session_event_type::log_received, entry.member, content_id,
             static_cast<u64>(finished.total), finished.label, path);
}

} // namespace manager
} // namespace eosr
