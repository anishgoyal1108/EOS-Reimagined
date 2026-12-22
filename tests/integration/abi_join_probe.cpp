// Two SDK instances mesh over loopback discovery. One hosts a lobby; the other registers
// EOS_Lobby_AddNotifyJoinLobbyAccepted. This same process then acts as the external companion: it
// connects to the joiner's loopback control port, handshakes, lists candidates, finds the host, and
// sends "join". The joiner's callback fires on its next tick; from inside that callback the test
// resolves the lobby handle with EOS_Lobby_CopyLobbyDetailsHandleByUiEventId, joins, and finally
// acknowledges the event -- proving the whole callback -> copy -> join -> ack sequence through the
// real C ABI, with no game-specific shortcut. See wiki/developers/internals/companion-client.qmd.
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#include "eos_auth.h"
#include "eos_connect.h"
#include "eos_friends.h"
#include "eos_init.h"
#include "eos_lobby.h"
#include "eos_presence.h"
#include "eos_sdk.h"
#include "eos_sessions.h"
#include "eos_ui.h"

#include "common/byte_buffer.h"
#include "control/control_protocol.h"
#include "platform/dynlib.h"
#include "platform/socket.h"

namespace {

struct sdk_api {
    decltype(&EOS_Initialize) initialize;
    decltype(&EOS_Shutdown) shutdown;
    decltype(&EOS_Platform_Create) platform_create;
    decltype(&EOS_Platform_Release) platform_release;
    decltype(&EOS_Platform_Tick) platform_tick;
    decltype(&EOS_Platform_GetAuthInterface) get_auth;
    decltype(&EOS_Platform_GetConnectInterface) get_connect;
    decltype(&EOS_Platform_GetFriendsInterface) get_friends;
    decltype(&EOS_Platform_GetLobbyInterface) get_lobby;
    decltype(&EOS_Platform_GetUIInterface) get_ui;
    decltype(&EOS_Auth_Login) auth_login;
    decltype(&EOS_Connect_Login) connect_login;
    decltype(&EOS_Friends_GetFriendsCount) friends_count;
    decltype(&EOS_ProductUserId_FromString) puid_from_string;
    decltype(&EOS_ProductUserId_ToString) puid_to_string;
    decltype(&EOS_Lobby_CreateLobby) create_lobby;
    decltype(&EOS_Lobby_UpdateLobbyModification) update_lobby_modification;
    decltype(&EOS_LobbyModification_SetPermissionLevel) set_permission_level;
    decltype(&EOS_Lobby_UpdateLobby) update_lobby;
    decltype(&EOS_LobbyModification_Release) release_modification;
    decltype(&EOS_Lobby_AddNotifyJoinLobbyAccepted) add_notify_join_accepted;
    decltype(&EOS_Lobby_RemoveNotifyJoinLobbyAccepted) remove_notify_join_accepted;
    decltype(&EOS_Lobby_CopyLobbyDetailsHandleByUiEventId) copy_details_by_ui_event;
    decltype(&EOS_Lobby_JoinLobby) join_lobby;
    decltype(&EOS_LobbyDetails_Release) release_details;
    decltype(&EOS_UI_AcknowledgeEventId) acknowledge_event_id;
    decltype(&EOS_Platform_GetSessionsInterface) get_sessions;
    decltype(&EOS_Sessions_CreateSessionModification) create_session_modification;
    decltype(&EOS_SessionModification_SetPermissionLevel) set_session_permission;
    decltype(&EOS_SessionModification_Release) release_session_modification;
    decltype(&EOS_Sessions_UpdateSession) update_session;
    decltype(&EOS_Sessions_AddNotifyJoinSessionAccepted) add_notify_session_accepted;
    decltype(&EOS_Sessions_RemoveNotifyJoinSessionAccepted) remove_notify_session_accepted;
    decltype(&EOS_Sessions_CopySessionHandleByUiEventId) copy_session_by_ui_event;
    decltype(&EOS_Sessions_JoinSession) join_session;
    decltype(&EOS_SessionDetails_Release) release_session_details;
    decltype(&EOS_Platform_GetPresenceInterface) get_presence;
    decltype(&EOS_Presence_CreatePresenceModification) create_presence_modification;
    decltype(&EOS_PresenceModification_SetJoinInfo) set_join_info;
    decltype(&EOS_PresenceModification_Release) release_presence_modification;
    decltype(&EOS_Presence_SetPresence) set_presence;
    decltype(&EOS_Presence_AddNotifyJoinGameAccepted) add_notify_game_accepted;
    decltype(&EOS_Presence_RemoveNotifyJoinGameAccepted) remove_notify_game_accepted;
};

#define LOAD_API(field, name) \
    api.field = reinterpret_cast<decltype(api.field)>(library.symbol(#name)); \
    if (api.field == 0) { return false; }

bool load_api(eosr::platform::dynamic_library& library, sdk_api& api) {
    LOAD_API(initialize, EOS_Initialize)
    LOAD_API(shutdown, EOS_Shutdown)
    LOAD_API(platform_create, EOS_Platform_Create)
    LOAD_API(platform_release, EOS_Platform_Release)
    LOAD_API(platform_tick, EOS_Platform_Tick)
    LOAD_API(get_auth, EOS_Platform_GetAuthInterface)
    LOAD_API(get_connect, EOS_Platform_GetConnectInterface)
    LOAD_API(get_friends, EOS_Platform_GetFriendsInterface)
    LOAD_API(get_lobby, EOS_Platform_GetLobbyInterface)
    LOAD_API(get_ui, EOS_Platform_GetUIInterface)
    LOAD_API(auth_login, EOS_Auth_Login)
    LOAD_API(connect_login, EOS_Connect_Login)
    LOAD_API(friends_count, EOS_Friends_GetFriendsCount)
    LOAD_API(puid_from_string, EOS_ProductUserId_FromString)
    LOAD_API(puid_to_string, EOS_ProductUserId_ToString)
    LOAD_API(create_lobby, EOS_Lobby_CreateLobby)
    LOAD_API(update_lobby_modification, EOS_Lobby_UpdateLobbyModification)
    LOAD_API(set_permission_level, EOS_LobbyModification_SetPermissionLevel)
    LOAD_API(update_lobby, EOS_Lobby_UpdateLobby)
    LOAD_API(release_modification, EOS_LobbyModification_Release)
    LOAD_API(add_notify_join_accepted, EOS_Lobby_AddNotifyJoinLobbyAccepted)
    LOAD_API(remove_notify_join_accepted, EOS_Lobby_RemoveNotifyJoinLobbyAccepted)
    LOAD_API(copy_details_by_ui_event, EOS_Lobby_CopyLobbyDetailsHandleByUiEventId)
    LOAD_API(join_lobby, EOS_Lobby_JoinLobby)
    LOAD_API(release_details, EOS_LobbyDetails_Release)
    LOAD_API(acknowledge_event_id, EOS_UI_AcknowledgeEventId)
    LOAD_API(get_sessions, EOS_Platform_GetSessionsInterface)
    LOAD_API(create_session_modification, EOS_Sessions_CreateSessionModification)
    LOAD_API(set_session_permission, EOS_SessionModification_SetPermissionLevel)
    LOAD_API(release_session_modification, EOS_SessionModification_Release)
    LOAD_API(update_session, EOS_Sessions_UpdateSession)
    LOAD_API(add_notify_session_accepted, EOS_Sessions_AddNotifyJoinSessionAccepted)
    LOAD_API(remove_notify_session_accepted, EOS_Sessions_RemoveNotifyJoinSessionAccepted)
    LOAD_API(copy_session_by_ui_event, EOS_Sessions_CopySessionHandleByUiEventId)
    LOAD_API(join_session, EOS_Sessions_JoinSession)
    LOAD_API(release_session_details, EOS_SessionDetails_Release)
    LOAD_API(get_presence, EOS_Platform_GetPresenceInterface)
    LOAD_API(create_presence_modification, EOS_Presence_CreatePresenceModification)
    LOAD_API(set_join_info, EOS_PresenceModification_SetJoinInfo)
    LOAD_API(release_presence_modification, EOS_PresenceModification_Release)
    LOAD_API(set_presence, EOS_Presence_SetPresence)
    LOAD_API(add_notify_game_accepted, EOS_Presence_AddNotifyJoinGameAccepted)
    LOAD_API(remove_notify_game_accepted, EOS_Presence_RemoveNotifyJoinGameAccepted)
    return true;
}

#undef LOAD_API

bool g_auth_done = false;
bool g_connect_done = false;
bool g_create_done = false;
bool g_update_done = false;
EOS_EResult g_auth_result = EOS_EResult::EOS_UnexpectedError;
EOS_EResult g_connect_result = EOS_EResult::EOS_UnexpectedError;
EOS_EResult g_create_result = EOS_EResult::EOS_UnexpectedError;
EOS_EResult g_update_result = EOS_EResult::EOS_UnexpectedError;
EOS_EpicAccountId g_local_epic = 0;
EOS_ProductUserId g_local_product = 0;
std::string g_created_lobby_id;

// The join-accepted path, driven from inside the notification callback per the spec test matrix.
const sdk_api* g_api = 0;
EOS_HLobby g_lobby = 0;
EOS_HSessions g_sessions = 0;
EOS_HPresence g_presence = 0;
EOS_EpicAccountId g_join_local_epic = 0;
EOS_EpicAccountId g_join_target_epic = 0;
EOS_HSessionDetails g_copy_session = 0;
bool g_join_accepted = false;
EOS_ProductUserId g_join_local = 0;
EOS_UI_EventId g_join_event = 0;
EOS_EResult g_copy_result = EOS_EResult::EOS_UnexpectedError;
EOS_HLobbyDetails g_copy_details = 0;
bool g_join_done = false;
EOS_EResult g_join_result = EOS_EResult::EOS_UnexpectedError;

void EOS_CALL on_auth_login(const EOS_Auth_LoginCallbackInfo* info) {
    g_auth_done = true;
    g_auth_result = info->ResultCode;
    g_local_epic = info->LocalUserId;
}

void EOS_CALL on_connect_login(const EOS_Connect_LoginCallbackInfo* info) {
    g_connect_done = true;
    g_connect_result = info->ResultCode;
    g_local_product = info->LocalUserId;
}

void EOS_CALL on_create_lobby(const EOS_Lobby_CreateLobbyCallbackInfo* info) {
    g_create_done = true;
    g_create_result = info->ResultCode;
    if (info->LobbyId != 0) {
        g_created_lobby_id = info->LobbyId;
    }
}

void EOS_CALL on_update_lobby(const EOS_Lobby_UpdateLobbyCallbackInfo* info) {
    g_update_done = true;
    g_update_result = info->ResultCode;
}

void EOS_CALL on_join_lobby(const EOS_Lobby_JoinLobbyCallbackInfo* info) {
    g_join_done = true;
    g_join_result = info->ResultCode;
}

// Fires on the joiner's own tick, exactly like any other EOS callback. Per the test matrix, resolve
// the details handle and start the join from inside the callback.
void EOS_CALL on_join_lobby_accepted(const EOS_Lobby_JoinLobbyAcceptedCallbackInfo* info) {
    g_join_accepted = true;
    g_join_local = info->LocalUserId;
    g_join_event = info->UiEventId;
    if (g_api == 0) {
        return;
    }
    EOS_Lobby_CopyLobbyDetailsHandleByUiEventIdOptions copy = {};
    copy.ApiVersion = EOS_LOBBY_COPYLOBBYDETAILSHANDLEBYUIEVENTID_API_LATEST;
    copy.UiEventId = info->UiEventId;
    EOS_HLobbyDetails details = 0;
    g_copy_result = g_api->copy_details_by_ui_event(g_lobby, &copy, &details);
    g_copy_details = details;
    if (g_copy_result == EOS_EResult::EOS_Success && details != 0) {
        EOS_Lobby_JoinLobbyOptions join = {};
        join.ApiVersion = EOS_LOBBY_JOINLOBBY_API_LATEST;
        join.LobbyDetailsHandle = details;
        join.LocalUserId = g_local_product;
        g_api->join_lobby(g_lobby, &join, 0, on_join_lobby);
    }
}

void EOS_CALL on_update_session(const EOS_Sessions_UpdateSessionCallbackInfo* info) {
    g_create_done = true;
    g_create_result = info->ResultCode;
}

void EOS_CALL on_join_session(const EOS_Sessions_JoinSessionCallbackInfo* info) {
    g_join_done = true;
    g_join_result = info->ResultCode;
}

void EOS_CALL on_join_session_accepted(const EOS_Sessions_JoinSessionAcceptedCallbackInfo* info) {
    g_join_accepted = true;
    g_join_local = info->LocalUserId;
    g_join_event = info->UiEventId;
    EOS_Sessions_CopySessionHandleByUiEventIdOptions copy = {};
    copy.ApiVersion = EOS_SESSIONS_COPYSESSIONHANDLEBYUIEVENTID_API_LATEST;
    copy.UiEventId = info->UiEventId;
    g_copy_result = g_api->copy_session_by_ui_event(g_sessions, &copy, &g_copy_session);
    if (g_copy_result == EOS_EResult::EOS_Success && g_copy_session != 0) {
        EOS_Sessions_JoinSessionOptions join = {};
        join.ApiVersion = EOS_SESSIONS_JOINSESSION_API_LATEST;
        join.SessionName = "joined";
        join.SessionHandle = g_copy_session;
        join.LocalUserId = g_local_product;
        g_api->join_session(g_sessions, &join, 0, on_join_session);
    }
}

const char* const hosted_join_info = "probe://join?room=4";

void EOS_CALL on_set_presence(const EOS_Presence_SetPresenceCallbackInfo* info) {
    g_create_done = true;
    g_create_result = info->ResultCode;
}

// The string is all this route gives, so holding the right one completes the join.
void EOS_CALL on_join_game_accepted(const EOS_Presence_JoinGameAcceptedCallbackInfo* info) {
    g_join_accepted = true;
    g_join_event = info->UiEventId;
    g_join_local_epic = info->LocalUserId;
    g_join_target_epic = info->TargetUserId;
    g_join_done = true;
    g_join_result = info->JoinInfo != 0 && std::strcmp(info->JoinInfo, hosted_join_info) == 0
                        ? EOS_EResult::EOS_Success
                        : EOS_EResult::EOS_UnexpectedError;
}

bool host_join_info(const sdk_api& api) {
    EOS_Presence_CreatePresenceModificationOptions create = {};
    create.ApiVersion = EOS_PRESENCE_CREATEPRESENCEMODIFICATION_API_LATEST;
    create.LocalUserId = g_local_epic;
    EOS_HPresenceModification change = 0;
    if (api.create_presence_modification(g_presence, &create, &change) !=
        EOS_EResult::EOS_Success) {
        return false;
    }
    EOS_PresenceModification_SetJoinInfoOptions join = {};
    join.ApiVersion = EOS_PRESENCEMODIFICATION_SETJOININFO_API_LATEST;
    join.JoinInfo = hosted_join_info;
    const bool set = api.set_join_info(change, &join) == EOS_EResult::EOS_Success;
    EOS_Presence_SetPresenceOptions update = {};
    update.ApiVersion = EOS_PRESENCE_SETPRESENCE_API_LATEST;
    update.LocalUserId = g_local_epic;
    update.PresenceModificationHandle = change;
    api.set_presence(g_presence, &update, 0, on_set_presence);
    api.release_presence_modification(change);
    return set;
}

bool host_session(const sdk_api& api) {
    EOS_Sessions_CreateSessionModificationOptions create = {};
    create.ApiVersion = EOS_SESSIONS_CREATESESSIONMODIFICATION_API_LATEST;
    create.SessionName = "hosted";
    create.BucketId = "eosr-join";
    create.MaxPlayers = 4;
    create.LocalUserId = g_local_product;
    EOS_HSessionModification change = 0;
    if (api.create_session_modification(g_sessions, &create, &change) != EOS_EResult::EOS_Success) {
        return false;
    }
    EOS_SessionModification_SetPermissionLevelOptions permission = {};
    permission.ApiVersion = EOS_SESSIONMODIFICATION_SETPERMISSIONLEVEL_API_LATEST;
    permission.PermissionLevel = EOS_EOnlineSessionPermissionLevel::EOS_OSPF_JoinViaPresence;
    const bool set = api.set_session_permission(change, &permission) == EOS_EResult::EOS_Success;
    EOS_Sessions_UpdateSessionOptions update = {};
    update.ApiVersion = EOS_SESSIONS_UPDATESESSION_API_LATEST;
    update.SessionModificationHandle = change;
    api.update_session(g_sessions, &update, 0, on_update_session);
    api.release_session_modification(change);
    return set;
}

void set_env(const char* name, const std::string& value) {
#if defined(_WIN32)
    _putenv_s(name, value.c_str());
#else
    setenv(name, value.c_str(), 1);
#endif
}

bool write_text(const std::string& path, const std::string& value) {
    std::ofstream file(path.c_str(), std::ios::binary | std::ios::trunc);
    file.write(value.data(), static_cast<std::streamsize>(value.size()));
    return file.good();
}

bool read_text(const std::string& path, std::string& value) {
    std::ifstream file(path.c_str(), std::ios::binary);
    if (!file) {
        return false;
    }
    value.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    return !value.empty();
}

bool wait_for_file(const sdk_api& api, EOS_HPlatform platform, const std::string& path,
                   std::string& value, int ticks = 1500) {
    for (int i = 0; i < ticks; i++) {
        api.platform_tick(platform);
        if (read_text(path, value)) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

template <class predicate_type>
bool pump_until(const sdk_api& api, EOS_HPlatform platform, predicate_type predicate,
                int ticks = 1500) {
    for (int i = 0; i < ticks; i++) {
        api.platform_tick(platform);
        if (predicate()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

bool product_id_string(const sdk_api& api, EOS_ProductUserId id, std::string& value) {
    char buffer[128] = {};
    int32_t length = static_cast<int32_t>(sizeof(buffer));
    if (api.puid_to_string(id, buffer, &length) != EOS_EResult::EOS_Success) {
        return false;
    }
    value = buffer;
    return !value.empty();
}

int fail(const std::string& result_path, const std::string& reason) {
    write_text(result_path, "error:" + reason);
    return 1;
}

// ---- companion side: a tick-driven client of the loopback control channel -------------------
//
// The SDK services its listener only from EOS_Platform_Tick, and that tick runs on this same thread,
// so the client must never block: it drives the platform between socket operations.

struct ctrl_conn {
    eosr::platform::socket sock;
    std::vector<uint8_t> inbuf;
    bool connected;
    ctrl_conn() : connected(false) {}
};

bool ctrl_start_connect(ctrl_conn& c, uint16_t port) {
    if (!c.sock.open_tcp() || !c.sock.set_nonblocking(true)) {
        return false;
    }
    const eosr::platform::endpoint addr(eosr::platform::ip_loopback, port);
    if (!c.sock.connect(addr)) {
        const eosr::platform::sock_error error = c.sock.last_error();
        if (error != eosr::platform::sock_error::none &&
            error != eosr::platform::sock_error::in_progress &&
            error != eosr::platform::sock_error::is_connected) {
            return false;
        }
    }
    return true;
}

bool ctrl_finish_connect(const sdk_api& api, EOS_HPlatform platform, ctrl_conn& c, uint16_t port,
                         int ticks = 200) {
    const eosr::platform::endpoint addr(eosr::platform::ip_loopback, port);
    for (int i = 0; i < ticks; i++) {
        const bool ok = c.sock.connect(addr);
        const eosr::platform::sock_error error = c.sock.last_error();
        if (ok && (error == eosr::platform::sock_error::none ||
                   error == eosr::platform::sock_error::is_connected)) {
            c.connected = true;
            return true;
        }
        if (!ok && error != eosr::platform::sock_error::would_block &&
            error != eosr::platform::sock_error::in_progress) {
            return false;
        }
        api.platform_tick(platform);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return false;
}

bool ctrl_send(ctrl_conn& c, uint16_t command, uint64_t nonce, const std::vector<uint8_t>& body) {
    std::vector<uint8_t> framed;
    eosr::control::encode_frame(framed, command, nonce, body);
    std::size_t sent = 0;
    while (sent < framed.size()) {
        const int count = c.sock.send(framed.data() + sent, framed.size() - sent);
        if (count > 0) {
            sent += static_cast<std::size_t>(count);
            continue;
        }
        if (count < 0 && c.sock.last_error() == eosr::platform::sock_error::would_block) {
            continue;
        }
        return false;
    }
    return true;
}

bool ctrl_recv(const sdk_api& api, EOS_HPlatform platform, ctrl_conn& c,
               eosr::control::frame& out, int ticks = 400) {
    for (int i = 0; i < ticks; i++) {
        eosr::control::frame frame;
        const eosr::control::parse_state state = eosr::control::decode_frame(c.inbuf, frame);
        if (state == eosr::control::parse_ok) {
            out = frame;
            return true;
        }
        if (state == eosr::control::parse_bad) {
            return false;
        }
        api.platform_tick(platform); // let the broker read our request and write its reply
        uint8_t temp[4096];
        const int count = c.sock.recv(temp, sizeof(temp));
        if (count > 0) {
            c.inbuf.insert(c.inbuf.end(), temp, temp + count);
        } else if (count == 0) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

struct hello_reply {
    std::string product;
    std::string local_puid;
    std::string local_eaid;
    std::string display_name;
    uint64_t nonce;
};

bool ctrl_hello(const sdk_api& api, EOS_HPlatform platform, ctrl_conn& c, hello_reply& out) {
    if (!ctrl_send(c, eosr::control::cmd_hello, 0, std::vector<uint8_t>())) {
        return false;
    }
    eosr::control::frame frame;
    if (!ctrl_recv(api, platform, c, frame) || frame.command != eosr::control::cmd_hello) {
        return false;
    }
    eosr::byte_reader reader(frame.body.data(), frame.body.size());
    uint64_t route_count = 0;
    if (!reader.get_string(out.product) || !reader.get_string(out.local_puid) ||
        !reader.get_string(out.local_eaid) || !reader.get_string(out.display_name) ||
        !reader.get_u64(out.nonce) || !reader.get_var(route_count)) {
        return false;
    }
    for (uint64_t i = 0; i < route_count; i++) {
        uint8_t route = 0;
        if (!reader.get_u8(route)) {
            return false;
        }
    }
    return true;
}

struct candidate {
    std::string candidate_id;
    std::string peer_puid;
};

bool ctrl_list(const sdk_api& api, EOS_HPlatform platform, ctrl_conn& c, uint64_t nonce,
               std::vector<candidate>& out) {
    if (!ctrl_send(c, eosr::control::cmd_list, nonce, std::vector<uint8_t>())) {
        return false;
    }
    eosr::control::frame frame;
    if (!ctrl_recv(api, platform, c, frame) || frame.command != eosr::control::cmd_list) {
        return false;
    }
    eosr::byte_reader reader(frame.body.data(), frame.body.size());
    uint64_t count = 0;
    if (!reader.get_var(count)) {
        return false;
    }
    out.clear();
    for (uint64_t i = 0; i < count; i++) {
        candidate item;
        std::string eaid;
        std::string name;
        uint8_t route = 0;
        if (!reader.get_string(item.candidate_id) || !reader.get_string(item.peer_puid) ||
            !reader.get_string(eaid) || !reader.get_string(name) || !reader.get_u8(route)) {
            return false;
        }
        out.push_back(item);
    }
    return true;
}

// Whether the room list holds exactly the one room of `candidate_id` on `wanted_route`.
bool ctrl_rooms(const sdk_api& api, EOS_HPlatform platform, ctrl_conn& c, uint64_t nonce,
                const std::string& candidate_id, uint8_t wanted_route) {
    eosr::control::frame frame;
    if (!ctrl_send(c, eosr::control::cmd_rooms, nonce, std::vector<uint8_t>()) ||
        !ctrl_recv(api, platform, c, frame, 700) || frame.command != eosr::control::cmd_rooms) {
        return false;
    }
    eosr::byte_reader reader(frame.body.data(), frame.body.size());
    uint64_t silent = 0;
    uint64_t total = 0;
    uint64_t count = 0;
    std::string room_id;
    uint8_t route = 0;
    std::string owner;
    return reader.get_var(silent) && reader.get_var(total) && reader.get_var(count) &&
           silent == 0 && total == 1 && count == 1 && reader.get_string(room_id) &&
           reader.get_u8(route) && reader.get_string(owner) && route == wanted_route &&
           owner == candidate_id;
}

bool ctrl_join(const sdk_api& api, EOS_HPlatform platform, ctrl_conn& c, uint64_t nonce,
               const std::string& candidate_id, bool& accepted) {
    eosr::byte_writer writer;
    writer.put_string(candidate_id);
    if (!ctrl_send(c, eosr::control::cmd_join, nonce, writer.data())) {
        return false;
    }
    eosr::control::frame frame;
    if (!ctrl_recv(api, platform, c, frame) || frame.command != eosr::control::cmd_join) {
        return false;
    }
    eosr::byte_reader reader(frame.body.data(), frame.body.size());
    uint8_t flag = 0;
    std::string message;
    if (!reader.get_u8(flag) || !reader.get_string(message)) {
        return false;
    }
    accepted = flag != 0;
    return true;
}

// Find and connect to the control port of this very instance, told apart from the host by matching
// our own product user id in the handshake reply. Returns the run nonce for later commands.
bool connect_to_own_control_port(const sdk_api& api, EOS_HPlatform platform,
                                 const std::string& own_puid, ctrl_conn& out, uint64_t& nonce_out) {
    for (uint32_t port = 55830; port <= 55839; port++) {
        ctrl_conn c;
        if (!ctrl_start_connect(c, static_cast<uint16_t>(port))) {
            continue;
        }
        if (!ctrl_finish_connect(api, platform, c, static_cast<uint16_t>(port))) {
            continue;
        }
        hello_reply hello;
        if (!ctrl_hello(api, platform, c, hello)) {
            continue;
        }
        if (hello.local_puid == own_puid) {
            nonce_out = hello.nonce;
            out.sock = std::move(c.sock);
            out.inbuf = c.inbuf;
            out.connected = true;
            return true;
        }
    }
    return false;
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 8) {
        return 2;
    }
    const std::string library_path = argv[1];
    const std::string role = argv[2];
    const std::string data_dir = argv[3];
    const std::string run_dir = argv[4];
    const std::string coord_dir = argv[5];
    const std::string display_name = argv[6];
    const std::string permission = argv[7];
    const bool host = role == "host";
    if (!host && role != "joiner") {
        return 2;
    }
    const bool sessions = permission == "session";
    const bool join_info = permission == "join-info";
    if (permission != "public" && permission != "presence" && !sessions && !join_info) {
        return 2;
    }
    const EOS_ELobbyPermissionLevel permission_level =
        permission == "public" ? EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED
                               : EOS_ELobbyPermissionLevel::EOS_LPL_JOINVIAPRESENCE;

    const std::string result_path = coord_dir + "/" + role + ".result";
    const std::string own_id_path = coord_dir + "/" + role + ".id";
    const std::string peer_role = host ? "joiner" : "host";
    const std::string peer_id_path = coord_dir + "/" + peer_role + ".id";
    const std::string host_ready_path = coord_dir + "/host.ready";
    const std::string joined_path = coord_dir + "/lobby.joined";
    const std::string own_done_path = coord_dir + "/" + role + ".done";
    const std::string peer_done_path = coord_dir + "/" + peer_role + ".done";

    set_env("EOSR_DATA_DIR", data_dir);
    set_env("EOSR_RUN_DIR", run_dir);
    set_env("EOSR_INSTANCE_LABEL", role);
    set_env("EOSR_DISPLAY_NAME", display_name);
    set_env("EOSR_DISCOVERY_PORTS", "45940-45949");
    set_env("EOSR_PEER_SEEDS", "127.0.0.1");

    if (!eosr::platform::net_init()) {
        return fail(result_path, "net_init");
    }

    eosr::platform::dynamic_library library;
    if (!library.open(library_path.c_str())) {
        return fail(result_path, "library_open");
    }
    sdk_api api = {};
    if (!load_api(library, api)) {
        return fail(result_path, "symbol_resolution");
    }
    g_api = &api;

    EOS_InitializeOptions initialize = {};
    initialize.ApiVersion = EOS_INITIALIZE_API_LATEST;
    initialize.ProductName = "AbiJoinProbe";
    initialize.ProductVersion = "1.0";
    if (api.initialize(&initialize) != EOS_EResult::EOS_Success) {
        return fail(result_path, "initialize");
    }

    EOS_Platform_Options platform_options = {};
    platform_options.ApiVersion = EOS_PLATFORM_OPTIONS_API_LATEST;
    platform_options.ProductId = "eosr-abi-join-probe";
    platform_options.SandboxId = "eosr-alpha";
    platform_options.DeploymentId = "eosr-lan";
    platform_options.ClientCredentials.ClientId = "probe";
    platform_options.ClientCredentials.ClientSecret = "probe";
    EOS_HPlatform platform = api.platform_create(&platform_options);
    if (platform == 0) {
        api.shutdown();
        return fail(result_path, "platform_create");
    }

    EOS_HAuth auth = api.get_auth(platform);
    EOS_HConnect connect = api.get_connect(platform);
    EOS_HFriends friends = api.get_friends(platform);
    g_lobby = api.get_lobby(platform);
    g_sessions = api.get_sessions(platform);
    g_presence = api.get_presence(platform);
    EOS_HUI ui = api.get_ui(platform);
    if (auth == 0 || connect == 0 || friends == 0 || g_lobby == 0 || g_sessions == 0 ||
        g_presence == 0 || ui == 0) {
        return fail(result_path, "interface_getter");
    }

    EOS_Auth_Credentials auth_credentials = {};
    auth_credentials.ApiVersion = EOS_AUTH_CREDENTIALS_API_LATEST;
    auth_credentials.Type = EOS_ELoginCredentialType::EOS_LCT_ExchangeCode;
    auth_credentials.Token = "probe";
    EOS_Auth_LoginOptions auth_options = {};
    auth_options.ApiVersion = EOS_AUTH_LOGIN_API_LATEST;
    auth_options.Credentials = &auth_credentials;
    api.auth_login(auth, &auth_options, 0, on_auth_login);

    EOS_Connect_Credentials connect_credentials = {};
    connect_credentials.ApiVersion = EOS_CONNECT_CREDENTIALS_API_LATEST;
    connect_credentials.Type = EOS_EExternalCredentialType::EOS_ECT_DEVICEID_ACCESS_TOKEN;
    connect_credentials.Token = "probe";
    EOS_Connect_LoginOptions connect_options = {};
    connect_options.ApiVersion = EOS_CONNECT_LOGIN_API_LATEST;
    connect_options.Credentials = &connect_credentials;
    api.connect_login(connect, &connect_options, 0, on_connect_login);

    if (!pump_until(api, platform, []() { return g_auth_done && g_connect_done; }) ||
        g_auth_result != EOS_EResult::EOS_Success ||
        g_connect_result != EOS_EResult::EOS_Success ||
        g_local_epic == 0 || g_local_product == 0) {
        return fail(result_path, "login");
    }

    std::string own_product_id;
    if (!product_id_string(api, g_local_product, own_product_id) ||
        !write_text(own_id_path, own_product_id)) {
        return fail(result_path, "local_identity");
    }
    std::string peer_product_id;
    if (!wait_for_file(api, platform, peer_id_path, peer_product_id)) {
        return fail(result_path, "peer_identity");
    }
    if (peer_product_id == own_product_id) {
        return fail(result_path, "distinct_identity");
    }

    // Both sides wait until the mesh has actually formed, so a targeted resolve reaches the host and
    // JoinLobby recognizes it as a met peer.
    EOS_Friends_GetFriendsCountOptions count_options = {};
    count_options.ApiVersion = EOS_FRIENDS_GETFRIENDSCOUNT_API_LATEST;
    count_options.LocalUserId = g_local_epic;
    if (!pump_until(api, platform, [&]() {
            return api.friends_count(friends, &count_options) >= 1;
        })) {
        return fail(result_path, "peer_discovery");
    }

    if (host && sessions) {
        if (!host_session(api) || !pump_until(api, platform, []() { return g_create_done; }) ||
            g_create_result != EOS_EResult::EOS_Success || !write_text(host_ready_path, "ready")) {
            return fail(result_path, "session_host");
        }
    } else if (host && join_info) {
        if (!host_join_info(api) || !pump_until(api, platform, []() { return g_create_done; }) ||
            g_create_result != EOS_EResult::EOS_Success || !write_text(host_ready_path, "ready")) {
            return fail(result_path, "join_info_host");
        }
    } else if (host) {
        EOS_Lobby_CreateLobbyOptions create = {};
        create.ApiVersion = EOS_LOBBY_CREATELOBBY_API_LATEST;
        create.LocalUserId = g_local_product;
        create.MaxLobbyMembers = 4;
        create.PermissionLevel = permission_level;
        create.BucketId = "eosr-join";
        api.create_lobby(g_lobby, &create, 0, on_create_lobby);
        if (!pump_until(api, platform, []() { return g_create_done; }) ||
            g_create_result != EOS_EResult::EOS_Success || g_created_lobby_id.empty()) {
            return fail(result_path, "lobby_create");
        }

        // Set the same level again through a modification, exercising the update path.
        EOS_Lobby_UpdateLobbyModificationOptions mod_options = {};
        mod_options.ApiVersion = EOS_LOBBY_UPDATELOBBYMODIFICATION_API_LATEST;
        mod_options.LocalUserId = g_local_product;
        mod_options.LobbyId = g_created_lobby_id.c_str();
        EOS_HLobbyModification modification = 0;
        if (api.update_lobby_modification(g_lobby, &mod_options, &modification) !=
                EOS_EResult::EOS_Success || modification == 0) {
            return fail(result_path, "lobby_modification");
        }
        EOS_LobbyModification_SetPermissionLevelOptions perm = {};
        perm.ApiVersion = EOS_LOBBYMODIFICATION_SETPERMISSIONLEVEL_API_LATEST;
        perm.PermissionLevel = permission_level;
        if (api.set_permission_level(modification, &perm) != EOS_EResult::EOS_Success) {
            api.release_modification(modification);
            return fail(result_path, "lobby_permission");
        }
        EOS_Lobby_UpdateLobbyOptions update = {};
        update.ApiVersion = EOS_LOBBY_UPDATELOBBY_API_LATEST;
        update.LobbyModificationHandle = modification;
        api.update_lobby(g_lobby, &update, 0, on_update_lobby);
        const bool updated = pump_until(api, platform, []() { return g_update_done; });
        api.release_modification(modification);
        if (!updated || g_update_result != EOS_EResult::EOS_Success ||
            !write_text(host_ready_path, "ready")) {
            return fail(result_path, "lobby_host");
        }
    }

    if (host) {
        std::string joined;
        if (!wait_for_file(api, platform, joined_path, joined)) {
            return fail(result_path, "join_wait");
        }
        if (!write_text(own_done_path, "done")) {
            return fail(result_path, "host_done");
        }
        std::string joiner_done;
        if (!wait_for_file(api, platform, peer_done_path, joiner_done)) {
            return fail(result_path, "peer_barrier");
        }
    } else {
        std::string ready;
        if (!wait_for_file(api, platform, host_ready_path, ready)) {
            return fail(result_path, "host_ready_wait");
        }

        // Register the notification the whole path drives.
        EOS_Lobby_AddNotifyJoinLobbyAcceptedOptions notify = {};
        notify.ApiVersion = EOS_LOBBY_ADDNOTIFYJOINLOBBYACCEPTED_API_LATEST;
        EOS_Sessions_AddNotifyJoinSessionAcceptedOptions notify_session = {};
        notify_session.ApiVersion = EOS_SESSIONS_ADDNOTIFYJOINSESSIONACCEPTED_API_LATEST;
        EOS_Presence_AddNotifyJoinGameAcceptedOptions notify_game = {};
        notify_game.ApiVersion = EOS_PRESENCE_ADDNOTIFYJOINGAMEACCEPTED_API_LATEST;
        const EOS_NotificationId notify_id =
            join_info ? api.add_notify_game_accepted(g_presence, &notify_game, 0,
                                                     on_join_game_accepted)
            : sessions ? api.add_notify_session_accepted(g_sessions, &notify_session, 0,
                                                       on_join_session_accepted)
                     : api.add_notify_join_accepted(g_lobby, &notify, 0, on_join_lobby_accepted);
        if (notify_id == EOS_INVALID_NOTIFICATIONID) {
            return fail(result_path, "notify_register");
        }

        // Act as the companion: find our own control port and handshake.
        ctrl_conn conn;
        uint64_t nonce = 0;
        if (!connect_to_own_control_port(api, platform, own_product_id, conn, nonce)) {
            return fail(result_path, "control_handshake");
        }

        // Negative: a join with a bogus candidate id must never produce a callback.
        bool bogus_accepted = true;
        if (!ctrl_join(api, platform, conn, nonce, "bogus-candidate-xyz", bogus_accepted)) {
            return fail(result_path, "bogus_join_exchange");
        }
        if (bogus_accepted) {
            return fail(result_path, "bogus_join_accepted");
        }
        for (int i = 0; i < 40; i++) {
            api.platform_tick(platform);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        if (g_join_accepted) {
            return fail(result_path, "bogus_callback_fired");
        }

        // List candidates until the host shows up, then join it by its opaque id.
        std::string candidate_id;
        if (!pump_until(api, platform, [&]() {
                std::vector<candidate> candidates;
                if (!ctrl_list(api, platform, conn, nonce, candidates)) {
                    return false;
                }
                for (std::size_t i = 0; i < candidates.size(); i++) {
                    if (candidates[i].peer_puid == peer_product_id) {
                        candidate_id = candidates[i].candidate_id;
                        return true;
                    }
                }
                return false;
            })) {
            return fail(result_path, "candidate_discovery");
        }

        if (!ctrl_rooms(api, platform, conn, nonce, candidate_id,
                        static_cast<uint8_t>(join_info  ? eosr::control::route_presence
                                             : sessions ? eosr::control::route_session
                                                        : eosr::control::route_lobby))) {
            return fail(result_path, "room_list");
        }

        bool accepted = false;
        if (!ctrl_join(api, platform, conn, nonce, candidate_id, accepted) || !accepted) {
            return fail(result_path, "join_command");
        }

        // The callback fires on a later tick; it resolves the handle and starts the join itself.
        if (!pump_until(api, platform, []() { return g_join_accepted; })) {
            return fail(result_path, "callback_wait");
        }
        if ((join_info ? g_join_local_epic != g_local_epic || g_join_target_epic == 0 ||
                             g_join_target_epic == g_local_epic
                       : g_join_local != g_local_product) ||
            g_join_event == 0) {
            return fail(result_path, "callback_fields");
        }
        if (join_info) {
            EOS_Lobby_CopyLobbyDetailsHandleByUiEventIdOptions copy = {};
            copy.ApiVersion = EOS_LOBBY_COPYLOBBYDETAILSHANDLEBYUIEVENTID_API_LATEST;
            copy.UiEventId = g_join_event;
            EOS_HLobbyDetails details = 0;
            if (api.copy_details_by_ui_event(g_lobby, &copy, &details) !=
                EOS_EResult::EOS_NotFound) {
                return fail(result_path, "copy_by_ui_event");
            }
        } else if (g_copy_result != EOS_EResult::EOS_Success ||
            (sessions ? g_copy_session == 0 : g_copy_details == 0)) {
            return fail(result_path, "copy_by_ui_event");
        }
        if (!pump_until(api, platform, []() { return g_join_done; }) ||
            g_join_result != EOS_EResult::EOS_Success) {
            return fail(result_path, "join_complete");
        }

        // Acknowledge consumes the event; a second acknowledge finds nothing.
        EOS_UI_AcknowledgeEventIdOptions ack = {};
        ack.ApiVersion = EOS_UI_ACKNOWLEDGEEVENTID_API_LATEST;
        ack.UiEventId = g_join_event;
        ack.Result = EOS_EResult::EOS_Success;
        if (api.acknowledge_event_id(ui, &ack) != EOS_EResult::EOS_Success) {
            return fail(result_path, "acknowledge");
        }
        if (api.acknowledge_event_id(ui, &ack) != EOS_EResult::EOS_NotFound) {
            return fail(result_path, "double_acknowledge");
        }

        if (g_copy_details != 0) {
            api.release_details(g_copy_details);
        }
        if (join_info) {
            api.remove_notify_game_accepted(g_presence, notify_id);
        } else if (sessions) {
            api.release_session_details(g_copy_session);
            api.remove_notify_session_accepted(g_sessions, notify_id);
        } else {
            api.remove_notify_join_accepted(g_lobby, notify_id);
        }

        if (!write_text(joined_path, "joined") || !write_text(own_done_path, "done")) {
            return fail(result_path, "joiner_done");
        }
        std::string host_done;
        if (!wait_for_file(api, platform, peer_done_path, host_done)) {
            return fail(result_path, "peer_barrier");
        }
    }

    api.platform_release(platform);
    const EOS_EResult shutdown_result = api.shutdown();
    library.close();
    eosr::platform::net_shutdown();
    if (shutdown_result != EOS_EResult::EOS_Success) {
        return fail(result_path, "shutdown");
    }
    return write_text(result_path, "ok") ? 0 : 1;
}
