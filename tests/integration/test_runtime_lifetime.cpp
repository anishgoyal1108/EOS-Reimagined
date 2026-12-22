#include "doctest.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>

#include "eos_connect.h"
#include "eos_init.h"
#include "eos_presence.h"
#include "eos_sdk.h"

#ifdef _WIN32
#include <direct.h>
#else
#include <sys/stat.h>
#include <sys/types.h>
#endif

#include "platform/dynlib.h"

extern std::string g_library_path;

namespace {

struct runtime_api {
    decltype(&::EOS_Initialize) initialize = 0;
    decltype(&::EOS_Shutdown) shutdown = 0;
    decltype(&::EOS_Platform_Create) create = 0;
    decltype(&::EOS_Platform_Release) release = 0;
    decltype(&::EOS_Platform_Tick) tick = 0;
    decltype(&::EOS_Platform_GetConnectInterface) get_connect = 0;
    decltype(&::EOS_Platform_GetPresenceInterface) get_presence = 0;
    decltype(&::EOS_Connect_Login) login = 0;
    decltype(&::EOS_Connect_GetLoggedInUsersCount) logged_in_count = 0;
    decltype(&::EOS_ProductUserId_IsValid) product_id_is_valid = 0;
    decltype(&::EOS_ProductUserId_ToString) product_id_to_string = 0;
    decltype(&::EOS_Presence_AddNotifyOnPresenceChanged) add_presence_changed = 0;
    decltype(&::EOS_Presence_RemoveNotifyOnPresenceChanged) remove_presence_changed = 0;
    decltype(&::EOS_Presence_AddNotifyJoinGameAccepted) add_join_game = 0;
    decltype(&::EOS_Presence_RemoveNotifyJoinGameAccepted) remove_join_game = 0;
};

class runtime_session {
public:
    explicit runtime_session(const char* product) : initialized_(false), platform(0), connect(0) {
        REQUIRE_FALSE(g_library_path.empty());
        REQUIRE(library_.open(g_library_path.c_str()));
#define EOSR_RESOLVE(member, export_name)                                          \
        api.member = reinterpret_cast<decltype(api.member)>(                       \
            library_.symbol(#export_name));                                        \
        REQUIRE(api.member != 0);
        EOSR_RESOLVE(initialize, EOS_Initialize)
        EOSR_RESOLVE(shutdown, EOS_Shutdown)
        EOSR_RESOLVE(create, EOS_Platform_Create)
        EOSR_RESOLVE(release, EOS_Platform_Release)
        EOSR_RESOLVE(tick, EOS_Platform_Tick)
        EOSR_RESOLVE(get_connect, EOS_Platform_GetConnectInterface)
        EOSR_RESOLVE(get_presence, EOS_Platform_GetPresenceInterface)
        EOSR_RESOLVE(login, EOS_Connect_Login)
        EOSR_RESOLVE(logged_in_count, EOS_Connect_GetLoggedInUsersCount)
        EOSR_RESOLVE(product_id_is_valid, EOS_ProductUserId_IsValid)
        EOSR_RESOLVE(product_id_to_string, EOS_ProductUserId_ToString)
        EOSR_RESOLVE(add_presence_changed, EOS_Presence_AddNotifyOnPresenceChanged)
        EOSR_RESOLVE(remove_presence_changed, EOS_Presence_RemoveNotifyOnPresenceChanged)
        EOSR_RESOLVE(add_join_game, EOS_Presence_AddNotifyJoinGameAccepted)
        EOSR_RESOLVE(remove_join_game, EOS_Presence_RemoveNotifyJoinGameAccepted)
#undef EOSR_RESOLVE

        EOS_InitializeOptions initialize_options = {};
        initialize_options.ApiVersion = EOS_INITIALIZE_API_LATEST;
        initialize_options.ProductName = "RuntimeLifetimeProbe";
        initialize_options.ProductVersion = "1";
        REQUIRE(api.initialize(&initialize_options) == EOS_EResult::EOS_Success);
        initialized_ = true;

        options = {};
        options.ApiVersion = EOS_PLATFORM_OPTIONS_API_LATEST;
        options.ProductId = product;
        options.SandboxId = "runtime-lifetime-sandbox";
        options.DeploymentId = "runtime-lifetime-deployment";
        options.ClientCredentials.ClientId = "runtime-lifetime-client";
        options.ClientCredentials.ClientSecret = "runtime-lifetime-secret";
        platform = api.create(&options);
        REQUIRE(platform != 0);
        connect = api.get_connect(platform);
        REQUIRE(connect != 0);
    }

    ~runtime_session() {
        if (platform != 0) {
            api.release(platform);
        }
        if (initialized_) {
            api.shutdown();
        }
    }

    EOS_Connect_LoginOptions login_options() {
        credentials_ = {};
        credentials_.ApiVersion = EOS_CONNECT_CREDENTIALS_API_LATEST;
        credentials_.Token = "runtime-lifetime-device";
        credentials_.Type = EOS_EExternalCredentialType::EOS_ECT_DEVICEID_ACCESS_TOKEN;
        EOS_Connect_LoginOptions out = {};
        out.ApiVersion = EOS_CONNECT_LOGIN_API_LATEST;
        out.Credentials = &credentials_;
        return out;
    }

    runtime_api api;
    EOS_Platform_Options options;
    EOS_HPlatform platform;
    EOS_HConnect connect;

private:
    eosr::platform::dynamic_library library_;
    EOS_Connect_Credentials credentials_;
    bool initialized_;
};

struct reentrant_release_state {
    runtime_api* api;
    EOS_HPlatform platform;
    EOS_HConnect connect;
    int releases;
    bool nested_tick_returned;
    EOS_HConnect post_release_connect;
    int post_release_count;

    reentrant_release_state()
        : api(0), platform(0), connect(0), releases(0), nested_tick_returned(false),
          post_release_connect(0), post_release_count(-1) {}
};

void EOS_CALL release_from_login(const EOS_Connect_LoginCallbackInfo* info) {
    reentrant_release_state& state =
        *static_cast<reentrant_release_state*>(info->ClientData);
    ++state.releases;
    state.api->tick(state.platform); // nested Tick is a no-op
    state.nested_tick_returned = true;
    state.api->release(state.platform);
    state.post_release_connect = state.api->get_connect(state.platform);
    state.post_release_count = state.api->logged_in_count(state.connect);
}

void EOS_CALL count_login(const EOS_Connect_LoginCallbackInfo* info) {
    ++*static_cast<int*>(info->ClientData);
}

struct blocking_release_state {
    std::atomic<bool> entered;
    std::atomic<bool> allow_return;
    std::atomic<bool> exited;
    std::atomic<int> calls;

    blocking_release_state() : entered(false), allow_return(false), exited(false), calls(0) {}
};

void EOS_CALL block_in_login(const EOS_Connect_LoginCallbackInfo* info) {
    blocking_release_state& state =
        *static_cast<blocking_release_state*>(info->ClientData);
    state.calls.fetch_add(1);
    state.entered.store(true);
    while (!state.allow_return.load()) {
        std::this_thread::yield();
    }
    state.exited.store(true);
}

void EOS_CALL ignore_presence_changed(
    const EOS_Presence_PresenceChangedCallbackInfo*) {
}

void EOS_CALL ignore_join_game(
    const EOS_Presence_JoinGameAcceptedCallbackInfo*) {
}

void set_process_environment(const char* name, const char* value) {
#ifdef _WIN32
    _putenv_s(name, value != 0 ? value : "");
#else
    if (value != 0) {
        setenv(name, value, 1);
    } else {
        unsetenv(name);
    }
#endif
}

void make_directory(const std::string& path) {
#ifdef _WIN32
    _mkdir(path.c_str());
#else
    mkdir(path.c_str(), 0755);
#endif
}

std::string read_file(const std::string& path) {
    std::ifstream input(path.c_str(), std::ios::in | std::ios::binary);
    std::ostringstream out;
    out << input.rdbuf();
    return out.str();
}

class scoped_environment {
public:
    scoped_environment(const char* name, const char* value)
        : name_(name), had_value_(std::getenv(name) != 0),
          old_value_(had_value_ ? std::getenv(name) : "") {
        set_process_environment(name_.c_str(), value);
    }

    ~scoped_environment() {
        set_process_environment(name_.c_str(), had_value_ ? old_value_.c_str() : 0);
    }

private:
    std::string name_;
    bool had_value_;
    std::string old_value_;
};

} // namespace

TEST_CASE("Release inside an ABI callback retires every handle and cancels later delegates") {
    runtime_session session("runtime-release-reentrant");
    EOS_ProductUserId foreign_id = reinterpret_cast<EOS_ProductUserId>(
        static_cast<std::uintptr_t>(1));
    CHECK(session.api.product_id_is_valid(foreign_id) == EOS_FALSE);
    char foreign_text[8] = {};
    int32_t foreign_text_length = static_cast<int32_t>(sizeof(foreign_text));
    CHECK(session.api.product_id_to_string(
              foreign_id, foreign_text, &foreign_text_length) == EOS_EResult::EOS_InvalidUser);
    EOS_Connect_LoginOptions login = session.login_options();
    reentrant_release_state first;
    first.api = &session.api;
    first.platform = session.platform;
    first.connect = session.connect;
    int later_calls = 0;

    session.api.login(session.connect, &login, &first, release_from_login);
    session.api.login(session.connect, &login, &later_calls, count_login);
    session.api.tick(session.platform);

    CHECK(first.releases == 1);
    CHECK(first.nested_tick_returned);
    CHECK((first.post_release_connect == 0));
    CHECK(first.post_release_count == 0);
    CHECK(later_calls == 0);
    session.api.tick(session.platform); // stale token remains a no-op

    EOS_HPlatform replacement = session.api.create(&session.options);
    REQUIRE((replacement != 0));
    CHECK((replacement != session.platform));
    CHECK((session.api.get_connect(replacement) != session.connect));
    session.api.release(replacement);
    session.platform = 0;
}

TEST_CASE("cross-thread Release waits for a callback and retires queued delegates") {
    runtime_session session("runtime-release-cross-thread");
    EOS_Connect_LoginOptions login = session.login_options();
    blocking_release_state first;
    int later_calls = 0;
    session.api.login(session.connect, &login, &first, block_in_login);
    session.api.login(session.connect, &login, &later_calls, count_login);

    std::thread tick_thread([&]() { session.api.tick(session.platform); });
    for (int attempt = 0; attempt < 1000 && !first.entered.load(); ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(first.entered.load());

    std::atomic<bool> release_returned(false);
    std::atomic<bool> release_observed_callback_exit(false);
    std::atomic<bool> duplicate_release_returned(false);
    std::atomic<bool> duplicate_release_observed_callback_exit(false);
    std::thread release_thread([&]() {
        session.api.release(session.platform);
        release_observed_callback_exit.store(first.exited.load());
        release_returned.store(true);
    });

    // Retirement is published before Release waits. Observing the stale handle rejected proves
    // the release thread reached the barrier, rather than merely not having been scheduled yet.
    bool retired = false;
    for (int attempt = 0; attempt < 1000 && !retired; ++attempt) {
        retired = session.api.get_connect(session.platform) == 0;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK(retired);
    CHECK_FALSE(release_returned.load());
    CHECK(session.api.logged_in_count(session.connect) == 0);

    // A concurrent duplicate of the still-current token has no teardown authority, but it must
    // join the same quiescence barrier rather than return while ClientData is still in use.
    std::thread duplicate_release_thread([&]() {
        session.api.release(session.platform);
        duplicate_release_observed_callback_exit.store(first.exited.load());
        duplicate_release_returned.store(true);
    });
    for (int attempt = 0; attempt < 25 && !duplicate_release_returned.load(); ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK_FALSE(duplicate_release_returned.load());

    first.allow_return.store(true);
    release_thread.join();
    duplicate_release_thread.join();
    tick_thread.join();
    CHECK(first.exited.load());
    CHECK(release_returned.load());
    CHECK(release_observed_callback_exit.load());
    CHECK(duplicate_release_returned.load());
    CHECK(duplicate_release_observed_callback_exit.load());
    CHECK(first.calls.load() == 1);
    CHECK(later_calls == 0);
    session.platform = 0;
}

TEST_CASE("a stale Presence handle cannot remove a colliding current notification id") {
    const std::size_t library_separator = g_library_path.find_last_of("/\\");
    const std::string library_directory =
        library_separator == std::string::npos ? "." :
        g_library_path.substr(0, library_separator);
    const std::string base = library_directory + "/runtime-lifetime-presence-trace";
    const std::string data = base + "/data";
    const std::string run = base + "/run";
    make_directory(base);
    make_directory(data);
    make_directory(run);
    std::remove((run + "/trace.jsonl").c_str());
    std::remove((run + "/runtime.json").c_str());

    scoped_environment data_env("EOSR_DATA_DIR", data.c_str());
    scoped_environment run_env("EOSR_RUN_DIR", run.c_str());
    scoped_environment trace_env("EOSR_TRACE", "full");
    scoped_environment label_env("EOSR_INSTANCE_LABEL", "stale-presence-handle");

    {
        runtime_session session("runtime-stale-presence-remove");
        EOS_HPresence stale_presence = session.api.get_presence(session.platform);
        REQUIRE(stale_presence != 0);

        EOS_Presence_AddNotifyOnPresenceChangedOptions options = {};
        options.ApiVersion = EOS_PRESENCE_ADDNOTIFYONPRESENCECHANGED_API_LATEST;
        const EOS_NotificationId stale_id = session.api.add_presence_changed(
            stale_presence, &options, 0, ignore_presence_changed);
        REQUIRE(stale_id != EOS_INVALID_NOTIFICATIONID);
        EOS_Presence_AddNotifyJoinGameAcceptedOptions join_options = {};
        join_options.ApiVersion = EOS_PRESENCE_ADDNOTIFYJOINGAMEACCEPTED_API_LATEST;
        const EOS_NotificationId stale_join_id = session.api.add_join_game(
            stale_presence, &join_options, 0, ignore_join_game);
        REQUIRE(stale_join_id != EOS_INVALID_NOTIFICATIONID);

        session.api.release(session.platform);
        session.platform = session.api.create(&session.options);
        REQUIRE(session.platform != 0);
        EOS_HPresence current_presence = session.api.get_presence(session.platform);
        REQUIRE(current_presence != 0);
        REQUIRE(current_presence != stale_presence);

        const EOS_NotificationId current_id = session.api.add_presence_changed(
            current_presence, &options, 0, ignore_presence_changed);
        REQUIRE(current_id != EOS_INVALID_NOTIFICATIONID);
        REQUIRE(current_id == stale_id); // each platform owns a fresh callback manager
        const EOS_NotificationId current_join_id = session.api.add_join_game(
            current_presence, &join_options, 0, ignore_join_game);
        REQUIRE(current_join_id != EOS_INVALID_NOTIFICATIONID);
        REQUIRE(current_join_id == stale_join_id);

        session.api.remove_presence_changed(stale_presence, current_id);
        session.api.remove_join_game(stale_presence, current_join_id);
        session.api.remove_presence_changed(current_presence, current_id);
        session.api.remove_join_game(current_presence, current_join_id);
    }

    const std::string trace = read_file(run + "/trace.jsonl");
    REQUIRE_FALSE(trace.empty());
    const std::string remove_call =
        "\"kind\":\"call\",\"fn\":\"EOS_Presence_RemoveNotifyOnPresenceChanged\"";
    const std::size_t stale_call = trace.find(remove_call);
    REQUIRE(stale_call != std::string::npos);
    const std::size_t current_call = trace.find(remove_call, stale_call + remove_call.size());
    REQUIRE(current_call != std::string::npos);
    const std::size_t removal = trace.find(
        "\"event\":\"PresenceChanged\",\"action\":\"remove\"");
    REQUIRE(removal != std::string::npos);
    CHECK(removal > current_call);

    const std::string join_remove_call =
        "\"kind\":\"call\",\"fn\":\"EOS_Presence_RemoveNotifyJoinGameAccepted\"";
    const std::size_t stale_join_call = trace.find(join_remove_call);
    REQUIRE(stale_join_call != std::string::npos);
    const std::size_t current_join_call =
        trace.find(join_remove_call, stale_join_call + join_remove_call.size());
    REQUIRE(current_join_call != std::string::npos);
    const std::size_t join_removal = trace.find(
        "\"event\":\"JoinGameAccepted\",\"action\":\"remove\"");
    REQUIRE(join_removal != std::string::npos);
    CHECK(join_removal > current_join_call);
}
