#include "interfaces/connect.h"

#include "core/runtime.h"
#include "core/tracer.h"

#include <cstring>
#include <map>
#include <memory>
#include <mutex>

#include "common/crypto.h"
#include "common/ids.h"
#include "common/log.h"
#include "common/types.h"
#include "core/callback_manager.h"
#include "core/frame_result.h"
#include "core/settings.h"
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
const callback_type_id cb_stub = 6;

const EOS_EExternalAccountType connect_account_type =
    EOS_EExternalAccountType::EOS_EAT_EPIC;

bool version_ok(i32 version, i32 latest) {
    return version > 0 && version <= latest;
}

// Connect credentials are never retained, and display names are not identifiers. Instead every
// known ProductUserId maps to a public, domain-separated 128-bit synthetic account id. A PUID is
// already a public EOS identifier; hashing it here makes the namespaces unmistakably distinct while
// keeping the mapping stable and independently derivable by every peer.
std::string synthetic_external_account_id(const std::string& product_user_id) {
    static const char domain[] = "EOSR.Connect.ExternalAccount.v1:";
    const std::string material = std::string(domain) + product_user_id;
    const std::vector<u8> digest =
        sha256(reinterpret_cast<const u8*>(material.data()), material.size());
    static const char hex[] = "0123456789abcdef";
    std::string id;
    id.reserve(32);
    for (std::size_t i = 0; i < 16; ++i) {
        id.push_back(hex[digest[i] >> 4]);
        id.push_back(hex[digest[i] & 0x0f]);
    }
    return id;
}

// The returned struct owns its two strings through a holder. This storage is independent of any
// platform lifetime because EOS_Connect_ExternalAccountInfo_Release takes no interface handle.
struct external_account_info_holder {
    EOS_Connect_ExternalAccountInfo info;
    std::string display_name;
    std::string account_id;
};

std::mutex g_external_account_info_mutex;
std::map<EOS_Connect_ExternalAccountInfo*, std::unique_ptr<external_account_info_holder> >
    g_external_account_infos;

EOS_Connect_ExternalAccountInfo* build_external_account_info(
    EOS_ProductUserId product_user_id, const std::string& account_id,
    const std::string& display_name) {
    std::unique_ptr<external_account_info_holder> holder(new external_account_info_holder());
    holder->display_name = display_name;
    holder->account_id = account_id;
    holder->info.ApiVersion = EOS_CONNECT_EXTERNALACCOUNTINFO_API_LATEST;
    holder->info.ProductUserId = product_user_id;
    holder->info.DisplayName =
        holder->display_name.empty() ? 0 : holder->display_name.c_str();
    holder->info.AccountId = holder->account_id.c_str();
    holder->info.AccountIdType = connect_account_type;
    holder->info.LastLoginTime = EOS_CONNECT_TIME_UNDEFINED;
    EOS_Connect_ExternalAccountInfo* info = &holder->info;
    {
        std::lock_guard<std::mutex> lock(g_external_account_info_mutex);
        g_external_account_infos[info] = std::move(holder);
    }
    return info;
}

// Every EOS async completion info begins with this common initial sequence, so we can fill the
// two universal fields of any of them through this view.
struct common_completion_prefix {
    EOS_EResult result_code;
    void* client_data;
};

// Validate the login request before we mutate any state. We do not authenticate the token, but
// we do reject malformed input: unsupported option/credential versions, a missing token, or a
// credential type outside the known range.
bool login_options_are_valid(const EOS_Connect_LoginOptions* options) {
    if (options == 0 || options->Credentials == 0) {
        return false;
    }
    if (options->ApiVersion <= 0 || options->ApiVersion > EOS_CONNECT_LOGIN_API_LATEST) {
        return false;
    }
    const EOS_Connect_Credentials* credentials = options->Credentials;
    if (credentials->ApiVersion <= 0 || credentials->ApiVersion > EOS_CONNECT_CREDENTIALS_API_LATEST) {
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

} // namespace

sdk_connect::sdk_connect(sdk_settings& settings, callback_manager& callbacks, message_router& network)
    : settings_(settings), callbacks_(callbacks), network_(network), registered_(false) {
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
    network_.register_listener(message_type::connect_request, this);
    network_.register_listener(message_type::connect_response, this);
    // The mesh tells us when a peer joins or leaves; that is what the roster is built from.
    network_.register_listener(message_type::peer_connected, this);
    network_.register_listener(message_type::peer_disconnected, this);
    registered_ = true;
}

void sdk_connect::emu_deinit() {
    if (!registered_) {
        return;
    }
    network_.unregister_listener(message_type::connect_request, this);
    network_.unregister_listener(message_type::connect_response, this);
    network_.unregister_listener(message_type::peer_connected, this);
    network_.unregister_listener(message_type::peer_disconnected, this);
    callbacks_.unregister_callbacks(this);
    callbacks_.unregister_frame(this);
    local_users_.clear();
    peers_.clear();
    mapped_product_users_.clear();
    pending_mapping_queries_.clear();
    pending_status_changes_.clear();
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

    // The emulator does not authenticate the credential token: any supported type maps to the
    // one stable local ProductUserId derived from the profile key and this game's identifiers.
    EOS_ProductUserId self =
        id_registry::instance().get_product_user_id(settings_.product_user_id());
    const bool was_logged_in = is_logged_in();
    if (!deliver_login_result(EOS_EResult::EOS_Success, self, client_data, delegate)) {
        return;
    }

    if (!was_logged_in) {
        // Retain the completion before changing the observable login state. Callback backpressure
        // drops the whole operation instead of leaving a login the game was never told about.
        local_users_.push_back(self);
        status_transition change;
        change.user = self;
        change.previous = EOS_ELoginStatus::EOS_LS_NotLoggedIn;
        change.current = EOS_ELoginStatus::EOS_LS_LoggedIn;
        pending_status_changes_.push_back(change);
        log_info("connect: logged in " + settings_.product_user_id());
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
        mapped_product_users_.erase(user->id_str);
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
    pending_mapping_query pending;

    if (options != 0 &&
        !version_ok(options->ApiVersion, EOS_CONNECT_QUERYPRODUCTUSERIDMAPPINGS_API_LATEST)) {
        code = EOS_EResult::EOS_IncompatibleVersion;
    } else if (options != 0 && local_handle_valid && local_user() != options->LocalUserId) {
        code = EOS_EResult::EOS_InvalidUser;
    } else if (options != 0 && local_handle_valid && options->ProductUserIds != 0 &&
               options->ProductUserIdCount != 0) {
        code = EOS_EResult::EOS_Success;
        pending.targets.reserve(options->ProductUserIdCount);
        for (u32 i = 0; i < options->ProductUserIdCount; ++i) {
            EOS_ProductUserId target = options->ProductUserIds[i];
            if (!id_registry::instance().owns_product_user_id(target) || !target->valid) {
                code = EOS_EResult::EOS_InvalidParameters;
                break;
            }
            if (!is_resolvable_product_user(target)) {
                code = EOS_EResult::EOS_NotFound;
                break;
            }
            pending.targets.push_back(target->id_str);
        }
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
    if (code != EOS_EResult::EOS_Success) {
        result->set_done(true);
    } else {
        // Do not expose the cache synchronously. run_callbacks installs these mappings on Tick,
        // immediately before the success callback crosses back into the game.
        pending_mapping_queries_[result.get()] = pending;
    }
    frame_result* pending_result = result.get();
    if (!callbacks_.add_callback(this, std::move(result))) {
        // add_callback currently routes rejected results through free_callback as well, but keep
        // admission explicit and transactional here: a dropped completion never leaves target data
        // associated with a pointer the manager does not own.
        pending_mapping_queries_.erase(pending_result);
    }
}

EOS_EResult sdk_connect::get_product_user_id_mapping(
    const EOS_Connect_GetProductUserIdMappingOptions* options, char* out_buffer,
    i32* in_out_buffer_length) const {
    if (out_buffer == 0 || in_out_buffer_length == 0 || options == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (!version_ok(options->ApiVersion, EOS_CONNECT_GETPRODUCTUSERIDMAPPING_API_LATEST)) {
        return EOS_EResult::EOS_IncompatibleVersion;
    }
    if (!id_registry::instance().owns_product_user_id(options->LocalUserId) ||
        !options->LocalUserId->valid ||
        !id_registry::instance().owns_product_user_id(options->TargetProductUserId) ||
        !options->TargetProductUserId->valid) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (local_user() != options->LocalUserId) {
        return EOS_EResult::EOS_InvalidUser;
    }
    if (options->AccountIdType != connect_account_type) {
        return EOS_EResult::EOS_NotFound;
    }
    std::string account_id;
    std::string display_name;
    if (!resolve_cached_external_account(options->TargetProductUserId, account_id,
                                         display_name)) {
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

bool sdk_connect::is_resolvable_product_user(EOS_ProductUserId user) const {
    if (!id_registry::instance().owns_product_user_id(user) || !user->valid) {
        return false;
    }
    if (is_logged_in() && user == local_user()) {
        return true;
    }
    return peers_.find(user->id_str) != peers_.end();
}

bool sdk_connect::resolve_cached_external_account(EOS_ProductUserId user,
                                                  std::string& account_id,
                                                  std::string& display_name) const {
    account_id.clear();
    display_name.clear();
    if (!is_resolvable_product_user(user) ||
        mapped_product_users_.find(user->id_str) == mapped_product_users_.end()) {
        return false;
    }
    account_id = synthetic_external_account_id(user->id_str);
    if (is_logged_in() && user == local_user()) {
        display_name = settings_.username();
    } else {
        std::map<std::string, std::string>::const_iterator peer = peers_.find(user->id_str);
        if (peer == peers_.end()) {
            return false;
        }
        display_name = peer->second;
    }
    return true;
}

EOS_ProductUserId sdk_connect::external_account_mapping(
    const EOS_Connect_GetExternalAccountMappingsOptions* options) const {
    if (options == 0 ||
        !version_ok(options->ApiVersion, EOS_CONNECT_GETEXTERNALACCOUNTMAPPING_API_LATEST) ||
        !id_registry::instance().owns_product_user_id(options->LocalUserId) ||
        local_user() != options->LocalUserId ||
        options->AccountIdType != connect_account_type || options->TargetExternalUserId == 0) {
        return 0;
    }
    for (std::set<std::string>::const_iterator it = mapped_product_users_.begin();
         it != mapped_product_users_.end(); ++it) {
        EOS_ProductUserId user = id_registry::instance().get_product_user_id(*it);
        std::string account_id;
        std::string display_name;
        if (resolve_cached_external_account(user, account_id, display_name) &&
            account_id == options->TargetExternalUserId) {
            return user;
        }
    }
    return 0;
}

u32 sdk_connect::product_user_external_account_count(
    const EOS_Connect_GetProductUserExternalAccountCountOptions* options) const {
    if (options == 0 ||
        !version_ok(options->ApiVersion,
                    EOS_CONNECT_GETPRODUCTUSEREXTERNALACCOUNTCOUNT_API_LATEST)) {
        return 0;
    }
    std::string account_id;
    std::string display_name;
    return resolve_cached_external_account(options->TargetUserId, account_id, display_name) ? 1u
                                                                                             : 0u;
}

EOS_EResult sdk_connect::copy_product_user_external_account_by_index(
    const EOS_Connect_CopyProductUserExternalAccountByIndexOptions* options,
    EOS_Connect_ExternalAccountInfo** out) const {
    if (out == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    *out = 0;
    if (options == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (!version_ok(options->ApiVersion,
                    EOS_CONNECT_COPYPRODUCTUSEREXTERNALACCOUNTBYINDEX_API_LATEST)) {
        return EOS_EResult::EOS_IncompatibleVersion;
    }
    if (!id_registry::instance().owns_product_user_id(options->TargetUserId) ||
        !options->TargetUserId->valid) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    std::string account_id;
    std::string display_name;
    if (options->ExternalAccountInfoIndex != 0 ||
        !resolve_cached_external_account(options->TargetUserId, account_id, display_name)) {
        return EOS_EResult::EOS_NotFound;
    }
    *out = build_external_account_info(options->TargetUserId, account_id, display_name);
    return EOS_EResult::EOS_Success;
}

EOS_EResult sdk_connect::copy_product_user_external_account_by_account_type(
    const EOS_Connect_CopyProductUserExternalAccountByAccountTypeOptions* options,
    EOS_Connect_ExternalAccountInfo** out) const {
    if (out == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    *out = 0;
    if (options == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (!version_ok(options->ApiVersion,
                    EOS_CONNECT_COPYPRODUCTUSEREXTERNALACCOUNTBYACCOUNTTYPE_API_LATEST)) {
        return EOS_EResult::EOS_IncompatibleVersion;
    }
    if (!id_registry::instance().owns_product_user_id(options->TargetUserId) ||
        !options->TargetUserId->valid) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    std::string account_id;
    std::string display_name;
    if (options->AccountIdType != connect_account_type ||
        !resolve_cached_external_account(options->TargetUserId, account_id, display_name)) {
        return EOS_EResult::EOS_NotFound;
    }
    *out = build_external_account_info(options->TargetUserId, account_id, display_name);
    return EOS_EResult::EOS_Success;
}

EOS_EResult sdk_connect::copy_product_user_external_account_by_account_id(
    const EOS_Connect_CopyProductUserExternalAccountByAccountIdOptions* options,
    EOS_Connect_ExternalAccountInfo** out) const {
    if (out == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    *out = 0;
    if (options == 0 || options->AccountId == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (!version_ok(options->ApiVersion,
                    EOS_CONNECT_COPYPRODUCTUSEREXTERNALACCOUNTBYACCOUNTID_API_LATEST)) {
        return EOS_EResult::EOS_IncompatibleVersion;
    }
    if (!id_registry::instance().owns_product_user_id(options->TargetUserId) ||
        !options->TargetUserId->valid) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    std::string account_id;
    std::string display_name;
    if (!resolve_cached_external_account(options->TargetUserId, account_id, display_name) ||
        account_id != options->AccountId) {
        return EOS_EResult::EOS_NotFound;
    }
    *out = build_external_account_info(options->TargetUserId, account_id, display_name);
    return EOS_EResult::EOS_Success;
}

EOS_EResult sdk_connect::copy_product_user_info(
    const EOS_Connect_CopyProductUserInfoOptions* options,
    EOS_Connect_ExternalAccountInfo** out) const {
    if (out == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    *out = 0;
    if (options == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (!version_ok(options->ApiVersion, EOS_CONNECT_COPYPRODUCTUSERINFO_API_LATEST)) {
        return EOS_EResult::EOS_IncompatibleVersion;
    }
    if (!id_registry::instance().owns_product_user_id(options->TargetUserId) ||
        !options->TargetUserId->valid) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    std::string account_id;
    std::string display_name;
    if (!resolve_cached_external_account(options->TargetUserId, account_id, display_name)) {
        return EOS_EResult::EOS_NotFound;
    }
    *out = build_external_account_info(options->TargetUserId, account_id, display_name);
    return EOS_EResult::EOS_Success;
}

std::size_t sdk_connect::known_peer_count() const {
    return peers_.size();
}

std::size_t sdk_connect::pending_mapping_query_count_for_testing() const {
    return pending_mapping_queries_.size();
}

bool sdk_connect::is_known_peer(const std::string& product_user_id) const {
    return peers_.find(product_user_id) != peers_.end();
}

std::string sdk_connect::peer_display_name(const std::string& product_user_id) const {
    std::map<std::string, std::string>::const_iterator it = peers_.find(product_user_id);
    return (it != peers_.end()) ? it->second : std::string();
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

bool sdk_connect::cb_run_frame() {
    if (pending_status_changes_.empty()) {
        return false;
    }
    std::vector<status_transition> changes;
    changes.swap(pending_status_changes_);
    for (std::size_t i = 0; i < changes.size(); i++) {
        // Clone each registration into a one-shot event. The manager leases its owner generation
        // and fires outside its lock, so RemoveNotify is quiescent and re-entrant-safe.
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
    std::map<frame_result*, pending_mapping_query>::iterator pending =
        pending_mapping_queries_.find(&result);
    if (pending == pending_mapping_queries_.end()) {
        return false;
    }

    // A peer can disconnect between the API call and Tick. Never install a mapping that no longer
    // belongs to a local/connection-proven user; settle the deferred operation as NotFound instead.
    for (std::size_t i = 0; i < pending->second.targets.size(); ++i) {
        EOS_ProductUserId target =
            id_registry::instance().get_product_user_id(pending->second.targets[i]);
        if (!is_resolvable_product_user(target)) {
            EOS_Connect_QueryProductUserIdMappingsCallbackInfo* info =
                result.get_callback<EOS_Connect_QueryProductUserIdMappingsCallbackInfo>();
            info->ResultCode = EOS_EResult::EOS_NotFound;
            return true;
        }
    }
    for (std::size_t i = 0; i < pending->second.targets.size(); ++i) {
        mapped_product_users_.insert(pending->second.targets[i]);
    }
    return true;
}

void sdk_connect::free_callback(frame_result& result) {
    pending_mapping_queries_.erase(&result);
}

bool sdk_connect::on_network_message(const net_envelope& message) {
    // The transport loops our own messages back through the self-pipe, so drop anything we
    // originated before it can pollute the peer roster.
    if (message.source_id == settings_.product_user_id()) {
        return true;
    }

    // A peer joining the mesh is the roster's cue to introduce itself: we tell it who we are, and
    // its reply tells us who it is. A peer leaving is dropped from the roster outright.
    if (message.type_tag == static_cast<u16>(message_type::peer_connected)) {
        if (is_logged_in()) {
            announce_to(message.source_id);
        }
        return true;
    }
    if (message.type_tag == static_cast<u16>(message_type::peer_disconnected)) {
        peers_.erase(message.source_id);
        mapped_product_users_.erase(message.source_id);
        return true;
    }

    // Both a peer's request (announcing itself, wanting ours) and its response carry the peer's
    // Connect infos, so we record the peer from either. Replying to a request and advertising
    // ourselves need a real send-to-peer path over the TCP mesh, which lands with the networked
    // discovery milestone; until then the roster is populated by whatever arrives.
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
    // The peer is whoever the connection proved it to be, never whoever its payload says. Keying
    // the roster on the id inside the message would let any peer write another player's entry --
    // and once Friends and UserInfo read this roster, that is that player's *name*, as everyone
    // on the mesh sees it. A message naming someone else is not theirs to send.
    const bool speaks_for_itself =
        infos.product_user_id.empty() || infos.product_user_id == message.source_id;
    if (speaks_for_itself && message.source_id != settings_.product_user_id()) {
        peers_[message.source_id] = infos.display_name;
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

void release_connect_external_account_info(EOS_Connect_ExternalAccountInfo* info) {
    if (info == 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_external_account_info_mutex);
    g_external_account_infos.erase(info);
}

std::size_t connect_external_account_info_count_for_testing() {
    std::lock_guard<std::mutex> lock(g_external_account_info_mutex);
    return g_external_account_infos.size();
}

} // namespace eosr
