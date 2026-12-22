#include "control/control_broker.h"

#include "common/byte_buffer.h"
#include "common/ids.h"
#include "common/log.h"
#include "core/settings.h"
#include "core/ui_event_store.h"
#include "interfaces/connect.h"
#include "interfaces/lobby.h"
#include "net/message_router.h"
#include "platform/rng.h"

namespace eosr {

using namespace platform;

namespace {

// The control port range for this MVP. Hardcoded on purpose: a configurable field can come later,
// but the range is small and loopback-only, so the first free slot is all an instance needs. Several
// local game instances each take their own slot, exactly as mesh discovery does.
const u16 control_port_first = 55830;
const u16 control_port_last = 55839;

// A read chunk and an upper bound on how much we will buffer for one connection before giving up on
// it: a companion that floods us is a bug, not a frame we owe an answer to.
const std::size_t read_chunk = 4096;
const std::size_t max_connection_buffer = 1u << 20; // 1 MiB
const std::size_t max_connections = 8;

std::string to_hex(const u8* data, std::size_t len) {
    static const char digits[] = "0123456789abcdef";
    std::string out;
    out.reserve(len * 2);
    for (std::size_t i = 0; i < len; i++) {
        out += digits[(data[i] >> 4) & 0xf];
        out += digits[data[i] & 0xf];
    }
    return out;
}

} // namespace

control_broker::control_broker(sdk_settings& settings, message_router& network, sdk_connect& connect,
                               sdk_lobby& lobby, ui_event_store& ui_events)
    : settings_(settings), network_(network), connect_(connect), lobby_(lobby),
      ui_events_(ui_events), port_(0), nonce_(0), running_(false), next_candidate_(1) {}

control_broker::~control_broker() {
    stop();
}

bool control_broker::start() {
    if (running_) {
        return true;
    }
    // Bind loopback only -- never 0.0.0.0 -- so nothing off this machine can drive local UI events.
    for (u32 port = control_port_first; port <= control_port_last; port++) {
        if (!listener_.open_tcp() || !listener_.set_listener_options()) {
            break;
        }
        // Two instances that start together can both bind a free port; only one of them can listen on it.
        if (listener_.bind(endpoint(ip_loopback, static_cast<u16>(port))) && listener_.listen(4)) {
            port_ = static_cast<u16>(port);
            break;
        }
        listener_.close();
    }
    if (port_ == 0 || !listener_.set_nonblocking(true)) {
        listener_.close();
        port_ = 0;
        return false;
    }
    // A per-run nonce lets a companion that handshook this run be told apart from one that cached a
    // previous run's handshake; a random id is plenty for that, and it is not a secret.
    u8 nonce_bytes[8] = {0};
    if (platform::random_bytes(nonce_bytes, sizeof(nonce_bytes))) {
        nonce_ = 0;
        for (int i = 0; i < 8; i++) {
            nonce_ |= static_cast<u64>(nonce_bytes[i]) << (8 * i);
        }
    }
    if (nonce_ == 0) {
        nonce_ = 1; // never advertise a zero nonce; the initial hello request uses zero
    }
    running_ = true;
    log_info("control_broker: listening on 127.0.0.1:" + std::to_string(port_));
    return true;
}

void control_broker::stop() {
    connections_.clear();
    listener_.close();
    candidates_.clear();
    peer_to_candidate_.clear();
    port_ = 0;
    nonce_ = 0;
    next_candidate_ = 1;
    running_ = false;
}

void control_broker::accept_connections() {
    while (connections_.size() < max_connections) {
        socket incoming;
        endpoint from;
        if (!listener_.accept(incoming, from)) {
            break;
        }
        if (!incoming.set_nonblocking(true)) {
            continue;
        }
        std::unique_ptr<connection> entry(new connection());
        entry->sock = std::move(incoming);
        connections_.push_back(std::move(entry));
    }
}

void control_broker::service(connection& c) {
    // Drain whatever arrived into the input buffer.
    u8 temp[read_chunk];
    while (true) {
        const int count = c.sock.recv(temp, sizeof(temp));
        if (count > 0) {
            if (c.inbuf.size() + static_cast<std::size_t>(count) > max_connection_buffer) {
                c.dead = true;
                return;
            }
            c.inbuf.insert(c.inbuf.end(), temp, temp + count);
            continue;
        }
        if (count == 0 || c.sock.last_error() != sock_error::would_block) {
            c.dead = true; // orderly hangup or a real error
            break;
        }
        break; // nothing more to read for now
    }

    // Parse and answer as many whole frames as arrived.
    while (true) {
        control::frame frame;
        const control::parse_state state = control::decode_frame(c.inbuf, frame);
        if (state == control::parse_incomplete) {
            break;
        }
        if (state == control::parse_bad) {
            // Bad magic/version or an oversized length: refuse a browser or a stray mesh frame.
            c.dead = true;
            break;
        }
        if (!handle_frame(c, frame)) {
            c.dead = true;
            break;
        }
    }

    // Flush whatever we queued; leftover bytes wait for the socket to drain.
    while (!c.outbuf.empty()) {
        const int count = c.sock.send(c.outbuf.data(), c.outbuf.size());
        if (count > 0) {
            c.outbuf.erase(c.outbuf.begin(), c.outbuf.begin() + count);
            continue;
        }
        if (count < 0 && c.sock.last_error() == sock_error::would_block) {
            break; // backpressure, try again next tick
        }
        c.dead = true;
        break;
    }
}

bool control_broker::handle_frame(connection& c, const control::frame& frame) {
    if (frame.command == control::cmd_hello) {
        // The handshake is answered whatever nonce the companion sent (it does not know ours yet).
        std::vector<u8> body;
        write_hello(body);
        control::encode_frame(c.outbuf, control::cmd_hello, nonce_, body);
        return true;
    }

    // Every command past the handshake must carry this run's nonce, so a companion that cached a
    // previous run's handshake is refused rather than acting on a stale instance.
    if (frame.nonce != nonce_) {
        std::vector<u8> body;
        byte_writer writer;
        writer.put_string("nonce mismatch: re-handshake");
        body = writer.data();
        control::encode_frame(c.outbuf, control::cmd_error, nonce_, body);
        return false;
    }

    if (frame.command == control::cmd_list) {
        std::vector<u8> body;
        write_list(body);
        control::encode_frame(c.outbuf, control::cmd_list, nonce_, body);
        return true;
    }

    if (frame.command == control::cmd_join) {
        std::vector<u8> body;
        write_join(body, frame.body);
        control::encode_frame(c.outbuf, control::cmd_join, nonce_, body);
        return true;
    }

    // An unknown command from a peer that otherwise speaks our protocol: answer once and drop.
    std::vector<u8> body;
    byte_writer writer;
    writer.put_string("unknown command");
    body = writer.data();
    control::encode_frame(c.outbuf, control::cmd_error, nonce_, body);
    return false;
}

void control_broker::write_hello(std::vector<u8>& out) const {
    byte_writer writer;
    writer.put_string(settings_.product_id());
    writer.put_string(settings_.product_user_id());
    writer.put_string(settings_.epic_account_id());
    writer.put_string(settings_.username());
    writer.put_u64(nonce_);
    // Supported join routes: Lobby only for this MVP.
    writer.put_var(1);
    writer.put_u8(static_cast<u8>(control::route_lobby));
    out = writer.data();
}

void control_broker::write_list(std::vector<u8>& out) {
    const std::vector<std::string> peers = network_.peer_ids();
    byte_writer writer;
    writer.put_var(peers.size());
    for (std::size_t i = 0; i < peers.size(); i++) {
        const std::string& peer_id = peers[i];
        writer.put_string(candidate_for_peer(peer_id));
        writer.put_string(peer_id);
        writer.put_string(network_.peer_epic_id(peer_id));
        writer.put_string(connect_.peer_display_name(peer_id));
        writer.put_u8(static_cast<u8>(control::route_lobby));
    }
    out = writer.data();
}

bool control_broker::write_join(std::vector<u8>& out, const std::vector<u8>& body) {
    byte_reader reader(body.data(), body.size());
    std::string candidate_id;
    byte_writer writer;
    if (!reader.get_string(candidate_id)) {
        writer.put_u8(0);
        writer.put_string("malformed join");
        out = writer.data();
        return true;
    }
    // Re-resolve the opaque id to a currently-connected peer. Unknown, stale, or disconnected all
    // refuse here: the companion can never name a raw identity, only a candidate we minted.
    const std::string peer_id = resolve_candidate(candidate_id);
    if (peer_id.empty() || !connect_.is_known_peer(peer_id)) {
        writer.put_u8(0);
        writer.put_string("unknown or stale candidate");
        out = writer.data();
        return true;
    }
    EOS_ProductUserId target = id_registry::instance().get_product_user_id(peer_id);
    EOS_ProductUserId local = id_registry::instance().get_product_user_id(settings_.product_user_id());
    lobby_.begin_join_accept(target, local);
    writer.put_u8(1);
    writer.put_string("accepted");
    out = writer.data();
    return true;
}

std::string control_broker::candidate_for_peer(const std::string& peer_id) {
    std::map<std::string, std::string>::iterator it = peer_to_candidate_.find(peer_id);
    if (it != peer_to_candidate_.end()) {
        return it->second;
    }
    // Mint a fresh opaque token. Random when the OS source is available, a counter otherwise; either
    // way it is opaque to the companion and scoped to this run.
    u8 bytes[8] = {0};
    std::string id;
    if (platform::random_bytes(bytes, sizeof(bytes))) {
        id = "c-" + to_hex(bytes, sizeof(bytes));
    } else {
        id = "c-" + std::to_string(next_candidate_++);
    }
    candidates_[id] = peer_id;
    peer_to_candidate_[peer_id] = id;
    return id;
}

std::string control_broker::resolve_candidate(const std::string& candidate_id) const {
    std::map<std::string, std::string>::const_iterator it = candidates_.find(candidate_id);
    if (it == candidates_.end()) {
        return std::string();
    }
    // A candidate whose peer has since dropped off the mesh is stale.
    const std::vector<std::string> peers = network_.peer_ids();
    for (std::size_t i = 0; i < peers.size(); i++) {
        if (peers[i] == it->second) {
            return it->second;
        }
    }
    return std::string();
}

void control_broker::poll() {
    if (!running_) {
        return;
    }
    accept_connections();
    for (std::size_t i = 0; i < connections_.size(); i++) {
        service(*connections_[i]);
    }
    // Reap dropped connections.
    std::vector<std::unique_ptr<connection> > survivors;
    survivors.reserve(connections_.size());
    for (std::size_t i = 0; i < connections_.size(); i++) {
        if (!connections_[i]->dead) {
            survivors.push_back(std::move(connections_[i]));
        }
    }
    connections_.swap(survivors);
}

} // namespace eosr
