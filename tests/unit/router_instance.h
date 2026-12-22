#ifndef EOSR_TESTS_ROUTER_INSTANCE_H
#define EOSR_TESTS_ROUTER_INSTANCE_H

#include <chrono>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "common/byte_buffer.h"
#include "core/i_run_network.h"
#include "net/message_router.h"
#include "net/messages.h"
#include "net/wire.h"
#include "platform/socket.h"

#include "doctest.h"
#include "fixed_profile.h"

namespace eosr {
namespace test {

const char* const game = "direct-game";

struct peer_events : i_run_network {
    std::vector<std::string> connected;
    std::vector<std::string> disconnected;
    std::vector<std::string> messages;
    std::string order; // one letter per event: c for connected, d for disconnected

    bool on_network_message(const net_envelope& msg) {
        if (msg.type_tag == static_cast<u16>(message_type::peer_connected)) {
            connected.push_back(msg.source_id);
            order += 'c';
        } else if (msg.type_tag == static_cast<u16>(message_type::peer_disconnected)) {
            disconnected.push_back(msg.source_id);
            order += 'd';
        } else {
            messages.push_back(msg.source_id);
        }
        return true;
    }
};

// One router with its events. Its broadcasts go to an address nobody listens on.
struct instance {
    peer_events events;
    message_router router;
    net_config config;

    instance(u8 seed, u16 discovery_port, u16 mesh_port, const std::string& product = game,
             const std::string& sandbox = "", const std::string& deployment = "") {
        identity profile;
        seed_profile(profile, seed);
        router.set_identity(profile, product, sandbox, deployment);
        config.discovery_port_first = discovery_port;
        config.discovery_port_last = static_cast<u16>(discovery_port + 1);
        config.broadcast_addresses.push_back(0x7f000101u); // 127.0.1.1
        config.mesh_port = mesh_port;
        router.register_listener(message_type::peer_connected, &events);
        router.register_listener(message_type::peer_disconnected, &events);
        router.register_listener(message_type::emu_infos_response, &events);
    }

    void dial(u16 port) {
        config.direct_peers.push_back(platform::endpoint(platform::ip_loopback, port));
    }

    bool start() {
        router.set_config(config);
        return router.start();
    }

    bool idle() const {
        return router.handshaking_peer_count() == 0 && router.dialing_peer_count() == 0;
    }
};

template <class predicate>
bool pump(instance& a, instance& b, predicate done, int max_ms) {
    const std::chrono::steady_clock::time_point deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(max_ms);
    while (!done() && std::chrono::steady_clock::now() < deadline) {
        a.router.cb_run_frame();
        b.router.cb_run_frame();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return done();
}

inline bool meshed(const instance& a, const instance& b) {
    return a.router.peer_count() == 1 && b.router.peer_count() == 1;
}

// Both hold the one connection, nothing else is open, and neither ever lost it.
inline bool settled(const instance& a, const instance& b) {
    return meshed(a, b) && a.idle() && b.idle() && a.events.connected.size() == 1 &&
           b.events.connected.size() == 1 && a.events.disconnected.empty() &&
           b.events.disconnected.empty();
}

inline bool send_hello(instance& from, const std::string& to) {
    emu_infos info;
    byte_writer payload;
    serialize(payload, info);
    net_envelope message;
    message.type_tag = static_cast<u16>(message_type::emu_infos_response);
    message.dest_id = to;
    message.payload = payload.data();
    return from.router.send(message);
}

// The discovery datagram of a game that answers to `id` and listens on `mesh_port`.
inline std::vector<u8> advertisement_of(const std::string& id, const std::string& game_id,
                                        u16 mesh_port) {
    net_advertise infos;
    infos.product_user_id = id;
    infos.game_id = game_id;
    infos.tcp_port = mesh_port;
    infos.udp_port = 1;
    byte_writer payload;
    serialize(payload, infos);
    net_envelope hint;
    hint.type_tag = static_cast<u16>(message_type::net_advertise);
    hint.source_id = id;
    hint.game_id = game_id;
    hint.payload = payload.data();
    byte_writer writer;
    serialize(writer, hint);
    std::vector<u8> datagram;
    datagram.push_back(0x01);
    datagram.insert(datagram.end(), writer.data().begin(), writer.data().end());
    return datagram;
}

inline std::chrono::milliseconds ms(int count) {
    return std::chrono::milliseconds(count);
}

inline bool open_listener(platform::socket& listener, int backlog, platform::endpoint& local) {
    return listener.open_tcp() && listener.set_listener_options() &&
           listener.bind(platform::endpoint(platform::ip_loopback, 0)) &&
           listener.local_endpoint(local) && listener.listen(backlog);
}

// Forwards TCP connections, and can stop carrying bytes in one direction without closing anything.
struct relay {
    struct link {
        platform::socket dialer;
        platform::socket target;
        std::vector<u8> to_dialer;
        std::vector<u8> to_target;
        bool dialer_deaf = false;
        bool target_deaf = false;
    };

    platform::socket listener;
    platform::endpoint local;
    u16 target_port;
    std::vector<link> links;

    explicit relay(u16 port) : target_port(port) {
        REQUIRE(open_listener(listener, 8, local));
        REQUIRE(listener.set_nonblocking(true));
    }

    static bool carry(platform::socket& from, platform::socket& to, std::vector<u8>& held) {
        u8 chunk[4096];
        const int count = from.recv(chunk, sizeof(chunk));
        if (count == 0 || (count < 0 && from.last_error() != platform::sock_error::would_block)) {
            return false;
        }
        held.insert(held.end(), chunk, chunk + (count > 0 ? count : 0));
        if (!held.empty()) {
            const int sent = to.send(held.data(), held.size());
            held.erase(held.begin(), held.begin() + (sent > 0 ? sent : 0));
        }
        return true;
    }

    void run() {
        link next;
        platform::endpoint from;
        while (listener.accept(next.dialer, from)) {
            REQUIRE(next.target.open_tcp());
            REQUIRE(next.target.connect(platform::endpoint(platform::ip_loopback, target_port)));
            REQUIRE(next.dialer.set_nonblocking(true));
            REQUIRE(next.target.set_nonblocking(true));
            links.push_back(std::move(next));
            next = link();
        }
        for (std::size_t i = 0; i < links.size();) {
            link& one = links[i];
            const bool open = (one.target_deaf || carry(one.dialer, one.target, one.to_target)) &&
                              (one.dialer_deaf || carry(one.target, one.dialer, one.to_dialer));
            if (open) {
                i++;
            } else {
                links.erase(links.begin() + i);
            }
        }
    }

    // The connections open now fail; later ones work.
    void deafen(bool dialer, bool target) {
        for (std::size_t i = 0; i < links.size(); i++) {
            links[i].dialer_deaf = dialer;
            links[i].target_deaf = target;
        }
    }
};

} // namespace test
} // namespace eosr

#endif
