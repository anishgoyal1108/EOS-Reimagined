// Flat C ABI trampolines for the Auth interface. Each validates the handle against the live
// platform's Auth object, then calls through. Deferred methods report EOS_NotImplemented (or an
// empty result). The token-release helpers actually free the objects the copy calls hand out.
#include "eos_auth.h"

#include "common/eos_names.h"
#include "core/frame_result.h"
#include "core/platform.h"
#include "core/runtime.h"
#include "core/tracer.h"
#include "flat/shared.h"
#include "interfaces/auth.h"

namespace {

eosr::sdk_auth* resolve_auth(eosr::sdk_platform* platform) {
    return (platform != 0 && platform->is_created()) ? &platform->auth() : 0;
}

typedef eosr::interface_lease<eosr::sdk_auth> locked_auth;

locked_auth checked_auth(EOS_HAuth handle) {
    return locked_auth(handle, eosr::if_auth, resolve_auth);
}

template <class delegate_type>
void stub_async(EOS_HAuth handle, void* client_data, delegate_type delegate, std::size_t info_size) {
    locked_auth auth = checked_auth(handle);
    if (auth != 0) {
        auth->queue_stub_result(client_data, reinterpret_cast<eosr::completion_delegate>(delegate),
                                info_size);
    }
}

} // namespace

// --- Implemented ---

EOS_DECLARE_FUNC(void) EOS_Auth_Login(EOS_HAuth Handle, const EOS_Auth_LoginOptions* Options,
                                      void* ClientData, const EOS_Auth_OnLoginCallback CompletionDelegate) {
    eosr::async_call eosr_trace("EOS_Auth_Login", Options);
    locked_auth auth = checked_auth(Handle);
    if (auth != 0) {
        auth->login(Options, ClientData, CompletionDelegate);
    }
}

EOS_DECLARE_FUNC(void) EOS_Auth_Logout(EOS_HAuth Handle, const EOS_Auth_LogoutOptions* Options,
                                       void* ClientData, const EOS_Auth_OnLogoutCallback CompletionDelegate) {
    eosr::async_call eosr_trace("EOS_Auth_Logout", Options);
    locked_auth auth = checked_auth(Handle);
    if (auth != 0) {
        auth->logout(Options, ClientData, CompletionDelegate);
    }
}

EOS_DECLARE_FUNC(int32_t) EOS_Auth_GetLoggedInAccountsCount(EOS_HAuth Handle) {
    eosr::sync_call eosr_trace("EOS_Auth_GetLoggedInAccountsCount");
    locked_auth auth = checked_auth(Handle);
    return eosr::traced_count(eosr_trace,
                              (auth != 0) ? auth->logged_in_accounts_count() : 0);
}

EOS_DECLARE_FUNC(EOS_EpicAccountId) EOS_Auth_GetLoggedInAccountByIndex(EOS_HAuth Handle, int32_t Index) {
    eosr::sync_call eosr_trace("EOS_Auth_GetLoggedInAccountByIndex");
    locked_auth auth = checked_auth(Handle);
    const EOS_EpicAccountId result =
        (auth != 0) ? auth->logged_in_account_by_index(Index) : 0;
    return eosr::traced_handle(eosr_trace, result, eosr::label_kind::eaid);
}

EOS_DECLARE_FUNC(EOS_ELoginStatus) EOS_Auth_GetLoginStatus(EOS_HAuth Handle, EOS_EpicAccountId LocalUserId) {
    eosr::sync_call eosr_trace("EOS_Auth_GetLoginStatus");
    locked_auth auth = checked_auth(Handle);
    const EOS_ELoginStatus result = (auth != 0)
                                        ? auth->login_status(LocalUserId)
                                        : EOS_ELoginStatus::EOS_LS_NotLoggedIn;
    return eosr::traced_enum(eosr_trace, result, eosr::login_status_name(result));
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_Auth_GetSelectedAccountId(EOS_HAuth Handle, const EOS_EpicAccountId LocalUserId,
                                                           EOS_EpicAccountId* OutSelectedAccountId) {
    eosr::sync_call eosr_trace("EOS_Auth_GetSelectedAccountId");
    locked_auth auth = checked_auth(Handle);
    if (auth == 0) {
        return eosr::traced_result(eosr_trace, EOS_EResult::EOS_InvalidParameters);
    }
    return eosr::traced_result(
        eosr_trace, auth->selected_account_id(LocalUserId, OutSelectedAccountId));
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_Auth_CopyUserAuthToken(EOS_HAuth Handle, const EOS_Auth_CopyUserAuthTokenOptions* Options,
                                                        EOS_EpicAccountId LocalUserId, EOS_Auth_Token** OutUserAuthToken) {
    eosr::sync_call eosr_trace("EOS_Auth_CopyUserAuthToken", Options);
    locked_auth auth = checked_auth(Handle);
    if (auth == 0 || OutUserAuthToken == 0 || Options == 0) {
        return eosr::traced_result(eosr_trace, EOS_EResult::EOS_InvalidParameters);
    }
    if (Options->ApiVersion != EOS_AUTH_COPYUSERAUTHTOKEN_API_LATEST) {
        return eosr::traced_result(eosr_trace, EOS_EResult::EOS_VersionMismatch);
    }
    return eosr::traced_result(
        eosr_trace, auth->copy_user_auth_token(LocalUserId, OutUserAuthToken));
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_Auth_CopyIdToken(EOS_HAuth Handle, const EOS_Auth_CopyIdTokenOptions* Options,
                                                   EOS_Auth_IdToken** OutIdToken) {
    eosr::sync_call eosr_trace("EOS_Auth_CopyIdToken", Options);
    locked_auth auth = checked_auth(Handle);
    if (auth == 0 || OutIdToken == 0 || Options == 0) {
        return eosr::traced_result(eosr_trace, EOS_EResult::EOS_InvalidParameters);
    }
    if (Options->ApiVersion != EOS_AUTH_COPYIDTOKEN_API_LATEST) {
        return eosr::traced_result(eosr_trace, EOS_EResult::EOS_VersionMismatch);
    }
    return eosr::traced_result(eosr_trace, auth->copy_id_token(Options->AccountId, OutIdToken));
}

EOS_DECLARE_FUNC(EOS_NotificationId) EOS_Auth_AddNotifyLoginStatusChanged(
    EOS_HAuth Handle, const EOS_Auth_AddNotifyLoginStatusChangedOptions* Options,
    void* ClientData, const EOS_Auth_OnLoginStatusChangedCallback Notification) {
    eosr::sync_call eosr_trace("EOS_Auth_AddNotifyLoginStatusChanged", Options);
    locked_auth auth = checked_auth(Handle);
    if (auth == 0 || Options == 0 ||
        Options->ApiVersion != EOS_AUTH_ADDNOTIFYLOGINSTATUSCHANGED_API_LATEST) {
        return eosr::traced_notification(eosr_trace, EOS_INVALID_NOTIFICATIONID);
    }
    return eosr::traced_notification(
        eosr_trace, auth->add_notify_login_status_changed(ClientData, Notification));
}

EOS_DECLARE_FUNC(void) EOS_Auth_RemoveNotifyLoginStatusChanged(EOS_HAuth Handle, EOS_NotificationId InId) {
    eosr::sync_call eosr_trace("EOS_Auth_RemoveNotifyLoginStatusChanged");
    locked_auth auth = checked_auth(Handle);
    if (auth != 0) {
        auth->remove_notify_login_status_changed(InId);
    }
}

// --- Token release: free the heap objects the copy calls handed out ---

EOS_DECLARE_FUNC(void) EOS_Auth_Token_Release(EOS_Auth_Token* AuthToken) {
    eosr::sync_call eosr_trace("EOS_Auth_Token_Release");
    eosr::release_auth_token(AuthToken);
}

EOS_DECLARE_FUNC(void) EOS_Auth_IdToken_Release(EOS_Auth_IdToken* IdToken) {
    eosr::sync_call eosr_trace("EOS_Auth_IdToken_Release");
    eosr::release_id_token(IdToken);
}

// --- Deferred: async methods report NotImplemented so a caller never hangs ---

EOS_DECLARE_FUNC(void) EOS_Auth_LinkAccount(EOS_HAuth Handle, const EOS_Auth_LinkAccountOptions* Options,
                                            void* ClientData, const EOS_Auth_OnLinkAccountCallback CompletionDelegate) {
    eosr::async_call eosr_trace("EOS_Auth_LinkAccount", Options);
    stub_async(Handle, ClientData, CompletionDelegate, sizeof(EOS_Auth_LinkAccountCallbackInfo));
}

EOS_DECLARE_FUNC(void) EOS_Auth_DeletePersistentAuth(EOS_HAuth Handle, const EOS_Auth_DeletePersistentAuthOptions* Options,
                                                     void* ClientData, const EOS_Auth_OnDeletePersistentAuthCallback CompletionDelegate) {
    eosr::async_call eosr_trace("EOS_Auth_DeletePersistentAuth", Options);
    stub_async(Handle, ClientData, CompletionDelegate, sizeof(EOS_Auth_DeletePersistentAuthCallbackInfo));
}

EOS_DECLARE_FUNC(void) EOS_Auth_VerifyUserAuth(EOS_HAuth Handle, const EOS_Auth_VerifyUserAuthOptions* Options,
                                               void* ClientData, const EOS_Auth_OnVerifyUserAuthCallback CompletionDelegate) {
    eosr::async_call eosr_trace("EOS_Auth_VerifyUserAuth", Options);
    stub_async(Handle, ClientData, CompletionDelegate, sizeof(EOS_Auth_VerifyUserAuthCallbackInfo));
}

EOS_DECLARE_FUNC(void) EOS_Auth_QueryIdToken(EOS_HAuth Handle, const EOS_Auth_QueryIdTokenOptions* Options,
                                             void* ClientData, const EOS_Auth_OnQueryIdTokenCallback CompletionDelegate) {
    eosr::async_call eosr_trace("EOS_Auth_QueryIdToken", Options);
    stub_async(Handle, ClientData, CompletionDelegate, sizeof(EOS_Auth_QueryIdTokenCallbackInfo));
}

EOS_DECLARE_FUNC(void) EOS_Auth_VerifyIdToken(EOS_HAuth Handle, const EOS_Auth_VerifyIdTokenOptions* Options,
                                              void* ClientData, const EOS_Auth_OnVerifyIdTokenCallback CompletionDelegate) {
    eosr::async_call eosr_trace("EOS_Auth_VerifyIdToken", Options);
    stub_async(Handle, ClientData, CompletionDelegate, sizeof(EOS_Auth_VerifyIdTokenCallbackInfo));
}

// --- Deferred: synchronous merged-account queries report empty ---

EOS_DECLARE_FUNC(uint32_t) EOS_Auth_GetMergedAccountsCount(EOS_HAuth Handle, const EOS_EpicAccountId LocalUserId) {
    eosr::sync_call eosr_trace("EOS_Auth_GetMergedAccountsCount");
    (void)Handle;
    (void)LocalUserId;
    return eosr::traced_count(eosr_trace, static_cast<uint32_t>(0));
}

EOS_DECLARE_FUNC(EOS_EpicAccountId) EOS_Auth_GetMergedAccountByIndex(EOS_HAuth Handle, const EOS_EpicAccountId LocalUserId,
                                                                    const uint32_t Index) {
    eosr::sync_call eosr_trace("EOS_Auth_GetMergedAccountByIndex");
    (void)Handle;
    (void)LocalUserId;
    (void)Index;
    return eosr::traced_handle(eosr_trace, static_cast<EOS_EpicAccountId>(0),
                               eosr::label_kind::eaid);
}
