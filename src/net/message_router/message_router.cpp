#include "net/message_router.h"

#include <algorithm>
#include <cstring>

#include "common/crypto.h"
#include "common/log.h"
#include "core/runtime.h"
#include "core/trace_event.h"
#include "core/tracer.h"
#include "net/message_router/shared.h"
#include "net/message_router/trace.h"
#include "net/wire.h"

namespace eosr {

using namespace platform;

namespace {

const int self_pipe_accept_timeout_ms = 1000;
const int mesh_backlog = 16;
// How many ports we try from a configured mesh port on, for several copies on one machine.
const u32 mesh_port_tries = 16;

// Ten discovery slots, so up to ten instances on one machine can each hold one and still hear
// the others: this is what lets two copies of a game on the same PC find each other.
const u16 default_discovery_port_first = 55789;
const u16 default_discovery_port_last = 55798;

constexpr std::chrono::milliseconds default_peer_timeout(30000);

constexpr std::chrono::milliseconds default_dial_timeout(8000);
constexpr std::chrono::milliseconds default_handshake_timeout(10000);

// How long stop() waits for all peers together: three ticks of a game at 30 frames a second.
constexpr std::chrono::milliseconds stop_timeout(100);
const int stop_flush_interval_ms = 1;

} // namespace

net_config::net_config()
    : discovery_port_first(default_discovery_port_first),
      discovery_port_last(default_discovery_port_last), mesh_port(0),
      peer_timeout(default_peer_timeout), dial_timeout(default_dial_timeout),
      handshake_timeout(default_handshake_timeout) {
}

message_router::message_router()
    : have_profile_(false), discovery_port_(0), mesh_port_(0), datagrams_sent_(0),
      datagrams_received_(0), run_epoch_(0), draining_peers_(false), running_(false) {
    std::memset(static_priv_, 0, sizeof(static_priv_));
    std::memset(static_pub_, 0, sizeof(static_pub_));
}

message_router::~message_router() {
    retire_all_listeners();
    stop();
    secure_wipe(static_priv_, sizeof(static_priv_));
}

void message_router::set_identity(const identity& profile, const std::string& product_id,
                                  const std::string& sandbox_id,
                                  const std::string& deployment_id) {
    game_id_ = product_id;
    sandbox_id_ = sandbox_id;
    deployment_id_ = deployment_id;
    have_profile_ = profile.has_key();
    if (!have_profile_) {
        product_user_id_.clear();
        return;
    }
    std::memcpy(static_priv_, profile.secret_key(), profile_key_len);
    std::memcpy(static_pub_, profile.public_key(), profile_key_len);
    // We derive our own id by the same formula every peer will apply to the key we prove to it, so
    // there is no other id we could answer to and none we could be talked into.
    product_user_id_ = id_of_key(static_pub_);
    prologue_ = mesh_prologue(product_id, sandbox_id, deployment_id);
}

std::string message_router::id_of_key(const u8* public_key) const {
    return derive_product_user_id(public_key, game_id_, sandbox_id_, deployment_id_);
}

void message_router::set_config(const net_config& config) {
    config_ = config;
}

bool message_router::open_mesh() {
    const u32 wanted = config_.mesh_port;
    if (wanted != 0) {
        for (u32 port = wanted; port < wanted + mesh_port_tries && port <= 65535; port++) {
            if (listen_on_mesh_port(static_cast<u16>(port))) {
                return true;
            }
        }
    }
    return listen_on_mesh_port(0);
}

bool message_router::listen_on_mesh_port(u16 port) {
    // A port can pass bind and still be refused by listen, so each try takes a fresh socket.
    mesh_.close();
    endpoint local;
    if (!mesh_.open_tcp() || !mesh_.set_listener_options() ||
        !mesh_.bind(endpoint(ip_any, port)) || !mesh_.local_endpoint(local) ||
        !mesh_.listen(mesh_backlog) || !mesh_.set_nonblocking(true)) {
        mesh_.close();
        return false;
    }
    mesh_port_ = local.port;
    return true;
}

bool message_router::open_self_pipe() {
    socket listener;
    if (!listener.open_tcp() || !listener.set_listener_options()) {
        return false;
    }
    if (!listener.bind(endpoint(ip_loopback, 0))) {
        return false;
    }
    endpoint local;
    if (!listener.local_endpoint(local)) {
        return false;
    }
    if (!listener.listen(1)) {
        return false;
    }
    if (!self_send_.open_tcp()) {
        return false;
    }
    if (!self_send_.connect(endpoint(ip_loopback, local.port))) {
        return false;
    }
    bool ready = false;
    native_socket listener_handle = listener.native();
    if (poll_readable(&listener_handle, 1, self_pipe_accept_timeout_ms, &ready) <= 0 || !ready) {
        return false;
    }
    endpoint peer_addr;
    if (!listener.accept(self_recv_, peer_addr)) {
        return false;
    }
    return self_send_.set_nonblocking(true) && self_recv_.set_nonblocking(true);
}

bool message_router::start() {
    if (running_) {
        return true;
    }
    // Recover cleanly if an earlier attempt only initialized some sockets.
    stop();

    // Without a key there is nothing to prove and nothing a peer could verify, so there is no mesh
    // to be had. Better to say so than to run a network nobody can trust.
    if (!have_profile_) {
        net_reason("listen", std::string(), "no_profile", false, true);
        log_error("net: no profile key, so no peer could be authenticated; the mesh stays down");
        return false;
    }
    if (config_.discovery_port_first > config_.discovery_port_last ||
        static_cast<u32>(config_.discovery_port_last) -
                    static_cast<u32>(config_.discovery_port_first) + 1u >
                max_discovery_ports ||
        config_.broadcast_addresses.size() > max_discovery_targets ||
        config_.direct_peers.size() > max_dialing_peers) {
        net_reason("listen", std::string(), "invalid_config", false, true);
        return false;
    }
    if (!open_discovery()) {
        net_reason("listen", std::string(), "discovery_failed", false, true);
        stop();
        return false;
    }
    if (!open_mesh()) {
        net_reason("listen", std::string(), "mesh_failed", false, true);
        stop();
        return false;
    }
    if (!open_self_pipe()) {
        net_reason("listen", std::string(), "loopback_failed", false, true);
        stop();
        return false;
    }

    // Announce ourselves on the first tick rather than waiting out an interval.
    last_advertise_ = std::chrono::steady_clock::time_point();
    direct_peers_.clear();
    removed_peers_.clear();
    for (std::size_t i = 0; i < config_.direct_peers.size(); i++) {
        direct_peer target;
        target.address = config_.direct_peers[i];
        direct_peers_.push_back(target);
    }
    running_ = true;

    const bool moved = config_.mesh_port != 0 && mesh_port_ != config_.mesh_port;
    if (moved) {
        log_warn("net: mesh port " + std::to_string(config_.mesh_port) + " is taken; listening on " +
                 std::to_string(mesh_port_) + " instead");
    }

    if (global_tracer().enabled()) {
        // Which discovery slot we took, out of the range we searched: two copies of one game on one
        // machine must land on different ones, and a trace that shows them on the same one explains
        // instantly why they never met.
        std::vector<trace_field> fields;
        fields.push_back(make_field(field_id::port, tv_uint(discovery_port_)));
        fields.push_back(make_field(field_id::port_first, tv_uint(config_.discovery_port_first)));
        fields.push_back(make_field(field_id::port_last, tv_uint(config_.discovery_port_last)));
        fields.push_back(make_field(field_id::count, tv_uint(config_.peer_seed_addresses.size())));
        net_record("listen", fields);

        // `port` is intentionally a single-valued schema field. Keep the TCP endpoint in
        // its own unambiguous startup record rather than overloading a range/count field or emitting
        // a duplicate key that the privacy-safe serializer would discard.
        std::vector<trace_field> mesh_fields;
        mesh_fields.push_back(make_field(field_id::port, tv_uint(mesh_port_)));
        if (moved) {
            mesh_fields.push_back(make_field(field_id::port_first, tv_uint(config_.mesh_port)));
            mesh_fields.push_back(make_field(field_id::reason, tv_enum("configured_port_taken")));
        }
        net_record("mesh_listen", mesh_fields);
    }
    return true;
}

void message_router::stop() {
    ++run_epoch_;
    finish_peer_streams();
    // Every socket goes, including the connections still proving who they are and the ones we are
    // still dialing: leaving those open would let a stale frame arrive after a restart, and would
    // hold their descriptors for the life of the process.
    pending_peer_drops_.clear();
    cached_peer_messages_.clear();
    const std::vector<std::string> connected = peer_ids();
    for (std::size_t i = 0; i < connected.size(); i++) {
        retire_peer(connected[i], false, "local_shutdown");
    }
    handshaking_.clear();
    dialing_.clear();
    self_send_.close();
    self_recv_.close();
    mesh_.close();
    udp_.close();
    self_buffer_.clear();
    self_outbox_.clear();
    mesh_port_ = 0;
    discovery_port_ = 0;
    draining_peers_ = false;
    running_ = false;
}

void message_router::finish_peer_streams() {
    struct closing_stream {
        peer* entry;
        bool unsent;
    };
    const std::chrono::steady_clock::time_point deadline =
        std::chrono::steady_clock::now() + stop_timeout;
    std::vector<closing_stream> open;
    std::map<std::string, peer>::iterator it = peers_.begin();
    for (; it != peers_.end(); ++it) {
        if (!peer_drop_pending(it->first)) {
            const closing_stream stream = {&it->second, true};
            open.push_back(stream);
        }
    }

    while (!open.empty()) {
        bool unsent = false;
        std::vector<native_socket> handles;
        std::size_t i = 0;
        while (i < open.size()) {
            peer& entry = *open[i].entry;
            if (!finish_sending(entry, open[i].unsent) || !discard_input(entry.connection)) {
                open.erase(open.begin() + i);
                continue;
            }
            unsent = unsent || open[i].unsent;
            handles.push_back(entry.connection.native());
            i++;
        }
        const std::chrono::milliseconds remaining =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now());
        if (open.empty() || remaining.count() <= 0) {
            return;
        }
        bool ready[max_live_peers];
        poll_readable(handles.data(), handles.size(),
                      unsent ? stop_flush_interval_ms : static_cast<int>(remaining.count()), ready);
    }
}

bool message_router::finish_sending(peer& entry, bool& unsent) {
    if (!unsent) {
        return true;
    }
    if (!flush_outbox(entry.connection, entry.outbox)) {
        return false;
    }
    unsent = !entry.outbox.empty();
    return unsent || entry.connection.shutdown_send();
}

bool message_router::discard_input(socket& connection) {
    u8 temp[stream_chunk];
    for (std::size_t calls = 0; calls < max_stream_reads_per_tick; ++calls) {
        const int count = connection.recv(temp, sizeof(temp));
        if (count <= 0) {
            return count < 0 && connection.last_error() == sock_error::would_block;
        }
    }
    return true;
}

void message_router::cb_run_frame() {
    if (!running_) {
        return;
    }
    if (!flush_self_outbox()) {
        stop();
        return;
    }
    advertise();
    if (!running_) {
        return;
    }
    accept_peers();
    dial_direct_peers();
    finish_dialing();
    if (!running_) {
        return;
    }
    drain_datagrams();
    if (!running_) {
        return;
    }
    // A stream promoted by drain_handshaking waits until the next tick for established frames, so
    // handshake and data processing cannot each consume a full frame budget in one tick.
    const std::vector<std::string> established_before_handshakes = peer_ids();
    drain_handshaking();
    if (!running_) {
        return;
    }
    drain_peers(established_before_handshakes);
    if (!running_) {
        return;
    }
    expire_handshaking();
    expire_peers();
}

} // namespace eosr
