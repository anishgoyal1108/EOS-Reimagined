#ifndef EOSR_CONTROL_CONTROL_CLIENT_H
#define EOSR_CONTROL_CONTROL_CLIENT_H

#include <chrono>
#include <string>
#include <vector>

#include "common/types.h"
#include "control/control_protocol.h"
#include "platform/socket.h"

namespace eosr {

class byte_reader;

namespace control {

struct instance_info {
    u16 port = 0;
    std::string product;
    std::string local_puid;
    std::string local_eaid;
    std::string display_name;
    u64 nonce = 0;
    std::vector<u8> routes;
};

struct candidate_info {
    std::string candidate_id;
    std::string peer_puid;
    std::string peer_eaid;
    std::string display_name;
    u8 route = 0;
};

struct room_info {
    std::string room_id;
    u8 route = 0;
    std::string candidate_id;
    std::string host_name;
    std::string bucket;
    u32 players = 0;
    u32 max_players = 0;
    u8 permission = 0;
};

struct room_list {
    u64 silent = 0; // players that did not answer the game
    u64 total = 0;  // more than rooms.size() if the game cut the list
    std::vector<room_info> rooms;
};

struct dialed_address {
    std::string address;
    std::string candidate_id; // empty while nobody there is connected
    u8 flags = 0;             // of dialed_flag
};

struct network_info {
    u16 mesh_port = 0; // 0 while the game's network is off
    std::vector<dialed_address> dialed;
};

struct request_limits {
    std::chrono::milliseconds connect{2000};
    std::chrono::milliseconds hello{2000};
    std::chrono::milliseconds list{2000};
    std::chrono::milliseconds action{12000}; // the library waits up to 5 seconds twice: lobby, session
};

enum class request_state {
    idle,
    connecting,
    greeting,
    asking,
    answered,
    unreachable, // nothing took the connection
    no_hello,    // something took it, but no game answered in time
    no_answer    // the game stayed silent or refused; message() may tell why
};

// One question to one game, on a connection of its own. No call waits, so a window may poll from a timer.
class control_request {
public:
    explicit control_request(const request_limits& limits = request_limits());

    // Drops a question still under way. cmd_hello asks for instance() alone.
    void start(u16 port, u16 command, const std::string& subject = std::string());
    // Does what can be done at once; true when nothing is left to wait for.
    bool poll();
    void cancel();

    request_state state() const { return state_; }
    const instance_info& instance() const { return instance_; }
    const std::vector<candidate_info>& candidates() const { return candidates_; }
    const room_list& rooms() const { return rooms_; }
    const network_info& network() const { return network_; }
    bool accepted() const { return accepted_; }
    const std::string& message() const { return message_; }

private:
    enum class exchange_state {
        waiting,
        complete,
        lost
    };

    void ask(request_state state, u16 command, const std::vector<u8>& body,
             std::chrono::milliseconds limit);
    void ask_question();
    exchange_state exchange(frame& response);
    void take(const frame& response);
    bool read_hello(const frame& response);
    bool read_answer(const frame& response);
    bool read_network(byte_reader& reader);
    void finish(request_state state);
    bool expired() const { return std::chrono::steady_clock::now() >= deadline_; }

    request_limits limits_;
    request_state state_;
    platform::socket sock_;
    std::chrono::steady_clock::time_point deadline_;
    std::vector<u8> outbuf_;
    std::vector<u8> inbuf_;
    u16 command_;
    std::string subject_;
    instance_info instance_;
    std::vector<candidate_info> candidates_;
    room_list rooms_;
    network_info network_;
    bool accepted_;
    std::string message_;
};

std::vector<u16> control_ports();
request_limits scan_limits();

// Says hello on all ports at once, so the slowest port sets the time and not the sum. No call waits.
class instance_scan {
public:
    explicit instance_scan(const std::vector<u16>& ports = control_ports(),
                           const request_limits& limits = scan_limits());

    void start();
    bool poll();
    // The games that have answered so far, by port.
    std::vector<instance_info> instances() const;
    // The ports that took the connection and never answered, as a game does that loads a level.
    std::vector<u16> silent_ports() const;

private:
    std::vector<u16> ports_;
    std::vector<control_request> requests_;
};

} // namespace control
} // namespace eosr

#endif
