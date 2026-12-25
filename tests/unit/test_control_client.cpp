#include "doctest.h"

#include <chrono>
#include <string>
#include <thread>
#include <vector>

#include "common/byte_buffer.h"
#include "control/control_client.h"
#include "platform/socket.h"

using namespace eosr;
using namespace eosr::platform;
using control::request_state;
using std::chrono::milliseconds;
using std::chrono::steady_clock;

namespace {

// Bound and not listening: a connect finds the port closed, and no other program can open it.
struct closed_port {
    platform::socket sock;
    endpoint local;

    closed_port() {
        REQUIRE((sock.open_tcp() && sock.set_listener_options() &&
                 sock.bind(endpoint(ip_loopback, 0)) && sock.local_endpoint(local)));
    }
};

// A listener whose queue is full, so that a further connect neither succeeds nor fails for a while.
struct stuck_port : closed_port {
    std::vector<platform::socket> waiting;

    stuck_port() {
        REQUIRE(sock.listen(0));
        connect_state state = connect_state::connected;
        while (state != connect_state::pending) {
            REQUIRE(waiting.size() < 64);
            waiting.push_back(platform::socket());
            platform::socket& next = waiting.back();
            REQUIRE((next.open_tcp() && next.set_nonblocking(true) && next.connect(local)));
            const steady_clock::time_point deadline = steady_clock::now() + milliseconds(100);
            do {
                std::this_thread::sleep_for(milliseconds(1));
                state = next.poll_connect();
            } while (state == connect_state::pending && steady_clock::now() < deadline);
        }
    }
};

// A game that answers only when the test calls answer(), as a real one does only in its tick.
struct scripted_game : closed_port {
    platform::socket connection;
    std::vector<u8> inbuf;
    control::frame asked;

    scripted_game() { REQUIRE((sock.listen(4) && sock.set_nonblocking(true))); }

    bool take_question() {
        endpoint from;
        if (!connection.is_open()) {
            if (!sock.accept(connection, from)) {
                return false;
            }
            REQUIRE(connection.set_nonblocking(true));
        }
        u8 chunk[512];
        const int count = connection.recv(chunk, sizeof(chunk));
        if (count > 0) {
            inbuf.insert(inbuf.end(), chunk, chunk + count);
        }
        return control::decode_frame(inbuf, asked) == control::parse_ok;
    }

    void send(const std::vector<u8>& bytes) {
        REQUIRE(connection.send(bytes.data(), bytes.size()) == static_cast<int>(bytes.size()));
    }

    void answer(u16 command, const byte_writer& body) {
        std::vector<u8> framed;
        control::encode_frame(framed, command, 7, body.data());
        send(framed);
    }
};

byte_writer hello_of(const std::string& name) {
    byte_writer body;
    body.put_string("product");
    body.put_string("puid");
    body.put_string("eaid");
    body.put_string(name);
    body.put_u64(7);
    body.put_var(1);
    body.put_u8(control::route_session);
    return body;
}

template <class predicate>
bool wait_until(predicate done, int max_ms = 3000) {
    const steady_clock::time_point deadline = steady_clock::now() + milliseconds(max_ms);
    while (!done()) {
        if (steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(milliseconds(1));
    }
    return true;
}

// Answers the hello and leaves the question in game.asked.
void reach_question(control::control_request& request, scripted_game& game) {
    REQUIRE(wait_until([&]() { return request.poll() || game.take_question(); }));
    REQUIRE(game.asked.command == control::cmd_hello);
    game.answer(control::cmd_hello, hello_of("name"));
    REQUIRE(wait_until([&]() { return request.poll() || game.take_question(); }));
    REQUIRE(request.state() == request_state::asking);
}

struct sockets_ready {
    sockets_ready() { REQUIRE(net_init()); }
    ~sockets_ready() { net_shutdown(); }
};

} // namespace

TEST_CASE("a scan of the control ports covers all ten") {
    const std::vector<u16> ports = control::control_ports();
    REQUIRE(ports.size() == 10);
    CHECK(ports.front() == control::control_port_first);
    CHECK(ports.back() == control::control_port_last);
}

TEST_CASE("a scan of ten closed ports finds nothing in under a second") {
    sockets_ready ready;
    std::vector<closed_port> closed(10);
    std::vector<u16> ports;
    for (std::size_t i = 0; i < closed.size(); i++) {
        ports.push_back(closed[i].local.port);
    }
    control::instance_scan scan(ports);
    const steady_clock::time_point begin = steady_clock::now();
    scan.start();
    REQUIRE(wait_until([&]() { return scan.poll(); }));
    CHECK(steady_clock::now() - begin < milliseconds(1000));
    CHECK(scan.instances().empty());
}

TEST_CASE("ports that never finish a connect cost a scan the time of one") {
    sockets_ready ready;
    std::vector<stuck_port> stuck(4);
    std::vector<u16> ports;
    for (std::size_t i = 0; i < stuck.size(); i++) {
        ports.push_back(stuck[i].local.port);
    }
    control::instance_scan scan(ports);
    const steady_clock::time_point begin = steady_clock::now();
    scan.start();
    CHECK_FALSE(scan.poll());
    REQUIRE(wait_until([&]() { return scan.poll(); }));
    CHECK(steady_clock::now() - begin < milliseconds(1000));
    CHECK(scan.instances().empty());
}

TEST_CASE("a scan finds the one open port among ten") {
    sockets_ready ready;
    std::vector<closed_port> closed(9);
    scripted_game game;
    std::vector<u16> ports;
    for (std::size_t i = 0; i < closed.size(); i++) {
        ports.push_back(closed[i].local.port);
    }
    ports.insert(ports.begin() + 6, game.local.port);
    control::instance_scan scan(ports);
    scan.start();
    REQUIRE(wait_until([&]() {
        scan.poll();
        return game.take_question();
    }));
    CHECK(game.asked.command == control::cmd_hello);
    CHECK(scan.instances().empty());
    game.answer(control::cmd_hello, hello_of("name"));
    REQUIRE(wait_until([&]() { return scan.poll(); }));
    const std::vector<control::instance_info> found = scan.instances();
    REQUIRE(found.size() == 1);
    CHECK(found[0].port == game.local.port);
    CHECK(found[0].product == "product");
    CHECK(found[0].local_puid == "puid");
    CHECK(found[0].local_eaid == "eaid");
    CHECK(found[0].display_name == "name");
    CHECK(found[0].nonce == 7);
    CHECK(found[0].routes == std::vector<u8>(1, control::route_session));
}

TEST_CASE("a port that accepts and never answers holds up neither the scan nor the caller") {
    sockets_ready ready;
    scripted_game silent;
    scripted_game game;
    control::request_limits limits;
    limits.hello = milliseconds(800);
    control::instance_scan scan({silent.local.port, game.local.port}, limits);
    const steady_clock::time_point begin = steady_clock::now();
    scan.start();
    REQUIRE(wait_until([&]() {
        scan.poll();
        return game.take_question();
    }));
    game.answer(control::cmd_hello, hello_of("name"));
    // The other game is known while the silent one is still waited for.
    REQUIRE(wait_until([&]() { return scan.poll() || !scan.instances().empty(); }));
    CHECK_FALSE(scan.poll());
    REQUIRE(wait_until([&]() { return scan.poll(); }));
    CHECK(steady_clock::now() - begin >= limits.hello);
    REQUIRE(scan.instances().size() == 1);
    CHECK(scan.instances()[0].port == game.local.port);
    CHECK(scan.silent_ports() == std::vector<u16>(1, silent.local.port));
}

TEST_CASE("a request tells a closed port, a silent one and a game that stops answering apart") {
    sockets_ready ready;
    control::request_limits limits;
    limits.connect = milliseconds(300);
    limits.hello = milliseconds(100);
    control::control_request request(limits);
    CHECK(request.state() == request_state::idle);

    closed_port closed;
    request.start(closed.local.port, control::cmd_list);
    REQUIRE(wait_until([&]() { return request.poll(); }));
    CHECK(request.state() == request_state::unreachable);

    scripted_game game;
    request.start(game.local.port, control::cmd_list);
    REQUIRE(wait_until([&]() { return request.poll(); }));
    CHECK(request.state() == request_state::no_hello);

    scripted_game other;
    control::request_limits short_list;
    short_list.list = milliseconds(100);
    control::control_request question(short_list);
    question.start(other.local.port, control::cmd_list);
    reach_question(question, other);
    REQUIRE(wait_until([&]() { return question.poll(); }));
    CHECK(question.state() == request_state::no_answer);
    CHECK(question.message().empty());
}

TEST_CASE("a trickle of bytes does not keep a request alive") {
    sockets_ready ready;
    scripted_game game;
    control::request_limits limits;
    limits.hello = milliseconds(500);
    control::control_request request(limits);
    request.start(game.local.port, control::cmd_hello);
    REQUIRE(wait_until([&]() { return request.poll() || game.take_question(); }));
    std::vector<u8> framed;
    control::encode_frame(framed, control::cmd_hello, 7, std::vector<u8>(60000));
    std::size_t sent = 0;
    CHECK(wait_until([&]() {
        if (request.poll()) {
            return true;
        }
        game.connection.send(&framed[sent++], 1);
        return false;
    }));
    CHECK(request.state() == request_state::no_hello);
}

TEST_CASE("a request takes an answer that comes in pieces") {
    sockets_ready ready;
    scripted_game game;
    control::control_request request;
    request.start(game.local.port, control::cmd_rooms);
    reach_question(request, game);
    CHECK(game.asked.command == control::cmd_rooms);
    CHECK(game.asked.nonce == 7);
    CHECK(game.asked.body.empty());
    byte_writer body;
    body.put_var(2);
    body.put_var(5);
    body.put_var(1);
    body.put_string("r-1");
    body.put_u8(control::route_lobby);
    body.put_string("c-1");
    body.put_string("host");
    body.put_string("bucket");
    body.put_u32(3);
    body.put_u32(4);
    body.put_u8(1);
    std::vector<u8> framed;
    control::encode_frame(framed, control::cmd_rooms, 7, body.data());
    game.send(std::vector<u8>(framed.begin(), framed.begin() + 25));
    std::this_thread::sleep_for(milliseconds(20));
    CHECK_FALSE(request.poll());
    game.send(std::vector<u8>(framed.begin() + 25, framed.end()));
    REQUIRE(wait_until([&]() { return request.poll(); }));
    REQUIRE(request.state() == request_state::answered);
    CHECK(request.rooms().silent == 2);
    CHECK(request.rooms().total == 5);
    REQUIRE(request.rooms().rooms.size() == 1);
    const control::room_info& room = request.rooms().rooms[0];
    CHECK(room.room_id == "r-1");
    CHECK(room.route == control::route_lobby);
    CHECK(room.candidate_id == "c-1");
    CHECK(room.host_name == "host");
    CHECK(room.bucket == "bucket");
    CHECK(room.players == 3);
    CHECK(room.max_players == 4);
    CHECK(room.permission == 1);
}

TEST_CASE("a refused question keeps the reason and a new one forgets it") {
    sockets_ready ready;
    scripted_game game;
    control::control_request request;
    request.start(game.local.port, control::cmd_list);
    reach_question(request, game);
    byte_writer reason;
    reason.put_string("nonce mismatch");
    game.answer(control::cmd_error, reason);
    REQUIRE(wait_until([&]() { return request.poll(); }));
    CHECK(request.state() == request_state::no_answer);
    CHECK(request.message() == "nonce mismatch");

    scripted_game next;
    request.start(next.local.port, control::cmd_join, "r-1");
    CHECK(request.message().empty());
    reach_question(request, next);
    byte_reader asked(next.asked.body.data(), next.asked.body.size());
    std::string subject;
    CHECK((asked.get_string(subject) && asked.at_end()));
    CHECK(subject == "r-1");
    byte_writer done;
    done.put_u8(0);
    done.put_string("the room is full");
    next.answer(control::cmd_join, done);
    REQUIRE(wait_until([&]() { return request.poll(); }));
    CHECK(request.state() == request_state::answered);
    CHECK_FALSE(request.accepted());
    CHECK(request.message() == "the room is full");
}

TEST_CASE("a game that hangs up or talks nonsense ends a request at once") {
    sockets_ready ready;
    control::control_request request;
    scripted_game gone;
    request.start(gone.local.port, control::cmd_list);
    reach_question(request, gone);
    const steady_clock::time_point begin = steady_clock::now();
    gone.connection.close();
    REQUIRE(wait_until([&]() { return request.poll(); }));
    CHECK(request.state() == request_state::no_answer);

    scripted_game web;
    request.start(web.local.port, control::cmd_list);
    REQUIRE(wait_until([&]() { return request.poll() || web.take_question(); }));
    web.send(std::vector<u8>(64, 'x'));
    REQUIRE(wait_until([&]() { return request.poll(); }));
    CHECK(request.state() == request_state::no_hello);
    CHECK(steady_clock::now() - begin < milliseconds(1500));
}
