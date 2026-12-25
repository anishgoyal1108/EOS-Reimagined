#include "doctest.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "abandoned_call.h"
#include "eos_connect.h"
#include "eos_init.h"
#include "eos_logging.h"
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
    decltype(&::EOS_Connect_AddNotifyLoginStatusChanged) add_login_status = 0;
    decltype(&::EOS_Connect_RemoveNotifyLoginStatusChanged) remove_login_status = 0;
    decltype(&::EOS_Logging_SetCallback) set_log_callback = 0;
    decltype(&::EOS_Logging_SetLogLevel) set_log_level = 0;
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
        EOSR_RESOLVE(add_login_status, EOS_Connect_AddNotifyLoginStatusChanged)
        EOSR_RESOLVE(remove_login_status, EOS_Connect_RemoveNotifyLoginStatusChanged)
        EOSR_RESOLVE(set_log_callback, EOS_Logging_SetCallback)
        EOSR_RESOLVE(set_log_level, EOS_Logging_SetLogLevel)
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

void EOS_CALL leave_login(const EOS_Connect_LoginCallbackInfo* info) {
    ++*static_cast<int*>(info->ClientData);
    eosr_tests::leave_call();
}

void EOS_CALL leave_login_status(const EOS_Connect_LoginStatusChangedCallbackInfo* info) {
    ++*static_cast<int*>(info->ClientData);
    eosr_tests::leave_call();
}

void EOS_CALL count_login_status(const EOS_Connect_LoginStatusChangedCallbackInfo* info) {
    ++*static_cast<int*>(info->ClientData);
}

struct ticking_state {
    runtime_session* session;
    bool leaves;
    bool releases;
    int calls;
    int* others;
    int others_during_the_call;
};

void EOS_CALL tick_in_login(const EOS_Connect_LoginCallbackInfo* info) {
    ticking_state& state = *static_cast<ticking_state*>(info->ClientData);
    ++state.calls;
    state.session->api.tick(state.session->platform);
    state.session->api.tick(state.session->platform);
    state.others_during_the_call = *state.others;
    if (state.releases) {
        state.session->api.release(state.session->platform);
    }
    if (state.leaves) {
        eosr_tests::leave_call();
    }
}

struct released_elsewhere {
    runtime_session* session;
    std::shared_ptr<std::atomic<bool> > released;
};

void EOS_CALL leave_while_released(const EOS_Connect_LoginCallbackInfo* info) {
    const released_elsewhere& state = *static_cast<released_elsewhere*>(info->ClientData);
    runtime_session* const session = state.session;
    const std::shared_ptr<std::atomic<bool> > released = state.released;
    std::thread([session, released]() {
        session->api.release(session->platform);
        released->store(true);
    }).detach();
    while (session->api.get_connect(session->platform) != 0) {
        std::this_thread::yield();
    }
    // The other thread waits for this handler from here on.
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    eosr_tests::leave_call();
}

// A handler of the login status that another thread removes while it runs.
struct removed_elsewhere {
    explicit removed_elsewhere(runtime_session& with)
        : session(with), id(EOS_INVALID_NOTIFICATIONID), asks(false), leaves(false), calls(0),
          removing(false), inside(false), removed(false), inside_at_return(false) {}

    void remove() {
        while (!inside.load()) {
            std::this_thread::yield();
        }
        removing.store(true);
        session.api.remove_login_status(session.connect, id);
        inside_at_return.store(inside.load());
        removed.store(true);
    }

    runtime_session& session;
    EOS_NotificationId id;
    bool asks;   // the handler calls the SDK too
    bool leaves; // the handler never returns
    std::atomic<int> calls;
    std::atomic<bool> removing;
    std::atomic<bool> inside;
    std::atomic<bool> removed;
    std::atomic<bool> inside_at_return;
};

void EOS_CALL run_while_removed(const EOS_Connect_LoginStatusChangedCallbackInfo* info) {
    removed_elsewhere& state = *static_cast<removed_elsewhere*>(info->ClientData);
    ++state.calls;
    state.inside.store(true);
    while (!state.removing.load()) {
        std::this_thread::yield();
    }
    // The other thread waits in RemoveNotify from here on.
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    if (state.asks) {
        state.session.api.logged_in_count(state.session.connect);
    }
    if (state.leaves) {
        eosr_tests::leave_call();
    }
    state.inside.store(false);
}

std::vector<std::string> g_log;
bool g_leave_log = false;

void EOS_CALL keep_log(const EOS_LogMessage* message) {
    g_log.push_back(message->Message);
    if (g_leave_log) {
        eosr_tests::leave_call();
    }
}

// The library's log for one case.
class kept_log {
public:
    explicit kept_log(runtime_session& session) : session_(session) {
        g_log.clear();
        g_leave_log = false;
        session_.api.set_log_callback(keep_log);
        session_.api.set_log_level(EOS_ELogCategory::EOS_LC_ALL_CATEGORIES,
                                   EOS_ELogLevel::EOS_LOG_Warning);
    }

    ~kept_log() { session_.api.set_log_callback(0); }

    std::size_t abandoned() const {
        std::size_t count = 0;
        for (std::size_t i = 0; i < g_log.size(); ++i) {
            count += g_log[i].find("never returned") != std::string::npos ? 1 : 0;
        }
        return count;
    }

private:
    runtime_session& session_;
};

// From the same height each time, as a game's loop calls it.
bool tick_returns(runtime_session& session) {
    return eosr_tests::returns([&]() { session.api.tick(session.platform); });
}

EOS_NotificationId watch_login_status(runtime_session& session, void* client_data,
                                      EOS_Connect_OnLoginStatusChangedCallback handler) {
    EOS_Connect_AddNotifyLoginStatusChangedOptions options = {};
    options.ApiVersion = EOS_CONNECT_ADDNOTIFYLOGINSTATUSCHANGED_API_LATEST;
    return session.api.add_login_status(session.connect, &options, client_data, handler);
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

    // The stale handle is refused only once the other thread has begun its release.
    bool retired = false;
    for (int attempt = 0; attempt < 1000 && !retired; ++attempt) {
        retired = session.api.get_connect(session.platform) == 0;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK(retired);
    CHECK_FALSE(release_returned.load());
    CHECK(session.api.logged_in_count(session.connect) == 0);

    // A second release must wait as well, because ClientData is still in use.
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

TEST_CASE("the tick after a completion that never returned delivers what waited") {
    runtime_session session("runtime-abandoned-completion");
    kept_log log(session);
    EOS_Connect_LoginOptions login = session.login_options();
    int left = 0;
    int later = 0;
    int status = 0;
    REQUIRE(watch_login_status(session, &status, count_login_status) != EOS_INVALID_NOTIFICATIONID);
    session.api.login(session.connect, &login, &left, leave_login);
    session.api.login(session.connect, &login, &later, count_login);

    CHECK_FALSE(tick_returns(session));
    CHECK(left == 1);
    CHECK(later == 0);
    CHECK(log.abandoned() == 0);

    CHECK(tick_returns(session));
    CHECK(left == 1);
    CHECK(later == 1);
    CHECK(status == 1);
    CHECK(log.abandoned() == 1);

    session.api.login(session.connect, &login, &later, count_login);
    CHECK(tick_returns(session));
    CHECK(later == 2);
    CHECK(log.abandoned() == 1);
}

TEST_CASE("the tick after a notification handler that never returned delivers what waited") {
    runtime_session session("runtime-abandoned-notification");
    kept_log log(session);
    EOS_Connect_LoginOptions login = session.login_options();
    int left = 0;
    int later = 0;
    int status = 0;
    const EOS_NotificationId id = watch_login_status(session, &left, leave_login_status);
    REQUIRE(id != EOS_INVALID_NOTIFICATIONID);
    REQUIRE(watch_login_status(session, &status, count_login_status) != EOS_INVALID_NOTIFICATIONID);
    session.api.login(session.connect, &login, &later, count_login);

    for (int tick = 0; tick < 5 && left == 0; ++tick) {
        tick_returns(session);
    }
    REQUIRE(left == 1);
    CHECK(tick_returns(session));
    CHECK(tick_returns(session));
    CHECK(left == 1);
    CHECK(later == 1);
    CHECK(status == 1);
    REQUIRE(log.abandoned() == 1);
    CHECK(g_log.back().find("ConnectLoginStatusChanged") != std::string::npos);

    // An unregister waits for a handler that runs; this one runs no more.
    CHECK(eosr_tests::ends_on_another_thread(
        [&]() { session.api.remove_login_status(session.connect, id); }));
}

TEST_CASE("RemoveNotify on another thread waits for a handler that runs and holds up nobody") {
    runtime_session session("runtime-removed-elsewhere");
    removed_elsewhere state(session);
    SUBCASE("the handler only returns") {}
    SUBCASE("the handler calls the SDK") { state.asks = true; }
    const eosr_tests::stuck_guard guard("RemoveNotify while the handler runs");
    state.id = watch_login_status(session, &state, run_while_removed);
    REQUIRE(state.id != EOS_INVALID_NOTIFICATIONID);
    int later = 0;
    EOS_Connect_LoginOptions login = session.login_options();
    session.api.login(session.connect, &login, &later, count_login);

    std::thread remover([&]() { state.remove(); });
    while (!state.removed.load()) {
        session.api.tick(session.platform);
    }
    remover.join();
    CHECK_FALSE(state.inside_at_return.load());
    session.api.login(session.connect, &login, &later, count_login);
    for (int tick = 0; tick < 5; ++tick) {
        session.api.tick(session.platform);
    }
    CHECK(later == 2);
    CHECK(state.calls.load() == 1);
}

TEST_CASE("RemoveNotify on another thread goes on once the handler is known to be gone") {
    runtime_session session("runtime-removed-abandoned");
    removed_elsewhere state(session);
    state.leaves = true;
    const eosr_tests::stuck_guard guard("RemoveNotify while the handler never returns");
    state.id = watch_login_status(session, &state, run_while_removed);
    REQUIRE(state.id != EOS_INVALID_NOTIFICATIONID);
    int later = 0;
    EOS_Connect_LoginOptions login = session.login_options();
    session.api.login(session.connect, &login, &later, count_login);

    std::thread remover([&]() { state.remove(); });
    while (tick_returns(session)) {
    }
    CHECK_FALSE(state.removed.load());
    CHECK(tick_returns(session));
    remover.join();
    CHECK(tick_returns(session));
    CHECK(later == 1);
    CHECK(state.calls.load() == 1);
}

TEST_CASE("a handler that called Tick and never returned is told from one that still runs") {
    runtime_session session("runtime-abandoned-after-tick");
    kept_log log(session);
    EOS_Connect_LoginOptions login = session.login_options();
    int later = 0;
    ticking_state state = {&session, false, false, 0, &later, -1};
    session.api.login(session.connect, &login, &state, tick_in_login);
    session.api.login(session.connect, &login, &later, count_login);
    CHECK(tick_returns(session));
    CHECK(state.calls == 1);
    CHECK(state.others_during_the_call == 0);
    CHECK(later == 1);
    CHECK(log.abandoned() == 0);

    state.leaves = true;
    session.api.login(session.connect, &login, &state, tick_in_login);
    session.api.login(session.connect, &login, &later, count_login);
    CHECK_FALSE(tick_returns(session));
    CHECK(state.calls == 2);
    CHECK(state.others_during_the_call == 1);
    CHECK(later == 1);
    CHECK(tick_returns(session));
    CHECK(state.calls == 2);
    CHECK(later == 2);
    CHECK(log.abandoned() == 1);
}

TEST_CASE("two handlers in a row that never return cost one tick each") {
    runtime_session session("runtime-abandoned-twice");
    kept_log log(session);
    EOS_Connect_LoginOptions login = session.login_options();
    int left = 0;
    int later = 0;
    session.api.login(session.connect, &login, &left, leave_login);
    session.api.login(session.connect, &login, &left, leave_login);
    session.api.login(session.connect, &login, &later, count_login);
    CHECK_FALSE(tick_returns(session));
    CHECK_FALSE(tick_returns(session));
    CHECK(tick_returns(session));
    CHECK(left == 2);
    CHECK(later == 1);
    CHECK(log.abandoned() == 2);
}

TEST_CASE("a handler that released the platform and never returned leaves room for the next one") {
    runtime_session session("runtime-abandoned-release");
    EOS_Connect_LoginOptions login = session.login_options();
    int later = 0;
    ticking_state state = {&session, true, true, 0, &later, -1};
    session.api.login(session.connect, &login, &state, tick_in_login);
    CHECK_FALSE(tick_returns(session));
    REQUIRE(state.calls == 1);
    session.platform = session.api.create(&session.options);
    REQUIRE(session.platform != 0);
    session.connect = session.api.get_connect(session.platform);
    REQUIRE(session.connect != 0);
    session.api.login(session.connect, &login, &later, count_login);
    CHECK(tick_returns(session));
    CHECK(later == 1);
}

TEST_CASE("Release right after a handler that never returned ends the platform") {
    runtime_session session("runtime-abandoned-then-release");
    EOS_Connect_LoginOptions login = session.login_options();
    int left = 0;
    session.api.login(session.connect, &login, &left, leave_login);
    CHECK_FALSE(tick_returns(session));
    session.api.release(session.platform);
    session.platform = session.api.create(&session.options);
    CHECK(session.platform != 0);
}

TEST_CASE("Release that waits for a handler goes on once the handler is known to be gone") {
    runtime_session session("runtime-abandoned-while-released");
    EOS_Connect_LoginOptions login = session.login_options();
    released_elsewhere state = {&session, std::shared_ptr<std::atomic<bool> >(
                                              new std::atomic<bool>(false))};
    session.api.login(session.connect, &login, &state, leave_while_released);
    CHECK_FALSE(tick_returns(session));
    CHECK_FALSE(state.released->load());
    CHECK(tick_returns(session));
    for (int attempt = 0; attempt < 3000 && !state.released->load(); ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(state.released->load());
    session.platform = session.api.create(&session.options);
    CHECK(session.platform != 0);
}

TEST_CASE("Release on another thread does not wait for a handler that never returned") {
    runtime_session session("runtime-abandoned-cross-thread");
    EOS_Connect_LoginOptions login = session.login_options();
    int left = 0;
    session.api.login(session.connect, &login, &left, leave_login);
    CHECK_FALSE(tick_returns(session));
    CHECK(tick_returns(session));
    REQUIRE(eosr_tests::ends_on_another_thread(
        [&]() { session.api.release(session.platform); }));
    session.platform = 0;
}

TEST_CASE("a log callback that leaves over the line about a handler costs nothing more") {
    runtime_session session("runtime-abandoned-log");
    kept_log log(session);
    EOS_Connect_LoginOptions login = session.login_options();
    int left = 0;
    int later = 0;
    session.api.login(session.connect, &login, &left, leave_login);
    session.api.login(session.connect, &login, &later, count_login);
    CHECK_FALSE(tick_returns(session));
    g_leave_log = true;
    CHECK_FALSE(tick_returns(session));
    CHECK(log.abandoned() == 1);
    CHECK(tick_returns(session));
    CHECK(later == 1);
    CHECK(log.abandoned() == 1);
    CHECK(eosr_tests::ends_on_another_thread(
        [&]() { session.api.logged_in_count(session.connect); }));
}

TEST_CASE("the trace has one line for a handler that never returned") {
    const std::size_t separator = g_library_path.find_last_of("/\\");
    const std::string base = (separator == std::string::npos ? std::string(".")
                                                             : g_library_path.substr(0, separator)) +
                             "/runtime-lifetime-abandoned-trace";
    const std::string data = base + "/data";
    const std::string run = base + "/run";
    make_directory(base);
    make_directory(data);
    make_directory(run);
    std::remove((run + "/trace.jsonl").c_str());
    std::remove((run + "/runtime.json").c_str());
    scoped_environment data_env("EOSR_DATA_DIR", data.c_str());
    scoped_environment run_env("EOSR_RUN_DIR", run.c_str());
    scoped_environment trace_env("EOSR_TRACE", "errors");
    {
        runtime_session session("runtime-abandoned-trace");
        kept_log log(session);
        EOS_Connect_LoginOptions login = session.login_options();
        int left = 0;
        session.api.login(session.connect, &login, &left, leave_login);
        CHECK_FALSE(tick_returns(session));
        CHECK(tick_returns(session));
        CHECK(tick_returns(session));
        CHECK(log.abandoned() == 1);
    }
    const std::string trace = read_file(run + "/trace.jsonl");
    const std::string line =
        "\"kind\":\"meta\",\"event\":\"callback_abandoned\",\"source\":\"EOS_Connect_Login\"";
    const std::size_t first = trace.find(line);
    REQUIRE(first != std::string::npos);
    CHECK(trace.find("callback_abandoned", first + line.size()) == std::string::npos);
}
