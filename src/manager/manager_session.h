#ifndef EOSR_MANAGER_MANAGER_SESSION_H
#define EOSR_MANAGER_MANAGER_SESSION_H

#include <chrono>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "common/types.h"
#include "core/identity.h"
#include "net/peer_channel.h"
#include "platform/socket.h"

namespace eosr {

class peer_channel; // forward: the authenticated channel from eosr_mesh
class byte_reader;  // forward: the bounded wire decoder from common/byte_buffer.h

namespace manager {

// What a member tells the others about its game.
enum class launch_state : u8 {
    idle = 0,
    installed = 1,
    launching = 2,
    running = 3,
    exited = 4,
    launch_failed = 5
};

// The numbers are part of the wire format.
enum class session_msg : u8 {
    none = 0,
    hello = 1,        // on connect: display name, app id, token-proof echo, launch state
    state_update = 2, // on change: new launch state (+ optional reason code)
    keepalive = 3,    // a sealed no-op that refreshes liveness without a broadcast storm

    log_offer = 10,
    log_accept = 11,
    log_decline = 12,
    log_chunk = 13,
    log_complete = 14
};

// The port range is other than the game mesh's 55789 to 55798.
struct manager_session_config {
    std::string display_name;      // this tester's manager, shown in the roster
    std::string app_id;            // the app under test
    std::string session_token;     // shared code; empty -> defaults to app_id
    u16 session_port_first;        // UDP discovery slot range, first
    u16 session_port_last;         // UDP discovery slot range, last
    std::vector<u32> peer_addresses; // explicit IPv4 peers (host byte order) -- the "added IPs" case
    std::string identity_key_path;   // <manager-root>/manager-identity.key (per-manager, not a game key)

    // When false, logs are neither offered nor taken; the member still shows in the roster.
    bool log_sharing_enabled;
    // Empty means "received-logs" beside the identity key.
    std::string received_logs_dir;

    manager_session_config();
};

// One member of the session, keyed by the id its key derives -- never a self-asserted wire field.
struct session_member {
    std::string member_id;   // recomputed from the proven static key
    std::string display_name;
    std::string app_id;
    launch_state state;
    u16 reason_code;
    bool hello_seen;         // true once this member's session_hello has populated name/app
    std::chrono::steady_clock::time_point last_seen;

    session_member() : state(launch_state::idle), reason_code(0), hello_seen(false) {}
};

// The peer events are changes of the roster; the log events tell how a shared log gets on.
enum class session_event_type : u8 {
    peer_joined,
    peer_left,
    peer_state_changed,
    log_offer_received, // a peer offered us a log: content_id, log_size, log_label set
    log_received,       // a verified zip was saved: log_path set (also content_id/log_size/label)
    log_send_complete,  // our push to this peer finished and was acknowledged by log_complete send
    log_declined,       // a peer declined our offer
    log_save_failed     // a verified zip could not be written: log_path set
};

struct session_event {
    session_event_type type;
    session_member member; // a snapshot of the member as of the event (the other end for log events)
    // Populated only for the log_* event types; zero/empty otherwise.
    u32 content_id;
    u64 log_size;
    std::string log_label;
    std::string log_path; // where a received zip was saved, or could not be

    session_event() : type(session_event_type::peer_joined), content_id(0), log_size(0) {}
};

// The managers' own mesh: a member counts only by the key it proved, and only with the same token.
class manager_session {
public:
    manager_session();
    ~manager_session();

    manager_session(const manager_session&) = delete;
    manager_session& operator=(const manager_session&) = delete;

    void set_config(const manager_session_config& config);

    // False without an identity or when a socket fails.
    bool start();
    void stop();
    bool is_running() const { return running_; }

    // The id our key derives, and the one peers recompute for us. Empty before a successful start().
    const std::string& local_member_id() const { return local_member_id_; }

    // Never blocks.
    void tick();

    // A snapshot of every authenticated member.
    std::vector<session_member> roster() const;

    // Update our own launch state and broadcast a state_update to connected peers.
    void set_local_state(launch_state state, u16 reason_code = 0);
    launch_state local_state() const { return local_state_; }

    // Take the roster changes accumulated since the last call.
    std::vector<session_event> drain_events();

    // The caller has cleaned and zipped the bytes. False when they are none or too many, or sharing is off.
    bool share_log(const std::vector<u8>& zip_bytes, const std::string& content_label);

private:
    // The bytes themselves stand once, in `share_`.
    struct send_state {
        bool offered;
        bool accepted;
        bool complete;
        std::size_t sent;   // bytes of the current share already streamed to this peer
        u32 content_id;     // the share this state tracks; a stale id is ignored

        send_state() : offered(false), accepted(false), complete(false), sent(0),
                       content_id(0) {}
    };

    // Written to disk only when the size and the sha256 are right.
    struct recv_state {
        bool active;
        u32 content_id;
        std::string label;
        std::size_t total;
        std::vector<u8> bytes;   // reassembled so far, bounded by `total` <= max_share_bytes
        std::vector<u8> sha;     // expected sha256 (32 bytes) from the offer

        recv_state() : active(false), content_id(0), total(0) {}
    };

    // `outbox` holds what the socket would not take yet.
    struct peer {
        platform::socket connection;
        std::vector<u8> buffer;
        std::vector<u8> outbox;
        std::unique_ptr<peer_channel> channel;
        session_member member;
        send_state send;
        recv_state recv;
    };

    // The one active outbound share, held once and streamed to each accepting peer.
    struct outbound_share {
        bool active;
        u32 content_id;
        std::string label;
        std::vector<u8> bytes;
        std::vector<u8> sha; // sha256 of `bytes` (32 bytes)

        outbound_share() : active(false), content_id(0) {}
    };

    // A connection whose far end has not proved who it is yet: deliberately not a peer.
    struct handshaking_peer {
        platform::socket connection;
        std::vector<u8> buffer;
        std::vector<u8> outbox;
        std::unique_ptr<peer_channel> channel;
        std::string expected_id; // for a dial: who the advertisement promised would answer
        platform::endpoint remote;
        std::chrono::steady_clock::time_point started_at;
    };

    // A peer we are dialing; the non-blocking connect finishes on a later tick.
    struct dialing_peer {
        platform::socket connection;
        platform::endpoint address;
        std::string member_id;
        std::chrono::steady_clock::time_point started_at;
    };

    enum stream_health { stream_alive, stream_closed };

    bool load_or_mint_identity();
    bool open_discovery();
    bool open_listener();

    std::string id_of_key(const u8* public_key) const;
    bool is_connecting_to(const std::string& id) const;

    void advertise();
    void accept_peers();
    void finish_dialing();
    void drain_handshaking();
    void drain_peers();
    void expire_peers();
    void expire_handshaking();

    void handle_advertise(const u8* data, std::size_t len, const platform::endpoint& from);
    bool adopt_peer(const std::string& id, platform::socket connection,
                    std::unique_ptr<peer_channel> channel, const std::vector<u8>& leftover,
                    const std::vector<u8>& unsent);
    void drop_peer(const std::string& id, bool notify);

    // Build and send the two session messages over the sealed channel.
    void send_hello(peer& entry);
    void broadcast_state();
    void send_keepalive();

    // Decode one opened frame from `id` and apply it (roster/state/events).
    void handle_message(const std::string& id, const std::vector<u8>& plain);

    // The chunks go out from pump_transfers, as fast as each peer reads.
    void send_log_offer(peer& entry);
    void send_log_decision(peer& entry, bool accept, u32 content_id);
    void pump_transfers();
    void on_log_offer(peer& entry, byte_reader& reader);
    void on_log_decision(peer& entry, bool accept, byte_reader& reader);
    void on_log_chunk(peer& entry, byte_reader& reader);
    void on_log_complete(const std::string& id, peer& entry, byte_reader& reader);
    std::string received_logs_root() const;
    void emit_log(session_event_type type, const session_member& member, u32 content_id, u64 size,
                  const std::string& label, const std::string& path);

    stream_health read_stream(platform::socket& sock, std::vector<u8>& buffer);
    bool flush_outbox(platform::socket& connection, std::vector<u8>& outbox);
    bool queue_and_flush(peer& entry, const std::vector<u8>& framed);

    void emit(session_event_type type, const session_member& member);

    manager_session_config config_;

    // Our per-manager identity. The secret half proves it and never leaves the process.
    u8 static_priv_[profile_key_len];
    u8 static_pub_[profile_key_len];
    bool have_identity_;
    std::string local_member_id_;
    std::vector<u8> prologue_; // binds app id + session token into the handshake transcript

    launch_state local_state_;
    u16 local_reason_;

    platform::socket udp_;
    u16 session_port_;
    platform::socket listener_;
    u16 listen_port_;

    std::map<std::string, peer> peers_;
    std::vector<handshaking_peer> handshaking_;
    std::map<std::string, dialing_peer> dialing_;
    std::chrono::steady_clock::time_point last_advertise_;

    std::vector<session_event> events_;
    bool running_;

    outbound_share share_;
    u32 next_content_id_;
};

} // namespace manager
} // namespace eosr

#endif
