#include "doctest.h"

#include <cstring>
#include <string>

#include "eos_connect.h"
#include "eos_init.h"
#include "eos_sdk.h"

#include "platform/dynlib.h"

using namespace eosr::platform;

extern std::string g_library_path;

namespace {

bool g_login_fired = false;
EOS_EResult g_login_result = EOS_EResult::EOS_UnexpectedError;
EOS_ProductUserId g_login_user = 0;
bool g_query_fired = false;
EOS_EResult g_query_result = EOS_EResult::EOS_UnexpectedError;
void* g_query_client_data = 0;

void EOS_CALL on_login(const EOS_Connect_LoginCallbackInfo* info) {
    g_login_fired = true;
    g_login_result = info->ResultCode;
    g_login_user = info->LocalUserId;
}

void EOS_CALL on_query(const EOS_Connect_QueryProductUserIdMappingsCallbackInfo* info) {
    g_query_fired = true;
    g_query_result = info->ResultCode;
    g_query_client_data = info->ClientData;
}

void EOS_CALL on_external_query(const EOS_Connect_QueryExternalAccountMappingsCallbackInfo* info) {
    g_query_fired = true;
    g_query_result = info->ResultCode;
    g_query_client_data = info->ClientData;
}

} // namespace

#define RESOLVE(var, api_name) \
    auto var = reinterpret_cast<decltype(&api_name)>(lib.symbol(#api_name)); \
    REQUIRE((var != nullptr))

TEST_CASE("Connect mapping flat ABI answers without a query and owns copy results") {
    REQUIRE_FALSE(g_library_path.empty());
    dynamic_library lib;
    REQUIRE(lib.open(g_library_path.c_str()));

    RESOLVE(fn_initialize, EOS_Initialize);
    RESOLVE(fn_shutdown, EOS_Shutdown);
    RESOLVE(fn_create, EOS_Platform_Create);
    RESOLVE(fn_release_platform, EOS_Platform_Release);
    RESOLVE(fn_tick, EOS_Platform_Tick);
    RESOLVE(fn_get_connect, EOS_Platform_GetConnectInterface);
    RESOLVE(fn_login, EOS_Connect_Login);
    RESOLVE(fn_query, EOS_Connect_QueryProductUserIdMappings);
    RESOLVE(fn_count, EOS_Connect_GetProductUserExternalAccountCount);
    RESOLVE(fn_copy_index, EOS_Connect_CopyProductUserExternalAccountByIndex);
    RESOLVE(fn_copy_type, EOS_Connect_CopyProductUserExternalAccountByAccountType);
    RESOLVE(fn_copy_id, EOS_Connect_CopyProductUserExternalAccountByAccountId);
    RESOLVE(fn_copy_info, EOS_Connect_CopyProductUserInfo);
    RESOLVE(fn_mapping, EOS_Connect_GetProductUserIdMapping);
    RESOLVE(fn_query_external, EOS_Connect_QueryExternalAccountMappings);
    RESOLVE(fn_external, EOS_Connect_GetExternalAccountMapping);
    RESOLVE(fn_release_info, EOS_Connect_ExternalAccountInfo_Release);
    RESOLVE(fn_puid_from_string, EOS_ProductUserId_FromString);
    RESOLVE(fn_puid_to_string, EOS_ProductUserId_ToString);

    EOS_InitializeOptions initialize = {};
    initialize.ApiVersion = EOS_INITIALIZE_API_LATEST;
    initialize.ProductName = "ConnectMappingAbi";
    initialize.ProductVersion = "1.0";
    REQUIRE(fn_initialize(&initialize) == EOS_EResult::EOS_Success);

    EOS_Platform_Options platform_options = {};
    platform_options.ApiVersion = EOS_PLATFORM_OPTIONS_API_LATEST;
    platform_options.ProductId = "connect-mapping-abi";
    platform_options.SandboxId = "sandbox";
    platform_options.DeploymentId = "deployment";
    platform_options.ClientCredentials.ClientId = "client";
    platform_options.ClientCredentials.ClientSecret = "secret";
    EOS_HPlatform platform = fn_create(&platform_options);
    REQUIRE((platform != 0));
    EOS_HConnect connect = fn_get_connect(platform);
    REQUIRE((connect != 0));

    g_login_fired = false;
    g_login_result = EOS_EResult::EOS_UnexpectedError;
    g_login_user = 0;
    EOS_Connect_Credentials credentials = {};
    credentials.ApiVersion = EOS_CONNECT_CREDENTIALS_API_LATEST;
    credentials.Token = "credential-must-never-become-an-account-id";
    credentials.Type = EOS_EExternalCredentialType::EOS_ECT_EPIC;
    EOS_Connect_LoginOptions login = {};
    login.ApiVersion = EOS_CONNECT_LOGIN_API_LATEST;
    login.Credentials = &credentials;
    fn_login(connect, &login, 0, on_login);
    CHECK_FALSE(g_login_fired);
    for (int i = 0; i < 8 && !g_login_fired; ++i) {
        fn_tick(platform);
    }
    REQUIRE(g_login_fired);
    REQUIRE(g_login_result == EOS_EResult::EOS_Success);
    REQUIRE((g_login_user != 0));

    g_query_fired = false;
    g_query_result = EOS_EResult::EOS_UnexpectedError;
    g_query_client_data = 0;
    int query_context = 42;
    EOS_ProductUserId target = g_login_user;
    EOS_Connect_QueryProductUserIdMappingsOptions query = {};
    query.ApiVersion = EOS_CONNECT_QUERYPRODUCTUSERIDMAPPINGS_API_LATEST;
    query.LocalUserId = g_login_user;
    query.ProductUserIds = &target;
    query.ProductUserIdCount = 1;
    fn_query(connect, &query, &query_context, on_query);
    CHECK_FALSE(g_query_fired);

    EOS_Connect_GetProductUserExternalAccountCountOptions count = {};
    count.ApiVersion = EOS_CONNECT_GETPRODUCTUSEREXTERNALACCOUNTCOUNT_API_LATEST;
    count.TargetUserId = target;
    CHECK(fn_count(connect, &count) == 1);

    EOS_Connect_CopyProductUserExternalAccountByIndexOptions by_index = {};
    by_index.ApiVersion = EOS_CONNECT_COPYPRODUCTUSEREXTERNALACCOUNTBYINDEX_API_LATEST;
    by_index.TargetUserId = target;
    by_index.ExternalAccountInfoIndex = 0;
    EOS_Connect_ExternalAccountInfo* info = 0;
    CHECK(fn_copy_index(connect, &by_index, &info) == EOS_EResult::EOS_Success);
    REQUIRE((info != 0));
    fn_release_info(info);

    for (int i = 0; i < 8 && !g_query_fired; ++i) {
        fn_tick(platform);
    }
    REQUIRE(g_query_fired);
    CHECK(g_query_result == EOS_EResult::EOS_Success);
    CHECK((g_query_client_data == &query_context));
    CHECK(fn_count(connect, &count) == 1);

    CHECK(fn_copy_index(connect, &by_index, &info) == EOS_EResult::EOS_Success);
    REQUIRE((info != 0));
    CHECK(info->ApiVersion == EOS_CONNECT_EXTERNALACCOUNTINFO_API_LATEST);
    CHECK((info->ProductUserId == target));
    REQUIRE((info->AccountId != 0));
    char puid_string[EOS_PRODUCTUSERID_MAX_LENGTH + 1] = {};
    int32_t puid_length = static_cast<int32_t>(sizeof(puid_string));
    REQUIRE(fn_puid_to_string(target, puid_string, &puid_length) == EOS_EResult::EOS_Success);
    const std::string account_id = info->AccountId;
    CHECK(account_id == puid_string);
    CHECK(info->AccountIdType == EOS_EExternalAccountType::EOS_EAT_EPIC);
    CHECK(info->LastLoginTime == EOS_CONNECT_TIME_UNDEFINED);
    fn_release_info(info);

    // Exact RoR2 enumeration contract: one success that is released, then NotFound terminates it.
    by_index.ExternalAccountInfoIndex = 1;
    info = reinterpret_cast<EOS_Connect_ExternalAccountInfo*>(1);
    CHECK(fn_copy_index(connect, &by_index, &info) == EOS_EResult::EOS_NotFound);
    CHECK((info == 0));

    EOS_Connect_GetProductUserIdMappingOptions mapping = {};
    mapping.ApiVersion = EOS_CONNECT_GETPRODUCTUSERIDMAPPING_API_LATEST;
    mapping.LocalUserId = g_login_user;
    mapping.AccountIdType = EOS_EExternalAccountType::EOS_EAT_EPIC;
    mapping.TargetProductUserId = target;
    char mapping_buffer[64] = {};
    int32_t mapping_length = 1;
    CHECK(fn_mapping(connect, &mapping, mapping_buffer, &mapping_length) ==
          EOS_EResult::EOS_LimitExceeded);
    CHECK(mapping_length == 33);
    mapping_length = static_cast<int32_t>(sizeof(mapping_buffer));
    CHECK(fn_mapping(connect, &mapping, mapping_buffer, &mapping_length) ==
          EOS_EResult::EOS_Success);
    CHECK(std::string(mapping_buffer) == account_id);

    g_query_fired = false;
    g_query_result = EOS_EResult::EOS_UnexpectedError;
    g_query_client_data = 0;
    const char* external_id = account_id.c_str();
    EOS_Connect_QueryExternalAccountMappingsOptions query_external = {};
    query_external.ApiVersion = EOS_CONNECT_QUERYEXTERNALACCOUNTMAPPINGS_API_LATEST;
    query_external.LocalUserId = g_login_user;
    query_external.AccountIdType = EOS_EExternalAccountType::EOS_EAT_EPIC;
    query_external.ExternalAccountIds = &external_id;
    query_external.ExternalAccountIdCount = 1;
    fn_query_external(connect, &query_external, &query_context, on_external_query);
    CHECK_FALSE(g_query_fired);
    for (int i = 0; i < 8 && !g_query_fired; ++i) {
        fn_tick(platform);
    }
    REQUIRE(g_query_fired);
    CHECK(g_query_result == EOS_EResult::EOS_Success);
    CHECK((g_query_client_data == &query_context));
    EOS_Connect_GetExternalAccountMappingsOptions external = {};
    external.ApiVersion = EOS_CONNECT_GETEXTERNALACCOUNTMAPPING_API_LATEST;
    external.LocalUserId = g_login_user;
    external.AccountIdType = EOS_EExternalAccountType::EOS_EAT_EPIC;
    external.TargetExternalUserId = external_id;
    CHECK((fn_external(connect, &external) == target));

    EOS_Connect_CopyProductUserExternalAccountByAccountTypeOptions by_type = {};
    by_type.ApiVersion = EOS_CONNECT_COPYPRODUCTUSEREXTERNALACCOUNTBYACCOUNTTYPE_API_LATEST;
    by_type.TargetUserId = target;
    by_type.AccountIdType = EOS_EExternalAccountType::EOS_EAT_EPIC;
    EOS_Connect_ExternalAccountInfo* type_info = 0;
    CHECK(fn_copy_type(connect, &by_type, &type_info) == EOS_EResult::EOS_Success);
    REQUIRE((type_info != 0));
    CHECK(std::string(type_info->AccountId) == account_id);
    fn_release_info(type_info);

    EOS_Connect_CopyProductUserExternalAccountByAccountIdOptions by_id = {};
    by_id.ApiVersion = EOS_CONNECT_COPYPRODUCTUSEREXTERNALACCOUNTBYACCOUNTID_API_LATEST;
    by_id.TargetUserId = target;
    by_id.AccountId = account_id.c_str();
    EOS_Connect_ExternalAccountInfo* id_info = 0;
    CHECK(fn_copy_id(connect, &by_id, &id_info) == EOS_EResult::EOS_Success);
    REQUIRE((id_info != 0));
    fn_release_info(id_info);

    EOS_Connect_CopyProductUserInfoOptions copy_user = {};
    copy_user.ApiVersion = EOS_CONNECT_COPYPRODUCTUSERINFO_API_LATEST;
    copy_user.TargetUserId = target;
    EOS_Connect_ExternalAccountInfo* held = 0;
    CHECK(fn_copy_info(connect, &copy_user, &held) == EOS_EResult::EOS_Success);
    REQUIRE((held != 0));
    CHECK(std::string(held->AccountId) == account_id);

    EOS_ProductUserId unknown =
        fn_puid_from_string("fedcba9876543210fedcba9876543210");
    REQUIRE((unknown != 0));
    by_index.TargetUserId = unknown;
    by_index.ExternalAccountInfoIndex = 0;
    info = reinterpret_cast<EOS_Connect_ExternalAccountInfo*>(1);
    CHECK(fn_copy_index(connect, &by_index, &info) == EOS_EResult::EOS_NotFound);
    CHECK((info == 0));
    by_index.TargetUserId = reinterpret_cast<EOS_ProductUserId>(0xdeadbeef);
    info = reinterpret_cast<EOS_Connect_ExternalAccountInfo*>(1);
    CHECK(fn_copy_index(connect, &by_index, &info) == EOS_EResult::EOS_NotFound);
    CHECK((info == 0));
    by_index.TargetUserId = target;
    by_index.ApiVersion = EOS_CONNECT_COPYPRODUCTUSEREXTERNALACCOUNTBYINDEX_API_LATEST + 1;
    info = reinterpret_cast<EOS_Connect_ExternalAccountInfo*>(1);
    CHECK(fn_copy_index(connect, &by_index, &info) == EOS_EResult::EOS_InvalidParameters);
    CHECK((info == 0));

    // The copy outlives the platform; a second release does no harm.
    fn_release_platform(platform);
    CHECK(std::string(held->AccountId) == account_id);
    info = reinterpret_cast<EOS_Connect_ExternalAccountInfo*>(1);
    CHECK(fn_copy_index(connect, &by_index, &info) == EOS_EResult::EOS_InvalidParameters);
    CHECK((info == 0));
    CHECK(fn_count(connect, &count) == 0);
    fn_release_info(held);
    fn_release_info(held);
    fn_release_info(0);

    CHECK(fn_shutdown() == EOS_EResult::EOS_Success);
}

#undef RESOLVE
