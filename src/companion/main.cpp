// The command-line social companion. It does not inject into a game, render over it, or call into
// another process. It connects to a running SDK instance over the loopback control channel, performs
// the versioned binary handshake, and turns a local command into the ordinary join notification the
// game already registered -- the SDK does the rest on its own next tick.
//
// Commands:
//   instances                     scan the control-port range on 127.0.0.1 and print each running
//                                 game's display name, product, and supported join routes
//   list  <port|instance>         print the current join candidates of one instance
//   rooms <port|instance>         print what can be joined at the connected peers
//   join  <port|instance> <cand>  accept a candidate by its opaque id
//   add-peer, remove-peer         change the peers of one instance until its game ends
//
// <port|instance> is either a raw control port (in the range) or a zero-based index into the list
// `instances` prints. See wiki/developers/internals/companion-client.qmd.
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "common/byte_buffer.h"
#include "control/control_protocol.h"
#include "platform/socket.h"

namespace {

using namespace eosr;
using namespace eosr::platform;

const int recv_timeout_ms = 2000;
const int join_timeout_ms = 12000; // the library waits up to 5 seconds twice: lobby, session

struct instance_info {
    u16 port;
    std::string product;
    std::string local_puid;
    std::string local_eaid;
    std::string display_name;
    u64 nonce;
    std::vector<u8> routes;
};

struct candidate_info {
    std::string candidate_id;
    std::string peer_puid;
    std::string peer_eaid;
    std::string display_name;
    u8 route;
};

struct room_info {
    std::string room_id;
    u8 route;
    std::string candidate_id;
    std::string host_name;
    std::string bucket;
    u32 players;
    u32 max_players;
    u8 permission;
};

// Peers choose these strings, so nothing in them may steer the terminal.
std::string printable(std::string text) {
    for (std::size_t i = 0; i < text.size(); i++) {
        const u8 byte = static_cast<u8>(text[i]);
        if (byte < 0x20 || byte == 0x7f) {
            text[i] = '?';
        }
    }
    return text;
}

const char* route_name(u8 route) {
    switch (route) {
        case control::route_lobby: return "Lobby";
        case control::route_session: return "Session";
        case control::route_presence: return "Presence";
        default: return "Unknown";
    }
}

bool connect_port(u16 port, socket& out) {
    if (!out.open_tcp()) {
        return false;
    }
    // Loopback is synchronous: a blocking connect either completes at once or is refused outright.
    if (!out.connect(endpoint(ip_loopback, port))) {
        const sock_error error = out.last_error();
        if (error != sock_error::none && error != sock_error::is_connected &&
            error != sock_error::in_progress) {
            out.close();
            return false;
        }
    }
    return true;
}

bool send_all(socket& sock, const std::vector<u8>& bytes) {
    std::size_t sent = 0;
    while (sent < bytes.size()) {
        const int count = sock.send(bytes.data() + sent, bytes.size() - sent);
        if (count > 0) {
            sent += static_cast<std::size_t>(count);
            continue;
        }
        if (count < 0 && sock.last_error() == sock_error::would_block) {
            continue; // a blocking socket rarely reports this; spin briefly if it does
        }
        return false;
    }
    return true;
}

bool exchange(socket& sock, u16 command, u64 nonce, const std::vector<u8>& body,
              control::frame& response, int timeout_ms = recv_timeout_ms) {
    std::vector<u8> framed;
    control::encode_frame(framed, command, nonce, body);
    if (!send_all(sock, framed)) {
        return false;
    }
    std::vector<u8> inbuf;
    u8 temp[4096];
    while (true) {
        control::frame frame;
        const control::parse_state state = control::decode_frame(inbuf, frame);
        if (state == control::parse_ok) {
            response = frame;
            return true;
        }
        if (state == control::parse_bad) {
            return false;
        }
        native_socket handle = sock.native();
        bool readable = false;
        const int ready = poll_readable(&handle, 1, timeout_ms, &readable);
        if (ready <= 0 || !readable) {
            return false;
        }
        const int count = sock.recv(temp, sizeof(temp));
        if (count <= 0) {
            return false;
        }
        inbuf.insert(inbuf.end(), temp, temp + count);
    }
}

bool do_hello(socket& sock, instance_info& info) {
    control::frame response;
    if (!exchange(sock, control::cmd_hello, 0, std::vector<u8>(), response) ||
        response.command != control::cmd_hello) {
        return false;
    }
    byte_reader reader(response.body.data(), response.body.size());
    u64 route_count = 0;
    if (!reader.get_string(info.product) || !reader.get_string(info.local_puid) ||
        !reader.get_string(info.local_eaid) || !reader.get_string(info.display_name) ||
        !reader.get_u64(info.nonce) || !reader.get_var(route_count)) {
        return false;
    }
    for (u64 i = 0; i < route_count; i++) {
        u8 route = 0;
        if (!reader.get_u8(route)) {
            return false;
        }
        info.routes.push_back(route);
    }
    return true;
}

bool do_list(socket& sock, u64 nonce, std::vector<candidate_info>& out) {
    control::frame response;
    if (!exchange(sock, control::cmd_list, nonce, std::vector<u8>(), response) ||
        response.command != control::cmd_list) {
        return false;
    }
    byte_reader reader(response.body.data(), response.body.size());
    u64 count = 0;
    if (!reader.get_var(count)) {
        return false;
    }
    for (u64 i = 0; i < count; i++) {
        candidate_info candidate;
        if (!reader.get_string(candidate.candidate_id) || !reader.get_string(candidate.peer_puid) ||
            !reader.get_string(candidate.peer_eaid) || !reader.get_string(candidate.display_name) ||
            !reader.get_u8(candidate.route)) {
            return false;
        }
        out.push_back(candidate);
    }
    return true;
}

bool do_action(socket& sock, u16 action, u64 nonce, const std::string& subject, bool& accepted,
               std::string& message) {
    byte_writer writer;
    writer.put_string(subject);
    control::frame response;
    if (!exchange(sock, action, nonce, writer.data(), response, join_timeout_ms)) {
        return false;
    }
    byte_reader reader(response.body.data(), response.body.size());
    if (response.command != action) {
        reader.get_string(message);
        return false;
    }
    u8 flag = 0;
    if (!reader.get_u8(flag) || !reader.get_string(message)) {
        return false;
    }
    accepted = flag != 0;
    return true;
}

bool do_rooms(socket& sock, u64 nonce, u64& silent, u64& total, std::vector<room_info>& out,
              std::string& message) {
    control::frame response;
    if (!exchange(sock, control::cmd_rooms, nonce, std::vector<u8>(), response, join_timeout_ms)) {
        return false;
    }
    byte_reader reader(response.body.data(), response.body.size());
    if (response.command != control::cmd_rooms) {
        reader.get_string(message);
        return false;
    }
    u64 count = 0;
    if (!reader.get_var(silent) || !reader.get_var(total) || !reader.get_var(count)) {
        return false;
    }
    for (u64 i = 0; i < count; i++) {
        room_info room;
        if (!reader.get_string(room.room_id) || !reader.get_u8(room.route) ||
            !reader.get_string(room.candidate_id) || !reader.get_string(room.host_name) ||
            !reader.get_string(room.bucket) || !reader.get_u32(room.players) ||
            !reader.get_u32(room.max_players) || !reader.get_u8(room.permission)) {
            return false;
        }
        out.push_back(room);
    }
    return true;
}

std::vector<instance_info> scan_instances() {
    std::vector<instance_info> found;
    for (u32 port = control::control_port_first; port <= control::control_port_last; port++) {
        socket sock;
        if (!connect_port(static_cast<u16>(port), sock)) {
            continue;
        }
        instance_info info;
        info.port = static_cast<u16>(port);
        if (do_hello(sock, info)) {
            found.push_back(info);
        }
    }
    return found;
}

// Resolve a <port|instance> argument to a control port. A value inside the range is a port; anything
// smaller is a zero-based index into the scanned instances.
bool resolve_port(const std::string& token, u16& port_out) {
    char* end = 0;
    const long value = std::strtol(token.c_str(), &end, 10);
    if (end == token.c_str() || *end != '\0' || value < 0) {
        return false;
    }
    if (value >= control::control_port_first && value <= control::control_port_last) {
        port_out = static_cast<u16>(value);
        return true;
    }
    const std::vector<instance_info> instances = scan_instances();
    if (static_cast<std::size_t>(value) >= instances.size()) {
        return false;
    }
    port_out = instances[static_cast<std::size_t>(value)].port;
    return true;
}

int cmd_instances() {
    const std::vector<instance_info> instances = scan_instances();
    if (instances.empty()) {
        std::printf("no running instances found on 127.0.0.1:%u-%u\n",
                    static_cast<unsigned>(control::control_port_first),
                    static_cast<unsigned>(control::control_port_last));
        return 0;
    }
    for (std::size_t i = 0; i < instances.size(); i++) {
        const instance_info& info = instances[i];
        std::string routes;
        for (std::size_t r = 0; r < info.routes.size(); r++) {
            if (!routes.empty()) {
                routes += ",";
            }
            routes += route_name(info.routes[r]);
        }
        std::printf("[%zu] port=%u product=%s name=\"%s\" routes=%s\n", i,
                    static_cast<unsigned>(info.port), info.product.c_str(),
                    info.display_name.c_str(), routes.c_str());
    }
    return 0;
}

int cmd_list(const std::string& target) {
    u16 port = 0;
    if (!resolve_port(target, port)) {
        std::fprintf(stderr, "no instance for '%s'\n", target.c_str());
        return 1;
    }
    socket sock;
    instance_info info;
    if (!connect_port(port, sock) || !do_hello(sock, info)) {
        std::fprintf(stderr, "handshake failed on port %u\n", static_cast<unsigned>(port));
        return 1;
    }
    std::vector<candidate_info> candidates;
    if (!do_list(sock, info.nonce, candidates)) {
        std::fprintf(stderr, "list failed on port %u\n", static_cast<unsigned>(port));
        return 1;
    }
    if (candidates.empty()) {
        std::printf("no candidates\n");
        return 0;
    }
    for (std::size_t i = 0; i < candidates.size(); i++) {
        const candidate_info& c = candidates[i];
        std::printf("%s name=\"%s\" puid=%s\n", c.candidate_id.c_str(),
                    printable(c.display_name).c_str(), c.peer_puid.c_str());
    }
    return 0;
}

int cmd_rooms(const std::string& target) {
    u16 port = 0;
    if (!resolve_port(target, port)) {
        std::fprintf(stderr, "no instance for '%s'\n", target.c_str());
        return 1;
    }
    socket sock;
    instance_info info;
    if (!connect_port(port, sock) || !do_hello(sock, info)) {
        std::fprintf(stderr, "handshake failed on port %u\n", static_cast<unsigned>(port));
        return 1;
    }
    u64 silent = 0;
    u64 total = 0;
    std::vector<room_info> rooms;
    std::string message;
    if (!do_rooms(sock, info.nonce, silent, total, rooms, message)) {
        std::fprintf(stderr, "rooms failed on port %u: %s\n", static_cast<unsigned>(port),
                     printable(message).c_str());
        return 1;
    }
    for (std::size_t i = 0; i < rooms.size(); i++) {
        const room_info& room = rooms[i];
        if (room.route == control::route_presence) {
            std::printf("%s route=%s host=\"%s\"\n", room.room_id.c_str(), route_name(room.route),
                        printable(room.host_name).c_str());
            continue;
        }
        std::printf("%s route=%s host=\"%s\" players=%u/%u access=%s bucket=\"%s\"\n",
                    room.room_id.c_str(), route_name(room.route),
                    printable(room.host_name).c_str(), static_cast<unsigned>(room.players),
                    static_cast<unsigned>(room.max_players),
                    room.permission == 0 ? "public" : "presence", printable(room.bucket).c_str());
    }
    if (rooms.empty()) {
        std::printf("no rooms\n");
    }
    if (total > rooms.size()) {
        std::printf("%u more rooms are not shown\n", static_cast<unsigned>(total - rooms.size()));
    }
    if (silent != 0) {
        std::printf("%u players did not answer\n", static_cast<unsigned>(silent));
    }
    return 0;
}

int cmd_action(const std::string& name, u16 action, const std::string& target,
               const std::string& subject) {
    u16 port = 0;
    if (!resolve_port(target, port)) {
        std::fprintf(stderr, "no instance for '%s'\n", target.c_str());
        return 1;
    }
    socket sock;
    instance_info info;
    if (!connect_port(port, sock) || !do_hello(sock, info)) {
        std::fprintf(stderr, "handshake failed on port %u\n", static_cast<unsigned>(port));
        return 1;
    }
    bool accepted = false;
    std::string message;
    if (!do_action(sock, action, info.nonce, subject, accepted, message)) {
        std::fprintf(stderr, "%s failed on port %u: %s\n", name.c_str(),
                     static_cast<unsigned>(port), printable(message).c_str());
        return 1;
    }
    std::printf("%s: %s\n", accepted ? "accepted" : "refused", message.c_str());
    return accepted ? 0 : 1;
}

void usage() {
    std::fprintf(stderr,
                 "usage:\n"
                 "  eosr-companion instances\n"
                 "  eosr-companion list <port|instance>\n"
                 "  eosr-companion rooms <port|instance>\n"
                 "  eosr-companion join <port|instance> <candidate-id|room-id>\n"
                 "  eosr-companion add-peer <port|instance> <address:port|product-user-id>\n"
                 "  eosr-companion remove-peer <port|instance>"
                 " <address:port|candidate-id|product-user-id>\n");
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        usage();
        return 2;
    }
    if (!net_init()) {
        std::fprintf(stderr, "socket subsystem failed to initialize\n");
        return 2;
    }
    const std::string command = argv[1];
    int rc = 2;
    if (command == "instances" && argc == 2) {
        rc = cmd_instances();
    } else if (command == "list" && argc == 3) {
        rc = cmd_list(argv[2]);
    } else if (command == "rooms" && argc == 3) {
        rc = cmd_rooms(argv[2]);
    } else if (command == "join" && argc == 4) {
        rc = cmd_action(command, control::cmd_join, argv[2], argv[3]);
    } else if (command == "add-peer" && argc == 4) {
        rc = cmd_action(command, control::cmd_add_peer, argv[2], argv[3]);
    } else if (command == "remove-peer" && argc == 4) {
        rc = cmd_action(command, control::cmd_remove_peer, argv[2], argv[3]);
    } else {
        usage();
    }
    net_shutdown();
    return rc;
}
