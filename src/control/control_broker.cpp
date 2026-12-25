#include "control/control_broker.h"

#include "common/byte_buffer.h"
#include "common/crypto.h"
#include "common/ids.h"
#include "common/log.h"
#include "core/settings.h"
#include "interfaces/connect.h"
#include "net/message_router.h"
#include "net/peer_address.h"
#include "platform/rng.h"

#include <set>

namespace eosr {

using namespace platform;

namespace {

// A companion that sends more than this without a whole frame is dropped.
const std::size_t read_chunk = 4096;
const std::size_t max_connection_buffer = 1u << 20; // 1 MiB
const std::size_t max_connections = 8;
const std::size_t max_listed_rooms = 256;
const std::size_t max_room_tokens = 1024;
const std::size_t max_listed_text = 64;

// Cuts between characters, so the companion never gets half of one.
std::string shortened(const std::string& text) {
    std::size_t end = text.size();
    if (end > max_listed_text) {
        end = max_listed_text;
        while (end > 0 && (static_cast<u8>(text[end]) & 0xc0) == 0x80) {
            end--;
        }
    }
    return text.substr(0, end);
}

std::string address_text(const endpoint& address) {
    std::string text;
    for (int shift = 24; shift >= 0; shift -= 8) {
        text += std::to_string((address.ip >> shift) & 0xff) + (shift > 0 ? "." : ":");
    }
    return text + std::to_string(address.port);
}

const char* outcome_text(join_outcome outcome) {
    switch (outcome) {
        case join_outcome::accepted: return "accepted";
        case join_outcome::room_full: return "the room is full";
        case join_outcome::no_answer: return "the peer did not answer";
        case join_outcome::no_listener: return "the game does not listen for joins";
        default: return "no room open to you at that peer";
    }
}

} // namespace

control_broker::control_broker(sdk_settings& settings, message_router& network, sdk_connect& connect,
                               i_join_route& lobby, i_join_route& sessions, i_join_route& presence)
    : settings_(settings), network_(network), connect_(connect), lobby_(lobby),
      sessions_(sessions), presence_(presence), port_(0), nonce_(0), running_(false),
      next_candidate_(1) {}

control_broker::~control_broker() {
    stop();
}

bool control_broker::start() {
    if (running_) {
        return true;
    }
    // Bind loopback only -- never 0.0.0.0 -- so nothing off this machine can drive local UI events.
    for (u32 port = control::control_port_first; port <= control::control_port_last; port++) {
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
    // Tells this run from an earlier one; it is no secret.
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
    rooms_.clear();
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

    advance_join(c);
    advance_rooms(c);

    // Parse and answer as many whole frames as arrived.
    while (!c.joining && !c.listing) {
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

    // Without this run's nonce the companion still talks to an earlier run.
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

    if (frame.command == control::cmd_network) {
        std::vector<u8> body;
        write_network(body);
        control::encode_frame(c.outbuf, control::cmd_network, nonce_, body);
        return true;
    }

    if (frame.command == control::cmd_join) {
        begin_join(c, frame.body);
        return true;
    }

    if (frame.command == control::cmd_rooms) {
        return begin_rooms(c, frame.body);
    }

    if (frame.command == control::cmd_add_peer) {
        add_peer(c, frame.body);
        return true;
    }

    if (frame.command == control::cmd_remove_peer) {
        remove_peer(c, frame.body);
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
    writer.put_var(3); // the join routes
    writer.put_u8(static_cast<u8>(control::route_lobby));
    writer.put_u8(static_cast<u8>(control::route_session));
    writer.put_u8(static_cast<u8>(control::route_presence));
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

void control_broker::write_network(std::vector<u8>& out) {
    const std::vector<message_router::dialed_address> dialed = network_.dialed_addresses();
    byte_writer writer;
    writer.put_u16(network_.mesh_port());
    writer.put_var(dialed.size());
    for (std::size_t i = 0; i < dialed.size(); i++) {
        writer.put_string(address_text(dialed[i].address));
        writer.put_string(dialed[i].peer_id.empty() ? std::string()
                                                    : candidate_for_peer(dialed[i].peer_id));
        writer.put_u8(static_cast<u8>((dialed[i].added ? control::dialed_added : 0) |
                                      (dialed[i].own ? control::dialed_own : 0)));
    }
    out = writer.data();
}

void control_broker::begin_join(connection& c, const std::vector<u8>& body) {
    byte_reader reader(body.data(), body.size());
    std::string candidate_id;
    if (!reader.get_string(candidate_id) || !reader.at_end()) {
        answer(c, control::cmd_join, false, "malformed join");
        return;
    }
    // A candidate counts only while its peer is connected, and a raw id is no candidate.
    const std::map<std::string, room_target>::const_iterator room = rooms_.find(candidate_id);
    const std::string peer_id = resolve_candidate(
        room != rooms_.end() ? candidate_for_peer(room->second.peer) : candidate_id);
    if (peer_id.empty()) {
        answer(c, control::cmd_join, false, "unknown or stale candidate");
        return;
    }
    c.joining = true;
    c.join_peer = peer_id;
    c.join_room = room != rooms_.end() ? room->second.room_id : std::string();
    c.named_route = room != rooms_.end() ? room->second.route : 0;
    c.fallback_outcome = join_outcome::no_room;
    if (c.named_route != 0) {
        ask_route(c, c.named_route);
    } else {
        // JoinLobby refuses a peer not signed in to Connect, so only its join string is asked for.
        ask_route(c, connect_.is_known_peer(peer_id) ? control::route_lobby
                                                     : control::route_presence);
    }
}

i_join_route& control_broker::route_of(u8 route) {
    switch (route) {
        case control::route_lobby: return lobby_;
        case control::route_session: return sessions_;
        default: return presence_;
    }
}

void control_broker::ask_route(connection& c, u8 route) {
    const EOS_ProductUserId peer = id_registry::instance().get_product_user_id(c.join_peer);
    const EOS_ProductUserId me =
        id_registry::instance().get_product_user_id(settings_.product_user_id());
    c.current_route = route;
    c.requests[route] = route_of(route).begin_join_accept(peer, me, c.join_room);
}

void control_broker::advance_join(connection& c) {
    if (!c.joining) {
        return;
    }
    const u8 route = c.current_route;
    const join_request* request = route_of(route).requests().find(c.requests[route]);
    if (request != 0 && request->outcome == join_outcome::waiting) {
        return;
    }
    const join_outcome outcome = request != 0 ? request->outcome : join_outcome::no_answer;
    route_of(route).requests().drop(c.requests[route]);
    c.requests[route] = 0;
    if (outcome == join_outcome::accepted || outcome == join_outcome::no_answer) {
        finish_join(c, outcome);
        return;
    }
    if (outcome != join_outcome::no_room && c.fallback_outcome != join_outcome::room_full) {
        c.fallback_outcome = outcome;
    }
    if (c.named_route != 0 || route == control::route_presence) {
        finish_join(c, c.fallback_outcome);
        return;
    }
    ask_route(c, static_cast<u8>(route + 1));
}

bool control_broker::begin_rooms(connection& c, const std::vector<u8>& body) {
    if (!body.empty()) {
        byte_writer writer;
        writer.put_string("malformed rooms");
        control::encode_frame(c.outbuf, control::cmd_error, nonce_, writer.data());
        return false;
    }
    const std::vector<std::string> connected = network_.peer_ids();
    const std::set<std::string> peers(connected.begin(), connected.end());
    c.listing = true;
    for (u8 r = control::route_lobby; r <= control::route_presence; r++) {
        c.requests[r] = route_of(r).begin_room_list(peers);
    }
    return true;
}

void control_broker::advance_rooms(connection& c) {
    if (!c.listing) {
        return;
    }
    const join_request* requests[control::route_presence + 1] = {};
    std::set<std::string> silent;
    std::size_t total = 0;
    for (u8 r = control::route_lobby; r <= control::route_presence; r++) {
        requests[r] = route_of(r).requests().find(c.requests[r]);
        if (requests[r] == 0) {
            continue;
        }
        if (requests[r]->outcome == join_outcome::waiting) {
            return;
        }
        silent.insert(requests[r]->awaiting.begin(), requests[r]->awaiting.end());
        total += requests[r]->rooms.size();
    }
    if (rooms_.size() > max_room_tokens) {
        rooms_.clear();
    }
    byte_writer writer;
    writer.put_var(silent.size());
    writer.put_var(total);
    std::size_t left = total < max_listed_rooms ? total : max_listed_rooms;
    writer.put_var(left);
    for (u8 r = control::route_lobby; r <= control::route_presence; r++) {
        for (std::size_t i = 0; requests[r] != 0 && i < requests[r]->rooms.size() && left > 0;
             i++, left--) {
            const room_summary& room = requests[r]->rooms[i];
            writer.put_string(room_token(r, room));
            writer.put_u8(r);
            writer.put_string(candidate_for_peer(room.owner_id));
            writer.put_string(shortened(connect_.peer_display_name(room.owner_id)));
            writer.put_string(shortened(room.bucket_id));
            writer.put_u32(room.players);
            writer.put_u32(room.max_players);
            writer.put_u8(static_cast<u8>(room.permission_level));
        }
    }
    control::encode_frame(c.outbuf, control::cmd_rooms, nonce_, writer.data());
    drop_requests(c);
    c.listing = false;
}

void control_broker::finish_join(connection& c, join_outcome outcome) {
    c.joining = false;
    answer(c, control::cmd_join, outcome == join_outcome::accepted, outcome_text(outcome));
}

void control_broker::add_peer(connection& c, const std::vector<u8>& body) {
    byte_reader reader(body.data(), body.size());
    std::string text;
    if (!reader.get_string(text) || !reader.at_end()) {
        answer(c, control::cmd_add_peer, false, "malformed address");
        return;
    }
    endpoint address;
    const bool is_address = parse_peer_address(text, address);
    switch (is_address ? network_.add_direct_peer(address) : network_.readmit_peer(text)) {
        case peer_change::done:
            answer(c, control::cmd_add_peer, true, "added for this run");
            break;
        case peer_change::already_listed:
            answer(c, control::cmd_add_peer, true, "that address is listed already");
            break;
        case peer_change::list_full:
            answer(c, control::cmd_add_peer, false, "the list of addresses is full");
            break;
        case peer_change::not_running:
            answer(c, control::cmd_add_peer, false, "the peer network is off");
            break;
        default:
            answer(c, control::cmd_add_peer, false,
                   "expected address:port, or the id of a removed peer");
            break;
    }
}

void control_broker::remove_peer(connection& c, const std::vector<u8>& body) {
    byte_reader reader(body.data(), body.size());
    std::string text;
    if (!reader.get_string(text) || !reader.at_end()) {
        answer(c, control::cmd_remove_peer, false, "malformed peer");
        return;
    }
    endpoint address;
    const std::map<std::string, std::string>::const_iterator candidate = candidates_.find(text);
    const peer_change change =
        parse_peer_address(text, address)
            ? network_.remove_direct_peer(address)
            : network_.remove_peer(candidate != candidates_.end() ? candidate->second : text);
    const bool done = change == peer_change::done;
    answer(c, control::cmd_remove_peer, done,
           done ? "removed for this run"
                : change == peer_change::not_running ? "the peer network is off"
                                                     : "no such peer or address");
}

void control_broker::answer(connection& c, u16 command, bool done, const std::string& message) {
    byte_writer writer;
    writer.put_u8(done ? 1 : 0);
    writer.put_string(message);
    control::encode_frame(c.outbuf, command, nonce_, writer.data());
}

void control_broker::drop_requests(connection& c) {
    for (u8 r = control::route_lobby; r <= control::route_presence; r++) {
        route_of(r).requests().drop(c.requests[r]);
        c.requests[r] = 0;
    }
}

std::string control_broker::candidate_for_peer(const std::string& peer_id) {
    std::map<std::string, std::string>::iterator it = peer_to_candidate_.find(peer_id);
    if (it != peer_to_candidate_.end()) {
        return it->second;
    }
    const std::string id = opaque_id('c');
    candidates_[id] = peer_id;
    peer_to_candidate_[peer_id] = id;
    return id;
}

// Random when the OS source is available, a counter otherwise.
std::string control_broker::opaque_id(char kind) {
    u8 bytes[8] = {0};
    const std::string prefix = std::string(1, kind) + "-";
    return platform::random_bytes(bytes, sizeof(bytes))
               ? prefix + to_hex(bytes, sizeof(bytes))
               : prefix + std::to_string(next_candidate_++);
}

std::string control_broker::room_token(u8 route, const room_summary& room) {
    for (std::map<std::string, room_target>::const_iterator it = rooms_.begin();
         it != rooms_.end(); ++it) {
        if (it->second.route == route && it->second.peer == room.owner_id &&
            it->second.room_id == room.room_id) {
            return it->first;
        }
    }
    const std::string id = opaque_id('r');
    const room_target target = {route, room.owner_id, room.room_id};
    rooms_[id] = target;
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
        } else {
            drop_requests(*connections_[i]);
        }
    }
    connections_.swap(survivors);
}

} // namespace eosr
