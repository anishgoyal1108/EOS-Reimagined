#include "doctest.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "abandoned_call.h"
#include "common/byte_buffer.h"
#include "common/log.h"
#include "core/callback_manager.h"
#include "core/config.h"
#include "core/i_run_network.h"
#include "core/runtime.h"
#include "core/settings.h"
#include "core/tracer.h"
#include "interfaces/connect.h"
#include "interfaces/lobby.h"
#include "interfaces/p2p.h"
#include "interfaces/presence.h"
#include "interfaces/sessions.h"
#include "net/message_router.h"
#include "net/messages.h"
#include "net/wire.h"
#include "platform/paths.h"
#include "platform/socket.h"

#include "fixed_profile.h"
#include "router_instance.h"

using namespace eosr;

namespace {

// Records how many envelopes it received and the last decoded username.
struct capture_listener : i_run_network {
    int count;
    std::string last_username;
    std::string last_source;
    std::string last_destination;
    std::string last_game;

    capture_listener() : count(0) {}

    bool on_network_message(const net_envelope& msg) {
        count++;
        last_source = msg.source_id;
        last_destination = msg.dest_id;
        last_game = msg.game_id;
        byte_reader reader(msg.payload.data(), msg.payload.size());
        emu_infos info;
        if (deserialize(reader, info)) {
            last_username = info.username;
        }
        return true;
    }
};

struct unregistering_listener : capture_listener {
    message_router* router;

    explicit unregistering_listener(message_router& value) : router(&value) {}

    bool on_network_message(const net_envelope& msg) {
        capture_listener::on_network_message(msg);
        router->unregister_listener(message_type::emu_infos_response, this);
        return true;
    }
};

struct registering_listener : capture_listener {
    message_router* router;
    i_run_network* listener_to_add;

    registering_listener(message_router& value, i_run_network& added)
        : router(&value), listener_to_add(&added) {}

    bool on_network_message(const net_envelope& msg) {
        capture_listener::on_network_message(msg);
        router->register_listener(message_type::emu_infos_response, listener_to_add);
        return true;
    }
};

struct unregistering_other_listener : capture_listener {
    message_router* router;
    i_run_network* listener_to_remove;

    unregistering_other_listener(message_router& value, i_run_network& removed)
        : router(&value), listener_to_remove(&removed) {}

    bool on_network_message(const net_envelope& msg) {
        capture_listener::on_network_message(msg);
        router->unregister_listener(message_type::emu_infos_response, listener_to_remove);
        return true;
    }
};

struct blocking_listener : i_run_network {
    std::mutex mutex;
    std::condition_variable changed;
    bool entered;
    bool proceed;

    blocking_listener() : entered(false), proceed(false) {}

    bool on_network_message(const net_envelope&) {
        std::unique_lock<std::mutex> lock(mutex);
        entered = true;
        changed.notify_all();
        while (!proceed) {
            changed.wait(lock);
        }
        return true;
    }
};

struct ordered_peer_listener : i_run_network {
    struct event {
        message_type type;
        std::string source;
    };

    std::vector<event> events;
    std::vector<std::string> present;

    bool on_network_message(const net_envelope& msg) {
        const message_type type = static_cast<message_type>(msg.type_tag);
        event observed;
        observed.type = type;
        observed.source = msg.source_id;
        events.push_back(observed);

        std::vector<std::string>::iterator found =
            std::find(present.begin(), present.end(), msg.source_id);
        if (type == message_type::emu_infos_response) {
            if (found == present.end()) {
                present.push_back(msg.source_id);
            }
        } else if (type == message_type::peer_disconnected && found != present.end()) {
            present.erase(found);
        }
        return true;
    }

    std::size_t position(message_type type, const std::string& source) const {
        for (std::size_t i = 0; i < events.size(); ++i) {
            if (events[i].type == type && events[i].source == source) {
                return i;
            }
        }
        return events.size();
    }
};

struct reentrant_peer_listener : ordered_peer_listener {
    message_router* router;
    std::vector<std::string> closing_peers;
    bool reentered;
    bool send_result;

    explicit reentrant_peer_listener(message_router& value)
        : router(&value), reentered(false), send_result(true) {}

    bool on_network_message(const net_envelope& msg) {
        ordered_peer_listener::on_network_message(msg);
        if (msg.type_tag != static_cast<u16>(message_type::emu_infos_response) || reentered) {
            return true;
        }
        reentered = true;

        std::string other;
        for (std::size_t i = 0; i < closing_peers.size(); ++i) {
            if (closing_peers[i] != msg.source_id) {
                other = closing_peers[i];
                break;
            }
        }
        REQUIRE_FALSE(other.empty());
        net_envelope reply;
        reply.type_tag = static_cast<u16>(message_type::emu_infos_response);
        reply.dest_id = other;
        reply.game_id = "test-game";
        send_result = router->send(reply);
        router->cb_run_frame();
        return true;
    }
};

net_envelope make_envelope(message_type type, const std::string& username) {
    emu_infos info;
    info.appid = "CrabTest";
    info.username = username;
    byte_writer payload;
    serialize(payload, info);

    net_envelope e;
    e.type_tag = static_cast<u16>(type);
    e.source_id = "0123456789abcdef0123456789abcdef";
    e.game_id = "CrabTest";
    e.payload = payload.data();
    return e;
}

// Pump the router until the predicate holds or a bounded number of ticks elapse.
template<class Predicate>
void pump_until(message_router& router, Predicate done) {
    for (int i = 0; i < 200 && !done(); i++) {
        router.cb_run_frame();
        if (!done()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
}

// A private discovery range on loopback, so the tests never advertise onto the real network.
net_config test_config(u16 first, u16 slots = 4) {
    net_config config;
    config.discovery_port_first = first;
    config.discovery_port_last = static_cast<u16>(first + slots - 1);
    config.broadcast_addresses.push_back(platform::ip_loopback);
    return config;
}

// A router does not start without a key; no peer turns up here.
bool start_router(message_router& router, u16 first, u8 seed = 0x51, u16 slots = 4) {
    identity profile;
    test::seed_profile(profile, seed);
    router.set_identity(profile, "test-game", "", "");
    router.set_config(test_config(first, slots));
    return router.start();
}

struct restarting_listener : capture_listener {
    message_router* router;
    u16 port;
    u8 seed;
    bool attempted;
    bool restarted;

    restarting_listener(message_router& value, u16 first, u8 profile_seed)
        : router(&value), port(first), seed(profile_seed), attempted(false), restarted(false) {}

    bool on_network_message(const net_envelope& msg) {
        capture_listener::on_network_message(msg);
        if (!attempted) {
            attempted = true;
            router->stop();
            restarted = start_router(*router, port, seed);
        }
        return true;
    }
};

struct stopping_listener : capture_listener {
    message_router* router;

    explicit stopping_listener(message_router& value) : router(&value) {}

    bool on_network_message(const net_envelope& msg) {
        capture_listener::on_network_message(msg);
        router->stop();
        return true;
    }
};

struct throwing_listener : i_run_network {
    int count;
    throwing_listener() : count(0) {}

    bool on_network_message(const net_envelope&) {
        ++count;
        throw std::runtime_error("listener failure");
    }
};

struct datagram_drop_listener : i_run_network {
    message_router* receiver;
    message_router* sender;
    bool active;
    bool overtaken;
    bool terminal_seen;
    int datagrams;
    int disconnects;

    datagram_drop_listener(message_router& receiver_value, message_router& sender_value)
        : receiver(&receiver_value), sender(&sender_value), active(false), overtaken(false),
          terminal_seen(false), datagrams(0), disconnects(0) {}

    bool on_network_message(const net_envelope& msg) {
        if (msg.type_tag == static_cast<u16>(message_type::peer_disconnected)) {
            ++disconnects;
            overtaken = overtaken || active;
            return true;
        }
        if (msg.type_tag != static_cast<u16>(message_type::p2p_data)) {
            return true;
        }

        ++datagrams;
        active = true;
        sender->stop();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        net_envelope reply;
        reply.type_tag = static_cast<u16>(message_type::emu_infos_response);
        reply.dest_id = msg.source_id;
        reply.game_id = "test-game";
        for (int attempt = 0; attempt < 32 && !terminal_seen; ++attempt) {
            terminal_seen = !receiver->send(reply);
            if (!terminal_seen) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }
        receiver->cb_run_frame();
        active = false;
        return true;
    }
};

template<class Predicate>
void pump_pair(message_router& first, message_router& second, Predicate done) {
    for (int i = 0; i < 1000 && !done(); ++i) {
        first.cb_run_frame();
        second.cb_run_frame();
        if (!done()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }
}

template<class Predicate>
void pump_group(std::vector<std::unique_ptr<message_router> >& routers, Predicate done) {
    for (int i = 0; i < 2500 && !done(); ++i) {
        for (std::size_t j = 0; j < routers.size(); ++j) {
            routers[j]->cb_run_frame();
        }
        if (!done()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }
}

// The length prefix grows with the payload, so one step may not be exact.
void size_envelope(net_envelope& envelope, std::size_t target) {
    envelope.payload.clear();
    for (int i = 0; i < 8; ++i) {
        byte_writer writer;
        serialize(writer, envelope);
        if (writer.data().size() == target) {
            return;
        }
        if (writer.data().size() < target) {
            envelope.payload.resize(envelope.payload.size() + target - writer.data().size());
        } else {
            const std::size_t excess = writer.data().size() - target;
            REQUIRE(envelope.payload.size() >= excess);
            envelope.payload.resize(envelope.payload.size() - excess);
        }
    }
    byte_writer writer;
    serialize(writer, envelope);
    REQUIRE(writer.data().size() == target);
}

} // namespace

TEST_CASE("the router delivers a self-sent message to its registered listener") {
    REQUIRE(platform::net_init());
    message_router router;
    REQUIRE(start_router(router, 45700));

    capture_listener listener;
    router.register_listener(message_type::emu_infos_response, &listener);

    REQUIRE(router.send_to_self(make_envelope(message_type::emu_infos_response, "InfernusHawk")));
    pump_until(router, [&]() { return listener.count == 1; });

    REQUIRE(listener.count == 1);
    CHECK(listener.last_username == "InfernusHawk");

    router.stop();
    platform::net_shutdown();
}

TEST_CASE("the router does not deliver a message of an unregistered type") {
    REQUIRE(platform::net_init());
    message_router router;
    REQUIRE(start_router(router, 45700));

    capture_listener listener;
    router.register_listener(message_type::emu_infos_response, &listener);

    // Send a different type than the one the listener registered for.
    REQUIRE(router.send_to_self(make_envelope(message_type::emu_infos_request, "nobody")));
    for (int i = 0; i < 30; i++) {
        router.cb_run_frame();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK(listener.count == 0);

    router.stop();
    platform::net_shutdown();
}

TEST_CASE("an unregistered listener stops receiving") {
    REQUIRE(platform::net_init());
    message_router router;
    REQUIRE(start_router(router, 45700));

    capture_listener listener;
    router.register_listener(message_type::emu_infos_response, &listener);
    router.unregister_listener(message_type::emu_infos_response, &listener);

    REQUIRE(router.send_to_self(make_envelope(message_type::emu_infos_response, "gone")));
    for (int i = 0; i < 30; i++) {
        router.cb_run_frame();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK(listener.count == 0);

    router.stop();
    platform::net_shutdown();
}

TEST_CASE("listener mutation during dispatch takes effect on the next message") {
    REQUIRE(platform::net_init());
    message_router router;
    REQUIRE(start_router(router, 45700));

    unregistering_listener removes_itself(router);
    capture_listener stable;
    router.register_listener(message_type::emu_infos_response, &removes_itself);
    router.register_listener(message_type::emu_infos_response, &stable);

    REQUIRE(router.send_to_self(make_envelope(message_type::emu_infos_response, "first")));
    pump_until(router, [&]() { return stable.count == 1; });
    REQUIRE(removes_itself.count == 1);
    REQUIRE(stable.count == 1);

    REQUIRE(router.send_to_self(make_envelope(message_type::emu_infos_response, "second")));
    pump_until(router, [&]() { return stable.count == 2; });
    CHECK(removes_itself.count == 1);
    CHECK(stable.count == 2);

    router.stop();
    platform::net_shutdown();
}

TEST_CASE("a listener registered during dispatch does not receive the current message") {
    REQUIRE(platform::net_init());
    message_router router;
    REQUIRE(start_router(router, 45700));

    capture_listener added;
    registering_listener registrar(router, added);
    router.register_listener(message_type::emu_infos_response, &registrar);

    REQUIRE(router.send_to_self(make_envelope(message_type::emu_infos_response, "first")));
    pump_until(router, [&]() { return registrar.count == 1; });
    REQUIRE(registrar.count == 1);
    CHECK(added.count == 0);

    REQUIRE(router.send_to_self(make_envelope(message_type::emu_infos_response, "second")));
    pump_until(router, [&]() { return added.count == 1; });
    CHECK(registrar.count == 2);
    CHECK(added.count == 1);

    router.stop();
    platform::net_shutdown();
}

TEST_CASE("duplicate and null listener registrations are ignored") {
    REQUIRE(platform::net_init());
    message_router router;
    REQUIRE(start_router(router, 45700));

    capture_listener listener;
    router.register_listener(message_type::emu_infos_response, &listener);
    router.register_listener(message_type::emu_infos_response, &listener);
    router.register_listener(message_type::emu_infos_response, 0);

    REQUIRE(router.send_to_self(make_envelope(message_type::emu_infos_response, "once")));
    pump_until(router, [&]() { return listener.count == 1; });
    CHECK(listener.count == 1);

    router.stop();
    platform::net_shutdown();
}

TEST_CASE("the router can stop and restart while retaining registrations") {
    REQUIRE(platform::net_init());
    message_router router;
    capture_listener listener;
    router.register_listener(message_type::emu_infos_response, &listener);

    CHECK_FALSE(router.send_to_self(make_envelope(message_type::emu_infos_response, "stopped")));
    REQUIRE(start_router(router, 45700));
    router.stop();
    router.stop();
    REQUIRE(start_router(router, 45700));

    REQUIRE(router.send_to_self(make_envelope(message_type::emu_infos_response, "restarted")));
    pump_until(router, [&]() { return listener.count == 1; });
    CHECK(listener.count == 1);
    CHECK(listener.last_username == "restarted");

    router.stop();
    platform::net_shutdown();
}

TEST_CASE("an earlier listener can retire a later listener before its callback begins") {
    REQUIRE(platform::net_init());
    message_router router;
    REQUIRE(start_router(router, 45700));

    capture_listener retired_before_call;
    unregistering_other_listener retires_later(router, retired_before_call);
    router.register_listener(message_type::emu_infos_response, &retires_later);
    router.register_listener(message_type::emu_infos_response, &retired_before_call);

    REQUIRE(router.send_to_self(make_envelope(message_type::emu_infos_response, "first")));
    pump_until(router, [&]() { return retires_later.count == 1; });
    CHECK(retires_later.count == 1);
    CHECK(retired_before_call.count == 0);

    router.stop();
    platform::net_shutdown();
}

TEST_CASE("unregister_listener waits for an in-flight callback") {
    REQUIRE(platform::net_init());
    message_router router;
    REQUIRE(start_router(router, 45700));

    blocking_listener listener;
    router.register_listener(message_type::emu_infos_response, &listener);
    REQUIRE(router.send_to_self(make_envelope(message_type::emu_infos_response, "blocked")));

    std::thread pump_thread([&]() { router.cb_run_frame(); });
    {
        std::unique_lock<std::mutex> lock(listener.mutex);
        while (!listener.entered) {
            listener.changed.wait(lock);
        }
    }

    std::atomic<bool> unregister_finished(false);
    std::thread unregister_thread([&]() {
        router.unregister_listener(message_type::emu_infos_response, &listener);
        unregister_finished.store(true);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    CHECK_FALSE(unregister_finished.load());

    {
        std::lock_guard<std::mutex> lock(listener.mutex);
        listener.proceed = true;
        listener.changed.notify_all();
    }
    pump_thread.join();
    unregister_thread.join();
    CHECK(unregister_finished.load());

    router.stop();
    platform::net_shutdown();
}

TEST_CASE("the self route owns its identity and refuses transport-only routing") {
    REQUIRE(platform::net_init());
    message_router router;
    REQUIRE(start_router(router, 45700));

    capture_listener listener;
    router.register_listener(message_type::emu_infos_response, &listener);

    net_envelope forged = make_envelope(message_type::emu_infos_response, "local");
    forged.source_id = "forged-peer";
    forged.game_id = "other-game";
    forged.dest_id = router.product_user_id();
    REQUIRE(router.send_to_self(forged));
    pump_until(router, [&]() { return listener.count == 1; });
    REQUIRE(listener.count == 1);
    CHECK(listener.last_source == router.product_user_id());
    CHECK(listener.last_destination == router.product_user_id());
    CHECK(listener.last_game == "test-game");

    forged.dest_id = "some-other-peer";
    CHECK_FALSE(router.send_to_self(forged));
    forged.dest_id.clear();
    forged.type_tag = static_cast<u16>(message_type::net_advertise);
    CHECK_FALSE(router.send_to_self(forged));
    forged.type_tag = static_cast<u16>(message_type::peer_connected);
    CHECK_FALSE(router.send_to_self(forged));
    forged.type_tag = static_cast<u16>(message_type::peer_disconnected);
    CHECK_FALSE(router.send_to_self(forged));
    CHECK(listener.count == 1);

    router.stop();
    platform::net_shutdown();
}

TEST_CASE("one self stream has a hard frame-dispatch budget per tick") {
    REQUIRE(platform::net_init());
    message_router router;
    REQUIRE(start_router(router, 45700));

    capture_listener listener;
    router.register_listener(message_type::emu_infos_response, &listener);
    const std::size_t budget = message_router::stream_frame_capacity_per_tick();
    REQUIRE(budget > 0);
    net_envelope minimal;
    minimal.type_tag = static_cast<u16>(message_type::emu_infos_response);
    for (std::size_t i = 0; i < budget + 1; ++i) {
        REQUIRE(router.send_to_self(minimal));
    }

    router.cb_run_frame();
    CHECK(listener.count == static_cast<int>(budget));
    router.cb_run_frame();
    CHECK(listener.count == static_cast<int>(budget + 1));

    router.stop();
    platform::net_shutdown();
}

TEST_CASE("a maximum-size self frame is bounded and the queue recovers") {
    REQUIRE(platform::net_init());
    message_router router;
    REQUIRE(start_router(router, 45700));

    capture_listener listener;
    router.register_listener(message_type::emu_infos_response, &listener);
    net_envelope large;
    large.type_tag = static_cast<u16>(message_type::emu_infos_response);
    large.source_id = router.product_user_id();
    large.game_id = "test-game";
    size_envelope(large, max_message_size);

    REQUIRE(router.send_to_self(large));
    CHECK(router.pending_output_bytes() == static_cast<std::size_t>(max_message_size) + 4u);
    CHECK(router.pending_output_bytes() <= message_router::aggregate_output_capacity());
    CHECK_FALSE(router.send_to_self(
        make_envelope(message_type::emu_infos_response, "queue-is-full")));

    pump_until(router, [&]() { return listener.count == 1; });
    CHECK(listener.count == 1);
    CHECK(router.pending_output_bytes() == 0);
    REQUIRE(router.send_to_self(
        make_envelope(message_type::emu_infos_response, "queue-recovered")));
    pump_until(router, [&]() { return listener.count == 2; });
    CHECK(listener.count == 2);
    CHECK(listener.last_username == "queue-recovered");

    router.stop();
    platform::net_shutdown();
}

TEST_CASE("per-peer and aggregate authenticated output queues have hard caps") {
    REQUIRE(platform::net_init());

    std::vector<std::unique_ptr<message_router> > routers;
    for (u8 i = 0; i < 6; ++i) {
        std::unique_ptr<message_router> router(new message_router());
        REQUIRE(start_router(*router, 45880, static_cast<u8>(0x61 + i * 2), 8));
        routers.push_back(std::move(router));
    }
    pump_group(routers, [&]() {
        return routers[0]->peer_count() == 5 && routers[0]->pending_output_bytes() == 0;
    });
    REQUIRE(routers[0]->peer_count() == 5);
    REQUIRE(routers[0]->pending_output_bytes() == 0);

    const std::vector<std::string> peers = routers[0]->peer_ids();
    REQUIRE(peers.size() == 5);
    net_envelope large;
    large.type_tag = static_cast<u16>(message_type::emu_infos_response);
    large.source_id = routers[0]->product_user_id();
    large.dest_id = peers[0];
    large.game_id = "test-game";
    // Large enough that one flush cannot send it all.
    size_envelope(large, static_cast<std::size_t>(max_message_size) - 256u);

    REQUIRE(routers[0]->send(large));
    const std::size_t after_first = routers[0]->pending_output_bytes();
    REQUIRE(after_first > 0);
    REQUIRE(after_first < message_router::aggregate_output_capacity());
    // Aggregate capacity still has ample room; this rejection is the first peer's own 4 MiB cap.
    CHECK_FALSE(routers[0]->send(large));
    CHECK(routers[0]->pending_output_bytes() == after_first);
    CHECK(routers[0]->peer_count() == 5);

    // The full first peer refuses the whole broadcast.
    large.dest_id.clear();
    size_envelope(large, static_cast<std::size_t>(max_message_size) - 256u);
    CHECK_FALSE(routers[0]->send(large));
    CHECK(routers[0]->pending_output_bytes() == after_first);

    for (std::size_t i = 1; i < 4; ++i) {
        large.dest_id = peers[i];
        REQUIRE(routers[0]->send(large));
    }
    const std::size_t aggregate_full = routers[0]->pending_output_bytes();
    REQUIRE(aggregate_full <= message_router::aggregate_output_capacity());
    large.dest_id = peers[4];
    CHECK_FALSE(routers[0]->send(large));
    CHECK(routers[0]->pending_output_bytes() == aggregate_full);
    CHECK(routers[0]->peer_count() == 5);

    for (std::size_t i = 0; i < routers.size(); ++i) {
        routers[i]->stop();
    }
    platform::net_shutdown();
}

TEST_CASE("authenticated peers cannot inject synthetic lifecycle events") {
    REQUIRE(platform::net_init());
    message_router first;
    message_router second;
    REQUIRE(start_router(first, 45900, 0xa1));
    REQUIRE(start_router(second, 45900, 0xb2));

    capture_listener connected;
    capture_listener disconnected;
    capture_listener transport_control;
    capture_listener ordinary;
    second.register_listener(message_type::peer_connected, &connected);
    second.register_listener(message_type::peer_disconnected, &disconnected);
    second.register_listener(message_type::net_advertise, &transport_control);
    second.register_listener(message_type::emu_infos_response, &ordinary);
    pump_pair(first, second, [&]() {
        return first.peer_count() == 1 && second.peer_count() == 1;
    });
    REQUIRE(first.peer_count() == 1);
    REQUIRE(second.peer_count() == 1);
    REQUIRE(connected.count == 1);

    net_envelope forged;
    forged.source_id = first.product_user_id();
    forged.dest_id = second.product_user_id();
    forged.game_id = "test-game";
    forged.type_tag = static_cast<u16>(message_type::peer_connected);
    REQUIRE(first.send(forged));
    forged.type_tag = static_cast<u16>(message_type::peer_disconnected);
    REQUIRE(first.send(forged));
    forged.type_tag = static_cast<u16>(message_type::net_advertise);
    forged.payload.assign(1, 0xff); // malformed, but still authenticated transport control
    REQUIRE(first.send(forged));

    net_envelope valid = make_envelope(message_type::emu_infos_response, "stream-still-live");
    valid.source_id = first.product_user_id();
    valid.dest_id = second.product_user_id();
    valid.game_id = "test-game";
    REQUIRE(first.send(valid));
    pump_pair(first, second, [&]() { return ordinary.count == 1; });
    REQUIRE(ordinary.count == 1);
    CHECK(ordinary.last_source == first.product_user_id());
    CHECK(connected.count == 1);
    CHECK(disconnected.count == 0);
    CHECK(transport_control.count == 0);
    CHECK(first.peer_count() == 1);
    CHECK(second.peer_count() == 1);

    first.stop();
    second.stop();
    platform::net_shutdown();
}

TEST_CASE("final authenticated frames precede disconnect cleanup for every closing peer") {
    REQUIRE(platform::net_init());

    std::vector<std::unique_ptr<message_router> > routers;
    for (u8 i = 0; i < 3; ++i) {
        std::unique_ptr<message_router> router(new message_router());
        REQUIRE(start_router(*router, 45960, static_cast<u8>(0xc1 + i * 2), 6));
        routers.push_back(std::move(router));
    }

    ordered_peer_listener observed;
    routers[0]->register_listener(message_type::emu_infos_response, &observed);
    routers[0]->register_listener(message_type::peer_disconnected, &observed);
    pump_group(routers, [&]() {
        return routers[0]->peer_count() == 2 && routers[1]->peer_count() == 2 &&
               routers[2]->peer_count() == 2;
    });
    REQUIRE(routers[0]->peer_count() == 2);
    REQUIRE(routers[1]->peer_count() == 2);
    REQUIRE(routers[2]->peer_count() == 2);

    const std::string receiver_id = routers[0]->product_user_id();
    std::vector<std::string> closing_ids;
    for (std::size_t i = 1; i < routers.size(); ++i) {
        closing_ids.push_back(routers[i]->product_user_id());
        net_envelope final = make_envelope(message_type::emu_infos_response, "final-frame");
        final.source_id = closing_ids.back();
        final.dest_id = receiver_id;
        final.game_id = "test-game";
        REQUIRE(routers[i]->send(final));
    }

    // The end of the stream stands behind the last frame, so one read finds both.
    routers[1]->stop();
    routers[2]->stop();
    pump_until(*routers[0], [&]() { return observed.events.size() == 4; });

    REQUIRE(observed.events.size() == 4);
    for (std::size_t i = 0; i < closing_ids.size(); ++i) {
        const std::size_t message =
            observed.position(message_type::emu_infos_response, closing_ids[i]);
        const std::size_t disconnected =
            observed.position(message_type::peer_disconnected, closing_ids[i]);
        REQUIRE(message < observed.events.size());
        REQUIRE(disconnected < observed.events.size());
        CHECK(message < disconnected);
    }
    // With the disconnect first, both peers would be here again.
    CHECK(observed.present.empty());
    CHECK(routers[0]->peer_count() == 0);

    routers[0]->stop();
    platform::net_shutdown();
}

TEST_CASE("reentrant drain and send cannot overtake or duplicate cached peer messages") {
    REQUIRE(platform::net_init());

    std::vector<std::unique_ptr<message_router> > routers;
    for (u8 i = 0; i < 3; ++i) {
        std::unique_ptr<message_router> router(new message_router());
        REQUIRE(start_router(*router, 45970, static_cast<u8>(0xd1 + i * 2), 6));
        routers.push_back(std::move(router));
    }

    reentrant_peer_listener observed(*routers[0]);
    routers[0]->register_listener(message_type::emu_infos_response, &observed);
    routers[0]->register_listener(message_type::peer_disconnected, &observed);
    pump_group(routers, [&]() {
        return routers[0]->peer_count() == 2 && routers[1]->peer_count() == 2 &&
               routers[2]->peer_count() == 2;
    });
    REQUIRE(routers[0]->peer_count() == 2);
    REQUIRE(routers[1]->peer_count() == 2);
    REQUIRE(routers[2]->peer_count() == 2);

    const std::string receiver_id = routers[0]->product_user_id();
    for (std::size_t i = 1; i < routers.size(); ++i) {
        observed.closing_peers.push_back(routers[i]->product_user_id());
        for (int frame = 0; frame < 2; ++frame) {
            net_envelope final = make_envelope(message_type::emu_infos_response, "cached-final");
            final.dest_id = receiver_id;
            final.game_id = "test-game";
            REQUIRE(routers[i]->send(final));
        }
    }

    routers[1]->stop();
    routers[2]->stop();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    pump_until(*routers[0], [&]() { return observed.events.size() == 6; });

    REQUIRE(observed.reentered);
    CHECK_FALSE(observed.send_result);
    REQUIRE(observed.events.size() == 6);
    for (std::size_t peer = 0; peer < observed.closing_peers.size(); ++peer) {
        std::size_t messages = 0;
        std::size_t disconnects = 0;
        std::size_t last_message = observed.events.size();
        std::size_t disconnected = observed.events.size();
        for (std::size_t event = 0; event < observed.events.size(); ++event) {
            if (observed.events[event].source != observed.closing_peers[peer]) {
                continue;
            }
            if (observed.events[event].type == message_type::emu_infos_response) {
                ++messages;
                last_message = event;
            } else if (observed.events[event].type == message_type::peer_disconnected) {
                ++disconnects;
                disconnected = event;
            }
        }
        CHECK(messages == 2);
        CHECK(disconnects == 1);
        REQUIRE(last_message < observed.events.size());
        REQUIRE(disconnected < observed.events.size());
        CHECK(last_message < disconnected);
    }
    CHECK(observed.present.empty());
    CHECK(routers[0]->peer_count() == 0);

    routers[0]->stop();
    platform::net_shutdown();
}

TEST_CASE("a terminal send quarantines the peer until one bounded drain") {
    REQUIRE(platform::net_init());
    message_router receiver;
    message_router closing;
    REQUIRE(start_router(receiver, 45980, 0xe1));
    REQUIRE(start_router(closing, 45980, 0xe3));

    capture_listener disconnected;
    receiver.register_listener(message_type::peer_disconnected, &disconnected);
    pump_pair(receiver, closing, [&]() {
        return receiver.peer_count() == 1 && closing.peer_count() == 1;
    });
    REQUIRE(receiver.peer_count() == 1);
    REQUIRE(closing.peer_count() == 1);

    const std::string closing_id = closing.product_user_id();
    closing.stop();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));

    net_envelope failed_send;
    failed_send.type_tag = static_cast<u16>(message_type::emu_infos_response);
    failed_send.dest_id = closing_id;
    failed_send.game_id = "test-game";
    bool terminal_seen = false;
    for (int attempt = 0; attempt < 32 && !terminal_seen; ++attempt) {
        terminal_seen = !receiver.send(failed_send);
        if (!terminal_seen) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    REQUIRE(terminal_seen);
    CHECK_FALSE(receiver.send(failed_send));
    CHECK(disconnected.count == 0);

    pump_until(receiver, [&]() { return disconnected.count == 1; });
    REQUIRE(disconnected.count == 1);
    CHECK(disconnected.last_source == closing_id);
    CHECK(receiver.peer_count() == 0);
    for (int tick = 0; tick < 10; ++tick) {
        receiver.cb_run_frame();
    }
    CHECK(disconnected.count == 1);

    receiver.stop();
    platform::net_shutdown();
}

TEST_CASE("EOF preserves authenticated frames beyond one tick budget before disconnect") {
    REQUIRE(platform::net_init());
    message_router receiver;
    message_router sender;
    REQUIRE(start_router(receiver, 46040, 0xc5));
    REQUIRE(start_router(sender, 46040, 0xc7));
    pump_pair(receiver, sender, [&]() {
        return receiver.peer_count() == 1 && sender.peer_count() == 1;
    });
    REQUIRE(receiver.peer_count() == 1);
    REQUIRE(sender.peer_count() == 1);

    capture_listener messages;
    capture_listener disconnected;
    receiver.register_listener(message_type::emu_infos_response, &messages);
    receiver.register_listener(message_type::peer_disconnected, &disconnected);
    const std::size_t budget = message_router::stream_frame_capacity_per_tick();
    REQUIRE(budget > 0);
    net_envelope minimal;
    minimal.type_tag = static_cast<u16>(message_type::emu_infos_response);
    minimal.dest_id = receiver.product_user_id();
    minimal.game_id = "test-game";
    for (std::size_t frame = 0; frame < budget + 1; ++frame) {
        REQUIRE(sender.send(minimal));
    }
    sender.stop();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));

    receiver.cb_run_frame();
    CHECK(messages.count <= static_cast<int>(budget));
    CHECK(disconnected.count == 0);
    pump_until(receiver, [&]() { return disconnected.count == 1; });
    CHECK(messages.count == static_cast<int>(budget + 1));
    CHECK(disconnected.count == 1);
    CHECK(receiver.peer_count() == 0);

    receiver.stop();
    platform::net_shutdown();
}

TEST_CASE("stop delivers what is still queued to a peer that keeps reading") {
    REQUIRE(platform::net_init());
    message_router receiver;
    message_router sender;
    REQUIRE(start_router(receiver, 46060, 0xc9));
    REQUIRE(start_router(sender, 46060, 0xcb));
    pump_pair(receiver, sender, [&]() {
        return receiver.peer_count() == 1 && sender.peer_count() == 1;
    });
    REQUIRE(receiver.peer_count() == 1);
    REQUIRE(sender.peer_count() == 1);

    capture_listener messages;
    capture_listener disconnected;
    receiver.register_listener(message_type::emu_infos_response, &messages);
    receiver.register_listener(message_type::peer_disconnected, &disconnected);
    net_envelope large;
    large.type_tag = static_cast<u16>(message_type::emu_infos_response);
    large.dest_id = receiver.product_user_id();
    large.game_id = "test-game";
    size_envelope(large, 1024 * 1024);
    REQUIRE(sender.send(large));
    REQUIRE(sender.pending_output_bytes() > 0);

    std::thread stopping([&]() { sender.stop(); });
    pump_until(receiver, [&]() { return disconnected.count == 1; });
    stopping.join();
    CHECK(messages.count == 1);
    CHECK(disconnected.count == 1);

    receiver.stop();
    platform::net_shutdown();
}

TEST_CASE("stop returns in bounded time when a peer neither reads nor closes") {
    REQUIRE(platform::net_init());
    message_router silent;
    message_router sender;
    REQUIRE(start_router(silent, 46070, 0xcd));
    REQUIRE(start_router(sender, 46070, 0xcf));
    pump_pair(silent, sender, [&]() {
        return silent.peer_count() == 1 && sender.peer_count() == 1;
    });
    REQUIRE(silent.peer_count() == 1);
    REQUIRE(sender.peer_count() == 1);

    net_envelope large;
    large.type_tag = static_cast<u16>(message_type::emu_infos_response);
    large.dest_id = silent.product_user_id();
    large.game_id = "test-game";
    size_envelope(large, static_cast<std::size_t>(max_message_size) - 256u);
    REQUIRE(sender.send(large));
    REQUIRE(sender.pending_output_bytes() > 0);

    const std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
    sender.stop();
    CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds(1));
    CHECK_FALSE(sender.is_running());
    CHECK(sender.peer_count() == 0);

    silent.stop();
    platform::net_shutdown();
}

TEST_CASE("stop and restart inside a listener abandons the old dispatch generation") {
    REQUIRE(platform::net_init());
    message_router receiver;
    message_router sender;
    REQUIRE(start_router(receiver, 46010, 0xf1));
    REQUIRE(start_router(sender, 46010, 0xf3));
    pump_pair(receiver, sender, [&]() {
        return receiver.peer_count() == 1 && sender.peer_count() == 1;
    });
    REQUIRE(receiver.peer_count() == 1);
    REQUIRE(sender.peer_count() == 1);

    restarting_listener restarter(receiver, 46010, 0xf1);
    capture_listener stale_later_listener;
    receiver.register_listener(message_type::emu_infos_response, &restarter);
    receiver.register_listener(message_type::emu_infos_response, &stale_later_listener);
    for (int frame = 0; frame < 2; ++frame) {
        net_envelope old = make_envelope(message_type::emu_infos_response, "old-generation");
        old.dest_id = receiver.product_user_id();
        old.game_id = "test-game";
        REQUIRE(sender.send(old));
    }
    sender.stop();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    pump_until(receiver, [&]() { return restarter.count == 1; });

    REQUIRE(restarter.attempted);
    REQUIRE(restarter.restarted);
    CHECK(receiver.is_running());
    CHECK(restarter.count == 1);
    CHECK(stale_later_listener.count == 0);

    REQUIRE(receiver.send_to_self(
        make_envelope(message_type::emu_infos_response, "new-generation")));
    pump_until(receiver, [&]() { return stale_later_listener.count == 1; });
    CHECK(restarter.count == 2);
    CHECK(stale_later_listener.count == 1);
    CHECK(stale_later_listener.last_username == "new-generation");

    receiver.stop();
    platform::net_shutdown();
}

TEST_CASE("restart in a disconnect listener cancels the remaining old lifecycle snapshot") {
    REQUIRE(platform::net_init());
    message_router receiver;
    message_router sender;
    REQUIRE(start_router(receiver, 46050, 0xd5));
    REQUIRE(start_router(sender, 46050, 0xd7));
    pump_pair(receiver, sender, [&]() {
        return receiver.peer_count() == 1 && sender.peer_count() == 1;
    });
    REQUIRE(receiver.peer_count() == 1);
    REQUIRE(sender.peer_count() == 1);

    restarting_listener restarter(receiver, 46050, 0xd5);
    capture_listener stale_later_listener;
    receiver.register_listener(message_type::peer_disconnected, &restarter);
    receiver.register_listener(message_type::peer_disconnected, &stale_later_listener);
    sender.stop();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    pump_until(receiver, [&]() { return restarter.count == 1; });

    REQUIRE(restarter.attempted);
    REQUIRE(restarter.restarted);
    CHECK(receiver.is_running());
    CHECK(restarter.count == 1);
    CHECK(stale_later_listener.count == 0);

    receiver.stop();
    platform::net_shutdown();
}

TEST_CASE("a message read before a disconnect listener stopped the router is not delivered") {
    REQUIRE(platform::net_init());
    std::vector<std::unique_ptr<message_router> > routers;
    for (u8 i = 0; i < 3; ++i) {
        std::unique_ptr<message_router> router(new message_router());
        REQUIRE(start_router(*router, 46100, static_cast<u8>(0xb1 + i * 2), 6));
        routers.push_back(std::move(router));
    }
    stopping_listener disconnected(*routers[0]);
    capture_listener messages;
    routers[0]->register_listener(message_type::peer_disconnected, &disconnected);
    routers[0]->register_listener(message_type::emu_infos_response, &messages);
    pump_group(routers, [&]() {
        return routers[0]->peer_count() == 2 && routers[1]->peer_count() == 2 &&
               routers[2]->peer_count() == 2;
    });
    REQUIRE(routers[0]->peer_count() == 2);

    net_envelope waiting = make_envelope(message_type::emu_infos_response, "waiting");
    waiting.dest_id = routers[0]->product_user_id();
    waiting.game_id = "test-game";
    REQUIRE(routers[2]->send(waiting));
    routers[1]->stop();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    routers[0]->cb_run_frame();
    CHECK(disconnected.count == 1);
    CHECK(messages.count == 0);

    routers[2]->stop();
    platform::net_shutdown();
}

TEST_CASE("a throwing peer listener fail-stops and releases the entire cached batch") {
    REQUIRE(platform::net_init());
    message_router receiver;
    message_router sender;
    REQUIRE(start_router(receiver, 46020, 0xa5));
    REQUIRE(start_router(sender, 46020, 0xa7));
    pump_pair(receiver, sender, [&]() {
        return receiver.peer_count() == 1 && sender.peer_count() == 1;
    });
    REQUIRE(receiver.peer_count() == 1);
    REQUIRE(sender.peer_count() == 1);

    throwing_listener throws;
    capture_listener stale_later_listener;
    receiver.register_listener(message_type::emu_infos_response, &throws);
    receiver.register_listener(message_type::emu_infos_response, &stale_later_listener);
    for (int frame = 0; frame < 2; ++frame) {
        net_envelope cached = make_envelope(message_type::emu_infos_response, "throws");
        cached.dest_id = receiver.product_user_id();
        cached.game_id = "test-game";
        REQUIRE(sender.send(cached));
    }
    sender.stop();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));

    CHECK_THROWS_AS(receiver.cb_run_frame(), std::runtime_error);
    CHECK_FALSE(receiver.is_running());
    CHECK(receiver.peer_count() == 0);
    CHECK(throws.count == 1);
    CHECK(stale_later_listener.count == 0);

    receiver.unregister_listener(message_type::emu_infos_response, &throws);
    REQUIRE(start_router(receiver, 46020, 0xa5));
    REQUIRE(receiver.send_to_self(
        make_envelope(message_type::emu_infos_response, "after-fail-stop")));
    pump_until(receiver, [&]() { return stale_later_listener.count == 1; });
    CHECK(stale_later_listener.count == 1);
    CHECK(stale_later_listener.last_username == "after-fail-stop");

    receiver.stop();
    platform::net_shutdown();
}

TEST_CASE("a listener that throws on a disconnect stops the router and leaves no trace of the peer") {
    REQUIRE(platform::net_init());
    message_router receiver;
    message_router sender;
    throwing_listener throws;
    capture_listener messages;
    receiver.register_listener(message_type::emu_infos_response, &messages);
    int waiting = 0;
    SUBCASE("told at once") {}
    SUBCASE("told after the last waiting message") { waiting = 2; }

    REQUIRE(start_router(receiver, 46130, 0xa5));
    REQUIRE(start_router(sender, 46130, 0xa7));
    pump_pair(receiver, sender, [&]() {
        return receiver.peer_count() == 1 && sender.peer_count() == 1;
    });
    REQUIRE(receiver.peer_count() == 1);
    receiver.register_listener(message_type::peer_disconnected, &throws);
    for (int i = 0; i < waiting; ++i) {
        net_envelope message = make_envelope(message_type::emu_infos_response, "last");
        message.dest_id = receiver.product_user_id();
        message.game_id = "test-game";
        REQUIRE(sender.send(message));
    }
    sender.stop();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    CHECK_THROWS_AS(receiver.cb_run_frame(), std::runtime_error);
    CHECK(throws.count == 1);
    CHECK(messages.count == waiting);
    CHECK_FALSE(receiver.is_running());
    CHECK(receiver.peer_count() == 0);

    receiver.unregister_listener(message_type::peer_disconnected, &throws);
    REQUIRE(start_router(receiver, 46130, 0xa5));
    REQUIRE(start_router(sender, 46130, 0xa7));
    pump_pair(receiver, sender, [&]() {
        return receiver.peer_count() == 1 && sender.peer_count() == 1;
    });
    CHECK(receiver.peer_count() == 1);

    receiver.stop();
    sender.stop();
    platform::net_shutdown();
}

TEST_CASE("a listener that throws on the router's own message stops the router") {
    REQUIRE(platform::net_init());
    message_router router;
    throwing_listener throws;
    router.register_listener(message_type::emu_infos_response, &throws);
    REQUIRE(start_router(router, 46140, 0xa9));
    REQUIRE(router.send_to_self(make_envelope(message_type::emu_infos_response, "own")));

    CHECK_THROWS_AS(pump_until(router, [&]() { return false; }), std::runtime_error);
    CHECK(throws.count == 1);
    CHECK_FALSE(router.is_running());

    router.stop();
    platform::net_shutdown();
}

TEST_CASE("a listener that throws on a datagram stops the router") {
    REQUIRE(platform::net_init());
    message_router receiver;
    message_router sender;
    throwing_listener throws;
    receiver.register_listener(message_type::p2p_data, &throws);
    REQUIRE(start_router(receiver, 46150, 0xab));
    REQUIRE(start_router(sender, 46150, 0xad));
    pump_pair(receiver, sender, [&]() {
        return receiver.peer_count() == 1 && sender.peer_count() == 1;
    });
    REQUIRE(receiver.peer_count() == 1);
    const std::string receiver_id = receiver.product_user_id();
    pump_pair(receiver, sender, [&]() {
        return sender.send_datagram(receiver_id, std::vector<u8>(16, 0x5a));
    });

    CHECK_THROWS_AS(pump_until(receiver, [&]() { return false; }), std::runtime_error);
    CHECK(throws.count == 1);
    CHECK_FALSE(receiver.is_running());
    CHECK(receiver.peer_count() == 0);

    receiver.stop();
    sender.stop();
    platform::net_shutdown();
}

TEST_CASE("a datagram callback lease defers reentrant disconnect until callback return") {
    REQUIRE(platform::net_init());
    message_router receiver;
    message_router sender;
    REQUIRE(start_router(receiver, 46030, 0xb5));
    REQUIRE(start_router(sender, 46030, 0xb7));
    pump_pair(receiver, sender, [&]() {
        return receiver.peer_count() == 1 && sender.peer_count() == 1;
    });
    REQUIRE(receiver.peer_count() == 1);
    REQUIRE(sender.peer_count() == 1);

    datagram_drop_listener observed(receiver, sender);
    receiver.register_listener(message_type::p2p_data, &observed);
    receiver.register_listener(message_type::peer_disconnected, &observed);
    const std::string receiver_id = receiver.product_user_id();
    const std::vector<u8> payload(16, 0x5a);
    bool sent = false;
    for (int tick = 0; tick < 1000 && !sent; ++tick) {
        sender.cb_run_frame();
        receiver.cb_run_frame();
        sent = sender.send_datagram(receiver_id, payload);
        if (!sent) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    REQUIRE(sent);
    pump_until(receiver, [&]() { return observed.disconnects == 1; });

    REQUIRE(observed.datagrams == 1);
    REQUIRE(observed.terminal_seen);
    CHECK(observed.disconnects == 1);
    CHECK_FALSE(observed.active);
    CHECK_FALSE(observed.overtaken);
    CHECK(receiver.peer_count() == 0);

    receiver.stop();
    platform::net_shutdown();
}

TEST_CASE("a full list of broadcast addresses does not push out a configured seed") {
    REQUIRE(platform::net_init());
    net_config config;
    config.discovery_port_first = 46080;
    config.discovery_port_last = 46081;
    const u32 unused_loopback = 0x7f000101u; // 127.0.1.1
    for (u32 i = 0; i < 64; ++i) {
        config.broadcast_addresses.push_back(unused_loopback + i);
    }
    config.peer_seed_addresses.push_back(platform::ip_loopback);

    platform::socket seed;
    REQUIRE(seed.open_udp());
    REQUIRE(seed.bind(platform::endpoint(platform::ip_loopback, 46081)));

    identity profile;
    test::seed_profile(profile, 0xdb);
    message_router router;
    router.set_identity(profile, "test-game", "", "");
    router.set_config(config);
    REQUIRE(router.start());
    router.cb_run_frame();

    const platform::native_socket handle = seed.native();
    bool heard = false;
    platform::poll_readable(&handle, 1, 1000, &heard);
    CHECK(heard);

    router.stop();
    platform::net_shutdown();
}

TEST_CASE("router startup traces the exact discovery and TCP mesh ports") {
    REQUIRE(platform::net_init());
    const std::string dir = std::string(EOSR_TEST_PROFILE_DIR) + "/router-startup-trace";
    platform::make_directories(dir);
    platform::remove_file(dir + "/trace.jsonl");
    platform::remove_file(dir + "/runtime.json");

    resolved_config config;
    config.data_dir = dir;
    config.run_dir = dir;
    config.trace_dir = dir;
    config.level = trace_level::lifecycle;
    config.trace_max_bytes = 1024 * 1024;
    config.trace_max_rotated_files = 1;
    config.display_name = "RouterTrace";

    tracer& trace = global_tracer();
    trace.stop();
    trace.start(config);
    CHECK(trace.enabled());
    if (!trace.enabled()) {
        trace.stop();
        platform::net_shutdown();
        return;
    }

    message_router router;
    REQUIRE(start_router(router, 45920));
    const u16 discovery_port = router.discovery_port();
    const u16 mesh_port = router.mesh_port();
    REQUIRE(discovery_port != 0);
    REQUIRE(mesh_port != 0);
    router.stop();
    trace.stop();
    platform::net_shutdown();

    std::string text;
    REQUIRE(platform::read_file_capped(dir + "/trace.jsonl", 1024 * 1024, text) ==
            platform::file_read::ok);
    const std::string discovery =
        "\"event\":\"listen\",\"port\":" + std::to_string(discovery_port) +
        ",\"port_first\":45920,\"port_last\":45923";
    const std::string mesh =
        "\"event\":\"mesh_listen\",\"port\":" + std::to_string(mesh_port);
    CHECK(text.find(discovery) != std::string::npos);
    CHECK(text.find(mesh) != std::string::npos);
}

TEST_CASE("datagrams nobody can use do not hide the advertisement behind them") {
    REQUIRE(platform::net_init());
    message_router router;
    REQUIRE(start_router(router, 56300));
    platform::socket listener;
    platform::endpoint mesh;
    REQUIRE(listener.open_tcp());
    REQUIRE(listener.bind(platform::endpoint(platform::ip_loopback, 0)));
    REQUIRE(listener.local_endpoint(mesh));
    REQUIRE(listener.listen(1));

    // Above every derived id, so ours is the one that dials.
    const std::vector<u8> datagram = test::advertisement_of("zzzz", "test-game", mesh.port);

    platform::socket stranger;
    REQUIRE(stranger.open_udp());
    const platform::endpoint discovery(platform::ip_loopback, router.discovery_port());
    const std::vector<u8> oversized(8192, 0x01);
    REQUIRE(stranger.send_to(datagram.data(), 0, discovery) == 0);
    REQUIRE(stranger.send_to(oversized.data(), oversized.size(), discovery) == 8192);
    REQUIRE(stranger.send_to(datagram.data(), datagram.size(), discovery) ==
            static_cast<int>(datagram.size()));

    router.cb_run_frame();
    CHECK(router.dialing_peer_count() == 1);
    platform::net_shutdown();
}

namespace {

int g_left_log_lines;

void EOS_CALL leave_log(const EOS_LogMessage*) {
    ++g_left_log_lines;
    eosr_tests::leave_call();
}

} // namespace

TEST_CASE("a log callback that leaves over a peer of the wrong id meets that peer once") {
    REQUIRE(platform::net_init());
    message_router router;
    message_router other;
    REQUIRE(start_router(router, 56330, 0x51));
    REQUIRE(start_router(other, 56340, 0x53));
    platform::socket stranger;
    REQUIRE(stranger.open_udp());
    const std::vector<u8> datagram =
        test::advertisement_of("zzzz", "test-game", other.mesh_port());
    REQUIRE(stranger.send_to(datagram.data(), datagram.size(),
                             platform::endpoint(platform::ip_loopback, router.discovery_port())) ==
            static_cast<int>(datagram.size()));

    g_left_log_lines = 0;
    logger::instance().set_callback(leave_log);
    int frames_after = 0;
    for (int frame = 0; frame < 1000 && frames_after < 20; ++frame) {
        eosr_tests::returns([&]() { router.cb_run_frame(); });
        eosr_tests::returns([&]() { other.cb_run_frame(); });
        frames_after += g_left_log_lines != 0 ? 1 : 0;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    logger::instance().set_callback(0);
    CHECK(g_left_log_lines == 1);
    CHECK(router.peer_count() == 0);
    router.stop();
    other.stop();
    platform::net_shutdown();
}

TEST_CASE("the higher id answers an advertisement at once with one datagram and the lower does not") {
    REQUIRE(platform::net_init());
    message_router router;
    REQUIRE(start_router(router, 56310));
    router.cb_run_frame(); // the regular advertisement is out, the next is two seconds away

    platform::socket stranger;
    REQUIRE(stranger.open_udp());
    REQUIRE(stranger.bind(platform::endpoint(platform::ip_loopback, 0)));
    REQUIRE(stranger.set_nonblocking(true));
    const platform::endpoint discovery(platform::ip_loopback, router.discovery_port());
    const std::string id_length(router.product_user_id().size() - 1, '0');
    const std::string ids[] = {"0" + id_length, "z" + id_length};
    for (std::size_t i = 0; i < 2; i++) {
        CAPTURE(i);
        const std::vector<u8> datagram = test::advertisement_of(ids[i], "test-game", 1);
        REQUIRE(stranger.send_to(datagram.data(), datagram.size(), discovery) ==
                static_cast<int>(datagram.size()));
        std::size_t answers = 0;
        for (int tick = 0; tick < 50; tick++) {
            router.cb_run_frame();
            u8 answer[4096];
            platform::endpoint from;
            const int count = stranger.recv_from(answer, sizeof(answer), from);
            if (count > 0) {
                answers++;
                CHECK(count == static_cast<int>(datagram.size()));
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        CHECK(answers == (i == 0 ? 1 : 0));
    }
    platform::net_shutdown();
}

template <class interface_type>
struct counted : interface_type {
    int calls = 0;

    template <class... argument_types>
    explicit counted(argument_types&... arguments) : interface_type(arguments...) {}

    bool on_network_message(const net_envelope& message) override {
        calls++;
        return interface_type::on_network_message(message);
    }
};

template <class interface_type>
void check_silent_after_shutdown(message_router& router, counted<interface_type>& one) {
    one.emu_init();
    for (int round = 0; round < 2; round++) {
        capture_listener last;
        router.register_listener(message_type::emu_infos_response, &last);
        for (int type = 1; type < 128; type++) {
            if (type != static_cast<int>(message_type::emu_infos_response)) {
                router.send_to_self(make_envelope(static_cast<message_type>(type), "nobody"));
            }
        }
        REQUIRE(router.send_to_self(make_envelope(message_type::emu_infos_response, "last")));
        pump_until(router, [&]() { return last.count == 1; });
        REQUIRE(last.count == 1);
        router.unregister_listener(message_type::emu_infos_response, &last);
        CHECK((one.calls != 0) == (round == 0));
        one.calls = 0;
        one.emu_deinit();
    }
}

TEST_CASE("an interface that was shut down gets no more messages") {
    REQUIRE(platform::net_init());
    message_router router;
    REQUIRE(start_router(router, 45700));
    sdk_settings settings;
    callback_manager callbacks;
    ui_event_store events;
    counted<sdk_connect> connect(settings, callbacks, router);
    counted<sdk_lobby> lobby(settings, callbacks, router, connect, events);
    counted<sdk_sessions> sessions(settings, callbacks, router, connect, events);
    counted<sdk_p2p> p2p(settings, callbacks, router);
    counted<sdk_presence> presence(settings, callbacks, router, events);
    check_silent_after_shutdown(router, connect);
    check_silent_after_shutdown(router, lobby);
    check_silent_after_shutdown(router, sessions);
    check_silent_after_shutdown(router, p2p);
    check_silent_after_shutdown(router, presence);
    router.stop();
    platform::net_shutdown();
}

struct closed_pair {
    message_router receiver;
    message_router closing;

    closed_pair() {
        REQUIRE(start_router(receiver, 45980, 0xe1));
        REQUIRE(start_router(closing, 45980, 0xe3));
    }

    void close() {
        pump_pair(receiver, closing, [&]() {
            return receiver.peer_count() == 1 && closing.peer_count() == 1;
        });
        REQUIRE(receiver.peer_count() == 1);
        REQUIRE(closing.peer_count() == 1);
        closing.stop();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    void drain() {
        pump_until(receiver, [&]() { return receiver.peer_count() == 0; });
        REQUIRE(receiver.peer_count() == 0);
    }
};

TEST_CASE("connect hears that a peer is gone") {
    REQUIRE(platform::net_init());
    {
        closed_pair two;
        sdk_settings settings;
        callback_manager callbacks;
        counted<sdk_connect> connect(settings, callbacks, two.receiver);
        connect.emu_init();
        two.close();
        const int before = connect.calls;
        two.drain();
        CHECK(connect.calls == before + 1);
        connect.emu_deinit();
        two.receiver.stop();
    }
    platform::net_shutdown();
}

TEST_CASE("the trace says why a peer was dropped") {
    REQUIRE(platform::net_init());
    const std::string dir = std::string(EOSR_TEST_PROFILE_DIR) + "/router-drop-trace";
    platform::make_directories(dir);
    const char* const reasons[] = {"stream_closed", "send_failed"};
    for (int broadcast = 0; broadcast < 2; broadcast++) {
        platform::remove_file(dir + "/trace.jsonl");
        platform::remove_file(dir + "/runtime.json");
        resolved_config config;
        config.data_dir = dir;
        config.run_dir = dir;
        config.trace_dir = dir;
        config.level = trace_level::lifecycle;
        config.trace_max_bytes = 1024 * 1024;
        config.trace_max_rotated_files = 1;
        global_tracer().stop();
        global_tracer().start(config);
        {
            closed_pair two;
            two.close();
            bool refused = false;
            for (int attempt = 0; broadcast == 1 && attempt < 32 && !refused; attempt++) {
                refused = !two.receiver.send(make_envelope(message_type::emu_infos_response, "x"));
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            CHECK(refused == (broadcast == 1));
            two.drain();
            two.receiver.stop();
        }
        global_tracer().stop();
        std::string text;
        REQUIRE(platform::read_file_capped(dir + "/trace.jsonl", 1024 * 1024, text) ==
                platform::file_read::ok);
        CAPTURE(text);
        CHECK(text.find(std::string("\"reason\":\"") + reasons[broadcast]) != std::string::npos);
    }
    platform::net_shutdown();
}
