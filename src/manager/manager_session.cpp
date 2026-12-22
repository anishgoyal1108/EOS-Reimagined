#include "manager/manager_session.h"

#include <cstdio>
#include <cstring>
#include <fstream>

#include "common/byte_buffer.h"
#include "common/crypto.h"
#include "core/identity.h"
#include "net/messages.h"
#include "net/wire.h"
#include "platform/net_iface.h"
#include "platform/paths.h"

namespace eosr {
namespace manager {

using namespace platform;

namespace {

// Discovery slots, distinct from the game mesh (55789-55798) so the two planes never collide.
const u16 default_session_port_first = 55810;
const u16 default_session_port_last = 55819;

// The member id and the handshake transcript both hang off these fixed session constants, so both
// ends derive the same id for a given key and only managers sharing the token complete a handshake.
const char* const manager_product = "eosr-manager-session";
const char* const prologue_domain = "eosr-manager-session-prologue-v1";

// Announce cadence and how long a silent peer stays. The first advertisement goes out immediately;
// the timeout is several intervals so a single lost datagram never drops a live peer.
const std::chrono::milliseconds advertise_interval(500);
const std::chrono::milliseconds peer_timeout(10000);
const std::chrono::milliseconds dial_timeout(5000);
const std::chrono::milliseconds handshake_timeout(5000);

const std::size_t stream_chunk = 4096;
const std::size_t udp_buffer_size = 4096;
const int listen_backlog = 16;
const std::size_t frame_prefix_len = 4;
const std::size_t max_outbox_bytes = 4 * 1024 * 1024;

// A UDP datagram on the session port is discovery in the clear, believed about nothing.
const u8 datagram_discovery = 0x01;

// Bound the strings we take off the wire so a peer cannot make us hold arbitrary memory.
const std::size_t max_wire_string = 512;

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

void write_be32(u8 out[4], u32 value) {
    out[0] = static_cast<u8>((value >> 24) & 0xff);
    out[1] = static_cast<u8>((value >> 16) & 0xff);
    out[2] = static_cast<u8>((value >> 8) & 0xff);
    out[3] = static_cast<u8>(value & 0xff);
}

std::string trim(const std::string& text) {
    std::size_t begin = 0;
    std::size_t end = text.size();
    while (begin < end && (text[begin] == ' ' || text[begin] == '\t' || text[begin] == '\r' ||
                           text[begin] == '\n')) {
        begin++;
    }
    while (end > begin && (text[end - 1] == ' ' || text[end - 1] == '\t' ||
                           text[end - 1] == '\r' || text[end - 1] == '\n')) {
        end--;
    }
    return text.substr(begin, end - begin);
}

bool valid_state(u8 raw) { return raw <= static_cast<u8>(launch_state::launch_failed); }

} // namespace

manager_session_config::manager_session_config()
    : session_port_first(default_session_port_first),
      session_port_last(default_session_port_last), log_sharing_enabled(true) {
}

manager_session::manager_session()
    : have_identity_(false), local_state_(launch_state::idle), local_reason_(0), session_port_(0),
      listen_port_(0), running_(false), next_content_id_(1) {
    std::memset(static_priv_, 0, sizeof(static_priv_));
    std::memset(static_pub_, 0, sizeof(static_pub_));
}

manager_session::~manager_session() {
    stop();
    secure_wipe(static_priv_, sizeof(static_priv_));
}

void manager_session::set_config(const manager_session_config& config) {
    config_ = config;
    if (config_.session_token.empty()) {
        config_.session_token = config_.app_id; // ADR 0003 §2: token defaults to the app id
    }
}

std::string manager_session::id_of_key(const u8* public_key) const {
    // Both ends derive a member id from the key over the same fixed session constants, so a peer's
    // id is recomputed from the key it proved rather than believed off the wire.
    return derive_product_user_id(public_key, manager_product, config_.session_token,
                                  config_.app_id);
}

bool manager_session::load_or_mint_identity() {
    identity id;
    // Read an existing key file, tolerating a "key <hex>" line or a bare hex line and comments.
    std::ifstream file(config_.identity_key_path.c_str(), std::ios::binary);
    bool loaded = false;
    if (file) {
        std::string line;
        while (std::getline(file, line)) {
            const std::string clean = trim(line);
            if (clean.empty() || clean[0] == '#') {
                continue;
            }
            std::string hex = clean;
            const std::string prefix = "key ";
            if (clean.compare(0, prefix.size(), prefix) == 0) {
                hex = trim(clean.substr(prefix.size()));
            }
            if (id.import_key(hex)) {
                loaded = true;
                break;
            }
        }
    }
    if (!loaded) {
        if (!id.generate_ephemeral()) {
            return false; // no secure randomness; we must not run with a guessable key
        }
        // Persist it so this manager is the same member next run. A directory it cannot create or a
        // file it cannot write is not fatal -- the identity simply lasts for this run.
        const std::size_t slash = config_.identity_key_path.find_last_of("/\\");
        const std::string dir =
            (slash == std::string::npos) ? std::string() : config_.identity_key_path.substr(0, slash);
        if (dir.empty() || platform::make_directories(dir)) {
            std::string text = "# EOS Reimagined per-manager session identity. Keep this secret.\n";
            text += "key ";
            text += id.export_key();
            text += "\n";
            platform::write_private_file(config_.identity_key_path, text);
        }
    }

    std::memcpy(static_priv_, id.secret_key(), profile_key_len);
    std::memcpy(static_pub_, id.public_key(), profile_key_len);
    have_identity_ = true;
    local_member_id_ = id_of_key(static_pub_);

    canonical_encoder enc;
    enc.field(prologue_domain)
        .raw_u8(wire_protocol_version)
        .field(config_.app_id)
        .field(config_.session_token);
    prologue_ = enc.data();
    return true;
}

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

bool manager_session::start() {
    if (running_) {
        return true;
    }
    stop();
    if (config_.session_token.empty()) {
        config_.session_token = config_.app_id;
    }
    if (!load_or_mint_identity()) {
        return false;
    }
    if (!open_discovery()) {
        stop();
        return false;
    }
    if (!open_listener()) {
        stop();
        return false;
    }
    last_advertise_ = std::chrono::steady_clock::time_point(); // announce on the first tick
    running_ = true;
    return true;
}

void manager_session::stop() {
    const std::vector<session_member> members = roster();
    for (std::size_t i = 0; i < members.size(); i++) {
        drop_peer(members[i].member_id, false);
    }
    handshaking_.clear();
    dialing_.clear();
    listener_.close();
    udp_.close();
    listen_port_ = 0;
    session_port_ = 0;
    running_ = false;
}

std::vector<session_member> manager_session::roster() const {
    std::vector<session_member> out;
    std::map<std::string, peer>::const_iterator it = peers_.begin();
    for (; it != peers_.end(); ++it) {
        out.push_back(it->second.member);
    }
    return out;
}

std::vector<session_event> manager_session::drain_events() {
    std::vector<session_event> out;
    out.swap(events_);
    return out;
}

void manager_session::emit(session_event_type type, const session_member& member) {
    session_event event;
    event.type = type;
    event.member = member;
    events_.push_back(event);
}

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

// ---- outbound messages ----------------------------------------------------

bool manager_session::seal_frame(peer_channel& channel, const std::vector<u8>& plain,
                                 std::vector<u8>& framed) const {
    const std::size_t sealed_len = plain.size() + aead_tag_len;
    if (sealed_len > max_message_size) {
        return false;
    }
    u8 prefix[frame_prefix_len];
    write_be32(prefix, static_cast<u32>(sealed_len));
    // The length rides along as associated data, so a frame cannot be re-cut without failing its tag.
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

bool manager_session::flush_outbox(socket& connection, std::vector<u8>& outbox) {
    while (!outbox.empty()) {
        const int count = connection.send(outbox.data(), outbox.size());
        if (count > 0) {
            outbox.erase(outbox.begin(), outbox.begin() + count);
            continue;
        }
        if (count < 0 && connection.last_error() == sock_error::would_block) {
            return true; // backpressure, not a broken connection
        }
        return false;
    }
    return true;
}

bool manager_session::queue_and_flush(peer& entry, const std::vector<u8>& framed) {
    if (entry.outbox.size() + framed.size() > max_outbox_bytes) {
        return false;
    }
    entry.outbox.insert(entry.outbox.end(), framed.begin(), framed.end());
    return flush_outbox(entry.connection, entry.outbox);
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

// ---- log transfer (ADR 0003 §4-5) -----------------------------------------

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

// ---- discovery ------------------------------------------------------------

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

// ---- transport ------------------------------------------------------------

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
        const bool ok = it->second.connection.connect(it->second.address);
        const sock_error error = it->second.connection.last_error();
        if (ok && (error == sock_error::none || error == sock_error::is_connected)) {
            done.push_back(it->first);
        } else if (!ok && error != sock_error::would_block && error != sock_error::in_progress) {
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

void manager_session::tick() {
    if (!running_) {
        return;
    }
    advertise();
    accept_peers();
    finish_dialing();

    // Discovery datagrams.
    u8 temp[udp_buffer_size];
    while (true) {
        endpoint from;
        const int count = udp_.recv_from(temp, sizeof(temp), from);
        if (count <= 0) {
            break;
        }
        const std::size_t len = static_cast<std::size_t>(count);
        if (len < 1 || temp[0] != datagram_discovery) {
            continue;
        }
        handle_advertise(temp + 1, len - 1, from);
    }

    drain_handshaking();
    drain_peers();
    pump_transfers(); // stream accepted log shares under backpressure after this tick's reads
    expire_handshaking();
    expire_peers();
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

manager_session::frame_state manager_session::take_frame(std::vector<u8>& buffer,
                                                         std::vector<u8>& body) const {
    if (buffer.size() >= frame_prefix_len) {
        const u32 declared = (static_cast<u32>(buffer[0]) << 24) |
                             (static_cast<u32>(buffer[1]) << 16) |
                             (static_cast<u32>(buffer[2]) << 8) | static_cast<u32>(buffer[3]);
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

manager_session::stream_health manager_session::read_stream(socket& sock,
                                                            std::vector<u8>& buffer) {
    u8 temp[stream_chunk];
    while (true) {
        const int count = sock.recv(temp, sizeof(temp));
        if (count > 0) {
            buffer.insert(buffer.end(), temp, temp + count);
            continue;
        }
        if (count == 0 || sock.last_error() != sock_error::would_block) {
            return stream_closed;
        }
        return stream_alive;
    }
}

} // namespace manager
} // namespace eosr
