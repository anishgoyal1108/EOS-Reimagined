#ifndef EOSR_NET_MESSAGE_ROUTER_H
#define EOSR_NET_MESSAGE_ROUTER_H

#include <chrono>
#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "common/types.h"
#include "core/i_run_network.h"
#include "core/identity.h"
#include "net/messages.h"
#include "net/peer_channel.h"
#include "platform/socket.h"

namespace eosr {

// Where discovery looks for peers. Every instance binds one port out of the range and advertises
// to all of them, so several instances on one machine each get a slot and still find each other:
// that is what makes two local copies of a game see one another. Tests inject a private range and
// a loopback-only address list so they never touch the real network.
// Spec: UDP discovery (wiki/developers/internals/protocol.qmd)
struct net_config {
    u16 discovery_port_first;
    u16 discovery_port_last;
    // Where advertisements are sent. Empty means "ask the platform for every broadcast address".
    std::vector<u32> broadcast_addresses;
    // Optional unicast bootstrap addresses. They use the same discovery-port range as broadcasts.
    std::vector<u32> peer_seed_addresses;
    // Mesh addresses to dial without any discovery.
    std::vector<platform::endpoint> direct_peers;
    // The TCP port of our mesh listener; 0 takes any free one.
    u16 mesh_port;
    // How long a silent peer stays. A game that loads a level may not tick for 10 to 20 seconds.
    std::chrono::milliseconds peer_timeout;
    // How long a connect may take, and how long its far end then has to prove who it is.
    std::chrono::milliseconds dial_timeout;
    std::chrono::milliseconds handshake_timeout;
    // How long a peer has to be silent before a new connection that proves its key replaces it.
    std::chrono::milliseconds replace_after = std::chrono::milliseconds(10000);

    net_config();
};

// Moves envelopes between this instance and its peers, and hands each decoded envelope to the
// interface that registered for its type.
//
// Discovery is a UDP advertisement broadcast on a timer. An advertisement is only ever a hint: it
// says where to look, and it is believed about nothing else. A peer that answers there runs a Noise
// handshake first, and only when that completes -- proving it holds the key its identity is derived
// from -- does it become a peer at all. Every frame afterwards is sealed under that handshake, so a
// frame cannot be forged, replayed, reordered, or read off the wire. Locally-originated envelopes
// go through a loopback self-pipe, in the clear, so they take the same decode-and-dispatch path
// without pretending to be a peer. A peer appearing or timing out is dispatched to the interfaces
// as a synthetic peer_connected / peer_disconnected envelope.
// Spec: Network (wiki/developers/internals/protocol.qmd), authenticated mesh (wiki/developers/internals/adr/0001)
enum class peer_change { done, already_listed, list_full, unknown_peer, not_running };

class message_router {
public:
    typedef std::function<bool(const net_envelope&, const std::vector<u8>&)>
        test_outbound_transport;

    message_router();
    ~message_router();

    message_router(const message_router&) = delete;
    message_router& operator=(const message_router&) = delete;

    // Who we are on the mesh. The profile's key is what proves this identity to a peer, and what a
    // peer's key proves to us: we recompute the id it answers to rather than believe the one it
    // claims. The title is bound into every handshake, so an instance of another game cannot finish
    // one. Our own id is derived here by the same formula a peer will use on us -- there is no other
    // id we could answer to. Set before start.
    void set_identity(const identity& profile, const std::string& product_id,
                      const std::string& sandbox_id, const std::string& deployment_id);
    void set_config(const net_config& config);
    std::chrono::milliseconds peer_timeout() const { return config_.peer_timeout; }

    // Bind a discovery slot, open the mesh listener, and establish the loopback self-pipe.
    // Returns false without a profile key, if no discovery port in the range is free, or if a
    // socket step fails.
    bool start();
    void stop();
    bool is_running() const { return running_; }

    // The id our key derives, and the one peers will recompute for us.
    const std::string& product_user_id() const { return product_user_id_; }
    u16 discovery_port() const { return discovery_port_; }
    u16 mesh_port() const { return mesh_port_; }

    void register_listener(message_type type, i_run_network* listener);
    void unregister_listener(message_type type, i_run_network* listener);

    // Route an envelope: an empty dest_id goes to every peer, otherwise to that one peer. Each peer
    // gets its own sealed copy -- they hold different keys -- so one set of bytes never goes to two.
    // The envelope is not looped back to us; use send_to_self for that.
    bool send(const net_envelope& msg);

    // Fail closed when an interface cannot retain an authoritative publication within its own
    // hard bounds. Retirement is deferred through the normal ordered peer_disconnected path.
    void disconnect_peer_for_backpressure(const std::string& peer_id);

    // Changes to the peers while running; they last until the next start.
    peer_change add_direct_peer(const platform::endpoint& address);
    peer_change remove_direct_peer(const platform::endpoint& address);
    // Disconnects a peer and keeps it out, also when it advertises or dials us.
    peer_change remove_peer(const std::string& id);
    peer_change readmit_peer(const std::string& id);

    // Replace the socket path in deterministic unit tests after the envelope has passed the
    // router's real serialization/size gate. The callback receives those exact serialized bytes;
    // an empty function restores the production transport. Configure only while the router is
    // stopped and no frame callback is running.
    void set_test_outbound_transport(const test_outbound_transport& transport) {
        test_outbound_transport_ = transport;
    }

    // Deliver an envelope to ourselves through the self-pipe, so locally-originated messages
    // flow through the same decode-and-dispatch path as messages from peers.
    bool send_to_self(const net_envelope& msg);

    // Send a P2P payload to `peer` as a datagram: sealed, but unreliable and unordered, and it may
    // simply not arrive. That is the point. A game that asks for an unreliable packet is also saying
    // it does not want the next one stuck behind this one, and a reliable stream cannot promise
    // that -- one lost segment there holds up every packet after it, including the ones that were
    // still perfectly good.
    //
    // False when we do not yet know where to aim a datagram at this peer, which is a moment that
    // exists between meeting a peer and its first sealed advertisement. The caller falls back to the
    // mesh, so the packet still arrives; it is only its unreliability that is briefly unavailable.
    bool send_datagram(const std::string& peer_id, const std::vector<u8>& payload);

    // The product user ids of every authenticated peer in the mesh.
    std::vector<std::string> peer_ids() const;

    // The epic account id a peer's key derives, or empty if we have no such peer. It is recomputed
    // from the static key the handshake proved, exactly as the product user id is, so it is not a
    // claim a peer makes -- it is the one identity that key can have. An interface that keys on an
    // epic account id asks here rather than believing a payload.
    std::string peer_epic_id(const std::string& peer_id) const;

    // Bytes we are holding for peers whose send buffer was full. Non-zero means we are under
    // backpressure right now.
    std::size_t pending_output_bytes() const;

    // Bounded-state diagnostics used by endurance and adversarial tests.
    std::size_t peer_count() const { return peers_.size(); }
    std::size_t handshaking_peer_count() const { return handshaking_.size(); }
    std::size_t dialing_peer_count() const { return dialing_.size(); }
    static std::size_t peer_capacity();
    static std::size_t handshaking_peer_capacity();
    static std::size_t dialing_peer_capacity();
    static std::size_t aggregate_output_capacity();
    static std::size_t stream_frame_capacity_per_tick();

    // How much P2P traffic actually took the datagram path. A game whose unreliable packets are all
    // arriving over the mesh is a game whose reliability setting is not doing anything, and that is
    // worth being able to see rather than infer.
    u64 datagrams_sent() const { return datagrams_sent_; }
    u64 datagrams_received() const { return datagrams_received_; }

    // Drain the ready sockets, advertise if it is time, drop timed-out peers, and dispatch
    // whatever decoded. Called once per tick.
    void cb_run_frame();

private:
    struct listener_registration {
        listener_registration(message_type type_value, i_run_network* listener_value)
            : type(type_value), listener(listener_value), retired(false), active_calls(0) {
        }

        message_type type;
        i_run_network* listener;
        bool retired;
        std::size_t active_calls;
        std::condition_variable idle;
    };

    typedef std::shared_ptr<listener_registration> listener_registration_ptr;

    // One authenticated peer. `outbox` holds bytes the socket would not take yet: a send that fills
    // the kernel buffer is backpressure, not a dead peer, and abandoning a half-written frame
    // would desynchronize the peer's stream. We keep the remainder and push it out as the socket
    // drains. `channel` is the only thing that turns an envelope into bytes for this peer.
    struct peer {
        platform::socket connection;
        std::vector<u8> buffer;
        std::vector<u8> outbox;
        std::unique_ptr<peer_channel> channel;
        // The epic account id this peer's key derives. Computed once, when the key is proved.
        std::string epic_id;
        // Where this peer's datagrams go. The address comes from the connection whose handshake
        // authenticated it; the port comes from a sealed advertisement it sent us. Port zero means
        // it has not told us yet, and datagrams take the mesh until it does.
        platform::endpoint datagram_addr;
        std::chrono::steady_clock::time_point last_seen;
    };

    // A transport failure first becomes a pending drop so one bounded receive pass can preserve
    // final inbound frames. Once the peer is retired, its disconnect notification remains here
    // until every envelope already accepted from that source has finished dispatching.
    struct pending_peer_drop {
        pending_peer_drop() : notify(false), retired(false), receive_done(false) {}

        bool notify;
        bool retired;
        bool receive_done;
        std::string reason;
    };

    // A connection whose far end has not proved who it is yet. It is deliberately not a peer: an
    // unauthenticated socket has no identity to key it by, so it waits here -- out of the peer
    // table, invisible to every interface -- until the handshake says who it is.
    struct handshaking_peer {
        platform::socket connection;
        std::vector<u8> buffer;
        std::vector<u8> outbox;
        std::unique_ptr<peer_channel> channel;
        // For a connection we dialed: the id the advertisement promised would answer. The key has
        // the last word. If it derives a different id, the advertisement was not telling the truth
        // about who lives at that address, and we want no part of the connection.
        std::string expected_id;
        // The id the far end's key derives, once the handshake has proved it.
        std::string proved_id;
        // Dialed from the configured addresses, so nobody promised an id.
        bool direct = false;
        // The far end of this connection. Once the handshake authenticates it, this is the address
        // its datagrams may be sent to -- nobody without the key could have been on the other end.
        platform::endpoint remote;
        std::chrono::steady_clock::time_point started_at;
        // Set once only an older connection of the same peer keeps this one from being adopted.
        std::chrono::steady_clock::time_point waiting_since;
    };

    // A peer we are dialing. The socket is non-blocking, so the connect is still in flight and we
    // finish it on a later tick rather than stalling the game inside connect().
    struct dialing_peer {
        platform::socket connection;
        platform::endpoint address;
        std::string expected_id; // empty for a direct dial
        std::chrono::steady_clock::time_point started_at;
    };

    // A configured mesh address, dialed again whenever the peer that answers there is not connected.
    struct direct_peer {
        platform::endpoint address;
        std::string proved_id;
        bool own_address = false;
        bool readmits = false; // added while running, so a removed peer that answers here is let in
        bool failure_recorded = false;
        std::chrono::steady_clock::time_point last_attempt;
    };

    // What a read told us about the far end.
    enum stream_health {
        stream_alive,  // nothing more to read for now
        stream_closed  // the peer hung up or the connection failed
    };

    // What pulling one frame off a stream found.
    enum frame_state {
        frame_none,    // not a whole frame yet
        frame_ready,   // one frame taken
        frame_refused  // the peer declared a frame we will not buffer
    };

    enum queue_result {
        queue_ok,
        queue_rejected,
        queue_socket_failed
    };

    bool open_discovery();
    bool open_mesh();
    bool listen_on_mesh_port(u16 port);
    bool open_self_pipe();

    void advertise();
    // Who we are, where our mesh listens, and where our datagrams should be sent.
    net_envelope self_advertisement() const;
    std::vector<u8> discovery_datagram() const;
    void accept_peers();
    void dial_direct_peers();
    // Start a non-blocking dial. An empty expected_id makes it a direct one.
    bool begin_dial(const platform::endpoint& address, const std::string& expected_id);
    void finish_dialing();
    void start_handshake(dialing_peer dialed);
    // Trace a failed dial or handshake. A direct peer that keeps failing is traced once.
    void record_connect_failure(const std::string& expected_id, const platform::endpoint& address,
                                bool direct, const char* reason);
    direct_peer* find_direct_peer(const platform::endpoint& address);
    void stop_dialing_directly(const platform::endpoint& address);
    bool is_dialing_directly(const platform::endpoint& address) const;
    void drain_handshaking();
    void read_handshake_frames(handshaking_peer& entry, bool& failed, const char*& failure_reason);
    // False when the connection must go: it is our own, or its peer was removed.
    bool admit_proved_id(handshaking_peer& entry, const std::string& proved);
    void drain_peers(const std::vector<std::string>& ids);
    void receive_from_peers(const std::vector<std::string>& ids,
                            std::vector<net_envelope>& messages, std::vector<std::string>& dead,
                            std::vector<std::string>& drop_reasons);
    // These two return false when a listener stopped or restarted the router.
    bool retire_dead_peers(const std::vector<std::string>& dead,
                           const std::vector<std::string>& drop_reasons, u64 drain_epoch);
    bool dispatch_cached_messages(const std::vector<net_envelope>& messages, u64 drain_epoch);
    void drain_self_pipe(std::vector<net_envelope>& messages, u64 drain_epoch);
    void drain_datagrams();
    void handle_advertise(const net_envelope& msg, const platform::endpoint& from);

    // The id a static public key certifies, by the same formula every peer applies to ours.
    std::string id_of_key(const u8* public_key) const;
    // Are we already on our way to this peer, dialing it or shaking hands with it?
    bool is_connecting_to(const std::string& id) const;
    // Nothing heard for `replace_after`, and nothing waiting to be read either.
    bool is_silent(peer& entry) const;
    bool must_wait_for_older(handshaking_peer& entry) const;

    // Bring an authenticated connection into the mesh under the id its key derived. Refuses -- and
    // drops the connection -- when that id is already connected, so a second socket cannot take over
    // an established peer's identity even if it does hold the key.
    bool adopt_peer(const std::string& id, platform::socket connection,
                    std::unique_ptr<peer_channel> channel, const platform::endpoint& remote,
                    const std::vector<u8>& leftover, const std::vector<u8>& unsent);
    // Tell a peer who we are and where to aim its datagrams, over the sealed mesh.
    queue_result announce_to(const std::string& id);
    // A peer's sealed advertisement is where we learn its datagram port.
    bool learn_datagram_port(const std::string& peer_id, const net_envelope& msg);
    // Take one sealed datagram apart: find whose key it is tagged for, open it, and deliver it as
    // the same p2p_data envelope the mesh would have carried.
    void handle_datagram(const u8* data, std::size_t len);
    // Whether an inbound frame from a meshed peer is one we should deliver: not for a different
    // game, and not addressed to a peer other than us.
    bool accept_inbound(const net_envelope& msg) const;
    // Schedule a terminal peer for one last bounded receive pass. `reason` is the stable trace code
    // for why the mesh lost it. Retirement and notification are separate so cached source messages
    // can never be overtaken by peer_disconnected under listener reentrancy.
    void drop_peer(const std::string& id, bool notify, const char* reason);
    void retire_peer(const std::string& id, bool notify, const char* reason);
    // Close every live peer in order: closing over unread input resets the stream and loses sent frames.
    void finish_peer_streams();
    bool peer_drop_pending(const std::string& id) const;
    void finish_cached_peer_message(const std::string& id);
    void expire_peers();
    void expire_handshaking();

    // Pull one whole [u32 BE length][body] frame off the front of `buffer`.
    frame_state take_frame(std::vector<u8>& buffer, std::vector<u8>& body) const;
    bool has_buffered_frame_work(const std::vector<u8>& buffer) const;
    // Read whatever the socket has into `buffer`. What the bytes mean is the caller's business: a
    // handshaking connection reads them as handshake messages, an established one as sealed frames.
    stream_health read_stream(platform::socket& sock, std::vector<u8>& buffer);

    bool seal_frame(peer_channel& channel, const std::vector<u8>& plain,
                    std::vector<u8>& framed) const;
    void dispatch(const net_envelope& msg);
    void dispatch_peer_event(message_type type, const std::string& peer_id);
    std::size_t active_listener_calls_here(
        const listener_registration_ptr& registration) const;
    void finish_listener_call(const listener_registration_ptr& registration);
    void retire_all_listeners();

    // Queue `framed` within the per-peer and aggregate bounds, then offer one bounded flush. The
    // result distinguishes capacity rejection from a genuinely broken connection.
    queue_result queue_and_flush(peer& entry, const std::vector<u8>& framed);
    bool can_queue_output(std::size_t current, std::size_t added,
                          std::size_t per_connection_limit) const;
    bool flush_outbox(platform::socket& connection, std::vector<u8>& outbox);
    // Flush what the peer is owed and, once nothing is left, shut our side. False if the stream broke.
    bool finish_sending(peer& entry, bool& unsent);
    // Read and drop what has arrived. False once the peer has closed or the connection failed.
    bool discard_input(platform::socket& connection);
    bool flush_self_outbox();

    net_config config_;
    std::string product_user_id_;
    std::string game_id_;
    std::string sandbox_id_;
    std::string deployment_id_;

    // Our profile key: the secret half proves this identity to a peer, and never leaves the process.
    u8 static_priv_[profile_key_len];
    u8 static_pub_[profile_key_len];
    bool have_profile_;
    std::vector<u8> prologue_;

    platform::socket udp_;
    u16 discovery_port_;
    platform::socket mesh_;
    u16 mesh_port_;
    platform::socket self_send_;
    platform::socket self_recv_;
    std::vector<u8> self_buffer_;
    std::vector<u8> self_outbox_;

    // Peers are keyed by product user id. A peer is only ever in the mesh once.
    std::map<std::string, peer> peers_;
    std::map<std::string, pending_peer_drop> pending_peer_drops_;
    std::map<std::string, std::size_t> cached_peer_messages_;
    std::vector<handshaking_peer> handshaking_;
    std::vector<dialing_peer> dialing_;
    std::vector<direct_peer> direct_peers_;
    std::set<std::string> removed_peers_;
    std::chrono::steady_clock::time_point last_advertise_;

    // Registrations carry retirement/active-call state so dispatch never calls user-owned
    // listeners under the container lock and unregister can wait until an in-flight callback
    // returns. The listener itself remains non-owning.
    std::map<message_type, std::vector<listener_registration_ptr> > listeners_;
    mutable std::mutex listeners_mutex_;
    test_outbound_transport test_outbound_transport_;
    u64 datagrams_sent_;
    u64 datagrams_received_;
    u64 run_epoch_;
    bool draining_peers_;
    bool running_;
};

} // namespace eosr

#endif
