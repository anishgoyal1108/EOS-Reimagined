#ifndef EOSR_CONTROL_CONTROL_BROKER_H
#define EOSR_CONTROL_CONTROL_BROKER_H

#include <map>
#include <memory>
#include <string>
#include <vector>

#include "common/types.h"
#include "control/control_protocol.h"
#include "core/i_join_route.h"
#include "core/join_requests.h"
#include "platform/socket.h"

namespace eosr {

class sdk_settings;
class message_router;
class sdk_connect;

// The SDK side of the local control channel. It binds a loopback-only TCP listener on the first free
// port in a small range and, polled from EOS_Platform_Tick, accepts a companion connection, validates
// its versioned binary frames, and turns a "join" command into the ordinary join-accepted
// notification the game already registered. There is no worker thread: everything runs on the game's
// own tick, so the callback fires at the same point in the frame as every other EOS callback.
//
// It never binds 0.0.0.0, so no other machine on the LAN can drive local UI events, and it never
// carries the profile key. A companion can supply only an opaque candidate id, which the broker
// re-resolves to a currently-connected peer -- a stale, disconnected, or unknown candidate is refused.
// Spec: wiki/developers/internals/companion-client.qmd (Local control channel, Candidate model)
class control_broker {
public:
    control_broker(sdk_settings& settings, message_router& network, sdk_connect& connect,
                   i_join_route& lobby, i_join_route& sessions, i_join_route& presence);
    ~control_broker();

    control_broker(const control_broker&) = delete;
    control_broker& operator=(const control_broker&) = delete;

    // Bind the loopback listener and mint the per-run nonce. False if no port in the range is free
    // or a socket step fails; the platform logs and runs on without the companion surface.
    bool start();
    void stop();
    bool is_running() const { return running_; }

    // Accept new connections, drain and answer whatever arrived, and flush replies. Called once per
    // tick, after the network frame and before callbacks are delivered.
    void poll();

    u16 port() const { return port_; }
    u64 nonce() const { return nonce_; }

private:
    struct connection {
        platform::socket sock;
        std::vector<u8> inbuf;
        std::vector<u8> outbuf;
        bool dead;
        // A join or a room list holds the connection until its outcome is known.
        bool joining;
        bool listing;
        std::string join_peer;
        std::string join_room; // with named_route, the one room to join; empty takes any
        u8 named_route;
        u8 current_route;
        u64 requests[control::route_presence + 1]; // by route
        join_outcome fallback_outcome; // what the companion hears if no route raises the join
        connection()
            : dead(false), joining(false), listing(false), named_route(0), current_route(0),
              requests(), fallback_outcome(join_outcome::no_room) {}
    };

    void accept_connections();
    // Read, parse, and answer one connection's traffic. Sets c.dead if it should be dropped.
    void service(connection& c);
    // Dispatch one decoded frame, writing any response into c.outbuf. False means drop the connection.
    bool handle_frame(connection& c, const control::frame& frame);

    void write_hello(std::vector<u8>& out) const;
    void write_list(std::vector<u8>& out);
    void begin_join(connection& c, const std::vector<u8>& body);
    void ask_route(connection& c, u8 route);
    // Asks the lobby, the session, then the join string, until one raised the join in the game.
    void advance_join(connection& c);
    i_join_route& route_of(u8 route);
    void begin_rooms(connection& c, const std::vector<u8>& body);
    void advance_rooms(connection& c);
    void finish_join(connection& c, join_outcome outcome);
    void add_peer(connection& c, const std::vector<u8>& body);
    void remove_peer(connection& c, const std::vector<u8>& body);
    void answer(connection& c, u16 command, bool done, const std::string& message);
    void cancel(connection& c);

    // Assign or reuse an opaque candidate id for a currently-connected peer.
    std::string candidate_for_peer(const std::string& peer_id);
    // The peer a candidate id resolves to right now, or empty if unknown or no longer connected.
    std::string resolve_candidate(const std::string& candidate_id) const;
    std::string opaque_id(char kind);
    std::string room_token(u8 route, const room_summary& room);

    sdk_settings& settings_;
    message_router& network_;
    sdk_connect& connect_;
    i_join_route& lobby_;
    i_join_route& sessions_;
    i_join_route& presence_;

    platform::socket listener_;
    u16 port_;
    u64 nonce_;
    bool running_;

    std::vector<std::unique_ptr<connection> > connections_;
    // Opaque candidate id -> peer product user id, scoped to this run.
    std::map<std::string, std::string> candidates_;
    std::map<std::string, std::string> peer_to_candidate_;
    u64 next_candidate_;
    struct room_target {
        u8 route;
        std::string peer;
        std::string room_id;
    };
    std::map<std::string, room_target> rooms_;
};

} // namespace eosr

#endif
