#include "doctest.h"

#include <cstdint>
#include <string>

#include "eos_connect.h"
#include "eos_init.h"
#include "eos_lobby.h"
#include "eos_sdk.h"

#include "platform/dynlib.h"

#if defined(_WIN32) && defined(_MSC_VER)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

using eosr::platform::dynamic_library;

extern std::string g_library_path;

namespace {

bool create_fired = false;
int create_count = 0;
EOS_EResult create_result = EOS_EResult::EOS_UnexpectedError;
void* create_client_data = 0;
std::string created_lobby_id;

bool login_fired = false;
EOS_EResult login_result = EOS_EResult::EOS_UnexpectedError;
EOS_ProductUserId login_user = 0;

void EOS_CALL on_connect_login(const EOS_Connect_LoginCallbackInfo* info) {
    login_fired = true;
    login_result = (info != 0) ? info->ResultCode : EOS_EResult::EOS_UnexpectedError;
    login_user = (info != 0) ? info->LocalUserId : 0;
}

void EOS_CALL on_create_lobby(const EOS_Lobby_CreateLobbyCallbackInfo* info) {
    create_fired = true;
    ++create_count;
    create_result = (info != 0) ? info->ResultCode : EOS_EResult::EOS_UnexpectedError;
    create_client_data = (info != 0) ? info->ClientData : 0;
    created_lobby_id = (info != 0 && info->LobbyId != 0) ? info->LobbyId : "";
}

bool destroy_fired = false;
int destroy_count = 0;
EOS_EResult destroy_result = EOS_EResult::EOS_UnexpectedError;
void* destroy_client_data = 0;
std::string destroyed_lobby_id;

void EOS_CALL on_destroy_lobby(const EOS_Lobby_DestroyLobbyCallbackInfo* info) {
    destroy_fired = true;
    ++destroy_count;
    destroy_result = (info != 0) ? info->ResultCode : EOS_EResult::EOS_UnexpectedError;
    destroy_client_data = (info != 0) ? info->ClientData : 0;
    destroyed_lobby_id = (info != 0 && info->LobbyId != 0) ? info->LobbyId : "";
}

bool update_fired = false;
int update_count = 0;
EOS_EResult update_result = EOS_EResult::EOS_UnexpectedError;
void* update_client_data = 0;
std::string updated_lobby_id;

void EOS_CALL on_update_lobby(const EOS_Lobby_UpdateLobbyCallbackInfo* info) {
    update_fired = true;
    ++update_count;
    update_result = (info != 0) ? info->ResultCode : EOS_EResult::EOS_UnexpectedError;
    update_client_data = (info != 0) ? info->ClientData : 0;
    updated_lobby_id = (info != 0 && info->LobbyId != 0) ? info->LobbyId : "";
}

struct create_callback_exception {};

struct create_update_state {
    EOS_HLobby lobby;
    EOS_ProductUserId local_user;
    decltype(&::EOS_Lobby_UpdateLobbyModification) open_modification;
    decltype(&::EOS_LobbyModification_SetPermissionLevel) set_permission;
    decltype(&::EOS_Lobby_UpdateLobby) update_lobby;
    EOS_HLobbyModification modification;
    EOS_EResult open_result;
    EOS_EResult set_result;
    bool update_returned;

    create_update_state()
        : lobby(0), local_user(0), open_modification(0), set_permission(0),
          update_lobby(0), modification(0),
          open_result(EOS_EResult::EOS_UnexpectedError),
          set_result(EOS_EResult::EOS_UnexpectedError), update_returned(false) {}
};

void EOS_CALL on_create_lobby_queue_public_update_then_throw(
    const EOS_Lobby_CreateLobbyCallbackInfo* info) {
    on_create_lobby(info);
    create_update_state& state =
        *static_cast<create_update_state*>(info->ClientData);

    EOS_Lobby_UpdateLobbyModificationOptions open = {};
    open.ApiVersion = EOS_LOBBY_UPDATELOBBYMODIFICATION_API_LATEST;
    open.LocalUserId = state.local_user;
    open.LobbyId = info->LobbyId;
    state.open_result = state.open_modification(
        state.lobby, &open, &state.modification);

    EOS_LobbyModification_SetPermissionLevelOptions permission = {};
    permission.ApiVersion = EOS_LOBBYMODIFICATION_SETPERMISSIONLEVEL_API_LATEST;
    permission.PermissionLevel =
        EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED;
    state.set_result = state.set_permission(state.modification, &permission);

    EOS_Lobby_UpdateLobbyOptions update = {};
    update.ApiVersion = EOS_LOBBY_UPDATELOBBY_API_LATEST;
    update.LobbyModificationHandle = state.modification;
    state.update_lobby(state.lobby, &update, &state, on_update_lobby);
    state.update_returned = true;
#if defined(_WIN32) && defined(_MSC_VER)
    RaiseException(0xE0424242u, EXCEPTION_NONCONTINUABLE, 0, 0);
#else
    throw create_callback_exception();
#endif
}

#if defined(_WIN32) && defined(_MSC_VER)
bool observed_exact_lobby_callback_seh = false;

int capture_lobby_callback_seh(EXCEPTION_POINTERS* pointers) {
    const EXCEPTION_RECORD* record = pointers ? pointers->ExceptionRecord : 0;
    observed_exact_lobby_callback_seh = record != 0 &&
        record->ExceptionCode == 0xE0424242u &&
        record->ExceptionFlags == EXCEPTION_NONCONTINUABLE &&
        record->NumberParameters == 0;
    return EXCEPTION_EXECUTE_HANDLER;
}

bool tick_observes_structured_exception(
    decltype(&::EOS_Platform_Tick) tick, EOS_HPlatform platform) {
    observed_exact_lobby_callback_seh = false;
    __try {
        tick(platform);
    } __except (capture_lobby_callback_seh(GetExceptionInformation())) {
        return observed_exact_lobby_callback_seh;
    }
    return false;
}
#endif

bool find_fired = false;
int find_count = 0;
EOS_EResult find_result = EOS_EResult::EOS_UnexpectedError;
void* find_client_data = 0;

void EOS_CALL on_find_lobby(const EOS_LobbySearch_FindCallbackInfo* info) {
    find_fired = true;
    ++find_count;
    find_result = (info != 0) ? info->ResultCode : EOS_EResult::EOS_UnexpectedError;
    find_client_data = (info != 0) ? info->ClientData : 0;
}

int puid_callback_count = 0;
EOS_EResult puid_callback_result = EOS_EResult::EOS_UnexpectedError;
void* puid_callback_client_data = 0;

void reset_puid_callback() {
    puid_callback_count = 0;
    puid_callback_result = EOS_EResult::EOS_UnexpectedError;
    puid_callback_client_data = 0;
}

void capture_puid_callback(EOS_EResult result, void* client_data) {
    ++puid_callback_count;
    puid_callback_result = result;
    puid_callback_client_data = client_data;
}

void EOS_CALL on_puid_create(const EOS_Lobby_CreateLobbyCallbackInfo* info) {
    capture_puid_callback(info != 0 ? info->ResultCode : EOS_EResult::EOS_UnexpectedError,
                          info != 0 ? info->ClientData : 0);
}

void EOS_CALL on_puid_destroy(const EOS_Lobby_DestroyLobbyCallbackInfo* info) {
    capture_puid_callback(info != 0 ? info->ResultCode : EOS_EResult::EOS_UnexpectedError,
                          info != 0 ? info->ClientData : 0);
}

void EOS_CALL on_puid_join(const EOS_Lobby_JoinLobbyCallbackInfo* info) {
    capture_puid_callback(info != 0 ? info->ResultCode : EOS_EResult::EOS_UnexpectedError,
                          info != 0 ? info->ClientData : 0);
}

void EOS_CALL on_puid_join_by_id(const EOS_Lobby_JoinLobbyByIdCallbackInfo* info) {
    capture_puid_callback(info != 0 ? info->ResultCode : EOS_EResult::EOS_UnexpectedError,
                          info != 0 ? info->ClientData : 0);
}

void EOS_CALL on_puid_leave(const EOS_Lobby_LeaveLobbyCallbackInfo* info) {
    capture_puid_callback(info != 0 ? info->ResultCode : EOS_EResult::EOS_UnexpectedError,
                          info != 0 ? info->ClientData : 0);
}

void EOS_CALL on_puid_promote(const EOS_Lobby_PromoteMemberCallbackInfo* info) {
    capture_puid_callback(info != 0 ? info->ResultCode : EOS_EResult::EOS_UnexpectedError,
                          info != 0 ? info->ClientData : 0);
}

void EOS_CALL on_puid_kick(const EOS_Lobby_KickMemberCallbackInfo* info) {
    capture_puid_callback(info != 0 ? info->ResultCode : EOS_EResult::EOS_UnexpectedError,
                          info != 0 ? info->ClientData : 0);
}

void EOS_CALL on_puid_hard_mute(const EOS_Lobby_HardMuteMemberCallbackInfo* info) {
    capture_puid_callback(info != 0 ? info->ResultCode : EOS_EResult::EOS_UnexpectedError,
                          info != 0 ? info->ClientData : 0);
}

void EOS_CALL on_puid_join_rtc(const EOS_Lobby_JoinRTCRoomCallbackInfo* info) {
    capture_puid_callback(info != 0 ? info->ResultCode : EOS_EResult::EOS_UnexpectedError,
                          info != 0 ? info->ClientData : 0);
}

void EOS_CALL on_puid_leave_rtc(const EOS_Lobby_LeaveRTCRoomCallbackInfo* info) {
    capture_puid_callback(info != 0 ? info->ResultCode : EOS_EResult::EOS_UnexpectedError,
                          info != 0 ? info->ClientData : 0);
}

void EOS_CALL on_puid_query_invites(const EOS_Lobby_QueryInvitesCallbackInfo* info) {
    capture_puid_callback(info != 0 ? info->ResultCode : EOS_EResult::EOS_UnexpectedError,
                          info != 0 ? info->ClientData : 0);
}

void EOS_CALL on_puid_reject_invite(const EOS_Lobby_RejectInviteCallbackInfo* info) {
    capture_puid_callback(info != 0 ? info->ResultCode : EOS_EResult::EOS_UnexpectedError,
                          info != 0 ? info->ClientData : 0);
}

void EOS_CALL on_puid_send_invite(const EOS_Lobby_SendInviteCallbackInfo* info) {
    capture_puid_callback(info != 0 ? info->ResultCode : EOS_EResult::EOS_UnexpectedError,
                          info != 0 ? info->ClientData : 0);
}

void EOS_CALL on_puid_find(const EOS_LobbySearch_FindCallbackInfo* info) {
    capture_puid_callback(info != 0 ? info->ResultCode : EOS_EResult::EOS_UnexpectedError,
                          info != 0 ? info->ClientData : 0);
}

// This is an export census. Behavioral checks below intentionally exercise selected stateful,
// validation, allocation, and lifetime paths; mere presence in this list is not behavior coverage.
const char* const lobby_symbols[] = {
    "EOS_Lobby_CreateLobby",
    "EOS_Lobby_DestroyLobby",
    "EOS_Lobby_JoinLobby",
    "EOS_Lobby_JoinLobbyById",
    "EOS_Lobby_LeaveLobby",
    "EOS_Lobby_UpdateLobbyModification",
    "EOS_Lobby_UpdateLobby",
    "EOS_Lobby_PromoteMember",
    "EOS_Lobby_KickMember",
    "EOS_Lobby_HardMuteMember",
    "EOS_Lobby_AddNotifyLobbyUpdateReceived",
    "EOS_Lobby_RemoveNotifyLobbyUpdateReceived",
    "EOS_Lobby_AddNotifyLobbyMemberUpdateReceived",
    "EOS_Lobby_RemoveNotifyLobbyMemberUpdateReceived",
    "EOS_Lobby_AddNotifyLobbyMemberStatusReceived",
    "EOS_Lobby_RemoveNotifyLobbyMemberStatusReceived",
    "EOS_Lobby_SendInvite",
    "EOS_Lobby_RejectInvite",
    "EOS_Lobby_QueryInvites",
    "EOS_Lobby_GetInviteCount",
    "EOS_Lobby_GetInviteIdByIndex",
    "EOS_Lobby_CreateLobbySearch",
    "EOS_Lobby_AddNotifyLobbyInviteReceived",
    "EOS_Lobby_RemoveNotifyLobbyInviteReceived",
    "EOS_Lobby_AddNotifyLobbyInviteAccepted",
    "EOS_Lobby_RemoveNotifyLobbyInviteAccepted",
    "EOS_Lobby_AddNotifyLobbyInviteRejected",
    "EOS_Lobby_RemoveNotifyLobbyInviteRejected",
    "EOS_Lobby_AddNotifyJoinLobbyAccepted",
    "EOS_Lobby_RemoveNotifyJoinLobbyAccepted",
    "EOS_Lobby_AddNotifySendLobbyNativeInviteRequested",
    "EOS_Lobby_RemoveNotifySendLobbyNativeInviteRequested",
    "EOS_Lobby_CopyLobbyDetailsHandleByInviteId",
    "EOS_Lobby_CopyLobbyDetailsHandleByUiEventId",
    "EOS_Lobby_CopyLobbyDetailsHandle",
    "EOS_Lobby_GetRTCRoomName",
    "EOS_Lobby_JoinRTCRoom",
    "EOS_Lobby_LeaveRTCRoom",
    "EOS_Lobby_IsRTCRoomConnected",
    "EOS_Lobby_AddNotifyRTCRoomConnectionChanged",
    "EOS_Lobby_RemoveNotifyRTCRoomConnectionChanged",
    "EOS_Lobby_GetConnectString",
    "EOS_Lobby_ParseConnectString",
    "EOS_Lobby_AddNotifyLeaveLobbyRequested",
    "EOS_Lobby_RemoveNotifyLeaveLobbyRequested",
    "EOS_LobbyModification_SetBucketId",
    "EOS_LobbyModification_SetPermissionLevel",
    "EOS_LobbyModification_SetMaxMembers",
    "EOS_LobbyModification_SetInvitesAllowed",
    "EOS_LobbyModification_AddAttribute",
    "EOS_LobbyModification_RemoveAttribute",
    "EOS_LobbyModification_AddMemberAttribute",
    "EOS_LobbyModification_RemoveMemberAttribute",
    "EOS_LobbyModification_SetAllowedPlatformIds",
    "EOS_LobbyDetails_GetLobbyOwner",
    "EOS_LobbyDetails_CopyInfo",
    "EOS_LobbyDetails_CopyMemberInfo",
    "EOS_LobbyDetails_GetAttributeCount",
    "EOS_LobbyDetails_CopyAttributeByIndex",
    "EOS_LobbyDetails_CopyAttributeByKey",
    "EOS_LobbyDetails_GetMemberCount",
    "EOS_LobbyDetails_GetMemberByIndex",
    "EOS_LobbyDetails_GetMemberAttributeCount",
    "EOS_LobbyDetails_CopyMemberAttributeByIndex",
    "EOS_LobbyDetails_CopyMemberAttributeByKey",
    "EOS_LobbySearch_Find",
    "EOS_LobbySearch_SetLobbyId",
    "EOS_LobbySearch_SetTargetUserId",
    "EOS_LobbySearch_SetParameter",
    "EOS_LobbySearch_RemoveParameter",
    "EOS_LobbySearch_SetMaxResults",
    "EOS_LobbySearch_GetSearchResultCount",
    "EOS_LobbySearch_CopySearchResultByIndex",
    "EOS_LobbyModification_Release",
    "EOS_LobbyDetails_Release",
    "EOS_LobbySearch_Release",
    "EOS_LobbyDetails_Info_Release",
    "EOS_Lobby_Attribute_Release",
    "EOS_LobbyDetails_MemberInfo_Release"
};

} // namespace

#define RESOLVE(var, api_name)                                                               \
    auto var = reinterpret_cast<decltype(&api_name)>(lib.symbol(#api_name));                  \
    REQUIRE((var != 0))

TEST_CASE("the shared library exposes the complete Lobby symbol census and drives core ABI paths") {
    REQUIRE_FALSE(g_library_path.empty());
    dynamic_library lib;
    REQUIRE(lib.open(g_library_path.c_str()));

    const std::size_t symbol_count = sizeof(lobby_symbols) / sizeof(lobby_symbols[0]);
    CHECK(symbol_count == 79);
    for (std::size_t i = 0; i < symbol_count; ++i) {
        CAPTURE(lobby_symbols[i]);
        REQUIRE((lib.symbol(lobby_symbols[i]) != 0));
    }

    RESOLVE(fn_initialize, EOS_Initialize);
    RESOLVE(fn_shutdown, EOS_Shutdown);
    RESOLVE(fn_platform_create, EOS_Platform_Create);
    RESOLVE(fn_platform_release, EOS_Platform_Release);
    RESOLVE(fn_tick, EOS_Platform_Tick);
    RESOLVE(fn_get_connect, EOS_Platform_GetConnectInterface);
    RESOLVE(fn_get_lobby, EOS_Platform_GetLobbyInterface);
    RESOLVE(fn_connect_login, EOS_Connect_Login);
    RESOLVE(fn_create_lobby, EOS_Lobby_CreateLobby);
    RESOLVE(fn_join_lobby, EOS_Lobby_JoinLobby);
    RESOLVE(fn_join_lobby_by_id, EOS_Lobby_JoinLobbyById);
    RESOLVE(fn_leave_lobby, EOS_Lobby_LeaveLobby);
    RESOLVE(fn_promote_member, EOS_Lobby_PromoteMember);
    RESOLVE(fn_kick_member, EOS_Lobby_KickMember);
    RESOLVE(fn_hard_mute_member, EOS_Lobby_HardMuteMember);
    RESOLVE(fn_join_rtc_room, EOS_Lobby_JoinRTCRoom);
    RESOLVE(fn_leave_rtc_room, EOS_Lobby_LeaveRTCRoom);
    RESOLVE(fn_query_invites, EOS_Lobby_QueryInvites);
    RESOLVE(fn_reject_invite, EOS_Lobby_RejectInvite);
    RESOLVE(fn_send_invite, EOS_Lobby_SendInvite);
    RESOLVE(fn_get_invite_count, EOS_Lobby_GetInviteCount);
    RESOLVE(fn_get_invite_id_by_index, EOS_Lobby_GetInviteIdByIndex);
    RESOLVE(fn_open_modification, EOS_Lobby_UpdateLobbyModification);
    RESOLVE(fn_set_bucket_id, EOS_LobbyModification_SetBucketId);
    RESOLVE(fn_set_permission_level, EOS_LobbyModification_SetPermissionLevel);
    RESOLVE(fn_set_max_members, EOS_LobbyModification_SetMaxMembers);
    RESOLVE(fn_set_invites_allowed, EOS_LobbyModification_SetInvitesAllowed);
    RESOLVE(fn_set_allowed_platform_ids, EOS_LobbyModification_SetAllowedPlatformIds);
    RESOLVE(fn_add_attribute, EOS_LobbyModification_AddAttribute);
    RESOLVE(fn_remove_attribute, EOS_LobbyModification_RemoveAttribute);
    RESOLVE(fn_add_member_attribute, EOS_LobbyModification_AddMemberAttribute);
    RESOLVE(fn_remove_member_attribute, EOS_LobbyModification_RemoveMemberAttribute);
    RESOLVE(fn_update_lobby, EOS_Lobby_UpdateLobby);
    RESOLVE(fn_modification_release, EOS_LobbyModification_Release);
    RESOLVE(fn_copy_details, EOS_Lobby_CopyLobbyDetailsHandle);
    RESOLVE(fn_copy_details_by_invite, EOS_Lobby_CopyLobbyDetailsHandleByInviteId);
    RESOLVE(fn_get_rtc_room_name, EOS_Lobby_GetRTCRoomName);
    RESOLVE(fn_is_rtc_room_connected, EOS_Lobby_IsRTCRoomConnected);
    RESOLVE(fn_get_connect_string, EOS_Lobby_GetConnectString);
    RESOLVE(fn_parse_connect_string, EOS_Lobby_ParseConnectString);
    RESOLVE(fn_get_lobby_owner, EOS_LobbyDetails_GetLobbyOwner);
    RESOLVE(fn_copy_info, EOS_LobbyDetails_CopyInfo);
    RESOLVE(fn_attribute_count, EOS_LobbyDetails_GetAttributeCount);
    RESOLVE(fn_copy_attribute_by_index, EOS_LobbyDetails_CopyAttributeByIndex);
    RESOLVE(fn_copy_attribute_by_key, EOS_LobbyDetails_CopyAttributeByKey);
    RESOLVE(fn_copy_member_info, EOS_LobbyDetails_CopyMemberInfo);
    RESOLVE(fn_member_info_release, EOS_LobbyDetails_MemberInfo_Release);
    RESOLVE(fn_member_attribute_count, EOS_LobbyDetails_GetMemberAttributeCount);
    RESOLVE(fn_copy_member_attribute_by_index,
            EOS_LobbyDetails_CopyMemberAttributeByIndex);
    RESOLVE(fn_copy_member_attribute_by_key, EOS_LobbyDetails_CopyMemberAttributeByKey);
    RESOLVE(fn_attribute_release, EOS_Lobby_Attribute_Release);
    RESOLVE(fn_info_release, EOS_LobbyDetails_Info_Release);
    RESOLVE(fn_details_release, EOS_LobbyDetails_Release);
    RESOLVE(fn_create_search, EOS_Lobby_CreateLobbySearch);
    RESOLVE(fn_search_set_lobby_id, EOS_LobbySearch_SetLobbyId);
    RESOLVE(fn_search_set_target_user, EOS_LobbySearch_SetTargetUserId);
    RESOLVE(fn_search_set_parameter, EOS_LobbySearch_SetParameter);
    RESOLVE(fn_search_remove_parameter, EOS_LobbySearch_RemoveParameter);
    RESOLVE(fn_search_set_max_results, EOS_LobbySearch_SetMaxResults);
    RESOLVE(fn_search_find, EOS_LobbySearch_Find);
    RESOLVE(fn_search_result_count, EOS_LobbySearch_GetSearchResultCount);
    RESOLVE(fn_search_copy_result, EOS_LobbySearch_CopySearchResultByIndex);
    RESOLVE(fn_search_release, EOS_LobbySearch_Release);
    RESOLVE(fn_destroy_lobby, EOS_Lobby_DestroyLobby);

    EOS_InitializeOptions initialize_options = {};
    initialize_options.ApiVersion = EOS_INITIALIZE_API_LATEST;
    initialize_options.ProductName = "LobbyAbiTest";
    initialize_options.ProductVersion = "1.0";
    REQUIRE(fn_initialize(&initialize_options) == EOS_EResult::EOS_Success);

    EOS_Platform_Options platform_options = {};
    platform_options.ApiVersion = EOS_PLATFORM_OPTIONS_API_LATEST;
    platform_options.ProductId = "lobby-abi-product";
    platform_options.SandboxId = "lobby-abi-sandbox";
    platform_options.DeploymentId = "lobby-abi-deployment";
    platform_options.ClientCredentials.ClientId = "local-client";
    platform_options.ClientCredentials.ClientSecret = "local-secret";
    EOS_HPlatform platform = fn_platform_create(&platform_options);
    REQUIRE((platform != 0));

    EOS_HLobby lobby = fn_get_lobby(platform);
    EOS_HConnect connect = fn_get_connect(platform);
    REQUIRE((lobby != 0));
    REQUIRE((connect != 0));

    EOS_Connect_Credentials credentials = {};
    credentials.ApiVersion = EOS_CONNECT_CREDENTIALS_API_LATEST;
    credentials.Token = "local-abi-token";
    credentials.Type = EOS_EExternalCredentialType::EOS_ECT_DEVICEID_ACCESS_TOKEN;
    EOS_Connect_LoginOptions login_options = {};
    login_options.ApiVersion = EOS_CONNECT_LOGIN_API_LATEST;
    login_options.Credentials = &credentials;
    login_fired = false;
    login_result = EOS_EResult::EOS_UnexpectedError;
    login_user = 0;
    fn_connect_login(connect, &login_options, 0, on_connect_login);
    CHECK_FALSE(login_fired);
    for (int i = 0; i < 8 && !login_fired; ++i) {
        fn_tick(platform);
    }
    REQUIRE(login_fired);
    REQUIRE(login_result == EOS_EResult::EOS_Success);
    EOS_ProductUserId local_user = login_user;
    REQUIRE((local_user != 0));

    EOS_Lobby_CreateLobbyOptions create_options = {};
    create_options.ApiVersion = EOS_LOBBY_CREATELOBBY_API_LATEST;
    create_options.LocalUserId = local_user;
    create_options.MaxLobbyMembers = 4;
    create_options.PermissionLevel = EOS_ELobbyPermissionLevel::EOS_LPL_JOINVIAPRESENCE;
    create_options.bAllowInvites = EOS_TRUE;
    create_options.BucketId = "abi-bucket";
    create_options.LobbyId = "abi-lobby";
    create_options.bDisableHostMigration = EOS_TRUE;
    int create_context = 0;

    // Invalid public ABI layouts still complete asynchronously and must not create state.
    create_options.ApiVersion = EOS_LOBBY_CREATELOBBY_API_LATEST + 1;
    create_fired = false;
    create_count = 0;
    create_result = EOS_EResult::EOS_UnexpectedError;
    create_client_data = 0;
    created_lobby_id.clear();
    fn_create_lobby(lobby, &create_options, &create_context, on_create_lobby);
    CHECK_FALSE(create_fired);
    fn_tick(platform);
    REQUIRE(create_fired);
    CHECK(create_result == EOS_EResult::EOS_IncompatibleVersion);
    CHECK(create_client_data == &create_context);
    CHECK(created_lobby_id.empty());
    CHECK(create_count == 1);
    fn_tick(platform);
    fn_tick(platform);
    CHECK(create_count == 1);

    create_options.ApiVersion = EOS_LOBBY_CREATELOBBY_API_LATEST;
    create_fired = false;
    create_count = 0;
    create_result = EOS_EResult::EOS_UnexpectedError;
    create_client_data = 0;
    created_lobby_id.clear();
    update_fired = false;
    update_count = 0;
    update_result = EOS_EResult::EOS_UnexpectedError;
    update_client_data = 0;
    updated_lobby_id.clear();
    create_update_state nested_update;
    nested_update.lobby = lobby;
    nested_update.local_user = local_user;
    nested_update.open_modification = fn_open_modification;
    nested_update.set_permission = fn_set_permission_level;
    nested_update.update_lobby = fn_update_lobby;
    fn_create_lobby(lobby, &create_options, &nested_update,
                    on_create_lobby_queue_public_update_then_throw);
    CHECK_FALSE(create_fired);
    bool create_callback_threw = false;
#if defined(_WIN32) && defined(_MSC_VER)
    create_callback_threw = tick_observes_structured_exception(fn_tick, platform);
#else
    try {
        fn_tick(platform);
    } catch (const create_callback_exception&) {
        create_callback_threw = true;
    }
#endif
    REQUIRE(create_callback_threw);
    REQUIRE(create_fired);
    REQUIRE(create_result == EOS_EResult::EOS_Success);
    REQUIRE(created_lobby_id == "abi-lobby");
    CHECK(create_client_data == &nested_update);
    CHECK(create_count == 1);
    REQUIRE(nested_update.open_result == EOS_EResult::EOS_Success);
    REQUIRE(nested_update.set_result == EOS_EResult::EOS_Success);
    REQUIRE(nested_update.update_returned);
    REQUIRE(nested_update.modification != 0);
    CHECK_FALSE(update_fired); // never synchronously inside CreateLobby's delegate

    fn_tick(platform);
    REQUIRE(update_fired);
    REQUIRE(update_result == EOS_EResult::EOS_Success);
    CHECK(update_client_data == &nested_update);
    CHECK(updated_lobby_id == created_lobby_id);
    CHECK(update_count == 1);

    EOS_Lobby_CopyLobbyDetailsHandleOptions public_details_options = {};
    public_details_options.ApiVersion = EOS_LOBBY_COPYLOBBYDETAILSHANDLE_API_LATEST;
    public_details_options.LocalUserId = local_user;
    public_details_options.LobbyId = created_lobby_id.c_str();
    EOS_HLobbyDetails public_details = 0;
    REQUIRE(fn_copy_details(lobby, &public_details_options, &public_details) ==
            EOS_EResult::EOS_Success);
    EOS_LobbyDetails_CopyInfoOptions public_info_options = {};
    public_info_options.ApiVersion = EOS_LOBBYDETAILS_COPYINFO_API_LATEST;
    EOS_LobbyDetails_Info* public_info = 0;
    REQUIRE(fn_copy_info(public_details, &public_info_options, &public_info) ==
            EOS_EResult::EOS_Success);
    REQUIRE(public_info != 0);
    CHECK(public_info->PermissionLevel ==
          EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED);
    fn_info_release(public_info);
    fn_details_release(public_details);
    fn_modification_release(nested_update.modification);

    fn_tick(platform);
    fn_tick(platform);
    CHECK(create_count == 1);
    CHECK(update_count == 1);

    EOS_Lobby_CopyLobbyDetailsHandleByInviteIdOptions invite_details_options = {};
    invite_details_options.ApiVersion =
        EOS_LOBBY_COPYLOBBYDETAILSHANDLEBYINVITEID_API_LATEST;
    invite_details_options.InviteId = 0;
    EOS_HLobbyDetails invite_details = reinterpret_cast<EOS_HLobbyDetails>(1);
    CHECK(fn_copy_details_by_invite(lobby, &invite_details_options, &invite_details) ==
          EOS_EResult::EOS_InvalidParameters);
    CHECK((invite_details == 0));

    EOS_Lobby_IsRTCRoomConnectedOptions rtc_connected_options = {};
    rtc_connected_options.ApiVersion = EOS_LOBBY_ISRTCROOMCONNECTED_API_LATEST;
    rtc_connected_options.LocalUserId = local_user;
    EOS_Bool rtc_connected = EOS_TRUE;
    CHECK(fn_is_rtc_room_connected(lobby, &rtc_connected_options, &rtc_connected) ==
          EOS_EResult::EOS_InvalidParameters);
    CHECK(rtc_connected == EOS_FALSE);
    rtc_connected_options.LobbyId = "missing-rtc-lobby";
    rtc_connected = EOS_TRUE;
    CHECK(fn_is_rtc_room_connected(lobby, &rtc_connected_options, &rtc_connected) ==
          EOS_EResult::EOS_NotFound);
    CHECK(rtc_connected == EOS_FALSE);
    rtc_connected_options.LobbyId = created_lobby_id.c_str();
    rtc_connected = EOS_TRUE;
    CHECK(fn_is_rtc_room_connected(lobby, &rtc_connected_options, &rtc_connected) ==
          EOS_EResult::EOS_Disabled);
    CHECK(rtc_connected == EOS_FALSE);
    CHECK(fn_is_rtc_room_connected(lobby, &rtc_connected_options, 0) ==
          EOS_EResult::EOS_InvalidParameters);

    EOS_Lobby_GetRTCRoomNameOptions rtc_name_options = {};
    rtc_name_options.ApiVersion = EOS_LOBBY_GETRTCROOMNAME_API_LATEST;
    rtc_name_options.LobbyId = created_lobby_id.c_str();
    rtc_name_options.LocalUserId = local_user;
    char rtc_name[64] = {};
    uint32_t rtc_name_length = static_cast<uint32_t>(sizeof(rtc_name));
    CHECK(fn_get_rtc_room_name(lobby, &rtc_name_options, rtc_name, &rtc_name_length) ==
          EOS_EResult::EOS_Disabled);

    EOS_Lobby_GetConnectStringOptions connect_string_options = {};
    connect_string_options.ApiVersion = EOS_LOBBY_GETCONNECTSTRING_API_LATEST;
    connect_string_options.LocalUserId = local_user;
    connect_string_options.LobbyId = created_lobby_id.c_str();
    char connect_string[EOS_LOBBY_GETCONNECTSTRING_BUFFER_SIZE] = {};
    uint32_t connect_string_length = static_cast<uint32_t>(sizeof(connect_string));
    CHECK(fn_get_connect_string(lobby, &connect_string_options, 0,
                                &connect_string_length) ==
          EOS_EResult::EOS_InvalidParameters);
    CHECK(fn_get_connect_string(lobby, &connect_string_options, connect_string, 0) ==
          EOS_EResult::EOS_InvalidParameters);
    CHECK(fn_get_connect_string(lobby, &connect_string_options, connect_string,
                                &connect_string_length) ==
          EOS_EResult::EOS_NotImplemented);

    EOS_Lobby_ParseConnectStringOptions parse_connect_options = {};
    parse_connect_options.ApiVersion = EOS_LOBBY_PARSECONNECTSTRING_API_LATEST;
    parse_connect_options.ConnectString = "not-implemented";
    char parsed_lobby_id[EOS_LOBBY_PARSECONNECTSTRING_BUFFER_SIZE] = {};
    uint32_t parsed_lobby_id_length = static_cast<uint32_t>(sizeof(parsed_lobby_id));
    CHECK(fn_parse_connect_string(lobby, &parse_connect_options, 0,
                                  &parsed_lobby_id_length) ==
          EOS_EResult::EOS_InvalidParameters);
    CHECK(fn_parse_connect_string(lobby, &parse_connect_options, parsed_lobby_id, 0) ==
          EOS_EResult::EOS_InvalidParameters);
    CHECK(fn_parse_connect_string(lobby, &parse_connect_options, parsed_lobby_id,
                                  &parsed_lobby_id_length) ==
          EOS_EResult::EOS_NotImplemented);

    EOS_Lobby_UpdateLobbyModificationOptions open_options = {};
    open_options.ApiVersion = EOS_LOBBY_UPDATELOBBYMODIFICATION_API_LATEST;
    open_options.LocalUserId = local_user;
    open_options.LobbyId = created_lobby_id.c_str();
    EOS_HLobbyModification modification = reinterpret_cast<EOS_HLobbyModification>(1);
    CHECK(fn_open_modification(lobby, &open_options, 0) ==
          EOS_EResult::EOS_InvalidParameters);
    CHECK(fn_open_modification(lobby, 0, &modification) ==
          EOS_EResult::EOS_InvalidParameters);
    CHECK((modification == 0));
    open_options.ApiVersion = EOS_LOBBY_UPDATELOBBYMODIFICATION_API_LATEST + 1;
    modification = reinterpret_cast<EOS_HLobbyModification>(1);
    CHECK(fn_open_modification(lobby, &open_options, &modification) ==
          EOS_EResult::EOS_IncompatibleVersion);
    CHECK((modification == 0));
    open_options.ApiVersion = EOS_LOBBY_UPDATELOBBYMODIFICATION_API_LATEST;
    REQUIRE(fn_open_modification(lobby, &open_options, &modification) ==
            EOS_EResult::EOS_Success);
    REQUIRE((modification != 0));

    EOS_LobbyModification_SetBucketIdOptions set_bucket_options = {};
    set_bucket_options.ApiVersion = EOS_LOBBYMODIFICATION_SETBUCKETID_API_LATEST;
    set_bucket_options.BucketId = "abi-updated-bucket";
    REQUIRE(fn_set_bucket_id(modification, &set_bucket_options) ==
            EOS_EResult::EOS_Success);
    EOS_LobbyModification_SetPermissionLevelOptions set_permission_options = {};
    set_permission_options.ApiVersion =
        EOS_LOBBYMODIFICATION_SETPERMISSIONLEVEL_API_LATEST;
    set_permission_options.PermissionLevel =
        EOS_ELobbyPermissionLevel::EOS_LPL_JOINVIAPRESENCE;
    REQUIRE(fn_set_permission_level(modification, &set_permission_options) ==
            EOS_EResult::EOS_Success);
    EOS_LobbyModification_SetMaxMembersOptions set_max_members_options = {};
    set_max_members_options.ApiVersion = EOS_LOBBYMODIFICATION_SETMAXMEMBERS_API_LATEST;
    set_max_members_options.MaxMembers = 6;
    REQUIRE(fn_set_max_members(modification, &set_max_members_options) ==
            EOS_EResult::EOS_Success);
    EOS_LobbyModification_SetInvitesAllowedOptions set_invites_options = {};
    set_invites_options.ApiVersion =
        EOS_LOBBYMODIFICATION_SETINVITESALLOWED_API_LATEST;
    set_invites_options.bInvitesAllowed = EOS_FALSE;
    REQUIRE(fn_set_invites_allowed(modification, &set_invites_options) ==
            EOS_EResult::EOS_Success);
    const uint32_t allowed_platform_ids[] = {EOS_OPT_Epic};
    EOS_LobbyModification_SetAllowedPlatformIdsOptions set_platforms_options = {};
    set_platforms_options.ApiVersion =
        EOS_LOBBYMODIFICATION_SETALLOWEDPLATFORMIDS_API_LATEST;
    set_platforms_options.AllowedPlatformIds = allowed_platform_ids;
    set_platforms_options.AllowedPlatformIdsCount = 1;
    REQUIRE(fn_set_allowed_platform_ids(modification, &set_platforms_options) ==
            EOS_EResult::EOS_Success);

    EOS_Lobby_AttributeData lobby_attribute_data = {};
    lobby_attribute_data.ApiVersion = EOS_LOBBY_ATTRIBUTEDATA_API_LATEST;
    lobby_attribute_data.Key = "mode";
    lobby_attribute_data.Value.AsUtf8 = "monsoon";
    lobby_attribute_data.ValueType = EOS_ELobbyAttributeType::EOS_AT_STRING;
    EOS_LobbyModification_AddAttributeOptions add_attribute_options = {};
    add_attribute_options.ApiVersion = EOS_LOBBYMODIFICATION_ADDATTRIBUTE_API_LATEST;
    add_attribute_options.Attribute = &lobby_attribute_data;
    add_attribute_options.Visibility = EOS_ELobbyAttributeVisibility::EOS_LAT_PUBLIC;
    CHECK(fn_add_attribute(reinterpret_cast<EOS_HLobbyModification>(lobby),
                           &add_attribute_options) == EOS_EResult::EOS_InvalidParameters);
    REQUIRE(fn_add_attribute(modification, &add_attribute_options) ==
            EOS_EResult::EOS_Success);

    EOS_Lobby_AttributeData member_attribute_data = {};
    member_attribute_data.ApiVersion = EOS_LOBBY_ATTRIBUTEDATA_API_LATEST;
    member_attribute_data.Key = "loadout";
    member_attribute_data.Value.AsUtf8 = "commando";
    member_attribute_data.ValueType = EOS_ELobbyAttributeType::EOS_AT_STRING;
    EOS_LobbyModification_AddMemberAttributeOptions add_member_attribute_options = {};
    add_member_attribute_options.ApiVersion =
        EOS_LOBBYMODIFICATION_ADDMEMBERATTRIBUTE_API_LATEST;
    add_member_attribute_options.Attribute = &member_attribute_data;
    add_member_attribute_options.Visibility = EOS_ELobbyAttributeVisibility::EOS_LAT_PUBLIC;
    REQUIRE(fn_add_member_attribute(modification, &add_member_attribute_options) ==
            EOS_EResult::EOS_Success);

    EOS_Lobby_UpdateLobbyOptions update_options = {};
    update_options.ApiVersion = EOS_LOBBY_UPDATELOBBY_API_LATEST;
    update_options.LobbyModificationHandle = modification;
    int update_context = 0;
    update_fired = false;
    update_count = 0;
    update_result = EOS_EResult::EOS_UnexpectedError;
    update_client_data = 0;
    updated_lobby_id.clear();
    fn_update_lobby(lobby, &update_options, &update_context, on_update_lobby);
    CHECK_FALSE(update_fired);
    fn_tick(platform);
    REQUIRE(update_fired);
    REQUIRE(update_result == EOS_EResult::EOS_Success);
    CHECK(update_client_data == &update_context);
    CHECK(updated_lobby_id == created_lobby_id);
    CHECK(update_count == 1);
    fn_tick(platform);
    fn_tick(platform);
    CHECK(update_count == 1);

    const EOS_HLobbyModification stale_modification = modification;
    fn_modification_release(modification);
    CHECK(fn_add_attribute(stale_modification, &add_attribute_options) ==
          EOS_EResult::EOS_InvalidParameters);
    update_fired = false;
    update_count = 0;
    update_result = EOS_EResult::EOS_UnexpectedError;
    update_client_data = 0;
    updated_lobby_id.clear();
    fn_update_lobby(lobby, &update_options, &update_context, on_update_lobby);
    CHECK_FALSE(update_fired);
    fn_tick(platform);
    REQUIRE(update_fired);
    CHECK(update_result == EOS_EResult::EOS_InvalidParameters);
    CHECK(update_client_data == &update_context);
    CHECK(updated_lobby_id.empty());
    CHECK(update_count == 1);
    fn_tick(platform);
    fn_tick(platform);
    CHECK(update_count == 1);
    fn_modification_release(stale_modification); // opaque-handle release is idempotent

    EOS_Lobby_CopyLobbyDetailsHandleOptions details_options = {};
    details_options.ApiVersion = EOS_LOBBY_COPYLOBBYDETAILSHANDLE_API_LATEST;
    details_options.LobbyId = created_lobby_id.c_str();
    details_options.LocalUserId = local_user;
    EOS_HLobbyDetails details = reinterpret_cast<EOS_HLobbyDetails>(1);
    CHECK(fn_copy_details(lobby, &details_options, 0) ==
          EOS_EResult::EOS_InvalidParameters);
    CHECK(fn_copy_details(lobby, 0, &details) == EOS_EResult::EOS_InvalidParameters);
    CHECK((details == 0));
    details_options.ApiVersion = EOS_LOBBY_COPYLOBBYDETAILSHANDLE_API_LATEST + 1;
    details = reinterpret_cast<EOS_HLobbyDetails>(1);
    CHECK(fn_copy_details(lobby, &details_options, &details) ==
          EOS_EResult::EOS_IncompatibleVersion);
    CHECK((details == 0));
    details_options.ApiVersion = EOS_LOBBY_COPYLOBBYDETAILSHANDLE_API_LATEST;
    details = reinterpret_cast<EOS_HLobbyDetails>(1);
    CHECK(fn_copy_details(reinterpret_cast<EOS_HLobby>(platform), &details_options, &details) ==
          EOS_EResult::EOS_InvalidParameters);
    CHECK((details == 0));
    REQUIRE(fn_copy_details(lobby, &details_options, &details) == EOS_EResult::EOS_Success);
    REQUIRE((details != 0));

    EOS_LobbyDetails_GetLobbyOwnerOptions owner_options = {};
    owner_options.ApiVersion = EOS_LOBBYDETAILS_GETLOBBYOWNER_API_LATEST;
    CHECK((fn_get_lobby_owner(details, 0) == 0));
    owner_options.ApiVersion = EOS_LOBBYDETAILS_GETLOBBYOWNER_API_LATEST + 1;
    CHECK((fn_get_lobby_owner(details, &owner_options) == 0));
    owner_options.ApiVersion = EOS_LOBBYDETAILS_GETLOBBYOWNER_API_LATEST;
    CHECK((fn_get_lobby_owner(
               reinterpret_cast<EOS_HLobbyDetails>(stale_modification), &owner_options) == 0));
    CHECK((fn_get_lobby_owner(details, &owner_options) == local_user));

    EOS_LobbyDetails_CopyInfoOptions info_options = {};
    info_options.ApiVersion = EOS_LOBBYDETAILS_COPYINFO_API_LATEST;
    EOS_LobbyDetails_Info* info = reinterpret_cast<EOS_LobbyDetails_Info*>(1);
    CHECK(fn_copy_info(details, &info_options, 0) == EOS_EResult::EOS_InvalidParameters);
    CHECK(fn_copy_info(details, 0, &info) == EOS_EResult::EOS_InvalidParameters);
    CHECK((info == 0));
    info_options.ApiVersion = EOS_LOBBYDETAILS_COPYINFO_API_LATEST + 1;
    info = reinterpret_cast<EOS_LobbyDetails_Info*>(1);
    CHECK(fn_copy_info(details, &info_options, &info) == EOS_EResult::EOS_IncompatibleVersion);
    CHECK((info == 0));
    info_options.ApiVersion = EOS_LOBBYDETAILS_COPYINFO_API_LATEST;
    REQUIRE(fn_copy_info(details, &info_options, &info) == EOS_EResult::EOS_Success);
    REQUIRE((info != 0));
    CHECK(info->ApiVersion == EOS_LOBBYDETAILS_INFO_API_LATEST);
    CHECK(std::string(info->LobbyId) == created_lobby_id);
    CHECK((info->LobbyOwnerUserId == local_user));
    CHECK(info->PermissionLevel == EOS_ELobbyPermissionLevel::EOS_LPL_JOINVIAPRESENCE);
    CHECK(info->MaxMembers == 6);
    CHECK(info->AvailableSlots == 5);
    CHECK(info->bAllowInvites == EOS_FALSE);
    REQUIRE((info->BucketId != 0));
    CHECK(std::string(info->BucketId) == "abi-updated-bucket");
    CHECK(info->bAllowHostMigration == EOS_FALSE);
    CHECK(info->bRTCRoomEnabled == EOS_FALSE);
    CHECK(info->bAllowJoinById == EOS_FALSE);
    CHECK(info->bRejoinAfterKickRequiresInvite == EOS_FALSE);
    CHECK(info->bPresenceEnabled == EOS_FALSE);
    CHECK((info->AllowedPlatformIds == 0));
    CHECK(info->AllowedPlatformIdsCount == 0);
    fn_info_release(info);

    EOS_LobbyDetails_GetAttributeCountOptions attribute_count_options = {};
    attribute_count_options.ApiVersion = EOS_LOBBYDETAILS_GETATTRIBUTECOUNT_API_LATEST;
    REQUIRE(fn_attribute_count(details, &attribute_count_options) == 1);

    EOS_LobbyDetails_CopyAttributeByIndexOptions by_index_options = {};
    by_index_options.ApiVersion = EOS_LOBBYDETAILS_COPYATTRIBUTEBYINDEX_API_LATEST;
    EOS_Lobby_Attribute* copied_attribute = reinterpret_cast<EOS_Lobby_Attribute*>(1);
    by_index_options.ApiVersion = EOS_LOBBYDETAILS_COPYATTRIBUTEBYINDEX_API_LATEST + 1;
    CHECK(fn_copy_attribute_by_index(details, &by_index_options, &copied_attribute) ==
          EOS_EResult::EOS_IncompatibleVersion);
    CHECK((copied_attribute == 0));
    by_index_options.ApiVersion = EOS_LOBBYDETAILS_COPYATTRIBUTEBYINDEX_API_LATEST;
    REQUIRE(fn_copy_attribute_by_index(details, &by_index_options, &copied_attribute) ==
            EOS_EResult::EOS_Success);
    REQUIRE((copied_attribute != 0));
    REQUIRE((copied_attribute->Data != 0));
    CHECK(copied_attribute->ApiVersion == EOS_LOBBY_ATTRIBUTE_API_LATEST);
    CHECK(copied_attribute->Data->ApiVersion == EOS_LOBBY_ATTRIBUTEDATA_API_LATEST);
    CHECK(std::string(copied_attribute->Data->Key) == "mode");
    CHECK(std::string(copied_attribute->Data->Value.AsUtf8) == "monsoon");
    CHECK(copied_attribute->Data->ValueType == EOS_ELobbyAttributeType::EOS_AT_STRING);
    CHECK(copied_attribute->Visibility == EOS_ELobbyAttributeVisibility::EOS_LAT_PUBLIC);
    fn_attribute_release(copied_attribute);

    EOS_LobbyDetails_CopyAttributeByKeyOptions by_key_options = {};
    by_key_options.ApiVersion = EOS_LOBBYDETAILS_COPYATTRIBUTEBYKEY_API_LATEST;
    by_key_options.AttrKey = "mode";
    copied_attribute = 0;
    REQUIRE(fn_copy_attribute_by_key(details, &by_key_options, &copied_attribute) ==
            EOS_EResult::EOS_Success);
    REQUIRE((copied_attribute != 0));
    REQUIRE((copied_attribute->Data != 0));
    CHECK(copied_attribute->ApiVersion == EOS_LOBBY_ATTRIBUTE_API_LATEST);
    CHECK(copied_attribute->Data->ApiVersion == EOS_LOBBY_ATTRIBUTEDATA_API_LATEST);
    CHECK(copied_attribute->Data->ValueType == EOS_ELobbyAttributeType::EOS_AT_STRING);
    CHECK(std::string(copied_attribute->Data->Value.AsUtf8) == "monsoon");
    CHECK(copied_attribute->Visibility == EOS_ELobbyAttributeVisibility::EOS_LAT_PUBLIC);
    fn_attribute_release(copied_attribute);

    EOS_LobbyDetails_CopyMemberInfoOptions member_info_options = {};
    member_info_options.ApiVersion = EOS_LOBBYDETAILS_COPYMEMBERINFO_API_LATEST;
    member_info_options.TargetUserId = local_user;
    EOS_LobbyDetails_MemberInfo* member_info =
        reinterpret_cast<EOS_LobbyDetails_MemberInfo*>(1);
    member_info_options.ApiVersion = EOS_LOBBYDETAILS_COPYMEMBERINFO_API_LATEST + 1;
    CHECK(fn_copy_member_info(details, &member_info_options, &member_info) ==
          EOS_EResult::EOS_IncompatibleVersion);
    CHECK((member_info == 0));
    member_info_options.ApiVersion = EOS_LOBBYDETAILS_COPYMEMBERINFO_API_LATEST;
    REQUIRE(fn_copy_member_info(details, &member_info_options, &member_info) ==
            EOS_EResult::EOS_Success);
    REQUIRE((member_info != 0));
    CHECK(member_info->ApiVersion == EOS_LOBBYDETAILS_MEMBERINFO_API_LATEST);
    CHECK((member_info->UserId == local_user));
    CHECK(member_info->Platform == EOS_OPT_Unknown);
    CHECK(member_info->bAllowsCrossplay == EOS_TRUE);
    fn_member_info_release(member_info);

    EOS_LobbyDetails_GetMemberAttributeCountOptions member_attribute_count_options = {};
    member_attribute_count_options.ApiVersion =
        EOS_LOBBYDETAILS_GETMEMBERATTRIBUTECOUNT_API_LATEST;
    member_attribute_count_options.TargetUserId = local_user;
    REQUIRE(fn_member_attribute_count(details, &member_attribute_count_options) == 1);

    EOS_LobbyDetails_CopyMemberAttributeByIndexOptions member_by_index_options = {};
    member_by_index_options.ApiVersion =
        EOS_LOBBYDETAILS_COPYMEMBERATTRIBUTEBYINDEX_API_LATEST;
    member_by_index_options.TargetUserId = local_user;
    copied_attribute = 0;
    REQUIRE(fn_copy_member_attribute_by_index(details, &member_by_index_options,
                                               &copied_attribute) ==
            EOS_EResult::EOS_Success);
    REQUIRE((copied_attribute != 0));
    REQUIRE((copied_attribute->Data != 0));
    CHECK(copied_attribute->ApiVersion == EOS_LOBBY_ATTRIBUTE_API_LATEST);
    CHECK(copied_attribute->Data->ApiVersion == EOS_LOBBY_ATTRIBUTEDATA_API_LATEST);
    CHECK(std::string(copied_attribute->Data->Key) == "loadout");
    CHECK(std::string(copied_attribute->Data->Value.AsUtf8) == "commando");
    CHECK(copied_attribute->Data->ValueType == EOS_ELobbyAttributeType::EOS_AT_STRING);
    CHECK(copied_attribute->Visibility == EOS_ELobbyAttributeVisibility::EOS_LAT_PUBLIC);
    fn_attribute_release(copied_attribute);

    EOS_LobbyDetails_CopyMemberAttributeByKeyOptions member_by_key_options = {};
    member_by_key_options.ApiVersion = EOS_LOBBYDETAILS_COPYMEMBERATTRIBUTEBYKEY_API_LATEST;
    member_by_key_options.TargetUserId = local_user;
    member_by_key_options.AttrKey = "loadout";
    copied_attribute = 0;
    REQUIRE(fn_copy_member_attribute_by_key(details, &member_by_key_options,
                                             &copied_attribute) ==
            EOS_EResult::EOS_Success);
    REQUIRE((copied_attribute != 0));
    REQUIRE((copied_attribute->Data != 0));
    CHECK(copied_attribute->ApiVersion == EOS_LOBBY_ATTRIBUTE_API_LATEST);
    CHECK(copied_attribute->Data->ApiVersion == EOS_LOBBY_ATTRIBUTEDATA_API_LATEST);
    CHECK(copied_attribute->Data->ValueType == EOS_ELobbyAttributeType::EOS_AT_STRING);
    CHECK(std::string(copied_attribute->Data->Value.AsUtf8) == "commando");
    CHECK(copied_attribute->Visibility == EOS_ELobbyAttributeVisibility::EOS_LAT_PUBLIC);
    fn_attribute_release(copied_attribute);

    // Exercise the removal wrappers through the DLL, restore public discoverability, and prove a
    // fresh details snapshot observes only the committed deltas. The original details handle
    // remains alive below to retain its independent snapshot/lifetime coverage.
    EOS_HLobbyModification cleanup_modification = 0;
    REQUIRE(fn_open_modification(lobby, &open_options, &cleanup_modification) ==
            EOS_EResult::EOS_Success);
    REQUIRE((cleanup_modification != 0));
    EOS_LobbyModification_RemoveAttributeOptions remove_attribute_options = {};
    remove_attribute_options.ApiVersion = EOS_LOBBYMODIFICATION_REMOVEATTRIBUTE_API_LATEST;
    remove_attribute_options.Key = "mode";
    REQUIRE(fn_remove_attribute(cleanup_modification, &remove_attribute_options) ==
            EOS_EResult::EOS_Success);
    EOS_LobbyModification_RemoveMemberAttributeOptions remove_member_attribute_options = {};
    remove_member_attribute_options.ApiVersion =
        EOS_LOBBYMODIFICATION_REMOVEMEMBERATTRIBUTE_API_LATEST;
    remove_member_attribute_options.Key = "loadout";
    REQUIRE(fn_remove_member_attribute(cleanup_modification,
                                       &remove_member_attribute_options) ==
            EOS_EResult::EOS_Success);
    set_permission_options.PermissionLevel =
        EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED;
    REQUIRE(fn_set_permission_level(cleanup_modification, &set_permission_options) ==
            EOS_EResult::EOS_Success);

    update_options.LobbyModificationHandle = cleanup_modification;
    update_fired = false;
    update_count = 0;
    update_result = EOS_EResult::EOS_UnexpectedError;
    update_client_data = 0;
    updated_lobby_id.clear();
    fn_update_lobby(lobby, &update_options, &update_context, on_update_lobby);
    CHECK_FALSE(update_fired);
    fn_tick(platform);
    REQUIRE(update_fired);
    REQUIRE(update_result == EOS_EResult::EOS_Success);
    CHECK(update_client_data == &update_context);
    CHECK(updated_lobby_id == created_lobby_id);
    CHECK(update_count == 1);
    fn_modification_release(cleanup_modification);

    EOS_HLobbyDetails cleaned_details = 0;
    REQUIRE(fn_copy_details(lobby, &details_options, &cleaned_details) ==
            EOS_EResult::EOS_Success);
    REQUIRE((cleaned_details != 0));
    CHECK(fn_attribute_count(cleaned_details, &attribute_count_options) == 0);
    CHECK(fn_member_attribute_count(cleaned_details, &member_attribute_count_options) == 0);
    copied_attribute = reinterpret_cast<EOS_Lobby_Attribute*>(1);
    CHECK(fn_copy_attribute_by_key(cleaned_details, &by_key_options, &copied_attribute) ==
          EOS_EResult::EOS_NotFound);
    CHECK((copied_attribute == 0));
    copied_attribute = reinterpret_cast<EOS_Lobby_Attribute*>(1);
    CHECK(fn_copy_member_attribute_by_key(cleaned_details, &member_by_key_options,
                                          &copied_attribute) ==
          EOS_EResult::EOS_NotFound);
    CHECK((copied_attribute == 0));
    info = 0;
    REQUIRE(fn_copy_info(cleaned_details, &info_options, &info) ==
            EOS_EResult::EOS_Success);
    REQUIRE((info != 0));
    CHECK(info->PermissionLevel == EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED);
    CHECK(info->MaxMembers == 6);
    CHECK(info->bAllowInvites == EOS_FALSE);
    CHECK(std::string(info->BucketId) == "abi-updated-bucket");
    CHECK((info->AllowedPlatformIds == 0));
    CHECK(info->AllowedPlatformIdsCount == 0);
    fn_info_release(info);
    fn_details_release(cleaned_details);

    // A search sub-handle crosses the actual DLL boundary, completes on Tick, owns a result
    // details handle independently, and invalidates safely when released.
    EOS_Lobby_CreateLobbySearchOptions create_search_options = {};
    create_search_options.ApiVersion = EOS_LOBBY_CREATELOBBYSEARCH_API_LATEST;
    create_search_options.MaxResults = 10;
    EOS_HLobbySearch search = reinterpret_cast<EOS_HLobbySearch>(1);
    CHECK(fn_create_search(lobby, &create_search_options, 0) ==
          EOS_EResult::EOS_InvalidParameters);
    CHECK(fn_create_search(lobby, 0, &search) == EOS_EResult::EOS_InvalidParameters);
    CHECK((search == 0));
    create_search_options.ApiVersion = EOS_LOBBY_CREATELOBBYSEARCH_API_LATEST + 1;
    search = reinterpret_cast<EOS_HLobbySearch>(1);
    CHECK(fn_create_search(lobby, &create_search_options, &search) ==
          EOS_EResult::EOS_IncompatibleVersion);
    CHECK((search == 0));
    create_search_options.ApiVersion = EOS_LOBBY_CREATELOBBYSEARCH_API_LATEST;
    REQUIRE(fn_create_search(lobby, &create_search_options, &search) ==
            EOS_EResult::EOS_Success);
    REQUIRE((search != 0));

    EOS_LobbySearch_SetMaxResultsOptions search_max_options = {};
    search_max_options.ApiVersion = EOS_LOBBYSEARCH_SETMAXRESULTS_API_LATEST;
    search_max_options.MaxResults = 1;
    REQUIRE(fn_search_set_max_results(search, &search_max_options) ==
            EOS_EResult::EOS_Success);
    EOS_Lobby_AttributeData search_bucket_data = {};
    search_bucket_data.ApiVersion = EOS_LOBBY_ATTRIBUTEDATA_API_LATEST;
    search_bucket_data.Key = EOS_LOBBY_SEARCH_BUCKET_ID;
    search_bucket_data.Value.AsUtf8 = "abi-updated-bucket";
    search_bucket_data.ValueType = EOS_ELobbyAttributeType::EOS_AT_STRING;
    EOS_LobbySearch_SetParameterOptions search_parameter_options = {};
    search_parameter_options.ApiVersion = EOS_LOBBYSEARCH_SETPARAMETER_API_LATEST;
    search_parameter_options.Parameter = &search_bucket_data;
    search_parameter_options.ComparisonOp = EOS_EComparisonOp::EOS_CO_EQUAL;
    REQUIRE(fn_search_set_parameter(search, &search_parameter_options) ==
            EOS_EResult::EOS_Success);

    EOS_LobbySearch_SetLobbyIdOptions search_id_options = {};
    search_id_options.ApiVersion = EOS_LOBBYSEARCH_SETLOBBYID_API_LATEST;
    search_id_options.LobbyId = created_lobby_id.c_str();
    search_id_options.ApiVersion = EOS_LOBBYSEARCH_SETLOBBYID_API_LATEST + 1;
    CHECK(fn_search_set_lobby_id(search, &search_id_options) ==
          EOS_EResult::EOS_IncompatibleVersion);
    search_id_options.ApiVersion = EOS_LOBBYSEARCH_SETLOBBYID_API_LATEST;

    // ProductUserId is an opaque registry-owned handle. A fabricated non-null address must be
    // rejected at every Lobby ABI ingress without being dereferenced, including zero-return APIs.
    EOS_ProductUserId fabricated_user = reinterpret_cast<EOS_ProductUserId>(
        static_cast<std::uintptr_t>(1));

    EOS_Lobby_UpdateLobbyModificationOptions fabricated_open_options = {};
    fabricated_open_options.ApiVersion = EOS_LOBBY_UPDATELOBBYMODIFICATION_API_LATEST;
    fabricated_open_options.LocalUserId = fabricated_user;
    fabricated_open_options.LobbyId = created_lobby_id.c_str();
    EOS_HLobbyModification fabricated_modification =
        reinterpret_cast<EOS_HLobbyModification>(static_cast<std::uintptr_t>(1));
    CHECK(fn_open_modification(lobby, &fabricated_open_options, &fabricated_modification) ==
          EOS_EResult::EOS_InvalidParameters);
    CHECK((fabricated_modification == 0));

    EOS_Lobby_CopyLobbyDetailsHandleOptions fabricated_details_options = {};
    fabricated_details_options.ApiVersion = EOS_LOBBY_COPYLOBBYDETAILSHANDLE_API_LATEST;
    fabricated_details_options.LocalUserId = fabricated_user;
    fabricated_details_options.LobbyId = created_lobby_id.c_str();
    EOS_HLobbyDetails fabricated_details =
        reinterpret_cast<EOS_HLobbyDetails>(static_cast<std::uintptr_t>(1));
    CHECK(fn_copy_details(lobby, &fabricated_details_options, &fabricated_details) ==
          EOS_EResult::EOS_InvalidParameters);
    CHECK((fabricated_details == 0));

    EOS_Lobby_GetRTCRoomNameOptions fabricated_rtc_name_options = {};
    fabricated_rtc_name_options.ApiVersion = EOS_LOBBY_GETRTCROOMNAME_API_LATEST;
    fabricated_rtc_name_options.LocalUserId = fabricated_user;
    fabricated_rtc_name_options.LobbyId = created_lobby_id.c_str();
    char fabricated_rtc_name[32] = {};
    uint32_t fabricated_rtc_name_length =
        static_cast<uint32_t>(sizeof(fabricated_rtc_name));
    CHECK(fn_get_rtc_room_name(lobby, &fabricated_rtc_name_options,
                               fabricated_rtc_name, &fabricated_rtc_name_length) ==
          EOS_EResult::EOS_InvalidParameters);

    EOS_Lobby_IsRTCRoomConnectedOptions fabricated_connected_options = {};
    fabricated_connected_options.ApiVersion = EOS_LOBBY_ISRTCROOMCONNECTED_API_LATEST;
    fabricated_connected_options.LocalUserId = fabricated_user;
    fabricated_connected_options.LobbyId = created_lobby_id.c_str();
    EOS_Bool fabricated_connected = EOS_TRUE;
    CHECK(fn_is_rtc_room_connected(lobby, &fabricated_connected_options,
                                   &fabricated_connected) ==
          EOS_EResult::EOS_InvalidParameters);
    CHECK(fabricated_connected == EOS_FALSE);

    EOS_Lobby_GetConnectStringOptions fabricated_connect_options = {};
    fabricated_connect_options.ApiVersion = EOS_LOBBY_GETCONNECTSTRING_API_LATEST;
    fabricated_connect_options.LocalUserId = fabricated_user;
    fabricated_connect_options.LobbyId = created_lobby_id.c_str();
    char fabricated_connect_string[EOS_LOBBY_GETCONNECTSTRING_BUFFER_SIZE] = {};
    uint32_t fabricated_connect_length =
        static_cast<uint32_t>(sizeof(fabricated_connect_string));
    CHECK(fn_get_connect_string(lobby, &fabricated_connect_options,
                                fabricated_connect_string, &fabricated_connect_length) ==
          EOS_EResult::EOS_InvalidParameters);

    EOS_Lobby_GetInviteCountOptions fabricated_invite_count_options = {};
    fabricated_invite_count_options.ApiVersion = EOS_LOBBY_GETINVITECOUNT_API_LATEST;
    fabricated_invite_count_options.LocalUserId = fabricated_user;
    CHECK(fn_get_invite_count(lobby, &fabricated_invite_count_options) == 0);

    EOS_Lobby_GetInviteIdByIndexOptions fabricated_invite_id_options = {};
    fabricated_invite_id_options.ApiVersion = EOS_LOBBY_GETINVITEIDBYINDEX_API_LATEST;
    fabricated_invite_id_options.LocalUserId = fabricated_user;
    char fabricated_invite_id[32] = {};
    int32_t fabricated_invite_id_length =
        static_cast<int32_t>(sizeof(fabricated_invite_id));
    CHECK(fn_get_invite_id_by_index(lobby, &fabricated_invite_id_options,
                                    fabricated_invite_id,
                                    &fabricated_invite_id_length) ==
          EOS_EResult::EOS_InvalidParameters);

    EOS_LobbySearch_SetTargetUserIdOptions fabricated_target_options = {};
    fabricated_target_options.ApiVersion = EOS_LOBBYSEARCH_SETTARGETUSERID_API_LATEST;
    fabricated_target_options.TargetUserId = fabricated_user;
    CHECK(fn_search_set_target_user(search, &fabricated_target_options) ==
          EOS_EResult::EOS_InvalidParameters);

    EOS_LobbyDetails_CopyMemberInfoOptions fabricated_member_info_options = {};
    fabricated_member_info_options.ApiVersion = EOS_LOBBYDETAILS_COPYMEMBERINFO_API_LATEST;
    fabricated_member_info_options.TargetUserId = fabricated_user;
    EOS_LobbyDetails_MemberInfo* fabricated_member_info =
        reinterpret_cast<EOS_LobbyDetails_MemberInfo*>(static_cast<std::uintptr_t>(1));
    CHECK(fn_copy_member_info(details, &fabricated_member_info_options,
                              &fabricated_member_info) ==
          EOS_EResult::EOS_InvalidParameters);
    CHECK((fabricated_member_info == 0));

    EOS_LobbyDetails_GetMemberAttributeCountOptions fabricated_member_count_options = {};
    fabricated_member_count_options.ApiVersion =
        EOS_LOBBYDETAILS_GETMEMBERATTRIBUTECOUNT_API_LATEST;
    fabricated_member_count_options.TargetUserId = fabricated_user;
    CHECK(fn_member_attribute_count(details, &fabricated_member_count_options) == 0);

    EOS_LobbyDetails_CopyMemberAttributeByIndexOptions fabricated_member_index_options = {};
    fabricated_member_index_options.ApiVersion =
        EOS_LOBBYDETAILS_COPYMEMBERATTRIBUTEBYINDEX_API_LATEST;
    fabricated_member_index_options.TargetUserId = fabricated_user;
    EOS_Lobby_Attribute* fabricated_attribute =
        reinterpret_cast<EOS_Lobby_Attribute*>(static_cast<std::uintptr_t>(1));
    CHECK(fn_copy_member_attribute_by_index(details, &fabricated_member_index_options,
                                             &fabricated_attribute) ==
          EOS_EResult::EOS_InvalidParameters);
    CHECK((fabricated_attribute == 0));

    EOS_LobbyDetails_CopyMemberAttributeByKeyOptions fabricated_member_key_options = {};
    fabricated_member_key_options.ApiVersion =
        EOS_LOBBYDETAILS_COPYMEMBERATTRIBUTEBYKEY_API_LATEST;
    fabricated_member_key_options.TargetUserId = fabricated_user;
    fabricated_member_key_options.AttrKey = "loadout";
    fabricated_attribute =
        reinterpret_cast<EOS_Lobby_Attribute*>(static_cast<std::uintptr_t>(1));
    CHECK(fn_copy_member_attribute_by_key(details, &fabricated_member_key_options,
                                           &fabricated_attribute) ==
          EOS_EResult::EOS_InvalidParameters);
    CHECK((fabricated_attribute == 0));

    int puid_context = 0;
    const auto expect_invalid_puid_callback = [&]() {
        CHECK(puid_callback_count == 0);
        fn_tick(platform);
        REQUIRE(puid_callback_count == 1);
        CHECK(puid_callback_result == EOS_EResult::EOS_InvalidParameters);
        CHECK(puid_callback_client_data == &puid_context);
        fn_tick(platform);
        CHECK(puid_callback_count == 1);
    };

    EOS_Lobby_CreateLobbyOptions fabricated_create_options = {};
    fabricated_create_options.ApiVersion = EOS_LOBBY_CREATELOBBY_API_LATEST;
    fabricated_create_options.LocalUserId = fabricated_user;
    fabricated_create_options.MaxLobbyMembers = 4;
    fabricated_create_options.PermissionLevel =
        EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED;
    fabricated_create_options.BucketId = "fabricated";
    reset_puid_callback();
    fn_create_lobby(lobby, &fabricated_create_options, &puid_context, on_puid_create);
    expect_invalid_puid_callback();

    EOS_Lobby_DestroyLobbyOptions fabricated_destroy_options = {};
    fabricated_destroy_options.ApiVersion = EOS_LOBBY_DESTROYLOBBY_API_LATEST;
    fabricated_destroy_options.LocalUserId = fabricated_user;
    fabricated_destroy_options.LobbyId = created_lobby_id.c_str();
    reset_puid_callback();
    fn_destroy_lobby(lobby, &fabricated_destroy_options, &puid_context, on_puid_destroy);
    expect_invalid_puid_callback();

    EOS_Lobby_LeaveLobbyOptions fabricated_leave_options = {};
    fabricated_leave_options.ApiVersion = EOS_LOBBY_LEAVELOBBY_API_LATEST;
    fabricated_leave_options.LocalUserId = fabricated_user;
    fabricated_leave_options.LobbyId = created_lobby_id.c_str();
    reset_puid_callback();
    fn_leave_lobby(lobby, &fabricated_leave_options, &puid_context, on_puid_leave);
    expect_invalid_puid_callback();

    EOS_Lobby_JoinLobbyOptions fabricated_join_options = {};
    fabricated_join_options.ApiVersion = EOS_LOBBY_JOINLOBBY_API_LATEST;
    fabricated_join_options.LobbyDetailsHandle = details;
    fabricated_join_options.LocalUserId = fabricated_user;
    reset_puid_callback();
    fn_join_lobby(lobby, &fabricated_join_options, &puid_context, on_puid_join);
    expect_invalid_puid_callback();

    EOS_Lobby_JoinLobbyByIdOptions fabricated_join_by_id_options = {};
    fabricated_join_by_id_options.ApiVersion = EOS_LOBBY_JOINLOBBYBYID_API_LATEST;
    fabricated_join_by_id_options.LobbyId = created_lobby_id.c_str();
    fabricated_join_by_id_options.LocalUserId = fabricated_user;
    reset_puid_callback();
    fn_join_lobby_by_id(lobby, &fabricated_join_by_id_options, &puid_context,
                        on_puid_join_by_id);
    expect_invalid_puid_callback();

    EOS_Lobby_PromoteMemberOptions fabricated_promote_options = {};
    fabricated_promote_options.ApiVersion = EOS_LOBBY_PROMOTEMEMBER_API_LATEST;
    fabricated_promote_options.LobbyId = created_lobby_id.c_str();
    fabricated_promote_options.LocalUserId = local_user;
    fabricated_promote_options.TargetUserId = fabricated_user;
    reset_puid_callback();
    fn_promote_member(lobby, &fabricated_promote_options, &puid_context, on_puid_promote);
    expect_invalid_puid_callback();

    EOS_Lobby_KickMemberOptions fabricated_kick_options = {};
    fabricated_kick_options.ApiVersion = EOS_LOBBY_KICKMEMBER_API_LATEST;
    fabricated_kick_options.LobbyId = created_lobby_id.c_str();
    fabricated_kick_options.LocalUserId = local_user;
    fabricated_kick_options.TargetUserId = fabricated_user;
    reset_puid_callback();
    fn_kick_member(lobby, &fabricated_kick_options, &puid_context, on_puid_kick);
    expect_invalid_puid_callback();

    EOS_Lobby_HardMuteMemberOptions fabricated_mute_options = {};
    fabricated_mute_options.ApiVersion = EOS_LOBBY_HARDMUTEMEMBER_API_LATEST;
    fabricated_mute_options.LobbyId = created_lobby_id.c_str();
    fabricated_mute_options.LocalUserId = local_user;
    fabricated_mute_options.TargetUserId = fabricated_user;
    reset_puid_callback();
    fn_hard_mute_member(lobby, &fabricated_mute_options, &puid_context,
                        on_puid_hard_mute);
    expect_invalid_puid_callback();

    EOS_Lobby_JoinRTCRoomOptions fabricated_join_rtc_options = {};
    fabricated_join_rtc_options.ApiVersion = EOS_LOBBY_JOINRTCROOM_API_LATEST;
    fabricated_join_rtc_options.LobbyId = created_lobby_id.c_str();
    fabricated_join_rtc_options.LocalUserId = fabricated_user;
    reset_puid_callback();
    fn_join_rtc_room(lobby, &fabricated_join_rtc_options, &puid_context,
                     on_puid_join_rtc);
    expect_invalid_puid_callback();

    EOS_Lobby_LeaveRTCRoomOptions fabricated_leave_rtc_options = {};
    fabricated_leave_rtc_options.ApiVersion = EOS_LOBBY_LEAVERTCROOM_API_LATEST;
    fabricated_leave_rtc_options.LobbyId = created_lobby_id.c_str();
    fabricated_leave_rtc_options.LocalUserId = fabricated_user;
    reset_puid_callback();
    fn_leave_rtc_room(lobby, &fabricated_leave_rtc_options, &puid_context,
                      on_puid_leave_rtc);
    expect_invalid_puid_callback();

    EOS_Lobby_QueryInvitesOptions fabricated_query_options = {};
    fabricated_query_options.ApiVersion = EOS_LOBBY_QUERYINVITES_API_LATEST;
    fabricated_query_options.LocalUserId = fabricated_user;
    reset_puid_callback();
    fn_query_invites(lobby, &fabricated_query_options, &puid_context,
                     on_puid_query_invites);
    expect_invalid_puid_callback();

    EOS_Lobby_RejectInviteOptions fabricated_reject_options = {};
    fabricated_reject_options.ApiVersion = EOS_LOBBY_REJECTINVITE_API_LATEST;
    fabricated_reject_options.InviteId = "fabricated-invite";
    fabricated_reject_options.LocalUserId = fabricated_user;
    reset_puid_callback();
    fn_reject_invite(lobby, &fabricated_reject_options, &puid_context,
                     on_puid_reject_invite);
    expect_invalid_puid_callback();

    EOS_Lobby_SendInviteOptions fabricated_send_options = {};
    fabricated_send_options.ApiVersion = EOS_LOBBY_SENDINVITE_API_LATEST;
    fabricated_send_options.LobbyId = created_lobby_id.c_str();
    fabricated_send_options.LocalUserId = local_user;
    fabricated_send_options.TargetUserId = fabricated_user;
    reset_puid_callback();
    fn_send_invite(lobby, &fabricated_send_options, &puid_context, on_puid_send_invite);
    expect_invalid_puid_callback();

    EOS_LobbySearch_FindOptions fabricated_find_options = {};
    fabricated_find_options.ApiVersion = EOS_LOBBYSEARCH_FIND_API_LATEST;
    fabricated_find_options.LocalUserId = fabricated_user;
    reset_puid_callback();
    fn_search_find(search, &fabricated_find_options, &puid_context, on_puid_find);
    expect_invalid_puid_callback();

    EOS_LobbySearch_FindOptions find_options = {};
    find_options.ApiVersion = EOS_LOBBYSEARCH_FIND_API_LATEST;
    find_options.LocalUserId = local_user;
    int find_context = 0;
    find_options.ApiVersion = EOS_LOBBYSEARCH_FIND_API_LATEST + 1;
    find_fired = false;
    find_count = 0;
    find_result = EOS_EResult::EOS_UnexpectedError;
    find_client_data = 0;
    fn_search_find(search, &find_options, &find_context, on_find_lobby);
    CHECK_FALSE(find_fired);
    fn_tick(platform);
    REQUIRE(find_fired);
    CHECK(find_result == EOS_EResult::EOS_IncompatibleVersion);
    CHECK(find_client_data == &find_context);
    CHECK(find_count == 1);
    fn_tick(platform);
    fn_tick(platform);
    CHECK(find_count == 1);
    find_options.ApiVersion = EOS_LOBBYSEARCH_FIND_API_LATEST;
    find_fired = false;
    find_count = 0;
    find_result = EOS_EResult::EOS_UnexpectedError;
    find_client_data = 0;
    fn_search_find(search, &find_options, &find_context, on_find_lobby);
    CHECK_FALSE(find_fired);
    fn_tick(platform);
    REQUIRE(find_fired);
    REQUIRE(find_result == EOS_EResult::EOS_Success);
    CHECK(find_client_data == &find_context);
    CHECK(find_count == 1);
    fn_tick(platform);
    fn_tick(platform);
    CHECK(find_count == 1);

    EOS_LobbySearch_GetSearchResultCountOptions search_count_options = {};
    search_count_options.ApiVersion = EOS_LOBBYSEARCH_GETSEARCHRESULTCOUNT_API_LATEST;
    REQUIRE(fn_search_result_count(search, &search_count_options) == 1);

    EOS_LobbySearch_RemoveParameterOptions remove_parameter_options = {};
    remove_parameter_options.ApiVersion = EOS_LOBBYSEARCH_REMOVEPARAMETER_API_LATEST;
    remove_parameter_options.Key = EOS_LOBBY_SEARCH_BUCKET_ID;
    remove_parameter_options.ComparisonOp = EOS_EComparisonOp::EOS_CO_NOTEQUAL;
    CHECK(fn_search_remove_parameter(search, &remove_parameter_options) ==
          EOS_EResult::EOS_NotFound);
    remove_parameter_options.ComparisonOp = EOS_EComparisonOp::EOS_CO_EQUAL;
    REQUIRE(fn_search_remove_parameter(search, &remove_parameter_options) ==
            EOS_EResult::EOS_Success);
    CHECK(fn_search_remove_parameter(search, &remove_parameter_options) ==
          EOS_EResult::EOS_NotFound);
    REQUIRE(fn_search_set_lobby_id(search, &search_id_options) ==
            EOS_EResult::EOS_Success);

    // A successful exact-ID Find proves RemoveParameter changed the query; retaining both modes
    // would complete with EOS_InvalidParameters instead.
    find_fired = false;
    find_count = 0;
    find_result = EOS_EResult::EOS_UnexpectedError;
    find_client_data = 0;
    fn_search_find(search, &find_options, &find_context, on_find_lobby);
    CHECK_FALSE(find_fired);
    fn_tick(platform);
    REQUIRE(find_fired);
    REQUIRE(find_result == EOS_EResult::EOS_Success);
    CHECK(find_client_data == &find_context);
    CHECK(find_count == 1);
    REQUIRE(fn_search_result_count(search, &search_count_options) == 1);

    EOS_LobbySearch_CopySearchResultByIndexOptions copy_search_options = {};
    copy_search_options.ApiVersion = EOS_LOBBYSEARCH_COPYSEARCHRESULTBYINDEX_API_LATEST;
    EOS_HLobbyDetails search_details = reinterpret_cast<EOS_HLobbyDetails>(1);
    copy_search_options.ApiVersion = EOS_LOBBYSEARCH_COPYSEARCHRESULTBYINDEX_API_LATEST + 1;
    CHECK(fn_search_copy_result(search, &copy_search_options, &search_details) ==
          EOS_EResult::EOS_IncompatibleVersion);
    CHECK((search_details == 0));
    copy_search_options.ApiVersion = EOS_LOBBYSEARCH_COPYSEARCHRESULTBYINDEX_API_LATEST;
    REQUIRE(fn_search_copy_result(search, &copy_search_options, &search_details) ==
            EOS_EResult::EOS_Success);
    REQUIRE((search_details != 0));

    const EOS_HLobbySearch stale_search = search;
    fn_search_release(search);
    CHECK(fn_search_result_count(stale_search, &search_count_options) == 0);
    CHECK(fn_search_set_lobby_id(stale_search, &search_id_options) ==
          EOS_EResult::EOS_InvalidParameters);
    fn_search_release(stale_search); // opaque-handle release is idempotent

    info = 0;
    REQUIRE(fn_copy_info(search_details, &info_options, &info) == EOS_EResult::EOS_Success);
    REQUIRE((info != 0));
    REQUIRE((info->LobbyId != 0));
    REQUIRE((info->BucketId != 0));
    fn_details_release(search_details);
    CHECK(std::string(info->LobbyId) == created_lobby_id);
    CHECK(std::string(info->BucketId) == "abi-updated-bucket");
    fn_info_release(info);

    info = reinterpret_cast<EOS_LobbyDetails_Info*>(1);
    CHECK(fn_copy_info(reinterpret_cast<EOS_HLobbyDetails>(stale_search), &info_options, &info) ==
          EOS_EResult::EOS_InvalidParameters);
    CHECK((info == 0));

    EOS_Lobby_DestroyLobbyOptions destroy_options = {};
    destroy_options.ApiVersion = EOS_LOBBY_DESTROYLOBBY_API_LATEST;
    destroy_options.LocalUserId = local_user;
    destroy_options.LobbyId = created_lobby_id.c_str();
    int destroy_context = 0;
    destroy_options.ApiVersion = EOS_LOBBY_DESTROYLOBBY_API_LATEST + 1;
    destroy_fired = false;
    destroy_count = 0;
    destroy_result = EOS_EResult::EOS_UnexpectedError;
    destroy_client_data = 0;
    destroyed_lobby_id.clear();
    fn_destroy_lobby(lobby, &destroy_options, &destroy_context, on_destroy_lobby);
    CHECK_FALSE(destroy_fired);
    fn_tick(platform);
    REQUIRE(destroy_fired);
    CHECK(destroy_result == EOS_EResult::EOS_IncompatibleVersion);
    CHECK(destroy_client_data == &destroy_context);
    CHECK(destroyed_lobby_id.empty());
    CHECK(destroy_count == 1);
    fn_tick(platform);
    fn_tick(platform);
    CHECK(destroy_count == 1);

    destroy_options.ApiVersion = EOS_LOBBY_DESTROYLOBBY_API_LATEST;
    destroy_fired = false;
    destroy_count = 0;
    destroy_result = EOS_EResult::EOS_UnexpectedError;
    destroy_client_data = 0;
    destroyed_lobby_id.clear();
    fn_destroy_lobby(lobby, &destroy_options, &destroy_context, on_destroy_lobby);
    CHECK_FALSE(destroy_fired);
    for (int i = 0; i < 8 && !destroy_fired; ++i) {
        fn_tick(platform);
    }
    REQUIRE(destroy_fired);
    CHECK(destroy_result == EOS_EResult::EOS_Success);
    CHECK(destroy_client_data == &destroy_context);
    CHECK(destroyed_lobby_id == created_lobby_id);
    CHECK(destroy_count == 1);
    fn_tick(platform);
    fn_tick(platform);
    CHECK(destroy_count == 1);

    // The copied details object is a deep snapshot and remains readable after destruction.
    info = 0;
    REQUIRE(fn_copy_info(details, &info_options, &info) == EOS_EResult::EOS_Success);
    REQUIRE((info != 0));
    CHECK(std::string(info->LobbyId) == "abi-lobby");
    fn_info_release(info);
    const EOS_HLobbyDetails stale_details = details;
    fn_details_release(details);

    info = reinterpret_cast<EOS_LobbyDetails_Info*>(1);
    CHECK(fn_copy_info(stale_details, &info_options, &info) ==
          EOS_EResult::EOS_InvalidParameters);
    CHECK((info == 0));
    fn_details_release(stale_details); // opaque-handle release is idempotent

    EOS_HLobbyDetails missing_details = reinterpret_cast<EOS_HLobbyDetails>(1);
    CHECK(fn_copy_details(lobby, &details_options, &missing_details) ==
          EOS_EResult::EOS_NotFound);
    CHECK((missing_details == 0));

    // Every allocation/release entry point also accepts a null cleanup request.
    fn_info_release(0);
    fn_member_info_release(0);
    fn_attribute_release(0);
    fn_details_release(0);
    fn_modification_release(0);
    fn_search_release(0);

    fn_platform_release(platform);
    CHECK(fn_shutdown() == EOS_EResult::EOS_Success);
}

#undef RESOLVE
