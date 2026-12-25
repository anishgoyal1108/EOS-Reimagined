#include "control/control_client.h"

#include "common/byte_buffer.h"

namespace eosr {
namespace control {

using namespace platform;

namespace {

// They have an empty body and answer with a table.
bool is_table(u16 command) {
    return command == cmd_list || command == cmd_rooms || command == cmd_network;
}

} // namespace

control_request::control_request(const request_limits& limits)
    : limits_(limits), state_(request_state::idle), command_(cmd_hello), accepted_(false) {}

void control_request::start(u16 port, u16 command, const std::string& subject) {
    cancel();
    command_ = command;
    subject_ = subject;
    instance_ = instance_info();
    instance_.port = port;
    candidates_.clear();
    rooms_ = room_list();
    network_ = network_info();
    accepted_ = false;
    message_.clear();
    // Windows reports a closed port only after 2 seconds, so nothing may wait for the connect here.
    if (!sock_.open_tcp() || !sock_.set_nonblocking(true) ||
        !sock_.connect(endpoint(ip_loopback, port))) {
        finish(request_state::unreachable);
        return;
    }
    state_ = request_state::connecting;
    deadline_ = std::chrono::steady_clock::now() + limits_.connect;
}

bool control_request::poll() {
    if (state_ == request_state::connecting) {
        const connect_state state = sock_.poll_connect();
        if (state == connect_state::connected) {
            ask(request_state::greeting, cmd_hello, std::vector<u8>(), limits_.hello);
        } else if (state == connect_state::failed || expired()) {
            finish(request_state::unreachable);
        }
    }
    while (state_ == request_state::greeting || state_ == request_state::asking) {
        frame response;
        const exchange_state state = exchange(response);
        if (state == exchange_state::complete) {
            take(response);
        } else if (state == exchange_state::lost || expired()) {
            finish(state_ == request_state::greeting ? request_state::no_hello
                                                     : request_state::no_answer);
        } else {
            break;
        }
    }
    return state_ != request_state::connecting && state_ != request_state::greeting &&
           state_ != request_state::asking;
}

void control_request::cancel() {
    finish(request_state::idle);
}

void control_request::finish(request_state state) {
    sock_.close();
    outbuf_.clear();
    inbuf_.clear();
    state_ = state;
}

void control_request::ask(request_state state, u16 command, const std::vector<u8>& body,
                          std::chrono::milliseconds limit) {
    encode_frame(outbuf_, command, instance_.nonce, body);
    state_ = state;
    deadline_ = std::chrono::steady_clock::now() + limit;
}

void control_request::ask_question() {
    byte_writer writer;
    if (!is_table(command_)) {
        writer.put_string(subject_);
    }
    ask(request_state::asking, command_, writer.data(),
        is_table(command_) && command_ != cmd_rooms ? limits_.list : limits_.action);
}

control_request::exchange_state control_request::exchange(frame& response) {
    while (!outbuf_.empty()) {
        const int count = sock_.send(outbuf_.data(), outbuf_.size());
        if (count > 0) {
            outbuf_.erase(outbuf_.begin(), outbuf_.begin() + count);
            continue;
        }
        if (count < 0 && sock_.last_error() == sock_error::would_block) {
            break;
        }
        return exchange_state::lost;
    }
    // It ends after one frame, and no frame is longer than max_frame_body.
    while (true) {
        const parse_state parsed = decode_frame(inbuf_, response);
        if (parsed != parse_incomplete) {
            return parsed == parse_ok ? exchange_state::complete : exchange_state::lost;
        }
        u8 chunk[4096];
        const int count = sock_.recv(chunk, sizeof(chunk));
        if (count > 0) {
            inbuf_.insert(inbuf_.end(), chunk, chunk + count);
            continue;
        }
        return count < 0 && sock_.last_error() == sock_error::would_block ? exchange_state::waiting
                                                                          : exchange_state::lost;
    }
}

void control_request::take(const frame& response) {
    if (state_ == request_state::asking) {
        finish(read_answer(response) ? request_state::answered : request_state::no_answer);
    } else if (!read_hello(response)) {
        finish(request_state::no_hello);
    } else if (command_ == cmd_hello) {
        finish(request_state::answered);
    } else {
        ask_question();
    }
}

bool control_request::read_hello(const frame& response) {
    byte_reader reader(response.body.data(), response.body.size());
    u64 route_count = 0;
    if (response.command != cmd_hello || !reader.get_string(instance_.product) ||
        !reader.get_string(instance_.local_puid) || !reader.get_string(instance_.local_eaid) ||
        !reader.get_string(instance_.display_name) || !reader.get_u64(instance_.nonce) ||
        !reader.get_var(route_count)) {
        return false;
    }
    for (u64 i = 0; i < route_count; i++) {
        u8 route = 0;
        if (!reader.get_u8(route)) {
            return false;
        }
        instance_.routes.push_back(route);
    }
    return true;
}

bool control_request::read_answer(const frame& response) {
    byte_reader reader(response.body.data(), response.body.size());
    if (response.command != command_) {
        reader.get_string(message_);
        return false;
    }
    if (!is_table(command_)) {
        u8 flag = 0;
        if (!reader.get_u8(flag) || !reader.get_string(message_)) {
            return false;
        }
        accepted_ = flag != 0;
        return true;
    }
    if (command_ == cmd_network) {
        return read_network(reader);
    }
    if (command_ == cmd_rooms &&
        (!reader.get_var(rooms_.silent) || !reader.get_var(rooms_.total))) {
        return false;
    }
    u64 count = 0;
    if (!reader.get_var(count)) {
        return false;
    }
    for (u64 i = 0; i < count; i++) {
        if (command_ == cmd_list) {
            candidate_info candidate;
            if (!reader.get_string(candidate.candidate_id) ||
                !reader.get_string(candidate.peer_puid) ||
                !reader.get_string(candidate.peer_eaid) ||
                !reader.get_string(candidate.display_name) || !reader.get_u8(candidate.route)) {
                return false;
            }
            candidates_.push_back(candidate);
            continue;
        }
        room_info room;
        if (!reader.get_string(room.room_id) || !reader.get_u8(room.route) ||
            !reader.get_string(room.candidate_id) || !reader.get_string(room.host_name) ||
            !reader.get_string(room.bucket) || !reader.get_u32(room.players) ||
            !reader.get_u32(room.max_players) || !reader.get_u8(room.permission)) {
            return false;
        }
        rooms_.rooms.push_back(room);
    }
    return true;
}

bool control_request::read_network(byte_reader& reader) {
    u64 count = 0;
    if (!reader.get_u16(network_.mesh_port) || !reader.get_var(count)) {
        return false;
    }
    for (u64 i = 0; i < count; i++) {
        dialed_address entry;
        if (!reader.get_string(entry.address) || !reader.get_string(entry.candidate_id) ||
            !reader.get_u8(entry.flags)) {
            return false;
        }
        network_.dialed.push_back(entry);
    }
    return true;
}

std::vector<u16> control_ports() {
    std::vector<u16> ports;
    for (u32 port = control_port_first; port <= control_port_last; port++) {
        ports.push_back(static_cast<u16>(port));
    }
    return ports;
}

request_limits scan_limits() {
    request_limits limits;
    limits.connect = std::chrono::milliseconds(300);
    return limits;
}

instance_scan::instance_scan(const std::vector<u16>& ports, const request_limits& limits)
    : ports_(ports) {
    for (std::size_t i = 0; i < ports_.size(); i++) {
        requests_.push_back(control_request(limits));
    }
}

void instance_scan::start() {
    for (std::size_t i = 0; i < ports_.size(); i++) {
        requests_[i].start(ports_[i], cmd_hello);
    }
}

bool instance_scan::poll() {
    bool finished = true;
    for (std::size_t i = 0; i < requests_.size(); i++) {
        finished = requests_[i].poll() && finished;
    }
    return finished;
}

std::vector<instance_info> instance_scan::instances() const {
    std::vector<instance_info> found;
    for (std::size_t i = 0; i < requests_.size(); i++) {
        if (requests_[i].state() == request_state::answered) {
            found.push_back(requests_[i].instance());
        }
    }
    return found;
}

std::vector<u16> instance_scan::silent_ports() const {
    std::vector<u16> silent;
    for (std::size_t i = 0; i < requests_.size(); i++) {
        if (requests_[i].state() == request_state::no_hello) {
            silent.push_back(ports_[i]);
        }
    }
    return silent;
}

} // namespace control
} // namespace eosr
