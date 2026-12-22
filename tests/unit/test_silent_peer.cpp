#include "doctest.h"

#include <chrono>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "net/message_router.h"
#include "platform/socket.h"

#include "router_instance.h"

using namespace eosr;
using namespace eosr::test;
using platform::endpoint;
using platform::ip_loopback;

namespace {

const u16 first_port = 29200;

std::chrono::milliseconds ms(int count) {
    return std::chrono::milliseconds(count);
}

void run_alone(instance& one, int duration_ms) {
    const std::chrono::steady_clock::time_point end =
        std::chrono::steady_clock::now() + ms(duration_ms);
    while (std::chrono::steady_clock::now() < end) {
        one.router.cb_run_frame();
        std::this_thread::sleep_for(ms(1));
    }
}

bool open_listener(platform::socket& listener, int backlog, endpoint& local) {
    return listener.open_tcp() && listener.set_listener_options() &&
           listener.bind(endpoint(ip_loopback, 0)) && listener.local_endpoint(local) &&
           listener.listen(backlog);
}

} // namespace

TEST_CASE("a peer silent for less than the timeout stays and one silent for longer goes") {
    REQUIRE(platform::net_init());
    instance awake(0x11, 29210, 0);
    instance asleep(0x71, 29220, first_port);
    awake.config.peer_timeout = ms(900);
    awake.dial(first_port);
    REQUIRE(asleep.start());
    REQUIRE(awake.start());
    REQUIRE(pump(awake, asleep, [&]() { return settled(awake, asleep); }, 2000));

    run_alone(awake, 500);
    CHECK(awake.router.peer_count() == 1);
    CHECK(awake.events.disconnected.empty());
    run_alone(awake, 700);
    CHECK(awake.router.peer_count() == 0);
    CHECK(awake.events.disconnected.size() == 1);
    platform::net_shutdown();
}

TEST_CASE("a game that wakes up reads what its peers sent before it calls them silent") {
    REQUIRE(platform::net_init());
    instance sleeper(0x11, 29210, 0);
    instance awake(0x71, 29220, first_port);
    sleeper.config.peer_timeout = ms(200);
    sleeper.dial(first_port);
    REQUIRE(awake.start());
    REQUIRE(sleeper.start());
    REQUIRE(pump(sleeper, awake, [&]() { return settled(sleeper, awake); }, 2000));

    REQUIRE(send_hello(awake, sleeper.router.product_user_id()));
    run_alone(awake, 500);
    sleeper.router.cb_run_frame();
    CHECK(sleeper.router.peer_count() == 1);
    CHECK(sleeper.events.disconnected.empty());
    CHECK(sleeper.events.messages.size() == 1);
    platform::net_shutdown();
}

TEST_CASE("a peer whose large frame is still arriving is not silent") {
    REQUIRE(platform::net_init());
    instance reader(0x11, 29210, 0);
    instance writer(0x71, 29220, first_port);
    reader.config.peer_timeout = ms(300);
    reader.dial(first_port);
    REQUIRE(writer.start());
    REQUIRE(reader.start());
    REQUIRE(pump(reader, writer, [&]() { return settled(reader, writer); }, 2000));

    net_envelope large;
    large.type_tag = static_cast<u16>(message_type::emu_infos_response);
    large.dest_id = reader.router.product_user_id();
    large.payload.assign(3 * 1024 * 1024, 0x5a);
    REQUIRE(writer.router.send(large));
    // At most 256 KiB are read in a tick, so the frame needs at least twelve of them.
    for (int tick = 0; tick < 100 && reader.events.messages.empty(); tick++) {
        writer.router.cb_run_frame();
        reader.router.cb_run_frame();
        std::this_thread::sleep_for(ms(50));
    }
    CHECK(reader.events.messages.size() == 1);
    CHECK(reader.events.disconnected.empty());
    platform::net_shutdown();
}

TEST_CASE("the dial timeout ends a connect that nobody answers") {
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

    instance dialer(0x11, 29210, 0);
    dialer.config.dial_timeout = ms(500);
    dialer.dial(local.port);
    REQUIRE(dialer.start());
    run_alone(dialer, 200);
    CHECK(dialer.router.dialing_peer_count() == 1);
    run_alone(dialer, 600);
    CHECK(dialer.router.dialing_peer_count() == 0);
    platform::net_shutdown();
}

TEST_CASE("the handshake timeout ends a connection that never proves a key") {
    REQUIRE(platform::net_init());
    platform::socket listener;
    endpoint local;
    REQUIRE(open_listener(listener, 4, local));
    instance dialer(0x11, 29210, 0);
    dialer.config.handshake_timeout = ms(500);
    dialer.dial(local.port);
    REQUIRE(dialer.start());
    run_alone(dialer, 200);
    CHECK(dialer.router.handshaking_peer_count() == 1);
    run_alone(dialer, 600);
    CHECK(dialer.router.handshaking_peer_count() == 0);
    platform::net_shutdown();
}
