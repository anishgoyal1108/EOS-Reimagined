#include "doctest.h"

#include <cstring>
#include <cstdlib>
#include <string>
#include <vector>

#include "eos_sdk.h"
#include "eos_init.h"
#include "eos_connect.h"
#include "eos_auth.h"
#include "eos_p2p.h"
#include "eos_presence.h"
#include "eos_sessions.h"
#include "eos_lobby.h"
#include "eos_ecom.h"
#include "eos_achievements.h"
#include "eos_playerdatastorage.h"

#include "platform/dynlib.h"
#include "platform/paths.h"

using namespace eosr::platform;

// The path to the built .so/.dll under test, from the integration main.
extern std::string g_library_path;

namespace {

#define RESOLVE(var, api_name) \
    auto var = reinterpret_cast<decltype(&api_name)>(lib.symbol(#api_name)); \
    REQUIRE((var != nullptr))

bool g_login_fired = false;
EOS_EResult g_login_result = EOS_EResult::EOS_UnexpectedError;
EOS_ProductUserId g_login_user = nullptr;
int g_status_changed = 0;
bool g_ecom_fired = false;
EOS_EResult g_ecom_result = EOS_EResult::EOS_Success;
int g_storage_callbacks = 0;
bool g_auth_delete_fired = false;
void EOS_CALL on_login(const EOS_Connect_LoginCallbackInfo* info) {
    g_login_fired = true;
    g_login_result = info->ResultCode;
    g_login_user = info->LocalUserId;
}
void EOS_CALL on_status_changed(const EOS_Connect_LoginStatusChangedCallbackInfo*) {
    g_status_changed++;
}
void EOS_CALL on_ecom_ownership(const EOS_Ecom_QueryOwnershipCallbackInfo* info) {
    g_ecom_fired = true;
    g_ecom_result = info->ResultCode;
}
void EOS_CALL on_storage_delete(const EOS_PlayerDataStorage_DeleteCacheCallbackInfo* info) {
    CHECK(info->ResultCode == EOS_EResult::EOS_NotImplemented);
    g_storage_callbacks++;
}
void EOS_CALL on_storage_read(const EOS_PlayerDataStorage_ReadFileCallbackInfo* info) {
    CHECK(info->ResultCode == EOS_EResult::EOS_NotImplemented);
    g_storage_callbacks++;
}
void EOS_CALL on_achievement_unlocked(const EOS_Achievements_OnAchievementsUnlockedCallbackV2Info*) {}
void EOS_CALL on_auth_delete(const EOS_Auth_DeletePersistentAuthCallbackInfo* info) {
    CHECK(info->ResultCode == EOS_EResult::EOS_NotImplemented);
    g_auth_delete_fired = true;
}
void EOS_CALL on_join_game_accepted(const EOS_Presence_JoinGameAcceptedCallbackInfo*) {}
void EOS_CALL on_join_session_accepted(const EOS_Sessions_JoinSessionAcceptedCallbackInfo*) {}
void EOS_CALL on_join_lobby_accepted(const EOS_Lobby_JoinLobbyAcceptedCallbackInfo*) {}
bool g_trace_lobby_create_fired = false;
EOS_EResult g_trace_lobby_create_result = EOS_EResult::EOS_UnexpectedError;
std::string g_trace_lobby_id;
bool g_trace_lobby_leave_fired = false;
EOS_EResult g_trace_lobby_leave_result = EOS_EResult::EOS_UnexpectedError;
void EOS_CALL on_trace_lobby_create(const EOS_Lobby_CreateLobbyCallbackInfo* info) {
    g_trace_lobby_create_fired = true;
    g_trace_lobby_create_result =
        info != nullptr ? info->ResultCode : EOS_EResult::EOS_UnexpectedError;
    g_trace_lobby_id =
        (info != nullptr && info->LobbyId != nullptr) ? info->LobbyId : "";
}
void EOS_CALL on_trace_lobby_leave(const EOS_Lobby_LeaveLobbyCallbackInfo* info) {
    g_trace_lobby_leave_fired = true;
    g_trace_lobby_leave_result =
        info != nullptr ? info->ResultCode : EOS_EResult::EOS_UnexpectedError;
}

void set_env(const char* name, const char* value) {
#if defined(_WIN32)
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}

std::string slurp(const std::string& path) {
    std::string out;
    read_file_capped(path, 16 * 1024 * 1024, out);
    return out;
}

std::vector<std::string> split_lines(const std::string& text) {
    std::vector<std::string> lines;
    std::size_t start = 0;
    while (start <= text.size()) {
        const std::size_t nl = text.find('\n', start);
        if (nl == std::string::npos) {
            if (start < text.size()) {
                lines.push_back(text.substr(start));
            }
            break;
        }
        lines.push_back(text.substr(start, nl - start));
        start = nl + 1;
    }
    return lines;
}

// Pull the integer value of the "seq" envelope field out of one record line, or -1 if absent.
long parse_seq(const std::string& line) {
    const std::string key = "\"seq\":";
    const std::size_t at = line.find(key);
    if (at == std::string::npos) {
        return -1;
    }
    std::size_t i = at + key.size();
    long value = 0;
    bool any = false;
    while (i < line.size() && line[i] >= '0' && line[i] <= '9') {
        value = value * 10 + (line[i] - '0');
        any = true;
        i++;
    }
    return any ? value : -1;
}

// The first line whose text contains `needle`, or empty if there is none.
std::string find_line(const std::vector<std::string>& lines, const std::string& needle) {
    for (std::size_t i = 0; i < lines.size(); i++) {
        if (lines[i].find(needle) != std::string::npos) {
            return lines[i];
        }
    }
    return std::string();
}

// The value of a string field ("corr":"c#0" -> c#0), or empty if the field is absent.
std::string field_of(const std::string& line, const std::string& name) {
    const std::string key = "\"" + name + "\":\"";
    const std::size_t at = line.find(key);
    if (at == std::string::npos) {
        return std::string();
    }
    const std::size_t start = at + key.size();
    const std::size_t end = line.find('"', start);
    return (end == std::string::npos) ? std::string() : line.substr(start, end - start);
}

std::size_t count_records(const std::vector<std::string>& lines, const std::string& kind,
                          const std::string& fn) {
    std::size_t count = 0;
    for (std::size_t i = 0; i < lines.size(); i++) {
        if (field_of(lines[i], "kind") == kind && field_of(lines[i], "fn") == fn) {
            count++;
        }
    }
    return count;
}

std::size_t count_events(const std::vector<std::string>& lines, const std::string& kind,
                         const std::string& event) {
    std::size_t count = 0;
    for (std::size_t i = 0; i < lines.size(); i++) {
        if (field_of(lines[i], "kind") == kind && field_of(lines[i], "event") == event) {
            count++;
        }
    }
    return count;
}

} // namespace

// The real observability path: enable tracing through the loaded library and drive one whole EOS
// lifetime, then check the run it produced. Runner mode gives us a known directory to read back.
TEST_CASE("tracing through the loaded library produces a well-formed run") {
    REQUIRE_FALSE(g_library_path.empty());

    const std::string base = EOSR_PROBE_DIR;
    const std::string data = base + "/data";
    const std::string run = base + "/run-probe";
    REQUIRE(make_directories(data));
    REQUIRE(make_directories(run));
    // A run directory the runner "already created": clear any owned files a previous run left, so the
    // library exclusively creates a fresh trace.jsonl and runtime.json.
    remove_file(run + "/trace.jsonl");
    remove_file(run + "/runtime.json");

    set_env("EOSR_DATA_DIR", data.c_str());
    set_env("EOSR_RUN_DIR", run.c_str());
    set_env("EOSR_TRACE", "full");
    set_env("EOSR_INSTANCE_LABEL", "probe");

    dynamic_library lib;
    REQUIRE(lib.open(g_library_path.c_str()));
    RESOLVE(fn_initialize, EOS_Initialize);
    RESOLVE(fn_shutdown, EOS_Shutdown);
    RESOLVE(fn_create, EOS_Platform_Create);
    RESOLVE(fn_release, EOS_Platform_Release);
    RESOLVE(fn_tick, EOS_Platform_Tick);

    EOS_InitializeOptions iopts = {};
    iopts.ApiVersion = EOS_INITIALIZE_API_LATEST;
    iopts.ProductName = "TraceProbe";
    iopts.ProductVersion = "1.0.0";
    REQUIRE(fn_initialize(&iopts) == EOS_EResult::EOS_Success);

    EOS_Platform_Options popts = {};
    popts.ApiVersion = EOS_PLATFORM_OPTIONS_API_LATEST;
    popts.ProductId = "prod-abc";
    popts.SandboxId = "sandbox-1";
    popts.DeploymentId = "deploy-2";
    popts.ClientCredentials.ClientId = "client";
    popts.ClientCredentials.ClientSecret = "secret";
    EOS_HPlatform platform = fn_create(&popts);
    REQUIRE((platform != nullptr));

    // Drive one real asynchronous operation, exactly as a game would: log in, then tick until the
    // completion fires. This is what the call/return/callback correlation is checked against below.
    RESOLVE(fn_get_connect, EOS_Platform_GetConnectInterface);
    RESOLVE(fn_login, EOS_Connect_Login);
    RESOLVE(fn_add_status, EOS_Connect_AddNotifyLoginStatusChanged);
    RESOLVE(fn_remove_status, EOS_Connect_RemoveNotifyLoginStatusChanged);
    RESOLVE(fn_puid_to_string, EOS_ProductUserId_ToString);
    RESOLVE(fn_get_ecom, EOS_Platform_GetEcomInterface);
    RESOLVE(fn_query_ownership, EOS_Ecom_QueryOwnership);
    RESOLVE(fn_get_storage, EOS_Platform_GetPlayerDataStorageInterface);
    RESOLVE(fn_delete_cache, EOS_PlayerDataStorage_DeleteCache);
    RESOLVE(fn_read_file, EOS_PlayerDataStorage_ReadFile);
    RESOLVE(fn_get_achievements, EOS_Platform_GetAchievementsInterface);
    RESOLVE(fn_add_achievement, EOS_Achievements_AddNotifyAchievementsUnlockedV2);
    RESOLVE(fn_remove_achievement, EOS_Achievements_RemoveNotifyAchievementsUnlocked);
    RESOLVE(fn_get_auth, EOS_Platform_GetAuthInterface);
    RESOLVE(fn_auth_delete, EOS_Auth_DeletePersistentAuth);
    RESOLVE(fn_connect_status, EOS_Connect_GetLoginStatus);
    RESOLVE(fn_get_p2p, EOS_Platform_GetP2PInterface);
    RESOLVE(fn_p2p_send, EOS_P2P_SendPacket);
    RESOLVE(fn_get_presence, EOS_Platform_GetPresenceInterface);
    RESOLVE(fn_add_join_game, EOS_Presence_AddNotifyJoinGameAccepted);
    RESOLVE(fn_remove_join_game, EOS_Presence_RemoveNotifyJoinGameAccepted);
    RESOLVE(fn_get_sessions, EOS_Platform_GetSessionsInterface);
    RESOLVE(fn_create_session_search, EOS_Sessions_CreateSessionSearch);
    RESOLVE(fn_release_session_search, EOS_SessionSearch_Release);
    RESOLVE(fn_add_join_session, EOS_Sessions_AddNotifyJoinSessionAccepted);
    RESOLVE(fn_remove_join_session, EOS_Sessions_RemoveNotifyJoinSessionAccepted);
    RESOLVE(fn_get_lobby, EOS_Platform_GetLobbyInterface);
    RESOLVE(fn_create_lobby_search, EOS_Lobby_CreateLobbySearch);
    RESOLVE(fn_release_lobby_search, EOS_LobbySearch_Release);
    RESOLVE(fn_add_join_lobby, EOS_Lobby_AddNotifyJoinLobbyAccepted);
    RESOLVE(fn_remove_join_lobby, EOS_Lobby_RemoveNotifyJoinLobbyAccepted);
    RESOLVE(fn_create_lobby, EOS_Lobby_CreateLobby);
    RESOLVE(fn_leave_lobby, EOS_Lobby_LeaveLobby);
    EOS_HConnect connect = fn_get_connect(platform);
    REQUIRE((connect != nullptr));

    EOS_Connect_AddNotifyLoginStatusChangedOptions notify_opts = {};
    notify_opts.ApiVersion = EOS_CONNECT_ADDNOTIFYLOGINSTATUSCHANGED_API_LATEST;
    const EOS_NotificationId status_id =
        fn_add_status(connect, &notify_opts, nullptr, on_status_changed);
    REQUIRE(status_id != EOS_INVALID_NOTIFICATIONID);

    EOS_Connect_Credentials creds = {};
    creds.ApiVersion = EOS_CONNECT_CREDENTIALS_API_LATEST;
    creds.Token = "unused";
    creds.Type = EOS_EExternalCredentialType::EOS_ECT_DEVICEID_ACCESS_TOKEN;
    EOS_Connect_LoginOptions login = {};
    login.ApiVersion = EOS_CONNECT_LOGIN_API_LATEST;
    login.Credentials = &creds;
    fn_login(connect, &login, nullptr, on_login);

    for (int i = 0; i < 8 && !g_login_fired; i++) {
        fn_tick(platform);
    }
    CHECK(g_login_fired);
    CHECK(g_login_result == EOS_EResult::EOS_Success);
    CHECK(g_status_changed == 1);
    REQUIRE((g_login_user != nullptr));

    char raw_user_buffer[128] = {};
    int32_t raw_user_length = static_cast<int32_t>(sizeof(raw_user_buffer));
    REQUIRE(fn_puid_to_string(g_login_user, raw_user_buffer, &raw_user_length) ==
            EOS_EResult::EOS_Success);
    const std::string raw_user(raw_user_buffer);
    REQUIRE_FALSE(raw_user.empty());
    CHECK(fn_connect_status(connect, g_login_user) == EOS_ELoginStatus::EOS_LS_LoggedIn);

    EOS_P2P_SocketId socket = {};
    socket.ApiVersion = EOS_P2P_SOCKETID_API_LATEST;
    std::memcpy(socket.SocketName, "trace", sizeof("trace"));
    const char packet_payload[] = "p2p-private-payload";
    EOS_P2P_SendPacketOptions send = {};
    send.ApiVersion = EOS_P2P_SENDPACKET_API_LATEST;
    send.LocalUserId = g_login_user;
    send.RemoteUserId = g_login_user;
    send.SocketId = &socket;
    send.Channel = 7;
    send.DataLengthBytes = static_cast<uint32_t>(sizeof(packet_payload) - 1);
    send.Data = packet_payload;
    send.Reliability = EOS_EPacketReliability::EOS_PR_ReliableOrdered;
    send.bDisableAutoAcceptConnection = EOS_TRUE;
    CHECK(fn_p2p_send(fn_get_p2p(platform), &send) == EOS_EResult::EOS_NoConnection);

    EOS_Presence_AddNotifyJoinGameAcceptedOptions join_game = {};
    join_game.ApiVersion = EOS_PRESENCE_ADDNOTIFYJOINGAMEACCEPTED_API_LATEST;
    const EOS_NotificationId join_game_id = fn_add_join_game(
        fn_get_presence(platform), &join_game, nullptr, on_join_game_accepted);
    REQUIRE(join_game_id != EOS_INVALID_NOTIFICATIONID);
    fn_remove_join_game(fn_get_presence(platform), join_game_id);

    EOS_HSessions sessions = fn_get_sessions(platform);
    REQUIRE((sessions != nullptr));
    EOS_Sessions_CreateSessionSearchOptions session_search_options = {};
    session_search_options.ApiVersion = EOS_SESSIONS_CREATESESSIONSEARCH_API_LATEST;
    session_search_options.MaxSearchResults = 8;
    EOS_HSessionSearch session_search = nullptr;
    REQUIRE(fn_create_session_search(sessions, &session_search_options, &session_search) ==
            EOS_EResult::EOS_Success);
    REQUIRE((session_search != nullptr));
    fn_release_session_search(session_search);

    EOS_Sessions_AddNotifyJoinSessionAcceptedOptions join_session = {};
    join_session.ApiVersion = EOS_SESSIONS_ADDNOTIFYJOINSESSIONACCEPTED_API_LATEST;
    const EOS_NotificationId join_session_id = fn_add_join_session(
        sessions, &join_session, nullptr, on_join_session_accepted);
    REQUIRE(join_session_id != EOS_INVALID_NOTIFICATIONID);
    fn_remove_join_session(sessions, join_session_id);

    EOS_HLobby lobby = fn_get_lobby(platform);
    REQUIRE((lobby != nullptr));
    EOS_Lobby_CreateLobbySearchOptions lobby_search_options = {};
    lobby_search_options.ApiVersion = EOS_LOBBY_CREATELOBBYSEARCH_API_LATEST;
    lobby_search_options.MaxResults = 8;
    EOS_HLobbySearch lobby_search = nullptr;
    REQUIRE(fn_create_lobby_search(lobby, &lobby_search_options, &lobby_search) ==
            EOS_EResult::EOS_Success);
    REQUIRE((lobby_search != nullptr));
    fn_release_lobby_search(lobby_search);

    EOS_Lobby_AddNotifyJoinLobbyAcceptedOptions join_lobby = {};
    join_lobby.ApiVersion = EOS_LOBBY_ADDNOTIFYJOINLOBBYACCEPTED_API_LATEST;
    const EOS_NotificationId join_lobby_id = fn_add_join_lobby(
        lobby, &join_lobby, nullptr, on_join_lobby_accepted);
    REQUIRE(join_lobby_id != EOS_INVALID_NOTIFICATIONID);
    fn_remove_join_lobby(lobby, join_lobby_id);

    const std::string raw_terminal_lobby = "trace-terminal-lobby";
    EOS_Lobby_CreateLobbyOptions create_lobby = {};
    create_lobby.ApiVersion = EOS_LOBBY_CREATELOBBY_API_LATEST;
    create_lobby.LocalUserId = g_login_user;
    create_lobby.MaxLobbyMembers = 4;
    create_lobby.PermissionLevel = EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED;
    create_lobby.bAllowInvites = EOS_TRUE;
    create_lobby.BucketId = "trace-terminal";
    create_lobby.bDisableHostMigration = EOS_FALSE;
    create_lobby.LobbyId = raw_terminal_lobby.c_str();
    g_trace_lobby_create_fired = false;
    g_trace_lobby_create_result = EOS_EResult::EOS_UnexpectedError;
    g_trace_lobby_id.clear();
    fn_create_lobby(lobby, &create_lobby, nullptr, on_trace_lobby_create);
    CHECK_FALSE(g_trace_lobby_create_fired);
    for (int i = 0; i < 8 && !g_trace_lobby_create_fired; i++) {
        fn_tick(platform);
    }
    REQUIRE(g_trace_lobby_create_fired);
    REQUIRE(g_trace_lobby_create_result == EOS_EResult::EOS_Success);
    REQUIRE(g_trace_lobby_id == raw_terminal_lobby);

    EOS_Lobby_LeaveLobbyOptions leave_lobby = {};
    leave_lobby.ApiVersion = EOS_LOBBY_LEAVELOBBY_API_LATEST;
    leave_lobby.LocalUserId = g_login_user;
    leave_lobby.LobbyId = g_trace_lobby_id.c_str();
    g_trace_lobby_leave_fired = false;
    g_trace_lobby_leave_result = EOS_EResult::EOS_UnexpectedError;
    fn_leave_lobby(lobby, &leave_lobby, nullptr, on_trace_lobby_leave);
    CHECK_FALSE(g_trace_lobby_leave_fired);
    for (int i = 0; i < 8 && !g_trace_lobby_leave_fired; i++) {
        fn_tick(platform);
    }
    REQUIRE(g_trace_lobby_leave_fired);
    REQUIRE(g_trace_lobby_leave_result == EOS_EResult::EOS_Success);

    // A failed repeat Leave cannot create another terminal record.
    g_trace_lobby_leave_fired = false;
    g_trace_lobby_leave_result = EOS_EResult::EOS_UnexpectedError;
    fn_leave_lobby(lobby, &leave_lobby, nullptr, on_trace_lobby_leave);
    CHECK_FALSE(g_trace_lobby_leave_fired);
    for (int i = 0; i < 8 && !g_trace_lobby_leave_fired; i++) {
        fn_tick(platform);
    }
    REQUIRE(g_trace_lobby_leave_fired);
    CHECK(g_trace_lobby_leave_result == EOS_EResult::EOS_NotFound);

    // A diagnostic trace must retain calls that fail before dispatch too. Bad/stale handles are one
    // of the first things an in-game alpha probe needs to explain, not a reason for the probe itself
    // to go silent. The emulator already treats this as a safe no-op.
    fn_login(nullptr, &login, nullptr, on_login);

    EOS_Ecom_QueryOwnershipOptions ownership = {};
    ownership.ApiVersion = EOS_ECOM_QUERYOWNERSHIP_API_LATEST;
    fn_query_ownership(fn_get_ecom(platform), &ownership, nullptr, on_ecom_ownership);
    for (int i = 0; i < 8 && !g_ecom_fired; i++) {
        fn_tick(platform);
    }
    CHECK(g_ecom_fired);
    CHECK(g_ecom_result == EOS_EResult::EOS_NotImplemented);

    EOS_HPlayerDataStorage storage = fn_get_storage(platform);
    REQUIRE(storage != nullptr);
    EOS_PlayerDataStorage_DeleteCacheOptions delete_cache = {};
    delete_cache.ApiVersion = EOS_PLAYERDATASTORAGE_DELETECACHE_API_LATEST;
    CHECK(fn_delete_cache(storage, &delete_cache, nullptr, on_storage_delete) ==
          EOS_EResult::EOS_NotImplemented);
    EOS_PlayerDataStorage_ReadFileOptions read_file = {};
    read_file.ApiVersion = EOS_PLAYERDATASTORAGE_READFILE_API_LATEST;
    CHECK(fn_read_file(storage, &read_file, nullptr, on_storage_read) == nullptr);
    for (int i = 0; i < 8 && g_storage_callbacks < 2; i++) {
        fn_tick(platform);
    }
    CHECK(g_storage_callbacks == 2);

    EOS_Achievements_AddNotifyAchievementsUnlockedV2Options achievement_options = {};
    achievement_options.ApiVersion = EOS_ACHIEVEMENTS_ADDNOTIFYACHIEVEMENTSUNLOCKEDV2_API_LATEST;
    const EOS_NotificationId achievement_id = fn_add_achievement(
        fn_get_achievements(platform), &achievement_options, nullptr, on_achievement_unlocked);
    REQUIRE(achievement_id != EOS_INVALID_NOTIFICATIONID);
    fn_remove_achievement(fn_get_achievements(platform), achievement_id);

    EOS_Auth_DeletePersistentAuthOptions auth_delete = {};
    auth_delete.ApiVersion = EOS_AUTH_DELETEPERSISTENTAUTH_API_LATEST;
    fn_auth_delete(fn_get_auth(platform), &auth_delete, nullptr, on_auth_delete);
    for (int i = 0; i < 8 && !g_auth_delete_fired; i++) {
        fn_tick(platform);
    }
    CHECK(g_auth_delete_fired);

    fn_remove_status(connect, status_id);

    fn_release(platform);
    REQUIRE(fn_shutdown() == EOS_EResult::EOS_Success);
    lib.close();

    // runtime.json is present, well-formed, and identifies this run and this build.
    const std::string runtime = slurp(run + "/runtime.json");
    REQUIRE_FALSE(runtime.empty());
    CHECK(runtime[0] == '{');
    CHECK(runtime[runtime.size() - 1] == '}');
    CHECK(runtime.find("\"run_id\":\"run-probe\"") != std::string::npos);
    CHECK(runtime.find("\"schema_version\":1") != std::string::npos);
    CHECK(runtime.find("\"emulator_build\":\"" EOSR_EXPECTED_BUILD_ID "\"") != std::string::npos);
    CHECK(runtime.find("\"build_configuration\":\"" EOSR_EXPECTED_BUILD_CONFIG "\"") !=
          std::string::npos);
    CHECK(runtime.find("\"compiler\":\"" EOSR_EXPECTED_BUILD_COMPILER "\"") !=
          std::string::npos);
    CHECK(runtime.find("\"trace_level\":\"full\"") != std::string::npos);
    CHECK(runtime.find("\"version\":null") == std::string::npos);
    std::string expected_os;
    std::string expected_wine;
    REQUIRE(system_versions(expected_os, expected_wine));
    CHECK(runtime.find("\"version\":\"" + expected_os + "\"") != std::string::npos);
    if (!expected_wine.empty()) {
        CHECK(runtime.find("\"wine\":\"" + expected_wine + "\"") != std::string::npos);
    }

    // The trace is parseable JSONL, in run_start -> profile -> shutdown order, with a strictly
    // increasing sequence from zero.
    const std::string trace = slurp(run + "/trace.jsonl");
    REQUIRE_FALSE(trace.empty());
    const std::size_t at_start = trace.find("\"event\":\"run_start\"");
    const std::size_t at_profile = trace.find("\"event\":\"profile\"");
    const std::size_t at_shutdown = trace.find("\"event\":\"shutdown\"");
    CHECK(at_start != std::string::npos);
    CHECK(at_profile != std::string::npos);
    CHECK(at_shutdown != std::string::npos);
    CHECK(at_start < at_profile);
    CHECK(at_profile < at_shutdown);

    const std::vector<std::string> lines = split_lines(trace);
    REQUIRE(lines.size() >= 3);
    long expected = 0;
    for (std::size_t i = 0; i < lines.size(); i++) {
        CHECK(lines[i].size() >= 2);
        CHECK(lines[i][0] == '{');
        CHECK(lines[i][lines[i].size() - 1] == '}');
        CHECK(lines[i].find("\"kind\":") != std::string::npos);
        CHECK(parse_seq(lines[i]) == expected); // monotonic, contiguous, from zero
        expected++;
    }

    const char* bootstrap_functions[] = {
        "EOS_Initialize",
        "EOS_Platform_Create",
        "EOS_Platform_GetConnectInterface",
        "EOS_ProductUserId_ToString",
        "EOS_Shutdown"
    };
    for (std::size_t i = 0; i < sizeof(bootstrap_functions) / sizeof(bootstrap_functions[0]); i++) {
        CHECK(count_records(lines, "call", bootstrap_functions[i]) == 1);
        CHECK(count_records(lines, "return", bootstrap_functions[i]) == 1);
    }
    const std::string platform_create_return = find_line(
        lines, "\"kind\":\"return\",\"fn\":\"EOS_Platform_Create\"");
    CHECK(platform_create_return.find("\"value\":{\"type\":\"handle\",\"v\":\"handle#") !=
          std::string::npos);
    const std::string shutdown_return =
        find_line(lines, "\"kind\":\"return\",\"fn\":\"EOS_Shutdown\"");
    CHECK(shutdown_return.find("\"name\":\"EOS_Success\"") != std::string::npos);
    const std::string connect_status_return = find_line(
        lines, "\"kind\":\"return\",\"fn\":\"EOS_Connect_GetLoginStatus\"");
    CHECK(connect_status_return.find(
              "\"value\":{\"type\":\"enum\",\"v\":\"EOS_LS_LoggedIn\"}") !=
          std::string::npos);
    const std::string p2p_send_call = find_line(
        lines, "\"kind\":\"call\",\"fn\":\"EOS_P2P_SendPacket\"");
    const std::string p2p_send_return = find_line(
        lines, "\"kind\":\"return\",\"fn\":\"EOS_P2P_SendPacket\"");
    REQUIRE_FALSE(p2p_send_call.empty());
    REQUIRE_FALSE(p2p_send_return.empty());
    CHECK(p2p_send_call.find("\"local\":\"puid#") != std::string::npos);
    CHECK(p2p_send_call.find("\"target\":\"puid#") != std::string::npos);
    CHECK(p2p_send_call.find("\"socket\":\"socket#") != std::string::npos);
    CHECK(p2p_send_call.find("\"channel\":7") != std::string::npos);
    CHECK(p2p_send_call.find("\"reliability\":\"EOS_PR_ReliableOrdered\"") !=
          std::string::npos);
    CHECK(p2p_send_call.find("\"len\":19") != std::string::npos);
    CHECK(p2p_send_return.find("\"name\":\"EOS_NoConnection\"") != std::string::npos);
    const std::string join_game_return = find_line(
        lines,
        "\"kind\":\"return\",\"fn\":\"EOS_Presence_AddNotifyJoinGameAccepted\"");
    const std::string join_game_register = find_line(
        lines, "\"event\":\"JoinGameAccepted\",\"action\":\"register\"");
    const std::string join_game_remove = find_line(
        lines, "\"event\":\"JoinGameAccepted\",\"action\":\"remove\"");
    REQUIRE_FALSE(join_game_return.empty());
    REQUIRE_FALSE(join_game_register.empty());
    REQUIRE_FALSE(join_game_remove.empty());
    CHECK(field_of(join_game_return, "v") == field_of(join_game_register, "id"));
    CHECK(field_of(join_game_register, "id") == field_of(join_game_remove, "id"));

    const std::string session_search_return = find_line(
        lines, "\"kind\":\"return\",\"fn\":\"EOS_Sessions_CreateSessionSearch\"");
    REQUIRE_FALSE(session_search_return.empty());
    CHECK(session_search_return.find("\"name\":\"EOS_Success\"") != std::string::npos);
    CHECK(session_search_return.find("\"out\":{\"handle\":\"handle#") !=
          std::string::npos);
    const std::string join_session_return = find_line(
        lines,
        "\"kind\":\"return\",\"fn\":\"EOS_Sessions_AddNotifyJoinSessionAccepted\"");
    const std::string join_session_register = find_line(
        lines, "\"event\":\"JoinSessionAccepted\",\"action\":\"register\"");
    const std::string join_session_remove = find_line(
        lines, "\"event\":\"JoinSessionAccepted\",\"action\":\"remove\"");
    REQUIRE_FALSE(join_session_return.empty());
    REQUIRE_FALSE(join_session_register.empty());
    REQUIRE_FALSE(join_session_remove.empty());
    CHECK(field_of(join_session_return, "v") == field_of(join_session_register, "id"));
    CHECK(field_of(join_session_register, "id") == field_of(join_session_remove, "id"));

    const std::string lobby_search_return = find_line(
        lines, "\"kind\":\"return\",\"fn\":\"EOS_Lobby_CreateLobbySearch\"");
    REQUIRE_FALSE(lobby_search_return.empty());
    CHECK(lobby_search_return.find("\"name\":\"EOS_Success\"") != std::string::npos);
    CHECK(lobby_search_return.find("\"out\":{\"handle\":\"handle#") !=
          std::string::npos);
    const std::string join_lobby_return = find_line(
        lines, "\"kind\":\"return\",\"fn\":\"EOS_Lobby_AddNotifyJoinLobbyAccepted\"");
    const std::string join_lobby_register = find_line(
        lines, "\"event\":\"JoinLobbyAccepted\",\"action\":\"register\"");
    const std::string join_lobby_remove = find_line(
        lines, "\"event\":\"JoinLobbyAccepted\",\"action\":\"remove\"");
    REQUIRE_FALSE(join_lobby_return.empty());
    REQUIRE_FALSE(join_lobby_register.empty());
    REQUIRE_FALSE(join_lobby_remove.empty());
    CHECK(field_of(join_lobby_return, "v") == field_of(join_lobby_register, "id"));
    CHECK(field_of(join_lobby_register, "id") == field_of(join_lobby_remove, "id"));

    CHECK(count_records(lines, "call", "EOS_Lobby_LeaveLobby") == 2);
    CHECK(count_records(lines, "return", "EOS_Lobby_LeaveLobby") == 2);
    CHECK(count_records(lines, "callback", "EOS_Lobby_LeaveLobby") == 2);
    CHECK(count_events(lines, "net", "lobby_terminal") == 1);
    const std::string leave_call = find_line(
        lines, "\"kind\":\"call\",\"fn\":\"EOS_Lobby_LeaveLobby\"");
    const std::string terminal = find_line(
        lines, "\"kind\":\"net\",\"event\":\"lobby_terminal\"");
    const std::string leave_return = find_line(
        lines, "\"kind\":\"return\",\"fn\":\"EOS_Lobby_LeaveLobby\"");
    const std::string leave_callback = find_line(
        lines, "\"kind\":\"callback\",\"fn\":\"EOS_Lobby_LeaveLobby\"");
    REQUIRE_FALSE(leave_call.empty());
    REQUIRE_FALSE(terminal.empty());
    REQUIRE_FALSE(leave_return.empty());
    REQUIRE_FALSE(leave_callback.empty());
    const std::string leave_corr = field_of(leave_call, "corr");
    REQUIRE_FALSE(leave_corr.empty());
    CHECK(field_of(terminal, "corr") == leave_corr);
    CHECK(field_of(leave_return, "corr") == leave_corr);
    CHECK(field_of(leave_callback, "corr") == leave_corr);
    CHECK(field_of(terminal, "reason") == "sole_owner_leave");
    CHECK(field_of(terminal, "lobby").find("lobby#") == 0);
    CHECK(leave_callback.find("\"name\":\"EOS_Success\"") != std::string::npos);
    CHECK(parse_seq(leave_call) < parse_seq(terminal));
    CHECK(parse_seq(terminal) < parse_seq(leave_return));
    CHECK(parse_seq(leave_return) < parse_seq(leave_callback));

    // The asynchronous login: its call, its synchronous return, and the callback that completed it a
    // tick later all carry one correlation id, so a reader can stitch the operation back together.
    const std::string call =
        find_line(lines, "\"kind\":\"call\",\"fn\":\"EOS_Connect_Login\"");
    const std::string ret =
        find_line(lines, "\"kind\":\"return\",\"fn\":\"EOS_Connect_Login\"");
    const std::string callback =
        find_line(lines, "\"kind\":\"callback\",\"fn\":\"EOS_Connect_Login\"");
    REQUIRE_FALSE(call.empty());
    REQUIRE_FALSE(ret.empty());
    REQUIRE_FALSE(callback.empty());

    const std::string corr = field_of(call, "corr");
    CHECK_FALSE(corr.empty());
    CHECK(field_of(ret, "corr") == corr);
    CHECK(field_of(callback, "corr") == corr);
    CHECK(field_of(call, "fn") == "EOS_Connect_Login");
    CHECK(field_of(callback, "fn") == "EOS_Connect_Login");

    // Both the valid call and the call rejected for its null handle are visible. Only the valid one
    // has a completion callback, because the rejected call never reached the interface.
    CHECK(count_records(lines, "call", "EOS_Connect_Login") == 2);
    CHECK(count_records(lines, "return", "EOS_Connect_Login") == 2);
    CHECK(count_records(lines, "callback", "EOS_Connect_Login") == 1);

    const std::string ecom_call =
        find_line(lines, "\"fn\":\"EOS_Ecom_QueryOwnership\"");
    REQUIRE_FALSE(ecom_call.empty());
    CHECK(ecom_call.find("\"api\":" +
                         std::to_string(EOS_ECOM_QUERYOWNERSHIP_API_LATEST)) !=
          std::string::npos);
    const std::string ecom_corr = field_of(ecom_call, "corr");
    REQUIRE_FALSE(ecom_corr.empty());
    const std::string ecom_return = find_line(
        lines, "\"kind\":\"return\",\"fn\":\"EOS_Ecom_QueryOwnership\"");
    const std::string ecom_callback = find_line(
        lines, "\"kind\":\"callback\",\"fn\":\"EOS_Ecom_QueryOwnership\"");
    REQUIRE_FALSE(ecom_return.empty());
    REQUIRE_FALSE(ecom_callback.empty());
    CHECK(field_of(ecom_return, "corr") == ecom_corr);
    CHECK(field_of(ecom_callback, "corr") == ecom_corr);
    CHECK(ecom_callback.find("\"name\":\"EOS_NotImplemented\"") != std::string::npos);

    const std::string auth_delete_call = find_line(
        lines, "\"kind\":\"call\",\"fn\":\"EOS_Auth_DeletePersistentAuth\"");
    const std::string auth_delete_return = find_line(
        lines, "\"kind\":\"return\",\"fn\":\"EOS_Auth_DeletePersistentAuth\"");
    const std::string auth_delete_callback = find_line(
        lines, "\"kind\":\"callback\",\"fn\":\"EOS_Auth_DeletePersistentAuth\"");
    REQUIRE_FALSE(auth_delete_call.empty());
    REQUIRE_FALSE(auth_delete_return.empty());
    REQUIRE_FALSE(auth_delete_callback.empty());
    const std::string auth_delete_corr = field_of(auth_delete_call, "corr");
    CHECK(field_of(auth_delete_return, "corr") == auth_delete_corr);
    CHECK(field_of(auth_delete_callback, "corr") == auth_delete_corr);

    const std::string storage_delete_call = find_line(
        lines, "\"kind\":\"call\",\"fn\":\"EOS_PlayerDataStorage_DeleteCache\"");
    const std::string storage_delete_return = find_line(
        lines, "\"kind\":\"return\",\"fn\":\"EOS_PlayerDataStorage_DeleteCache\"");
    const std::string storage_delete_callback = find_line(
        lines, "\"kind\":\"callback\",\"fn\":\"EOS_PlayerDataStorage_DeleteCache\"");
    REQUIRE_FALSE(storage_delete_call.empty());
    REQUIRE_FALSE(storage_delete_return.empty());
    REQUIRE_FALSE(storage_delete_callback.empty());
    const std::string storage_delete_corr = field_of(storage_delete_call, "corr");
    CHECK(field_of(storage_delete_return, "corr") == storage_delete_corr);
    CHECK(field_of(storage_delete_callback, "corr") == storage_delete_corr);
    CHECK(storage_delete_return.find("\"name\":\"EOS_NotImplemented\"") !=
          std::string::npos);

    const std::string storage_read_call = find_line(
        lines, "\"kind\":\"call\",\"fn\":\"EOS_PlayerDataStorage_ReadFile\"");
    const std::string storage_read_return = find_line(
        lines, "\"kind\":\"return\",\"fn\":\"EOS_PlayerDataStorage_ReadFile\"");
    const std::string storage_read_callback = find_line(
        lines, "\"kind\":\"callback\",\"fn\":\"EOS_PlayerDataStorage_ReadFile\"");
    REQUIRE_FALSE(storage_read_call.empty());
    REQUIRE_FALSE(storage_read_return.empty());
    REQUIRE_FALSE(storage_read_callback.empty());
    const std::string storage_read_corr = field_of(storage_read_call, "corr");
    CHECK(field_of(storage_read_return, "corr") == storage_read_corr);
    CHECK(field_of(storage_read_callback, "corr") == storage_read_corr);
    CHECK(storage_read_return.find("\"value\":{\"type\":\"handle\",\"v\":null}") !=
          std::string::npos);

    const std::string achievement_return = find_line(
        lines,
        "\"kind\":\"return\",\"fn\":\"EOS_Achievements_AddNotifyAchievementsUnlockedV2\"");
    const std::string achievement_register =
        find_line(lines, "\"event\":\"AchievementsUnlockedV2\",\"action\":\"register\"");
    const std::string achievement_remove =
        find_line(lines, "\"event\":\"AchievementsUnlockedV2\",\"action\":\"remove\"");
    REQUIRE_FALSE(achievement_return.empty());
    REQUIRE_FALSE(achievement_register.empty());
    REQUIRE_FALSE(achievement_remove.empty());
    CHECK(field_of(achievement_return, "v") == field_of(achievement_register, "id"));
    CHECK(field_of(achievement_register, "id") == field_of(achievement_remove, "id"));

    const std::string registered = find_line(
        lines, "\"event\":\"ConnectLoginStatusChanged\",\"action\":\"register\"");
    const std::string fired = find_line(
        lines, "\"event\":\"ConnectLoginStatusChanged\",\"action\":\"fire\"");
    const std::string removed = find_line(
        lines, "\"event\":\"ConnectLoginStatusChanged\",\"action\":\"remove\"");
    REQUIRE_FALSE(registered.empty());
    REQUIRE_FALSE(fired.empty());
    REQUIRE_FALSE(removed.empty());
    CHECK(field_of(registered, "event") == "ConnectLoginStatusChanged");
    CHECK(field_of(fired, "event") == "ConnectLoginStatusChanged");
    CHECK(field_of(removed, "event") == "ConnectLoginStatusChanged");
    CHECK(field_of(registered, "id") == field_of(fired, "id"));
    CHECK(field_of(fired, "id") == field_of(removed, "id"));
    CHECK(parse_seq(registered) < parse_seq(fired));
    CHECK(parse_seq(fired) < parse_seq(removed));
    const std::string status_notify_return = find_line(
        lines,
        "\"kind\":\"return\",\"fn\":\"EOS_Connect_AddNotifyLoginStatusChanged\"");
    REQUIRE_FALSE(status_notify_return.empty());
    CHECK(field_of(status_notify_return, "v") == field_of(registered, "id"));

    // The kind of credential is recorded; the token is not. The local user is a label, not an id.
    CHECK(call.find("\"cred_type\":\"EOS_ECT_DEVICEID_ACCESS_TOKEN\"") != std::string::npos);
    CHECK(callback.find("\"name\":\"EOS_Success\"") != std::string::npos);
    CHECK(callback.find("\"puid\":\"puid#") != std::string::npos);
    CHECK(trace.find("\"unused\"") == std::string::npos); // the credential token never appears
    CHECK(trace.find(packet_payload) == std::string::npos); // packet bytes never appear
    CHECK(trace.find(raw_user) == std::string::npos); // nor does the real id returned by the ABI
    CHECK(trace.find(raw_terminal_lobby) == std::string::npos);
}

// Attribute values and ids belong to the players: a traced run keeps its two files and no other copy.
TEST_CASE("attribute calls and refused ids leave no extra file in the run directory") {
    REQUIRE_FALSE(g_library_path.empty());

    const std::string base = EOSR_PROBE_DIR;
    const std::string data = base + "/data-lookups";
    const std::string run = base + "/run-lookups";
    REQUIRE(make_directories(data));
    REQUIRE(make_directories(run));
    const char* stray_files[] = {"/attr_debug.log", "/fromstring_null.log"};
    remove_file(run + "/trace.jsonl");
    remove_file(run + "/runtime.json");
    for (std::size_t i = 0; i < sizeof(stray_files) / sizeof(stray_files[0]); i++) {
        remove_file(run + stray_files[i]);
    }

    set_env("EOSR_DATA_DIR", data.c_str());
    set_env("EOSR_RUN_DIR", run.c_str());
    set_env("EOSR_TRACE", "full");
    set_env("EOSR_INSTANCE_LABEL", "lookups");

    dynamic_library lib;
    REQUIRE(lib.open(g_library_path.c_str()));
    RESOLVE(fn_initialize, EOS_Initialize);
    RESOLVE(fn_shutdown, EOS_Shutdown);
    RESOLVE(fn_create, EOS_Platform_Create);
    RESOLVE(fn_release, EOS_Platform_Release);
    RESOLVE(fn_from_string, EOS_ProductUserId_FromString);
    RESOLVE(fn_copy_attribute, EOS_LobbyDetails_CopyAttributeByKey);
    RESOLVE(fn_copy_member_attribute, EOS_LobbyDetails_CopyMemberAttributeByKey);
    RESOLVE(fn_add_attribute, EOS_LobbyModification_AddAttribute);
    RESOLVE(fn_add_member_attribute, EOS_LobbyModification_AddMemberAttribute);

    EOS_InitializeOptions iopts = {};
    iopts.ApiVersion = EOS_INITIALIZE_API_LATEST;
    iopts.ProductName = "TraceProbe";
    iopts.ProductVersion = "1.0.0";
    REQUIRE(fn_initialize(&iopts) == EOS_EResult::EOS_Success);

    EOS_Platform_Options popts = {};
    popts.ApiVersion = EOS_PLATFORM_OPTIONS_API_LATEST;
    popts.ProductId = "prod-abc";
    popts.SandboxId = "sandbox-1";
    popts.DeploymentId = "deploy-2";
    popts.ClientCredentials.ClientId = "client";
    popts.ClientCredentials.ClientSecret = "secret";
    EOS_HPlatform platform = fn_create(&popts);
    REQUIRE((platform != nullptr));

    CHECK((fn_from_string(nullptr) != nullptr));
    CHECK((fn_from_string(std::string(129, 'x').c_str()) == nullptr));

    EOS_Lobby_AttributeData attribute = {};
    attribute.ApiVersion = EOS_LOBBY_ATTRIBUTEDATA_API_LATEST;
    attribute.Key = "map";
    attribute.Value.AsUtf8 = "private-value";
    attribute.ValueType = EOS_ELobbyAttributeType::EOS_AT_STRING;

    EOS_LobbyModification_AddAttributeOptions add = {};
    add.ApiVersion = EOS_LOBBYMODIFICATION_ADDATTRIBUTE_API_LATEST;
    add.Attribute = &attribute;
    CHECK(fn_add_attribute(nullptr, &add) != EOS_EResult::EOS_Success);
    EOS_LobbyModification_AddMemberAttributeOptions add_member = {};
    add_member.ApiVersion = EOS_LOBBYMODIFICATION_ADDMEMBERATTRIBUTE_API_LATEST;
    add_member.Attribute = &attribute;
    CHECK(fn_add_member_attribute(nullptr, &add_member) != EOS_EResult::EOS_Success);

    EOS_Lobby_Attribute* copied = nullptr;
    EOS_LobbyDetails_CopyAttributeByKeyOptions copy = {};
    copy.ApiVersion = EOS_LOBBYDETAILS_COPYATTRIBUTEBYKEY_API_LATEST;
    copy.AttrKey = "map";
    CHECK(fn_copy_attribute(nullptr, &copy, &copied) != EOS_EResult::EOS_Success);
    EOS_LobbyDetails_CopyMemberAttributeByKeyOptions copy_member = {};
    copy_member.ApiVersion = EOS_LOBBYDETAILS_COPYMEMBERATTRIBUTEBYKEY_API_LATEST;
    copy_member.AttrKey = "map";
    CHECK(fn_copy_member_attribute(nullptr, &copy_member, &copied) != EOS_EResult::EOS_Success);

    fn_release(platform);
    REQUIRE(fn_shutdown() == EOS_EResult::EOS_Success);
    lib.close();

    CHECK_FALSE(slurp(run + "/trace.jsonl").empty());
    for (std::size_t i = 0; i < sizeof(stray_files) / sizeof(stray_files[0]); i++) {
        CAPTURE(stray_files[i]);
        CHECK(slurp(run + stray_files[i]).empty());
    }
}
