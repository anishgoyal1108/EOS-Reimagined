#include "doctest.h"

#include <cstring>
#include <string>
#include <vector>

#include "eos_common.h"
#include "eos_connect_types.h"

#include "common/ids.h"
#include "core/callback_manager.h"
#include "core/settings.h"
#include "interfaces/connect.h"
#include "net/messages.h"
#include "net/message_router.h"
#include "net/wire.h"

using namespace eosr;

namespace {

// Captured login/logout/status results, reset per case.
struct login_capture {
    bool fired;
    EOS_EResult result;
    EOS_ProductUserId user;
    void* client_data;
};
login_capture g_login;
login_capture g_logout;

int g_status_count;
EOS_ELoginStatus g_status_prev;
EOS_ELoginStatus g_status_curr;

int g_query_count;
EOS_EResult g_query_result;

void reset_captures() {
    std::memset(&g_login, 0, sizeof(g_login));
    std::memset(&g_logout, 0, sizeof(g_logout));
    g_status_count = 0;
    g_status_prev = EOS_ELoginStatus::EOS_LS_NotLoggedIn;
    g_status_curr = EOS_ELoginStatus::EOS_LS_NotLoggedIn;
    g_query_count = 0;
    g_query_result = EOS_EResult::EOS_UnexpectedError;
}

void EOS_CALL on_login(const EOS_Connect_LoginCallbackInfo* info) {
    g_login.fired = true;
    g_login.result = info->ResultCode;
    g_login.user = info->LocalUserId;
    g_login.client_data = info->ClientData;
}

void EOS_CALL on_logout(const EOS_Connect_LogoutCallbackInfo* info) {
    g_logout.fired = true;
    g_logout.result = info->ResultCode;
    g_logout.user = info->LocalUserId;
    g_logout.client_data = info->ClientData;
}

void EOS_CALL on_status(const EOS_Connect_LoginStatusChangedCallbackInfo* info) {
    g_status_count++;
    g_status_prev = info->PreviousStatus;
    g_status_curr = info->CurrentStatus;
}

void EOS_CALL on_query(const EOS_Connect_QueryProductUserIdMappingsCallbackInfo* info) {
    g_query_count++;
    g_query_result = info->ResultCode;
}

void EOS_CALL on_external_query(const EOS_Connect_QueryExternalAccountMappingsCallbackInfo* info) {
    g_query_count++;
    g_query_result = info->ResultCode;
}

// For the removal-during-firing regression: the first notification removes the second.
sdk_connect* g_remover_connect = 0;
EOS_NotificationId g_remover_target = 0;
int g_remover_fired = 0;
int g_victim_fired = 0;

void EOS_CALL on_status_remover(const EOS_Connect_LoginStatusChangedCallbackInfo*) {
    g_remover_fired++;
    if (g_remover_connect != 0) {
        g_remover_connect->remove_notify_login_status_changed(g_remover_target);
    }
}

void EOS_CALL on_status_victim(const EOS_Connect_LoginStatusChangedCallbackInfo*) {
    g_victim_fired++;
}

EOS_Connect_LoginOptions login_options(EOS_Connect_Credentials& credentials) {
    credentials.ApiVersion = EOS_CONNECT_CREDENTIALS_API_LATEST;
    credentials.Token = "token";
    credentials.Type = EOS_EExternalCredentialType::EOS_ECT_DEVICEID_ACCESS_TOKEN;
    EOS_Connect_LoginOptions options = {};
    options.ApiVersion = EOS_CONNECT_LOGIN_API_LATEST;
    options.Credentials = &credentials;
    return options;
}

net_envelope announcement_of(const std::string& peer) {
    connect_infos infos;
    infos.product_user_id = peer;
    infos.display_name = "Peer";
    byte_writer writer;
    serialize(writer, infos);
    net_envelope message;
    message.type_tag = static_cast<u16>(message_type::connect_response);
    message.source_id = peer;
    message.payload = writer.data();
    return message;
}

int g_device_count;
EOS_EResult g_device_result;
void* g_device_client_data;

template<class Info>
void EOS_CALL on_device_id(const Info* info) {
    g_device_count++;
    g_device_result = info->ResultCode;
    g_device_client_data = info->ClientData;
}

login_capture g_created;

void EOS_CALL on_create_user(const EOS_Connect_CreateUserCallbackInfo* info) {
    g_created.fired = true;
    g_created.result = info->ResultCode;
    g_created.user = info->LocalUserId;
    g_created.client_data = info->ClientData;
}

// A fixture bundling the engine pieces sdk_connect depends on.
struct connect_fixture {
    sdk_settings settings;
    callback_manager callbacks;
    message_router network;
    sdk_connect connect;

    connect_fixture() : connect(settings, callbacks, network) {
        connect.emu_init();
        reset_captures();
    }
    ~connect_fixture() { connect.emu_deinit(); }

    EOS_EResult create_device_id(const EOS_Connect_CreateDeviceIdOptions* options) {
        g_device_count = 0;
        connect.create_device_id(options, this, on_device_id);
        return device_answer();
    }

    EOS_EResult delete_device_id(const EOS_Connect_DeleteDeviceIdOptions* options) {
        g_device_count = 0;
        connect.delete_device_id(options, this, on_device_id);
        return device_answer();
    }

    EOS_EResult device_answer() {
        CHECK(g_device_count == 0);
        callbacks.tick();
        CHECK(g_device_count == 1);
        CHECK((g_device_client_data == this));
        return g_device_result;
    }

    login_capture create_user(const EOS_Connect_CreateUserOptions* options) {
        std::memset(&g_created, 0, sizeof(g_created));
        connect.create_user(options, this, on_create_user);
        CHECK_FALSE(g_created.fired);
        callbacks.tick();
        CHECK(g_created.fired);
        CHECK((g_created.client_data == this));
        return g_created;
    }

    void do_login(void* client_data) {
        EOS_Connect_Credentials credentials;
        EOS_Connect_LoginOptions options = login_options(credentials);
        connect.login(&options, client_data, on_login);
    }
};

} // namespace

TEST_CASE("login completes on the next tick and populates the local user") {
    connect_fixture fx;
    int context = 0;
    fx.do_login(&context);

    // The completion is deferred: nothing fires until a tick.
    CHECK_FALSE(g_login.fired);
    fx.callbacks.tick();

    CHECK(g_login.fired);
    CHECK(g_login.result == EOS_EResult::EOS_Success);
    CHECK((g_login.client_data == &context));
    CHECK((g_login.user != 0));
    CHECK(g_login.user->valid);

    CHECK(fx.connect.logged_in_users_count() == 1);
    CHECK((fx.connect.logged_in_user_by_index(0) == g_login.user));
    CHECK((fx.connect.logged_in_user_by_index(1) == 0));
    CHECK(fx.connect.login_status(g_login.user) == EOS_ELoginStatus::EOS_LS_LoggedIn);
}

TEST_CASE("login derives the stable ProductUserId from settings") {
    connect_fixture fx;
    fx.settings.set_username("InfernusHawk");
    fx.do_login(0);
    fx.callbacks.tick();

    EOS_ProductUserId expected =
        id_registry::instance().get_product_user_id(fx.settings.product_user_id());
    CHECK((g_login.user == expected));
}

TEST_CASE("a device id exists from its creation until it is deleted") {
    connect_fixture fx;
    EOS_Connect_CreateDeviceIdOptions create = {};
    create.ApiVersion = EOS_CONNECT_CREATEDEVICEID_API_LATEST;
    EOS_Connect_DeleteDeviceIdOptions remove = {};
    remove.ApiVersion = EOS_CONNECT_DELETEDEVICEID_API_LATEST;

    CHECK(fx.create_device_id(0) == EOS_EResult::EOS_InvalidParameters);
    CHECK(fx.create_device_id(&create) == EOS_EResult::EOS_InvalidParameters);
    const std::string long_model(200, 'm');
    create.DeviceModel = long_model.c_str();
    create.ApiVersion = EOS_CONNECT_CREATEDEVICEID_API_LATEST + 1;
    CHECK(fx.create_device_id(&create) == EOS_EResult::EOS_IncompatibleVersion);
    create.ApiVersion = EOS_CONNECT_CREATEDEVICEID_API_LATEST;
    CHECK(fx.create_device_id(&create) == EOS_EResult::EOS_Success);
    CHECK(fx.create_device_id(&create) == EOS_EResult::EOS_DuplicateNotAllowed);

    CHECK(fx.delete_device_id(0) == EOS_EResult::EOS_InvalidParameters);
    remove.ApiVersion = 0;
    CHECK(fx.delete_device_id(&remove) == EOS_EResult::EOS_IncompatibleVersion);
    CHECK(fx.create_device_id(&create) == EOS_EResult::EOS_DuplicateNotAllowed);
    remove.ApiVersion = EOS_CONNECT_DELETEDEVICEID_API_LATEST;
    CHECK(fx.delete_device_id(&remove) == EOS_EResult::EOS_Success);
    CHECK(fx.delete_device_id(&remove) == EOS_EResult::EOS_Success);
    CHECK(fx.create_device_id(&create) == EOS_EResult::EOS_Success);
}

TEST_CASE("deleting the device id leaves the player and the session alone") {
    connect_fixture fx;
    const std::string key = fx.settings.profile().export_key();
    fx.do_login(0);
    fx.callbacks.tick();
    EOS_ProductUserId self = g_login.user;

    EOS_Connect_DeleteDeviceIdOptions remove = {};
    remove.ApiVersion = EOS_CONNECT_DELETEDEVICEID_API_LATEST;
    CHECK(fx.delete_device_id(&remove) == EOS_EResult::EOS_Success);
    CHECK(fx.settings.profile().export_key() == key);
    CHECK(fx.connect.login_status(self) == EOS_ELoginStatus::EOS_LS_LoggedIn);
    fx.do_login(0);
    fx.callbacks.tick();
    CHECK((g_login.user == self));
}

TEST_CASE("a device id whose callback was dropped was not created") {
    connect_fixture fx;
    EOS_Connect_CreateDeviceIdOptions create = {};
    create.ApiVersion = EOS_CONNECT_CREATEDEVICEID_API_LATEST;
    create.DeviceModel = "PC Windows";
    fx.callbacks.set_retention_limits(
        0, callback_manager::default_notification_retention_limit());
    fx.connect.create_device_id(&create, 0, on_device_id);
    fx.callbacks.set_retention_limits(
        1, callback_manager::default_notification_retention_limit());
    CHECK(fx.create_device_id(&create) == EOS_EResult::EOS_Success);
}

TEST_CASE("creating a user signs in the local user") {
    connect_fixture fx;
    fx.connect.add_notify_login_status_changed(0, on_status);
    EOS_Connect_CreateUserOptions options = {};
    options.ApiVersion = EOS_CONNECT_CREATEUSER_API_LATEST;

    login_capture got = fx.create_user(0);
    CHECK(got.result == EOS_EResult::EOS_InvalidParameters);
    CHECK((got.user == 0));
    got = fx.create_user(&options);
    CHECK(got.result == EOS_EResult::EOS_InvalidParameters);
    CHECK((got.user == 0));
    int token = 0;
    options.ContinuanceToken = reinterpret_cast<EOS_ContinuanceToken>(&token);
    options.ApiVersion = EOS_CONNECT_CREATEUSER_API_LATEST + 1;
    CHECK(fx.create_user(&options).result == EOS_EResult::EOS_IncompatibleVersion);
    CHECK(fx.connect.logged_in_users_count() == 0);
    CHECK(g_status_count == 0);

    options.ApiVersion = EOS_CONNECT_CREATEUSER_API_LATEST;
    got = fx.create_user(&options);
    CHECK(got.result == EOS_EResult::EOS_Success);
    REQUIRE((got.user != 0));
    CHECK(got.user->id_str == fx.settings.product_user_id());
    CHECK(fx.connect.login_status(got.user) == EOS_ELoginStatus::EOS_LS_LoggedIn);
    CHECK(g_status_count == 1);
    fx.create_user(&options);
    fx.do_login(0);
    fx.callbacks.tick();
    CHECK((g_login.user == got.user));
    CHECK(fx.connect.logged_in_users_count() == 1);
    CHECK(g_status_count == 1);
}

TEST_CASE("a logged-out status is reported for unknown users and before login") {
    connect_fixture fx;
    CHECK(fx.connect.logged_in_users_count() == 0);
    CHECK(fx.connect.login_status(0) == EOS_ELoginStatus::EOS_LS_NotLoggedIn);

    EOS_ProductUserId stranger =
        id_registry::instance().get_product_user_id("0123456789abcdef0123456789abcdef");
    fx.do_login(0);
    fx.callbacks.tick();
    CHECK(fx.connect.login_status(stranger) == EOS_ELoginStatus::EOS_LS_NotLoggedIn);
}

TEST_CASE("logout clears the local user and reports success") {
    connect_fixture fx;
    fx.do_login(0);
    fx.callbacks.tick();
    REQUIRE(fx.connect.logged_in_users_count() == 1);
    EOS_ProductUserId self = fx.connect.logged_in_user_by_index(0);

    EOS_Connect_LogoutOptions options = {};
    options.ApiVersion = EOS_CONNECT_LOGOUT_API_LATEST;
    options.LocalUserId = self;
    fx.connect.logout(&options, 0, on_logout);
    fx.callbacks.tick();

    CHECK(g_logout.fired);
    CHECK(g_logout.result == EOS_EResult::EOS_Success);
    CHECK(fx.connect.logged_in_users_count() == 0);
    CHECK(fx.connect.login_status(self) == EOS_ELoginStatus::EOS_LS_NotLoggedIn);
}

TEST_CASE("logging out a user who is not logged in is rejected") {
    connect_fixture fx;
    EOS_ProductUserId stranger =
        id_registry::instance().get_product_user_id("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
    EOS_Connect_LogoutOptions options = {};
    options.ApiVersion = EOS_CONNECT_LOGOUT_API_LATEST;
    options.LocalUserId = stranger;
    fx.connect.logout(&options, 0, on_logout);
    fx.callbacks.tick();

    CHECK(g_logout.fired);
    CHECK(g_logout.result == EOS_EResult::EOS_InvalidUser);
}

TEST_CASE("the login-status-changed notification fires on login and logout") {
    connect_fixture fx;
    const EOS_NotificationId id = fx.connect.add_notify_login_status_changed(0, on_status);
    CHECK(id != 0);

    fx.do_login(0);
    fx.callbacks.tick();
    CHECK(g_status_count == 1);
    CHECK(g_status_prev == EOS_ELoginStatus::EOS_LS_NotLoggedIn);
    CHECK(g_status_curr == EOS_ELoginStatus::EOS_LS_LoggedIn);

    EOS_Connect_LogoutOptions options = {};
    options.ApiVersion = EOS_CONNECT_LOGOUT_API_LATEST;
    options.LocalUserId = fx.connect.logged_in_user_by_index(0);
    fx.connect.logout(&options, 0, on_logout);
    fx.callbacks.tick();
    CHECK(g_status_count == 2);
    CHECK(g_status_prev == EOS_ELoginStatus::EOS_LS_LoggedIn);
    CHECK(g_status_curr == EOS_ELoginStatus::EOS_LS_NotLoggedIn);
}

TEST_CASE("a removed login-status notification no longer fires") {
    connect_fixture fx;
    const EOS_NotificationId id = fx.connect.add_notify_login_status_changed(0, on_status);
    fx.connect.remove_notify_login_status_changed(id);

    fx.do_login(0);
    fx.callbacks.tick();
    CHECK(g_status_count == 0);
}

TEST_CASE("a notification that removes another while firing does not use freed memory") {
    connect_fixture fx;
    g_remover_connect = &fx.connect;
    g_remover_fired = 0;
    g_victim_fired = 0;

    // The lower id fires first, so the remover runs before the one it removes.
    fx.connect.add_notify_login_status_changed(0, on_status_remover);
    g_remover_target = fx.connect.add_notify_login_status_changed(0, on_status_victim);

    fx.do_login(0);
    fx.callbacks.tick();

    CHECK(g_remover_fired == 1);
    CHECK(g_victim_fired == 0); // removed before its turn, never fired, never a use-after-free
    g_remover_connect = 0;
}

TEST_CASE("query product user id mappings completes with success") {
    connect_fixture fx;
    fx.do_login(0);
    fx.callbacks.tick();

    EOS_ProductUserId self = fx.connect.logged_in_user_by_index(0);
    EOS_Connect_QueryProductUserIdMappingsOptions options = {};
    options.ApiVersion = EOS_CONNECT_QUERYPRODUCTUSERIDMAPPINGS_API_LATEST;
    options.LocalUserId = self;
    options.ProductUserIds = &self;
    options.ProductUserIdCount = 1;
    fx.connect.query_product_user_id_mappings(&options, 0, on_query);
    CHECK(g_query_count == 0); // all Connect queries complete through Tick
    fx.callbacks.tick();

    CHECK(g_query_count == 1);
    CHECK(g_query_result == EOS_EResult::EOS_Success);
}

// Risk of Rain 2 copies index zero right after the query and needs an account there.
TEST_CASE("a successful self mapping query exposes a stable external account") {
    connect_fixture fx;
    fx.settings.set_username("Alice");
    fx.do_login(0);
    fx.callbacks.tick();

    EOS_ProductUserId self = fx.connect.logged_in_user_by_index(0);
    EOS_ProductUserId targets[] = {self};
    EOS_Connect_QueryProductUserIdMappingsOptions query = {};
    query.ApiVersion = EOS_CONNECT_QUERYPRODUCTUSERIDMAPPINGS_API_LATEST;
    query.LocalUserId = self;
    query.ProductUserIds = targets;
    query.ProductUserIdCount = 1;
    fx.connect.query_product_user_id_mappings(&query, 0, on_query);
    fx.callbacks.tick();
    REQUIRE(g_query_result == EOS_EResult::EOS_Success);

    EOS_Connect_GetProductUserExternalAccountCountOptions count = {};
    count.ApiVersion = EOS_CONNECT_GETPRODUCTUSEREXTERNALACCOUNTCOUNT_API_LATEST;
    count.TargetUserId = self;
    REQUIRE(fx.connect.product_user_external_account_count(&count) == 1);

    EOS_Connect_CopyProductUserExternalAccountByIndexOptions copy = {};
    copy.ApiVersion = EOS_CONNECT_COPYPRODUCTUSEREXTERNALACCOUNTBYINDEX_API_LATEST;
    copy.TargetUserId = self;
    copy.ExternalAccountInfoIndex = 0;
    EOS_Connect_ExternalAccountInfo* info = 0;
    REQUIRE(fx.connect.copy_product_user_external_account_by_index(&copy, &info) ==
            EOS_EResult::EOS_Success);
    REQUIRE(info != 0);
    CHECK(info->ProductUserId == self);
    CHECK(info->AccountIdType == EOS_EExternalAccountType::EOS_EAT_EPIC);
    CHECK(std::string(info->AccountId) == self->id_str);
    CHECK(std::string(info->DisplayName) == "Alice");
    release_connect_external_account_info(info);
}

TEST_CASE("mapping query exposes one owned Epic account for each known product user") {
    connect_fixture fx;
    fx.settings.set_username("LocalPlayer");
    fx.do_login(0);
    fx.callbacks.tick();
    EOS_ProductUserId self = fx.connect.logged_in_user_by_index(0);

    connect_infos peer;
    peer.product_user_id = "0123456789abcdef0123456789abcdef";
    peer.display_name = "RemotePlayer";
    byte_writer writer;
    serialize(writer, peer);
    net_envelope envelope;
    envelope.type_tag = static_cast<u16>(message_type::connect_response);
    envelope.source_id = peer.product_user_id;
    envelope.payload = writer.data();
    REQUIRE(fx.connect.on_network_message(envelope));
    EOS_ProductUserId peer_id =
        id_registry::instance().get_product_user_id(peer.product_user_id);

    EOS_ProductUserId targets[] = { self, peer_id };
    EOS_Connect_QueryProductUserIdMappingsOptions query = {};
    query.ApiVersion = EOS_CONNECT_QUERYPRODUCTUSERIDMAPPINGS_API_LATEST;
    query.LocalUserId = self;
    query.ProductUserIds = targets;
    query.ProductUserIdCount = 2;
    fx.connect.query_product_user_id_mappings(&query, 0, on_query);
    CHECK(g_query_count == 0);

    EOS_Connect_GetProductUserExternalAccountCountOptions count = {};
    count.ApiVersion = EOS_CONNECT_GETPRODUCTUSEREXTERNALACCOUNTCOUNT_API_LATEST;
    count.TargetUserId = self;
    CHECK(fx.connect.product_user_external_account_count(&count) == 1);

    EOS_Connect_CopyProductUserExternalAccountByIndexOptions by_index = {};
    by_index.ApiVersion = EOS_CONNECT_COPYPRODUCTUSEREXTERNALACCOUNTBYINDEX_API_LATEST;
    by_index.TargetUserId = self;
    by_index.ExternalAccountInfoIndex = 0;
    EOS_Connect_ExternalAccountInfo* before_tick = 0;
    REQUIRE(fx.connect.copy_product_user_external_account_by_index(&by_index, &before_tick) ==
            EOS_EResult::EOS_Success);
    REQUIRE((before_tick != 0));
    CHECK(std::string(before_tick->AccountId) == self->id_str);
    release_connect_external_account_info(before_tick);

    fx.callbacks.tick();
    CHECK(g_query_count == 1);
    CHECK(g_query_result == EOS_EResult::EOS_Success);
    CHECK(fx.connect.product_user_external_account_count(&count) == 1);

    const std::size_t allocation_baseline =
        connect_external_account_info_count_for_testing();
    EOS_Connect_ExternalAccountInfo* local_info = 0;
    CHECK(fx.connect.copy_product_user_external_account_by_index(&by_index, &local_info) ==
          EOS_EResult::EOS_Success);
    REQUIRE((local_info != 0));
    CHECK(connect_external_account_info_count_for_testing() == allocation_baseline + 1);
    CHECK(local_info->ApiVersion == EOS_CONNECT_EXTERNALACCOUNTINFO_API_LATEST);
    CHECK((local_info->ProductUserId == self));
    REQUIRE((local_info->DisplayName != 0));
    CHECK(std::string(local_info->DisplayName) == "LocalPlayer");
    REQUIRE((local_info->AccountId != 0));
    const std::string local_account = local_info->AccountId;
    CHECK(local_account == self->id_str);
    CHECK(local_info->AccountIdType == EOS_EExternalAccountType::EOS_EAT_EPIC);
    CHECK(local_info->LastLoginTime == EOS_CONNECT_TIME_UNDEFINED);
    release_connect_external_account_info(local_info);
    CHECK(connect_external_account_info_count_for_testing() == allocation_baseline);

    // Risk of Rain 2 asks for the next index until it hears NotFound.
    by_index.ExternalAccountInfoIndex = 1;
    EOS_Connect_ExternalAccountInfo* enumeration_end =
        reinterpret_cast<EOS_Connect_ExternalAccountInfo*>(1);
    CHECK(fx.connect.copy_product_user_external_account_by_index(&by_index, &enumeration_end) ==
          EOS_EResult::EOS_NotFound);
    CHECK((enumeration_end == 0));

    count.TargetUserId = peer_id;
    CHECK(fx.connect.product_user_external_account_count(&count) == 1);
    by_index.TargetUserId = peer_id;
    by_index.ExternalAccountInfoIndex = 0;
    EOS_Connect_ExternalAccountInfo* peer_info = 0;
    CHECK(fx.connect.copy_product_user_external_account_by_index(&by_index, &peer_info) ==
          EOS_EResult::EOS_Success);
    REQUIRE((peer_info != 0));
    REQUIRE((peer_info->AccountId != 0));
    const std::string peer_account = peer_info->AccountId;
    CHECK(peer_account == peer.product_user_id);
    REQUIRE((peer_info->DisplayName != 0));
    CHECK(std::string(peer_info->DisplayName) == peer.display_name);
    release_connect_external_account_info(peer_info);

    EOS_Connect_GetProductUserIdMappingOptions mapping = {};
    mapping.ApiVersion = EOS_CONNECT_GETPRODUCTUSERIDMAPPING_API_LATEST;
    mapping.LocalUserId = self;
    mapping.AccountIdType = EOS_EExternalAccountType::EOS_EAT_EPIC;
    mapping.TargetProductUserId = peer_id;
    char account_buffer[64] = {};
    int32_t account_length = 4;
    CHECK(fx.connect.get_product_user_id_mapping(&mapping, account_buffer, &account_length) ==
          EOS_EResult::EOS_LimitExceeded);
    CHECK(account_length == 33);
    account_length = static_cast<int32_t>(sizeof(account_buffer));
    CHECK(fx.connect.get_product_user_id_mapping(&mapping, account_buffer, &account_length) ==
          EOS_EResult::EOS_Success);
    CHECK(std::string(account_buffer) == peer_account);
    CHECK(account_length == 33);

    EOS_Connect_CopyProductUserExternalAccountByAccountTypeOptions by_type = {};
    by_type.ApiVersion = EOS_CONNECT_COPYPRODUCTUSEREXTERNALACCOUNTBYACCOUNTTYPE_API_LATEST;
    by_type.TargetUserId = peer_id;
    by_type.AccountIdType = EOS_EExternalAccountType::EOS_EAT_EPIC;
    EOS_Connect_ExternalAccountInfo* type_info = 0;
    CHECK(fx.connect.copy_product_user_external_account_by_type(&by_type, &type_info) ==
          EOS_EResult::EOS_Success);
    REQUIRE((type_info != 0));
    CHECK(std::string(type_info->AccountId) == peer_account);
    release_connect_external_account_info(type_info);

    EOS_Connect_CopyProductUserExternalAccountByAccountIdOptions by_id = {};
    by_id.ApiVersion = EOS_CONNECT_COPYPRODUCTUSEREXTERNALACCOUNTBYACCOUNTID_API_LATEST;
    by_id.TargetUserId = peer_id;
    by_id.AccountId = peer_account.c_str();
    EOS_Connect_ExternalAccountInfo* id_info = 0;
    CHECK(fx.connect.copy_product_user_external_account_by_id(&by_id, &id_info) ==
          EOS_EResult::EOS_Success);
    REQUIRE((id_info != 0));
    release_connect_external_account_info(id_info);

    EOS_Connect_CopyProductUserInfoOptions user_info_options = {};
    user_info_options.ApiVersion = EOS_CONNECT_COPYPRODUCTUSERINFO_API_LATEST;
    user_info_options.TargetUserId = peer_id;
    EOS_Connect_ExternalAccountInfo* user_info = 0;
    CHECK(fx.connect.copy_product_user_info(&user_info_options, &user_info) ==
          EOS_EResult::EOS_Success);
    REQUIRE((user_info != 0));
    release_connect_external_account_info(user_info);
    CHECK(connect_external_account_info_count_for_testing() == allocation_baseline);
}

TEST_CASE("mapping copies reject invalid unknown and disconnected product users") {
    connect_fixture fx;
    fx.do_login(0);
    fx.callbacks.tick();
    EOS_ProductUserId self = fx.connect.logged_in_user_by_index(0);

    EOS_ProductUserId unknown =
        id_registry::instance().get_product_user_id("fedcba9876543210fedcba9876543210");
    EOS_Connect_CopyProductUserExternalAccountByIndexOptions by_index = {};
    by_index.ApiVersion = EOS_CONNECT_COPYPRODUCTUSEREXTERNALACCOUNTBYINDEX_API_LATEST;
    by_index.TargetUserId = unknown;
    EOS_Connect_ExternalAccountInfo* out =
        reinterpret_cast<EOS_Connect_ExternalAccountInfo*>(1);
    CHECK(fx.connect.copy_product_user_external_account_by_index(&by_index, &out) ==
          EOS_EResult::EOS_NotFound);
    CHECK((out == 0));

    by_index.ApiVersion = EOS_CONNECT_COPYPRODUCTUSEREXTERNALACCOUNTBYINDEX_API_LATEST + 1;
    out = reinterpret_cast<EOS_Connect_ExternalAccountInfo*>(1);
    CHECK(fx.connect.copy_product_user_external_account_by_index(&by_index, &out) ==
          EOS_EResult::EOS_InvalidParameters);
    CHECK((out == 0));

    by_index.ApiVersion = EOS_CONNECT_COPYPRODUCTUSEREXTERNALACCOUNTBYINDEX_API_LATEST;
    by_index.TargetUserId = reinterpret_cast<EOS_ProductUserId>(0xdeadbeef);
    out = reinterpret_cast<EOS_Connect_ExternalAccountInfo*>(1);
    CHECK(fx.connect.copy_product_user_external_account_by_index(&by_index, &out) ==
          EOS_EResult::EOS_NotFound);
    CHECK((out == 0));
    CHECK(fx.connect.copy_product_user_external_account_by_index(&by_index, 0) ==
          EOS_EResult::EOS_InvalidParameters);

    EOS_Connect_QueryProductUserIdMappingsOptions query = {};
    query.ApiVersion = EOS_CONNECT_QUERYPRODUCTUSERIDMAPPINGS_API_LATEST;
    query.LocalUserId = self;
    query.ProductUserIds = &unknown;
    query.ProductUserIdCount = 1;
    fx.connect.query_product_user_id_mappings(&query, 0, on_query);
    CHECK(g_query_count == 0);
    fx.callbacks.tick();
    CHECK(g_query_count == 1);
    CHECK(g_query_result == EOS_EResult::EOS_NotFound);

    reset_captures();
    query.ApiVersion = EOS_CONNECT_QUERYPRODUCTUSERIDMAPPINGS_API_LATEST + 1;
    fx.connect.query_product_user_id_mappings(&query, 0, on_query);
    CHECK(g_query_count == 0);
    fx.callbacks.tick();
    CHECK(g_query_result == EOS_EResult::EOS_IncompatibleVersion);

    connect_infos peer;
    peer.product_user_id = "0123456789abcdef0123456789abcdef";
    peer.display_name = "DepartingPeer";
    byte_writer writer;
    serialize(writer, peer);
    net_envelope announcement;
    announcement.type_tag = static_cast<u16>(message_type::connect_response);
    announcement.source_id = peer.product_user_id;
    announcement.payload = writer.data();
    REQUIRE(fx.connect.on_network_message(announcement));
    EOS_ProductUserId peer_id =
        id_registry::instance().get_product_user_id(peer.product_user_id);

    reset_captures();
    query.ApiVersion = EOS_CONNECT_QUERYPRODUCTUSERIDMAPPINGS_API_LATEST;
    query.ProductUserIds = &peer_id;
    fx.connect.query_product_user_id_mappings(&query, 0, on_query);
    fx.callbacks.tick();
    REQUIRE(g_query_result == EOS_EResult::EOS_Success);
    EOS_Connect_GetProductUserExternalAccountCountOptions count = {};
    count.ApiVersion = EOS_CONNECT_GETPRODUCTUSEREXTERNALACCOUNTCOUNT_API_LATEST;
    count.TargetUserId = peer_id;
    CHECK(fx.connect.product_user_external_account_count(&count) == 1);

    net_envelope disconnected;
    disconnected.type_tag = static_cast<u16>(message_type::peer_disconnected);
    disconnected.source_id = peer.product_user_id;
    REQUIRE(fx.connect.on_network_message(disconnected));
    CHECK(fx.connect.product_user_external_account_count(&count) == 0);
    by_index.TargetUserId = peer_id;
    out = reinterpret_cast<EOS_Connect_ExternalAccountInfo*>(1);
    CHECK(fx.connect.copy_product_user_external_account_by_index(&by_index, &out) ==
          EOS_EResult::EOS_NotFound);
    CHECK((out == 0));
}

TEST_CASE("a mapping query reports a player who left before its callback") {
    connect_fixture fx;
    fx.do_login(0);
    fx.callbacks.tick();
    EOS_ProductUserId self = fx.connect.logged_in_user_by_index(0);
    const std::string peer = "0123456789abcdef0123456789abcdef";
    REQUIRE(fx.connect.on_network_message(announcement_of(peer)));
    EOS_ProductUserId targets[2] = {self, id_registry::instance().get_product_user_id(peer)};

    EOS_Connect_QueryProductUserIdMappingsOptions query = {};
    query.ApiVersion = EOS_CONNECT_QUERYPRODUCTUSERIDMAPPINGS_API_LATEST;
    query.LocalUserId = self;
    query.ProductUserIds = targets;
    query.ProductUserIdCount = 2;
    fx.connect.query_product_user_id_mappings(&query, 0, on_query);
    net_envelope left;
    left.type_tag = static_cast<u16>(message_type::peer_disconnected);
    left.source_id = peer;
    REQUIRE(fx.connect.on_network_message(left));
    fx.callbacks.tick();
    REQUIRE(g_query_count == 1);
    CHECK(g_query_result == EOS_EResult::EOS_NotFound);

    REQUIRE(fx.connect.on_network_message(announcement_of(peer)));
    fx.connect.query_product_user_id_mappings(&query, 0, on_query);
    fx.callbacks.tick();
    REQUIRE(g_query_count == 2);
    CHECK(g_query_result == EOS_EResult::EOS_Success);
}

TEST_CASE("a mapping query reports a logout before its callback") {
    connect_fixture fx;
    fx.do_login(0);
    fx.callbacks.tick();
    EOS_ProductUserId self = fx.connect.logged_in_user_by_index(0);

    EOS_Connect_QueryProductUserIdMappingsOptions query = {};
    query.ApiVersion = EOS_CONNECT_QUERYPRODUCTUSERIDMAPPINGS_API_LATEST;
    query.LocalUserId = self;
    query.ProductUserIds = &self;
    query.ProductUserIdCount = 1;
    fx.connect.query_product_user_id_mappings(&query, 0, on_query);
    EOS_Connect_LogoutOptions logout = {};
    logout.ApiVersion = EOS_CONNECT_LOGOUT_API_LATEST;
    logout.LocalUserId = self;
    fx.connect.logout(&logout, 0, on_logout);
    fx.callbacks.tick();
    REQUIRE(g_query_count == 1);
    CHECK(g_query_result == EOS_EResult::EOS_InvalidUser);
}

TEST_CASE("mapping query backpressure drops the callback and leaves the mapping readable") {
    connect_fixture fx;
    fx.do_login(0);
    fx.callbacks.tick();
    EOS_ProductUserId self = fx.connect.logged_in_user_by_index(0);

    fx.callbacks.set_retention_limits(
        1, callback_manager::default_notification_retention_limit());
    reset_captures();
    // Occupy the single retained-callback slot without changing login state.
    fx.connect.login(0, 0, on_login);
    REQUIRE(fx.callbacks.retained_callback_count() == 1);

    EOS_Connect_QueryProductUserIdMappingsOptions query = {};
    query.ApiVersion = EOS_CONNECT_QUERYPRODUCTUSERIDMAPPINGS_API_LATEST;
    query.LocalUserId = self;
    query.ProductUserIds = &self;
    query.ProductUserIdCount = 1;
    fx.connect.query_product_user_id_mappings(&query, 0, on_query);
    CHECK(g_query_count == 0);

    EOS_Connect_GetProductUserExternalAccountCountOptions count = {};
    count.ApiVersion = EOS_CONNECT_GETPRODUCTUSEREXTERNALACCOUNTCOUNT_API_LATEST;
    count.TargetUserId = self;
    CHECK(fx.connect.product_user_external_account_count(&count) == 1);
    fx.callbacks.tick();
    CHECK(g_query_count == 0); // the dropped query never fires later
    CHECK(fx.connect.product_user_external_account_count(&count) == 1);
}

TEST_CASE("a peer announcement adds the peer to the roster") {
    connect_fixture fx;
    fx.do_login(0);
    fx.callbacks.tick();
    CHECK(fx.connect.known_peer_count() == 0);

    // Craft an inbound connect_response from a peer and dispatch it directly.
    connect_infos peer;
    peer.product_user_id = "0123456789abcdef0123456789abcdef";
    peer.display_name = "RemotePlayer";
    byte_writer writer;
    serialize(writer, peer);
    net_envelope envelope;
    envelope.type_tag = static_cast<u16>(message_type::connect_response);
    envelope.source_id = peer.product_user_id;
    envelope.payload = writer.data();
    CHECK(fx.connect.on_network_message(envelope));
    CHECK(fx.connect.known_peer_count() == 1);

    // The authenticated ProductUserId is also the account id, never an id from the payload.
    EOS_ProductUserId peer_id = id_registry::instance().get_product_user_id(peer.product_user_id);
    EOS_Connect_GetProductUserIdMappingOptions options = {};
    options.ApiVersion = EOS_CONNECT_GETPRODUCTUSERIDMAPPING_API_LATEST;
    options.LocalUserId = fx.connect.logged_in_user_by_index(0);
    options.AccountIdType = EOS_EExternalAccountType::EOS_EAT_EPIC;
    options.TargetProductUserId = peer_id;

    char buffer[64];
    int32_t length = static_cast<int32_t>(sizeof(buffer));
    REQUIRE(fx.connect.get_product_user_id_mapping(&options, buffer, &length) ==
            EOS_EResult::EOS_Success);
    CHECK(std::string(buffer) == peer.product_user_id);
}

TEST_CASE("a reverse mapping finds a known player without a query") {
    connect_fixture fx;
    fx.do_login(0);
    fx.callbacks.tick();
    const std::string peer_id = "0123456789abcdef0123456789abcdef";
    connect_infos peer;
    peer.product_user_id = peer_id;
    peer.display_name = "RemotePlayer";
    byte_writer writer;
    serialize(writer, peer);
    net_envelope envelope;
    envelope.type_tag = static_cast<u16>(message_type::connect_response);
    envelope.source_id = peer_id;
    envelope.payload = writer.data();
    REQUIRE(fx.connect.on_network_message(envelope));

    EOS_ProductUserId self = fx.connect.logged_in_user_by_index(0);
    EOS_Connect_GetExternalAccountMappingsOptions reverse = {};
    reverse.ApiVersion = EOS_CONNECT_GETEXTERNALACCOUNTMAPPING_API_LATEST;
    reverse.LocalUserId = self;
    reverse.AccountIdType = EOS_EExternalAccountType::EOS_EAT_EPIC;
    reverse.TargetExternalUserId = peer_id.c_str();
    CHECK(fx.connect.external_account_mapping(&reverse) ==
          id_registry::instance().get_product_user_id(peer_id));
    reverse.TargetExternalUserId = self->id_str.c_str();
    CHECK(fx.connect.external_account_mapping(&reverse) == self);
    reverse.TargetExternalUserId = "fedcba9876543210fedcba9876543210";
    CHECK((fx.connect.external_account_mapping(&reverse) == 0));
}

TEST_CASE("an external account query finds the players that the reverse mapping finds") {
    connect_fixture fx;
    fx.do_login(0);
    fx.callbacks.tick();
    EOS_ProductUserId self = fx.connect.logged_in_user_by_index(0);
    const std::string peer = "0123456789abcdef0123456789abcdef";
    REQUIRE(fx.connect.on_network_message(announcement_of(peer)));

    const char* ids[2] = {self->id_str.c_str(), peer.c_str()};
    EOS_Connect_QueryExternalAccountMappingsOptions query = {};
    query.ApiVersion = EOS_CONNECT_QUERYEXTERNALACCOUNTMAPPINGS_API_LATEST;
    query.LocalUserId = self;
    query.AccountIdType = EOS_EExternalAccountType::EOS_EAT_EPIC;
    query.ExternalAccountIds = ids;
    query.ExternalAccountIdCount = 2;
    const auto ask = [&](const EOS_Connect_QueryExternalAccountMappingsOptions* options) {
        reset_captures();
        fx.connect.query_external_account_mappings(options, 0, on_external_query);
        CHECK(g_query_count == 0);
        fx.callbacks.tick();
        CHECK(g_query_count == 1);
        return g_query_result;
    };
    CHECK(ask(&query) == EOS_EResult::EOS_Success);

    query.AccountIdType = EOS_EExternalAccountType::EOS_EAT_STEAM;
    CHECK(ask(&query) == EOS_EResult::EOS_NotFound);
    query.AccountIdType = EOS_EExternalAccountType::EOS_EAT_EPIC;
    ids[1] = "fedcba9876543210fedcba9876543210";
    CHECK(ask(&query) == EOS_EResult::EOS_NotFound);
    ids[1] = 0;
    CHECK(ask(&query) == EOS_EResult::EOS_InvalidParameters);
    ids[1] = peer.c_str();

    query.ExternalAccountIdCount = 0;
    CHECK(ask(&query) == EOS_EResult::EOS_InvalidParameters);
    const std::vector<const char*> many(129, peer.c_str());
    query.ExternalAccountIds = const_cast<const char**>(many.data());
    query.ExternalAccountIdCount = 129;
    CHECK(ask(&query) == EOS_EResult::EOS_InvalidParameters);
    query.ExternalAccountIdCount = 128;
    CHECK(ask(&query) == EOS_EResult::EOS_Success);
    query.ExternalAccountIds = 0;
    CHECK(ask(&query) == EOS_EResult::EOS_InvalidParameters);
    query.ExternalAccountIds = ids;
    query.ExternalAccountIdCount = 2;

    query.ApiVersion = EOS_CONNECT_QUERYEXTERNALACCOUNTMAPPINGS_API_LATEST + 1;
    CHECK(ask(&query) == EOS_EResult::EOS_IncompatibleVersion);
    query.ApiVersion = EOS_CONNECT_QUERYEXTERNALACCOUNTMAPPINGS_API_LATEST;
    query.LocalUserId = id_registry::instance().get_product_user_id(peer);
    CHECK(ask(&query) == EOS_EResult::EOS_InvalidUser);
    query.LocalUserId = 0;
    CHECK(ask(&query) == EOS_EResult::EOS_InvalidParameters);
    CHECK(ask(0) == EOS_EResult::EOS_InvalidParameters);
}

TEST_CASE("an external account query looks again when its callback fires") {
    connect_fixture fx;
    fx.do_login(0);
    fx.callbacks.tick();
    EOS_ProductUserId self = fx.connect.logged_in_user_by_index(0);
    const std::string peer = "0123456789abcdef0123456789abcdef";
    REQUIRE(fx.connect.on_network_message(announcement_of(peer)));

    const char* id = peer.c_str();
    EOS_Connect_QueryExternalAccountMappingsOptions query = {};
    query.ApiVersion = EOS_CONNECT_QUERYEXTERNALACCOUNTMAPPINGS_API_LATEST;
    query.LocalUserId = self;
    query.AccountIdType = EOS_EExternalAccountType::EOS_EAT_EPIC;
    query.ExternalAccountIds = &id;
    query.ExternalAccountIdCount = 1;
    fx.connect.query_external_account_mappings(&query, 0, on_external_query);
    net_envelope left;
    left.type_tag = static_cast<u16>(message_type::peer_disconnected);
    left.source_id = peer;
    REQUIRE(fx.connect.on_network_message(left));
    fx.callbacks.tick();
    REQUIRE(g_query_count == 1);
    CHECK(g_query_result == EOS_EResult::EOS_NotFound);

    REQUIRE(fx.connect.on_network_message(announcement_of(peer)));
    fx.connect.query_external_account_mappings(&query, 0, on_external_query);
    EOS_Connect_LogoutOptions logout = {};
    logout.ApiVersion = EOS_CONNECT_LOGOUT_API_LATEST;
    logout.LocalUserId = self;
    fx.connect.logout(&logout, 0, on_logout);
    fx.callbacks.tick();
    REQUIRE(g_query_count == 2);
    CHECK(g_query_result == EOS_EResult::EOS_InvalidUser);
}

TEST_CASE("a peer announcement with trailing bytes is rejected") {
    connect_fixture fx;
    connect_infos peer;
    peer.product_user_id = "0123456789abcdef0123456789abcdef";
    peer.display_name = "RemotePlayer";

    byte_writer writer;
    serialize(writer, peer);
    net_envelope envelope;
    envelope.type_tag = static_cast<u16>(message_type::connect_response);
    envelope.source_id = peer.product_user_id;
    envelope.payload = writer.data();
    envelope.payload.push_back(0xa5);

    CHECK(fx.connect.on_network_message(envelope));
    CHECK_FALSE(fx.connect.is_known_peer(peer.product_user_id));
    CHECK(fx.connect.known_peer_count() == 0);
}

TEST_CASE("the roster ignores our own looped-back announcement") {
    connect_fixture fx;
    fx.settings.set_username("SelfPlayer");
    fx.do_login(0);
    fx.callbacks.tick();

    // An envelope whose source is our own ProductUserId must be dropped, adding no peer.
    connect_infos self;
    self.product_user_id = fx.settings.product_user_id();
    self.display_name = "SelfPlayer";
    byte_writer writer;
    serialize(writer, self);
    net_envelope envelope;
    envelope.type_tag = static_cast<u16>(message_type::connect_response);
    envelope.source_id = fx.settings.product_user_id();
    envelope.payload = writer.data();
    CHECK(fx.connect.on_network_message(envelope));
    CHECK(fx.connect.known_peer_count() == 0);
}

TEST_CASE("login is idempotent for the same local user") {
    connect_fixture fx;
    fx.do_login(0);
    fx.callbacks.tick();
    fx.do_login(0);
    fx.callbacks.tick();
    // A second login of the same derived user does not create a duplicate entry.
    CHECK(fx.connect.logged_in_users_count() == 1);
}

TEST_CASE("login rejects malformed credentials without logging in") {
    auto expect_rejected = [](EOS_Connect_LoginOptions options, EOS_Connect_Credentials* creds) {
        connect_fixture fx;
        options.Credentials = creds;
        fx.connect.login(&options, 0, on_login);
        fx.callbacks.tick();
        CHECK(g_login.fired);
        CHECK(g_login.result == EOS_EResult::EOS_InvalidParameters);
        CHECK(fx.connect.logged_in_users_count() == 0);
    };

    SUBCASE("null credentials") {
        EOS_Connect_LoginOptions options = {};
        options.ApiVersion = EOS_CONNECT_LOGIN_API_LATEST;
        expect_rejected(options, 0);
    }
    SUBCASE("unsupported login option version") {
        EOS_Connect_Credentials creds = {};
        EOS_Connect_LoginOptions options = login_options(creds);
        options.ApiVersion = EOS_CONNECT_LOGIN_API_LATEST + 1;
        expect_rejected(options, &creds);
    }
    SUBCASE("unsupported credentials version") {
        EOS_Connect_Credentials creds = {};
        EOS_Connect_LoginOptions options = login_options(creds);
        creds.ApiVersion = 0;
        expect_rejected(options, &creds);
    }
    SUBCASE("null token") {
        EOS_Connect_Credentials creds = {};
        EOS_Connect_LoginOptions options = login_options(creds);
        creds.Token = 0;
        expect_rejected(options, &creds);
    }
    SUBCASE("empty token") {
        EOS_Connect_Credentials creds = {};
        EOS_Connect_LoginOptions options = login_options(creds);
        creds.Token = "";
        expect_rejected(options, &creds);
    }
    SUBCASE("credential type out of range") {
        EOS_Connect_Credentials creds = {};
        EOS_Connect_LoginOptions options = login_options(creds);
        creds.Type = static_cast<EOS_EExternalCredentialType>(9999);
        expect_rejected(options, &creds);
    }
}

TEST_CASE("callback backpressure does not transition Connect login or logout state") {
    connect_fixture fx;
    fx.callbacks.set_retention_limits(
        1, callback_manager::default_notification_retention_limit());
    const EOS_NotificationId note = fx.connect.add_notify_login_status_changed(0, on_status);
    REQUIRE(note != EOS_INVALID_NOTIFICATIONID);

    // Retain one invalid completion so the valid login is the drop-newest callback.
    fx.connect.login(0, 0, on_login);
    REQUIRE(fx.callbacks.retained_callback_count() == 1);
    fx.do_login(0);
    EOS_ProductUserId self =
        id_registry::instance().get_product_user_id(fx.settings.product_user_id());
    CHECK(fx.connect.logged_in_users_count() == 0);
    CHECK(fx.connect.login_status(self) == EOS_ELoginStatus::EOS_LS_NotLoggedIn);
    CHECK(g_status_count == 0);
    CHECK_FALSE(g_login.fired);

    fx.callbacks.tick();
    CHECK(g_login.fired); // only the retained invalid request fired
    CHECK(g_login.result == EOS_EResult::EOS_InvalidParameters);
    CHECK(fx.connect.logged_in_users_count() == 0);
    CHECK(g_status_count == 0);

    reset_captures();
    fx.do_login(0);
    REQUIRE(fx.connect.logged_in_users_count() == 1);
    fx.callbacks.tick();
    REQUIRE(g_login.result == EOS_EResult::EOS_Success);
    REQUIRE(g_status_count == 1);
    self = fx.connect.logged_in_user_by_index(0);

    // The second login's completion takes the only slot.
    fx.do_login(0);
    REQUIRE(fx.callbacks.retained_callback_count() == 1);
    EOS_Connect_LogoutOptions logout = {};
    logout.ApiVersion = EOS_CONNECT_LOGOUT_API_LATEST;
    logout.LocalUserId = self;
    fx.connect.logout(&logout, 0, on_logout);
    CHECK(fx.connect.logged_in_users_count() == 1);
    CHECK(fx.connect.login_status(self) == EOS_ELoginStatus::EOS_LS_LoggedIn);
    CHECK(g_status_count == 1);
    CHECK_FALSE(g_logout.fired);

    fx.callbacks.tick();
    CHECK_FALSE(g_logout.fired);
    CHECK(g_status_count == 1);
    REQUIRE(fx.callbacks.retained_callback_count() == 0);

    fx.connect.logout(&logout, 0, on_logout);
    CHECK(fx.connect.logged_in_users_count() == 0);
    fx.callbacks.tick();
    CHECK(g_logout.fired);
    CHECK(g_logout.result == EOS_EResult::EOS_Success);
    CHECK(g_status_count == 2);
}

// The connection says who a peer is, never the payload.
TEST_CASE("a peer cannot write another player's roster entry") {
    connect_fixture fx;
    fx.do_login(0);
    fx.callbacks.tick();

    const std::string victim = "0123456789abcdef0123456789abcdef";
    const std::string attacker = "fedcba9876543210fedcba9876543210";

    // The attacker announces itself under the victim's id.
    connect_infos forged;
    forged.product_user_id = victim;
    forged.display_name = "NotTheVictim";
    byte_writer writer;
    serialize(writer, forged);
    net_envelope envelope;
    envelope.type_tag = static_cast<u16>(message_type::connect_response);
    envelope.source_id = attacker; // the id the handshake proved, and the only one that counts
    envelope.payload = writer.data();
    CHECK(fx.connect.on_network_message(envelope));

    // It named someone else, so it named nobody: neither player is on the roster under that name.
    CHECK_FALSE(fx.connect.is_known_peer(victim));
    CHECK(fx.connect.known_peer_count() == 0);

    // The same peer speaking for itself is believed, and lands under the id it proved.
    connect_infos honest;
    honest.product_user_id = attacker;
    honest.display_name = "Attacker";
    byte_writer honest_writer;
    serialize(honest_writer, honest);
    net_envelope honest_envelope;
    honest_envelope.type_tag = static_cast<u16>(message_type::connect_response);
    honest_envelope.source_id = attacker;
    honest_envelope.payload = honest_writer.data();
    CHECK(fx.connect.on_network_message(honest_envelope));
    CHECK(fx.connect.is_known_peer(attacker));
    CHECK(fx.connect.known_peer_count() == 1);
}

TEST_CASE("login rejects credentials of a later version") {
    connect_fixture fx;
    EOS_Connect_Credentials creds = {};
    EOS_Connect_LoginOptions options = login_options(creds);
    creds.ApiVersion = EOS_CONNECT_CREDENTIALS_API_LATEST + 1;
    fx.connect.login(&options, 0, on_login);
    fx.callbacks.tick();
    CHECK(g_login.result == EOS_EResult::EOS_InvalidParameters);
    CHECK(fx.connect.logged_in_users_count() == 0);
}
