#include "doctest.h"

#include <algorithm>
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
    endpoint local;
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
        endpoint from;
        while (listener.accept(next.dialer, from)) {
            REQUIRE(next.target.open_tcp());
            REQUIRE(next.target.connect(endpoint(ip_loopback, target_port)));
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

bool is_lower(u8 seed, u8 other) {
    identity a;
    identity b;
    seed_profile(a, seed);
    seed_profile(b, other);
    return id_in(a, game) < id_in(b, game);
}

// The seed of the survivor, so that its id is the lower or the higher one of the two.
u8 survivor_seed(bool lower) {
    return is_lower(0x11, 0x71) == lower ? 0x11 : 0x71;
}

u8 other_seed(bool lower) {
    return survivor_seed(!lower);
}

bool greet(instance& from, instance& to) {
    return send_hello(from, to.router.product_user_id());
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

TEST_CASE("a peer that comes back on a new connection replaces its silent one") {
    for (int which = 0; which < 4; which++) {
        const bool lower = which % 2 == 0;
        const bool by_discovery = which >= 2;
        CAPTURE(lower);
        CAPTURE(by_discovery);
        REQUIRE(platform::net_init());
        instance survivor(survivor_seed(lower), 29210, first_port);
        instance gone(other_seed(lower), 29220, 0);
        survivor.config.replace_after = ms(900);
        survivor.config.handshake_timeout = ms(300);
        survivor.config.peer_seed_addresses.push_back(ip_loopback);
        gone.dial(first_port);
        REQUIRE(survivor.start());
        REQUIRE(gone.start());
        REQUIRE(pump(survivor, gone, [&]() { return settled(survivor, gone); }, 2000));

        // The old one never runs again and never closes anything, like a machine without power.
        instance back(other_seed(lower), by_discovery ? 29210 : 29230, 0);
        if (by_discovery) {
            back.config.peer_seed_addresses.push_back(ip_loopback);
        } else {
            back.dial(first_port);
        }
        REQUIRE(back.start());
        run_alone(survivor, 300);
        CHECK(survivor.events.order == "c");
        CHECK(pump(survivor, back, [&]() {
            return survivor.events.order == "cdc" && meshed(survivor, back) && survivor.idle() &&
                   back.idle();
        }, 6000));
        CHECK(greet(survivor, back));
        CHECK(greet(back, survivor));
        CHECK(pump(survivor, back, [&]() {
            return survivor.events.messages.size() == 1 && back.events.messages.size() == 1;
        }, 1000));
        CHECK(survivor.events.order == "cdc");
        // A higher id holds the new connection until the old one is silent, past the timeout too.
        CHECK((lower || back.events.order == "c"));
        platform::net_shutdown();
    }
}

TEST_CASE("two live peers replace a connection that went dead for one of them or for both") {
    for (int which = 0; which < 6; which++) {
        const bool lower = which % 2 == 0;
        const bool first_deaf = which / 2 != 1;
        const bool second_deaf = which / 2 != 0;
        CAPTURE(lower);
        CAPTURE(first_deaf);
        CAPTURE(second_deaf);
        REQUIRE(platform::net_init());
        instance first(survivor_seed(lower), 29210, first_port);
        instance second(other_seed(lower), 29220, first_port + 20);
        relay to_second(first_port + 20);
        relay to_first(first_port);
        first.config.replace_after = ms(500);
        second.config.replace_after = ms(500);
        first.dial(to_second.local.port);
        second.dial(to_first.local.port);
        REQUIRE(first.start());
        REQUIRE(second.start());
        // Both talk all the time, so only a dead connection is silent.
        const auto run = [&]() {
            to_second.run();
            to_first.run();
            greet(first, second);
            greet(second, first);
        };
        REQUIRE(pump(first, second, [&]() {
            run();
            return meshed(first, second) && first.idle() && second.idle();
        }, 4000));
        first.events.order = second.events.order = "c";

        to_second.deafen(first_deaf, second_deaf);
        to_first.deafen(second_deaf, first_deaf);
        CHECK(pump(first, second, [&]() {
            run();
            return first.events.order == "cdc" && second.events.order == "cdc" &&
                   first.idle() && second.idle();
        }, 8000));
        first.events.messages.clear();
        second.events.messages.clear();
        CHECK(pump(first, second, [&]() {
            run();
            return first.events.messages.size() > 20 && second.events.messages.size() > 20;
        }, 1000));
        CHECK(first.events.order == "cdc");
        CHECK(second.events.order == "cdc");
        platform::net_shutdown();
    }
}

TEST_CASE("the advertisement of a connected peer starts a dial only while it is silent") {
    for (int which = 0; which < 2; which++) {
        CAPTURE(which);
        REQUIRE(platform::net_init());
        instance survivor(survivor_seed(which == 0), 29210, first_port);
        instance gone(other_seed(which == 0), 29220, 0);
        survivor.config.replace_after = ms(500);
        gone.dial(first_port);
        REQUIRE(survivor.start());
        REQUIRE(gone.start());
        REQUIRE(pump(survivor, gone, [&]() { return settled(survivor, gone); }, 2000));

        platform::socket listener;
        endpoint local;
        REQUIRE(open_listener(listener, 4, local));
        platform::socket sender;
        REQUIRE(sender.open_udp());
        const std::vector<u8> datagram =
            advertisement_of(gone.router.product_user_id(), game, local.port);
        for (int silent = 0; silent < 2; silent++) {
            CAPTURE(silent);
            REQUIRE(sender.send_to(datagram.data(), datagram.size(),
                                   endpoint(ip_loopback, survivor.router.discovery_port())) > 0);
            run_alone(survivor, 50);
            CHECK(survivor.router.dialing_peer_count() + survivor.router.handshaking_peer_count() ==
                  static_cast<std::size_t>(silent));
            run_alone(survivor, 600);
        }
        platform::net_shutdown();
    }
}

TEST_CASE("a live peer is not replaced by a second game with the same key") {
    for (int which = 0; which < 2; which++) {
        CAPTURE(which);
        REQUIRE(platform::net_init());
        instance survivor(survivor_seed(which == 0), 29210, first_port);
        instance live(other_seed(which == 0), 29220, 0);
        instance copy(other_seed(which == 0), 29230, 0);
        survivor.config.replace_after = ms(500);
        live.dial(first_port);
        copy.dial(first_port);
        REQUIRE(survivor.start());
        REQUIRE(live.start());
        REQUIRE(pump(survivor, live, [&]() { return settled(survivor, live); }, 2000));

        REQUIRE(copy.start());
        const std::chrono::steady_clock::time_point end = std::chrono::steady_clock::now() + ms(2500);
        std::chrono::steady_clock::time_point next = std::chrono::steady_clock::now();
        std::chrono::steady_clock::duration slowest(0);
        while (std::chrono::steady_clock::now() < end) {
            const std::chrono::steady_clock::time_point turn = std::chrono::steady_clock::now();
            if (turn >= next) { // rarely enough that mostly nothing waits to be read
                greet(live, survivor);
                next = turn + ms(100);
            }
            live.router.cb_run_frame();
            copy.router.cb_run_frame();
            survivor.router.cb_run_frame();
            std::this_thread::sleep_for(ms(1));
            slowest = std::max(slowest, std::chrono::steady_clock::now() - turn);
        }
        CAPTURE(std::chrono::duration_cast<std::chrono::milliseconds>(slowest).count());
        CHECK(survivor.events.order == "c");
        CHECK(live.events.order == "c");
        CHECK(copy.router.peer_count() == 0);
        platform::net_shutdown();
    }
}

TEST_CASE("a peer that wakes from a loading screen keeps its connection") {
    for (int which = 0; which < 2; which++) {
        CAPTURE(which);
        REQUIRE(platform::net_init());
        instance awake(survivor_seed(which == 0), 29210, 0);
        instance asleep(other_seed(which == 0), 29220, first_port);
        awake.config.replace_after = ms(500);
        asleep.config.replace_after = ms(500);
        awake.config.handshake_timeout = ms(800);
        awake.dial(first_port);
        REQUIRE(asleep.start());
        REQUIRE(awake.start());
        REQUIRE(pump(awake, asleep, [&]() { return settled(awake, asleep); }, 2000));

        // Longer than the advertise interval, so the sleeper speaks as soon as it wakes.
        std::size_t most = 0;
        for (int i = 0; i < 50; i++) {
            run_alone(awake, 50);
            most = std::max(most, awake.router.handshaking_peer_count() +
                                      awake.router.dialing_peer_count());
        }
        CHECK(most == 1);
        CHECK(pump(awake, asleep, [&]() { return awake.idle() && asleep.idle(); }, 2000));
        run_alone(asleep, 20);
        CHECK(pump(awake, asleep, [&]() { return settled(awake, asleep); }, 1000));
        platform::net_shutdown();
    }
}
