#include "interfaces/connect.h"

#include "core/runtime.h"
#include "core/tracer.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>

#include "common/ids.h"
#include "common/log.h"
#include "common/types.h"
#include "core/callback_manager.h"
#include "core/frame_result.h"
#include "core/id_token.h"
#include "core/settings.h"
#include "interfaces/callback_info.h"
#include "net/messages.h"
#include "net/message_router.h"
#include "net/wire.h"

namespace eosr {

namespace {

// Distinct payload tags for the Connect callback-info types, unique within this interface.
const callback_type_id cb_login = 1;
const callback_type_id cb_logout = 2;
const callback_type_id cb_query_mappings = 3;
const callback_type_id cb_login_status_changed = 4;
const callback_type_id cb_auth_expiration = 5;
const callback_type_id cb_result_only = 6;
const callback_type_id cb_create_user = 7;
const callback_type_id cb_verify_id_token = 8;
const callback_type_id cb_query_external_mappings = 9;

struct external_account_info_holder {
    EOS_Connect_ExternalAccountInfo info;
    std::string display_name;
    std::string account_id;
};

std::mutex g_external_account_mutex;
std::map<void*, std::unique_ptr<external_account_info_holder> > g_external_account_infos;

EOS_Connect_ExternalAccountInfo* build_external_account_info(
    EOS_ProductUserId product_user_id, const std::string& display_name,
    const std::string& account_id) {
    std::unique_ptr<external_account_info_holder> holder(new external_account_info_holder());
    holder->display_name = display_name;
    holder->account_id = account_id;
    holder->info.ApiVersion = EOS_CONNECT_EXTERNALACCOUNTINFO_API_LATEST;
    holder->info.ProductUserId = product_user_id;
    holder->info.DisplayName = holder->display_name.c_str();
    holder->info.AccountId = holder->account_id.c_str();
    holder->info.AccountIdType = EOS_EExternalAccountType::EOS_EAT_EPIC;
    holder->info.LastLoginTime = EOS_CONNECT_TIME_UNDEFINED;
    EOS_Connect_ExternalAccountInfo* info = &holder->info;
    {
        std::lock_guard<std::mutex> lock(g_external_account_mutex);
        g_external_account_infos[info] = std::move(holder);
    }
    return info;
}

struct id_token_holder {
    EOS_Connect_IdToken token;
    std::string json_web_token;
};

std::mutex g_id_token_mutex;
std::map<void*, std::unique_ptr<id_token_holder> > g_id_tokens;

i64 unix_seconds() {
    return static_cast<i64>(
        std::chrono::system_clock::to_time_t(std::chrono::system_clock::now()));
}

// The token is not checked, but an unsupported version, a missing token or an unknown type is refused.
bool login_options_are_valid(const EOS_Connect_LoginOptions* options) {
    if (options == 0 || options->Credentials == 0) {
        return false;
    }
    if (!version_ok(options->ApiVersion, EOS_CONNECT_LOGIN_API_LATEST)) {
        return false;
    }
    const EOS_Connect_Credentials* credentials = options->Credentials;
    if (!version_ok(credentials->ApiVersion, EOS_CONNECT_CREDENTIALS_API_LATEST)) {
        return false;
    }
    if (credentials->Token == 0 || credentials->Token[0] == '\0') {
        return false;
    }
    const i32 type = static_cast<i32>(credentials->Type);
    const i32 lowest = static_cast<i32>(EOS_EExternalCredentialType::EOS_ECT_EPIC);
    const i32 highest = static_cast<i32>(EOS_EExternalCredentialType::EOS_ECT_VIVEPORT_USER_TOKEN);
    if (type < lowest || type > highest) {
        return false;
    }
    return true;
}

const message_type handled_messages[] = {
    message_type::connect_request,
    message_type::connect_response,
    // The mesh tells us when a peer joins or leaves; that is what the roster is built from.
    message_type::peer_connected,
    message_type::peer_disconnected
};

} // namespace

void release_connect_external_account_info(EOS_Connect_ExternalAccountInfo* info) {
    if (info == 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_external_account_mutex);
    g_external_account_infos.erase(info);
}

void release_connect_id_token(EOS_Connect_IdToken* token) {
    std::lock_guard<std::mutex> lock(g_id_token_mutex);
    g_id_tokens.erase(token);
}

sdk_connect::sdk_connect(sdk_settings& settings, callback_manager& callbacks, message_router& network)
    : settings_(settings),
      callbacks_(callbacks),
      network_(network),
      device_id_exists_(false),
      logged_in_by_device_id_(false),
      registered_(false) {
}

sdk_connect::~sdk_connect() {
    emu_deinit();
}

void sdk_connect::emu_init() {
    if (registered_) {
        return;
    }
    callbacks_.register_frame(this);
    callbacks_.register_callbacks(this);
    for (message_type type : handled_messages) {
        network_.register_listener(type, this);
    }
    registered_ = true;
}

void sdk_connect::emu_deinit() {
    if (!registered_) {
        return;
    }
    for (message_type type : handled_messages) {
        network_.unregister_listener(type, this);
    }
    callbacks_.unregister_callbacks(this);
    callbacks_.unregister_frame(this);
    local_users_.clear();
    peers_.clear();
    names_.clear();
    pending_status_changes_.clear();
    device_id_exists_ = false;
    registered_ = false;
}

EOS_ProductUserId sdk_connect::local_user() const {
    return local_users_.empty() ? 0 : local_users_[0];
}

bool sdk_connect::deliver_login_result(EOS_EResult result_code, EOS_ProductUserId user,
                                       void* client_data, EOS_Connect_OnLoginCallback delegate) {
    std::unique_ptr<frame_result> result(new frame_result());
    EOS_Connect_LoginCallbackInfo* info = static_cast<EOS_Connect_LoginCallbackInfo*>(
        result->create_callback(cb_login, sizeof(EOS_Connect_LoginCallbackInfo),
                                reinterpret_cast<completion_delegate>(delegate)));
    info->ResultCode = result_code;
    info->ClientData = client_data;
    info->LocalUserId = user;
    info->ContinuanceToken = 0;
    result->set_done(true);

    // The local user the login resolved to, as an opaque label -- the raw id never reaches the trace.
    tracer& trace = global_tracer();
    if (trace.enabled() && user != 0) {
        std::vector<trace_field> payload;
        payload.push_back(make_field(
            field_id::puid,
            tv_label(trace.label(label_kind::puid, settings_.product_user_id()))));
        result->set_trace_payload(payload);
    }
    return callbacks_.add_callback(this, std::move(result));
}

void sdk_connect::login(const EOS_Connect_LoginOptions* options, void* client_data,
                        EOS_Connect_OnLoginCallback delegate) {
    if (delegate == 0) {
        return;
    }
    if (!login_options_are_valid(options)) {
        deliver_login_result(EOS_EResult::EOS_InvalidParameters, 0, client_data, delegate);
        return;
    }

    // Every credential type gives the one id derived from the profile key and the game's identifiers.
    EOS_ProductUserId self =
        id_registry::instance().get_product_user_id(settings_.product_user_id());
    // A completion dropped by callback backpressure must not leave a login the game was never told about.
    if (deliver_login_result(EOS_EResult::EOS_Success, self, client_data, delegate)) {
        record_login(self, options->Credentials->Type ==
                               EOS_EExternalCredentialType::EOS_ECT_DEVICEID_ACCESS_TOKEN);
    }
}

void sdk_connect::record_login(EOS_ProductUserId self, bool by_device_id) {
    logged_in_by_device_id_ = by_device_id;
    if (is_logged_in()) {
        return;
    }
    local_users_.push_back(self);
    status_transition change;
    change.user = self;
    change.previous = EOS_ELoginStatus::EOS_LS_NotLoggedIn;
    change.current = EOS_ELoginStatus::EOS_LS_LoggedIn;
    pending_status_changes_.push_back(change);
    log_info("connect: logged in " + settings_.product_user_id());
}

void sdk_connect::create_device_id(const EOS_Connect_CreateDeviceIdOptions* options,
                                   void* client_data,
                                   EOS_Connect_OnCreateDeviceIdCallback delegate) {
    EOS_EResult code = EOS_EResult::EOS_Success;
    if (options == 0) {
        code = EOS_EResult::EOS_InvalidParameters;
    } else if (!version_ok(options->ApiVersion, EOS_CONNECT_CREATEDEVICEID_API_LATEST)) {
        code = EOS_EResult::EOS_IncompatibleVersion;
    } else if (options->DeviceModel == 0) {
        code = EOS_EResult::EOS_InvalidParameters;
    } else if (device_id_exists_) {
        code = EOS_EResult::EOS_DuplicateNotAllowed;
    }
    if (queue_result(code, client_data, reinterpret_cast<completion_delegate>(delegate),
                     sizeof(EOS_Connect_CreateDeviceIdCallbackInfo)) &&
        code == EOS_EResult::EOS_Success) {
        device_id_exists_ = true;
    }
}

void sdk_connect::delete_device_id(const EOS_Connect_DeleteDeviceIdOptions* options,
                                   void* client_data,
                                   EOS_Connect_OnDeleteDeviceIdCallback delegate) {
    EOS_EResult code = EOS_EResult::EOS_Success;
    if (options == 0) {
        code = EOS_EResult::EOS_InvalidParameters;
    } else if (!version_ok(options->ApiVersion, EOS_CONNECT_DELETEDEVICEID_API_LATEST)) {
        code = EOS_EResult::EOS_IncompatibleVersion;
    }
    if (queue_result(code, client_data, reinterpret_cast<completion_delegate>(delegate),
                     sizeof(EOS_Connect_DeleteDeviceIdCallbackInfo)) &&
        code == EOS_EResult::EOS_Success) {
        device_id_exists_ = false;
    }
}

void sdk_connect::create_user(const EOS_Connect_CreateUserOptions* options, void* client_data,
                              EOS_Connect_OnCreateUserCallback delegate) {
    if (delegate == 0) {
        return;
    }
    EOS_EResult code = EOS_EResult::EOS_Success;
    if (options == 0) {
        code = EOS_EResult::EOS_InvalidParameters;
    } else if (!version_ok(options->ApiVersion, EOS_CONNECT_CREATEUSER_API_LATEST)) {
        code = EOS_EResult::EOS_IncompatibleVersion;
    } else if (options->ContinuanceToken == 0) {
        code = EOS_EResult::EOS_InvalidParameters;
    }
    // The continuance token is not looked at, like the credential of a login.
    EOS_ProductUserId self =
        code == EOS_EResult::EOS_Success
            ? id_registry::instance().get_product_user_id(settings_.product_user_id())
            : 0;

    std::unique_ptr<frame_result> result(new frame_result());
    EOS_Connect_CreateUserCallbackInfo* info = static_cast<EOS_Connect_CreateUserCallbackInfo*>(
        result->create_callback(cb_create_user, sizeof(EOS_Connect_CreateUserCallbackInfo),
                                reinterpret_cast<completion_delegate>(delegate)));
    info->ResultCode = code;
    info->ClientData = client_data;
    info->LocalUserId = self;
    result->set_done(true);
    if (callbacks_.add_callback(this, std::move(result)) && self != 0) {
        record_login(self, false);
    }
}

void sdk_connect::logout(const EOS_Connect_LogoutOptions* options, void* client_data,
                         EOS_Connect_OnLogoutCallback delegate) {
    if (delegate == 0) {
        return;
    }
    EOS_ProductUserId user = (options != 0) ? options->LocalUserId : 0;
    const bool was_logged_in = is_logged_in();
    const bool matches_self = was_logged_in && user == local_user();

    std::unique_ptr<frame_result> result(new frame_result());
    EOS_Connect_LogoutCallbackInfo* info = static_cast<EOS_Connect_LogoutCallbackInfo*>(
        result->create_callback(cb_logout, sizeof(EOS_Connect_LogoutCallbackInfo),
                                reinterpret_cast<completion_delegate>(delegate)));
    info->ResultCode = matches_self ? EOS_EResult::EOS_Success : EOS_EResult::EOS_InvalidUser;
    info->ClientData = client_data;
    info->LocalUserId = user;
    result->set_done(true);
    if (!callbacks_.add_callback(this, std::move(result))) {
        return;
    }

    if (matches_self) {
        local_users_.clear();
        status_transition change;
        change.user = user;
        change.previous = EOS_ELoginStatus::EOS_LS_LoggedIn;
        change.current = EOS_ELoginStatus::EOS_LS_NotLoggedIn;
        pending_status_changes_.push_back(change);
        log_info("connect: logged out");
    }
}

i32 sdk_connect::logged_in_users_count() const {
    return static_cast<i32>(local_users_.size());
}

EOS_ProductUserId sdk_connect::logged_in_user_by_index(i32 index) const {
    if (index < 0 || index >= static_cast<i32>(local_users_.size())) {
        return 0;
    }
    return local_users_[static_cast<std::size_t>(index)];
}

EOS_ELoginStatus sdk_connect::login_status(EOS_ProductUserId local_user_id) const {
    if (is_logged_in() && local_user_id == local_user()) {
        return EOS_ELoginStatus::EOS_LS_LoggedIn;
    }
    return EOS_ELoginStatus::EOS_LS_NotLoggedIn;
}

void sdk_connect::query_product_user_id_mappings(
    const EOS_Connect_QueryProductUserIdMappingsOptions* options, void* client_data,
    EOS_Connect_OnQueryProductUserIdMappingsCallback delegate) {
    if (delegate == 0) {
        return;
    }
    const bool local_handle_valid =
        options != 0 &&
        id_registry::instance().owns_product_user_id(options->LocalUserId) &&
        options->LocalUserId->valid;
    EOS_ProductUserId local = local_handle_valid ? options->LocalUserId : 0;
    EOS_EResult code = EOS_EResult::EOS_InvalidParameters;
    std::vector<EOS_ProductUserId> targets;

    if (options != 0 &&
        !version_ok(options->ApiVersion, EOS_CONNECT_QUERYPRODUCTUSERIDMAPPINGS_API_LATEST)) {
        code = EOS_EResult::EOS_IncompatibleVersion;
    } else if (options != 0 && local_handle_valid && local_user() != options->LocalUserId) {
        code = EOS_EResult::EOS_InvalidUser;
    } else if (options != 0 && local_handle_valid && options->ProductUserIds != 0 &&
               options->ProductUserIdCount != 0) {
        targets.assign(options->ProductUserIds,
                       options->ProductUserIds + options->ProductUserIdCount);
        code = mapping_result(targets);
    }

    std::unique_ptr<frame_result> result(new frame_result());
    EOS_Connect_QueryProductUserIdMappingsCallbackInfo* info =
        static_cast<EOS_Connect_QueryProductUserIdMappingsCallbackInfo*>(
            result->create_callback(cb_query_mappings,
                                    sizeof(EOS_Connect_QueryProductUserIdMappingsCallbackInfo),
                                    reinterpret_cast<completion_delegate>(delegate)));
    info->ResultCode = code;
    info->ClientData = client_data;
    info->LocalUserId = local;
    if (code == EOS_EResult::EOS_Success) {
        pending_mapping_queries_[result.get()].swap(targets);
    } else {
        result->set_done(true);
    }
    callbacks_.add_callback(this, std::move(result));
}

void sdk_connect::query_external_account_mappings(
    const EOS_Connect_QueryExternalAccountMappingsOptions* options, void* client_data,
    EOS_Connect_OnQueryExternalAccountMappingsCallback delegate) {
    if (delegate == 0) {
        return;
    }
    const bool local_handle_valid =
        options != 0 &&
        id_registry::instance().owns_product_user_id(options->LocalUserId) &&
        options->LocalUserId->valid;
    EOS_EResult code = EOS_EResult::EOS_InvalidParameters;
    std::vector<EOS_ProductUserId> targets;

    if (options != 0 &&
        !version_ok(options->ApiVersion, EOS_CONNECT_QUERYEXTERNALACCOUNTMAPPINGS_API_LATEST)) {
        code = EOS_EResult::EOS_IncompatibleVersion;
    } else if (local_handle_valid && local_user() != options->LocalUserId) {
        code = EOS_EResult::EOS_InvalidUser;
    } else if (local_handle_valid && options->ExternalAccountIds != 0 &&
               options->ExternalAccountIdCount != 0 &&
               options->ExternalAccountIdCount <=
                   EOS_CONNECT_QUERYEXTERNALACCOUNTMAPPINGS_MAX_ACCOUNT_IDS) {
        const char** const first = options->ExternalAccountIds;
        const char** const end = first + options->ExternalAccountIdCount;
        if (std::find(first, end, static_cast<const char*>(0)) == end) {
            code = EOS_EResult::EOS_Success;
            for (const char** id = first; id != end; ++id) {
                targets.push_back(player_of_account(*id));
            }
            if (options->AccountIdType != EOS_EExternalAccountType::EOS_EAT_EPIC ||
                std::find(targets.begin(), targets.end(), static_cast<EOS_ProductUserId>(0)) !=
                    targets.end()) {
                code = EOS_EResult::EOS_NotFound;
            }
        }
    }

    std::unique_ptr<frame_result> result(new frame_result());
    EOS_Connect_QueryExternalAccountMappingsCallbackInfo* info =
        static_cast<EOS_Connect_QueryExternalAccountMappingsCallbackInfo*>(
            result->create_callback(cb_query_external_mappings,
                                    sizeof(EOS_Connect_QueryExternalAccountMappingsCallbackInfo),
                                    reinterpret_cast<completion_delegate>(delegate)));
    info->ResultCode = code;
    info->ClientData = client_data;
    info->LocalUserId = local_handle_valid ? options->LocalUserId : 0;
    if (code == EOS_EResult::EOS_Success) {
        pending_mapping_queries_[result.get()].swap(targets);
    } else {
        result->set_done(true);
    }
    callbacks_.add_callback(this, std::move(result));
}

EOS_EResult sdk_connect::mapping_result(const std::vector<EOS_ProductUserId>& targets) const {
    for (std::size_t i = 0; i < targets.size(); ++i) {
        if (!id_registry::instance().owns_product_user_id(targets[i]) || !targets[i]->valid) {
            return EOS_EResult::EOS_InvalidParameters;
        }
        std::string display_name;
        std::string account_id;
        if (!external_account_for(targets[i], display_name, account_id)) {
            return EOS_EResult::EOS_NotFound;
        }
    }
    return EOS_EResult::EOS_Success;
}

EOS_EResult sdk_connect::get_product_user_id_mapping(
    const EOS_Connect_GetProductUserIdMappingOptions* options, char* out_buffer,
    i32* in_out_buffer_length) const {
    if (options == 0 ||
        !version_ok(options->ApiVersion, EOS_CONNECT_GETPRODUCTUSERIDMAPPING_API_LATEST) ||
        options->LocalUserId == 0 || options->LocalUserId != local_user() ||
        options->TargetProductUserId == 0 || out_buffer == 0 || in_out_buffer_length == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    std::string display_name;
    std::string account_id;
    if (options->AccountIdType != EOS_EExternalAccountType::EOS_EAT_EPIC ||
        !external_account_for(options->TargetProductUserId, display_name, account_id)) {
        return EOS_EResult::EOS_NotFound;
    }
    const i32 needed = static_cast<i32>(account_id.size()) + 1;
    if (*in_out_buffer_length < needed) {
        *in_out_buffer_length = needed;
        return EOS_EResult::EOS_LimitExceeded;
    }
    std::memcpy(out_buffer, account_id.c_str(), static_cast<std::size_t>(needed));
    *in_out_buffer_length = needed;
    return EOS_EResult::EOS_Success;
}

bool sdk_connect::external_account_for(EOS_ProductUserId target, std::string& display_name,
                                       std::string& account_id) const {
    display_name.clear();
    account_id.clear();
    if (!id_registry::instance().owns_product_user_id(target) || !target->valid) {
        return false;
    }
    if (is_logged_in() && target == local_user()) {
        display_name = settings_.username();
        account_id = target->id_str;
        return true;
    }
    const std::map<std::string, std::string>::const_iterator peer = peers_.find(target->id_str);
    if (peer == peers_.end()) {
        return false;
    }
    display_name = peer->second;
    account_id = target->id_str;
    return true;
}

EOS_EResult sdk_connect::copy_external_account(
    EOS_ProductUserId target, EOS_Connect_ExternalAccountInfo** out) const {
    if (out == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    *out = 0;
    std::string display_name;
    std::string account_id;
    if (!external_account_for(target, display_name, account_id)) {
        return EOS_EResult::EOS_NotFound;
    }
    *out = build_external_account_info(target, display_name, account_id);
    return EOS_EResult::EOS_Success;
}

EOS_ProductUserId sdk_connect::external_account_mapping(
    const EOS_Connect_GetExternalAccountMappingsOptions* options) const {
    if (options == 0 ||
        !version_ok(options->ApiVersion, EOS_CONNECT_GETEXTERNALACCOUNTMAPPING_API_LATEST) ||
        options->LocalUserId == 0 || options->LocalUserId != local_user() ||
        options->AccountIdType != EOS_EExternalAccountType::EOS_EAT_EPIC ||
        options->TargetExternalUserId == 0) {
        return 0;
    }
    return player_of_account(options->TargetExternalUserId);
}

EOS_ProductUserId sdk_connect::player_of_account(const std::string& account_id) const {
    if (is_logged_in() && local_user()->id_str == account_id) {
        return local_user();
    }
    return is_known_peer(account_id) ?
        id_registry::instance().get_product_user_id(account_id) : 0;
}

u32 sdk_connect::product_user_external_account_count(
    const EOS_Connect_GetProductUserExternalAccountCountOptions* options) const {
    if (options == 0 ||
        !version_ok(options->ApiVersion,
                    EOS_CONNECT_GETPRODUCTUSEREXTERNALACCOUNTCOUNT_API_LATEST)) {
        return 0;
    }
    std::string display_name;
    std::string account_id;
    return external_account_for(options->TargetUserId, display_name, account_id) ? 1 : 0;
}

EOS_EResult sdk_connect::copy_product_user_external_account_by_index(
    const EOS_Connect_CopyProductUserExternalAccountByIndexOptions* options,
    EOS_Connect_ExternalAccountInfo** out) const {
    if (out == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    *out = 0;
    if (options == 0 ||
        !version_ok(options->ApiVersion,
                    EOS_CONNECT_COPYPRODUCTUSEREXTERNALACCOUNTBYINDEX_API_LATEST)) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (options->ExternalAccountInfoIndex != 0) {
        return EOS_EResult::EOS_NotFound;
    }
    return copy_external_account(options->TargetUserId, out);
}

EOS_EResult sdk_connect::copy_product_user_external_account_by_type(
    const EOS_Connect_CopyProductUserExternalAccountByAccountTypeOptions* options,
    EOS_Connect_ExternalAccountInfo** out) const {
    if (out == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    *out = 0;
    if (options == 0 ||
        !version_ok(options->ApiVersion,
                    EOS_CONNECT_COPYPRODUCTUSEREXTERNALACCOUNTBYACCOUNTTYPE_API_LATEST)) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (options->AccountIdType != EOS_EExternalAccountType::EOS_EAT_EPIC) {
        return EOS_EResult::EOS_NotFound;
    }
    return copy_external_account(options->TargetUserId, out);
}

EOS_EResult sdk_connect::copy_product_user_external_account_by_id(
    const EOS_Connect_CopyProductUserExternalAccountByAccountIdOptions* options,
    EOS_Connect_ExternalAccountInfo** out) const {
    if (out == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    *out = 0;
    if (options == 0 ||
        !version_ok(options->ApiVersion,
                    EOS_CONNECT_COPYPRODUCTUSEREXTERNALACCOUNTBYACCOUNTID_API_LATEST) ||
        options->AccountId == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    std::string display_name;
    std::string account_id;
    if (!external_account_for(options->TargetUserId, display_name, account_id) ||
        account_id != options->AccountId) {
        return EOS_EResult::EOS_NotFound;
    }
    return copy_external_account(options->TargetUserId, out);
}

EOS_EResult sdk_connect::copy_product_user_info(
    const EOS_Connect_CopyProductUserInfoOptions* options,
    EOS_Connect_ExternalAccountInfo** out) const {
    if (out == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    *out = 0;
    if (options == 0 ||
        !version_ok(options->ApiVersion, EOS_CONNECT_COPYPRODUCTUSERINFO_API_LATEST)) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    return copy_external_account(options->TargetUserId, out);
}

EOS_EResult sdk_connect::copy_id_token(const EOS_Connect_CopyIdTokenOptions* options,
                                       EOS_Connect_IdToken** out) const {
    if (out == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    *out = 0;
    if (options == 0 || !version_ok(options->ApiVersion, EOS_CONNECT_COPYIDTOKEN_API_LATEST)) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (!is_logged_in() || options->LocalUserId != local_user()) {
        return EOS_EResult::EOS_NotFound;
    }

    id_token_claims claims;
    claims.client_id = settings_.client_id();
    claims.product_id = settings_.product_id();
    claims.sandbox_id = settings_.sandbox_id();
    claims.deployment_id = settings_.deployment_id();
    claims.has_account = !logged_in_by_device_id_;
    claims.issued_at = unix_seconds();
    std::unique_ptr<id_token_holder> holder(new id_token_holder());
    holder->json_web_token = make_id_token(settings_.profile(), claims);
    if (holder->json_web_token.empty()) {
        return EOS_EResult::EOS_UnexpectedError;
    }
    holder->token.ApiVersion = EOS_CONNECT_IDTOKEN_API_LATEST;
    holder->token.ProductUserId = local_user();
    holder->token.JsonWebToken = holder->json_web_token.c_str();
    *out = &holder->token;
    std::lock_guard<std::mutex> lock(g_id_token_mutex);
    g_id_tokens[*out] = std::move(holder);
    return EOS_EResult::EOS_Success;
}

EOS_EResult sdk_connect::check_token(const EOS_Connect_VerifyIdTokenOptions* options,
                                     id_token_claims& claims) const {
    if (options == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (!version_ok(options->ApiVersion, EOS_CONNECT_VERIFYIDTOKEN_API_LATEST)) {
        return EOS_EResult::EOS_IncompatibleVersion;
    }
    const EOS_Connect_IdToken* token = options->IdToken;
    if (token == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (!version_ok(token->ApiVersion, EOS_CONNECT_IDTOKEN_API_LATEST)) {
        return EOS_EResult::EOS_IncompatibleVersion;
    }
    if (token->JsonWebToken == 0 ||
        !id_registry::instance().owns_product_user_id(token->ProductUserId)) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    claims.product_id = settings_.product_id();
    claims.sandbox_id = settings_.sandbox_id();
    claims.deployment_id = settings_.deployment_id();
    switch (check_id_token(token->JsonWebToken, token->ProductUserId->id_str, unix_seconds(),
                           claims)) {
        case id_token_state::valid:
            return EOS_EResult::EOS_Success;
        case id_token_state::expired:
            return EOS_EResult::EOS_Connect_AuthExpired;
        case id_token_state::invalid:
            break;
    }
    return EOS_EResult::EOS_Connect_InvalidToken;
}

void sdk_connect::verify_id_token(const EOS_Connect_VerifyIdTokenOptions* options,
                                  void* client_data,
                                  EOS_Connect_OnVerifyIdTokenCallback delegate) {
    if (delegate == 0) {
        return;
    }
    std::unique_ptr<frame_result> result(new frame_result());
    EOS_Connect_VerifyIdTokenCallbackInfo* info =
        static_cast<EOS_Connect_VerifyIdTokenCallbackInfo*>(
            result->create_callback(cb_verify_id_token,
                                    sizeof(EOS_Connect_VerifyIdTokenCallbackInfo),
                                    reinterpret_cast<completion_delegate>(delegate)));
    id_token_claims claims;
    info->ResultCode = check_token(options, claims);
    info->ClientData = client_data;
    if (info->ResultCode == EOS_EResult::EOS_Success) {
        info->ProductUserId = options->IdToken->ProductUserId;
        info->bIsAccountInfoPresent = claims.has_account ? EOS_TRUE : EOS_FALSE;
        info->AccountIdType = EOS_EExternalAccountType::EOS_EAT_EPIC;
        info->AccountId = claims.has_account ? info->ProductUserId->id_str.c_str() : "";
        // The emulator cannot vouch for a platform or a console.
        info->Platform = "";
        info->DeviceType = "";
        info->ClientId = duplicate(claims.client_id);
        info->ProductId = settings_.product_id().c_str();
        info->SandboxId = settings_.sandbox_id().c_str();
        info->DeploymentId = settings_.deployment_id().c_str();
    }
    result->set_done(true);
    callbacks_.add_callback(this, std::move(result));
}

std::size_t sdk_connect::known_peer_count() const {
    return peers_.size();
}

bool sdk_connect::is_known_peer(const std::string& product_user_id) const {
    return peers_.find(product_user_id) != peers_.end();
}

std::string sdk_connect::peer_display_name(const std::string& product_user_id) const {
    std::map<std::string, std::string>::const_iterator it = names_.find(product_user_id);
    return (it != names_.end()) ? it->second : std::string();
}

EOS_NotificationId sdk_connect::add_notify_login_status_changed(
    void* client_data, EOS_Connect_OnLoginStatusChangedCallback delegate) {
    if (delegate == 0) {
        return 0;
    }
    std::unique_ptr<frame_result> result(new frame_result());
    EOS_Connect_LoginStatusChangedCallbackInfo* info =
        static_cast<EOS_Connect_LoginStatusChangedCallbackInfo*>(
            result->create_callback(cb_login_status_changed,
                                    sizeof(EOS_Connect_LoginStatusChangedCallbackInfo),
                                    reinterpret_cast<completion_delegate>(delegate)));
    info->ClientData = client_data;
    info->LocalUserId = 0;
    info->PreviousStatus = EOS_ELoginStatus::EOS_LS_NotLoggedIn;
    info->CurrentStatus = EOS_ELoginStatus::EOS_LS_NotLoggedIn;
    return callbacks_.add_notification(this, std::move(result), "ConnectLoginStatusChanged");
}

void sdk_connect::remove_notify_login_status_changed(EOS_NotificationId id) {
    callbacks_.remove_notification(this, id);
}

EOS_NotificationId sdk_connect::add_notify_auth_expiration(
    void* client_data, EOS_Connect_OnAuthExpirationCallback delegate) {
    if (delegate == 0) {
        return 0;
    }
    std::unique_ptr<frame_result> result(new frame_result());
    EOS_Connect_AuthExpirationCallbackInfo* info =
        static_cast<EOS_Connect_AuthExpirationCallbackInfo*>(
            result->create_callback(cb_auth_expiration,
                                    sizeof(EOS_Connect_AuthExpirationCallbackInfo),
                                    reinterpret_cast<completion_delegate>(delegate)));
    info->ClientData = client_data;
    info->LocalUserId = 0;
    return callbacks_.add_notification(this, std::move(result), "ConnectAuthExpiration");
}

void sdk_connect::remove_notify_auth_expiration(EOS_NotificationId id) {
    callbacks_.remove_notification(this, id);
}

void sdk_connect::queue_stub_result(void* client_data, completion_delegate delegate,
                                    std::size_t info_size) {
    queue_result(EOS_EResult::EOS_NotImplemented, client_data, delegate, info_size);
}

bool sdk_connect::queue_result(EOS_EResult code, void* client_data, completion_delegate delegate,
                               std::size_t info_size) {
    if (delegate == 0) {
        return false;
    }
    std::unique_ptr<frame_result> result(new frame_result());
    void* payload = result->create_callback(cb_result_only, info_size, delegate);
    common_completion_prefix* prefix = static_cast<common_completion_prefix*>(payload);
    prefix->result_code = code;
    prefix->client_data = client_data;
    result->set_done(true);
    return callbacks_.add_callback(this, std::move(result));
}

bool sdk_connect::cb_run_frame() {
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
            EOS_Connect_LoginStatusChangedCallbackInfo* info =
                note->get_callback<EOS_Connect_LoginStatusChangedCallbackInfo>();
            info->LocalUserId = changes[i].user;
            info->PreviousStatus = changes[i].previous;
            info->CurrentStatus = changes[i].current;
            callbacks_.queue_notification(this, ids[n], std::move(note));
        }
    }
    return false;
}

bool sdk_connect::run_callbacks(frame_result& result) {
    const std::map<const frame_result*, std::vector<EOS_ProductUserId> >::const_iterator query =
        pending_mapping_queries_.find(&result);
    if (query == pending_mapping_queries_.end()) {
        return false;
    }
    // A peer may have left, or the user logged out, since the call; success promises readable copies.
    if (result.type_id() == cb_query_external_mappings) {
        refresh_result(*result.get_callback<EOS_Connect_QueryExternalAccountMappingsCallbackInfo>(),
                       query->second);
    } else {
        refresh_result(*result.get_callback<EOS_Connect_QueryProductUserIdMappingsCallbackInfo>(),
                       query->second);
    }
    return true;
}

template<class Info>
void sdk_connect::refresh_result(Info& info, const std::vector<EOS_ProductUserId>& targets) const {
    info.ResultCode = info.LocalUserId == local_user() ? mapping_result(targets)
                                                       : EOS_EResult::EOS_InvalidUser;
}

void sdk_connect::free_callback(frame_result& result) {
    pending_mapping_queries_.erase(&result);
    if (result.type_id() == cb_verify_id_token) {
        EOS_Connect_VerifyIdTokenCallbackInfo* info =
            result.get_callback<EOS_Connect_VerifyIdTokenCallbackInfo>();
        delete[] info->ClientId;
        info->ClientId = 0;
    }
}

bool sdk_connect::on_network_message(const net_envelope& message) {
    // Our own messages come back through the loopback.
    if (message.source_id == settings_.product_user_id()) {
        return true;
    }

    // A new peer is told who we are, and its answer tells who it is.
    if (message.type_tag == static_cast<u16>(message_type::peer_connected)) {
        if (is_logged_in()) {
            announce_to(message.source_id);
        }
        return true;
    }
    if (message.type_tag == static_cast<u16>(message_type::peer_disconnected)) {
        peers_.erase(message.source_id);
        return true;
    }

    // The request and the response both carry the peer's infos.
    const bool is_connect =
        message.type_tag == static_cast<u16>(message_type::connect_request) ||
        message.type_tag == static_cast<u16>(message_type::connect_response);
    if (!is_connect) {
        return false;
    }

    connect_infos infos;
    byte_reader reader(message.payload.data(), message.payload.size());
    if (!deserialize(reader, infos) || !reader.at_end()) {
        return true;
    }
    // Only the proven id counts, or a peer could write another player's name into the roster.
    const bool speaks_for_itself =
        infos.product_user_id.empty() || infos.product_user_id == message.source_id;
    if (speaks_for_itself) {
        peers_[message.source_id] = infos.display_name;
        names_[message.source_id] = infos.display_name;
    }
    // A peer asking who we are gets an answer; a peer answering us does not need another.
    if (message.type_tag == static_cast<u16>(message_type::connect_request) && is_logged_in()) {
        announce_to(message.source_id);
    }
    return true;
}

// Tell one peer who we are, so its roster can name us.
void sdk_connect::announce_to(const std::string& peer_id) {
    connect_infos self;
    self.product_user_id = settings_.product_user_id();
    self.display_name = settings_.username();
    byte_writer writer;
    serialize(writer, self);

    net_envelope envelope;
    envelope.type_tag = static_cast<u16>(message_type::connect_response);
    envelope.source_id = settings_.product_user_id();
    envelope.dest_id = peer_id;
    envelope.game_id = settings_.product_id();
    envelope.payload = writer.data();
    network_.send(envelope);
}

std::size_t connect_external_account_info_count_for_testing() {
    std::lock_guard<std::mutex> lock(g_external_account_mutex);
    return g_external_account_infos.size();
}

std::size_t connect_id_token_count_for_testing() {
    std::lock_guard<std::mutex> lock(g_id_token_mutex);
    return g_id_tokens.size();
}

} // namespace eosr
