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

// Each instance binds one port of the range and advertises to all of them, so local copies meet.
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

enum class peer_change { done, already_listed, list_full, unknown_peer, not_running };

// Only a peer that proved its key in the handshake is in the mesh; a discovery datagram is just a hint.
class message_router {
public:
    typedef std::function<bool(const net_envelope&, const std::vector<u8>&)>
        test_outbound_transport;

    message_router();
    ~message_router();

    message_router(const message_router&) = delete;
    message_router& operator=(const message_router&) = delete;

    // Call before start. Our id comes from the key, by the formula every peer applies to it.
    void set_identity(const identity& profile, const std::string& product_id,
                      const std::string& sandbox_id, const std::string& deployment_id);
    void set_config(const net_config& config);
    std::chrono::milliseconds peer_timeout() const { return config_.peer_timeout; }

    // False without a profile key, without a free discovery port, or when a socket fails.
    bool start();
    void stop();
    bool is_running() const { return running_; }

    // The id our key derives, and the one peers will recompute for us.
    const std::string& product_user_id() const { return product_user_id_; }
    u16 discovery_port() const { return discovery_port_; }
    u16 mesh_port() const { return mesh_port_; }

    void register_listener(message_type type, i_run_network* listener);
    void unregister_listener(message_type type, i_run_network* listener);

    // An empty dest_id goes to every peer, but never back to us.
    bool send(const net_envelope& msg);

    // For an interface that can hold no more for this peer; the disconnect comes in its normal order.
    void disconnect_peer_for_backpressure(const std::string& peer_id);

    // Changes to the peers while running; they last until the next start.
    peer_change add_direct_peer(const platform::endpoint& address);
    peer_change remove_direct_peer(const platform::endpoint& address);
    // Disconnects a peer and keeps it out, also when it advertises or dials us.
    peer_change remove_peer(const std::string& id);
    peer_change readmit_peer(const std::string& id);

    struct dialed_address {
        platform::endpoint address;
        std::string peer_id; // empty while the peer that answers there is not connected
        bool added;          // by add_direct_peer, not by the configuration
        bool own;
    };
    std::vector<dialed_address> dialed_addresses() const;

    // For tests: gets the serialized bytes in place of the sockets. Set it only while the router is stopped.
    void set_test_outbound_transport(const test_outbound_transport& transport) {
        test_outbound_transport_ = transport;
    }

    // Takes the same way as a message from a peer.
    bool send_to_self(const net_envelope& msg);

    // False until the peer has told us its datagram port; the caller then uses the mesh.
    bool send_datagram(const std::string& peer_id, const std::vector<u8>& payload);

    // The product user ids of every authenticated peer in the mesh.
    std::vector<std::string> peer_ids() const;

    // Empty for no such peer. It comes from the key the peer proved, never from what it sends.
    std::string peer_epic_id(const std::string& peer_id) const;

    // Above zero while a peer reads more slowly than we send.
    std::size_t pending_output_bytes() const;

    // Bounded-state diagnostics used by endurance and adversarial tests.
    std::size_t peer_count() const { return peers_.size(); }
    std::size_t handshaking_peer_count() const { return handshaking_.size(); }
    std::size_t dialing_peer_count() const { return dialing_.size(); }
    static std::size_t peer_capacity();
    static std::size_t aggregate_output_capacity();
    static std::size_t stream_frame_capacity_per_tick();

    // Shows whether a game's unreliable packets really go as datagrams.
    u64 datagrams_sent() const { return datagrams_sent_; }
    u64 datagrams_received() const { return datagrams_received_; }

    // Once per tick.
    void cb_run_frame();
    // For a frame that a log callback left for good; what it had read and not told yet is lost.
    void finish_abandoned_frame();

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

    // `outbox` keeps what the socket would not take: half a frame lost would break the peer's stream.
    struct peer {
        platform::socket connection;
        std::vector<u8> buffer;
        std::vector<u8> outbox;
        std::unique_ptr<peer_channel> channel;
        // The epic account id this peer's key derives. Computed once, when the key is proved.
        std::string epic_id;
        // Port zero until the peer has told us its port; its datagrams take the mesh until then.
        platform::endpoint datagram_addr;
        std::chrono::steady_clock::time_point last_seen;
    };

    // Kept until every message already taken from the peer is dispatched, so the disconnect comes last.
    struct pending_peer_drop {
        pending_peer_drop() : notify(false), retired(false), receive_done(false) {}

        bool notify;
        bool retired;
        bool receive_done;
        std::string reason;
    };

    // Not in the peer table and seen by no interface until the handshake says who it is.
    struct handshaking_peer {
        platform::socket connection;
        std::vector<u8> buffer;
        std::vector<u8> outbox;
        std::unique_ptr<peer_channel> channel;
        // The id the advertisement promised; the connection is dropped when the key proves another one.
        std::string expected_id;
        // The id the far end's key derives, once the handshake has proved it.
        std::string proved_id;
        // Dialed from the configured addresses, so nobody promised an id.
        bool direct = false;
        // After the handshake this is where the peer's datagrams go.
        platform::endpoint remote;
        std::chrono::steady_clock::time_point started_at;
        // Set once only an older connection of the same peer keeps this one from being adopted.
        std::chrono::steady_clock::time_point waiting_since;
    };

    // The connect goes on in the background, so the game never waits in it.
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
    struct dead_peer {
        std::string id;
        std::string reason;
    };
    void receive_from_peers(const std::vector<std::string>& ids,
                            std::vector<net_envelope>& messages, std::vector<dead_peer>& dead);
    // These two return false when a listener stopped or restarted the router.
    bool retire_dead_peers(const std::vector<dead_peer>& dead, u64 drain_epoch);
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

    // Refused when the id is connected already, even though the new connection proved the same key.
    bool adopt_peer(const std::string& id, platform::socket connection,
                    std::unique_ptr<peer_channel> channel, const platform::endpoint& remote,
                    const std::vector<u8>& leftover, const std::vector<u8>& unsent);
    // Tell a peer who we are and where to aim its datagrams, over the sealed mesh.
    queue_result announce_to(const std::string& id);
    // A peer's sealed advertisement is where we learn its datagram port.
    bool learn_datagram_port(const std::string& peer_id, const net_envelope& msg);
    // Delivered as the same p2p_data envelope the mesh would have carried.
    void handle_datagram(const u8* data, std::size_t len);
    // False for another game or for another peer's envelope.
    bool accept_inbound(const net_envelope& msg) const;
    // `reason` is the trace code. The peer is read once more before it is retired.
    void drop_peer(const std::string& id, bool notify, const char* reason);
    void retire_peer(const std::string& id, bool notify, const char* reason);
    // Close every live peer in order: closing over unread input resets the stream and loses sent frames.
    void finish_peer_streams();
    bool peer_drop_pending(const std::string& id) const;
    void finish_cached_peer_message(const std::string& id);
    void expire_peers();
    void expire_handshaking();

    bool has_buffered_frame_work(const std::vector<u8>& buffer) const;
    // What the bytes mean is the caller's business.
    stream_health read_stream(platform::socket& sock, std::vector<u8>& buffer);

    void dispatch(const net_envelope& msg);
    void dispatch_peer_event(message_type type, const std::string& peer_id);
    std::size_t active_listener_calls_here(
        const listener_registration_ptr& registration) const;
    void finish_listener_call(const listener_registration_ptr& registration);
    void retire_all_listeners();

    // Tells a full queue from a broken connection.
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

    // Shared, so an unregister on another thread can wait for a call that is still running.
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
