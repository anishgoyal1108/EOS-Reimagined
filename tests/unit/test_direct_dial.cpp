#include "doctest.h"

#include <atomic>
#include <chrono>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "common/log.h"
#include "core/config.h"
#include "core/runtime.h"
#include "core/tracer.h"
#include "platform/paths.h"
#include "platform/socket.h"

#include "router_instance.h"

using namespace eosr;
using platform::endpoint;
using platform::ip_loopback;
using namespace eosr::test;

namespace {

const u16 first_port = 29100;
const u16 second_port = 29120;
const u16 third_port = 29140;

std::size_t count_of(const std::string& text, const std::string& part) {
    std::size_t count = 0;
    for (std::size_t at = text.find(part); at != std::string::npos; at = text.find(part, at + 1)) {
        count++;
    }
    return count;
}

// Runs the global tracer into a fresh directory and hands back what it wrote.
class trace_capture {
public:
    explicit trace_capture(const std::string& name)
        : dir_(std::string(EOSR_TEST_PROFILE_DIR) + "/" + name) {
        platform::make_directories(dir_);
        platform::remove_file(dir_ + "/trace.jsonl");
        platform::remove_file(dir_ + "/runtime.json");
        resolved_config config;
        config.data_dir = dir_;
        config.run_dir = dir_;
        config.trace_dir = dir_;
        config.level = trace_level::lifecycle;
        config.trace_max_bytes = 1024 * 1024;
        config.trace_max_rotated_files = 1;
        global_tracer().stop();
        global_tracer().start(config);
    }

    ~trace_capture() { global_tracer().stop(); }

    std::string finish() {
        global_tracer().stop();
        std::string text;
        CHECK(platform::read_file_capped(dir_ + "/trace.jsonl", 1024 * 1024, text) ==
              platform::file_read::ok);
        return text;
    }

private:
    std::string dir_;
};

bool listen_on(platform::socket& listener, u16 port) {
    return listener.open_tcp() && listener.set_listener_options() &&
           listener.bind(endpoint(platform::ip_any, port)) && listener.listen(4) &&
           listener.set_nonblocking(true);
}

std::string last_log;

void EOS_CALL keep_log(const EOS_LogMessage* message) {
    last_log = message->Message;
}

} // namespace

TEST_CASE("a direct dial reaches a peer without any discovery") {
    REQUIRE(platform::net_init());
    // The dialer has the lower id once and the higher id once.
    for (int turn = 0; turn < 2; turn++) {
        instance dialer(turn == 0 ? 0x11 : 0x71, 29000, 0);
        instance listener(turn == 0 ? 0x71 : 0x11, 29010, first_port);
        dialer.dial(first_port);
        REQUIRE(listener.start());
        REQUIRE(dialer.start());
        REQUIRE(listener.router.mesh_port() == first_port);

        CHECK(pump(dialer, listener, [&]() { return settled(dialer, listener); }, 2000));
        const std::string dialer_id = dialer.router.product_user_id();
        const std::string listener_id = listener.router.product_user_id();
        CHECK(send_hello(dialer, listener_id));
        CHECK(send_hello(listener, dialer_id));
        pump(dialer, listener, [&]() {
            return !dialer.events.messages.empty() && !listener.events.messages.empty();
        }, 1000);
        CHECK(dialer.events.messages == std::vector<std::string>(1, listener_id));
        CHECK(listener.events.messages == std::vector<std::string>(1, dialer_id));
    }
    platform::net_shutdown();
}

TEST_CASE("two peers that dial each other keep exactly one connection") {
    REQUIRE(platform::net_init());
    int kept = 0;
    for (int round = 0; round < 12; round++) {
        // Alternate which id is lower and who ticks first.
        const u8 seed = static_cast<u8>(round);
        instance a((round & 1) == 0 ? seed : static_cast<u8>(seed + 0x80), 29000, first_port);
        instance b((round & 1) == 0 ? static_cast<u8>(seed + 0x80) : seed, 29010, second_port);
        a.dial(second_port);
        b.dial(first_port);
        REQUIRE(a.start());
        REQUIRE(b.start());
        instance& first = (round & 2) == 0 ? a : b;
        instance& second = (round & 2) == 0 ? b : a;
        const bool settles =
            pump(first, second, [&]() { return settled(first, second); }, 1000);
        pump(first, second, []() { return false; }, 20);
        kept += settles && settled(first, second) ? 1 : 0;
    }
    CHECK(kept == 12);
    platform::net_shutdown();
}

TEST_CASE("two peers that dial each other from their own threads keep exactly one connection") {
    REQUIRE(platform::net_init());
    int kept = 0;
    // The first pair that fails ends it: one that never settles takes the whole limit.
    for (int round = 0; round < 50 && kept == round; round++) {
        const u8 seed = static_cast<u8>(round);
        instance a(seed, 29000, first_port);
        instance b(static_cast<u8>(seed + 0x80), 29010, second_port);
        a.dial(second_port);
        b.dial(first_port);
        REQUIRE(a.start());
        REQUIRE(b.start());
        std::atomic<bool> a_steady(false);
        std::atomic<bool> b_steady(false);
        std::atomic<bool> lost(false);
        const std::chrono::steady_clock::time_point limit =
            std::chrono::steady_clock::now() + std::chrono::seconds(10);
        const auto run = [&](instance& one, std::atomic<bool>& steady) {
            int frames_left = 100; // counted once both are steady
            while (frames_left > 0 && !lost && std::chrono::steady_clock::now() < limit) {
                one.router.cb_run_frame();
                steady = one.router.peer_count() == 1 && one.idle();
                if (!one.events.disconnected.empty()) {
                    lost = true;
                }
                if (a_steady && b_steady) {
                    frames_left--;
                }
                std::this_thread::sleep_for(std::chrono::microseconds(200));
            }
        };
        std::thread other([&]() { run(b, b_steady); });
        run(a, a_steady);
        other.join();
        kept += settled(a, b) ? 1 : 0;
    }
    CHECK(kept == 50);
    platform::net_shutdown();
}

TEST_CASE("a direct dial beside a discovery dial leaves exactly one connection") {
    REQUIRE(platform::net_init());
    int kept = 0;
    for (int round = 0; round < 12; round++) {
        const u8 seed = static_cast<u8>(round);
        instance a((round & 1) == 0 ? seed : static_cast<u8>(seed + 0x80), 29000, first_port);
        instance b((round & 1) == 0 ? static_cast<u8>(seed + 0x80) : seed, 29000, second_port);
        a.config.broadcast_addresses[0] = ip_loopback;
        b.config.broadcast_addresses[0] = ip_loopback;
        a.dial(second_port);
        b.dial(first_port);
        REQUIRE(a.start());
        REQUIRE(b.start());
        const bool settles = pump(a, b, [&]() { return settled(a, b); }, 1000);
        pump(a, b, []() { return false; }, 20);
        kept += settles && settled(a, b) ? 1 : 0;
    }
    CHECK(kept == 12);
    platform::net_shutdown();
}

TEST_CASE("a direct dial to a peer of another title is refused") {
    REQUIRE(platform::net_init());
    const char* titles[][3] = {{"other-game", "", ""}, {game, "other", ""}, {game, "", "other"}};
    for (std::size_t i = 0; i < 3; i++) {
        instance dialer(0x11, 29000, first_port);
        instance stranger(0x71, 29010, second_port, titles[i][0], titles[i][1], titles[i][2]);
        dialer.dial(second_port);
        stranger.dial(first_port);
        REQUIRE(stranger.start());
        REQUIRE(dialer.start());
        CHECK(pump(dialer, stranger, [&]() {
            return dialer.router.handshaking_peer_count() != 0 &&
                   stranger.router.handshaking_peer_count() != 0;
        }, 1000));
        pump(dialer, stranger, []() { return false; }, 200);
        CHECK(dialer.events.connected.empty());
        CHECK(stranger.events.connected.empty());
        CHECK(dialer.idle());
        CHECK(stranger.idle());
    }
    platform::net_shutdown();
}

TEST_CASE("our own address among the direct peers is dialed once and left alone") {
    REQUIRE(platform::net_init());
    trace_capture trace("direct-own-address");
    instance own(0x11, 29000, first_port);
    own.dial(first_port);
    REQUIRE(own.start());
    const std::chrono::steady_clock::time_point end =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(2500);
    while (std::chrono::steady_clock::now() < end) {
        own.router.cb_run_frame();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK(own.idle());
    CHECK(own.events.connected.empty());
    own.router.stop();
    const std::string text = trace.finish();
    CHECK(count_of(text, "\"reason\":\"initiator_started\"") == 1);
    CHECK(count_of(text, "\"reason\":\"own_identity\"") == 2); // the dialing and the accepting end
    CHECK(count_of(text, "invalid_identity") == 0);
    platform::net_shutdown();
}

TEST_CASE("a direct peer that keeps failing is dialed again but recorded once") {
    REQUIRE(platform::net_init());
    trace_capture trace("direct-absent-peer");
    platform::socket silent;
    REQUIRE(listen_on(silent, second_port));
    instance dialer(0x11, 29000, first_port);
    dialer.dial(second_port);
    REQUIRE(dialer.start());
    int accepted = 0;
    const std::chrono::steady_clock::time_point end =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(4500);
    while (std::chrono::steady_clock::now() < end) {
        dialer.router.cb_run_frame();
        platform::socket incoming;
        endpoint from;
        accepted += silent.accept(incoming, from) ? 1 : 0; // and closes it at once
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK(accepted >= 2);
    CHECK(accepted <= 3);
    dialer.router.stop();
    const std::string text = trace.finish();
    CHECK(count_of(text, "\"event\":\"handshake\"") == 2); // the start and the failure
    platform::net_shutdown();
}

TEST_CASE("a direct dial comes back after the peer restarts") {
    REQUIRE(platform::net_init());
    for (int turn = 0; turn < 2; turn++) {
        instance dialer(turn == 0 ? 0x11 : 0x71, 29000, 0);
        instance listener(turn == 0 ? 0x71 : 0x11, 29010, first_port);
        dialer.dial(first_port);
        REQUIRE(listener.start());
        REQUIRE(dialer.start());
        REQUIRE(pump(dialer, listener, [&]() { return settled(dialer, listener); }, 2000));

        listener.router.stop();
        CHECK(pump(dialer, listener, [&]() {
            return dialer.events.disconnected.size() == 1;
        }, 1000));
        pump(dialer, listener, []() { return false; }, 100);
        REQUIRE(listener.start());
        REQUIRE(listener.router.mesh_port() == first_port);
        CHECK(pump(dialer, listener, [&]() { return meshed(dialer, listener); }, 5000));
        CHECK(dialer.events.connected.size() == 2);
        CHECK(listener.events.connected.size() == 2);
    }
    platform::net_shutdown();
}

TEST_CASE("a direct peer gets no discovery datagram") {
    REQUIRE(platform::net_init());
    platform::socket discovery;
    REQUIRE(discovery.open_udp());
    REQUIRE(discovery.bind(endpoint(ip_loopback, 29001)));
    instance dialer(0x11, 29000, first_port);
    dialer.dial(second_port);
    REQUIRE(dialer.start());
    dialer.router.cb_run_frame();
    const platform::native_socket handle = discovery.native();
    bool heard = false;
    platform::poll_readable(&handle, 1, 100, &heard);
    CHECK_FALSE(heard);
    platform::net_shutdown();
}

TEST_CASE("a taken mesh port moves the listener to the next free one and says so") {
    REQUIRE(platform::net_init());
    trace_capture trace("mesh-port-taken");
    logger::instance().set_callback(keep_log);
    last_log.clear();
    instance first(0x11, 29000, first_port);
    instance second(0x21, 29010, first_port);
    REQUIRE(first.start());
    CHECK(first.router.mesh_port() == first_port);
    CHECK(last_log.empty());
    REQUIRE(second.start());
    CHECK(second.router.mesh_port() == first_port + 1);
    CHECK(last_log.find("29100") != std::string::npos);
    CHECK(last_log.find("29101") != std::string::npos);
    logger::instance().set_callback(0);
    first.router.stop();
    second.router.stop();

    const std::string text = trace.finish();
    CHECK(text.find("\"event\":\"mesh_listen\",\"port\":29101,\"port_first\":29100,"
                    "\"reason\":\"configured_port_taken\"") != std::string::npos);
    CHECK(count_of(text, "configured_port_taken") == 1);
    platform::net_shutdown();
}

TEST_CASE("a mesh port whose neighbours are all taken falls back to any free port") {
    REQUIRE(platform::net_init());
    std::vector<platform::socket> taken(16);
    for (std::size_t i = 0; i < taken.size(); i++) {
        REQUIRE(listen_on(taken[i], static_cast<u16>(first_port + i)));
    }
    instance crowded(0x11, 29000, first_port);
    REQUIRE(crowded.start());
    CHECK(crowded.router.mesh_port() != 0);
    CHECK((crowded.router.mesh_port() < first_port ||
           crowded.router.mesh_port() >= first_port + 16));
    taken[15].close();
    crowded.router.stop();
    REQUIRE(crowded.start());
    CHECK(crowded.router.mesh_port() == first_port + 15);
    platform::net_shutdown();
}

TEST_CASE("a taken mesh port at the end of the range falls back to any free port") {
    REQUIRE(platform::net_init());
    platform::socket last;
    REQUIRE(listen_on(last, 65535));
    instance high(0x11, 29000, 65535);
    REQUIRE(high.start());
    CHECK(high.router.mesh_port() != 0);
    CHECK(high.router.mesh_port() != 65535);
    platform::net_shutdown();
}

TEST_CASE("an address added while running is dialed without any discovery") {
    REQUIRE(platform::net_init());
    instance dialer(0x11, 29000, 0);
    instance listener(0x71, 29010, first_port);
    const endpoint address(ip_loopback, first_port);
    CHECK(dialer.router.add_direct_peer(address) == peer_change::not_running);
    REQUIRE(listener.start());
    REQUIRE(dialer.start());
    pump(dialer, listener, []() { return false; }, 50);
    REQUIRE(dialer.router.peer_count() == 0);

    CHECK(dialer.router.add_direct_peer(address) == peer_change::done);
    CHECK(dialer.router.add_direct_peer(address) == peer_change::already_listed);
    CHECK(pump(dialer, listener, [&]() { return settled(dialer, listener); }, 2000));
    for (u16 i = 1; i < 16; i++) {
        CHECK(dialer.router.add_direct_peer(endpoint(ip_loopback, static_cast<u16>(1 + i))) ==
              peer_change::done);
    }
    CHECK(dialer.router.add_direct_peer(endpoint(ip_loopback, 40)) == peer_change::list_full);
    platform::net_shutdown();
}

TEST_CASE("a removed peer is disconnected and stays out until its address is added again") {
    REQUIRE(platform::net_init());
    for (int turn = 0; turn < 2; turn++) {
        instance dialer(turn == 0 ? 0x11 : 0x71, 29000, second_port);
        instance other(turn == 0 ? 0x71 : 0x11, 29010, first_port);
        const endpoint address(ip_loopback, first_port);
        dialer.dial(first_port);
        REQUIRE(other.start());
        REQUIRE(dialer.start());
        REQUIRE(pump(dialer, other, [&]() { return settled(dialer, other); }, 2000));

        if (turn == 0) {
            CHECK(dialer.router.remove_direct_peer(address) == peer_change::done);
        } else {
            CHECK(dialer.router.remove_peer(other.router.product_user_id()) == peer_change::done);
        }
        CHECK(pump(dialer, other, [&]() {
            return dialer.router.peer_count() == 0 && other.router.peer_count() == 0;
        }, 500));
        CHECK(dialer.events.disconnected.size() == 1);
        CHECK(dialer.router.remove_direct_peer(address) == peer_change::unknown_peer);

        CHECK(other.router.add_direct_peer(endpoint(ip_loopback, second_port)) ==
              peer_change::done);
        pump(dialer, other, []() { return false; }, 2300);
        CHECK(dialer.events.connected.size() == 1);

        CHECK(dialer.router.add_direct_peer(address) == peer_change::done);
        CHECK(pump(dialer, other, [&]() { return meshed(dialer, other); }, 3000));
        CHECK(dialer.events.connected.size() == 2);
    }
    platform::net_shutdown();
}

TEST_CASE("removing an address ends its unanswered handshake") {
    REQUIRE(platform::net_init());
    platform::socket mute;
    endpoint local;
    REQUIRE(open_listener(mute, 4, local));
    instance dialer(0x11, 29000, 0);
    REQUIRE(dialer.start());
    const endpoint address(ip_loopback, local.port);
    REQUIRE(dialer.router.add_direct_peer(address) == peer_change::done);
    REQUIRE(pump(dialer, dialer, [&]() {
        return dialer.router.handshaking_peer_count() == 1;
    }, 1000));
    CHECK(dialer.router.remove_direct_peer(address) == peer_change::done);
    CHECK(dialer.idle());
    pump(dialer, dialer, [&]() { return !dialer.idle(); }, 2300);
    CHECK(dialer.idle());
    platform::net_shutdown();
}

TEST_CASE("removing an address ends a dial that has not connected") {
    REQUIRE(platform::net_init());
    platform::socket listener;
    endpoint local;
    REQUIRE(open_listener(listener, 1, local));
    // A listener that never accepts stops answering once its backlog is full.
    std::vector<platform::socket> clients;
    platform::connect_state last = platform::connect_state::connected;
    while (clients.size() < 8 && last == platform::connect_state::connected) {
        platform::socket client;
        REQUIRE(client.open_tcp());
        REQUIRE(client.set_nonblocking(true));
        REQUIRE(client.connect(local));
        std::this_thread::sleep_for(ms(50));
        last = client.poll_connect();
        clients.push_back(std::move(client));
    }
    REQUIRE(last == platform::connect_state::pending);

    instance dialer(0x11, 29000, 0);
    REQUIRE(dialer.start());
    const endpoint address(ip_loopback, local.port);
    REQUIRE(dialer.router.add_direct_peer(address) == peer_change::done);
    REQUIRE(pump(dialer, dialer, [&]() { return dialer.router.dialing_peer_count() == 1; }, 200));
    CHECK(dialer.router.remove_direct_peer(address) == peer_change::done);
    CHECK(dialer.router.dialing_peer_count() == 0);
    platform::net_shutdown();
}

TEST_CASE("a configured address does not let a removed peer in") {
    REQUIRE(platform::net_init());
    instance home(0x11, 29000, first_port);
    home.dial(second_port);
    REQUIRE(home.start());
    std::string id;
    {
        instance other(0x71, 29010, third_port);
        other.dial(first_port);
        REQUIRE(other.start());
        id = other.router.product_user_id();
        REQUIRE(pump(home, other, [&]() { return meshed(home, other); }, 2000));
        CHECK(home.router.remove_peer(id) == peer_change::done);
        REQUIRE(pump(home, other, [&]() { return home.router.peer_count() == 0; }, 500));
    }

    instance back(0x71, 29010, second_port);
    REQUIRE(back.start());
    REQUIRE(back.router.mesh_port() == second_port);
    pump(home, back, []() { return false; }, 4500);
    CHECK(home.events.connected.size() == 1);
    CHECK(home.router.peer_count() == 0);

    CHECK(home.router.readmit_peer(id) == peer_change::done);
    CHECK(pump(home, back, [&]() { return meshed(home, back); }, 4500));
    platform::net_shutdown();
}

TEST_CASE("a removed peer that advertises is ignored until its id is let in again") {
    REQUIRE(platform::net_init());
    // The lower id is the one that dials on an advertisement.
    const bool first_lower = instance(0x11, 29000, 0).router.product_user_id() <
                             instance(0x71, 29000, 0).router.product_user_id();
    instance lower(first_lower ? 0x11 : 0x71, 29000, 0);
    instance other(first_lower ? 0x71 : 0x11, 29010, first_port);
    REQUIRE(lower.start());
    REQUIRE(other.start());
    const std::string id = other.router.product_user_id();
    platform::socket sender;
    REQUIRE(sender.open_udp());
    const std::vector<u8> hint = advertisement_of(id, game, first_port);
    const auto advertise = [&]() {
        sender.send_to(hint.data(), hint.size(),
                       endpoint(ip_loopback, lower.router.discovery_port()));
    };
    CHECK(lower.router.remove_peer(id) == peer_change::unknown_peer);
    advertise();
    REQUIRE(pump(lower, other, [&]() { return meshed(lower, other); }, 2000));

    CHECK(lower.router.remove_peer(id) == peer_change::done);
    REQUIRE(pump(lower, other, [&]() { return lower.router.peer_count() == 0; }, 500));
    advertise();
    CHECK_FALSE(pump(lower, other, [&]() { return !lower.idle(); }, 200));

    CHECK(lower.router.readmit_peer(id) == peer_change::done);
    CHECK(lower.router.readmit_peer(id) == peer_change::unknown_peer);
    advertise();
    CHECK(pump(lower, other, [&]() { return meshed(lower, other); }, 2000));
    platform::net_shutdown();
}
