// Lists the running games over the loopback channel and tells one of them to join; the SDK does the rest.
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

#include "control/control_client.h"
#include "platform/socket.h"
#ifdef EOSR_COMPANION_WINDOW
#include "platform/console_win32.h"
#include "ui/companion_window.h"
#endif

namespace {

using namespace eosr;
using namespace eosr::platform;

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

template <class work>
void wait_for(work& pending) {
    while (!pending.poll()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
}

std::vector<control::instance_info> scan_instances() {
    control::instance_scan scan;
    scan.start();
    wait_for(scan);
    return scan.instances();
}

// A number inside the port range is a port; a smaller one is an index into the list of instances.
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
    const std::vector<control::instance_info> instances = scan_instances();
    if (static_cast<std::size_t>(value) >= instances.size()) {
        return false;
    }
    port_out = instances[static_cast<std::size_t>(value)].port;
    return true;
}

// Prints why when the game did not answer.
bool ask(const std::string& name, u16 command, const std::string& target,
         const std::string& subject, control::control_request& request) {
    u16 port = 0;
    if (!resolve_port(target, port)) {
        std::fprintf(stderr, "no instance for '%s'\n", target.c_str());
        return false;
    }
    request.start(port, command, subject);
    wait_for(request);
    if (request.state() == control::request_state::answered) {
        return true;
    }
    if (request.state() == control::request_state::no_answer) {
        std::fprintf(stderr, "%s failed on port %u: %s\n", name.c_str(),
                     static_cast<unsigned>(port), printable(request.message()).c_str());
    } else {
        std::fprintf(stderr, "handshake failed on port %u\n", static_cast<unsigned>(port));
    }
    return false;
}

int cmd_instances() {
    const std::vector<control::instance_info> instances = scan_instances();
    if (instances.empty()) {
        std::printf("no running instances found on 127.0.0.1:%u-%u\n",
                    static_cast<unsigned>(control::control_port_first),
                    static_cast<unsigned>(control::control_port_last));
        return 0;
    }
    for (std::size_t i = 0; i < instances.size(); i++) {
        const control::instance_info& info = instances[i];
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
    control::control_request request;
    if (!ask("list", control::cmd_list, target, std::string(), request)) {
        return 1;
    }
    const std::vector<control::candidate_info>& candidates = request.candidates();
    if (candidates.empty()) {
        std::printf("no candidates\n");
        return 0;
    }
    for (std::size_t i = 0; i < candidates.size(); i++) {
        const control::candidate_info& c = candidates[i];
        std::printf("%s name=\"%s\" puid=%s\n", c.candidate_id.c_str(),
                    printable(c.display_name).c_str(), c.peer_puid.c_str());
    }
    return 0;
}

int cmd_rooms(const std::string& target) {
    control::control_request request;
    if (!ask("rooms", control::cmd_rooms, target, std::string(), request)) {
        return 1;
    }
    const std::vector<control::room_info>& rooms = request.rooms().rooms;
    const u64 silent = request.rooms().silent;
    const u64 total = request.rooms().total;
    for (std::size_t i = 0; i < rooms.size(); i++) {
        const control::room_info& room = rooms[i];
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
    control::control_request request;
    if (!ask(name, action, target, subject, request)) {
        return 1;
    }
    std::printf("%s: %s\n", request.accepted() ? "accepted" : "refused",
                request.message().c_str());
    return request.accepted() ? 0 : 1;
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
#ifdef EOSR_COMPANION_WINDOW
    const bool smoke_test = argc == 2 && std::string(argv[1]) == "--smoke-test";
    if (argc < 2 || smoke_test) {
        return ui::run_companion_window(smoke_test);
    }
    use_calling_console();
#endif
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
