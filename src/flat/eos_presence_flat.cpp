// Flat C ABI trampolines for the Presence interface and its PresenceModification sub-handle.
//
// The modification calls (EOS_PresenceModification_*) take the sub-handle as their first argument,
// not the platform's Presence handle, so there is no slot to compare them against. They resolve
// through the live platform and are validated against the store that minted them, which makes an
// unknown or stale handle a rejection instead of a dereference.
#include "eos_presence.h"

#include "common/eos_names.h"
#include "core/platform.h"
#include "core/runtime.h"
#include "core/tracer.h"
#include "flat/shared.h"
#include "interfaces/presence.h"

namespace {

eosr::sdk_presence* resolve_presence(eosr::sdk_platform* platform) {
    return (platform != 0 && platform->is_created()) ? &platform->presence() : 0;
}

typedef eosr::interface_lease<eosr::sdk_presence> locked_presence;

locked_presence live_presence() {
    return locked_presence(eosr::if_presence, resolve_presence);
}

locked_presence checked_presence(EOS_HPresence handle) {
    return locked_presence(handle, eosr::if_presence, resolve_presence);
}

} // namespace

// --- Presence ---

EOS_DECLARE_FUNC(void) EOS_Presence_QueryPresence(EOS_HPresence Handle, const EOS_Presence_QueryPresenceOptions* Options,
                                                  void* ClientData, const EOS_Presence_OnQueryPresenceCompleteCallback CompletionDelegate) {
    eosr::async_call eosr_trace("EOS_Presence_QueryPresence", Options);
    locked_presence presence = checked_presence(Handle);
    if (presence != 0) {
        presence->query_presence(Options, ClientData, CompletionDelegate);
    }
}

EOS_DECLARE_FUNC(EOS_Bool) EOS_Presence_HasPresence(EOS_HPresence Handle, const EOS_Presence_HasPresenceOptions* Options) {
    eosr::sync_call eosr_trace("EOS_Presence_HasPresence", Options);
    locked_presence presence = checked_presence(Handle);
    const EOS_Bool result = (presence != 0) ? presence->has_presence(Options) : EOS_FALSE;
    return eosr::traced_bool(eosr_trace, result);
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_Presence_CopyPresence(EOS_HPresence Handle, const EOS_Presence_CopyPresenceOptions* Options, EOS_Presence_Info** OutPresence) {
    eosr::tracer& trace = eosr::global_tracer();
    eosr::sync_call eosr_trace("EOS_Presence_CopyPresence", Options);
    locked_presence presence = checked_presence(Handle);
    if (presence == 0) {
        // The header promises OutPresence is NULL on any non-success return.
        if (OutPresence != 0) {
            *OutPresence = 0;
        }
        return eosr::traced_result(eosr_trace, EOS_EResult::EOS_InvalidParameters);
    }
    const EOS_EResult result = presence->copy_presence(Options, OutPresence);
    eosr::trace_return value =
        eosr::return_result(static_cast<i32>(result), eosr::result_name(result));
    if (result == EOS_EResult::EOS_Success && OutPresence != 0 && *OutPresence != 0) {
        value.out.push_back(eosr::make_field(
            eosr::field_id::handle,
            eosr::tv_label(trace.label_pointer(eosr::label_kind::handle, *OutPresence))));
    }
    eosr_trace.returns(value);
    return result;
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_Presence_CreatePresenceModification(EOS_HPresence Handle, const EOS_Presence_CreatePresenceModificationOptions* Options, EOS_HPresenceModification* OutPresenceModificationHandle) {
    eosr::tracer& trace = eosr::global_tracer();
    eosr::sync_call eosr_trace("EOS_Presence_CreatePresenceModification", Options);
    locked_presence presence = checked_presence(Handle);
    if (presence == 0) {
        if (OutPresenceModificationHandle != 0) {
            *OutPresenceModificationHandle = 0;
        }
        return eosr::traced_result(eosr_trace, EOS_EResult::EOS_InvalidParameters);
    }
    const EOS_EResult result =
        presence->create_presence_modification(Options, OutPresenceModificationHandle);
    eosr::trace_return value =
        eosr::return_result(static_cast<i32>(result), eosr::result_name(result));
    if (result == EOS_EResult::EOS_Success && OutPresenceModificationHandle != 0 &&
        *OutPresenceModificationHandle != 0) {
        value.out.push_back(eosr::make_field(
            eosr::field_id::handle,
            eosr::tv_label(trace.label_pointer(eosr::label_kind::handle,
                                               *OutPresenceModificationHandle))));
    }
    eosr_trace.returns(value);
    return result;
}

EOS_DECLARE_FUNC(void) EOS_Presence_SetPresence(EOS_HPresence Handle, const EOS_Presence_SetPresenceOptions* Options,
                                                void* ClientData, const EOS_Presence_SetPresenceCompleteCallback CompletionDelegate) {
    eosr::async_call eosr_trace("EOS_Presence_SetPresence", Options);
    locked_presence presence = checked_presence(Handle);
    if (presence != 0) {
        presence->set_presence(Options, ClientData, CompletionDelegate);
    }
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_Presence_GetJoinInfo(EOS_HPresence Handle, const EOS_Presence_GetJoinInfoOptions* Options, char* OutBuffer, int32_t* InOutBufferLength) {
    eosr::sync_call eosr_trace("EOS_Presence_GetJoinInfo", Options);
    locked_presence presence = checked_presence(Handle);
    const EOS_EResult result =
        (presence != 0) ? presence->get_join_info(Options, OutBuffer, InOutBufferLength)
                        : EOS_EResult::EOS_InvalidParameters;
    eosr::trace_return value =
        eosr::return_result(static_cast<i32>(result), eosr::result_name(result));
    if ((result == EOS_EResult::EOS_Success || result == EOS_EResult::EOS_LimitExceeded) &&
        InOutBufferLength != 0) {
        value.out.push_back(eosr::make_field(
            eosr::field_id::len,
            eosr::tv_uint(static_cast<u64>(*InOutBufferLength < 0 ? 0 : *InOutBufferLength))));
    }
    eosr_trace.returns(value);
    return result;
}

EOS_DECLARE_FUNC(EOS_NotificationId) EOS_Presence_AddNotifyOnPresenceChanged(EOS_HPresence Handle, const EOS_Presence_AddNotifyOnPresenceChangedOptions* Options,
                                                                            void* ClientData, const EOS_Presence_OnPresenceChangedCallback NotificationHandler) {
    eosr::sync_call eosr_trace("EOS_Presence_AddNotifyOnPresenceChanged", Options);
    locked_presence presence = checked_presence(Handle);
    const EOS_NotificationId result =
        (presence != 0)
            ? presence->add_notify_on_presence_changed(ClientData, NotificationHandler)
            : EOS_INVALID_NOTIFICATIONID;
    return eosr::traced_notification(eosr_trace, result);
}

EOS_DECLARE_FUNC(void) EOS_Presence_RemoveNotifyOnPresenceChanged(EOS_HPresence Handle, EOS_NotificationId NotificationId) {
    eosr::sync_call eosr_trace("EOS_Presence_RemoveNotifyOnPresenceChanged");
    locked_presence presence = checked_presence(Handle);
    if (presence != 0) {
        presence->remove_notify_on_presence_changed(NotificationId);
    }
}

EOS_DECLARE_FUNC(EOS_NotificationId) EOS_Presence_AddNotifyJoinGameAccepted(EOS_HPresence Handle, const EOS_Presence_AddNotifyJoinGameAcceptedOptions* Options,
                                                                           void* ClientData, const EOS_Presence_OnJoinGameAcceptedCallback NotificationFn) {
    eosr::sync_call eosr_trace("EOS_Presence_AddNotifyJoinGameAccepted", Options);
    locked_presence presence = checked_presence(Handle);
    const EOS_NotificationId result =
        (presence != 0)
            ? presence->add_notify_join_game_accepted(ClientData, NotificationFn)
            : EOS_INVALID_NOTIFICATIONID;
    return eosr::traced_notification(eosr_trace, result);
}

EOS_DECLARE_FUNC(void) EOS_Presence_RemoveNotifyJoinGameAccepted(EOS_HPresence Handle, EOS_NotificationId InId) {
    eosr::sync_call eosr_trace("EOS_Presence_RemoveNotifyJoinGameAccepted");
    locked_presence presence = checked_presence(Handle);
    if (presence != 0) {
        presence->remove_notify_join_game_accepted(InId);
    }
}

EOS_DECLARE_FUNC(void) EOS_Presence_Info_Release(EOS_Presence_Info* PresenceInfo) {
    eosr::sync_call eosr_trace("EOS_Presence_Info_Release");
    eosr::release_presence_info(PresenceInfo);
}

// --- PresenceModification ---

EOS_DECLARE_FUNC(EOS_EResult) EOS_PresenceModification_SetStatus(EOS_HPresenceModification Handle, const EOS_PresenceModification_SetStatusOptions* Options) {
    eosr::sync_call eosr_trace("EOS_PresenceModification_SetStatus", Options);
    locked_presence presence = live_presence();
    const EOS_EResult result =
        (presence != 0) ? presence->modification_set_status(Handle, Options)
                        : EOS_EResult::EOS_InvalidParameters;
    return eosr::traced_result(eosr_trace, result);
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_PresenceModification_SetRawRichText(EOS_HPresenceModification Handle, const EOS_PresenceModification_SetRawRichTextOptions* Options) {
    eosr::sync_call eosr_trace("EOS_PresenceModification_SetRawRichText", Options);
    locked_presence presence = live_presence();
    const EOS_EResult result =
        (presence != 0) ? presence->modification_set_raw_rich_text(Handle, Options)
                        : EOS_EResult::EOS_InvalidParameters;
    return eosr::traced_result(eosr_trace, result);
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_PresenceModification_SetData(EOS_HPresenceModification Handle, const EOS_PresenceModification_SetDataOptions* Options) {
    eosr::sync_call eosr_trace("EOS_PresenceModification_SetData", Options);
    locked_presence presence = live_presence();
    const EOS_EResult result =
        (presence != 0) ? presence->modification_set_data(Handle, Options)
                        : EOS_EResult::EOS_InvalidParameters;
    return eosr::traced_result(eosr_trace, result);
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_PresenceModification_DeleteData(EOS_HPresenceModification Handle, const EOS_PresenceModification_DeleteDataOptions* Options) {
    eosr::sync_call eosr_trace("EOS_PresenceModification_DeleteData", Options);
    locked_presence presence = live_presence();
    const EOS_EResult result =
        (presence != 0) ? presence->modification_delete_data(Handle, Options)
                        : EOS_EResult::EOS_InvalidParameters;
    return eosr::traced_result(eosr_trace, result);
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_PresenceModification_SetJoinInfo(EOS_HPresenceModification Handle, const EOS_PresenceModification_SetJoinInfoOptions* Options) {
    eosr::sync_call eosr_trace("EOS_PresenceModification_SetJoinInfo", Options);
    locked_presence presence = live_presence();
    const EOS_EResult result =
        (presence != 0) ? presence->modification_set_join_info(Handle, Options)
                        : EOS_EResult::EOS_InvalidParameters;
    return eosr::traced_result(eosr_trace, result);
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_PresenceModification_SetTemplateId(EOS_HPresenceModification Handle, const EOS_PresenceModification_SetTemplateIdOptions* Options) {
    eosr::sync_call eosr_trace("EOS_PresenceModification_SetTemplateId", Options);
    locked_presence presence = live_presence();
    const EOS_EResult result =
        (presence != 0) ? presence->modification_set_template_id(Handle, Options)
                        : EOS_EResult::EOS_InvalidParameters;
    return eosr::traced_result(eosr_trace, result);
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_PresenceModification_SetTemplateData(EOS_HPresenceModification Handle, const EOS_PresenceModification_SetTemplateDataOptions* Options) {
    eosr::sync_call eosr_trace("EOS_PresenceModification_SetTemplateData", Options);
    locked_presence presence = live_presence();
    const EOS_EResult result =
        (presence != 0) ? presence->modification_set_template_data(Handle, Options)
                        : EOS_EResult::EOS_InvalidParameters;
    return eosr::traced_result(eosr_trace, result);
}

EOS_DECLARE_FUNC(void) EOS_PresenceModification_Release(EOS_HPresenceModification PresenceModificationHandle) {
    eosr::sync_call eosr_trace("EOS_PresenceModification_Release");
    locked_presence presence = live_presence();
    if (presence != 0) {
        presence->modification_release(PresenceModificationHandle);
    }
}
