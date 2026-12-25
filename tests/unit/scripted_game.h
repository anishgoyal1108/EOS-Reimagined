#ifndef EOSR_TESTS_SCRIPTED_GAME_H
#define EOSR_TESTS_SCRIPTED_GAME_H

#include "doctest.h"

#include <cstddef>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "common/byte_buffer.h"
#include "control/control_protocol.h"
#include "platform/socket.h"

namespace eosr {

// Answers each question at once with the body that the test has set for it, like a game that ticks often.
struct scripted_game {
    struct connection {
        platform::socket sock;
        std::vector<u8> inbuf;
        bool open = true;
    };

    struct network_use {
        network_use() { REQUIRE(platform::net_init()); }
        ~network_use() { platform::net_shutdown(); }
    };

    network_use network_in_use; // first, for the sockets below need it until they are closed
    platform::socket listener;
    platform::endpoint local;
    std::vector<std::unique_ptr<connection> > connections;
    std::map<u16, std::vector<u8> > answers;
    std::map<u16, int> asked;
    std::map<u16, std::string> subjects;
    std::vector<std::string> added; // every address of cmd_add_peer, in turn
    u64 nonce = 7;

    scripted_game() {
        REQUIRE((listener.open_tcp() && listener.set_listener_options() &&
                 listener.bind(platform::endpoint(platform::ip_loopback, 0)) && listener.local_endpoint(local) &&
                 listener.listen(16) && listener.set_nonblocking(true)));
        greet("product", "me");
        candidates(std::vector<std::string>());
        rooms(byte_writer(), 0);
        network(7777, byte_writer(), 0);
    }

    void greet(const std::string& product, const std::string& name) {
        byte_writer body;
        body.put_string(product);
        body.put_string("puid");
        body.put_string("eaid");
        body.put_string(name);
        body.put_u64(nonce);
        body.put_var(0);
        answers[control::cmd_hello] = body.data();
    }

    // Player n has the candidate id c<n> and the product user id 0123456789<n>.
    void candidates(const std::vector<std::string>& names) {
        byte_writer body;
        body.put_var(names.size());
        for (std::size_t i = 0; i < names.size(); i++) {
            body.put_string("c" + std::to_string(i));
            body.put_string("0123456789" + std::to_string(i));
            body.put_string("eaid");
            body.put_string(names[i]);
            body.put_u8(control::route_lobby);
        }
        answers[control::cmd_list] = body.data();
    }

    void rooms(const byte_writer& rows, u64 count, u64 total = 0, u64 silent = 0) {
        byte_writer body;
        body.put_var(silent);
        body.put_var(total != 0 ? total : count);
        body.put_var(count);
        append(body, rows);
        answers[control::cmd_rooms] = body.data();
    }

    void network(u16 port, const byte_writer& rows, u64 count) {
        byte_writer body;
        body.put_u16(port);
        body.put_var(count);
        append(body, rows);
        answers[control::cmd_network] = body.data();
    }

    void act(u16 command, bool done, const std::string& message) {
        byte_writer body;
        body.put_u8(done ? 1 : 0);
        body.put_string(message);
        answers[command] = body.data();
    }

    static void append(byte_writer& body, const byte_writer& rows) {
        for (std::size_t i = 0; i < rows.size(); i++) {
            body.put_u8(rows.data()[i]);
        }
    }

    void tick() {
        while (true) {
            std::unique_ptr<connection> next(new connection());
            platform::endpoint from;
            if (!listener.accept(next->sock, from)) {
                break;
            }
            REQUIRE(next->sock.set_nonblocking(true));
            connections.push_back(std::move(next));
        }
        for (std::size_t i = connections.size(); i-- > 0;) {
            serve(*connections[i]);
            if (!connections[i]->open) {
                connections.erase(connections.begin() + static_cast<std::ptrdiff_t>(i));
            }
        }
    }

    void serve(connection& c) {
        u8 chunk[512];
        const int count = c.sock.recv(chunk, sizeof(chunk));
        if (count == 0) {
            c.open = false;
            return;
        }
        if (count > 0) {
            c.inbuf.insert(c.inbuf.end(), chunk, chunk + count);
        }
        control::frame frame;
        while (control::decode_frame(c.inbuf, frame) == control::parse_ok) {
            asked[frame.command]++;
            byte_reader(frame.body.data(), frame.body.size()).get_string(subjects[frame.command]);
            if (frame.command == control::cmd_add_peer) {
                added.push_back(subjects[frame.command]);
            }
            // As the library does with a command it does not know.
            const bool known = answers.find(frame.command) != answers.end();
            byte_writer unknown;
            unknown.put_string("unknown command");
            std::vector<u8> framed;
            control::encode_frame(framed, known ? frame.command : static_cast<u16>(control::cmd_error),
                                  nonce, known ? answers[frame.command] : unknown.data());
            REQUIRE(c.sock.send(framed.data(), framed.size()) == static_cast<int>(framed.size()));
            c.open = known;
        }
    }
};

inline void put_room(byte_writer& rows, const std::string& id, u8 route, const std::string& candidate,
              const std::string& host, const std::string& bucket, u32 players, u32 seats) {
    rows.put_string(id);
    rows.put_u8(route);
    rows.put_string(candidate);
    rows.put_string(host);
    rows.put_string(bucket);
    rows.put_u32(players);
    rows.put_u32(seats);
    rows.put_u8(0);
}

inline void put_dialed(byte_writer& rows, const std::string& address, const std::string& candidate,
                u8 flags) {
    rows.put_string(address);
    rows.put_string(candidate);
    rows.put_u8(flags);
}

} // namespace eosr

#endif
