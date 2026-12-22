#include "trace_runtime.h"

#include <eos/eos_lobby.h>
#include <eos/eos_sdk.h>

#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {
using eos_trace::event_data;

eos_trace::pending_contexts pending;
eos_trace::notification_contexts lobby_update_notifications;
eos_trace::notification_contexts member_update_notifications;
eos_trace::notification_contexts member_status_notifications;
eos_trace::notification_contexts invite_received_notifications;
eos_trace::notification_contexts invite_accepted_notifications;
eos_trace::notification_contexts invite_rejected_notifications;
eos_trace::notification_contexts join_accepted_notifications;
eos_trace::notification_contexts native_invite_notifications;
eos_trace::notification_contexts rtc_connection_notifications;
eos_trace::notification_contexts leave_requested_notifications;
std::mutex ownership_mutex;
std::unordered_map<void*, void*> platform_lobbies;
std::unordered_map<void*, void*> search_lobbies;

struct details_evidence_binding {
    void* lobby{};
    void* search{};
    // Render the correlation token at bind time so Search_Release can retire the raw handle
    // without severing the evidence chain for a still-live details handle.
    std::string search_id{"null"};
    std::uint32_t search_index{};
    bool has_search_index{};
    bool search_released{};
    // Already rendered as a JSON string token (or "null"); the raw Lobby ID is never retained.
    std::string lobby_id{"null"};
};
std::unordered_map<void*, details_evidence_binding> details_bindings;

void bind_platform_lobby(EOS_HPlatform platform, EOS_HLobby lobby) {
    if (!platform || !lobby) return;
    std::lock_guard<std::mutex> lock(ownership_mutex);
    platform_lobbies[reinterpret_cast<void*>(platform)] = reinterpret_cast<void*>(lobby);
}

void bind_search_lobby(EOS_HLobbySearch search, EOS_HLobby lobby) {
    if (!search || !lobby) return;
    std::lock_guard<std::mutex> lock(ownership_mutex);
    search_lobbies[reinterpret_cast<void*>(search)] = reinterpret_cast<void*>(lobby);
}

void bind_details_lobby(EOS_HLobbyDetails details, EOS_HLobby lobby, const char* lobby_id) {
    if (!details) return;
    std::lock_guard<std::mutex> lock(ownership_mutex);
    auto& binding = details_bindings[reinterpret_cast<void*>(details)];
    binding.lobby = reinterpret_cast<void*>(lobby);
    if (lobby_id) binding.lobby_id = eos_trace::pseudonym_lobby(lobby_id);
}

void bind_details_search(EOS_HLobbyDetails details, EOS_HLobbySearch search,
                         std::uint32_t index) {
    if (!details || !search) return;
    std::lock_guard<std::mutex> lock(ownership_mutex);
    auto& binding = details_bindings[reinterpret_cast<void*>(details)];
    binding.search = reinterpret_cast<void*>(search);
    binding.search_id = eos_trace::pseudonym_handle("search", search);
    binding.search_index = index;
    binding.has_search_index = true;
    binding.search_released = false;
    const auto owner = search_lobbies.find(reinterpret_cast<void*>(search));
    if (owner != search_lobbies.end()) binding.lobby = owner->second;
}

void observe_details_lobby(EOS_HLobbyDetails details, const char* lobby_id) {
    if (!details || !lobby_id) return;
    std::lock_guard<std::mutex> lock(ownership_mutex);
    details_bindings[reinterpret_cast<void*>(details)].lobby_id =
        eos_trace::pseudonym_lobby(lobby_id);
}

std::string search_context(EOS_HLobbySearch search) {
    return std::string("\"search_handle\":") +
           eos_trace::pseudonym_handle("search", search);
}

std::string details_context(EOS_HLobbyDetails details) {
    std::ostringstream safe;
    safe << "\"details_handle\":" << eos_trace::pseudonym_handle("details", details);
    std::lock_guard<std::mutex> lock(ownership_mutex);
    const auto found = details_bindings.find(reinterpret_cast<void*>(details));
    if (found == details_bindings.end()) {
        safe << ",\"lobby_id\":null";
        return safe.str();
    }
    safe << ",\"lobby_id\":" << found->second.lobby_id;
    if (found->second.search_id != "null") {
        safe << ",\"search_handle\":" << found->second.search_id;
        if (found->second.search_released) safe << ",\"search_released\":true";
    }
    if (found->second.has_search_index) {
        safe << ",\"search_index\":" << found->second.search_index;
    }
    return safe.str();
}

void retire_details(EOS_HLobbyDetails details) {
    std::lock_guard<std::mutex> lock(ownership_mutex);
    details_bindings.erase(reinterpret_cast<void*>(details));
}

void retire_search(EOS_HLobbySearch search) {
    std::lock_guard<std::mutex> lock(ownership_mutex);
    void* key = reinterpret_cast<void*>(search);
    search_lobbies.erase(key);
    for (auto& entry : details_bindings) {
        if (entry.second.search == key) {
            entry.second.search = nullptr;
            entry.second.search_released = true;
        }
    }
}

void retire_platform_contexts(EOS_HPlatform platform) {
    void* lobby{};
    std::vector<void*> searches;
    {
        std::lock_guard<std::mutex> lock(ownership_mutex);
        const auto found = platform_lobbies.find(reinterpret_cast<void*>(platform));
        if (found == platform_lobbies.end()) return;
        lobby = found->second;
        platform_lobbies.erase(found);
        for (const auto& entry : platform_lobbies) {
            if (entry.second == lobby) return;
        }
        for (auto entry = search_lobbies.begin(); entry != search_lobbies.end();) {
            if (entry->second == lobby) {
                searches.push_back(entry->first);
                entry = search_lobbies.erase(entry);
            } else {
                ++entry;
            }
        }
        for (auto entry = details_bindings.begin(); entry != details_bindings.end();) {
            if (entry->second.lobby == lobby) entry = details_bindings.erase(entry);
            else ++entry;
        }
    }
    pending.erase_owner(lobby);
    for (auto* search : searches) pending.erase_owner(search);
    lobby_update_notifications.erase_handle(lobby);
    member_update_notifications.erase_handle(lobby);
    member_status_notifications.erase_handle(lobby);
    invite_received_notifications.erase_handle(lobby);
    invite_accepted_notifications.erase_handle(lobby);
    invite_rejected_notifications.erase_handle(lobby);
    join_accepted_notifications.erase_handle(lobby);
    native_invite_notifications.erase_handle(lobby);
    rtc_connection_notifications.erase_handle(lobby);
    leave_requested_notifications.erase_handle(lobby);
}

void clear_callback_contexts() {
    pending.clear();
    lobby_update_notifications.clear();
    member_update_notifications.clear();
    member_status_notifications.clear();
    invite_received_notifications.clear();
    invite_accepted_notifications.clear();
    invite_rejected_notifications.clear();
    join_accepted_notifications.clear();
    native_invite_notifications.clear();
    rtc_connection_notifications.clear();
    leave_requested_notifications.clear();
    std::lock_guard<std::mutex> lock(ownership_mutex);
    platform_lobbies.clear();
    search_lobbies.clear();
    details_bindings.clear();
}

template <typename Options>
std::optional<std::int32_t> api_version(const Options* options) {
    return options ? std::optional<std::int32_t>{options->ApiVersion} : std::nullopt;
}

template <typename Options>
bool has_layout(const Options* options, std::int32_t minimum_version = 1) {
    return options && options->ApiVersion >= minimum_version;
}

// These are ABI boundaries, not feature defaults. EOS option structs grow by appending fields,
// so a caller compiled against an older SDK owns only the prefix for its declared ApiVersion.
// Never inspect a later field merely because the current headers contain it.
constexpr std::int32_t create_lobby_with_presence = 2;
constexpr std::int32_t create_lobby_with_allow_invites = 3;
constexpr std::int32_t join_lobby_with_presence = 2;

std::int32_t result_code(EOS_EResult result) {
    return static_cast<std::int32_t>(result);
}

EOS_EResult missing_result() {
    return static_cast<EOS_EResult>(0x7fffffff);
}

template <typename Callback>
struct completion_context {
    void* client_data{};
    Callback callback{};
    std::optional<std::int32_t> api;
    EOS_ProductUserId local_user{};
    std::uint64_t request_order{};
};

template <typename CallbackInfo, typename Callback, typename SafeFields>
void dispatch_completion(const CallbackInfo* data, const char* function, SafeFields&& safe_fields) {
    if (!data) {
        event_data event;
        event.safe_json = "{\"proxy_error\":\"null_callback_info\"}";
        eos_trace::log_event("proxy_error", function, event);
        return;
    }
    auto context = pending.take<completion_context<Callback>>(data->ClientData);
    if (!context) {
        // A duplicate or otherwise invalid callback must not dereference a stale context.
        event_data event;
        event.result = result_code(data->ResultCode);
        event.safe_json = "{\"proxy_error\":\"unknown_callback_context\"}";
        eos_trace::log_event("proxy_error", function, event);
        return;
    }
    event_data event;
    event.api_version = context->api;
    event.local_user = context->local_user;
    event.result = result_code(data->ResultCode);
    event.request_order = context->request_order;
    event.safe_json = safe_fields(data);
    eos_trace::log_event("callback", function, event);

    CallbackInfo copy = *data;
    copy.ClientData = context->client_data;
    context->callback(&copy);
}

template <typename Function, typename Handle, typename Options, typename Callback>
void forward_async(const char* name, Function function, Handle handle, const Options* options,
                   void* client_data, Callback callback, Callback proxy_callback,
                   EOS_ProductUserId local_user, std::string safe_json) {
    event_data call;
    call.api_version = api_version(options);
    call.local_user = local_user;
    call.safe_json = std::move(safe_json);
    const auto order = eos_trace::log_event("call", name, call);
    if (function && !callback) {
        function(handle, options, client_data, callback);
    } else if (function) {
        auto context = std::make_shared<completion_context<Callback>>();
        context->client_data = client_data;
        context->callback = callback;
        context->api = api_version(options);
        context->local_user = local_user;
        context->request_order = order;
        auto* token = pending.insert(context, reinterpret_cast<void*>(handle));
        function(handle, options, token, proxy_callback);
    }

    // EOS asynchronous entry points return void. This boundary record is what
    // lets a capture prove that a later completion was not invoked inline.
    // If a genuine SDK violates that contract, its callback record will sort
    // before this return record under the same correlation id.
    event_data returned;
    returned.api_version = api_version(options);
    returned.local_user = local_user;
    returned.request_order = order;
    returned.safe_json = std::string("{\"async_dispatch\":true,\"callback_registered\":") +
        (callback ? "true" : "false") + ",\"forwarded\":" +
        (function ? "true" : "false") + "}";
    eos_trace::log_event("return", name, returned);
}

std::string lobby_safe(const char* lobby_id) {
    return std::string("{\"lobby_id\":") + eos_trace::pseudonym_lobby(lobby_id) + "}";
}

std::string result_safe_lobby(const char* lobby_id) {
    return lobby_safe(lobby_id);
}

void EOS_CALL on_create_lobby(const EOS_Lobby_CreateLobbyCallbackInfo* data) {
    dispatch_completion<EOS_Lobby_CreateLobbyCallbackInfo, EOS_Lobby_OnCreateLobbyCallback>(
        data, "EOS_Lobby_CreateLobby", [](const auto* value) { return result_safe_lobby(value->LobbyId); });
}

void EOS_CALL on_destroy_lobby(const EOS_Lobby_DestroyLobbyCallbackInfo* data) {
    dispatch_completion<EOS_Lobby_DestroyLobbyCallbackInfo, EOS_Lobby_OnDestroyLobbyCallback>(
        data, "EOS_Lobby_DestroyLobby", [](const auto* value) { return result_safe_lobby(value->LobbyId); });
}

void EOS_CALL on_join_lobby(const EOS_Lobby_JoinLobbyCallbackInfo* data) {
    dispatch_completion<EOS_Lobby_JoinLobbyCallbackInfo, EOS_Lobby_OnJoinLobbyCallback>(
        data, "EOS_Lobby_JoinLobby", [](const auto* value) { return result_safe_lobby(value->LobbyId); });
}

void EOS_CALL on_join_lobby_by_id(const EOS_Lobby_JoinLobbyByIdCallbackInfo* data) {
    dispatch_completion<EOS_Lobby_JoinLobbyByIdCallbackInfo, EOS_Lobby_OnJoinLobbyByIdCallback>(
        data, "EOS_Lobby_JoinLobbyById", [](const auto* value) { return result_safe_lobby(value->LobbyId); });
}

void EOS_CALL on_leave_lobby(const EOS_Lobby_LeaveLobbyCallbackInfo* data) {
    dispatch_completion<EOS_Lobby_LeaveLobbyCallbackInfo, EOS_Lobby_OnLeaveLobbyCallback>(
        data, "EOS_Lobby_LeaveLobby", [](const auto* value) { return result_safe_lobby(value->LobbyId); });
}

void EOS_CALL on_update_lobby(const EOS_Lobby_UpdateLobbyCallbackInfo* data) {
    dispatch_completion<EOS_Lobby_UpdateLobbyCallbackInfo, EOS_Lobby_OnUpdateLobbyCallback>(
        data, "EOS_Lobby_UpdateLobby", [](const auto* value) { return result_safe_lobby(value->LobbyId); });
}

void EOS_CALL on_find_lobby(const EOS_LobbySearch_FindCallbackInfo* data) {
    dispatch_completion<EOS_LobbySearch_FindCallbackInfo, EOS_LobbySearch_OnFindCallback>(
        data, "EOS_LobbySearch_Find", [](const auto*) { return std::string("{}"); });
}

void EOS_CALL on_promote_member(const EOS_Lobby_PromoteMemberCallbackInfo* data) {
    dispatch_completion<EOS_Lobby_PromoteMemberCallbackInfo, EOS_Lobby_OnPromoteMemberCallback>(
        data, "EOS_Lobby_PromoteMember", [](const auto* value) { return result_safe_lobby(value->LobbyId); });
}

void EOS_CALL on_kick_member(const EOS_Lobby_KickMemberCallbackInfo* data) {
    dispatch_completion<EOS_Lobby_KickMemberCallbackInfo, EOS_Lobby_OnKickMemberCallback>(
        data, "EOS_Lobby_KickMember", [](const auto* value) { return result_safe_lobby(value->LobbyId); });
}

void EOS_CALL on_hard_mute_member(const EOS_Lobby_HardMuteMemberCallbackInfo* data) {
    dispatch_completion<EOS_Lobby_HardMuteMemberCallbackInfo, EOS_Lobby_OnHardMuteMemberCallback>(
        data, "EOS_Lobby_HardMuteMember", [](const auto* value) {
            return std::string("{\"lobby_id\":") + eos_trace::pseudonym_lobby(value->LobbyId) +
                   ",\"target_user\":" + eos_trace::pseudonym(value->TargetUserId) + "}";
        });
}

void EOS_CALL on_send_invite(const EOS_Lobby_SendInviteCallbackInfo* data) {
    dispatch_completion<EOS_Lobby_SendInviteCallbackInfo, EOS_Lobby_OnSendInviteCallback>(
        data, "EOS_Lobby_SendInvite", [](const auto* value) { return result_safe_lobby(value->LobbyId); });
}

void EOS_CALL on_reject_invite(const EOS_Lobby_RejectInviteCallbackInfo* data) {
    dispatch_completion<EOS_Lobby_RejectInviteCallbackInfo, EOS_Lobby_OnRejectInviteCallback>(
        data, "EOS_Lobby_RejectInvite", [](const auto*) { return std::string("{\"invite_id_redacted\":true}"); });
}

void EOS_CALL on_query_invites(const EOS_Lobby_QueryInvitesCallbackInfo* data) {
    dispatch_completion<EOS_Lobby_QueryInvitesCallbackInfo, EOS_Lobby_OnQueryInvitesCallback>(
        data, "EOS_Lobby_QueryInvites", [](const auto* value) {
            return std::string("{\"local_user\":") + eos_trace::pseudonym(value->LocalUserId) + "}";
        });
}

void EOS_CALL on_join_rtc_room(const EOS_Lobby_JoinRTCRoomCallbackInfo* data) {
    dispatch_completion<EOS_Lobby_JoinRTCRoomCallbackInfo, EOS_Lobby_OnJoinRTCRoomCallback>(
        data, "EOS_Lobby_JoinRTCRoom", [](const auto* value) { return result_safe_lobby(value->LobbyId); });
}

void EOS_CALL on_leave_rtc_room(const EOS_Lobby_LeaveRTCRoomCallbackInfo* data) {
    dispatch_completion<EOS_Lobby_LeaveRTCRoomCallbackInfo, EOS_Lobby_OnLeaveRTCRoomCallback>(
        data, "EOS_Lobby_LeaveRTCRoom", [](const auto* value) { return result_safe_lobby(value->LobbyId); });
}

template <typename Callback>
struct notification_context {
    void* client_data{};
    Callback callback{};
    std::uint64_t registration_order{};
};

template <typename Options>
event_data option_event(const Options* options, EOS_ProductUserId user, std::string safe);

template <typename Function, typename Options, typename Callback>
EOS_NotificationId add_notification(const char* name, eos_trace::notification_contexts& registry,
                                    Function function, EOS_HLobby handle, const Options* options,
                                    void* client_data, Callback callback, Callback proxy_callback) {
    auto call = option_event(options, nullptr, "{}");
    const auto order = eos_trace::log_event("call", name, call);
    EOS_NotificationId id = EOS_INVALID_NOTIFICATIONID;
    if (function && !callback) {
        id = function(handle, options, client_data, callback);
    } else if (function) {
        auto context = std::make_shared<notification_context<Callback>>();
        context->client_data = client_data;
        context->callback = callback;
        context->registration_order = order;
        auto* token = registry.insert(context);
        id = function(handle, options, token, proxy_callback);
        if (id == EOS_INVALID_NOTIFICATIONID) registry.erase_unbound(token);
        else registry.bind(handle, id, token);
    }
    event_data returned = call;
    returned.request_order = order;
    returned.safe_json = std::string("{\"notification_id\":") + std::to_string(id) + "}";
    eos_trace::log_event("return", name, returned);
    return id;
}

template <typename Function>
void remove_notification(const char* name, eos_trace::notification_contexts& registry,
                         Function function, EOS_HLobby handle, EOS_NotificationId id) {
    event_data call;
    call.safe_json = std::string("{\"notification_id\":") + std::to_string(id) + "}";
    const auto order = eos_trace::log_event("call", name, call);
    if (function) function(handle, id);
    registry.erase(handle, id);
    call.request_order = order;
    eos_trace::log_event("return", name, call);
}

void EOS_CALL on_lobby_update(const EOS_Lobby_LobbyUpdateReceivedCallbackInfo* data) {
    if (!data) return;
    auto context = lobby_update_notifications.acquire<notification_context<EOS_Lobby_OnLobbyUpdateReceivedCallback>>(data->ClientData);
    if (!context) return;
    event_data event;
    event.request_order = context->registration_order;
    event.safe_json = lobby_safe(data->LobbyId);
    eos_trace::log_event("notification", "EOS_Lobby_AddNotifyLobbyUpdateReceived", event);
    auto copy = *data;
    copy.ClientData = context->client_data;
    context->callback(&copy);
}

void EOS_CALL on_member_update(const EOS_Lobby_LobbyMemberUpdateReceivedCallbackInfo* data) {
    if (!data) return;
    auto context = member_update_notifications.acquire<notification_context<EOS_Lobby_OnLobbyMemberUpdateReceivedCallback>>(data->ClientData);
    if (!context) return;
    event_data event;
    event.request_order = context->registration_order;
    event.safe_json = std::string("{\"lobby_id\":") + eos_trace::pseudonym_lobby(data->LobbyId) +
                      ",\"target_user\":" + eos_trace::pseudonym(data->TargetUserId) + "}";
    eos_trace::log_event("notification", "EOS_Lobby_AddNotifyLobbyMemberUpdateReceived", event);
    auto copy = *data;
    copy.ClientData = context->client_data;
    context->callback(&copy);
}

void EOS_CALL on_member_status(const EOS_Lobby_LobbyMemberStatusReceivedCallbackInfo* data) {
    if (!data) return;
    auto context = member_status_notifications.acquire<notification_context<EOS_Lobby_OnLobbyMemberStatusReceivedCallback>>(data->ClientData);
    if (!context) return;
    event_data event;
    event.request_order = context->registration_order;
    event.safe_json = std::string("{\"lobby_id\":") + eos_trace::pseudonym_lobby(data->LobbyId) +
                      ",\"target_user\":" + eos_trace::pseudonym(data->TargetUserId) +
                      ",\"member_status\":" + std::to_string(static_cast<std::int32_t>(data->CurrentStatus)) + "}";
    eos_trace::log_event("notification", "EOS_Lobby_AddNotifyLobbyMemberStatusReceived", event);
    auto copy = *data;
    copy.ClientData = context->client_data;
    context->callback(&copy);
}

void EOS_CALL on_invite_received(const EOS_Lobby_LobbyInviteReceivedCallbackInfo* data) {
    if (!data) return;
    auto context = invite_received_notifications.acquire<notification_context<EOS_Lobby_OnLobbyInviteReceivedCallback>>(data->ClientData);
    if (!context) return;
    event_data event;
    event.local_user = data->LocalUserId;
    event.request_order = context->registration_order;
    event.safe_json = std::string("{\"invite_id_redacted\":true,\"target_user\":") +
                      eos_trace::pseudonym(data->TargetUserId) + "}";
    eos_trace::log_event("notification", "EOS_Lobby_AddNotifyLobbyInviteReceived", event);
    auto copy = *data; copy.ClientData = context->client_data; context->callback(&copy);
}

void EOS_CALL on_invite_accepted(const EOS_Lobby_LobbyInviteAcceptedCallbackInfo* data) {
    if (!data) return;
    auto context = invite_accepted_notifications.acquire<notification_context<EOS_Lobby_OnLobbyInviteAcceptedCallback>>(data->ClientData);
    if (!context) return;
    event_data event;
    event.local_user = data->LocalUserId;
    event.request_order = context->registration_order;
    event.safe_json = std::string("{\"invite_id_redacted\":true,\"target_user\":") +
        eos_trace::pseudonym(data->TargetUserId) + ",\"lobby_id\":" + eos_trace::pseudonym_lobby(data->LobbyId) + "}";
    eos_trace::log_event("notification", "EOS_Lobby_AddNotifyLobbyInviteAccepted", event);
    auto copy = *data; copy.ClientData = context->client_data; context->callback(&copy);
}

void EOS_CALL on_invite_rejected(const EOS_Lobby_LobbyInviteRejectedCallbackInfo* data) {
    if (!data) return;
    auto context = invite_rejected_notifications.acquire<notification_context<EOS_Lobby_OnLobbyInviteRejectedCallback>>(data->ClientData);
    if (!context) return;
    event_data event;
    event.local_user = data->LocalUserId;
    event.request_order = context->registration_order;
    event.safe_json = std::string("{\"invite_id_redacted\":true,\"target_user\":") +
        eos_trace::pseudonym(data->TargetUserId) + ",\"lobby_id\":" + eos_trace::pseudonym_lobby(data->LobbyId) + "}";
    eos_trace::log_event("notification", "EOS_Lobby_AddNotifyLobbyInviteRejected", event);
    auto copy = *data; copy.ClientData = context->client_data; context->callback(&copy);
}

void EOS_CALL on_join_accepted(const EOS_Lobby_JoinLobbyAcceptedCallbackInfo* data) {
    if (!data) return;
    auto context = join_accepted_notifications.acquire<notification_context<EOS_Lobby_OnJoinLobbyAcceptedCallback>>(data->ClientData);
    if (!context) return;
    event_data event;
    event.local_user = data->LocalUserId;
    event.request_order = context->registration_order;
    event.safe_json = "{\"ui_event_id_redacted\":true}";
    eos_trace::log_event("notification", "EOS_Lobby_AddNotifyJoinLobbyAccepted", event);
    auto copy = *data; copy.ClientData = context->client_data; context->callback(&copy);
}

void EOS_CALL on_native_invite(const EOS_Lobby_SendLobbyNativeInviteRequestedCallbackInfo* data) {
    if (!data) return;
    auto context = native_invite_notifications.acquire<notification_context<EOS_Lobby_OnSendLobbyNativeInviteRequestedCallback>>(data->ClientData);
    if (!context) return;
    event_data event;
    event.local_user = data->LocalUserId;
    event.request_order = context->registration_order;
    event.safe_json = "{\"ui_event_id_redacted\":true,\"native_account_redacted\":true}";
    eos_trace::log_event("notification", "EOS_Lobby_AddNotifySendLobbyNativeInviteRequested", event);
    auto copy = *data; copy.ClientData = context->client_data; context->callback(&copy);
}

void EOS_CALL on_rtc_connection(const EOS_Lobby_RTCRoomConnectionChangedCallbackInfo* data) {
    if (!data) return;
    auto context = rtc_connection_notifications.acquire<notification_context<EOS_Lobby_OnRTCRoomConnectionChangedCallback>>(data->ClientData);
    if (!context) return;
    event_data event;
    event.local_user = data->LocalUserId;
    event.request_order = context->registration_order;
    event.result = result_code(data->DisconnectReason);
    event.safe_json = std::string("{\"lobby_id\":") + eos_trace::pseudonym_lobby(data->LobbyId) +
                      ",\"connected\":" + (data->bIsConnected ? "true" : "false") + "}";
    eos_trace::log_event("notification", "EOS_Lobby_AddNotifyRTCRoomConnectionChanged", event);
    auto copy = *data; copy.ClientData = context->client_data; context->callback(&copy);
}

void EOS_CALL on_leave_requested(const EOS_Lobby_LeaveLobbyRequestedCallbackInfo* data) {
    if (!data) return;
    auto context = leave_requested_notifications.acquire<notification_context<EOS_Lobby_OnLeaveLobbyRequestedCallback>>(data->ClientData);
    if (!context) return;
    event_data event;
    event.local_user = data->LocalUserId;
    event.request_order = context->registration_order;
    event.safe_json = lobby_safe(data->LobbyId);
    eos_trace::log_event("notification", "EOS_Lobby_AddNotifyLeaveLobbyRequested", event);
    auto copy = *data; copy.ClientData = context->client_data; context->callback(&copy);
}

template <typename Options>
event_data option_event(const Options* options, EOS_ProductUserId user = nullptr, std::string safe = "{}") {
    event_data event;
    event.api_version = api_version(options);
    event.local_user = user;
    event.safe_json = std::move(safe);
    return event;
}

void log_result_return(const char* function, const event_data& call, EOS_EResult result,
                       std::uint64_t request_order) {
    auto returned = call;
    returned.result = result_code(result);
    returned.request_order = request_order;
    eos_trace::log_event("return", function, returned);
}

template <typename ReturnType, typename Function>
ReturnType platform_get_interface(const char* name, Function function, EOS_HPlatform handle) {
    const auto order = eos_trace::log_event("call", name);
    const auto result = function ? function(handle) : nullptr;
    event_data returned;
    returned.request_order = order;
    returned.safe_json = std::string("{\"handle_returned\":") + (result ? "true" : "false") + "}";
    eos_trace::log_event("return", name, returned);
    return result;
}

} // namespace

#define EOS_TRACE_PLATFORM_GETTER(ReturnType, FunctionName)                                      \
    EOS_DECLARE_FUNC(ReturnType) FunctionName(EOS_HPlatform Handle) {                            \
        return platform_get_interface<ReturnType>(#FunctionName,                                \
            eos_trace::original<decltype(&FunctionName)>(#FunctionName), Handle);                \
    }

EOS_TRACE_PLATFORM_GETTER(EOS_HMetrics, EOS_Platform_GetMetricsInterface)
EOS_TRACE_PLATFORM_GETTER(EOS_HAuth, EOS_Platform_GetAuthInterface)
EOS_TRACE_PLATFORM_GETTER(EOS_HConnect, EOS_Platform_GetConnectInterface)
EOS_TRACE_PLATFORM_GETTER(EOS_HEcom, EOS_Platform_GetEcomInterface)
EOS_TRACE_PLATFORM_GETTER(EOS_HUI, EOS_Platform_GetUIInterface)
EOS_TRACE_PLATFORM_GETTER(EOS_HFriends, EOS_Platform_GetFriendsInterface)
EOS_TRACE_PLATFORM_GETTER(EOS_HPresence, EOS_Platform_GetPresenceInterface)
EOS_TRACE_PLATFORM_GETTER(EOS_HSessions, EOS_Platform_GetSessionsInterface)
EOS_TRACE_PLATFORM_GETTER(EOS_HUserInfo, EOS_Platform_GetUserInfoInterface)
EOS_TRACE_PLATFORM_GETTER(EOS_HP2P, EOS_Platform_GetP2PInterface)
EOS_TRACE_PLATFORM_GETTER(EOS_HRTC, EOS_Platform_GetRTCInterface)
EOS_TRACE_PLATFORM_GETTER(EOS_HRTCAdmin, EOS_Platform_GetRTCAdminInterface)
EOS_TRACE_PLATFORM_GETTER(EOS_HPlayerDataStorage, EOS_Platform_GetPlayerDataStorageInterface)
EOS_TRACE_PLATFORM_GETTER(EOS_HTitleStorage, EOS_Platform_GetTitleStorageInterface)
EOS_TRACE_PLATFORM_GETTER(EOS_HAchievements, EOS_Platform_GetAchievementsInterface)
EOS_TRACE_PLATFORM_GETTER(EOS_HStats, EOS_Platform_GetStatsInterface)
EOS_TRACE_PLATFORM_GETTER(EOS_HLeaderboards, EOS_Platform_GetLeaderboardsInterface)
EOS_TRACE_PLATFORM_GETTER(EOS_HMods, EOS_Platform_GetModsInterface)
EOS_TRACE_PLATFORM_GETTER(EOS_HAntiCheatClient, EOS_Platform_GetAntiCheatClientInterface)
EOS_TRACE_PLATFORM_GETTER(EOS_HAntiCheatServer, EOS_Platform_GetAntiCheatServerInterface)
EOS_TRACE_PLATFORM_GETTER(EOS_HProgressionSnapshot, EOS_Platform_GetProgressionSnapshotInterface)
EOS_TRACE_PLATFORM_GETTER(EOS_HReports, EOS_Platform_GetReportsInterface)
EOS_TRACE_PLATFORM_GETTER(EOS_HSanctions, EOS_Platform_GetSanctionsInterface)
EOS_TRACE_PLATFORM_GETTER(EOS_HKWS, EOS_Platform_GetKWSInterface)
EOS_TRACE_PLATFORM_GETTER(EOS_HCustomInvites, EOS_Platform_GetCustomInvitesInterface)
EOS_TRACE_PLATFORM_GETTER(EOS_HIntegratedPlatform, EOS_Platform_GetIntegratedPlatformInterface)

#undef EOS_TRACE_PLATFORM_GETTER

EOS_DECLARE_FUNC(EOS_HLobby) EOS_Platform_GetLobbyInterface(EOS_HPlatform Handle) {
    const auto result = platform_get_interface<EOS_HLobby>("EOS_Platform_GetLobbyInterface",
        eos_trace::original<decltype(&EOS_Platform_GetLobbyInterface)>("EOS_Platform_GetLobbyInterface"),
        Handle);
    bind_platform_lobby(Handle, result);
    return result;
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_Shutdown() {
    const auto order = eos_trace::log_event("call", "EOS_Shutdown");
    const auto function = eos_trace::original<decltype(&EOS_Shutdown)>("EOS_Shutdown");
    const auto result = function ? function() : missing_result();
    event_data returned;
    returned.request_order = order;
    returned.result = result_code(result);
    eos_trace::log_event("return", "EOS_Shutdown", returned);
    if (result_code(result) == result_code(EOS_EResult::EOS_Success)) clear_callback_contexts();
    return result;
}

EOS_DECLARE_FUNC(void) EOS_Platform_Tick(EOS_HPlatform Handle) {
    const auto order = eos_trace::log_event("call", "EOS_Platform_Tick");
    const auto function = eos_trace::original<decltype(&EOS_Platform_Tick)>("EOS_Platform_Tick");
    {
        eos_trace::tick_scope tick(order);
        if (function) function(Handle);
        event_data returned;
        returned.request_order = order;
        returned.safe_json = std::string("{\"forwarded\":") +
                             (function ? "true" : "false") + "}";
        // Log before leaving the scope so the return and every nested callback carry the same Tick.
        eos_trace::log_event("return", "EOS_Platform_Tick", returned);
    }
}

EOS_DECLARE_FUNC(void) EOS_Platform_Release(EOS_HPlatform Handle) {
    const auto order = eos_trace::log_event("call", "EOS_Platform_Release");
    const auto function = eos_trace::original<decltype(&EOS_Platform_Release)>("EOS_Platform_Release");
    if (function) function(Handle);
    event_data returned;
    returned.request_order = order;
    eos_trace::log_event("return", "EOS_Platform_Release", returned);
    retire_platform_contexts(Handle);
}

EOS_DECLARE_FUNC(void) EOS_Lobby_CreateLobby(EOS_HLobby Handle, const EOS_Lobby_CreateLobbyOptions* Options,
                                             void* ClientData, const EOS_Lobby_OnCreateLobbyCallback CompletionDelegate) {
    const char* presence = has_layout(Options, create_lobby_with_presence)
        ? (Options->bPresenceEnabled ? "true" : "false") : "null";
    const char* allow_invites = has_layout(Options, create_lobby_with_allow_invites)
        ? (Options->bAllowInvites ? "true" : "false") : "null";
    std::ostringstream safe;
    safe << "{\"max_members\":" << (has_layout(Options) ? Options->MaxLobbyMembers : 0)
         << ",\"permission\":" << (has_layout(Options) ? static_cast<std::int32_t>(Options->PermissionLevel) : -1)
         << ",\"presence\":" << presence
         << ",\"allow_invites\":" << allow_invites << "}";
    const auto function = eos_trace::original<decltype(&EOS_Lobby_CreateLobby)>("EOS_Lobby_CreateLobby");
    forward_async("EOS_Lobby_CreateLobby", function, Handle, Options, ClientData, CompletionDelegate,
                  &on_create_lobby, has_layout(Options) ? Options->LocalUserId : nullptr, safe.str());
}

EOS_DECLARE_FUNC(void) EOS_Lobby_DestroyLobby(EOS_HLobby Handle, const EOS_Lobby_DestroyLobbyOptions* Options,
                                              void* ClientData, const EOS_Lobby_OnDestroyLobbyCallback CompletionDelegate) {
    const auto function = eos_trace::original<decltype(&EOS_Lobby_DestroyLobby)>("EOS_Lobby_DestroyLobby");
    forward_async("EOS_Lobby_DestroyLobby", function, Handle, Options, ClientData, CompletionDelegate,
                  &on_destroy_lobby, has_layout(Options) ? Options->LocalUserId : nullptr,
                  lobby_safe(has_layout(Options) ? Options->LobbyId : nullptr));
}

EOS_DECLARE_FUNC(void) EOS_Lobby_JoinLobby(EOS_HLobby Handle, const EOS_Lobby_JoinLobbyOptions* Options,
                                          void* ClientData, const EOS_Lobby_OnJoinLobbyCallback CompletionDelegate) {
    const auto function = eos_trace::original<decltype(&EOS_Lobby_JoinLobby)>("EOS_Lobby_JoinLobby");
    const char* presence = has_layout(Options, join_lobby_with_presence)
        ? (Options->bPresenceEnabled ? "true" : "false") : "null";
    std::string safe = "{";
    safe += details_context(has_layout(Options) ? Options->LobbyDetailsHandle : nullptr);
    safe += std::string(",\"presence\":") + presence + "}";
    forward_async("EOS_Lobby_JoinLobby", function, Handle, Options, ClientData, CompletionDelegate,
                  &on_join_lobby, has_layout(Options) ? Options->LocalUserId : nullptr,
                  std::move(safe));
}

EOS_DECLARE_FUNC(void) EOS_Lobby_JoinLobbyById(EOS_HLobby Handle, const EOS_Lobby_JoinLobbyByIdOptions* Options,
                                              void* ClientData, const EOS_Lobby_OnJoinLobbyByIdCallback CompletionDelegate) {
    const auto function = eos_trace::original<decltype(&EOS_Lobby_JoinLobbyById)>("EOS_Lobby_JoinLobbyById");
    forward_async("EOS_Lobby_JoinLobbyById", function, Handle, Options, ClientData, CompletionDelegate,
                  &on_join_lobby_by_id, has_layout(Options) ? Options->LocalUserId : nullptr,
                  lobby_safe(has_layout(Options) ? Options->LobbyId : nullptr));
}

EOS_DECLARE_FUNC(void) EOS_Lobby_LeaveLobby(EOS_HLobby Handle, const EOS_Lobby_LeaveLobbyOptions* Options,
                                           void* ClientData, const EOS_Lobby_OnLeaveLobbyCallback CompletionDelegate) {
    const auto function = eos_trace::original<decltype(&EOS_Lobby_LeaveLobby)>("EOS_Lobby_LeaveLobby");
    forward_async("EOS_Lobby_LeaveLobby", function, Handle, Options, ClientData, CompletionDelegate,
                  &on_leave_lobby, has_layout(Options) ? Options->LocalUserId : nullptr,
                  lobby_safe(has_layout(Options) ? Options->LobbyId : nullptr));
}

EOS_DECLARE_FUNC(void) EOS_Lobby_UpdateLobby(EOS_HLobby Handle, const EOS_Lobby_UpdateLobbyOptions* Options,
                                            void* ClientData, const EOS_Lobby_OnUpdateLobbyCallback CompletionDelegate) {
    const auto function = eos_trace::original<decltype(&EOS_Lobby_UpdateLobby)>("EOS_Lobby_UpdateLobby");
    forward_async("EOS_Lobby_UpdateLobby", function, Handle, Options, ClientData, CompletionDelegate,
                  &on_update_lobby, nullptr, "{}");
}

EOS_DECLARE_FUNC(void) EOS_LobbySearch_Find(EOS_HLobbySearch Handle, const EOS_LobbySearch_FindOptions* Options,
                                           void* ClientData, const EOS_LobbySearch_OnFindCallback CompletionDelegate) {
    const auto function = eos_trace::original<decltype(&EOS_LobbySearch_Find)>("EOS_LobbySearch_Find");
    forward_async("EOS_LobbySearch_Find", function, Handle, Options, ClientData, CompletionDelegate,
                  &on_find_lobby, has_layout(Options) ? Options->LocalUserId : nullptr,
                  "{" + search_context(Handle) + "}");
}

EOS_DECLARE_FUNC(void) EOS_Lobby_PromoteMember(EOS_HLobby Handle, const EOS_Lobby_PromoteMemberOptions* Options,
                                              void* ClientData, const EOS_Lobby_OnPromoteMemberCallback CompletionDelegate) {
    const auto valid = has_layout(Options);
    auto safe = std::string("{\"lobby_id\":") + eos_trace::pseudonym_lobby(valid ? Options->LobbyId : nullptr) +
                ",\"target_user\":" + eos_trace::pseudonym(valid ? Options->TargetUserId : nullptr) + "}";
    forward_async("EOS_Lobby_PromoteMember",
        eos_trace::original<decltype(&EOS_Lobby_PromoteMember)>("EOS_Lobby_PromoteMember"),
        Handle, Options, ClientData, CompletionDelegate, &on_promote_member,
        valid ? Options->LocalUserId : nullptr, std::move(safe));
}

EOS_DECLARE_FUNC(void) EOS_Lobby_KickMember(EOS_HLobby Handle, const EOS_Lobby_KickMemberOptions* Options,
                                           void* ClientData, const EOS_Lobby_OnKickMemberCallback CompletionDelegate) {
    const auto valid = has_layout(Options);
    auto safe = std::string("{\"lobby_id\":") + eos_trace::pseudonym_lobby(valid ? Options->LobbyId : nullptr) +
                ",\"target_user\":" + eos_trace::pseudonym(valid ? Options->TargetUserId : nullptr) + "}";
    forward_async("EOS_Lobby_KickMember",
        eos_trace::original<decltype(&EOS_Lobby_KickMember)>("EOS_Lobby_KickMember"),
        Handle, Options, ClientData, CompletionDelegate, &on_kick_member,
        valid ? Options->LocalUserId : nullptr, std::move(safe));
}

EOS_DECLARE_FUNC(void) EOS_Lobby_HardMuteMember(EOS_HLobby Handle, const EOS_Lobby_HardMuteMemberOptions* Options,
                                               void* ClientData, const EOS_Lobby_OnHardMuteMemberCallback CompletionDelegate) {
    const auto valid = has_layout(Options);
    auto safe = std::string("{\"lobby_id\":") + eos_trace::pseudonym_lobby(valid ? Options->LobbyId : nullptr) +
                ",\"target_user\":" + eos_trace::pseudonym(valid ? Options->TargetUserId : nullptr) +
                ",\"hard_mute\":" + (valid && Options->bHardMute ? "true" : "false") + "}";
    forward_async("EOS_Lobby_HardMuteMember",
        eos_trace::original<decltype(&EOS_Lobby_HardMuteMember)>("EOS_Lobby_HardMuteMember"),
        Handle, Options, ClientData, CompletionDelegate, &on_hard_mute_member,
        valid ? Options->LocalUserId : nullptr, std::move(safe));
}

EOS_DECLARE_FUNC(void) EOS_Lobby_SendInvite(EOS_HLobby Handle, const EOS_Lobby_SendInviteOptions* Options,
                                           void* ClientData, const EOS_Lobby_OnSendInviteCallback CompletionDelegate) {
    const auto valid = has_layout(Options);
    auto safe = std::string("{\"lobby_id\":") + eos_trace::pseudonym_lobby(valid ? Options->LobbyId : nullptr) +
                ",\"target_user\":" + eos_trace::pseudonym(valid ? Options->TargetUserId : nullptr) + "}";
    forward_async("EOS_Lobby_SendInvite",
        eos_trace::original<decltype(&EOS_Lobby_SendInvite)>("EOS_Lobby_SendInvite"),
        Handle, Options, ClientData, CompletionDelegate, &on_send_invite,
        valid ? Options->LocalUserId : nullptr, std::move(safe));
}

EOS_DECLARE_FUNC(void) EOS_Lobby_RejectInvite(EOS_HLobby Handle, const EOS_Lobby_RejectInviteOptions* Options,
                                             void* ClientData, const EOS_Lobby_OnRejectInviteCallback CompletionDelegate) {
    const auto valid = has_layout(Options);
    auto safe = std::string("{\"invite_id_present\":") + (valid && Options->InviteId ? "true" : "false") + "}";
    forward_async("EOS_Lobby_RejectInvite",
        eos_trace::original<decltype(&EOS_Lobby_RejectInvite)>("EOS_Lobby_RejectInvite"),
        Handle, Options, ClientData, CompletionDelegate, &on_reject_invite,
        valid ? Options->LocalUserId : nullptr, std::move(safe));
}

EOS_DECLARE_FUNC(void) EOS_Lobby_QueryInvites(EOS_HLobby Handle, const EOS_Lobby_QueryInvitesOptions* Options,
                                             void* ClientData, const EOS_Lobby_OnQueryInvitesCallback CompletionDelegate) {
    const auto valid = has_layout(Options);
    forward_async("EOS_Lobby_QueryInvites",
        eos_trace::original<decltype(&EOS_Lobby_QueryInvites)>("EOS_Lobby_QueryInvites"),
        Handle, Options, ClientData, CompletionDelegate, &on_query_invites,
        valid ? Options->LocalUserId : nullptr, "{}");
}

EOS_DECLARE_FUNC(void) EOS_Lobby_JoinRTCRoom(EOS_HLobby Handle, const EOS_Lobby_JoinRTCRoomOptions* Options,
                                            void* ClientData, const EOS_Lobby_OnJoinRTCRoomCallback CompletionDelegate) {
    const auto valid = has_layout(Options);
    forward_async("EOS_Lobby_JoinRTCRoom",
        eos_trace::original<decltype(&EOS_Lobby_JoinRTCRoom)>("EOS_Lobby_JoinRTCRoom"),
        Handle, Options, ClientData, CompletionDelegate, &on_join_rtc_room,
        valid ? Options->LocalUserId : nullptr, lobby_safe(valid ? Options->LobbyId : nullptr));
}

EOS_DECLARE_FUNC(void) EOS_Lobby_LeaveRTCRoom(EOS_HLobby Handle, const EOS_Lobby_LeaveRTCRoomOptions* Options,
                                             void* ClientData, const EOS_Lobby_OnLeaveRTCRoomCallback CompletionDelegate) {
    const auto valid = has_layout(Options);
    forward_async("EOS_Lobby_LeaveRTCRoom",
        eos_trace::original<decltype(&EOS_Lobby_LeaveRTCRoom)>("EOS_Lobby_LeaveRTCRoom"),
        Handle, Options, ClientData, CompletionDelegate, &on_leave_rtc_room,
        valid ? Options->LocalUserId : nullptr, lobby_safe(valid ? Options->LobbyId : nullptr));
}

EOS_DECLARE_FUNC(EOS_NotificationId) EOS_Lobby_AddNotifyLobbyUpdateReceived(
    EOS_HLobby Handle, const EOS_Lobby_AddNotifyLobbyUpdateReceivedOptions* Options,
    void* ClientData, const EOS_Lobby_OnLobbyUpdateReceivedCallback NotificationFn) {
    return add_notification("EOS_Lobby_AddNotifyLobbyUpdateReceived", lobby_update_notifications,
        eos_trace::original<decltype(&EOS_Lobby_AddNotifyLobbyUpdateReceived)>(
            "EOS_Lobby_AddNotifyLobbyUpdateReceived"),
        Handle, Options, ClientData, NotificationFn, &on_lobby_update);
}

EOS_DECLARE_FUNC(void) EOS_Lobby_RemoveNotifyLobbyUpdateReceived(EOS_HLobby Handle, EOS_NotificationId InId) {
    remove_notification("EOS_Lobby_RemoveNotifyLobbyUpdateReceived", lobby_update_notifications,
        eos_trace::original<decltype(&EOS_Lobby_RemoveNotifyLobbyUpdateReceived)>(
            "EOS_Lobby_RemoveNotifyLobbyUpdateReceived"), Handle, InId);
}

EOS_DECLARE_FUNC(EOS_NotificationId) EOS_Lobby_AddNotifyLobbyMemberUpdateReceived(
    EOS_HLobby Handle, const EOS_Lobby_AddNotifyLobbyMemberUpdateReceivedOptions* Options,
    void* ClientData, const EOS_Lobby_OnLobbyMemberUpdateReceivedCallback NotificationFn) {
    return add_notification("EOS_Lobby_AddNotifyLobbyMemberUpdateReceived", member_update_notifications,
        eos_trace::original<decltype(&EOS_Lobby_AddNotifyLobbyMemberUpdateReceived)>(
            "EOS_Lobby_AddNotifyLobbyMemberUpdateReceived"),
        Handle, Options, ClientData, NotificationFn, &on_member_update);
}

EOS_DECLARE_FUNC(void) EOS_Lobby_RemoveNotifyLobbyMemberUpdateReceived(EOS_HLobby Handle, EOS_NotificationId InId) {
    remove_notification("EOS_Lobby_RemoveNotifyLobbyMemberUpdateReceived", member_update_notifications,
        eos_trace::original<decltype(&EOS_Lobby_RemoveNotifyLobbyMemberUpdateReceived)>(
            "EOS_Lobby_RemoveNotifyLobbyMemberUpdateReceived"), Handle, InId);
}

EOS_DECLARE_FUNC(EOS_NotificationId) EOS_Lobby_AddNotifyLobbyMemberStatusReceived(
    EOS_HLobby Handle, const EOS_Lobby_AddNotifyLobbyMemberStatusReceivedOptions* Options,
    void* ClientData, const EOS_Lobby_OnLobbyMemberStatusReceivedCallback NotificationFn) {
    return add_notification("EOS_Lobby_AddNotifyLobbyMemberStatusReceived", member_status_notifications,
        eos_trace::original<decltype(&EOS_Lobby_AddNotifyLobbyMemberStatusReceived)>(
            "EOS_Lobby_AddNotifyLobbyMemberStatusReceived"),
        Handle, Options, ClientData, NotificationFn, &on_member_status);
}

EOS_DECLARE_FUNC(void) EOS_Lobby_RemoveNotifyLobbyMemberStatusReceived(EOS_HLobby Handle, EOS_NotificationId InId) {
    remove_notification("EOS_Lobby_RemoveNotifyLobbyMemberStatusReceived", member_status_notifications,
        eos_trace::original<decltype(&EOS_Lobby_RemoveNotifyLobbyMemberStatusReceived)>(
            "EOS_Lobby_RemoveNotifyLobbyMemberStatusReceived"), Handle, InId);
}

EOS_DECLARE_FUNC(EOS_NotificationId) EOS_Lobby_AddNotifyLobbyInviteReceived(
    EOS_HLobby Handle, const EOS_Lobby_AddNotifyLobbyInviteReceivedOptions* Options,
    void* ClientData, const EOS_Lobby_OnLobbyInviteReceivedCallback NotificationFn) {
    return add_notification("EOS_Lobby_AddNotifyLobbyInviteReceived", invite_received_notifications,
        eos_trace::original<decltype(&EOS_Lobby_AddNotifyLobbyInviteReceived)>("EOS_Lobby_AddNotifyLobbyInviteReceived"),
        Handle, Options, ClientData, NotificationFn, &on_invite_received);
}
EOS_DECLARE_FUNC(void) EOS_Lobby_RemoveNotifyLobbyInviteReceived(EOS_HLobby Handle, EOS_NotificationId InId) {
    remove_notification("EOS_Lobby_RemoveNotifyLobbyInviteReceived", invite_received_notifications,
        eos_trace::original<decltype(&EOS_Lobby_RemoveNotifyLobbyInviteReceived)>("EOS_Lobby_RemoveNotifyLobbyInviteReceived"),
        Handle, InId);
}

EOS_DECLARE_FUNC(EOS_NotificationId) EOS_Lobby_AddNotifyLobbyInviteAccepted(
    EOS_HLobby Handle, const EOS_Lobby_AddNotifyLobbyInviteAcceptedOptions* Options,
    void* ClientData, const EOS_Lobby_OnLobbyInviteAcceptedCallback NotificationFn) {
    return add_notification("EOS_Lobby_AddNotifyLobbyInviteAccepted", invite_accepted_notifications,
        eos_trace::original<decltype(&EOS_Lobby_AddNotifyLobbyInviteAccepted)>("EOS_Lobby_AddNotifyLobbyInviteAccepted"),
        Handle, Options, ClientData, NotificationFn, &on_invite_accepted);
}
EOS_DECLARE_FUNC(void) EOS_Lobby_RemoveNotifyLobbyInviteAccepted(EOS_HLobby Handle, EOS_NotificationId InId) {
    remove_notification("EOS_Lobby_RemoveNotifyLobbyInviteAccepted", invite_accepted_notifications,
        eos_trace::original<decltype(&EOS_Lobby_RemoveNotifyLobbyInviteAccepted)>("EOS_Lobby_RemoveNotifyLobbyInviteAccepted"),
        Handle, InId);
}

EOS_DECLARE_FUNC(EOS_NotificationId) EOS_Lobby_AddNotifyLobbyInviteRejected(
    EOS_HLobby Handle, const EOS_Lobby_AddNotifyLobbyInviteRejectedOptions* Options,
    void* ClientData, const EOS_Lobby_OnLobbyInviteRejectedCallback NotificationFn) {
    return add_notification("EOS_Lobby_AddNotifyLobbyInviteRejected", invite_rejected_notifications,
        eos_trace::original<decltype(&EOS_Lobby_AddNotifyLobbyInviteRejected)>("EOS_Lobby_AddNotifyLobbyInviteRejected"),
        Handle, Options, ClientData, NotificationFn, &on_invite_rejected);
}
EOS_DECLARE_FUNC(void) EOS_Lobby_RemoveNotifyLobbyInviteRejected(EOS_HLobby Handle, EOS_NotificationId InId) {
    remove_notification("EOS_Lobby_RemoveNotifyLobbyInviteRejected", invite_rejected_notifications,
        eos_trace::original<decltype(&EOS_Lobby_RemoveNotifyLobbyInviteRejected)>("EOS_Lobby_RemoveNotifyLobbyInviteRejected"),
        Handle, InId);
}

EOS_DECLARE_FUNC(EOS_NotificationId) EOS_Lobby_AddNotifyJoinLobbyAccepted(
    EOS_HLobby Handle, const EOS_Lobby_AddNotifyJoinLobbyAcceptedOptions* Options,
    void* ClientData, const EOS_Lobby_OnJoinLobbyAcceptedCallback NotificationFn) {
    return add_notification("EOS_Lobby_AddNotifyJoinLobbyAccepted", join_accepted_notifications,
        eos_trace::original<decltype(&EOS_Lobby_AddNotifyJoinLobbyAccepted)>("EOS_Lobby_AddNotifyJoinLobbyAccepted"),
        Handle, Options, ClientData, NotificationFn, &on_join_accepted);
}
EOS_DECLARE_FUNC(void) EOS_Lobby_RemoveNotifyJoinLobbyAccepted(EOS_HLobby Handle, EOS_NotificationId InId) {
    remove_notification("EOS_Lobby_RemoveNotifyJoinLobbyAccepted", join_accepted_notifications,
        eos_trace::original<decltype(&EOS_Lobby_RemoveNotifyJoinLobbyAccepted)>("EOS_Lobby_RemoveNotifyJoinLobbyAccepted"),
        Handle, InId);
}

EOS_DECLARE_FUNC(EOS_NotificationId) EOS_Lobby_AddNotifySendLobbyNativeInviteRequested(
    EOS_HLobby Handle, const EOS_Lobby_AddNotifySendLobbyNativeInviteRequestedOptions* Options,
    void* ClientData, const EOS_Lobby_OnSendLobbyNativeInviteRequestedCallback NotificationFn) {
    return add_notification("EOS_Lobby_AddNotifySendLobbyNativeInviteRequested", native_invite_notifications,
        eos_trace::original<decltype(&EOS_Lobby_AddNotifySendLobbyNativeInviteRequested)>(
            "EOS_Lobby_AddNotifySendLobbyNativeInviteRequested"),
        Handle, Options, ClientData, NotificationFn, &on_native_invite);
}
EOS_DECLARE_FUNC(void) EOS_Lobby_RemoveNotifySendLobbyNativeInviteRequested(EOS_HLobby Handle, EOS_NotificationId InId) {
    remove_notification("EOS_Lobby_RemoveNotifySendLobbyNativeInviteRequested", native_invite_notifications,
        eos_trace::original<decltype(&EOS_Lobby_RemoveNotifySendLobbyNativeInviteRequested)>(
            "EOS_Lobby_RemoveNotifySendLobbyNativeInviteRequested"), Handle, InId);
}

EOS_DECLARE_FUNC(EOS_NotificationId) EOS_Lobby_AddNotifyRTCRoomConnectionChanged(
    EOS_HLobby Handle, const EOS_Lobby_AddNotifyRTCRoomConnectionChangedOptions* Options,
    void* ClientData, const EOS_Lobby_OnRTCRoomConnectionChangedCallback NotificationFn) {
    return add_notification("EOS_Lobby_AddNotifyRTCRoomConnectionChanged", rtc_connection_notifications,
        eos_trace::original<decltype(&EOS_Lobby_AddNotifyRTCRoomConnectionChanged)>(
            "EOS_Lobby_AddNotifyRTCRoomConnectionChanged"),
        Handle, Options, ClientData, NotificationFn, &on_rtc_connection);
}
EOS_DECLARE_FUNC(void) EOS_Lobby_RemoveNotifyRTCRoomConnectionChanged(EOS_HLobby Handle, EOS_NotificationId InId) {
    remove_notification("EOS_Lobby_RemoveNotifyRTCRoomConnectionChanged", rtc_connection_notifications,
        eos_trace::original<decltype(&EOS_Lobby_RemoveNotifyRTCRoomConnectionChanged)>(
            "EOS_Lobby_RemoveNotifyRTCRoomConnectionChanged"), Handle, InId);
}

EOS_DECLARE_FUNC(EOS_NotificationId) EOS_Lobby_AddNotifyLeaveLobbyRequested(
    EOS_HLobby Handle, const EOS_Lobby_AddNotifyLeaveLobbyRequestedOptions* Options,
    void* ClientData, const EOS_Lobby_OnLeaveLobbyRequestedCallback NotificationFn) {
    return add_notification("EOS_Lobby_AddNotifyLeaveLobbyRequested", leave_requested_notifications,
        eos_trace::original<decltype(&EOS_Lobby_AddNotifyLeaveLobbyRequested)>("EOS_Lobby_AddNotifyLeaveLobbyRequested"),
        Handle, Options, ClientData, NotificationFn, &on_leave_requested);
}
EOS_DECLARE_FUNC(void) EOS_Lobby_RemoveNotifyLeaveLobbyRequested(EOS_HLobby Handle, EOS_NotificationId InId) {
    remove_notification("EOS_Lobby_RemoveNotifyLeaveLobbyRequested", leave_requested_notifications,
        eos_trace::original<decltype(&EOS_Lobby_RemoveNotifyLeaveLobbyRequested)>("EOS_Lobby_RemoveNotifyLeaveLobbyRequested"),
        Handle, InId);
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_Lobby_UpdateLobbyModification(
    EOS_HLobby Handle, const EOS_Lobby_UpdateLobbyModificationOptions* Options,
    EOS_HLobbyModification* OutLobbyModificationHandle) {
    auto call = option_event(Options, has_layout(Options) ? Options->LocalUserId : nullptr,
                             lobby_safe(has_layout(Options) ? Options->LobbyId : nullptr));
    const auto order = eos_trace::log_event("call", "EOS_Lobby_UpdateLobbyModification", call);
    const auto function = eos_trace::original<decltype(&EOS_Lobby_UpdateLobbyModification)>(
        "EOS_Lobby_UpdateLobbyModification");
    const auto result = function ? function(Handle, Options, OutLobbyModificationHandle) : missing_result();
    log_result_return("EOS_Lobby_UpdateLobbyModification", call, result, order);
    return result;
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_Lobby_CreateLobbySearch(
    EOS_HLobby Handle, const EOS_Lobby_CreateLobbySearchOptions* Options,
    EOS_HLobbySearch* OutLobbySearchHandle) {
    auto call = option_event(Options, nullptr,
        std::string("{\"max_results\":") + std::to_string(has_layout(Options) ? Options->MaxResults : 0) + "}");
    const auto order = eos_trace::log_event("call", "EOS_Lobby_CreateLobbySearch", call);
    const auto function = eos_trace::original<decltype(&EOS_Lobby_CreateLobbySearch)>("EOS_Lobby_CreateLobbySearch");
    const auto result = function ? function(Handle, Options, OutLobbySearchHandle) : missing_result();
    if (result_code(result) == result_code(EOS_EResult::EOS_Success) &&
        OutLobbySearchHandle && *OutLobbySearchHandle)
        bind_search_lobby(*OutLobbySearchHandle, Handle);
    auto returned = call;
    returned.result = result_code(result);
    returned.request_order = order;
    returned.safe_json = std::string("{\"max_results\":") +
        std::to_string(has_layout(Options) ? Options->MaxResults : 0) +
        ",\"search_handle\":" +
        eos_trace::pseudonym_handle("search",
            (result_code(result) == result_code(EOS_EResult::EOS_Success) &&
             OutLobbySearchHandle) ? *OutLobbySearchHandle : nullptr) + "}";
    eos_trace::log_event("return", "EOS_Lobby_CreateLobbySearch", returned);
    return result;
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_Lobby_CopyLobbyDetailsHandle(
    EOS_HLobby Handle, const EOS_Lobby_CopyLobbyDetailsHandleOptions* Options,
    EOS_HLobbyDetails* OutLobbyDetailsHandle) {
    auto call = option_event(Options, has_layout(Options) ? Options->LocalUserId : nullptr,
                             lobby_safe(has_layout(Options) ? Options->LobbyId : nullptr));
    const auto order = eos_trace::log_event("call", "EOS_Lobby_CopyLobbyDetailsHandle", call);
    const auto function = eos_trace::original<decltype(&EOS_Lobby_CopyLobbyDetailsHandle)>(
        "EOS_Lobby_CopyLobbyDetailsHandle");
    const auto result = function ? function(Handle, Options, OutLobbyDetailsHandle) : missing_result();
    if (result_code(result) == result_code(EOS_EResult::EOS_Success) &&
        OutLobbyDetailsHandle && *OutLobbyDetailsHandle) {
        bind_details_lobby(*OutLobbyDetailsHandle, Handle,
                           has_layout(Options) ? Options->LobbyId : nullptr);
    }
    auto returned = call;
    returned.result = result_code(result);
    returned.request_order = order;
    returned.safe_json = "{" + details_context(
        (result_code(result) == result_code(EOS_EResult::EOS_Success) &&
         OutLobbyDetailsHandle) ? *OutLobbyDetailsHandle : nullptr) + "}";
    eos_trace::log_event("return", "EOS_Lobby_CopyLobbyDetailsHandle", returned);
    return result;
}

EOS_DECLARE_FUNC(uint32_t) EOS_Lobby_GetInviteCount(
    EOS_HLobby Handle, const EOS_Lobby_GetInviteCountOptions* Options) {
    auto call = option_event(Options, has_layout(Options) ? Options->LocalUserId : nullptr, "{}");
    const auto order = eos_trace::log_event("call", "EOS_Lobby_GetInviteCount", call);
    const auto function = eos_trace::original<decltype(&EOS_Lobby_GetInviteCount)>("EOS_Lobby_GetInviteCount");
    const auto count = function ? function(Handle, Options) : 0;
    call.request_order = order;
    call.safe_json = std::string("{\"count\":") + std::to_string(count) + "}";
    eos_trace::log_event("return", "EOS_Lobby_GetInviteCount", call);
    return count;
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_Lobby_GetInviteIdByIndex(
    EOS_HLobby Handle, const EOS_Lobby_GetInviteIdByIndexOptions* Options,
    char* OutBuffer, int32_t* InOutBufferLength) {
    const auto valid = has_layout(Options);
    auto call = option_event(Options, valid ? Options->LocalUserId : nullptr,
                             std::string("{\"index\":") + std::to_string(valid ? Options->Index : 0) + "}");
    const auto order = eos_trace::log_event("call", "EOS_Lobby_GetInviteIdByIndex", call);
    const auto function = eos_trace::original<decltype(&EOS_Lobby_GetInviteIdByIndex)>("EOS_Lobby_GetInviteIdByIndex");
    const auto result = function ? function(Handle, Options, OutBuffer, InOutBufferLength) : missing_result();
    auto returned = call; returned.request_order = order; returned.result = result_code(result);
    if (result_code(result) == result_code(EOS_EResult::EOS_Success) && InOutBufferLength)
        returned.safe_json = std::string("{\"index\":") + std::to_string(valid ? Options->Index : 0) +
                             ",\"invite_id_redacted\":true,\"buffer_length\":" +
                             std::to_string(*InOutBufferLength) + "}";
    eos_trace::log_event("return", "EOS_Lobby_GetInviteIdByIndex", returned);
    return result;
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_Lobby_CopyLobbyDetailsHandleByInviteId(
    EOS_HLobby Handle, const EOS_Lobby_CopyLobbyDetailsHandleByInviteIdOptions* Options,
    EOS_HLobbyDetails* OutLobbyDetailsHandle) {
    auto call = option_event(Options, nullptr, std::string("{\"invite_id_present\":") +
                             (has_layout(Options) && Options->InviteId ? "true" : "false") + "}");
    const auto order = eos_trace::log_event("call", "EOS_Lobby_CopyLobbyDetailsHandleByInviteId", call);
    const auto function = eos_trace::original<decltype(&EOS_Lobby_CopyLobbyDetailsHandleByInviteId)>(
        "EOS_Lobby_CopyLobbyDetailsHandleByInviteId");
    const auto result = function ? function(Handle, Options, OutLobbyDetailsHandle) : missing_result();
    log_result_return("EOS_Lobby_CopyLobbyDetailsHandleByInviteId", call, result, order);
    return result;
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_Lobby_CopyLobbyDetailsHandleByUiEventId(
    EOS_HLobby Handle, const EOS_Lobby_CopyLobbyDetailsHandleByUiEventIdOptions* Options,
    EOS_HLobbyDetails* OutLobbyDetailsHandle) {
    auto call = option_event(Options, nullptr, "{\"ui_event_id_redacted\":true}");
    const auto order = eos_trace::log_event("call", "EOS_Lobby_CopyLobbyDetailsHandleByUiEventId", call);
    const auto function = eos_trace::original<decltype(&EOS_Lobby_CopyLobbyDetailsHandleByUiEventId)>(
        "EOS_Lobby_CopyLobbyDetailsHandleByUiEventId");
    const auto result = function ? function(Handle, Options, OutLobbyDetailsHandle) : missing_result();
    log_result_return("EOS_Lobby_CopyLobbyDetailsHandleByUiEventId", call, result, order);
    return result;
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_Lobby_GetRTCRoomName(
    EOS_HLobby Handle, const EOS_Lobby_GetRTCRoomNameOptions* Options,
    char* OutBuffer, uint32_t* InOutBufferLength) {
    const auto valid = has_layout(Options);
    auto call = option_event(Options, valid ? Options->LocalUserId : nullptr,
                             lobby_safe(valid ? Options->LobbyId : nullptr));
    const auto order = eos_trace::log_event("call", "EOS_Lobby_GetRTCRoomName", call);
    const auto function = eos_trace::original<decltype(&EOS_Lobby_GetRTCRoomName)>("EOS_Lobby_GetRTCRoomName");
    const auto result = function ? function(Handle, Options, OutBuffer, InOutBufferLength) : missing_result();
    auto returned = call; returned.request_order = order; returned.result = result_code(result);
    if (result_code(result) == result_code(EOS_EResult::EOS_Success) && InOutBufferLength)
        returned.safe_json = std::string("{\"lobby_id\":") + eos_trace::pseudonym_lobby(valid ? Options->LobbyId : nullptr) +
                             ",\"room_name_redacted\":true,\"buffer_length\":" +
                             std::to_string(*InOutBufferLength) + "}";
    eos_trace::log_event("return", "EOS_Lobby_GetRTCRoomName", returned);
    return result;
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_Lobby_IsRTCRoomConnected(
    EOS_HLobby Handle, const EOS_Lobby_IsRTCRoomConnectedOptions* Options, EOS_Bool* bOutIsConnected) {
    const auto valid = has_layout(Options);
    auto call = option_event(Options, valid ? Options->LocalUserId : nullptr,
                             lobby_safe(valid ? Options->LobbyId : nullptr));
    const auto order = eos_trace::log_event("call", "EOS_Lobby_IsRTCRoomConnected", call);
    const auto function = eos_trace::original<decltype(&EOS_Lobby_IsRTCRoomConnected)>("EOS_Lobby_IsRTCRoomConnected");
    const auto result = function ? function(Handle, Options, bOutIsConnected) : missing_result();
    auto returned = call; returned.request_order = order; returned.result = result_code(result);
    if (result_code(result) == result_code(EOS_EResult::EOS_Success) && bOutIsConnected)
        returned.safe_json = std::string("{\"lobby_id\":") + eos_trace::pseudonym_lobby(valid ? Options->LobbyId : nullptr) +
                             ",\"connected\":" + (*bOutIsConnected ? "true" : "false") + "}";
    eos_trace::log_event("return", "EOS_Lobby_IsRTCRoomConnected", returned);
    return result;
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_Lobby_GetConnectString(
    EOS_HLobby Handle, const EOS_Lobby_GetConnectStringOptions* Options,
    char* OutBuffer, uint32_t* InOutBufferLength) {
    const auto valid = has_layout(Options);
    auto call = option_event(Options, valid ? Options->LocalUserId : nullptr,
                             lobby_safe(valid ? Options->LobbyId : nullptr));
    const auto order = eos_trace::log_event("call", "EOS_Lobby_GetConnectString", call);
    const auto function = eos_trace::original<decltype(&EOS_Lobby_GetConnectString)>("EOS_Lobby_GetConnectString");
    const auto result = function ? function(Handle, Options, OutBuffer, InOutBufferLength) : missing_result();
    auto returned = call; returned.request_order = order; returned.result = result_code(result);
    if (result_code(result) == result_code(EOS_EResult::EOS_Success) && InOutBufferLength)
        returned.safe_json = std::string("{\"lobby_id\":") + eos_trace::pseudonym_lobby(valid ? Options->LobbyId : nullptr) +
                             ",\"connect_string_redacted\":true,\"buffer_length\":" +
                             std::to_string(*InOutBufferLength) + "}";
    eos_trace::log_event("return", "EOS_Lobby_GetConnectString", returned);
    return result;
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_Lobby_ParseConnectString(
    EOS_HLobby Handle, const EOS_Lobby_ParseConnectStringOptions* Options,
    char* OutBuffer, uint32_t* InOutBufferLength) {
    auto call = option_event(Options, nullptr, std::string("{\"connect_string_present\":") +
                             (has_layout(Options) && Options->ConnectString ? "true" : "false") + "}");
    const auto order = eos_trace::log_event("call", "EOS_Lobby_ParseConnectString", call);
    const auto function = eos_trace::original<decltype(&EOS_Lobby_ParseConnectString)>("EOS_Lobby_ParseConnectString");
    const auto result = function ? function(Handle, Options, OutBuffer, InOutBufferLength) : missing_result();
    auto returned = call; returned.request_order = order; returned.result = result_code(result);
    if (result_code(result) == result_code(EOS_EResult::EOS_Success) && InOutBufferLength)
        returned.safe_json = std::string("{\"connect_string_redacted\":true,\"buffer_length\":") +
                             std::to_string(*InOutBufferLength) + "}";
    eos_trace::log_event("return", "EOS_Lobby_ParseConnectString", returned);
    return result;
}

namespace {
template <typename Function, typename Handle, typename Options>
EOS_EResult invoke_result(const char* name, Function function, Handle handle,
                          const Options* options, event_data call) {
    const auto order = eos_trace::log_event("call", name, call);
    const auto result = function ? function(handle, options) : missing_result();
    log_result_return(name, call, result, order);
    return result;
}
} // namespace

EOS_DECLARE_FUNC(EOS_EResult) EOS_LobbyModification_SetBucketId(
    EOS_HLobbyModification Handle, const EOS_LobbyModification_SetBucketIdOptions* Options) {
    auto call = option_event(Options, nullptr, std::string("{\"bucket_present\":") +
                             (has_layout(Options) && Options->BucketId ? "true" : "false") + "}");
    return invoke_result("EOS_LobbyModification_SetBucketId",
        eos_trace::original<decltype(&EOS_LobbyModification_SetBucketId)>("EOS_LobbyModification_SetBucketId"),
        Handle, Options, std::move(call));
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_LobbyModification_SetPermissionLevel(
    EOS_HLobbyModification Handle, const EOS_LobbyModification_SetPermissionLevelOptions* Options) {
    auto call = option_event(Options, nullptr, std::string("{\"permission\":") +
        std::to_string(has_layout(Options) ? static_cast<std::int32_t>(Options->PermissionLevel) : -1) + "}");
    return invoke_result("EOS_LobbyModification_SetPermissionLevel",
        eos_trace::original<decltype(&EOS_LobbyModification_SetPermissionLevel)>("EOS_LobbyModification_SetPermissionLevel"),
        Handle, Options, std::move(call));
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_LobbyModification_SetMaxMembers(
    EOS_HLobbyModification Handle, const EOS_LobbyModification_SetMaxMembersOptions* Options) {
    auto call = option_event(Options, nullptr, std::string("{\"max_members\":") +
        std::to_string(has_layout(Options) ? Options->MaxMembers : 0) + "}");
    return invoke_result("EOS_LobbyModification_SetMaxMembers",
        eos_trace::original<decltype(&EOS_LobbyModification_SetMaxMembers)>("EOS_LobbyModification_SetMaxMembers"),
        Handle, Options, std::move(call));
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_LobbyModification_SetInvitesAllowed(
    EOS_HLobbyModification Handle, const EOS_LobbyModification_SetInvitesAllowedOptions* Options) {
    auto call = option_event(Options, nullptr, std::string("{\"invites_allowed\":") +
        (has_layout(Options) && Options->bInvitesAllowed ? "true" : "false") + "}");
    return invoke_result("EOS_LobbyModification_SetInvitesAllowed",
        eos_trace::original<decltype(&EOS_LobbyModification_SetInvitesAllowed)>("EOS_LobbyModification_SetInvitesAllowed"),
        Handle, Options, std::move(call));
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_LobbyModification_AddAttribute(
    EOS_HLobbyModification Handle, const EOS_LobbyModification_AddAttributeOptions* Options) {
    auto safe = std::string("{\"attribute\":") +
                eos_trace::attribute_json(has_layout(Options) ? Options->Attribute : nullptr) +
                // Both fields were already present in the v1 layout. The v2 API revision did not
                // append Visibility, so retaining it for v1 is safe and preserves trace fidelity.
                ",\"visibility\":" + (has_layout(Options)
                    ? std::to_string(static_cast<std::int32_t>(Options->Visibility)) : "null") + "}";
    return invoke_result("EOS_LobbyModification_AddAttribute",
        eos_trace::original<decltype(&EOS_LobbyModification_AddAttribute)>("EOS_LobbyModification_AddAttribute"),
        Handle, Options, option_event(Options, nullptr, std::move(safe)));
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_LobbyModification_RemoveAttribute(
    EOS_HLobbyModification Handle, const EOS_LobbyModification_RemoveAttributeOptions* Options) {
    auto safe = std::string("{\"attribute_key\":") + eos_trace::json_string(has_layout(Options) ? Options->Key : nullptr, 64) + "}";
    return invoke_result("EOS_LobbyModification_RemoveAttribute",
        eos_trace::original<decltype(&EOS_LobbyModification_RemoveAttribute)>("EOS_LobbyModification_RemoveAttribute"),
        Handle, Options, option_event(Options, nullptr, std::move(safe)));
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_LobbyModification_AddMemberAttribute(
    EOS_HLobbyModification Handle, const EOS_LobbyModification_AddMemberAttributeOptions* Options) {
    auto safe = std::string("{\"attribute\":") +
                eos_trace::attribute_json(has_layout(Options) ? Options->Attribute : nullptr) +
                ",\"visibility\":" + (has_layout(Options)
                    ? std::to_string(static_cast<std::int32_t>(Options->Visibility)) : "null") + "}";
    return invoke_result("EOS_LobbyModification_AddMemberAttribute",
        eos_trace::original<decltype(&EOS_LobbyModification_AddMemberAttribute)>("EOS_LobbyModification_AddMemberAttribute"),
        Handle, Options, option_event(Options, nullptr, std::move(safe)));
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_LobbyModification_RemoveMemberAttribute(
    EOS_HLobbyModification Handle, const EOS_LobbyModification_RemoveMemberAttributeOptions* Options) {
    auto safe = std::string("{\"attribute_key\":") + eos_trace::json_string(has_layout(Options) ? Options->Key : nullptr, 64) + "}";
    return invoke_result("EOS_LobbyModification_RemoveMemberAttribute",
        eos_trace::original<decltype(&EOS_LobbyModification_RemoveMemberAttribute)>("EOS_LobbyModification_RemoveMemberAttribute"),
        Handle, Options, option_event(Options, nullptr, std::move(safe)));
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_LobbyModification_SetAllowedPlatformIds(
    EOS_HLobbyModification Handle, const EOS_LobbyModification_SetAllowedPlatformIdsOptions* Options) {
    auto safe = std::string("{\"platform_id_count\":") +
                std::to_string(has_layout(Options) ? Options->AllowedPlatformIdsCount : 0) + "}";
    return invoke_result("EOS_LobbyModification_SetAllowedPlatformIds",
        eos_trace::original<decltype(&EOS_LobbyModification_SetAllowedPlatformIds)>("EOS_LobbyModification_SetAllowedPlatformIds"),
        Handle, Options, option_event(Options, nullptr, std::move(safe)));
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_LobbySearch_SetLobbyId(
    EOS_HLobbySearch Handle, const EOS_LobbySearch_SetLobbyIdOptions* Options) {
    auto safe = std::string("{") + search_context(Handle) + ",\"lobby_id\":" +
                eos_trace::pseudonym_lobby(has_layout(Options) ? Options->LobbyId : nullptr) + "}";
    return invoke_result("EOS_LobbySearch_SetLobbyId",
        eos_trace::original<decltype(&EOS_LobbySearch_SetLobbyId)>("EOS_LobbySearch_SetLobbyId"),
        Handle, Options, option_event(Options, nullptr, std::move(safe)));
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_LobbySearch_SetTargetUserId(
    EOS_HLobbySearch Handle, const EOS_LobbySearch_SetTargetUserIdOptions* Options) {
    auto safe = std::string("{") + search_context(Handle) + ",\"target_user\":" +
                eos_trace::pseudonym(has_layout(Options) ? Options->TargetUserId : nullptr) + "}";
    return invoke_result("EOS_LobbySearch_SetTargetUserId",
        eos_trace::original<decltype(&EOS_LobbySearch_SetTargetUserId)>("EOS_LobbySearch_SetTargetUserId"),
        Handle, Options, option_event(Options, nullptr, std::move(safe)));
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_LobbySearch_SetParameter(
    EOS_HLobbySearch Handle, const EOS_LobbySearch_SetParameterOptions* Options) {
    auto safe = std::string("{") + search_context(Handle) + ",\"attribute\":" + eos_trace::attribute_json(has_layout(Options) ? Options->Parameter : nullptr) +
                ",\"comparison_op\":" + std::to_string(has_layout(Options) ? static_cast<std::int32_t>(Options->ComparisonOp) : -1) + "}";
    return invoke_result("EOS_LobbySearch_SetParameter",
        eos_trace::original<decltype(&EOS_LobbySearch_SetParameter)>("EOS_LobbySearch_SetParameter"),
        Handle, Options, option_event(Options, nullptr, std::move(safe)));
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_LobbySearch_RemoveParameter(
    EOS_HLobbySearch Handle, const EOS_LobbySearch_RemoveParameterOptions* Options) {
    auto safe = std::string("{") + search_context(Handle) + ",\"attribute_key\":" + eos_trace::json_string(has_layout(Options) ? Options->Key : nullptr, 64) +
                ",\"comparison_op\":" + std::to_string(has_layout(Options) ? static_cast<std::int32_t>(Options->ComparisonOp) : -1) + "}";
    return invoke_result("EOS_LobbySearch_RemoveParameter",
        eos_trace::original<decltype(&EOS_LobbySearch_RemoveParameter)>("EOS_LobbySearch_RemoveParameter"),
        Handle, Options, option_event(Options, nullptr, std::move(safe)));
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_LobbySearch_SetMaxResults(
    EOS_HLobbySearch Handle, const EOS_LobbySearch_SetMaxResultsOptions* Options) {
    auto safe = std::string("{") + search_context(Handle) + ",\"max_results\":" +
                std::to_string(has_layout(Options) ? Options->MaxResults : 0) + "}";
    return invoke_result("EOS_LobbySearch_SetMaxResults",
        eos_trace::original<decltype(&EOS_LobbySearch_SetMaxResults)>("EOS_LobbySearch_SetMaxResults"),
        Handle, Options, option_event(Options, nullptr, std::move(safe)));
}

EOS_DECLARE_FUNC(uint32_t) EOS_LobbySearch_GetSearchResultCount(
    EOS_HLobbySearch Handle, const EOS_LobbySearch_GetSearchResultCountOptions* Options) {
    auto call = option_event(Options, nullptr, "{" + search_context(Handle) + "}");
    const auto order = eos_trace::log_event("call", "EOS_LobbySearch_GetSearchResultCount", call);
    const auto function = eos_trace::original<decltype(&EOS_LobbySearch_GetSearchResultCount)>(
        "EOS_LobbySearch_GetSearchResultCount");
    const auto count = function ? function(Handle, Options) : 0;
    call.request_order = order;
    call.safe_json = std::string("{") + search_context(Handle) +
                     ",\"count\":" + std::to_string(count) + "}";
    eos_trace::log_event("return", "EOS_LobbySearch_GetSearchResultCount", call);
    return count;
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_LobbySearch_CopySearchResultByIndex(
    EOS_HLobbySearch Handle, const EOS_LobbySearch_CopySearchResultByIndexOptions* Options,
    EOS_HLobbyDetails* OutLobbyDetailsHandle) {
    const auto index = has_layout(Options) ? Options->LobbyIndex : 0;
    auto call = option_event(Options, nullptr, std::string("{") + search_context(Handle) +
                             ",\"index\":" + std::to_string(index) + "}");
    const auto order = eos_trace::log_event("call", "EOS_LobbySearch_CopySearchResultByIndex", call);
    const auto function = eos_trace::original<decltype(&EOS_LobbySearch_CopySearchResultByIndex)>(
        "EOS_LobbySearch_CopySearchResultByIndex");
    const auto result = function ? function(Handle, Options, OutLobbyDetailsHandle) : missing_result();
    if (result_code(result) == result_code(EOS_EResult::EOS_Success) &&
        OutLobbyDetailsHandle && *OutLobbyDetailsHandle) {
        bind_details_search(*OutLobbyDetailsHandle, Handle, index);
    }
    auto returned = call;
    returned.result = result_code(result);
    returned.request_order = order;
    returned.safe_json = "{" + details_context(
        (result_code(result) == result_code(EOS_EResult::EOS_Success) &&
         OutLobbyDetailsHandle) ? *OutLobbyDetailsHandle : nullptr) + "}";
    eos_trace::log_event("return", "EOS_LobbySearch_CopySearchResultByIndex", returned);
    return result;
}

EOS_DECLARE_FUNC(EOS_ProductUserId) EOS_LobbyDetails_GetLobbyOwner(
    EOS_HLobbyDetails Handle, const EOS_LobbyDetails_GetLobbyOwnerOptions* Options) {
    auto call = option_event(Options, nullptr, "{" + details_context(Handle) + "}");
    const auto order = eos_trace::log_event("call", "EOS_LobbyDetails_GetLobbyOwner", call);
    const auto function = eos_trace::original<decltype(&EOS_LobbyDetails_GetLobbyOwner)>(
        "EOS_LobbyDetails_GetLobbyOwner");
    const auto owner = function ? function(Handle, Options) : nullptr;
    call.request_order = order;
    call.safe_json = std::string("{") + details_context(Handle) +
                     ",\"owner_user\":" + eos_trace::pseudonym(owner) + "}";
    eos_trace::log_event("return", "EOS_LobbyDetails_GetLobbyOwner", call);
    return owner;
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_LobbyDetails_CopyInfo(
    EOS_HLobbyDetails Handle, const EOS_LobbyDetails_CopyInfoOptions* Options,
    EOS_LobbyDetails_Info** OutLobbyDetailsInfo) {
    auto call = option_event(Options, nullptr, "{" + details_context(Handle) + "}");
    const auto order = eos_trace::log_event("call", "EOS_LobbyDetails_CopyInfo", call);
    const auto function = eos_trace::original<decltype(&EOS_LobbyDetails_CopyInfo)>("EOS_LobbyDetails_CopyInfo");
    const auto result = function ? function(Handle, Options, OutLobbyDetailsInfo) : missing_result();
    auto returned = call;
    returned.result = result_code(result);
    returned.request_order = order;
    if (result_code(result) == result_code(EOS_EResult::EOS_Success) &&
        OutLobbyDetailsInfo && *OutLobbyDetailsInfo) {
        const auto* info = *OutLobbyDetailsInfo;
        if (info->ApiVersion >= 1) observe_details_lobby(Handle, info->LobbyId);
        std::ostringstream safe;
        safe << "{" << details_context(Handle)
             << ",\"info_ApiVersion\":" << info->ApiVersion;
        if (info->ApiVersion >= 1) {
            safe << ",\"owner_user\":" << eos_trace::pseudonym(info->LobbyOwnerUserId)
                 << ",\"permission\":" << static_cast<std::int32_t>(info->PermissionLevel)
                 << ",\"available_slots\":" << info->AvailableSlots
                 << ",\"max_members\":" << info->MaxMembers
                 << ",\"allow_invites\":" << (info->bAllowInvites ? "true" : "false");
        } else {
            safe << ",\"layout_unsupported\":true";
        }
        safe << "}";
        returned.safe_json = safe.str();
    }
    eos_trace::log_event("return", "EOS_LobbyDetails_CopyInfo", returned);
    return result;
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_LobbyDetails_CopyMemberInfo(
    EOS_HLobbyDetails Handle, const EOS_LobbyDetails_CopyMemberInfoOptions* Options,
    EOS_LobbyDetails_MemberInfo** OutLobbyDetailsMemberInfo) {
    auto safe = std::string("{") + details_context(Handle) + ",\"target_user\":" +
                eos_trace::pseudonym(has_layout(Options) ? Options->TargetUserId : nullptr) + "}";
    auto call = option_event(Options, nullptr, std::move(safe));
    const auto order = eos_trace::log_event("call", "EOS_LobbyDetails_CopyMemberInfo", call);
    const auto function = eos_trace::original<decltype(&EOS_LobbyDetails_CopyMemberInfo)>(
        "EOS_LobbyDetails_CopyMemberInfo");
    const auto result = function ? function(Handle, Options, OutLobbyDetailsMemberInfo) : missing_result();
    auto returned = call;
    returned.result = result_code(result);
    returned.request_order = order;
    if (result_code(result) == result_code(EOS_EResult::EOS_Success) &&
        OutLobbyDetailsMemberInfo && *OutLobbyDetailsMemberInfo) {
        const auto* info = *OutLobbyDetailsMemberInfo;
        if (info->ApiVersion >= 1) {
            returned.safe_json = std::string("{") + details_context(Handle) +
                ",\"info_ApiVersion\":" + std::to_string(info->ApiVersion) +
                ",\"member_user\":" + eos_trace::pseudonym(info->UserId) +
                ",\"platform\":" + std::to_string(info->Platform) +
                ",\"allows_crossplay\":" + (info->bAllowsCrossplay ? "true" : "false") + "}";
        } else {
            returned.safe_json = std::string("{") + details_context(Handle) +
                ",\"info_ApiVersion\":" + std::to_string(info->ApiVersion) +
                                 ",\"layout_unsupported\":true}";
        }
    }
    eos_trace::log_event("return", "EOS_LobbyDetails_CopyMemberInfo", returned);
    return result;
}

EOS_DECLARE_FUNC(uint32_t) EOS_LobbyDetails_GetAttributeCount(
    EOS_HLobbyDetails Handle, const EOS_LobbyDetails_GetAttributeCountOptions* Options) {
    auto call = option_event(Options, nullptr, "{" + details_context(Handle) + "}");
    const auto order = eos_trace::log_event("call", "EOS_LobbyDetails_GetAttributeCount", call);
    const auto function = eos_trace::original<decltype(&EOS_LobbyDetails_GetAttributeCount)>(
        "EOS_LobbyDetails_GetAttributeCount");
    const auto count = function ? function(Handle, Options) : 0;
    call.request_order = order;
    call.safe_json = std::string("{") + details_context(Handle) +
                     ",\"count\":" + std::to_string(count) + "}";
    eos_trace::log_event("return", "EOS_LobbyDetails_GetAttributeCount", call);
    return count;
}

namespace {
std::string returned_attribute(const EOS_Lobby_Attribute* attribute, const std::string& prefix = {}) {
    std::string result = "{";
    if (!prefix.empty()) result += prefix + ",";
    if (!attribute) return result + "\"attribute\":null}";
    if (attribute->ApiVersion < 1) {
        return result + "\"attribute_ApiVersion\":" + std::to_string(attribute->ApiVersion) +
               ",\"layout_unsupported\":true}";
    }
    result += "\"attribute\":" + eos_trace::attribute_json(attribute ? attribute->Data : nullptr);
    result += ",\"visibility\":" +
              std::to_string(attribute ? static_cast<std::int32_t>(attribute->Visibility) : -1) + "}";
    return result;
}
} // namespace

EOS_DECLARE_FUNC(EOS_EResult) EOS_LobbyDetails_CopyAttributeByIndex(
    EOS_HLobbyDetails Handle, const EOS_LobbyDetails_CopyAttributeByIndexOptions* Options,
    EOS_Lobby_Attribute** OutAttribute) {
    auto call = option_event(Options, nullptr, std::string("{") + details_context(Handle) +
                             ",\"index\":" +
                             std::to_string(has_layout(Options) ? Options->AttrIndex : 0) + "}");
    const auto order = eos_trace::log_event("call", "EOS_LobbyDetails_CopyAttributeByIndex", call);
    const auto function = eos_trace::original<decltype(&EOS_LobbyDetails_CopyAttributeByIndex)>(
        "EOS_LobbyDetails_CopyAttributeByIndex");
    const auto result = function ? function(Handle, Options, OutAttribute) : missing_result();
    auto returned = call;
    returned.result = result_code(result);
    returned.request_order = order;
    if (result_code(result) == result_code(EOS_EResult::EOS_Success) && OutAttribute && *OutAttribute)
        returned.safe_json = returned_attribute(*OutAttribute, details_context(Handle) +
        std::string(",\"index\":") + std::to_string(has_layout(Options) ? Options->AttrIndex : 0));
    eos_trace::log_event("return", "EOS_LobbyDetails_CopyAttributeByIndex", returned);
    return result;
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_LobbyDetails_CopyAttributeByKey(
    EOS_HLobbyDetails Handle, const EOS_LobbyDetails_CopyAttributeByKeyOptions* Options,
    EOS_Lobby_Attribute** OutAttribute) {
    auto call = option_event(Options, nullptr, std::string("{") + details_context(Handle) +
                             ",\"attribute_key\":" +
                             eos_trace::json_string(has_layout(Options) ? Options->AttrKey : nullptr, 64) + "}");
    const auto order = eos_trace::log_event("call", "EOS_LobbyDetails_CopyAttributeByKey", call);
    const auto function = eos_trace::original<decltype(&EOS_LobbyDetails_CopyAttributeByKey)>(
        "EOS_LobbyDetails_CopyAttributeByKey");
    const auto result = function ? function(Handle, Options, OutAttribute) : missing_result();
    auto returned = call;
    returned.result = result_code(result);
    returned.request_order = order;
    if (result_code(result) == result_code(EOS_EResult::EOS_Success) && OutAttribute && *OutAttribute)
        returned.safe_json = returned_attribute(*OutAttribute, details_context(Handle));
    eos_trace::log_event("return", "EOS_LobbyDetails_CopyAttributeByKey", returned);
    return result;
}

EOS_DECLARE_FUNC(uint32_t) EOS_LobbyDetails_GetMemberCount(
    EOS_HLobbyDetails Handle, const EOS_LobbyDetails_GetMemberCountOptions* Options) {
    auto call = option_event(Options, nullptr, "{" + details_context(Handle) + "}");
    const auto order = eos_trace::log_event("call", "EOS_LobbyDetails_GetMemberCount", call);
    const auto function = eos_trace::original<decltype(&EOS_LobbyDetails_GetMemberCount)>(
        "EOS_LobbyDetails_GetMemberCount");
    const auto count = function ? function(Handle, Options) : 0;
    call.request_order = order;
    call.safe_json = std::string("{") + details_context(Handle) +
                     ",\"count\":" + std::to_string(count) + "}";
    eos_trace::log_event("return", "EOS_LobbyDetails_GetMemberCount", call);
    return count;
}

EOS_DECLARE_FUNC(EOS_ProductUserId) EOS_LobbyDetails_GetMemberByIndex(
    EOS_HLobbyDetails Handle, const EOS_LobbyDetails_GetMemberByIndexOptions* Options) {
    auto call = option_event(Options, nullptr, std::string("{") + details_context(Handle) +
                             ",\"index\":" +
                             std::to_string(has_layout(Options) ? Options->MemberIndex : 0) + "}");
    const auto order = eos_trace::log_event("call", "EOS_LobbyDetails_GetMemberByIndex", call);
    const auto function = eos_trace::original<decltype(&EOS_LobbyDetails_GetMemberByIndex)>(
        "EOS_LobbyDetails_GetMemberByIndex");
    const auto member = function ? function(Handle, Options) : nullptr;
    call.request_order = order;
    call.safe_json = std::string("{") + details_context(Handle) +
                     ",\"index\":" + std::to_string(has_layout(Options) ? Options->MemberIndex : 0) +
                     ",\"member_user\":" + eos_trace::pseudonym(member) + "}";
    eos_trace::log_event("return", "EOS_LobbyDetails_GetMemberByIndex", call);
    return member;
}

EOS_DECLARE_FUNC(uint32_t) EOS_LobbyDetails_GetMemberAttributeCount(
    EOS_HLobbyDetails Handle, const EOS_LobbyDetails_GetMemberAttributeCountOptions* Options) {
    auto call = option_event(Options, nullptr, std::string("{") + details_context(Handle) +
                             ",\"target_user\":" +
                             eos_trace::pseudonym(has_layout(Options) ? Options->TargetUserId : nullptr) + "}");
    const auto order = eos_trace::log_event("call", "EOS_LobbyDetails_GetMemberAttributeCount", call);
    const auto function = eos_trace::original<decltype(&EOS_LobbyDetails_GetMemberAttributeCount)>(
        "EOS_LobbyDetails_GetMemberAttributeCount");
    const auto count = function ? function(Handle, Options) : 0;
    call.request_order = order;
    call.safe_json = std::string("{") + details_context(Handle) +
                     ",\"target_user\":" + eos_trace::pseudonym(has_layout(Options) ? Options->TargetUserId : nullptr) +
                     ",\"count\":" + std::to_string(count) + "}";
    eos_trace::log_event("return", "EOS_LobbyDetails_GetMemberAttributeCount", call);
    return count;
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_LobbyDetails_CopyMemberAttributeByIndex(
    EOS_HLobbyDetails Handle, const EOS_LobbyDetails_CopyMemberAttributeByIndexOptions* Options,
    EOS_Lobby_Attribute** OutAttribute) {
    auto prefix = details_context(Handle) + ",\"target_user\":" + eos_trace::pseudonym(has_layout(Options) ? Options->TargetUserId : nullptr) +
                  ",\"index\":" + std::to_string(has_layout(Options) ? Options->AttrIndex : 0);
    auto call = option_event(Options, nullptr, "{" + prefix + "}");
    const auto order = eos_trace::log_event("call", "EOS_LobbyDetails_CopyMemberAttributeByIndex", call);
    const auto function = eos_trace::original<decltype(&EOS_LobbyDetails_CopyMemberAttributeByIndex)>(
        "EOS_LobbyDetails_CopyMemberAttributeByIndex");
    const auto result = function ? function(Handle, Options, OutAttribute) : missing_result();
    auto returned = call;
    returned.result = result_code(result);
    returned.request_order = order;
    if (result_code(result) == result_code(EOS_EResult::EOS_Success) && OutAttribute && *OutAttribute)
        returned.safe_json = returned_attribute(*OutAttribute, prefix);
    eos_trace::log_event("return", "EOS_LobbyDetails_CopyMemberAttributeByIndex", returned);
    return result;
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_LobbyDetails_CopyMemberAttributeByKey(
    EOS_HLobbyDetails Handle, const EOS_LobbyDetails_CopyMemberAttributeByKeyOptions* Options,
    EOS_Lobby_Attribute** OutAttribute) {
    auto prefix = details_context(Handle) + ",\"target_user\":" + eos_trace::pseudonym(has_layout(Options) ? Options->TargetUserId : nullptr) +
                  ",\"attribute_key\":" + eos_trace::json_string(has_layout(Options) ? Options->AttrKey : nullptr, 64);
    auto call = option_event(Options, nullptr, "{" + prefix + "}");
    const auto order = eos_trace::log_event("call", "EOS_LobbyDetails_CopyMemberAttributeByKey", call);
    const auto function = eos_trace::original<decltype(&EOS_LobbyDetails_CopyMemberAttributeByKey)>(
        "EOS_LobbyDetails_CopyMemberAttributeByKey");
    const auto result = function ? function(Handle, Options, OutAttribute) : missing_result();
    auto returned = call;
    returned.result = result_code(result);
    returned.request_order = order;
    if (result_code(result) == result_code(EOS_EResult::EOS_Success) && OutAttribute && *OutAttribute)
        returned.safe_json = returned_attribute(*OutAttribute, prefix);
    eos_trace::log_event("return", "EOS_LobbyDetails_CopyMemberAttributeByKey", returned);
    return result;
}

EOS_DECLARE_FUNC(void) EOS_LobbyModification_Release(EOS_HLobbyModification LobbyModificationHandle) {
    const auto order = eos_trace::log_event("call", "EOS_LobbyModification_Release");
    const auto function = eos_trace::original<decltype(&EOS_LobbyModification_Release)>("EOS_LobbyModification_Release");
    if (function) function(LobbyModificationHandle);
    event_data returned;
    returned.request_order = order;
    eos_trace::log_event("return", "EOS_LobbyModification_Release", returned);
}

EOS_DECLARE_FUNC(void) EOS_LobbyDetails_Release(EOS_HLobbyDetails LobbyHandle) {
    event_data call;
    call.safe_json = "{" + details_context(LobbyHandle) + "}";
    const auto order = eos_trace::log_event("call", "EOS_LobbyDetails_Release", call);
    const auto function = eos_trace::original<decltype(&EOS_LobbyDetails_Release)>("EOS_LobbyDetails_Release");
    if (function) function(LobbyHandle);
    auto returned = call;
    returned.request_order = order;
    eos_trace::log_event("return", "EOS_LobbyDetails_Release", returned);
    retire_details(LobbyHandle);
}

EOS_DECLARE_FUNC(void) EOS_LobbySearch_Release(EOS_HLobbySearch LobbySearchHandle) {
    event_data call;
    call.safe_json = "{" + search_context(LobbySearchHandle) + "}";
    const auto order = eos_trace::log_event("call", "EOS_LobbySearch_Release", call);
    const auto function = eos_trace::original<decltype(&EOS_LobbySearch_Release)>("EOS_LobbySearch_Release");
    if (function) function(LobbySearchHandle);
    auto returned = call;
    returned.request_order = order;
    eos_trace::log_event("return", "EOS_LobbySearch_Release", returned);
    pending.erase_owner(reinterpret_cast<void*>(LobbySearchHandle));
    retire_search(LobbySearchHandle);
}

EOS_DECLARE_FUNC(void) EOS_LobbyDetails_Info_Release(EOS_LobbyDetails_Info* LobbyDetailsInfo) {
    const auto order = eos_trace::log_event("call", "EOS_LobbyDetails_Info_Release");
    const auto function = eos_trace::original<decltype(&EOS_LobbyDetails_Info_Release)>("EOS_LobbyDetails_Info_Release");
    if (function) function(LobbyDetailsInfo);
    event_data returned;
    returned.request_order = order;
    eos_trace::log_event("return", "EOS_LobbyDetails_Info_Release", returned);
}

EOS_DECLARE_FUNC(void) EOS_LobbyDetails_MemberInfo_Release(EOS_LobbyDetails_MemberInfo* LobbyDetailsMemberInfo) {
    const auto order = eos_trace::log_event("call", "EOS_LobbyDetails_MemberInfo_Release");
    const auto function = eos_trace::original<decltype(&EOS_LobbyDetails_MemberInfo_Release)>(
        "EOS_LobbyDetails_MemberInfo_Release");
    if (function) function(LobbyDetailsMemberInfo);
    event_data returned;
    returned.request_order = order;
    eos_trace::log_event("return", "EOS_LobbyDetails_MemberInfo_Release", returned);
}

EOS_DECLARE_FUNC(void) EOS_Lobby_Attribute_Release(EOS_Lobby_Attribute* LobbyAttribute) {
    const auto order = eos_trace::log_event("call", "EOS_Lobby_Attribute_Release");
    const auto function = eos_trace::original<decltype(&EOS_Lobby_Attribute_Release)>("EOS_Lobby_Attribute_Release");
    if (function) function(LobbyAttribute);
    event_data returned;
    returned.request_order = order;
    eos_trace::log_event("return", "EOS_Lobby_Attribute_Release", returned);
}
