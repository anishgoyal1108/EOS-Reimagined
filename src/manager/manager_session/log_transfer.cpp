#include "manager/manager_session.h"

#include <map>

#include "common/byte_buffer.h"
#include "common/crypto.h"
#include "manager/manager_session/shared.h"
#include "platform/paths.h"

namespace eosr {
namespace manager {

namespace {

// No peer can make us hold more than this, and none gets chunks faster than it reads.
const std::size_t max_share_bytes = 64u * 1024u * 1024u;
const std::size_t log_chunk_payload = 32u * 1024u;
const std::size_t send_backpressure_mark = 1u * 1024u * 1024u;
const std::size_t sha256_len = 32;

// The parent directory of a path (everything before the last separator), or empty if it has none.
std::string parent_directory(const std::string& path) {
    const std::size_t slash = path.find_last_of("/\\");
    return (slash == std::string::npos) ? std::string() : path.substr(0, slash);
}

// Letters, digits, dash and underscore stay, so a peer's label cannot leave the directory.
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

// Peers can share a name and count from 1 after a restart, so a name that is taken gets a number.
bool save_new_zip(const std::string& stem, const std::string& blob, std::string& path) {
    for (int copy = 1; copy < 1000; copy++) {
        path = stem + (copy == 1 ? std::string() : "-" + std::to_string(copy)) + ".zip";
        if (platform::create_new_file(path)) {
            return platform::write_private_file(path, blob);
        }
    }
    path = stem + ".zip";
    return false;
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
    if (!config_.received_logs_dir.empty()) {
        return config_.received_logs_dir;
    }
    const std::string dir = parent_directory(config_.identity_key_path);
    return dir.empty() ? std::string("received-logs") : dir + "/received-logs";
}

bool manager_session::share_log(const std::vector<u8>& zip_bytes,
                                const std::string& content_label) {
    // An empty or oversized zip is refused before anything starts.
    if (!running_ || !config_.log_sharing_enabled) {
        return false;
    }
    if (zip_bytes.empty() || zip_bytes.size() > max_share_bytes) {
        return false;
    }
    share_.active = true;
    share_.content_id = next_content_id_++;
    share_.label = content_label.size() > max_wire_string
                       ? content_label.substr(0, max_wire_string)
                       : content_label;
    share_.bytes = zip_bytes;
    share_.sha = sha256(zip_bytes.data(), zip_bytes.size());

    // Only the members present now; who comes later gets no offer.
    std::map<std::string, peer>::iterator it = peers_.begin();
    for (; it != peers_.end(); ++it) {
        it->second.send = send_state();
        it->second.send.content_id = share_.content_id;
        send_log_offer(it->second);
    }
    return true;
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
        // Only while the peer's outbox is below the mark, so a slow peer slows us and is not dropped.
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
    // Also declined while another transfer from this peer runs.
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
    // One chunk out of order or too large, and the whole transfer is dropped.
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

    // The size, the offered sha256 and that of the bytes must all agree.
    if (sha.size() != sha256_len || finished.bytes.size() != finished.total ||
        sha != finished.sha) {
        return;
    }
    const std::vector<u8> actual = sha256(finished.bytes.data(), finished.bytes.size());
    if (actual != finished.sha) {
        return;
    }

    // Every part of the path is cleaned, because the label comes from the peer.
    const std::string dir = received_logs_root() + "/" + safe_component(config_.session_token);
    const std::string alias =
        safe_component((entry.member.hello_seen && !entry.member.display_name.empty())
                           ? entry.member.display_name
                           : id);
    const std::string stem = dir + "/" + alias + "-" + std::to_string(content_id);
    const std::string blob(reinterpret_cast<const char*>(finished.bytes.data()),
                           finished.bytes.size());
    platform::make_directories(dir);
    std::string path;
    const bool saved = save_new_zip(stem, blob, path);
    emit_log(saved ? session_event_type::log_received : session_event_type::log_save_failed,
             entry.member, content_id,
             static_cast<u64>(finished.total), finished.label, path);
}

} // namespace manager
} // namespace eosr
