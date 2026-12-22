#include <eos/eos_lobby.h>
#include <eos/eos_init.h>
#include <eos/eos_sdk.h>

#include <cstdint>
#include <cstring>

namespace {
struct notification_slot {
    EOS_HLobby lobby{};
    void* client_data{};
    EOS_Lobby_OnLobbyUpdateReceivedCallback callback{};
};
notification_slot notification_slots[2]{};

struct search_slot {
    EOS_HLobbySearch search{};
    void* client_data{};
    EOS_LobbySearch_OnFindCallback callback{};
};
search_slot search_slots[2]{};

std::size_t lobby_index(EOS_HLobby lobby) {
    return reinterpret_cast<std::uintptr_t>(lobby) == 0x2222 ? 0U : 1U;
}

std::size_t search_index(EOS_HLobbySearch search) {
    return reinterpret_cast<std::uintptr_t>(search) == 0x5555 ? 0U : 1U;
}

template <typename T>
void leave_error_sentinel(T** output) {
    if (output) *output = reinterpret_cast<T*>(static_cast<std::uintptr_t>(1));
}

EOS_DECLARE_FUNC(EOS_HLobby) EOS_Platform_GetLobbyInterface(EOS_HPlatform platform) {
    const auto value = reinterpret_cast<std::uintptr_t>(platform);
    const std::uintptr_t lobby = value == 0x1111 ? 0x2222U : 0x4444U;
    return reinterpret_cast<EOS_HLobby>(lobby);
}

EOS_DECLARE_FUNC(void) EOS_Platform_Release(EOS_HPlatform) {}

EOS_DECLARE_FUNC(void) EOS_Platform_Tick(EOS_HPlatform platform) {
    const auto lobby = EOS_Platform_GetLobbyInterface(platform);
    const auto search_value = lobby_index(lobby) == 0 ? 0x5555U : 0x6666U;
    const auto search = reinterpret_cast<EOS_HLobbySearch>(static_cast<std::uintptr_t>(search_value));
    const auto index = search_index(search);
    const auto slot = search_slots[index];
    search_slots[index].callback = nullptr;
    if (!slot.callback || slot.search != search) return;
    EOS_LobbySearch_FindCallbackInfo info{};
    info.ResultCode = EOS_EResult::EOS_Success;
    info.ClientData = slot.client_data;
    slot.callback(&info);
}

// Legacy-layout probes deliberately pass the shorter v1/v2 option prefixes. The inert original
// must stay argument-opaque too; the proxy is the component under test for any accidental suffix
// read.
EOS_DECLARE_FUNC(void) EOS_Lobby_CreateLobby(
    EOS_HLobby, const EOS_Lobby_CreateLobbyOptions*, void*,
    const EOS_Lobby_OnCreateLobbyCallback) {}

EOS_DECLARE_FUNC(void) EOS_Lobby_JoinLobby(
    EOS_HLobby, const EOS_Lobby_JoinLobbyOptions*, void*,
    const EOS_Lobby_OnJoinLobbyCallback) {}

EOS_DECLARE_FUNC(EOS_EResult) EOS_LobbyModification_AddAttribute(
    EOS_HLobbyModification, const EOS_LobbyModification_AddAttributeOptions*) {
    return EOS_EResult::EOS_Success;
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_LobbyModification_AddMemberAttribute(
    EOS_HLobbyModification, const EOS_LobbyModification_AddMemberAttributeOptions*) {
    return EOS_EResult::EOS_Success;
}

EOS_DECLARE_FUNC(EOS_NotificationId) EOS_Lobby_AddNotifyLobbyUpdateReceived(
    EOS_HLobby lobby, const EOS_Lobby_AddNotifyLobbyUpdateReceivedOptions*, void* client_data,
    const EOS_Lobby_OnLobbyUpdateReceivedCallback callback) {
    const auto index = lobby_index(lobby);
    notification_slots[index] = {lobby, client_data, callback};
    return 77 + index;
}

EOS_DECLARE_FUNC(void) EOS_Lobby_RemoveNotifyLobbyUpdateReceived(
    EOS_HLobby lobby, EOS_NotificationId notification_id) {
    const auto index = lobby_index(lobby);
    const auto& slot = notification_slots[index];
    if (!slot.callback || slot.lobby != lobby || notification_id != 77 + index) return;
    // Exercise the proxy guarantee that the context remains alive until the
    // genuine remove call returns.
    EOS_Lobby_LobbyUpdateReceivedCallbackInfo info{};
    info.ClientData = slot.client_data;
    info.LobbyId = index == 0 ? "fixture-lobby-a" : "fixture-lobby-b";
    slot.callback(&info);
}

extern "C" __declspec(dllexport) void EOS_TRACE_TestFireLobbyUpdate(EOS_HLobby lobby) {
    const auto index = lobby_index(lobby);
    const auto& slot = notification_slots[index];
    if (!slot.callback || slot.lobby != lobby) return;
    EOS_Lobby_LobbyUpdateReceivedCallbackInfo info{};
    info.ClientData = slot.client_data;
    info.LobbyId = index == 0 ? "fixture-lobby-a" : "fixture-lobby-b";
    slot.callback(&info);
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_Lobby_CreateLobbySearch(
    EOS_HLobby lobby, const EOS_Lobby_CreateLobbySearchOptions*, EOS_HLobbySearch* output) {
    if (!output) return EOS_EResult::EOS_InvalidParameters;
    const auto value = lobby_index(lobby) == 0 ? 0x5555U : 0x6666U;
    *output = reinterpret_cast<EOS_HLobbySearch>(static_cast<std::uintptr_t>(value));
    return EOS_EResult::EOS_Success;
}

EOS_DECLARE_FUNC(void) EOS_LobbySearch_Find(
    EOS_HLobbySearch search, const EOS_LobbySearch_FindOptions*, void* client_data,
    const EOS_LobbySearch_OnFindCallback callback) {
    const auto index = search_index(search);
    search_slots[index] = {search, client_data, callback};
}

EOS_DECLARE_FUNC(uint32_t) EOS_LobbySearch_GetSearchResultCount(
    EOS_HLobbySearch search, const EOS_LobbySearch_GetSearchResultCountOptions*) {
    return search ? 1U : 0U;
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_LobbySearch_CopySearchResultByIndex(
    EOS_HLobbySearch search, const EOS_LobbySearch_CopySearchResultByIndexOptions* options,
    EOS_HLobbyDetails* output) {
    if (!search || !options || options->LobbyIndex != 0 || !output)
        return EOS_EResult::EOS_InvalidParameters;
    const auto value = search_index(search) == 0 ? 0x9001U : 0x9002U;
    *output = reinterpret_cast<EOS_HLobbyDetails>(static_cast<std::uintptr_t>(value));
    return EOS_EResult::EOS_Success;
}

EOS_DECLARE_FUNC(void) EOS_LobbySearch_Release(EOS_HLobbySearch) {}

extern "C" __declspec(dllexport) void EOS_TRACE_TestFireLobbySearch(EOS_HLobbySearch search) {
    const auto index = search_index(search);
    const auto& slot = search_slots[index];
    if (!slot.callback || slot.search != search) return;
    EOS_LobbySearch_FindCallbackInfo info{};
    info.ResultCode = EOS_EResult::EOS_Success;
    info.ClientData = slot.client_data;
    slot.callback(&info);
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_Shutdown() {
    return EOS_EResult::EOS_Success;
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_Initialize(const EOS_InitializeOptions* options) {
    constexpr char expected[] = "trace-secret-must-not-appear";
    if (options && options->ProductName && std::strcmp(options->ProductName, expected) == 0)
        return EOS_EResult::EOS_AlreadyConfigured;
    return EOS_EResult::EOS_InvalidParameters;
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_ProductUserId_ToString(
    EOS_ProductUserId account_id, char* output, std::int32_t* length) {
    constexpr char host[] = "fixture-user-host";
    constexpr char client[] = "fixture-user-client";
    if (!account_id || !length) return EOS_EResult::EOS_InvalidParameters;
    const auto* serialized = reinterpret_cast<std::uintptr_t>(account_id) == 0x7777U
        ? host : client;
    const auto needed = static_cast<std::int32_t>(std::strlen(serialized) + 1);
    if (!output || *length < needed) {
        *length = needed;
        return EOS_EResult::EOS_LimitExceeded;
    }
    std::memcpy(output, serialized, static_cast<std::size_t>(needed));
    *length = needed;
    return EOS_EResult::EOS_Success;
}
}

EOS_DECLARE_FUNC(EOS_ProductUserId) EOS_LobbyDetails_GetLobbyOwner(
    EOS_HLobbyDetails, const EOS_LobbyDetails_GetLobbyOwnerOptions*) {
    return reinterpret_cast<EOS_ProductUserId>(static_cast<std::uintptr_t>(0x7777));
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_LobbyDetails_CopyInfo(
    EOS_HLobbyDetails handle, const EOS_LobbyDetails_CopyInfoOptions*, EOS_LobbyDetails_Info** output) {
    const auto value = reinterpret_cast<std::uintptr_t>(handle);
    if (output && (value == 0x9001U || value == 0x9002U)) {
        static EOS_LobbyDetails_Info info{};
        info.ApiVersion = EOS_LOBBYDETAILS_INFO_API_LATEST;
        info.LobbyId = value == 0x9001U ? "fixture-lobby-a" : "fixture-lobby-b";
        info.LobbyOwnerUserId = reinterpret_cast<EOS_ProductUserId>(static_cast<std::uintptr_t>(0x7777));
        info.PermissionLevel = EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED;
        info.AvailableSlots = 2;
        info.MaxMembers = 4;
        info.bAllowInvites = EOS_TRUE;
        *output = &info;
        return EOS_EResult::EOS_Success;
    }
    leave_error_sentinel(output);
    return EOS_EResult::EOS_NotFound;
}

EOS_DECLARE_FUNC(void) EOS_LobbyDetails_Info_Release(EOS_LobbyDetails_Info*) {}

EOS_DECLARE_FUNC(uint32_t) EOS_LobbyDetails_GetAttributeCount(
    EOS_HLobbyDetails handle, const EOS_LobbyDetails_GetAttributeCountOptions*) {
    const auto value = reinterpret_cast<std::uintptr_t>(handle);
    return value == 0x9001U || value == 0x9002U ? 1U : 0U;
}

namespace {
EOS_Lobby_Attribute* fixture_attribute() {
    static EOS_Lobby_AttributeData data{};
    static EOS_Lobby_Attribute attribute{};
    data.ApiVersion = EOS_LOBBY_ATTRIBUTEDATA_API_LATEST;
    data.Key = "build_id";
    data.Value.AsUtf8 = "fixture-build-secret";
    data.ValueType = EOS_ELobbyAttributeType::EOS_AT_STRING;
    attribute.ApiVersion = EOS_LOBBY_ATTRIBUTE_API_LATEST;
    attribute.Data = &data;
    attribute.Visibility = EOS_ELobbyAttributeVisibility::EOS_LAT_PUBLIC;
    return &attribute;
}

bool fixture_details(EOS_HLobbyDetails handle) {
    const auto value = reinterpret_cast<std::uintptr_t>(handle);
    return value == 0x9001U || value == 0x9002U;
}
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_LobbyDetails_CopyMemberInfo(
    EOS_HLobbyDetails, const EOS_LobbyDetails_CopyMemberInfoOptions*, EOS_LobbyDetails_MemberInfo** output) {
    leave_error_sentinel(output);
    return EOS_EResult::EOS_NotFound;
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_LobbyDetails_CopyAttributeByIndex(
    EOS_HLobbyDetails handle, const EOS_LobbyDetails_CopyAttributeByIndexOptions* options,
    EOS_Lobby_Attribute** output) {
    if (fixture_details(handle) && options && options->AttrIndex == 0 && output) {
        *output = fixture_attribute();
        return EOS_EResult::EOS_Success;
    }
    leave_error_sentinel(output);
    return EOS_EResult::EOS_NotFound;
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_LobbyDetails_CopyAttributeByKey(
    EOS_HLobbyDetails handle, const EOS_LobbyDetails_CopyAttributeByKeyOptions* options,
    EOS_Lobby_Attribute** output) {
    if (fixture_details(handle) && options && options->AttrKey &&
        std::strcmp(options->AttrKey, "build_id") == 0 && output) {
        *output = fixture_attribute();
        return EOS_EResult::EOS_Success;
    }
    leave_error_sentinel(output);
    return EOS_EResult::EOS_NotFound;
}

EOS_DECLARE_FUNC(void) EOS_Lobby_Attribute_Release(EOS_Lobby_Attribute*) {}

EOS_DECLARE_FUNC(uint32_t) EOS_LobbyDetails_GetMemberCount(
    EOS_HLobbyDetails handle, const EOS_LobbyDetails_GetMemberCountOptions*) {
    return fixture_details(handle) ? 2U : 0U;
}

EOS_DECLARE_FUNC(EOS_ProductUserId) EOS_LobbyDetails_GetMemberByIndex(
    EOS_HLobbyDetails handle, const EOS_LobbyDetails_GetMemberByIndexOptions* options) {
    if (!fixture_details(handle) || !options || options->MemberIndex > 1) return nullptr;
    const auto value = options->MemberIndex == 0 ? 0x7777U : 0x8888U;
    return reinterpret_cast<EOS_ProductUserId>(static_cast<std::uintptr_t>(value));
}

EOS_DECLARE_FUNC(void) EOS_LobbyDetails_Release(EOS_HLobbyDetails) {}

EOS_DECLARE_FUNC(EOS_EResult) EOS_LobbyDetails_CopyMemberAttributeByIndex(
    EOS_HLobbyDetails, const EOS_LobbyDetails_CopyMemberAttributeByIndexOptions*, EOS_Lobby_Attribute** output) {
    leave_error_sentinel(output);
    return EOS_EResult::EOS_NotFound;
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_LobbyDetails_CopyMemberAttributeByKey(
    EOS_HLobbyDetails, const EOS_LobbyDetails_CopyMemberAttributeByKeyOptions*, EOS_Lobby_Attribute** output) {
    leave_error_sentinel(output);
    return EOS_EResult::EOS_NotFound;
}
