#include "doctest.h"

#include <memory>
#include <vector>

#include "abandoned_call.h"
#include "core/callback_manager.h"
#include "core/platform.h"
#include "core/runtime.h"

using namespace eosr;
using eosr_tests::ends_on_another_thread;
using eosr_tests::leave_call;
using eosr_tests::returns;

namespace {

struct live_platform {
    explicit live_platform(const char* product) {
        platform_destroy();
        platform = platform_create();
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
    counting_owner() : freed(0) {}

    bool cb_run_frame() { return false; }
    bool run_callbacks(frame_result&) { return true; }
    void free_callback(frame_result&) { ++freed; }

    int freed;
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
