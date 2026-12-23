#include "net/message_router.h"

#include "core/label_registry.h"
#include "core/peer_fp.h"
#include "core/runtime.h"
#include "core/trace_event.h"
#include "core/tracer.h"

#include <algorithm>
#include <cstring>

#include "common/byte_buffer.h"
#include "common/crypto.h"
#include "common/log.h"
#include "net/wire.h"
#include "platform/net_iface.h"

namespace eosr {

namespace {

void net_record(const std::string& event, const std::vector<trace_field>& fields,
                bool failure = false) {
    global_tracer().record_net(event, fields, failure);
}

trace_field peer_field(const std::string& peer_id) {
    return make_field(field_id::peer,
                      tv_label(global_tracer().label(label_kind::puid, peer_id)));
}

trace_field peer_fp_field(const std::string& peer_id) {
    return make_field(field_id::peer_fp, tv_fingerprint(peer_fingerprint(peer_id)));
}

void net_reason(const std::string& event, const std::string& peer_id, const char* reason,
                bool proved, bool failure = false) {
    tracer& trace = global_tracer();
    if (!trace.enabled()) {
        return;
    }
    std::vector<trace_field> fields;
    if (!peer_id.empty()) {
        fields.push_back(peer_field(peer_id));
        if (proved) {
            fields.push_back(peer_fp_field(peer_id));
        }
    }
    fields.push_back(make_field(field_id::reason, tv_enum(reason)));
    net_record(event, fields, failure);
}

} // namespace

using namespace platform;

namespace {

const std::size_t stream_chunk = 4096;
const std::size_t udp_buffer_size = 4096;
const int self_pipe_accept_timeout_ms = 1000;
const int mesh_backlog = 16;
// How many ports we try from a configured mesh port on, for several copies on one machine.
const u32 mesh_port_tries = 16;
const std::size_t frame_prefix_len = 4;

// What a datagram is. Discovery is in the clear and believed about nothing; P2P data is sealed and
// is the only thing on this socket that carries any weight. The byte is what tells them apart, so
// neither has to be guessed at from its shape.
const u8 datagram_discovery = 0x01;
const u8 datagram_p2p = 0x02;
// [kind][u32 tag][u64 sequence], then the sealed body.
const std::size_t datagram_header_len = 1 + 4 + 8;

// Ten discovery slots, so up to ten instances on one machine can each hold one and still hear
// the others: this is what lets two copies of a game on the same PC find each other.
const u16 default_discovery_port_first = 55789;
const u16 default_discovery_port_last = 55798;

// How often we announce ourselves, beginning at once; every peer timeout is several intervals.
const std::chrono::milliseconds advertise_interval(2000);
const std::chrono::milliseconds default_peer_timeout(30000);

const std::chrono::milliseconds direct_dial_interval(2000);
const std::size_t max_direct_peers = 16; // as many as peer_seeds takes
const std::chrono::milliseconds default_dial_timeout(8000);
const std::chrono::milliseconds default_handshake_timeout(10000);

// How long stop() waits for all peers together: three ticks of a game at 30 frames a second.
const std::chrono::milliseconds stop_timeout(100);
const int stop_flush_interval_ms = 1;

// Hard bounds keep a silent peer, handshake flood, or busy local producer from turning one game
// tick into unbounded work or process memory growth.
const std::size_t max_outbox_bytes = 4 * 1024 * 1024;
const std::size_t max_handshake_outbox_bytes = 64 * 1024;
const std::size_t max_aggregate_outbox_bytes = 16 * 1024 * 1024;
const std::size_t max_self_outbox_bytes = static_cast<std::size_t>(max_message_size) +
                                          frame_prefix_len;
const std::size_t max_live_peers = 64;
const std::size_t max_handshaking_peers = 32;
const std::size_t max_dialing_peers = 64;
const std::size_t max_stream_bytes_per_tick = 256 * 1024;
const std::size_t max_stream_frames_per_tick = 1024;
const std::size_t max_stream_reads_per_tick = 256;
const std::size_t max_output_bytes_per_flush = 256 * 1024;
const std::size_t max_output_sends_per_flush = 64;
const std::size_t max_datagrams_per_tick = 256;
const std::size_t max_accepts_per_tick = 64;
const std::size_t max_peer_id_length = 128;
const std::size_t max_discovery_ports = 64;
const std::size_t max_discovery_targets = 64;

struct active_listener_call {
    const message_router* router;
    const void* registration;
    const active_listener_call* outer;
};

// A plain pointer: a thread_local with a destructor keeps the library loaded until its thread ends.
thread_local const active_listener_call* active_listener_calls = 0;

class listener_call_scope {
public:
    listener_call_scope(const message_router* router, const void* registration) {
        call_.router = router;
        call_.registration = registration;
        call_.outer = active_listener_calls;
        active_listener_calls = &call_;
    }

    ~listener_call_scope() {
        active_listener_calls = call_.outer;
    }

private:
    listener_call_scope(const listener_call_scope&);
    listener_call_scope& operator=(const listener_call_scope&);

    active_listener_call call_;
};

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

bool same_endpoint(const endpoint& a, const endpoint& b) {
    return a.ip == b.ip && a.port == b.port;
}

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

void write_be64(u8 out[8], u64 value) {
    for (int i = 0; i < 8; i++) {
        out[i] = static_cast<u8>((value >> (56 - 8 * i)) & 0xff);
    }
}

u64 read_be64(const u8* data) {
    u64 value = 0;
    for (int i = 0; i < 8; i++) {
        value = (value << 8) | data[i];
    }
    return value;
}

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

bool message_router::open_discovery() {
    if (!udp_.open_udp()) {
        return false;
    }
    if (!udp_.set_broadcast(true)) {
        return false;
    }
    // Take the first free slot in the range; a slot already held by another local instance is not
    // an error, it just means that instance got there first, and we move to the next one. The
    // slot has to be exclusive for that to work, so we deliberately do not set SO_REUSEADDR here:
    // with it, a second instance would happily bind the same port and the two would then split
    // the datagrams sent to it instead of each holding its own slot.
    for (u32 port = config_.discovery_port_first; port <= config_.discovery_port_last; port++) {
        if (udp_.bind(endpoint(ip_any, static_cast<u16>(port)))) {
            discovery_port_ = static_cast<u16>(port);
            return udp_.set_nonblocking(true);
        }
    }
    return false;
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

void message_router::register_listener(message_type type, i_run_network* listener) {
    if (listener == 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(listeners_mutex_);
    std::vector<listener_registration_ptr>& bucket = listeners_[type];
    for (std::size_t i = 0; i < bucket.size(); i++) {
        if (!bucket[i]->retired && bucket[i]->listener == listener) {
            return;
        }
    }
    bucket.push_back(listener_registration_ptr(new listener_registration(type, listener)));
}

void message_router::unregister_listener(message_type type, i_run_network* listener) {
    std::unique_lock<std::mutex> lock(listeners_mutex_);
    std::map<message_type, std::vector<listener_registration_ptr> >::iterator found =
        listeners_.find(type);
    if (found == listeners_.end()) {
        return;
    }
    std::vector<listener_registration_ptr>& bucket = found->second;
    for (std::size_t i = 0; i < bucket.size(); i++) {
        if (!bucket[i]->retired && bucket[i]->listener == listener) {
            listener_registration_ptr registration = bucket[i];
            registration->retired = true;
            bucket.erase(bucket.begin() + i);
            if (bucket.empty()) {
                listeners_.erase(found);
            }
            const std::size_t calls_here = active_listener_calls_here(registration);
            while (registration->active_calls > calls_here) {
                registration->idle.wait(lock);
            }
            return;
        }
    }
}

std::size_t message_router::active_listener_calls_here(
    const listener_registration_ptr& registration) const {
    std::size_t count = 0;
    for (const active_listener_call* call = active_listener_calls; call != 0; call = call->outer) {
        if (call->router == this && call->registration == registration.get()) {
            ++count;
        }
    }
    return count;
}

void message_router::finish_listener_call(
    const listener_registration_ptr& registration) {
    std::lock_guard<std::mutex> lock(listeners_mutex_);
    if (registration->active_calls != 0) {
        --registration->active_calls;
        // A reentrant unregister waits only for calls on *other* threads, so its target may be the
        // number of callbacks active on this thread rather than zero. Wake on every decrement.
        registration->idle.notify_all();
    }
}

void message_router::retire_all_listeners() {
    std::vector<listener_registration_ptr> registrations;
    std::unique_lock<std::mutex> lock(listeners_mutex_);
    std::map<message_type, std::vector<listener_registration_ptr> >::iterator bucket =
        listeners_.begin();
    for (; bucket != listeners_.end(); ++bucket) {
        for (std::size_t i = 0; i < bucket->second.size(); ++i) {
            bucket->second[i]->retired = true;
            registrations.push_back(bucket->second[i]);
        }
    }
    listeners_.clear();
    for (std::size_t i = 0; i < registrations.size(); ++i) {
        const std::size_t calls_here = active_listener_calls_here(registrations[i]);
        while (registrations[i]->active_calls > calls_here) {
            registrations[i]->idle.wait(lock);
        }
    }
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

std::size_t message_router::peer_capacity() {
    return max_live_peers;
}

std::size_t message_router::handshaking_peer_capacity() {
    return max_handshaking_peers;
}

std::size_t message_router::dialing_peer_capacity() {
    return max_dialing_peers;
}

std::size_t message_router::aggregate_output_capacity() {
    return max_aggregate_outbox_bytes;
}

std::size_t message_router::stream_frame_capacity_per_tick() {
    return max_stream_frames_per_tick;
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

// The message that says who we are, where our mesh listens, and where our datagrams should be sent.
net_envelope message_router::self_advertisement() const {
    net_advertise infos;
    infos.product_user_id = product_user_id_;
    infos.game_id = game_id_;
    infos.tcp_port = mesh_port_;
    infos.udp_port = discovery_port_;
    byte_writer payload;
    serialize(payload, infos);

    net_envelope envelope;
    envelope.type_tag = static_cast<u16>(message_type::net_advertise);
    envelope.source_id = product_user_id_;
    envelope.game_id = game_id_;
    envelope.payload = payload.data();
    return envelope;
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

void message_router::advertise() {
    const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
    if (now - last_advertise_ < advertise_interval) {
        return;
    }
    last_advertise_ = now;

    const std::vector<u8> datagram = discovery_datagram();

    std::vector<u32> targets = config_.broadcast_addresses;
    if (targets.empty()) {
        targets = broadcast_addresses();
        // Adapter enumeration can fail or return enough interfaces to hit the target cap. Keep
        // loopback first so same-PC discovery remains guaranteed in both cases.
        const std::vector<u32>::iterator loopback =
            std::find(targets.begin(), targets.end(), platform::ip_loopback);
        if (loopback != targets.end()) {
            targets.erase(loopback);
        }
        targets.insert(targets.begin(), platform::ip_loopback);
    }
    // The cap applies before the seeds join, so many adapters cannot push out a configured peer.
    if (targets.size() > max_discovery_targets) {
        targets.resize(max_discovery_targets);
    }
    for (std::size_t i = 0; i < config_.peer_seed_addresses.size(); i++) {
        const u32 seed = config_.peer_seed_addresses[i];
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
    // Reach every slot on every attached network, since we do not know which one a peer holds.
    for (std::size_t i = 0; i < targets.size(); i++) {
        for (u32 port = config_.discovery_port_first; port <= config_.discovery_port_last; port++) {
            udp_.send_to(datagram.data(), datagram.size(),
                         endpoint(targets[i], static_cast<u16>(port)));
        }
    }

    // The same announcement goes to every established peer over the sealed mesh, where it means
    // something. Send it independently: one backpressured peer must not suppress keepalives to every
    // healthy peer through the all-or-none application-broadcast admission rule. Liveness rests on
    // a frame the peer's key sealed, never on a UDP broadcast anyone could have sent.
    const std::vector<std::string> peers = peer_ids();
    for (std::size_t i = 0; i < peers.size(); ++i) {
        net_envelope sealed_announcement = self_advertisement();
        sealed_announcement.dest_id = peers[i];
        send(sealed_announcement);
    }
}

bool message_router::send_datagram(const std::string& peer_id, const std::vector<u8>& payload) {
    if (!running_) {
        return false;
    }
    std::map<std::string, peer>::iterator it = peers_.find(peer_id);
    if (it == peers_.end() || peer_drop_pending(peer_id) ||
        it->second.datagram_addr.port == 0 || !it->second.channel) {
        return false; // no peer, or it has not yet told us where its datagrams go
    }
    if (payload.size() > udp_buffer_size - datagram_header_len - aead_tag_len) {
        return false;
    }
    u64 seq = 0;
    std::vector<u8> sealed;
    if (!it->second.channel->seal_datagram(product_user_id_, peer_id, payload, seq, sealed)) {
        return false;
    }

    std::vector<u8> datagram;
    datagram.reserve(datagram_header_len + sealed.size());
    datagram.push_back(datagram_p2p);
    u8 header[12];
    write_be32(header, it->second.channel->udp_send_tag());
    write_be64(header + 4, seq);
    datagram.insert(datagram.end(), header, header + sizeof(header));
    datagram.insert(datagram.end(), sealed.begin(), sealed.end());

    // A datagram that the socket will not take is a datagram that was lost, which is exactly what
    // the caller signed up for. We do not queue it, because holding it would be the head-of-line
    // blocking they asked us to avoid.
    if (udp_.send_to(datagram.data(), datagram.size(), it->second.datagram_addr) <= 0) {
        return false;
    }
    datagrams_sent_++;
    return true;
}

void message_router::handle_datagram(const u8* data, std::size_t len) {
    if (len < datagram_header_len + aead_tag_len) {
        return;
    }
    const u32 tag = read_be32(data + 1);
    const u64 seq = read_be64(data + 5);

    // The tag says whose key this was sealed with. Only the two ends hold that key, so finding the
    // peer by it is not trusting anybody: a datagram we cannot then open is simply not from them.
    std::map<std::string, peer>::iterator it = peers_.begin();
    for (; it != peers_.end(); ++it) {
        if (!peer_drop_pending(it->first) && it->second.channel &&
            it->second.channel->udp_recv_tag() == tag) {
            break;
        }
    }
    if (it == peers_.end()) {
        return;
    }

    std::vector<u8> plain;
    if (!it->second.channel->open_datagram(it->first, product_user_id_, seq,
                                           data + datagram_header_len,
                                           len - datagram_header_len, plain)) {
        // It did not authenticate, or we have already had it. Either way it is dropped, and quietly:
        // unlike the mesh, an unreliable path has no session to tear down, and a peer that can send
        // us rubbish over UDP must not be able to end a working connection by doing so.
        return;
    }

    // From here it is the same message the mesh would have carried. Who it is from is the key that
    // opened it, never anything inside it.
    net_envelope msg;
    msg.type_tag = static_cast<u16>(message_type::p2p_data);
    msg.source_id = it->first;
    msg.dest_id = product_user_id_;
    msg.game_id = game_id_;
    msg.payload = plain;
    it->second.last_seen = std::chrono::steady_clock::now();
    datagrams_received_++;
    ++cached_peer_messages_[msg.source_id];
    const u64 dispatch_epoch = run_epoch_;
    try {
        dispatch(msg);
        if (run_epoch_ != dispatch_epoch) {
            return;
        }
        finish_cached_peer_message(msg.source_id);
    } catch (...) {
        if (run_epoch_ == dispatch_epoch) {
            stop();
        }
        throw;
    }
}

// A peer's sealed advertisement is the only thing that tells us where to aim a datagram at it. The
// port comes from a frame its key sealed; the address comes from the connection that key
// authenticated. Neither is anyone else's to redirect.
bool message_router::learn_datagram_port(const std::string& peer_id, const net_envelope& msg) {
    net_advertise infos;
    byte_reader reader(msg.payload.data(), msg.payload.size());
    if (!deserialize(reader, infos) || reader.remaining() != 0 || infos.udp_port == 0 ||
        infos.product_user_id != peer_id || infos.game_id != game_id_) {
        return false;
    }
    std::map<std::string, peer>::iterator it = peers_.find(peer_id);
    if (it != peers_.end()) {
        it->second.datagram_addr.port = infos.udp_port;
        return true;
    }
    return false;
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

void message_router::drain_handshaking() {
    std::size_t i = 0;
    while (i < handshaking_.size()) {
        handshaking_peer& entry = handshaking_[i];

        bool failed = !flush_outbox(entry.connection, entry.outbox);
        const char* failure_reason = failed ? "send_failed" : 0;
        const stream_health health =
            failed ? stream_closed : read_stream(entry.connection, entry.buffer);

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
        const std::string proved = entry.proved_id;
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
            handshaking_.erase(handshaking_.begin() + i);
            continue;
        }

        if (removed_peers_.count(proved) != 0) {
            if (target == 0 || !target->readmits) {
                record_connect_failure(proved, entry.remote, entry.direct, "removed");
                handshaking_.erase(handshaking_.begin() + i);
                continue;
            }
            removed_peers_.erase(proved);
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
    // The epic account id comes from the same key as the product user id, so it is as unforgeable as
    // the one we just adopted this peer under. An interface that keys on it never has to take a
    // peer's word for it.
    entry.epic_id = derive_epic_account_id(entry.channel->remote_static());
    entry.buffer = leftover;
    entry.outbox = unsent;
    // Datagrams go to the address whose handshake we just authenticated -- nobody without the key
    // could have been at the other end of that connection. The port waits for the peer to tell us,
    // over the sealed mesh, which it does as soon as it hears from us.
    entry.datagram_addr = endpoint(remote.ip, 0);
    entry.last_seen = std::chrono::steady_clock::now();

    if (global_tracer().enabled()) {
        // The id is recomputed from the key the handshake proved, so this one is real -- and it is the
        // first point at which a fingerprint means anything, which is what lets two traces be joined.
        std::vector<trace_field> fields;
        fields.push_back(peer_field(id));
        fields.push_back(peer_fp_field(id));
        net_record("adopt", fields);
    }

    // Queue our sealed advertisement before announcing the peer to interfaces. A listener may send
    // immediately from its peer_connected callback; preserving this order keeps transport setup
    // ahead of interface traffic on the authenticated stream.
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

void message_router::handle_advertise(const net_envelope& msg, const endpoint& from) {
    net_advertise infos;
    byte_reader reader(msg.payload.data(), msg.payload.size());
    if (!deserialize(reader, infos) || reader.remaining() != 0) {
        return;
    }
    // Ignore ourselves, a malformed advertisement, and instances of a different game.
    if (!peer_id_is_valid(infos.product_user_id) ||
        infos.product_user_id == product_user_id_ ||
        removed_peers_.count(infos.product_user_id) != 0) {
        return;
    }
    if (msg.source_id != infos.product_user_id || msg.dest_id.size() != 0 ||
        msg.game_id != game_id_ || infos.game_id != game_id_ || infos.tcp_port == 0) {
        return;
    }

    // An advertisement is a hint about where to look and nothing more. It cannot refresh a peer's
    // liveness -- that rests on frames the peer's key sealed -- and it cannot introduce anyone: all
    // it does is start a handshake that will decide for itself who is there.
    const std::map<std::string, peer>::iterator known = peers_.find(infos.product_user_id);
    if (known != peers_.end() && !is_silent(known->second)) {
        return;
    }

    // Both hear each other, so only the lower id dials, but a silent peer is dialed by who notices.
    if (product_user_id_ > infos.product_user_id && known == peers_.end()) {
        // It may have opened its port after our last one. The lower id never answers, so this ends.
        const std::vector<u8> datagram = discovery_datagram();
        udp_.send_to(datagram.data(), datagram.size(), from);
        return;
    }
    if (is_connecting_to(infos.product_user_id)) {
        return; // already on our way there
    }
    if (dialing_.size() >= max_dialing_peers ||
        handshaking_.size() >= max_handshaking_peers || peers_.size() >= max_live_peers) {
        net_reason("handshake", infos.product_user_id, "capacity", false, true);
        return;
    }

    if (global_tracer().enabled()) {
        std::vector<trace_field> fields;
        fields.push_back(peer_field(infos.product_user_id));
        fields.push_back(make_field(field_id::port, tv_uint(infos.tcp_port)));
        net_record("discover", fields);
    }

    if (!begin_dial(endpoint(from.ip, infos.tcp_port), infos.product_user_id)) {
        net_reason("handshake", infos.product_user_id, "dial_failed", false, true);
    }
}

void message_router::drop_peer(const std::string& id, bool notify, const char* reason) {
    std::map<std::string, peer>::iterator it = peers_.find(id);
    if (it == peers_.end()) {
        return;
    }

    // A failed write does not prove the receive queue was empty. Quarantine the transport from
    // further sends, then let drain_peers perform one bounded read/decode pass before retirement.
    // This also makes listener-triggered failures non-reentrant: no disconnect callback is emitted
    // synchronously from inside an ordinary-message callback.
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
        // Keep the retiring generation reserved throughout every disconnect listener. A listener
        // may tick the router recursively, but adopt_peer must not announce a replacement generation
        // before later listeners have observed this one's disconnect.
        const u64 notification_epoch = run_epoch_;
        try {
            dispatch_peer_event(message_type::peer_disconnected, id);
        } catch (...) {
            if (run_epoch_ == notification_epoch) {
                pending_peer_drops_.erase(id);
            }
            throw;
        }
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
    try {
        dispatch_peer_event(message_type::peer_disconnected, id);
    } catch (...) {
        if (run_epoch_ == notification_epoch) {
            pending_peer_drops_.erase(id);
        }
        throw;
    }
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

    // Publish every source count before any retirement can emit a lifecycle callback. A listener
    // handling an unrelated disconnect can therefore drop another source without overtaking that
    // source's accepted envelopes later in this vector.
    for (std::size_t i = 0; i < messages.size(); i++) {
        ++cached_peer_messages_[messages[i].source_id];
    }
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
            return;
        }
    }

    for (std::size_t i = 0; i < messages.size(); i++) {
        try {
            dispatch(messages[i]);
            if (run_epoch_ != drain_epoch) {
                return;
            }
            finish_cached_peer_message(messages[i].source_id);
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
    messages.clear();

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

void message_router::drain_datagrams() {
    u8 temp[udp_buffer_size];
    for (std::size_t received = 0; received < max_datagrams_per_tick; ++received) {
        endpoint from;
        const int count = udp_.recv_from(temp, sizeof(temp), from);
        if (count < 0 && udp_.last_error() == sock_error::would_block) {
            break;
        }
        // Empty, oversized, or an error left by an earlier send: the next datagram may be fine.
        if (count <= 0) {
            continue;
        }
        const std::size_t len = static_cast<std::size_t>(count);

        // A sealed datagram is P2P gameplay data, and the key that opens it is the only thing that
        // says who sent it.
        if (temp[0] == datagram_p2p) {
            handle_datagram(temp, len);
            if (!running_) {
                return;
            }
            continue;
        }
        if (temp[0] != datagram_discovery) {
            continue;
        }

        // Discovery is the only thing that arrives here in the clear, and it is believed about
        // nothing: all it can do is start a handshake that decides for itself who is there.
        byte_reader reader(temp + 1, len - 1);
        net_envelope msg;
        if (!deserialize(reader, msg) || reader.remaining() != 0) {
            continue;
        }
        if (msg.type_tag == static_cast<u16>(message_type::net_advertise)) {
            handle_advertise(msg, from);
        }
    }
}

void message_router::dispatch_peer_event(message_type type, const std::string& peer_id) {
    net_envelope event;
    event.type_tag = static_cast<u16>(type);
    event.source_id = peer_id;
    event.game_id = game_id_;
    // A peer arrives carrying the epic account id its key derives. An interface that keys on one --
    // Presence does, and so do Friends and UserInfo -- learns it here, from the key we authenticated,
    // rather than from a payload the peer wrote later and could have written anything into.
    const std::string epic_id = peer_epic_id(peer_id);
    event.payload.assign(epic_id.begin(), epic_id.end());
    dispatch(event);
}

void message_router::dispatch(const net_envelope& msg) {
    const u64 dispatch_epoch = run_epoch_;
    const message_type type = static_cast<message_type>(msg.type_tag);
    std::vector<listener_registration_ptr> listeners;
    {
        std::lock_guard<std::mutex> lock(listeners_mutex_);
        std::map<message_type, std::vector<listener_registration_ptr> >::iterator it =
            listeners_.find(type);
        if (it == listeners_.end()) {
            return;
        }
        listeners = it->second;
    }
    // Acquire a quiescence lease immediately before each callback, then call without holding the
    // registration lock. An earlier listener can retire a later one before its lease begins, and
    // unregister on another thread waits until an in-flight lease returns.
    for (std::size_t i = 0; i < listeners.size(); i++) {
        listener_registration_ptr registration = listeners[i];
        {
            std::lock_guard<std::mutex> lock(listeners_mutex_);
            if (registration->retired || registration->listener == 0) {
                continue;
            }
            ++registration->active_calls;
        }
        {
            listener_call_scope scope(this, registration.get());
            try {
                registration->listener->on_network_message(msg);
            } catch (...) {
                finish_listener_call(registration);
                throw;
            }
        }
        finish_listener_call(registration);
        // stop()+start() creates a new transport generation even when `running_` is true again.
        // Do not hand an old-generation envelope to later listeners from this stable snapshot.
        if (run_epoch_ != dispatch_epoch) {
            return;
        }
    }
}

} // namespace eosr
