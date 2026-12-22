// Flat C ABI trampolines for the Lobby interface and its three sub-handles.
//
// Sub-handle calls take the sub-handle as their first argument, so they resolve through the
// live platform and are validated against the store that minted them. Invites, RTC rooms, and
// the overlay are deferred: their async calls report NotImplemented and their notifications
// register but never fire, so a game that uses them still runs.
#include "eos_lobby.h"

#include <cstdio>
#include <fstream>
#include <string>

#include "common/eos_names.h"
#include "common/ids.h"
#include "core/platform.h"
#include "core/runtime.h"
#include "core/tracer.h"
#include "interfaces/lobby.h"

namespace {

// DEBUG (temporary): capture which lobby/member attribute keys a game reads and which it sets, so we
// can see the exact key RoR2 needs for the lobby->gameplay handoff and whether it syncs to a joiner.
void dbg_attr(const std::string& line) {
    const std::string& rd = eosr::global_tracer().run_directory();
    if (rd.empty()) return;
    std::ofstream f((rd + "/attr_debug.log").c_str(), std::ios::out | std::ios::app);
    f << line << "\n";
}
std::string attr_value_str(const EOS_Lobby_AttributeData* d) {
    if (d == 0) return "<null>";
    if (d->ValueType == EOS_ELobbyAttributeType::EOS_AT_STRING)
        return std::string("s:\"") + (d->Value.AsUtf8 ? d->Value.AsUtf8 : "") + "\"";
    char buf[48];
    std::snprintf(buf, sizeof(buf), "t%d:%lld", static_cast<int>(d->ValueType),
                  static_cast<long long>(d->Value.AsInt64));
    return buf;
}

eosr::sdk_lobby* resolve_lobby(eosr::sdk_platform* platform) {
    return (platform != 0 && platform->is_created()) ? &platform->lobby() : 0;
}
typedef eosr::interface_lease<eosr::sdk_lobby> locked_lobby;

locked_lobby live_lobby() {
    return locked_lobby(eosr::if_lobby, resolve_lobby);
}

locked_lobby checked_lobby(EOS_HLobby handle) {
    return locked_lobby(handle, eosr::if_lobby, resolve_lobby);
}

template <class options_type, class delegate_type>
void stub_async(EOS_HLobby handle, const options_type* options, i32 latest, void* client_data,
                delegate_type delegate, std::size_t info_size,
                EOS_EResult valid_options_result = EOS_EResult::EOS_NotImplemented) {
    locked_lobby lobby = checked_lobby(handle);
    if (lobby != 0) {
        const EOS_EResult result = options == 0
            ? EOS_EResult::EOS_InvalidParameters
            : ((options->ApiVersion <= 0 || options->ApiVersion > latest)
                   ? EOS_EResult::EOS_IncompatibleVersion
                   : valid_options_result);
        lobby->queue_stub_result(client_data,
                                 reinterpret_cast<eosr::completion_delegate>(delegate), info_size,
                                 result);
    }
}

template <class options_type, class delegate_type>
EOS_NotificationId stub_notify(EOS_HLobby handle, const options_type* options, i32 latest,
                               void* client_data, delegate_type delegate, std::size_t info_size,
                               const char* event) {
    locked_lobby lobby = checked_lobby(handle);
    if (lobby == 0 || options == 0 || options->ApiVersion <= 0 ||
        options->ApiVersion > latest) {
        return EOS_INVALID_NOTIFICATIONID;
    }
    return lobby->add_stub_notification(
        client_data, reinterpret_cast<eosr::completion_delegate>(delegate), info_size, event);
}

template <class options_type>
i32 api_version(const options_type* options) {
    return options != 0 ? options->ApiVersion : 0;
}

template <class options_type>
EOS_EResult option_version_result(const options_type* options, i32 latest) {
    if (options == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    return (options->ApiVersion > 0 && options->ApiVersion <= latest)
        ? EOS_EResult::EOS_Success
        : EOS_EResult::EOS_IncompatibleVersion;
}

template <class options_type>
bool supported_options(const options_type* options, i32 latest) {
    return options != 0 && options->ApiVersion > 0 && options->ApiVersion <= latest;
}

bool owned_product_user_id(EOS_ProductUserId user) {
    return eosr::id_registry::instance().owns_product_user_id(user);
}

EOS_EResult traced_out_result(eosr::trace_scope& scope, eosr::tracer& trace,
                              EOS_EResult result, const void* out, eosr::field_id field,
                              eosr::label_kind kind) {
    eosr::trace_return value =
        eosr::return_result(static_cast<i32>(result), eosr::result_name(result));
    if (result == EOS_EResult::EOS_Success && out != 0) {
        value.out.push_back(eosr::make_field(
            field, eosr::tv_label(trace.label_pointer(kind, out))));
    }
    scope.returns(value);
    return result;
}

} // namespace

EOS_DECLARE_FUNC(EOS_EResult) EOS_LobbyDetails_CopyAttributeByIndex(EOS_HLobbyDetails Handle, const EOS_LobbyDetails_CopyAttributeByIndexOptions* Options, EOS_Lobby_Attribute ** OutAttribute) {
    eosr::tracer& trace = eosr::global_tracer();
    eosr::trace_scope eosr_trace(trace, __func__, api_version(Options), eosr::call_mode::sync);
    locked_lobby lobby = live_lobby();
    if (OutAttribute != 0) { *OutAttribute = 0; }
    const EOS_EResult result = (lobby != 0)
        ? lobby->details_copy_attribute_by_index(Handle, Options, OutAttribute)
        : EOS_EResult::EOS_InvalidParameters;
    return traced_out_result(eosr_trace, trace, result,
                             OutAttribute != 0 ? *OutAttribute : 0,
                             eosr::field_id::handle, eosr::label_kind::handle);
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_LobbyDetails_CopyAttributeByKey(EOS_HLobbyDetails Handle, const EOS_LobbyDetails_CopyAttributeByKeyOptions* Options, EOS_Lobby_Attribute ** OutAttribute) {
    eosr::tracer& trace = eosr::global_tracer();
    eosr::trace_scope eosr_trace(trace, __func__, api_version(Options), eosr::call_mode::sync);
    locked_lobby lobby = live_lobby();
    if (OutAttribute != 0) { *OutAttribute = 0; }
    const EOS_EResult result = (lobby != 0)
        ? lobby->details_copy_attribute_by_key(Handle, Options, OutAttribute)
        : EOS_EResult::EOS_InvalidParameters;
    if (Options != 0)
        dbg_attr(std::string("READ_LOBBY key=") + (Options->AttrKey ? Options->AttrKey : "?") +
                 (result == EOS_EResult::EOS_Success
                      ? " OK " + (OutAttribute && *OutAttribute ? attr_value_str((*OutAttribute)->Data)
                                                               : std::string())
                      : " MISSING"));
    return traced_out_result(eosr_trace, trace, result,
                             OutAttribute != 0 ? *OutAttribute : 0,
                             eosr::field_id::handle, eosr::label_kind::handle);
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_LobbyDetails_CopyInfo(EOS_HLobbyDetails Handle, const EOS_LobbyDetails_CopyInfoOptions* Options, EOS_LobbyDetails_Info ** OutLobbyDetailsInfo) {
    eosr::tracer& trace = eosr::global_tracer();
    eosr::trace_scope eosr_trace(trace, __func__, api_version(Options), eosr::call_mode::sync);
    locked_lobby lobby = live_lobby();
    if (OutLobbyDetailsInfo != 0) { *OutLobbyDetailsInfo = 0; }
    const EOS_EResult result = (lobby != 0)
        ? lobby->details_copy_info(Handle, Options, OutLobbyDetailsInfo)
        : EOS_EResult::EOS_InvalidParameters;
    return traced_out_result(eosr_trace, trace, result,
                             OutLobbyDetailsInfo != 0 ? *OutLobbyDetailsInfo : 0,
                             eosr::field_id::handle, eosr::label_kind::handle);
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_LobbyDetails_CopyMemberAttributeByIndex(EOS_HLobbyDetails Handle, const EOS_LobbyDetails_CopyMemberAttributeByIndexOptions* Options, EOS_Lobby_Attribute ** OutAttribute) {
    eosr::tracer& trace = eosr::global_tracer();
    eosr::trace_scope eosr_trace(trace, __func__, api_version(Options), eosr::call_mode::sync);
    locked_lobby lobby = live_lobby();
    if (OutAttribute != 0) { *OutAttribute = 0; }
    const EOS_EResult result = (lobby != 0)
        ? lobby->details_copy_member_attribute_by_index(Handle, Options, OutAttribute)
        : EOS_EResult::EOS_InvalidParameters;
    return traced_out_result(eosr_trace, trace, result,
                             OutAttribute != 0 ? *OutAttribute : 0,
                             eosr::field_id::handle, eosr::label_kind::handle);
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_LobbyDetails_CopyMemberAttributeByKey(EOS_HLobbyDetails Handle, const EOS_LobbyDetails_CopyMemberAttributeByKeyOptions* Options, EOS_Lobby_Attribute ** OutAttribute) {
    eosr::tracer& trace = eosr::global_tracer();
    eosr::trace_scope eosr_trace(trace, __func__, api_version(Options), eosr::call_mode::sync);
    locked_lobby lobby = live_lobby();
    if (OutAttribute != 0) { *OutAttribute = 0; }
    const EOS_EResult result = (lobby != 0)
        ? lobby->details_copy_member_attribute_by_key(Handle, Options, OutAttribute)
        : EOS_EResult::EOS_InvalidParameters;
    if (Options != 0)
        dbg_attr(std::string("READ_MEMBER key=") + (Options->AttrKey ? Options->AttrKey : "?") +
                 (result == EOS_EResult::EOS_Success
                      ? " OK " + (OutAttribute && *OutAttribute ? attr_value_str((*OutAttribute)->Data)
                                                               : std::string())
                      : " MISSING"));
    return traced_out_result(eosr_trace, trace, result,
                             OutAttribute != 0 ? *OutAttribute : 0,
                             eosr::field_id::handle, eosr::label_kind::handle);
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_LobbyDetails_CopyMemberInfo(EOS_HLobbyDetails Handle, const EOS_LobbyDetails_CopyMemberInfoOptions* Options, EOS_LobbyDetails_MemberInfo ** OutLobbyDetailsMemberInfo) {
    eosr::tracer& trace = eosr::global_tracer();
    eosr::trace_scope eosr_trace(trace, __func__, api_version(Options), eosr::call_mode::sync);
    locked_lobby lobby = live_lobby();
    if (OutLobbyDetailsMemberInfo != 0) { *OutLobbyDetailsMemberInfo = 0; }
    const EOS_EResult result = (lobby != 0)
        ? lobby->details_copy_member_info(Handle, Options, OutLobbyDetailsMemberInfo)
        : EOS_EResult::EOS_InvalidParameters;
    return traced_out_result(eosr_trace, trace, result,
                             OutLobbyDetailsMemberInfo != 0 ? *OutLobbyDetailsMemberInfo : 0,
                             eosr::field_id::handle, eosr::label_kind::handle);
}

EOS_DECLARE_FUNC(uint32_t) EOS_LobbyDetails_GetAttributeCount(EOS_HLobbyDetails Handle, const EOS_LobbyDetails_GetAttributeCountOptions* Options) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, api_version(Options), eosr::call_mode::sync);
    locked_lobby lobby = live_lobby();
    return eosr::traced_count(eosr_trace,
        (lobby != 0) ? lobby->details_attribute_count(Handle, Options) : static_cast<u32>(0));
}

EOS_DECLARE_FUNC(EOS_ProductUserId) EOS_LobbyDetails_GetLobbyOwner(EOS_HLobbyDetails Handle, const EOS_LobbyDetails_GetLobbyOwnerOptions* Options) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, api_version(Options), eosr::call_mode::sync);
    locked_lobby lobby = live_lobby();
    const EOS_ProductUserId result =
        (lobby != 0) ? lobby->details_get_lobby_owner(Handle, Options) : 0;
    return eosr::traced_handle(eosr_trace, result, eosr::label_kind::puid);
}

EOS_DECLARE_FUNC(uint32_t) EOS_LobbyDetails_GetMemberAttributeCount(EOS_HLobbyDetails Handle, const EOS_LobbyDetails_GetMemberAttributeCountOptions* Options) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, api_version(Options), eosr::call_mode::sync);
    locked_lobby lobby = live_lobby();
    return eosr::traced_count(eosr_trace,
        (lobby != 0) ? lobby->details_member_attribute_count(Handle, Options) : static_cast<u32>(0));
}

EOS_DECLARE_FUNC(EOS_ProductUserId) EOS_LobbyDetails_GetMemberByIndex(EOS_HLobbyDetails Handle, const EOS_LobbyDetails_GetMemberByIndexOptions* Options) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, api_version(Options), eosr::call_mode::sync);
    locked_lobby lobby = live_lobby();
    const EOS_ProductUserId result =
        (lobby != 0) ? lobby->details_member_by_index(Handle, Options) : 0;
    return eosr::traced_handle(eosr_trace, result, eosr::label_kind::puid);
}

EOS_DECLARE_FUNC(uint32_t) EOS_LobbyDetails_GetMemberCount(EOS_HLobbyDetails Handle, const EOS_LobbyDetails_GetMemberCountOptions* Options) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, api_version(Options), eosr::call_mode::sync);
    locked_lobby lobby = live_lobby();
    return eosr::traced_count(eosr_trace,
        (lobby != 0) ? lobby->details_member_count(Handle, Options) : static_cast<u32>(0));
}

EOS_DECLARE_FUNC(void) EOS_LobbyDetails_Info_Release(EOS_LobbyDetails_Info* LobbyDetailsInfo) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, 0, eosr::call_mode::sync);
    eosr::release_lobby_details_info(LobbyDetailsInfo);
}

EOS_DECLARE_FUNC(void) EOS_LobbyDetails_MemberInfo_Release(EOS_LobbyDetails_MemberInfo* LobbyDetailsMemberInfo) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, 0, eosr::call_mode::sync);
    eosr::release_lobby_details_member_info(LobbyDetailsMemberInfo);
}

EOS_DECLARE_FUNC(void) EOS_LobbyDetails_Release(EOS_HLobbyDetails LobbyHandle) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, 0, eosr::call_mode::sync);
    locked_lobby lobby = live_lobby();
    if (lobby != 0) { lobby->details_release(LobbyHandle); }
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_LobbyModification_AddAttribute(EOS_HLobbyModification Handle, const EOS_LobbyModification_AddAttributeOptions* Options) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, api_version(Options), eosr::call_mode::sync);
    locked_lobby lobby = live_lobby();
    const EOS_EResult result = (lobby != 0)
        ? lobby->modification_add_attribute(Handle, Options) : EOS_EResult::EOS_InvalidParameters;
    if (Options != 0 && Options->Attribute != 0)
        dbg_attr(std::string("SET_LOBBY key=") +
                 (Options->Attribute->Key ? Options->Attribute->Key : "?") + " " +
                 attr_value_str(Options->Attribute));
    return eosr::traced_result(eosr_trace, result);
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_LobbyModification_AddMemberAttribute(EOS_HLobbyModification Handle, const EOS_LobbyModification_AddMemberAttributeOptions* Options) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, api_version(Options), eosr::call_mode::sync);
    locked_lobby lobby = live_lobby();
    const EOS_EResult result = (lobby != 0)
        ? lobby->modification_add_member_attribute(Handle, Options)
        : EOS_EResult::EOS_InvalidParameters;
    if (Options != 0 && Options->Attribute != 0)
        dbg_attr(std::string("SET_MEMBER key=") +
                 (Options->Attribute->Key ? Options->Attribute->Key : "?") + " " +
                 attr_value_str(Options->Attribute));
    return eosr::traced_result(eosr_trace, result);
}

EOS_DECLARE_FUNC(void) EOS_LobbyModification_Release(EOS_HLobbyModification LobbyModificationHandle) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, 0, eosr::call_mode::sync);
    locked_lobby lobby = live_lobby();
    if (lobby != 0) { lobby->modification_release(LobbyModificationHandle); }
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_LobbyModification_RemoveAttribute(EOS_HLobbyModification Handle, const EOS_LobbyModification_RemoveAttributeOptions* Options) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, api_version(Options), eosr::call_mode::sync);
    locked_lobby lobby = live_lobby();
    const EOS_EResult result = (lobby != 0)
        ? lobby->modification_remove_attribute(Handle, Options)
        : EOS_EResult::EOS_InvalidParameters;
    return eosr::traced_result(eosr_trace, result);
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_LobbyModification_RemoveMemberAttribute(EOS_HLobbyModification Handle, const EOS_LobbyModification_RemoveMemberAttributeOptions* Options) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, api_version(Options), eosr::call_mode::sync);
    locked_lobby lobby = live_lobby();
    const EOS_EResult result = (lobby != 0)
        ? lobby->modification_remove_member_attribute(Handle, Options)
        : EOS_EResult::EOS_InvalidParameters;
    return eosr::traced_result(eosr_trace, result);
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_LobbyModification_SetAllowedPlatformIds(EOS_HLobbyModification Handle, const EOS_LobbyModification_SetAllowedPlatformIdsOptions* Options) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, api_version(Options), eosr::call_mode::sync);
    locked_lobby lobby = live_lobby();
    const EOS_EResult result = (lobby != 0)
        ? lobby->modification_set_allowed_platform_ids(Handle, Options)
        : EOS_EResult::EOS_InvalidParameters;
    return eosr::traced_result(eosr_trace, result);
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_LobbyModification_SetBucketId(EOS_HLobbyModification Handle, const EOS_LobbyModification_SetBucketIdOptions* Options) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, api_version(Options), eosr::call_mode::sync);
    locked_lobby lobby = live_lobby();
    const EOS_EResult result = (lobby != 0)
        ? lobby->modification_set_bucket_id(Handle, Options) : EOS_EResult::EOS_InvalidParameters;
    return eosr::traced_result(eosr_trace, result);
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_LobbyModification_SetInvitesAllowed(EOS_HLobbyModification Handle, const EOS_LobbyModification_SetInvitesAllowedOptions* Options) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, api_version(Options), eosr::call_mode::sync);
    locked_lobby lobby = live_lobby();
    const EOS_EResult result = (lobby != 0)
        ? lobby->modification_set_invites_allowed(Handle, Options)
        : EOS_EResult::EOS_InvalidParameters;
    return eosr::traced_result(eosr_trace, result);
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_LobbyModification_SetMaxMembers(EOS_HLobbyModification Handle, const EOS_LobbyModification_SetMaxMembersOptions* Options) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, api_version(Options), eosr::call_mode::sync);
    locked_lobby lobby = live_lobby();
    const EOS_EResult result = (lobby != 0)
        ? lobby->modification_set_max_members(Handle, Options)
        : EOS_EResult::EOS_InvalidParameters;
    return eosr::traced_result(eosr_trace, result);
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_LobbyModification_SetPermissionLevel(EOS_HLobbyModification Handle, const EOS_LobbyModification_SetPermissionLevelOptions* Options) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, api_version(Options), eosr::call_mode::sync);
    locked_lobby lobby = live_lobby();
    const EOS_EResult result = (lobby != 0)
        ? lobby->modification_set_permission_level(Handle, Options)
        : EOS_EResult::EOS_InvalidParameters;
    return eosr::traced_result(eosr_trace, result);
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_LobbySearch_CopySearchResultByIndex(EOS_HLobbySearch Handle, const EOS_LobbySearch_CopySearchResultByIndexOptions* Options, EOS_HLobbyDetails* OutLobbyDetailsHandle) {
    eosr::tracer& trace = eosr::global_tracer();
    eosr::trace_scope eosr_trace(trace, __func__, api_version(Options), eosr::call_mode::sync);
    locked_lobby lobby = live_lobby();
    if (OutLobbyDetailsHandle != 0) { *OutLobbyDetailsHandle = 0; }
    const EOS_EResult result = (lobby != 0)
        ? lobby->search_copy_result(Handle, Options, OutLobbyDetailsHandle)
        : EOS_EResult::EOS_InvalidParameters;
    return traced_out_result(eosr_trace, trace, result,
                             OutLobbyDetailsHandle != 0 ? *OutLobbyDetailsHandle : 0,
                             eosr::field_id::lobby, eosr::label_kind::lobby);
}

EOS_DECLARE_FUNC(void) EOS_LobbySearch_Find(EOS_HLobbySearch Handle, const EOS_LobbySearch_FindOptions* Options, void* ClientData, const EOS_LobbySearch_OnFindCallback CompletionDelegate) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, api_version(Options), eosr::call_mode::async);
    locked_lobby lobby = live_lobby();
    if (lobby != 0) { lobby->search_find(Handle, Options, ClientData, CompletionDelegate); }
}

EOS_DECLARE_FUNC(uint32_t) EOS_LobbySearch_GetSearchResultCount(EOS_HLobbySearch Handle, const EOS_LobbySearch_GetSearchResultCountOptions* Options) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, api_version(Options), eosr::call_mode::sync);
    locked_lobby lobby = live_lobby();
    return eosr::traced_count(eosr_trace,
        (lobby != 0) ? lobby->search_result_count(Handle, Options) : static_cast<u32>(0));
}

EOS_DECLARE_FUNC(void) EOS_LobbySearch_Release(EOS_HLobbySearch LobbySearchHandle) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, 0, eosr::call_mode::sync);
    locked_lobby lobby = live_lobby();
    if (lobby != 0) { lobby->search_release(LobbySearchHandle); }
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_LobbySearch_RemoveParameter(EOS_HLobbySearch Handle, const EOS_LobbySearch_RemoveParameterOptions* Options) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, api_version(Options), eosr::call_mode::sync);
    locked_lobby lobby = live_lobby();
    const EOS_EResult result = (lobby != 0)
        ? lobby->search_remove_parameter(Handle, Options) : EOS_EResult::EOS_InvalidParameters;
    return eosr::traced_result(eosr_trace, result);
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_LobbySearch_SetLobbyId(EOS_HLobbySearch Handle, const EOS_LobbySearch_SetLobbyIdOptions* Options) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, api_version(Options), eosr::call_mode::sync);
    locked_lobby lobby = live_lobby();
    const EOS_EResult result = (lobby != 0)
        ? lobby->search_set_lobby_id(Handle, Options) : EOS_EResult::EOS_InvalidParameters;
    return eosr::traced_result(eosr_trace, result);
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_LobbySearch_SetMaxResults(EOS_HLobbySearch Handle, const EOS_LobbySearch_SetMaxResultsOptions* Options) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, api_version(Options), eosr::call_mode::sync);
    locked_lobby lobby = live_lobby();
    const EOS_EResult result = (lobby != 0)
        ? lobby->search_set_max_results(Handle, Options) : EOS_EResult::EOS_InvalidParameters;
    return eosr::traced_result(eosr_trace, result);
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_LobbySearch_SetParameter(EOS_HLobbySearch Handle, const EOS_LobbySearch_SetParameterOptions* Options) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, api_version(Options), eosr::call_mode::sync);
    locked_lobby lobby = live_lobby();
    const EOS_EResult result = (lobby != 0)
        ? lobby->search_set_parameter(Handle, Options) : EOS_EResult::EOS_InvalidParameters;
    return eosr::traced_result(eosr_trace, result);
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_LobbySearch_SetTargetUserId(EOS_HLobbySearch Handle, const EOS_LobbySearch_SetTargetUserIdOptions* Options) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, api_version(Options), eosr::call_mode::sync);
    locked_lobby lobby = live_lobby();
    const EOS_EResult result = (lobby != 0)
        ? lobby->search_set_target_user(Handle, Options) : EOS_EResult::EOS_InvalidParameters;
    return eosr::traced_result(eosr_trace, result);
}

EOS_DECLARE_FUNC(EOS_NotificationId) EOS_Lobby_AddNotifyJoinLobbyAccepted(EOS_HLobby Handle, const EOS_Lobby_AddNotifyJoinLobbyAcceptedOptions* Options, void* ClientData, const EOS_Lobby_OnJoinLobbyAcceptedCallback NotificationFn) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, api_version(Options), eosr::call_mode::sync);
    locked_lobby lobby = checked_lobby(Handle);
    const EOS_NotificationId result = (lobby != 0)
        ? lobby->add_notify_join_lobby_accepted(Options, ClientData, NotificationFn)
        : EOS_INVALID_NOTIFICATIONID;
    return eosr::traced_notification(eosr_trace, result);
}

EOS_DECLARE_FUNC(EOS_NotificationId) EOS_Lobby_AddNotifyLeaveLobbyRequested(EOS_HLobby Handle, const EOS_Lobby_AddNotifyLeaveLobbyRequestedOptions* Options, void* ClientData, const EOS_Lobby_OnLeaveLobbyRequestedCallback NotificationFn) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, api_version(Options), eosr::call_mode::sync);
    const EOS_NotificationId result = stub_notify(
        Handle, Options, EOS_LOBBY_ADDNOTIFYLEAVELOBBYREQUESTED_API_LATEST, ClientData,
        NotificationFn, sizeof(EOS_Lobby_LeaveLobbyRequestedCallbackInfo),
        "LeaveLobbyRequested");
    return eosr::traced_notification(eosr_trace, result);
}

EOS_DECLARE_FUNC(EOS_NotificationId) EOS_Lobby_AddNotifyLobbyInviteAccepted(EOS_HLobby Handle, const EOS_Lobby_AddNotifyLobbyInviteAcceptedOptions* Options, void* ClientData, const EOS_Lobby_OnLobbyInviteAcceptedCallback NotificationFn) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, api_version(Options), eosr::call_mode::sync);
    const EOS_NotificationId result = stub_notify(
        Handle, Options, EOS_LOBBY_ADDNOTIFYLOBBYINVITEACCEPTED_API_LATEST, ClientData,
        NotificationFn, sizeof(EOS_Lobby_LobbyInviteAcceptedCallbackInfo),
        "LobbyInviteAccepted");
    return eosr::traced_notification(eosr_trace, result);
}

EOS_DECLARE_FUNC(EOS_NotificationId) EOS_Lobby_AddNotifyLobbyInviteReceived(EOS_HLobby Handle, const EOS_Lobby_AddNotifyLobbyInviteReceivedOptions* Options, void* ClientData, const EOS_Lobby_OnLobbyInviteReceivedCallback NotificationFn) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, api_version(Options), eosr::call_mode::sync);
    const EOS_NotificationId result = stub_notify(
        Handle, Options, EOS_LOBBY_ADDNOTIFYLOBBYINVITERECEIVED_API_LATEST, ClientData,
        NotificationFn, sizeof(EOS_Lobby_LobbyInviteReceivedCallbackInfo),
        "LobbyInviteReceived");
    return eosr::traced_notification(eosr_trace, result);
}

EOS_DECLARE_FUNC(EOS_NotificationId) EOS_Lobby_AddNotifyLobbyInviteRejected(EOS_HLobby Handle, const EOS_Lobby_AddNotifyLobbyInviteRejectedOptions* Options, void* ClientData, const EOS_Lobby_OnLobbyInviteRejectedCallback NotificationFn) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, api_version(Options), eosr::call_mode::sync);
    const EOS_NotificationId result = stub_notify(
        Handle, Options, EOS_LOBBY_ADDNOTIFYLOBBYINVITEREJECTED_API_LATEST, ClientData,
        NotificationFn, sizeof(EOS_Lobby_LobbyInviteRejectedCallbackInfo),
        "LobbyInviteRejected");
    return eosr::traced_notification(eosr_trace, result);
}

EOS_DECLARE_FUNC(EOS_NotificationId) EOS_Lobby_AddNotifyLobbyMemberStatusReceived(EOS_HLobby Handle, const EOS_Lobby_AddNotifyLobbyMemberStatusReceivedOptions* Options, void* ClientData, const EOS_Lobby_OnLobbyMemberStatusReceivedCallback NotificationFn) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, api_version(Options), eosr::call_mode::sync);
    locked_lobby lobby = checked_lobby(Handle);
    const EOS_NotificationId result = (lobby != 0)
        ? lobby->add_notify_lobby_member_status_received(Options, ClientData, NotificationFn)
        : EOS_INVALID_NOTIFICATIONID;
    return eosr::traced_notification(eosr_trace, result);
}

EOS_DECLARE_FUNC(EOS_NotificationId) EOS_Lobby_AddNotifyLobbyMemberUpdateReceived(EOS_HLobby Handle, const EOS_Lobby_AddNotifyLobbyMemberUpdateReceivedOptions* Options, void* ClientData, const EOS_Lobby_OnLobbyMemberUpdateReceivedCallback NotificationFn) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, api_version(Options), eosr::call_mode::sync);
    locked_lobby lobby = checked_lobby(Handle);
    const EOS_NotificationId result = (lobby != 0)
        ? lobby->add_notify_lobby_member_update_received(Options, ClientData, NotificationFn)
        : EOS_INVALID_NOTIFICATIONID;
    return eosr::traced_notification(eosr_trace, result);
}

EOS_DECLARE_FUNC(EOS_NotificationId) EOS_Lobby_AddNotifyLobbyUpdateReceived(EOS_HLobby Handle, const EOS_Lobby_AddNotifyLobbyUpdateReceivedOptions* Options, void* ClientData, const EOS_Lobby_OnLobbyUpdateReceivedCallback NotificationFn) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, api_version(Options), eosr::call_mode::sync);
    locked_lobby lobby = checked_lobby(Handle);
    const EOS_NotificationId result = (lobby != 0)
        ? lobby->add_notify_lobby_update_received(Options, ClientData, NotificationFn)
        : EOS_INVALID_NOTIFICATIONID;
    return eosr::traced_notification(eosr_trace, result);
}

EOS_DECLARE_FUNC(EOS_NotificationId) EOS_Lobby_AddNotifyRTCRoomConnectionChanged(EOS_HLobby Handle, const EOS_Lobby_AddNotifyRTCRoomConnectionChangedOptions* Options, void* ClientData, const EOS_Lobby_OnRTCRoomConnectionChangedCallback NotificationFn) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, api_version(Options), eosr::call_mode::sync);
    const EOS_NotificationId result = stub_notify(
        Handle, Options, EOS_LOBBY_ADDNOTIFYRTCROOMCONNECTIONCHANGED_API_LATEST, ClientData,
        NotificationFn,
        sizeof(EOS_Lobby_RTCRoomConnectionChangedCallbackInfo),
        "LobbyRTCRoomConnectionChanged");
    return eosr::traced_notification(eosr_trace, result);
}

EOS_DECLARE_FUNC(EOS_NotificationId) EOS_Lobby_AddNotifySendLobbyNativeInviteRequested(EOS_HLobby Handle, const EOS_Lobby_AddNotifySendLobbyNativeInviteRequestedOptions* Options, void* ClientData, const EOS_Lobby_OnSendLobbyNativeInviteRequestedCallback NotificationFn) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, api_version(Options), eosr::call_mode::sync);
    const EOS_NotificationId result = stub_notify(
        Handle, Options, EOS_LOBBY_ADDNOTIFYSENDLOBBYNATIVEINVITEREQUESTED_API_LATEST,
        ClientData, NotificationFn,
        sizeof(EOS_Lobby_SendLobbyNativeInviteRequestedCallbackInfo),
        "SendLobbyNativeInviteRequested");
    return eosr::traced_notification(eosr_trace, result);
}

EOS_DECLARE_FUNC(void) EOS_Lobby_Attribute_Release(EOS_Lobby_Attribute* LobbyAttribute) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, 0, eosr::call_mode::sync);
    eosr::release_lobby_attribute(LobbyAttribute);
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_Lobby_CopyLobbyDetailsHandle(EOS_HLobby Handle, const EOS_Lobby_CopyLobbyDetailsHandleOptions* Options, EOS_HLobbyDetails* OutLobbyDetailsHandle) {
    eosr::tracer& trace = eosr::global_tracer();
    eosr::trace_scope eosr_trace(trace, __func__, api_version(Options), eosr::call_mode::sync);
    locked_lobby lobby = checked_lobby(Handle);
    if (OutLobbyDetailsHandle != 0) { *OutLobbyDetailsHandle = 0; }
    if (lobby == 0) {
        return eosr::traced_result(eosr_trace, EOS_EResult::EOS_InvalidParameters);
    }
    const EOS_EResult result = lobby->copy_lobby_details_handle(Options, OutLobbyDetailsHandle);
    return traced_out_result(eosr_trace, trace, result,
                             OutLobbyDetailsHandle != 0 ? *OutLobbyDetailsHandle : 0,
                             eosr::field_id::lobby, eosr::label_kind::lobby);
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_Lobby_CopyLobbyDetailsHandleByInviteId(EOS_HLobby Handle, const EOS_Lobby_CopyLobbyDetailsHandleByInviteIdOptions* Options, EOS_HLobbyDetails* OutLobbyDetailsHandle) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, api_version(Options), eosr::call_mode::sync);
    if (OutLobbyDetailsHandle != 0) { *OutLobbyDetailsHandle = 0; }
    EOS_EResult result = option_version_result(
        Options, EOS_LOBBY_COPYLOBBYDETAILSHANDLEBYINVITEID_API_LATEST);
    if (checked_lobby(Handle) == 0 || OutLobbyDetailsHandle == 0) {
        result = EOS_EResult::EOS_InvalidParameters;
    } else if (result == EOS_EResult::EOS_Success && Options->InviteId == 0) {
        result = EOS_EResult::EOS_InvalidParameters;
    } else if (result == EOS_EResult::EOS_Success) {
        result = EOS_EResult::EOS_NotFound;
    }
    return eosr::traced_result(eosr_trace, result);
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_Lobby_CopyLobbyDetailsHandleByUiEventId(EOS_HLobby Handle, const EOS_Lobby_CopyLobbyDetailsHandleByUiEventIdOptions* Options, EOS_HLobbyDetails* OutLobbyDetailsHandle) {
    eosr::tracer& trace = eosr::global_tracer();
    eosr::trace_scope eosr_trace(trace, __func__, api_version(Options), eosr::call_mode::sync);
    locked_lobby lobby = checked_lobby(Handle);
    if (OutLobbyDetailsHandle != 0) { *OutLobbyDetailsHandle = 0; }
    if (lobby == 0) {
        return eosr::traced_result(eosr_trace, EOS_EResult::EOS_InvalidParameters);
    }
    const EOS_EResult result = lobby->copy_lobby_details_by_ui_event(Options, OutLobbyDetailsHandle);
    return traced_out_result(eosr_trace, trace, result,
                             OutLobbyDetailsHandle != 0 ? *OutLobbyDetailsHandle : 0,
                             eosr::field_id::lobby, eosr::label_kind::lobby);
}

EOS_DECLARE_FUNC(void) EOS_Lobby_CreateLobby(EOS_HLobby Handle, const EOS_Lobby_CreateLobbyOptions* Options, void* ClientData, const EOS_Lobby_OnCreateLobbyCallback CompletionDelegate) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, api_version(Options), eosr::call_mode::async);
    locked_lobby lobby = checked_lobby(Handle);
    if (lobby != 0) { lobby->create_lobby(Options, ClientData, CompletionDelegate); }
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_Lobby_CreateLobbySearch(EOS_HLobby Handle, const EOS_Lobby_CreateLobbySearchOptions* Options, EOS_HLobbySearch* OutLobbySearchHandle) {
    eosr::tracer& trace = eosr::global_tracer();
    eosr::trace_scope eosr_trace(trace, __func__, api_version(Options), eosr::call_mode::sync);
    locked_lobby lobby = checked_lobby(Handle);
    if (OutLobbySearchHandle != 0) { *OutLobbySearchHandle = 0; }
    if (lobby == 0) {
        return eosr::traced_result(eosr_trace, EOS_EResult::EOS_InvalidParameters);
    }
    const EOS_EResult result = lobby->create_lobby_search(Options, OutLobbySearchHandle);
    return traced_out_result(eosr_trace, trace, result,
                             OutLobbySearchHandle != 0 ? *OutLobbySearchHandle : 0,
                             eosr::field_id::handle, eosr::label_kind::handle);
}

EOS_DECLARE_FUNC(void) EOS_Lobby_DestroyLobby(EOS_HLobby Handle, const EOS_Lobby_DestroyLobbyOptions* Options, void* ClientData, const EOS_Lobby_OnDestroyLobbyCallback CompletionDelegate) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, api_version(Options), eosr::call_mode::async);
    locked_lobby lobby = checked_lobby(Handle);
    if (lobby != 0) { lobby->destroy_lobby(Options, ClientData, CompletionDelegate); }
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_Lobby_GetConnectString(EOS_HLobby Handle, const EOS_Lobby_GetConnectStringOptions* Options, char* OutBuffer, uint32_t* InOutBufferLength) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, api_version(Options), eosr::call_mode::sync);
    EOS_EResult result = option_version_result(Options, EOS_LOBBY_GETCONNECTSTRING_API_LATEST);
    if (checked_lobby(Handle) == 0 || OutBuffer == 0 || InOutBufferLength == 0) {
        result = EOS_EResult::EOS_InvalidParameters;
    } else if (result == EOS_EResult::EOS_Success &&
               !owned_product_user_id(Options->LocalUserId)) {
        result = EOS_EResult::EOS_InvalidParameters;
    } else if (result == EOS_EResult::EOS_Success) {
        result = EOS_EResult::EOS_NotImplemented;
    }
    return eosr::traced_result(eosr_trace, result);
}

EOS_DECLARE_FUNC(uint32_t) EOS_Lobby_GetInviteCount(EOS_HLobby Handle, const EOS_Lobby_GetInviteCountOptions* Options) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, api_version(Options), eosr::call_mode::sync);
    const bool valid_request =
        checked_lobby(Handle) != 0 &&
        option_version_result(Options, EOS_LOBBY_GETINVITECOUNT_API_LATEST) ==
            EOS_EResult::EOS_Success &&
        owned_product_user_id(Options->LocalUserId);
    (void)valid_request;
    return eosr::traced_count(eosr_trace, static_cast<u32>(0));
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_Lobby_GetInviteIdByIndex(EOS_HLobby Handle, const EOS_Lobby_GetInviteIdByIndexOptions* Options, char* OutBuffer, int32_t* InOutBufferLength) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, api_version(Options), eosr::call_mode::sync);
    (void)OutBuffer;
    EOS_EResult result = option_version_result(Options, EOS_LOBBY_GETINVITEIDBYINDEX_API_LATEST);
    if (checked_lobby(Handle) == 0 || InOutBufferLength == 0) {
        result = EOS_EResult::EOS_InvalidParameters;
    } else if (result == EOS_EResult::EOS_Success &&
               !owned_product_user_id(Options->LocalUserId)) {
        result = EOS_EResult::EOS_InvalidParameters;
    } else if (result == EOS_EResult::EOS_Success) {
        result = EOS_EResult::EOS_NotFound;
    }
    return eosr::traced_result(eosr_trace, result);
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_Lobby_GetRTCRoomName(EOS_HLobby Handle, const EOS_Lobby_GetRTCRoomNameOptions* Options, char* OutBuffer, uint32_t* InOutBufferLength) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, api_version(Options), eosr::call_mode::sync);
    locked_lobby lobby = checked_lobby(Handle);
    const EOS_EResult result = (lobby != 0)
        ? lobby->get_rtc_room_name(Options, OutBuffer, InOutBufferLength)
        : EOS_EResult::EOS_InvalidParameters;
    eosr::trace_return value =
        eosr::return_result(static_cast<i32>(result), eosr::result_name(result));
    if ((result == EOS_EResult::EOS_Success || result == EOS_EResult::EOS_LimitExceeded) &&
        InOutBufferLength != 0) {
        value.out.push_back(eosr::make_field(eosr::field_id::len,
                                             eosr::tv_uint(*InOutBufferLength)));
    }
    eosr_trace.returns(value);
    return result;
}

EOS_DECLARE_FUNC(void) EOS_Lobby_HardMuteMember(EOS_HLobby Handle, const EOS_Lobby_HardMuteMemberOptions* Options, void* ClientData, const EOS_Lobby_OnHardMuteMemberCallback CompletionDelegate) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, api_version(Options), eosr::call_mode::async);
    EOS_EResult result = EOS_EResult::EOS_NotImplemented;
    if (supported_options(Options, EOS_LOBBY_HARDMUTEMEMBER_API_LATEST) &&
        (!owned_product_user_id(Options->LocalUserId) ||
         !owned_product_user_id(Options->TargetUserId))) {
        result = EOS_EResult::EOS_InvalidParameters;
    }
    stub_async(Handle, Options, EOS_LOBBY_HARDMUTEMEMBER_API_LATEST, ClientData,
               CompletionDelegate,
               sizeof(EOS_Lobby_HardMuteMemberCallbackInfo), result);
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_Lobby_IsRTCRoomConnected(EOS_HLobby Handle, const EOS_Lobby_IsRTCRoomConnectedOptions* Options, EOS_Bool* bOutIsConnected) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, api_version(Options), eosr::call_mode::sync);
    if (bOutIsConnected != 0) { *bOutIsConnected = EOS_FALSE; }
    locked_lobby lobby = checked_lobby(Handle);
    const EOS_EResult result = (lobby != 0)
        ? lobby->is_rtc_room_connected(Options, bOutIsConnected)
        : EOS_EResult::EOS_InvalidParameters;
    return eosr::traced_result(eosr_trace, result);
}

EOS_DECLARE_FUNC(void) EOS_Lobby_JoinLobby(EOS_HLobby Handle, const EOS_Lobby_JoinLobbyOptions* Options, void* ClientData, const EOS_Lobby_OnJoinLobbyCallback CompletionDelegate) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, api_version(Options), eosr::call_mode::async);
    locked_lobby lobby = checked_lobby(Handle);
    if (lobby != 0) { lobby->join_lobby(Options, ClientData, CompletionDelegate); }
}

EOS_DECLARE_FUNC(void) EOS_Lobby_JoinLobbyById(EOS_HLobby Handle, const EOS_Lobby_JoinLobbyByIdOptions* Options, void* ClientData, const EOS_Lobby_OnJoinLobbyByIdCallback CompletionDelegate) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, api_version(Options), eosr::call_mode::async);
    locked_lobby lobby = checked_lobby(Handle);
    if (lobby != 0) { lobby->join_lobby_by_id(Options, ClientData, CompletionDelegate); }
}

EOS_DECLARE_FUNC(void) EOS_Lobby_JoinRTCRoom(EOS_HLobby Handle, const EOS_Lobby_JoinRTCRoomOptions* Options, void* ClientData, const EOS_Lobby_OnJoinRTCRoomCallback CompletionDelegate) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, api_version(Options), eosr::call_mode::async);
    EOS_EResult result = EOS_EResult::EOS_NotImplemented;
    if (Options != 0 && Options->ApiVersion > 0 &&
        Options->ApiVersion <= EOS_LOBBY_JOINRTCROOM_API_LATEST &&
        !eosr::lobby_local_rtc_options_version_ok(Options->LocalRTCOptions)) {
        result = EOS_EResult::EOS_IncompatibleVersion;
    }
    if (result == EOS_EResult::EOS_NotImplemented &&
        supported_options(Options, EOS_LOBBY_JOINRTCROOM_API_LATEST) &&
        !owned_product_user_id(Options->LocalUserId)) {
        result = EOS_EResult::EOS_InvalidParameters;
    }
    stub_async(Handle, Options, EOS_LOBBY_JOINRTCROOM_API_LATEST, ClientData,
               CompletionDelegate, sizeof(EOS_Lobby_JoinRTCRoomCallbackInfo), result);
}

EOS_DECLARE_FUNC(void) EOS_Lobby_KickMember(EOS_HLobby Handle, const EOS_Lobby_KickMemberOptions* Options, void* ClientData, const EOS_Lobby_OnKickMemberCallback CompletionDelegate) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, api_version(Options), eosr::call_mode::async);
    locked_lobby lobby = checked_lobby(Handle);
    if (lobby != 0) { lobby->kick_member(Options, ClientData, CompletionDelegate); }
}

EOS_DECLARE_FUNC(void) EOS_Lobby_LeaveLobby(EOS_HLobby Handle, const EOS_Lobby_LeaveLobbyOptions* Options, void* ClientData, const EOS_Lobby_OnLeaveLobbyCallback CompletionDelegate) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, api_version(Options), eosr::call_mode::async);
    locked_lobby lobby = checked_lobby(Handle);
    if (lobby != 0) { lobby->leave_lobby(Options, ClientData, CompletionDelegate); }
}

EOS_DECLARE_FUNC(void) EOS_Lobby_LeaveRTCRoom(EOS_HLobby Handle, const EOS_Lobby_LeaveRTCRoomOptions* Options, void* ClientData, const EOS_Lobby_OnLeaveRTCRoomCallback CompletionDelegate) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, api_version(Options), eosr::call_mode::async);
    EOS_EResult result = EOS_EResult::EOS_NotImplemented;
    if (supported_options(Options, EOS_LOBBY_LEAVERTCROOM_API_LATEST) &&
        !owned_product_user_id(Options->LocalUserId)) {
        result = EOS_EResult::EOS_InvalidParameters;
    }
    stub_async(Handle, Options, EOS_LOBBY_LEAVERTCROOM_API_LATEST, ClientData,
               CompletionDelegate,
               sizeof(EOS_Lobby_LeaveRTCRoomCallbackInfo), result);
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_Lobby_ParseConnectString(EOS_HLobby Handle, const EOS_Lobby_ParseConnectStringOptions* Options, char* OutBuffer, uint32_t* InOutBufferLength) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, api_version(Options), eosr::call_mode::sync);
    EOS_EResult result = option_version_result(Options, EOS_LOBBY_PARSECONNECTSTRING_API_LATEST);
    if (checked_lobby(Handle) == 0 || OutBuffer == 0 || InOutBufferLength == 0) {
        result = EOS_EResult::EOS_InvalidParameters;
    } else if (result == EOS_EResult::EOS_Success) {
        result = EOS_EResult::EOS_NotImplemented;
    }
    return eosr::traced_result(eosr_trace, result);
}

EOS_DECLARE_FUNC(void) EOS_Lobby_PromoteMember(EOS_HLobby Handle, const EOS_Lobby_PromoteMemberOptions* Options, void* ClientData, const EOS_Lobby_OnPromoteMemberCallback CompletionDelegate) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, api_version(Options), eosr::call_mode::async);
    locked_lobby lobby = checked_lobby(Handle);
    if (lobby != 0) { lobby->promote_member(Options, ClientData, CompletionDelegate); }
}

EOS_DECLARE_FUNC(void) EOS_Lobby_QueryInvites(EOS_HLobby Handle, const EOS_Lobby_QueryInvitesOptions* Options, void* ClientData, const EOS_Lobby_OnQueryInvitesCallback CompletionDelegate) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, api_version(Options), eosr::call_mode::async);
    EOS_EResult result = EOS_EResult::EOS_NotImplemented;
    if (supported_options(Options, EOS_LOBBY_QUERYINVITES_API_LATEST) &&
        !owned_product_user_id(Options->LocalUserId)) {
        result = EOS_EResult::EOS_InvalidParameters;
    }
    stub_async(Handle, Options, EOS_LOBBY_QUERYINVITES_API_LATEST, ClientData,
               CompletionDelegate, sizeof(EOS_Lobby_QueryInvitesCallbackInfo), result);
}

EOS_DECLARE_FUNC(void) EOS_Lobby_RejectInvite(EOS_HLobby Handle, const EOS_Lobby_RejectInviteOptions* Options, void* ClientData, const EOS_Lobby_OnRejectInviteCallback CompletionDelegate) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, api_version(Options), eosr::call_mode::async);
    EOS_EResult result = EOS_EResult::EOS_NotImplemented;
    if (supported_options(Options, EOS_LOBBY_REJECTINVITE_API_LATEST) &&
        !owned_product_user_id(Options->LocalUserId)) {
        result = EOS_EResult::EOS_InvalidParameters;
    }
    stub_async(Handle, Options, EOS_LOBBY_REJECTINVITE_API_LATEST, ClientData,
               CompletionDelegate, sizeof(EOS_Lobby_RejectInviteCallbackInfo), result);
}

EOS_DECLARE_FUNC(void) EOS_Lobby_RemoveNotifyJoinLobbyAccepted(EOS_HLobby Handle, EOS_NotificationId InId) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, 0, eosr::call_mode::sync);
    locked_lobby lobby = checked_lobby(Handle);
    if (lobby != 0) { lobby->remove_notify(InId); }
}

EOS_DECLARE_FUNC(void) EOS_Lobby_RemoveNotifyLeaveLobbyRequested(EOS_HLobby Handle, EOS_NotificationId InId) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, 0, eosr::call_mode::sync);
    locked_lobby lobby = checked_lobby(Handle);
    if (lobby != 0) { lobby->remove_notify(InId); }
}

EOS_DECLARE_FUNC(void) EOS_Lobby_RemoveNotifyLobbyInviteAccepted(EOS_HLobby Handle, EOS_NotificationId InId) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, 0, eosr::call_mode::sync);
    locked_lobby lobby = checked_lobby(Handle);
    if (lobby != 0) { lobby->remove_notify(InId); }
}

EOS_DECLARE_FUNC(void) EOS_Lobby_RemoveNotifyLobbyInviteReceived(EOS_HLobby Handle, EOS_NotificationId InId) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, 0, eosr::call_mode::sync);
    locked_lobby lobby = checked_lobby(Handle);
    if (lobby != 0) { lobby->remove_notify(InId); }
}

EOS_DECLARE_FUNC(void) EOS_Lobby_RemoveNotifyLobbyInviteRejected(EOS_HLobby Handle, EOS_NotificationId InId) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, 0, eosr::call_mode::sync);
    locked_lobby lobby = checked_lobby(Handle);
    if (lobby != 0) { lobby->remove_notify(InId); }
}

EOS_DECLARE_FUNC(void) EOS_Lobby_RemoveNotifyLobbyMemberStatusReceived(EOS_HLobby Handle, EOS_NotificationId InId) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, 0, eosr::call_mode::sync);
    locked_lobby lobby = checked_lobby(Handle);
    if (lobby != 0) { lobby->remove_notify(InId); }
}

EOS_DECLARE_FUNC(void) EOS_Lobby_RemoveNotifyLobbyMemberUpdateReceived(EOS_HLobby Handle, EOS_NotificationId InId) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, 0, eosr::call_mode::sync);
    locked_lobby lobby = checked_lobby(Handle);
    if (lobby != 0) { lobby->remove_notify(InId); }
}

EOS_DECLARE_FUNC(void) EOS_Lobby_RemoveNotifyLobbyUpdateReceived(EOS_HLobby Handle, EOS_NotificationId InId) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, 0, eosr::call_mode::sync);
    locked_lobby lobby = checked_lobby(Handle);
    if (lobby != 0) { lobby->remove_notify(InId); }
}

EOS_DECLARE_FUNC(void) EOS_Lobby_RemoveNotifyRTCRoomConnectionChanged(EOS_HLobby Handle, EOS_NotificationId InId) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, 0, eosr::call_mode::sync);
    locked_lobby lobby = checked_lobby(Handle);
    if (lobby != 0) { lobby->remove_notify(InId); }
}

EOS_DECLARE_FUNC(void) EOS_Lobby_RemoveNotifySendLobbyNativeInviteRequested(EOS_HLobby Handle, EOS_NotificationId InId) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, 0, eosr::call_mode::sync);
    locked_lobby lobby = checked_lobby(Handle);
    if (lobby != 0) { lobby->remove_notify(InId); }
}

EOS_DECLARE_FUNC(void) EOS_Lobby_SendInvite(EOS_HLobby Handle, const EOS_Lobby_SendInviteOptions* Options, void* ClientData, const EOS_Lobby_OnSendInviteCallback CompletionDelegate) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, api_version(Options), eosr::call_mode::async);
    EOS_EResult result = EOS_EResult::EOS_NotImplemented;
    if (supported_options(Options, EOS_LOBBY_SENDINVITE_API_LATEST) &&
        (!owned_product_user_id(Options->LocalUserId) ||
         !owned_product_user_id(Options->TargetUserId))) {
        result = EOS_EResult::EOS_InvalidParameters;
    }
    stub_async(Handle, Options, EOS_LOBBY_SENDINVITE_API_LATEST, ClientData,
               CompletionDelegate, sizeof(EOS_Lobby_SendInviteCallbackInfo), result);
}

EOS_DECLARE_FUNC(void) EOS_Lobby_UpdateLobby(EOS_HLobby Handle, const EOS_Lobby_UpdateLobbyOptions* Options, void* ClientData, const EOS_Lobby_OnUpdateLobbyCallback CompletionDelegate) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), __func__, api_version(Options), eosr::call_mode::async);
    locked_lobby lobby = checked_lobby(Handle);
    if (lobby != 0) { lobby->update_lobby(Options, ClientData, CompletionDelegate); }
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_Lobby_UpdateLobbyModification(EOS_HLobby Handle, const EOS_Lobby_UpdateLobbyModificationOptions* Options, EOS_HLobbyModification* OutLobbyModificationHandle) {
    eosr::tracer& trace = eosr::global_tracer();
    eosr::trace_scope eosr_trace(trace, __func__, api_version(Options), eosr::call_mode::sync);
    locked_lobby lobby = checked_lobby(Handle);
    if (OutLobbyModificationHandle != 0) { *OutLobbyModificationHandle = 0; }
    if (lobby == 0) {
        return eosr::traced_result(eosr_trace, EOS_EResult::EOS_InvalidParameters);
    }
    const EOS_EResult result =
        lobby->update_lobby_modification(Options, OutLobbyModificationHandle);
    return traced_out_result(eosr_trace, trace, result,
                             OutLobbyModificationHandle != 0
                                 ? *OutLobbyModificationHandle : 0,
                             eosr::field_id::handle, eosr::label_kind::handle);
}
