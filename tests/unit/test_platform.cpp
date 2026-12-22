#include "doctest.h"

#include <atomic>
#include <chrono>
#include <memory>
#include <thread>
#include <vector>

#include "eos_types.h"

#include "core/callback_manager.h"
#include "core/frame_result.h"
#include "core/platform.h"
#include "core/runtime.h"

using namespace eosr;

namespace {

// An owner that reports every queued callback ready, so delivery hinges only on the tick.
struct ready_owner : i_run_callback {
    bool cb_run_frame() { return false; }
    bool run_callbacks(frame_result&) { return true; }
    void free_callback(frame_result&) {}
};

struct counting_owner : i_run_callback {
    counting_owner() : frame_count(0) {}

    bool cb_run_frame() {
        frame_count++;
        return false;
    }
    bool run_callbacks(frame_result&) { return true; }
    void free_callback(frame_result&) {}

    int frame_count;
};

bool g_fired;
void EOS_CALL on_fire(const void*) { g_fired = true; }

EOS_Platform_Options options_with_product(const char* product) {
    EOS_Platform_Options o = {};
    o.ApiVersion = EOS_PLATFORM_OPTIONS_API_LATEST;
    o.ProductId = product;
    return o;
}

} // namespace

TEST_CASE("the peer network gets its ports, seeds and timeouts from the run configuration") {
    resolved_config config;
    config.discovery_ports.first = 56000;
    config.discovery_ports.last = 56003;
    config.mesh_port = 28900;
    config.peer_seeds.push_back(platform::endpoint(0x0a000007u, 0));
    config.peer_seeds.push_back(platform::endpoint(0x0a000008u, 28901));
    config.peer_timeout_seconds = 45;
    config.dial_timeout_seconds = 3;
    config.handshake_timeout_seconds = 4;

    const net_config net = make_net_config(config);
    CHECK(net.discovery_port_first == 56000);
    CHECK(net.discovery_port_last == 56003);
    CHECK(net.mesh_port == 28900);
    CHECK(net.peer_seed_addresses == std::vector<u32>(1, 0x0a000007u));
    REQUIRE(net.direct_peers.size() == 1);
    CHECK(net.direct_peers[0].port == 28901);
    CHECK((net.peer_timeout == std::chrono::seconds(45)));
    CHECK((net.dial_timeout == std::chrono::seconds(3)));
    CHECK((net.handshake_timeout == std::chrono::seconds(4)));

    const net_config from_defaults = make_net_config(resolved_config());
    CHECK((from_defaults.peer_timeout == net_config().peer_timeout));
    CHECK((from_defaults.dial_timeout == net_config().dial_timeout));
    CHECK((from_defaults.handshake_timeout == net_config().handshake_timeout));
}

TEST_CASE("create brings the platform up and release tears it down") {
    sdk_platform p;
    CHECK_FALSE(p.is_created());

    EOS_Platform_Options o = options_with_product("game-1");
    REQUIRE(p.create(&o));
    CHECK(p.is_created());
    CHECK((p.interface_handle(if_connect) != 0));
    CHECK(p.settings().product_id() == "game-1");

    p.release();
    CHECK_FALSE(p.is_created());
    CHECK((p.interface_handle(if_connect) == 0));
}

TEST_CASE("every interface handle is non-null and distinct") {
    sdk_platform p;
    EOS_Platform_Options o = options_with_product("game-2");
    REQUIRE(p.create(&o));

    std::vector<void*> handles;
    for (int i = 0; i < if_count; i++) {
        void* h = p.interface_handle(static_cast<interface_id>(i));
        CHECK((h != 0));
        handles.push_back(h);
    }
    for (std::size_t i = 0; i < handles.size(); i++) {
        for (std::size_t j = i + 1; j < handles.size(); j++) {
            CHECK((handles[i] != handles[j]));
        }
    }
    // A getter is idempotent: the same interface always resolves to the same handle.
    CHECK((p.interface_handle(if_p2p) == p.interface_handle(if_p2p)));
    p.release();
}

TEST_CASE("ticking before create is a safe no-op") {
    sdk_platform p;
    p.tick();
    CHECK_FALSE(p.is_created());
}

TEST_CASE("platform tick drives the callback manager to deliver a callback") {
    g_fired = false;
    sdk_platform p;
    EOS_Platform_Options o = options_with_product("game-3");
    REQUIRE(p.create(&o));

    ready_owner owner;
    p.callbacks().register_callbacks(&owner);
    std::unique_ptr<frame_result> result(new frame_result());
    result->create_callback(1, 8, on_fire);
    result->set_done(true);
    p.callbacks().add_callback(&owner, std::move(result));

    CHECK_FALSE(g_fired);
    p.tick(); // closed loop: platform -> callback_manager -> the game delegate
    CHECK(g_fired);

    p.callbacks().unregister_callbacks(&owner);
    p.release();
}

TEST_CASE("the platform can be recreated after release") {
    sdk_platform p;
    EOS_Platform_Options o = options_with_product("game-4");
    REQUIRE(p.create(&o));
    p.release();

    REQUIRE(p.create(&o));
    CHECK(p.is_created());
    CHECK((p.interface_handle(if_lobby) != 0));
    p.release();
}

TEST_CASE("a recently released platform's address is not handed to a later platform") {
    // A bounded quarantine protects the recent address window while public authority comes from
    // monotonic tokens, so safety does not depend on leaking every implementation forever.
    sdk_platform* first = platform_create();
    REQUIRE((first != 0));
    CHECK((platform_current() == first));

    platform_destroy();
    CHECK((platform_current() == 0));

    sdk_platform* second = platform_create();
    REQUIRE((second != 0));
    CHECK((second != first));
    CHECK((platform_current() == second));
    platform_destroy();
}

TEST_CASE("the runtime platform quarantine stays bounded across repeated lifetimes") {
    platform_destroy();
    const std::size_t capacity = platform_quarantine_capacity();
    REQUIRE(capacity >= 10);

    std::vector<sdk_platform*> recent;
    for (std::size_t generation = 0; generation < capacity * 3; ++generation) {
        sdk_platform* current = platform_create();
        REQUIRE((current != 0));
        bool distinct = true;
        for (std::size_t i = 0; i < recent.size(); ++i) {
            if (current == recent[i]) {
                distinct = false;
                break;
            }
        }
        CHECK(distinct);
        recent.push_back(current);
        if (recent.size() > capacity) {
            recent.erase(recent.begin());
        }
        platform_destroy();
        CHECK(platform_quarantine_size() <= capacity);
    }
    CHECK(platform_quarantine_size() == capacity);
    CHECK((platform_current() == 0));
}

TEST_CASE("opaque platform and interface tokens never ABA beyond the quarantine window") {
    platform_destroy();
    sdk_platform* first = platform_create();
    REQUIRE((first != 0));
    EOS_Platform_Options options = options_with_product("opaque-token-generations");
    REQUIRE(first->create(&options));
    platform_lease first_lease = platform_acquire_current();
    REQUIRE(static_cast<bool>(first_lease));
    const void* stale_platform = first_lease.handle();
    const void* stale_connect = first_lease.interface_handle(if_connect);
    REQUIRE((stale_platform != 0));
    REQUIRE((stale_connect != 0));
    first_lease = platform_lease();
    platform_destroy_handle(stale_platform);

    const std::size_t lifetimes = platform_quarantine_capacity() * 3 + 1;
    REQUIRE(lifetimes > 128);
    for (std::size_t generation = 0; generation < lifetimes; ++generation) {
        sdk_platform* current = platform_create();
        REQUIRE((current != 0));
        platform_lease lease = platform_acquire_current();
        REQUIRE(static_cast<bool>(lease));
        CHECK((lease.handle() != stale_platform));
        CHECK_FALSE(static_cast<bool>(platform_acquire_handle(stale_platform)));
        CHECK_FALSE(static_cast<bool>(platform_acquire_interface(stale_connect, if_connect)));
        const void* handle = lease.handle();
        lease = platform_lease();
        platform_destroy_handle(handle);
    }

    sdk_platform* replacement = platform_create();
    REQUIRE((replacement != 0));
    REQUIRE(replacement->create(&options));
    platform_lease replacement_lease = platform_acquire_current();
    REQUIRE(static_cast<bool>(replacement_lease));
    CHECK((replacement_lease.interface_handle(if_connect) != stale_connect));
    CHECK_FALSE(static_cast<bool>(platform_acquire_handle(stale_platform)));
    CHECK_FALSE(static_cast<bool>(platform_acquire_interface(stale_connect, if_connect)));
    const void* replacement_handle = replacement_lease.handle();
    replacement_lease = platform_lease();
    platform_destroy_handle(replacement_handle);
    CHECK((platform_current() == 0));
}

TEST_CASE("a generation lease pins execution while retirement rejects new calls") {
    platform_destroy();
    sdk_platform* platform = platform_create();
    REQUIRE((platform != 0));
    platform_lease lease = platform_acquire_current();
    REQUIRE(static_cast<bool>(lease));
    const void* platform_handle = lease.handle();
    const std::uint64_t first_generation = lease.generation();

    std::atomic<bool> destroy_started(false);
    std::atomic<bool> destroy_finished(false);
    std::thread destroy_thread([&]() {
        destroy_started.store(true);
        platform_destroy_handle(platform_handle);
        destroy_finished.store(true);
    });
    while (!destroy_started.load()) {
        std::this_thread::yield();
    }
    for (int attempt = 0; attempt < 100 && platform_current() != 0; ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    CHECK((platform_current() == 0));
    CHECK_FALSE(static_cast<bool>(platform_acquire_handle(platform_handle)));
    CHECK_FALSE(destroy_finished.load());
    lease = platform_lease();
    destroy_thread.join();
    CHECK(destroy_finished.load());

    sdk_platform* replacement = platform_create();
    REQUIRE((replacement != 0));
    platform_lease replacement_lease = platform_acquire_current();
    REQUIRE(static_cast<bool>(replacement_lease));
    CHECK(replacement_lease.generation() > first_generation);
    const void* replacement_handle = replacement_lease.handle();
    replacement_lease = platform_lease();
    platform_destroy_handle(replacement_handle);
}

TEST_CASE("release discards callbacks and frame registrations before recreation") {
    g_fired = false;
    sdk_platform platform;
    EOS_Platform_Options options = options_with_product("game-5");
    REQUIRE(platform.create(&options));

    counting_owner owner;
    platform.callbacks().register_frame(&owner);
    platform.callbacks().register_callbacks(&owner);
    std::unique_ptr<frame_result> result(new frame_result());
    result->create_callback(1, 8, on_fire);
    result->set_done(true);
    platform.callbacks().add_callback(&owner, std::move(result));

    platform.release();
    REQUIRE(platform.create(&options));
    platform.tick();

    CHECK_FALSE(g_fired);
    CHECK(owner.frame_count == 0);
    platform.release();
}

// --- The emulator configuration the game never supplies (eosr.json / EOSR_*). ---

namespace {

resolved_config run_config_for(const std::string& name, const std::string& locale, bool lan) {
    resolved_config config;
    config.display_name = name;
    config.locale = locale;
    config.enable_lan = lan;
    config.discovery_ports.first = 45700;
    config.discovery_ports.last = 45703;
    return config;
}

} // namespace

TEST_CASE("the run config supplies the player's name and language") {
    sdk_platform p;
    p.set_run_config(run_config_for("Marlowe", "pt-BR", true));
    EOS_Platform_Options o = options_with_product("game-config");
    REQUIRE(p.create(&o));

    // The name a peer will see, and the language EOS_UserInfo reports back.
    CHECK(p.settings().username() == "Marlowe");
    CHECK(p.settings().override_locale() == "pt-BR");
    p.release();
}

TEST_CASE("a platform without a run config keeps its built-in defaults") {
    sdk_platform p; // no set_run_config: exactly what a unit test, or a game with no config, gets
    EOS_Platform_Options o = options_with_product("game-default");
    REQUIRE(p.create(&o));
    CHECK(p.settings().username() == "DefaultName");
    p.release();
}

TEST_CASE("a locale the game set itself wins over the configured one") {
    sdk_platform p;
    p.set_run_config(run_config_for("Marlowe", "pt-BR", true));
    EOS_Platform_Options o = options_with_product("game-locale");
    o.OverrideLocaleCode = "ja"; // the game is explicit, so it decides
    REQUIRE(p.create(&o));
    CHECK(p.settings().override_locale() == "ja");
    p.release();
}

TEST_CASE("enable_lan false brings the platform up with no peer network") {
    sdk_platform p;
    p.set_run_config(run_config_for("Marlowe", "en", false));
    EOS_Platform_Options o = options_with_product("game-nolan");

    REQUIRE(p.create(&o)); // the platform still comes up: everything local keeps working
    CHECK(p.is_created());
    CHECK_FALSE(p.network().is_running()); // and no peer can ever appear
    CHECK((p.interface_handle(if_connect) != 0));
    p.tick(); // ticking a networkless platform is a safe no-op
    p.release();
}

TEST_CASE("enable_lan true runs the peer network on the configured ports") {
    sdk_platform p;
    p.set_run_config(run_config_for("Marlowe", "en", true));
    EOS_Platform_Options o = options_with_product("game-lan");
    REQUIRE(p.create(&o));
    CHECK(p.network().is_running());
    p.release();
}
