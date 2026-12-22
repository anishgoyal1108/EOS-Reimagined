#include "doctest.h"

#include <cstdlib>
#include <string>

#include "eos_connect.h"
#include "eos_init.h"
#include "eos_sdk.h"

#include "platform/dynlib.h"

using eosr::platform::dynamic_library;

extern std::string g_library_path;

namespace {

#define RESOLVE(var, api_name)                                              \
    auto var = reinterpret_cast<decltype(&api_name)>(lib.symbol(#api_name)); \
    REQUIRE((var != nullptr))

struct answer {
    int count = 0;
    void* client_data = nullptr;
    EOS_EResult result = EOS_EResult::EOS_UnexpectedError;
    EOS_ProductUserId user = nullptr;
    bool account = false;
    std::string texts;
};

void set_data_directory(const char* value) {
#ifdef _WIN32
    _putenv_s("EOSR_DATA_DIR", value);
#else
    if (value[0] != '\0') {
        setenv("EOSR_DATA_DIR", value, 1);
    } else {
        unsetenv("EOSR_DATA_DIR");
    }
#endif
}

template<class Info>
answer& received(const Info* info) {
    answer& got = *static_cast<answer*>(info->ClientData);
    got.count++;
    got.client_data = info->ClientData;
    got.result = info->ResultCode;
    return got;
}

void EOS_CALL on_login(const EOS_Connect_LoginCallbackInfo* info) {
    received(info).user = info->LocalUserId;
}
void EOS_CALL on_create_device(const EOS_Connect_CreateDeviceIdCallbackInfo* info) {
    received(info);
}
void EOS_CALL on_delete_device(const EOS_Connect_DeleteDeviceIdCallbackInfo* info) {
    received(info);
}
void EOS_CALL on_create_user(const EOS_Connect_CreateUserCallbackInfo* info) {
    received(info).user = info->LocalUserId;
}

void EOS_CALL on_verify(const EOS_Connect_VerifyIdTokenCallbackInfo* info) {
    answer& got = received(info);
    got.user = info->ProductUserId;
    got.account = info->bIsAccountInfoPresent == EOS_TRUE;
    const char* const texts[] = {info->AccountId, info->ClientId, info->ProductId,
                                 info->SandboxId, info->DeploymentId};
    for (const char* text : texts) {
        got.texts += text != nullptr ? text : "null";
        got.texts += "|";
    }
}

class live_connect {
public:
    explicit live_connect(const char* product, const char* player = "first")
        : platform(nullptr), connect(nullptr) {
        const std::size_t separator = g_library_path.find_last_of("/\\");
        const std::string directory =
            separator == std::string::npos ? "." : g_library_path.substr(0, separator);
        const char* const before = std::getenv("EOSR_DATA_DIR");
        data_directory_before_ = before != nullptr ? before : "";
        set_data_directory((directory + "/connect-identity/" + player).c_str());
        REQUIRE(lib.open(g_library_path.c_str()));
        RESOLVE(fn_initialize, EOS_Initialize);
        RESOLVE(fn_shutdown, EOS_Shutdown);
        RESOLVE(fn_create, EOS_Platform_Create);
        RESOLVE(fn_release, EOS_Platform_Release);
        RESOLVE(fn_tick, EOS_Platform_Tick);
        RESOLVE(fn_connect, EOS_Platform_GetConnectInterface);
        RESOLVE(fn_login, EOS_Connect_Login);
        shutdown_ = fn_shutdown;
        release_ = fn_release;
        tick_ = fn_tick;
        login_ = fn_login;

        EOS_InitializeOptions init = {};
        init.ApiVersion = EOS_INITIALIZE_API_LATEST;
        init.ProductName = "ConnectIdentity";
        init.ProductVersion = "1.0";
        REQUIRE(fn_initialize(&init) == EOS_EResult::EOS_Success);
        EOS_Platform_Options options = {};
        options.ApiVersion = EOS_PLATFORM_OPTIONS_API_LATEST;
        options.ProductId = product;
        options.SandboxId = "sandbox";
        options.DeploymentId = "deployment";
        options.ClientCredentials.ClientId = "client";
        options.ClientCredentials.ClientSecret = "secret";
        platform = fn_create(&options);
        REQUIRE((platform != nullptr));
        connect = fn_connect(platform);
        REQUIRE((connect != nullptr));
    }

    ~live_connect() {
        if (platform != nullptr) {
            release_(platform);
            shutdown_();
        }
        set_data_directory(data_directory_before_.c_str());
    }

    // The call answers once, on a later tick, with its client data.
    template<class Call>
    answer ask(Call call) {
        answer got;
        call(&got);
        CHECK(got.count == 0);
        for (int i = 0; i < 8; i++) {
            tick_(platform);
        }
        CHECK(got.count == 1);
        CHECK((got.client_data == &got));
        return got;
    }

    answer login(EOS_EExternalCredentialType type) {
        EOS_Connect_Credentials credentials = {};
        credentials.ApiVersion = EOS_CONNECT_CREDENTIALS_API_LATEST;
        credentials.Token = "token";
        credentials.Type = type;
        EOS_Connect_LoginOptions options = {};
        options.ApiVersion = EOS_CONNECT_LOGIN_API_LATEST;
        options.Credentials = &credentials;
        return ask([&](void* data) { login_(connect, &options, data, on_login); });
    }

    std::string id_token(EOS_ProductUserId user) {
        RESOLVE(fn_copy, EOS_Connect_CopyIdToken);
        RESOLVE(fn_release, EOS_Connect_IdToken_Release);
        EOS_Connect_CopyIdTokenOptions options = {};
        options.ApiVersion = EOS_CONNECT_COPYIDTOKEN_API_LATEST;
        options.LocalUserId = user;
        EOS_Connect_IdToken* out = nullptr;
        const EOS_EResult result = fn_copy(connect, &options, &out);
        if (result != EOS_EResult::EOS_Success) {
            CHECK((out == nullptr));
            return result == EOS_EResult::EOS_NotFound ? "not found" : "failed";
        }
        const std::string text = out->JsonWebToken;
        fn_release(out);
        return text;
    }

    answer verify(const std::string& user, const std::string& token) {
        RESOLVE(fn_id, EOS_ProductUserId_FromString);
        RESOLVE(fn_verify, EOS_Connect_VerifyIdToken);
        EOS_Connect_IdToken id_token = {};
        id_token.ApiVersion = EOS_CONNECT_IDTOKEN_API_LATEST;
        id_token.ProductUserId = fn_id(user.c_str());
        id_token.JsonWebToken = token.c_str();
        EOS_Connect_VerifyIdTokenOptions options = {};
        options.ApiVersion = EOS_CONNECT_VERIFYIDTOKEN_API_LATEST;
        options.IdToken = &id_token;
        return ask([&](void* data) { fn_verify(connect, &options, data, on_verify); });
    }

    std::string text_of(EOS_ProductUserId user) {
        RESOLVE(fn_text, EOS_ProductUserId_ToString);
        char text[EOS_PRODUCTUSERID_MAX_LENGTH + 1] = {};
        int32_t length = static_cast<int32_t>(sizeof(text));
        REQUIRE(fn_text(user, text, &length) == EOS_EResult::EOS_Success);
        return text;
    }

    dynamic_library lib;
    EOS_HPlatform platform;
    EOS_HConnect connect;

private:
    std::string data_directory_before_;
    decltype(&EOS_Shutdown) shutdown_;
    decltype(&EOS_Platform_Release) release_;
    decltype(&EOS_Platform_Tick) tick_;
    decltype(&EOS_Connect_Login) login_;
};

} // namespace

TEST_CASE("a game creates a device id and logs in with it") {
    live_connect sdk("device-id");
    dynamic_library& lib = sdk.lib;
    RESOLVE(fn_create, EOS_Connect_CreateDeviceId);
    RESOLVE(fn_delete, EOS_Connect_DeleteDeviceId);
    EOS_Connect_CreateDeviceIdOptions options = {};
    options.ApiVersion = EOS_CONNECT_CREATEDEVICEID_API_LATEST;
    options.DeviceModel = "PC Windows";
    EOS_Connect_DeleteDeviceIdOptions remove = {};
    remove.ApiVersion = EOS_CONNECT_DELETEDEVICEID_API_LATEST;
    const auto create = [&] {
        return sdk.ask([&](void* data) {
            fn_create(sdk.connect, &options, data, on_create_device);
        }).result;
    };

    CHECK(create() == EOS_EResult::EOS_Success);
    CHECK(create() == EOS_EResult::EOS_DuplicateNotAllowed);
    const answer first = sdk.login(EOS_EExternalCredentialType::EOS_ECT_DEVICEID_ACCESS_TOKEN);
    CHECK(first.result == EOS_EResult::EOS_Success);
    REQUIRE((first.user != nullptr));

    const answer removed = sdk.ask([&](void* data) {
        fn_delete(sdk.connect, &remove, data, on_delete_device);
    });
    CHECK(removed.result == EOS_EResult::EOS_Success);
    CHECK(create() == EOS_EResult::EOS_Success);
    const answer again = sdk.login(EOS_EExternalCredentialType::EOS_ECT_DEVICEID_ACCESS_TOKEN);
    CHECK((again.user == first.user));
}

TEST_CASE("a game creates its user from a continuance token") {
    live_connect sdk("create-user");
    dynamic_library& lib = sdk.lib;
    RESOLVE(fn_create, EOS_Connect_CreateUser);
    RESOLVE(fn_count, EOS_Connect_GetLoggedInUsersCount);
    EOS_Connect_CreateUserOptions options = {};
    options.ApiVersion = EOS_CONNECT_CREATEUSER_API_LATEST;
    const auto create = [&] {
        return sdk.ask([&](void* data) { fn_create(sdk.connect, &options, data, on_create_user); });
    };

    answer got = create();
    CHECK(got.result == EOS_EResult::EOS_InvalidParameters);
    CHECK((got.user == nullptr));
    CHECK(fn_count(sdk.connect) == 0);
    int token = 0;
    options.ContinuanceToken = reinterpret_cast<EOS_ContinuanceToken>(&token);
    got = create();
    CHECK(got.result == EOS_EResult::EOS_Success);
    REQUIRE((got.user != nullptr));
    CHECK(fn_count(sdk.connect) == 1);
    CHECK((sdk.login(EOS_EExternalCredentialType::EOS_ECT_EPIC).user == got.user));
}

TEST_CASE("an id token verifies on another machine and nothing else does") {
    const std::string stranger = "0123456789abcdef0123456789abcdef";
    std::string alice;
    std::string token;
    {
        live_connect sdk("id-token");
        CHECK(sdk.id_token(nullptr) == "not found");
        const EOS_ProductUserId user = sdk.login(EOS_EExternalCredentialType::EOS_ECT_EPIC).user;
        REQUIRE((user != nullptr));
        alice = sdk.text_of(user);
        token = sdk.id_token(user);
        const answer got = sdk.verify(alice, token);
        CHECK(got.result == EOS_EResult::EOS_Success);
        CHECK((got.user == user));
    }
    {
        live_connect sdk("id-token", "second");
        const answer got = sdk.verify(alice, token);
        CHECK(got.result == EOS_EResult::EOS_Success);
        CHECK(got.account);
        CHECK(got.texts == alice + "|client|id-token|sandbox|deployment|");

        std::string changed = token;
        const std::size_t middle = token.size() / 2;
        changed[middle] = token[middle] == 'A' ? 'B' : 'A';
        CHECK(sdk.verify(alice, changed).result == EOS_EResult::EOS_Connect_InvalidToken);
        CHECK(sdk.verify(stranger, token).result == EOS_EResult::EOS_Connect_InvalidToken);
        const std::string fork = "eyJhbGciOiJub25lIiwidHlwIjoiSldUIn0." + alice + ".id-token";
        CHECK(sdk.verify(alice, fork).result == EOS_EResult::EOS_Connect_InvalidToken);

        const EOS_ProductUserId user =
            sdk.login(EOS_EExternalCredentialType::EOS_ECT_DEVICEID_ACCESS_TOKEN).user;
        const std::string mine = sdk.text_of(user);
        CHECK(mine != alice);
        const answer by_device = sdk.verify(mine, sdk.id_token(user));
        CHECK(by_device.result == EOS_EResult::EOS_Success);
        CHECK_FALSE(by_device.account);
    }
    live_connect other_title("another-title");
    CHECK(other_title.verify(alice, token).result == EOS_EResult::EOS_Connect_InvalidToken);
}
