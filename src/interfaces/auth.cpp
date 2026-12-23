#include "interfaces/auth.h"

#include <cstring>
#include <memory>
#include <mutex>
#include <set>
#include <string>

#include "common/crypto.h"
#include "common/ids.h"
#include "common/log.h"
#include "common/types.h"
#include "core/callback_manager.h"
#include "core/frame_result.h"
#include "core/settings.h"
#include "interfaces/callback_info.h"

namespace eosr {

namespace {

const callback_type_id cb_login = 1;
const callback_type_id cb_logout = 2;
const callback_type_id cb_login_status_changed = 3;
const callback_type_id cb_stub = 4;

// Token lifetime and expiry we report; the emulator's tokens do not actually expire.
const double token_lifetime_seconds = 3600.0;
const char* token_expiry_placeholder = "2099-12-31T23:59:59.000Z";

// No secret: shared by every instance, so each peer can verify the tokens of the others.
const char* self_signing_key = "eos-reimagined-shared-signing-key";

// HS256 under the shared key; signed by us and not by Epic's servers.
std::string make_signed_jwt(const std::string& subject) {
    const std::string header = "{\"alg\":\"HS256\",\"typ\":\"JWT\"}";
    const std::string payload = "{\"iss\":\"eosr\",\"sub\":\"" + subject + "\"}";
    const std::string signing_input = base64url_encode(header) + "." + base64url_encode(payload);
    const std::vector<u8> signature =
        hmac_sha256(reinterpret_cast<const u8*>(self_signing_key), std::strlen(self_signing_key),
                    reinterpret_cast<const u8*>(signing_input.data()), signing_input.size());
    return signing_input + "." + base64url_encode(signature.data(), signature.size());
}

// The token points into these strings, so both are freed together.
struct auth_token_holder {
    EOS_Auth_Token token;
    std::string app;
    std::string client_id;
    std::string access_token;
    std::string expires_at;
    std::string refresh_token;
    std::string refresh_expires_at;
};

struct id_token_holder {
    EOS_Auth_IdToken token;
    std::string json_web_token;
};

// Never freed, so no later token gets the address of a released one and a stale release does no harm.
std::mutex g_token_mutex;

std::vector<std::unique_ptr<auth_token_holder> >& auth_token_store() {
    static std::vector<std::unique_ptr<auth_token_holder> >* store =
        new std::vector<std::unique_ptr<auth_token_holder> >();
    return *store;
}
std::vector<std::unique_ptr<id_token_holder> >& id_token_store() {
    static std::vector<std::unique_ptr<id_token_holder> >* store =
        new std::vector<std::unique_ptr<id_token_holder> >();
    return *store;
}
std::set<EOS_Auth_Token*>& live_auth_tokens() {
    static std::set<EOS_Auth_Token*>* live = new std::set<EOS_Auth_Token*>();
    return *live;
}
std::set<EOS_Auth_IdToken*>& live_id_tokens() {
    static std::set<EOS_Auth_IdToken*>* live = new std::set<EOS_Auth_IdToken*>();
    return *live;
}

// The values are not checked, but missing or forbidden fields are refused, as is Device Code.
bool credentials_are_valid(const EOS_Auth_Credentials& credentials) {
    const bool has_id = credentials.Id != 0;
    const bool has_token = credentials.Token != 0;
    switch (credentials.Type) {
        case EOS_ELoginCredentialType::EOS_LCT_Password:
            return has_id && has_token; // account email + password
        case EOS_ELoginCredentialType::EOS_LCT_ExchangeCode:
            return has_token && !has_id; // exchange-code token only
        case EOS_ELoginCredentialType::EOS_LCT_PersistentAuth:
            return true; // the refresh token is SDK-managed, so no field is required
        case EOS_ELoginCredentialType::EOS_LCT_Developer:
            return has_id && has_token; // dev-tool host + credential name
        case EOS_ELoginCredentialType::EOS_LCT_RefreshToken:
            return has_token; // the refresh token
        case EOS_ELoginCredentialType::EOS_LCT_AccountPortal:
            return !has_id && !has_token; // credentials are unused
        case EOS_ELoginCredentialType::EOS_LCT_ExternalAuth:
            return has_token; // the external auth token
        case EOS_ELoginCredentialType::EOS_LCT_DeviceCode:
        default:
            return false; // unsupported or unknown credential type
    }
}

bool login_options_are_valid(const EOS_Auth_LoginOptions* options) {
    if (options == 0 || options->Credentials == 0) {
        return false;
    }
    if (!version_ok(options->ApiVersion, EOS_AUTH_LOGIN_API_LATEST)) {
        return false;
    }
    const EOS_Auth_Credentials* credentials = options->Credentials;
    if (!version_ok(credentials->ApiVersion, EOS_AUTH_CREDENTIALS_API_LATEST)) {
        return false;
    }
    return credentials_are_valid(*credentials);
}

} // namespace

sdk_auth::sdk_auth(sdk_settings& settings, callback_manager& callbacks)
    : settings_(settings), callbacks_(callbacks), registered_(false) {
}

sdk_auth::~sdk_auth() {
    emu_deinit();
}

void sdk_auth::emu_init() {
    if (registered_) {
        return;
    }
    callbacks_.register_frame(this);
    callbacks_.register_callbacks(this);
    registered_ = true;
}

void sdk_auth::emu_deinit() {
    if (!registered_) {
        return;
    }
    callbacks_.unregister_callbacks(this);
    callbacks_.unregister_frame(this);
    accounts_.clear();
    known_accounts_.clear();
    pending_status_changes_.clear();
    registered_ = false;
}

EOS_EpicAccountId sdk_auth::local_account() const {
    return accounts_.empty() ? 0 : accounts_[0];
}

void sdk_auth::login(const EOS_Auth_LoginOptions* options, void* client_data,
                     EOS_Auth_OnLoginCallback delegate) {
    if (delegate == 0) {
        return;
    }

    std::unique_ptr<frame_result> result(new frame_result());
    EOS_Auth_LoginCallbackInfo* info = static_cast<EOS_Auth_LoginCallbackInfo*>(
        result->create_callback(cb_login, sizeof(EOS_Auth_LoginCallbackInfo),
                                reinterpret_cast<completion_delegate>(delegate)));
    info->ClientData = client_data;

    if (!login_options_are_valid(options)) {
        info->ResultCode = EOS_EResult::EOS_InvalidParameters;
        info->LocalUserId = 0;
        info->SelectedAccountId = 0;
        result->set_done(true);
        callbacks_.add_callback(this, std::move(result));
        return;
    }

    // One user at a time; a second login is refused.
    if (is_logged_in()) {
        info->ResultCode = EOS_EResult::EOS_LimitExceeded;
        info->LocalUserId = local_account();
        info->SelectedAccountId = local_account();
        result->set_done(true);
        callbacks_.add_callback(this, std::move(result));
        return;
    }

    // Every supported credential type gives the one account that the profile key derives.
    EOS_EpicAccountId self =
        id_registry::instance().get_epic_account_id(settings_.epic_account_id());

    info->ResultCode = EOS_EResult::EOS_Success;
    info->LocalUserId = self;
    info->SelectedAccountId = self;
    result->set_done(true);
    if (!callbacks_.add_callback(this, std::move(result))) {
        return;
    }

    // Only once the completion is accepted: the game must hear of every login.
    accounts_.push_back(self);
    known_accounts_.insert(self);
    status_transition change;
    change.user = self;
    change.previous = EOS_ELoginStatus::EOS_LS_NotLoggedIn;
    change.current = EOS_ELoginStatus::EOS_LS_LoggedIn;
    pending_status_changes_.push_back(change);
    log_info("auth: logged in " + settings_.epic_account_id());
}

void sdk_auth::logout(const EOS_Auth_LogoutOptions* options, void* client_data,
                      EOS_Auth_OnLogoutCallback delegate) {
    if (delegate == 0) {
        return;
    }
    const bool valid_options =
        options != 0 && version_ok(options->ApiVersion, EOS_AUTH_LOGOUT_API_LATEST);
    EOS_EpicAccountId user = (options != 0) ? options->LocalUserId : 0;
    const bool matches_self = valid_options && is_logged_in() && user == local_account();

    std::unique_ptr<frame_result> result(new frame_result());
    EOS_Auth_LogoutCallbackInfo* info = static_cast<EOS_Auth_LogoutCallbackInfo*>(
        result->create_callback(cb_logout, sizeof(EOS_Auth_LogoutCallbackInfo),
                                reinterpret_cast<completion_delegate>(delegate)));
    if (!valid_options) {
        info->ResultCode = EOS_EResult::EOS_InvalidParameters;
    } else {
        info->ResultCode = matches_self ? EOS_EResult::EOS_Success : EOS_EResult::EOS_InvalidUser;
    }
    info->ClientData = client_data;
    info->LocalUserId = user;
    result->set_done(true);
    if (!callbacks_.add_callback(this, std::move(result))) {
        return;
    }

    if (matches_self) {
        accounts_.clear();
        status_transition change;
        change.user = user;
        change.previous = EOS_ELoginStatus::EOS_LS_LoggedIn;
        change.current = EOS_ELoginStatus::EOS_LS_NotLoggedIn;
        pending_status_changes_.push_back(change);
        log_info("auth: logged out");
    }
}

i32 sdk_auth::logged_in_accounts_count() const {
    return static_cast<i32>(accounts_.size());
}

EOS_EpicAccountId sdk_auth::logged_in_account_by_index(i32 index) const {
    if (index < 0 || index >= static_cast<i32>(accounts_.size())) {
        return 0;
    }
    return accounts_[static_cast<std::size_t>(index)];
}

EOS_ELoginStatus sdk_auth::login_status(EOS_EpicAccountId local_user_id) const {
    if (is_logged_in() && local_user_id == local_account()) {
        return EOS_ELoginStatus::EOS_LS_LoggedIn;
    }
    return EOS_ELoginStatus::EOS_LS_NotLoggedIn;
}

EOS_EResult sdk_auth::selected_account_id(EOS_EpicAccountId local_user_id,
                                          EOS_EpicAccountId* out) const {
    if (out == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    // Never seen is InvalidUser; seen but logged out is InvalidAuth.
    if (known_accounts_.find(local_user_id) == known_accounts_.end()) {
        *out = 0;
        return EOS_EResult::EOS_InvalidUser;
    }
    if (!is_logged_in() || local_user_id != local_account()) {
        *out = 0;
        return EOS_EResult::EOS_InvalidAuth;
    }
    // The emulator never merges accounts, so the selected account is the local account.
    *out = local_account();
    return EOS_EResult::EOS_Success;
}

EOS_EResult sdk_auth::copy_user_auth_token(EOS_EpicAccountId local_user_id,
                                           EOS_Auth_Token** out) const {
    if (out == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    *out = 0;
    if (!is_logged_in() || local_user_id != local_account()) {
        return EOS_EResult::EOS_NotFound;
    }

    std::unique_ptr<auth_token_holder> holder(new auth_token_holder());
    holder->app = settings_.product_id();
    holder->client_id = settings_.client_id();
    holder->access_token = make_signed_jwt(settings_.epic_account_id());
    holder->expires_at = token_expiry_placeholder;
    holder->refresh_token = make_signed_jwt(settings_.epic_account_id() + ".refresh");
    holder->refresh_expires_at = token_expiry_placeholder;

    EOS_Auth_Token& token = holder->token;
    token.ApiVersion = EOS_AUTH_TOKEN_API_LATEST;
    token.App = holder->app.c_str();
    token.ClientId = holder->client_id.c_str();
    token.AccountId = local_account();
    token.AccessToken = holder->access_token.c_str();
    token.ExpiresIn = token_lifetime_seconds;
    token.ExpiresAt = holder->expires_at.c_str();
    token.AuthType = EOS_EAuthTokenType::EOS_ATT_User;
    token.RefreshToken = holder->refresh_token.c_str();
    token.RefreshExpiresIn = token_lifetime_seconds;
    token.RefreshExpiresAt = holder->refresh_expires_at.c_str();

    EOS_Auth_Token* handle = &holder->token;
    {
        std::lock_guard<std::mutex> lock(g_token_mutex);
        auth_token_store().push_back(std::move(holder));
        live_auth_tokens().insert(handle);
    }
    *out = handle;
    return EOS_EResult::EOS_Success;
}

EOS_EResult sdk_auth::copy_id_token(EOS_EpicAccountId account_id, EOS_Auth_IdToken** out) const {
    if (out == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    *out = 0;
    if (!is_logged_in() || account_id != local_account()) {
        return EOS_EResult::EOS_NotFound;
    }

    std::unique_ptr<id_token_holder> holder(new id_token_holder());
    holder->json_web_token = make_signed_jwt(settings_.epic_account_id());
    holder->token.ApiVersion = EOS_AUTH_IDTOKEN_API_LATEST;
    holder->token.AccountId = local_account();
    holder->token.JsonWebToken = holder->json_web_token.c_str();

    EOS_Auth_IdToken* handle = &holder->token;
    {
        std::lock_guard<std::mutex> lock(g_token_mutex);
        id_token_store().push_back(std::move(holder));
        live_id_tokens().insert(handle);
    }
    *out = handle;
    return EOS_EResult::EOS_Success;
}

EOS_NotificationId sdk_auth::add_notify_login_status_changed(
    void* client_data, EOS_Auth_OnLoginStatusChangedCallback delegate) {
    if (delegate == 0) {
        return 0;
    }
    std::unique_ptr<frame_result> result(new frame_result());
    EOS_Auth_LoginStatusChangedCallbackInfo* info =
        static_cast<EOS_Auth_LoginStatusChangedCallbackInfo*>(
            result->create_callback(cb_login_status_changed,
                                    sizeof(EOS_Auth_LoginStatusChangedCallbackInfo),
                                    reinterpret_cast<completion_delegate>(delegate)));
    info->ClientData = client_data;
    info->LocalUserId = 0;
    info->PrevStatus = EOS_ELoginStatus::EOS_LS_NotLoggedIn;
    info->CurrentStatus = EOS_ELoginStatus::EOS_LS_NotLoggedIn;
    return callbacks_.add_notification(this, std::move(result), "AuthLoginStatusChanged");
}

void sdk_auth::remove_notify_login_status_changed(EOS_NotificationId id) {
    callbacks_.remove_notification(this, id);
}

void sdk_auth::queue_stub_result(void* client_data, completion_delegate delegate,
                                 std::size_t info_size) {
    if (delegate == 0) {
        return;
    }
    std::unique_ptr<frame_result> result(new frame_result());
    void* payload = result->create_callback(cb_stub, info_size, delegate);
    common_completion_prefix* prefix = static_cast<common_completion_prefix*>(payload);
    prefix->result_code = EOS_EResult::EOS_NotImplemented;
    prefix->client_data = client_data;
    result->set_done(true);
    callbacks_.add_callback(this, std::move(result));
}

bool sdk_auth::cb_run_frame() {
    if (pending_status_changes_.empty()) {
        return false;
    }
    std::vector<status_transition> changes;
    changes.swap(pending_status_changes_);
    for (std::size_t i = 0; i < changes.size(); i++) {
        // Copies, delivered outside the manager's lock, so a delegate may remove any notification.
        std::vector<EOS_NotificationId> ids =
            callbacks_.notification_ids(this, cb_login_status_changed);
        for (std::size_t n = 0; n < ids.size(); n++) {
            std::unique_ptr<frame_result> note = callbacks_.clone_notification(this, ids[n]);
            if (!note) {
                continue;
            }
            EOS_Auth_LoginStatusChangedCallbackInfo* info =
                note->get_callback<EOS_Auth_LoginStatusChangedCallbackInfo>();
            info->LocalUserId = changes[i].user;
            info->PrevStatus = changes[i].previous;
            info->CurrentStatus = changes[i].current;
            callbacks_.queue_notification(this, ids[n], std::move(note));
        }
    }
    return false;
}

bool sdk_auth::run_callbacks(frame_result&) {
    return false;
}

void sdk_auth::free_callback(frame_result&) {
}

void release_auth_token(EOS_Auth_Token* token) {
    if (token == 0) {
        return;
    }
    // The holder stays in the store, so its address is never used again.
    std::lock_guard<std::mutex> lock(g_token_mutex);
    live_auth_tokens().erase(token);
}

void release_id_token(EOS_Auth_IdToken* token) {
    if (token == 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_token_mutex);
    live_id_tokens().erase(token);
}

} // namespace eosr
