#include "doctest.h"

#include <atomic>
#include <chrono>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "abandoned_call.h"
#include "common/log.h"
#include "core/callback_manager.h"
#include "core/platform.h"
#include "core/runtime.h"
#include "core/ui_event_store.h"

using namespace eosr;
using eosr_tests::ends_on_another_thread;
using eosr_tests::leave_call;
using eosr_tests::returns;

namespace {

struct log_that_leaves {
    log_that_leaves() {
        logger::instance().set_level(EOS_ELogCategory::EOS_LC_ALL_CATEGORIES,
                                     EOS_ELogLevel::EOS_LOG_Info);
        logger::instance().set_callback(leave);
    }

    ~log_that_leaves() {
        logger::instance().set_callback(0);
        logger::instance().set_level(EOS_ELogCategory::EOS_LC_ALL_CATEGORIES,
                                     EOS_ELogLevel::EOS_LOG_Warning);
    }

    static void EOS_CALL leave(const EOS_LogMessage*) { leave_call(); }
};

struct live_platform {
    explicit live_platform(const char* product) {
        platform_destroy();
        {
            // The tick that is left keeps its reference to the platform.
            const eosr_tests::lost_on_purpose memory;
            platform = platform_create();
        }
        REQUIRE((platform != 0));
        EOS_Platform_Options options = {};
        options.ApiVersion = EOS_PLATFORM_OPTIONS_API_LATEST;
        options.ProductId = product;
        REQUIRE(platform->create(&options));
    }

    ~live_platform() { platform_destroy(); }

    // What EOS_Platform_Tick does, and whether it came back.
    static bool tick() {
        return returns([]() {
            platform_lease lease = platform_acquire_current();
            platform_tick_scope scope(lease);
            lease.get()->tick();
        });
    }

    sdk_platform* platform;
};

struct counting_owner : i_run_callback {
    counting_owner() : frames(0), freed(0), log_in_frame(false) {}

    bool cb_run_frame() {
        ++frames;
        if (log_in_frame) {
            log_warn("a line of the frame");
        }
        return false;
    }
    bool run_callbacks(frame_result&) { return true; }
    void free_callback(frame_result&) { ++freed; }

    int frames;
    int freed;
    bool log_in_frame;
};

// Below everything a tick from the same height reaches.
int call_from_deep_down(int levels) {
    volatile char frame[4096];
    frame[0] = static_cast<char>(levels);
    if (levels == 0) {
        platform_lease lease = platform_acquire_current();
        return frame[0];
    }
    return call_from_deep_down(levels - 1) + frame[0];
}

std::vector<int> g_order;

template <int Number>
void EOS_CALL note_order(const void*) {
    g_order.push_back(Number);
}

void EOS_CALL leave_handler(const void*) {
    g_order.push_back(0);
    leave_call();
}

std::unique_ptr<frame_result> result_for(completion_delegate handler) {
    std::unique_ptr<frame_result> result(new frame_result());
    result->create_callback(1, sizeof(void*), handler);
    result->set_done(true);
    return result;
}

struct logging_listener : i_run_network {
    logging_listener() : calls(0), logs(true) {}

    bool on_network_message(const net_envelope&) {
        ++calls;
        if (logs) {
            log_warn("a line of the listener");
        }
        return false;
    }

    int calls;
    bool logs;
};

} // namespace

TEST_CASE("a handler that never returns gives back its payload and its place in the queue") {
    live_platform live("abandoned-payload");
    callback_manager& callbacks = live.platform->callbacks();
    counting_owner owner;
    callbacks.register_callbacks(&owner);
    const EOS_NotificationId id = callbacks.add_notification(&owner, result_for(leave_handler));
    REQUIRE(id != EOS_INVALID_NOTIFICATIONID);
    g_order.clear();

    REQUIRE(callbacks.add_callback(&owner, result_for(leave_handler)));
    REQUIRE(callbacks.add_callback(&owner, result_for(note_order<1>)));
    REQUIRE(callbacks.add_callback(&owner, result_for(note_order<2>)));
    CHECK_FALSE(live.tick());
    CHECK(callbacks.add_callback(&owner, result_for(note_order<3>)));
    CHECK(live.tick());
    const std::vector<int> expected = {0, 1, 2, 3};
    CHECK(g_order == expected);
    CHECK(owner.freed == 4);
    CHECK(callbacks.retained_callback_count() == 0);

    REQUIRE(callbacks.queue_notification(&owner, id, callbacks.clone_notification(&owner, id)));
    CHECK_FALSE(live.tick());
    CHECK(live.tick());
    CHECK(owner.freed == 5);
    CHECK(callbacks.retained_notification_count() == 0);

    // Both wait for calls that still run.
    CHECK(ends_on_another_thread([&]() { callbacks.remove_notification(&owner, id); }));
    CHECK(ends_on_another_thread([&]() { callbacks.unregister_callbacks(&owner); }));
}

TEST_CASE("Release alone ends a platform whose handler never returned") {
    live_platform live("abandoned-then-destroyed");
    counting_owner owner;
    live.platform->callbacks().register_callbacks(&owner);
    REQUIRE(live.platform->callbacks().add_callback(&owner, result_for(leave_handler)));
    CHECK_FALSE(live.tick());
    platform_destroy();
    CHECK_FALSE(live.platform->is_created());
    CHECK(owner.freed == 1);
}

TEST_CASE("a tick that was unwound past its catches is finished by the next call") {
    live_platform live("abandoned-unwound");
    callback_manager& callbacks = live.platform->callbacks();
    counting_owner owner;
    callbacks.register_callbacks(&owner);
    g_order.clear();
    REQUIRE(callbacks.add_callback(&owner, result_for(leave_handler)));
    REQUIRE(callbacks.add_callback(&owner, result_for(note_order<1>)));
    {
        platform_lease lease = platform_acquire_current();
        platform_tick_scope scope(lease);
        CHECK_FALSE(returns([&]() { lease.get()->tick(); }));
    }
    CHECK(live.platform->is_ticking());
    call_from_deep_down(16);
    CHECK_FALSE(live.platform->is_ticking());
    CHECK(live.tick());
    const std::vector<int> expected = {0, 1};
    CHECK(g_order == expected);
    CHECK(ends_on_another_thread([]() { platform_destroy(); }));
}

namespace {

std::atomic<bool> g_inside(false);
std::atomic<bool> g_removing(false);

void EOS_CALL throw_while_removed(const void*) {
    g_inside.store(true);
    while (!g_removing.load()) {
        std::this_thread::yield();
    }
    // The other thread waits for this handler from here on.
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    g_inside.store(false);
    throw std::runtime_error("the game's handler");
}

} // namespace

TEST_CASE("a removal waits for a handler without the gate, also inside a nested call") {
    live_platform live("removed-while-throwing");
    callback_manager& callbacks = live.platform->callbacks();
    counting_owner owner;
    callbacks.register_callbacks(&owner);
    const EOS_NotificationId id =
        callbacks.add_notification(&owner, result_for(throw_while_removed));
    REQUIRE(callbacks.queue_notification(&owner, id, callbacks.clone_notification(&owner, id)));
    g_inside.store(false);
    g_removing.store(false);
    const eosr_tests::stuck_guard guard("a removal while the handler throws");
    bool inside_at_return = true;
    std::thread remover([&]() {
        while (!g_inside.load()) {
            std::this_thread::yield();
        }
        {
            platform_lease outer = platform_acquire_current();
            platform_lease inner = platform_acquire_current();
            g_removing.store(true);
            callbacks.remove_notification(&owner, id);
            inner = platform_lease();
        }
        inside_at_return = g_inside.load();
    });
    CHECK_THROWS_AS(live.tick(), std::runtime_error);
    remover.join();
    CHECK_FALSE(inside_at_return);
    CHECK(owner.freed == 2);
    CHECK(live.tick());
    callbacks.unregister_callbacks(&owner);
}

TEST_CASE("a log callback that leaves inside a tick gives the platform back to every thread") {
    live_platform live("abandoned-log-in-tick");
    callback_manager& callbacks = live.platform->callbacks();
    counting_owner owner;
    callbacks.register_frame(&owner);
    owner.log_in_frame = true;
    {
        log_that_leaves log;
        CHECK_FALSE(live.tick());
    }
    owner.log_in_frame = false;
    CHECK(live.tick());
    CHECK(owner.frames == 2);
    CHECK(ends_on_another_thread([]() { platform_lease lease = platform_acquire_current(); }));
    CHECK(ends_on_another_thread([&]() { callbacks.unregister_frame(&owner); }));
}

TEST_CASE("a log callback that leaves inside a network listener does not end the network") {
    live_platform live("abandoned-log-in-listener");
    message_router& network = live.platform->network();
    REQUIRE(network.is_running());
    logging_listener listener;
    network.register_listener(message_type::emu_infos_response, &listener);
    net_envelope message;
    message.type_tag = static_cast<u16>(message_type::emu_infos_response);
    message.source_id = network.product_user_id();
    message.game_id = live.platform->settings().product_id();
    message.dest_id = network.product_user_id();

    REQUIRE(network.send_to_self(message));
    {
        log_that_leaves log;
        for (int tick = 0; tick < 200 && listener.calls == 0; ++tick) {
            live.tick();
        }
    }
    REQUIRE(listener.calls == 1);
    listener.logs = false;
    REQUIRE(network.send_to_self(message));
    for (int tick = 0; tick < 200 && listener.calls == 1; ++tick) {
        CHECK(live.tick());
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK(listener.calls == 2);
    CHECK(ends_on_another_thread([&]() {
        network.unregister_listener(message_type::emu_infos_response, &listener);
    }));
}

TEST_CASE("a log callback that leaves over an acknowledged event keeps no lock") {
    std::shared_ptr<ui_event_store> events(new ui_event_store());
    const EOS_UI_EventId id = events->mint(0, lobby_infos());
    {
        log_that_leaves log;
        CHECK_FALSE(returns([&]() {
            events->acknowledge(id, EOS_EResult::EOS_Success);
        }));
    }
    CHECK(ends_on_another_thread([events]() { events->live_count(); }));
}

TEST_CASE("a log callback that leaves over a dropped completion keeps no owner busy") {
    std::shared_ptr<callback_manager> callbacks(new callback_manager());
    std::shared_ptr<counting_owner> owner(new counting_owner());
    callbacks->register_callbacks(owner.get());
    callbacks->set_retention_limits(0, 0);
    {
        log_that_leaves log;
        CHECK_FALSE(returns([&]() {
            callbacks->add_callback(owner.get(), result_for(note_order<1>));
        }));
    }
    CHECK(owner->freed == 1);
    CHECK(ends_on_another_thread([callbacks, owner]() {
        callbacks->unregister_callbacks(owner.get());
    }));
}
