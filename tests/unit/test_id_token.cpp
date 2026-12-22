#include "doctest.h"

#include <chrono>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "eos_common.h"
#include "eos_connect_types.h"

#include "common/crypto.h"
#include "common/ids.h"
#include "core/callback_manager.h"
#include "core/id_token.h"
#include "core/identity.h"
#include "core/settings.h"
#include "interfaces/connect.h"
#include "net/message_router.h"

using namespace eosr;

namespace {

const i64 noon = 1800000000;

id_token_claims title_claims() {
    id_token_claims claims;
    claims.client_id = "client-7";
    claims.product_id = "product";
    claims.sandbox_id = "sandbox";
    claims.deployment_id = "deployment";
    claims.has_account = true;
    claims.issued_at = noon;
    return claims;
}

struct player {
    identity profile;

    explicit player(u8 seed, const std::string& product = "product") {
        const std::vector<u8> secret(profile_key_len, seed);
        REQUIRE(profile.adopt_key(secret.data()));
        profile.bind_product(product, "sandbox", "deployment");
    }

    const std::string& id() const { return profile.product_user_id(); }

    std::string token() const { return make_id_token(profile, title_claims()); }

    std::string signs(const std::string& header, const std::string& payload) const {
        const std::string text = base64url_encode(header) + "." + base64url_encode(payload);
        u8 signature[xeddsa_signature_len];
        REQUIRE(profile.sign(text, signature));
        return text + "." + base64url_encode(signature, sizeof(signature));
    }

    std::string header(const std::string& algorithm = "XEd25519") const {
        return "{\"alg\":\"" + algorithm + "\",\"kid\":\"" +
               base64url_encode(profile.public_key(), profile_key_len) + "\"}";
    }

    std::string payload() const {
        return "{\"iss\":\"eosr\",\"sub\":\"" + id() +
               "\",\"aud\":\"client-7\",\"iat\":1800000000,\"exp\":1800000100,\"pfpid\":\"product\","
               "\"pfsid\":\"sandbox\",\"pfdid\":\"deployment\",\"eat\":\"epicgames\",\"eaid\":\"" +
               id() + "\"}";
    }

    std::string signs_with(const std::string& from, const std::string& to) const {
        std::string text = payload();
        const std::size_t at = text.find(from);
        REQUIRE(at != std::string::npos);
        return signs(header(), text.replace(at, from.size(), to));
    }
};

// The copy has no spare byte behind it, so the address check sees a read past its end.
id_token_state check(const std::string& token, const std::string& id, i64 now = noon + 1) {
    std::unique_ptr<char[]> copy(new char[token.size() + 1]);
    std::memcpy(copy.get(), token.c_str(), token.size() + 1);
    id_token_claims claims = title_claims();
    return check_id_token(copy.get(), id, now, claims);
}

struct verdict {
    int count;
    void* client_data;
    EOS_EResult result;
    EOS_ProductUserId user;
    bool account;
    EOS_EExternalAccountType account_type;
    std::string texts;
};
verdict g_verdict;

std::string shown(const char* text) {
    return text != 0 ? std::string(text) + "|" : "null|";
}

void EOS_CALL on_verify(const EOS_Connect_VerifyIdTokenCallbackInfo* info) {
    g_verdict.count++;
    g_verdict.client_data = info->ClientData;
    g_verdict.result = info->ResultCode;
    g_verdict.user = info->ProductUserId;
    g_verdict.account = info->bIsAccountInfoPresent == EOS_TRUE;
    g_verdict.account_type = info->AccountIdType;
    g_verdict.texts = shown(info->AccountId) + shown(info->Platform) + shown(info->DeviceType) +
                      shown(info->ClientId) + shown(info->ProductId) + shown(info->SandboxId) +
                      shown(info->DeploymentId);
}

void EOS_CALL on_login(const EOS_Connect_LoginCallbackInfo*) {
}

void EOS_CALL on_logout(const EOS_Connect_LogoutCallbackInfo*) {
}

struct machine {
    sdk_settings settings;
    callback_manager callbacks;
    message_router network;
    sdk_connect connect;

    explicit machine(const char* client = "client", const char* product = "product")
        : connect(settings, callbacks, network) {
        EOS_Platform_Options options = {};
        options.ApiVersion = EOS_PLATFORM_OPTIONS_API_LATEST;
        options.ProductId = product;
        options.SandboxId = "sandbox";
        options.DeploymentId = "deployment";
        options.ClientCredentials.ClientId = client;
        settings.apply_platform_options(&options);
        connect.emu_init();
    }
    ~machine() { connect.emu_deinit(); }

    EOS_ProductUserId login(EOS_EExternalCredentialType type) {
        EOS_Connect_Credentials credentials = {};
        credentials.ApiVersion = EOS_CONNECT_CREDENTIALS_API_LATEST;
        credentials.Token = "token";
        credentials.Type = type;
        EOS_Connect_LoginOptions options = {};
        options.ApiVersion = EOS_CONNECT_LOGIN_API_LATEST;
        options.Credentials = &credentials;
        connect.login(&options, 0, on_login);
        callbacks.tick();
        return connect.logged_in_user_by_index(0);
    }

    EOS_EResult copy(EOS_ProductUserId user, std::string& token) {
        EOS_Connect_CopyIdTokenOptions options = {};
        options.ApiVersion = EOS_CONNECT_COPYIDTOKEN_API_LATEST;
        options.LocalUserId = user;
        EOS_Connect_IdToken* out = reinterpret_cast<EOS_Connect_IdToken*>(&options);
        const EOS_EResult result = connect.copy_id_token(&options, &out);
        CHECK((out != 0) == (result == EOS_EResult::EOS_Success));
        if (out != 0) {
            CHECK(out->ApiVersion == EOS_CONNECT_IDTOKEN_API_LATEST);
            CHECK((out->ProductUserId == user));
            token = out->JsonWebToken;
            release_connect_id_token(out);
        }
        return result;
    }

    verdict verify(const EOS_Connect_VerifyIdTokenOptions* options) {
        g_verdict = verdict();
        connect.verify_id_token(options, this, on_verify);
        CHECK(g_verdict.count == 0);
        callbacks.tick();
        CHECK(g_verdict.count == 1);
        CHECK((g_verdict.client_data == this));
        return g_verdict;
    }

    verdict verify(EOS_ProductUserId user, const char* token) {
        EOS_Connect_IdToken id_token = {};
        id_token.ApiVersion = EOS_CONNECT_IDTOKEN_API_LATEST;
        id_token.ProductUserId = user;
        id_token.JsonWebToken = token;
        EOS_Connect_VerifyIdTokenOptions options = {};
        options.ApiVersion = EOS_CONNECT_VERIFYIDTOKEN_API_LATEST;
        options.IdToken = &id_token;
        return verify(&options);
    }
};

} // namespace

TEST_CASE("an id token says who signed it and for which title") {
    const player alice(1);
    id_token_claims claims = title_claims();
    claims.client_id.clear();
    claims.has_account = false;
    claims.issued_at = 0;
    CHECK(check_id_token(alice.token().c_str(), alice.id(), noon, claims) == id_token_state::valid);
    CHECK(claims.client_id == "client-7");
    CHECK(claims.has_account);
    CHECK(claims.issued_at == noon);

    id_token_claims without_account = title_claims();
    without_account.has_account = false;
    const std::string token = make_id_token(alice.profile, without_account);
    claims = title_claims();
    CHECK(check_id_token(token.c_str(), alice.id(), noon, claims) == id_token_state::valid);
    CHECK_FALSE(claims.has_account);
    CHECK(check(alice.signs(alice.header(), alice.payload()), alice.id()) == id_token_state::valid);
}

TEST_CASE("an id token with one changed character is refused") {
    const player alice(1);
    const std::string token = alice.token();
    for (std::size_t i = 0; i < token.size(); i++) {
        std::string changed = token;
        changed[i] = token[i] == 'A' ? 'B' : 'A';
        CAPTURE(i);
        CHECK(check(changed, alice.id()) == id_token_state::invalid);
    }
}

TEST_CASE("an id token speaks for no other player") {
    const player alice(1);
    const player mallory(2);
    CHECK(check(mallory.token(), alice.id()) == id_token_state::invalid);
    CHECK(check(alice.token(), mallory.id()) == id_token_state::invalid);
    CHECK(check(mallory.signs(alice.header(), alice.payload()), alice.id()) ==
          id_token_state::invalid);
    CHECK(check(mallory.signs(mallory.header(), alice.payload()), alice.id()) ==
          id_token_state::invalid);
    CHECK(check(mallory.signs(mallory.header(), alice.payload()), mallory.id()) ==
          id_token_state::invalid);
    CHECK(check(mallory.signs_with("\"sub\":\"" + mallory.id(), "\"sub\":\"" + alice.id()),
                mallory.id()) == id_token_state::invalid);
    CHECK(check(mallory.signs_with("\"eaid\":\"" + mallory.id(), "\"eaid\":\"" + alice.id()),
                mallory.id()) == id_token_state::invalid);
}

TEST_CASE("an id token of another title is refused") {
    const player here(1);
    const player elsewhere(1, "other-product");
    id_token_claims claims = title_claims();
    claims.product_id = "other-product";
    const std::string token = make_id_token(elsewhere.profile, claims);
    CHECK(check(token, elsewhere.id()) == id_token_state::invalid);
    CHECK(check(token, here.id()) == id_token_state::invalid);
    CHECK(check_id_token(token.c_str(), elsewhere.id(), noon, claims) == id_token_state::valid);

    const char* const names[] = {"\"product\"", "\"sandbox\"", "\"deployment\""};
    for (std::size_t i = 0; i < 3; i++) {
        CAPTURE(names[i]);
        CHECK(check(here.signs_with(names[i], "\"other\""), here.id()) == id_token_state::invalid);
    }
}

TEST_CASE("an unsigned id token is refused") {
    const player alice(1);
    const std::string unsigned_text =
        base64url_encode(alice.header("none")) + "." + base64url_encode(alice.payload()) + ".";
    CHECK(check(unsigned_text, alice.id()) == id_token_state::invalid);
    CHECK(check(alice.signs(alice.header("none"), alice.payload()), alice.id()) ==
          id_token_state::invalid);
    CHECK(check("eyJhbGciOiJub25lIiwidHlwIjoiSldUIn0." + alice.id() + ".product", alice.id()) ==
          id_token_state::invalid);
}

TEST_CASE("an id token expires") {
    const player alice(1);
    const std::string token = alice.token();
    const i64 end = noon + id_token_lifetime_seconds;
    CHECK(check(token, alice.id(), end - 1) == id_token_state::valid);
    CHECK(check(token, alice.id(), end) == id_token_state::expired);
    CHECK(check(token, alice.id(), noon - 40000) == id_token_state::valid);
    std::string changed = token;
    changed[token.size() - 40] = changed[token.size() - 40] == 'A' ? 'B' : 'A';
    CHECK(check(changed, alice.id(), end) == id_token_state::invalid);
}

TEST_CASE("an id token must be whole and well formed") {
    const player alice(1);
    const std::string token = alice.token();
    const std::size_t first = token.find('.');
    const std::size_t second = token.find('.', first + 1);
    const std::string refused[] = {
        "", ".", "..", "...", token.substr(0, first), token.substr(0, second), token + ".",
        token + "A", token + "=", " " + token, token.substr(0, token.size() - 1),
        token.substr(0, second + 1), std::string(1 << 20, 'A'), std::string(1 << 20, '.'),
        token + std::string(1 << 20, 'A')};
    for (const std::string& text : refused) {
        CAPTURE(text.substr(0, 40));
        CHECK(check(text, alice.id()) == id_token_state::invalid);
    }

    CHECK(check(alice.signs("{\"alg\":\"XEd25519\"}", alice.payload()), alice.id()) ==
          id_token_state::invalid);
    CHECK(check(alice.signs("{\"alg\":\"XEd25519\",\"kid\":\"AAAA\"}", alice.payload()),
                alice.id()) == id_token_state::invalid);
    std::vector<u8> long_key(alice.profile.public_key(), alice.profile.public_key() + profile_key_len);
    long_key.push_back(0);
    CHECK(check(alice.signs("{\"alg\":\"XEd25519\",\"kid\":\"" +
                                base64url_encode(long_key.data(), long_key.size()) + "\"}",
                            alice.payload()), alice.id()) == id_token_state::invalid);
    CHECK(check(alice.signs(alice.header(), "[]"), alice.id()) == id_token_state::invalid);
    const char* const changes[][2] = {
        {"\"iss\":\"eosr\"", "\"iss\":\"other\""}, {"\"aud\"", "\"other\""},
        {"\"iat\"", "\"other\""},                  {"\"exp\"", "\"other\""},
        {":1800000100", ":\"1800000100\""},        {"\"sub\"", "\"other\""},
        {"epicgames", "steam"},                    {"\"epicgames\"", "1"},
        {"\"eaid\"", "\"other\""},                 {"{", "{\"iss\":\"eosr\","}};
    for (const auto& change : changes) {
        CAPTURE(change[0]);
        CHECK(check(alice.signs_with(change[0], change[1]), alice.id()) == id_token_state::invalid);
    }
}

TEST_CASE("an id token that no one could check is not made") {
    const player alice(1);
    id_token_claims claims = title_claims();
    claims.client_id = std::string(2000, 'c');
    CHECK(check(make_id_token(alice.profile, claims), alice.id()) == id_token_state::valid);
    claims.client_id = std::string(4000, 'c');
    CHECK(make_id_token(alice.profile, claims).empty());

    const std::string long_client(4000, 'c');
    machine host(long_client.c_str());
    std::string token;
    CHECK(host.copy(host.login(EOS_EExternalCredentialType::EOS_ECT_EPIC), token) ==
          EOS_EResult::EOS_UnexpectedError);
}

TEST_CASE("Connect copies an id token that another machine verifies") {
    machine alice("client-of-alice");
    machine server("client-of-the-server");
    REQUIRE(alice.settings.product_user_id() != server.settings.product_user_id());
    std::string token;
    EOS_ProductUserId id =
        id_registry::instance().get_product_user_id(alice.settings.product_user_id());
    CHECK(alice.copy(id, token) == EOS_EResult::EOS_NotFound);
    CHECK(alice.copy(0, token) == EOS_EResult::EOS_NotFound);
    REQUIRE((alice.login(EOS_EExternalCredentialType::EOS_ECT_EPIC) == id));
    REQUIRE(alice.copy(id, token) == EOS_EResult::EOS_Success);

    const std::string texts = id->id_str + "|||client-of-alice|product|sandbox|deployment|";
    machine* const checkers[] = {&alice, &server};
    for (machine* checker : checkers) {
        const verdict got = checker->verify(id, token.c_str());
        CHECK(got.result == EOS_EResult::EOS_Success);
        CHECK((got.user == id));
        CHECK(got.account);
        CHECK(got.account_type == EOS_EExternalAccountType::EOS_EAT_EPIC);
        CHECK(got.texts == texts);
    }

    EOS_ProductUserId other = server.login(EOS_EExternalCredentialType::EOS_ECT_EPIC);
    CHECK(alice.copy(other, token) == EOS_EResult::EOS_NotFound);
    const verdict refused = server.verify(other, token.c_str());
    CHECK(refused.result == EOS_EResult::EOS_Connect_InvalidToken);
    CHECK((refused.user == 0));
    CHECK(refused.texts == "null|null|null|null|null|null|null|");

    EOS_Connect_LogoutOptions logout = {};
    logout.ApiVersion = EOS_CONNECT_LOGOUT_API_LATEST;
    logout.LocalUserId = id;
    alice.connect.logout(&logout, 0, on_logout);
    CHECK(alice.copy(id, token) == EOS_EResult::EOS_NotFound);
}

TEST_CASE("an id token of a device id login names no account") {
    machine alice;
    std::string token;
    EOS_ProductUserId id =
        alice.login(EOS_EExternalCredentialType::EOS_ECT_DEVICEID_ACCESS_TOKEN);
    REQUIRE(alice.copy(id, token) == EOS_EResult::EOS_Success);
    verdict got = alice.verify(id, token.c_str());
    CHECK(got.result == EOS_EResult::EOS_Success);
    CHECK_FALSE(got.account);
    CHECK(got.texts == "|||client|product|sandbox|deployment|");

    alice.login(EOS_EExternalCredentialType::EOS_ECT_EPIC);
    REQUIRE(alice.copy(id, token) == EOS_EResult::EOS_Success);
    CHECK(alice.verify(id, token.c_str()).account);
}

TEST_CASE("Connect tells an expired id token from a bad one") {
    machine alice;
    id_token_claims claims = title_claims();
    claims.issued_at = static_cast<i64>(std::chrono::system_clock::to_time_t(
                           std::chrono::system_clock::now())) - id_token_lifetime_seconds + 60;
    EOS_ProductUserId id =
        id_registry::instance().get_product_user_id(alice.settings.product_user_id());
    CHECK(alice.verify(id, make_id_token(alice.settings.profile(), claims).c_str()).result ==
          EOS_EResult::EOS_Success);
    claims.issued_at -= 60;
    CHECK(alice.verify(id, make_id_token(alice.settings.profile(), claims).c_str()).result ==
          EOS_EResult::EOS_Connect_AuthExpired);
    CHECK(alice.verify(id, "").result == EOS_EResult::EOS_Connect_InvalidToken);
}

TEST_CASE("Connect refuses id token calls with bad arguments") {
    machine alice;
    EOS_ProductUserId id = alice.login(EOS_EExternalCredentialType::EOS_ECT_EPIC);
    std::string token;
    REQUIRE(alice.copy(id, token) == EOS_EResult::EOS_Success);

    EOS_Connect_CopyIdTokenOptions copy = {};
    copy.ApiVersion = EOS_CONNECT_COPYIDTOKEN_API_LATEST;
    copy.LocalUserId = id;
    EOS_Connect_IdToken* out = 0;
    CHECK(alice.connect.copy_id_token(&copy, 0) == EOS_EResult::EOS_InvalidParameters);
    CHECK(alice.connect.copy_id_token(0, &out) == EOS_EResult::EOS_InvalidParameters);
    copy.ApiVersion = EOS_CONNECT_COPYIDTOKEN_API_LATEST + 1;
    CHECK(alice.connect.copy_id_token(&copy, &out) == EOS_EResult::EOS_InvalidParameters);

    EOS_Connect_IdToken id_token = {};
    id_token.ApiVersion = EOS_CONNECT_IDTOKEN_API_LATEST;
    id_token.ProductUserId = id;
    id_token.JsonWebToken = token.c_str();
    EOS_Connect_VerifyIdTokenOptions options = {};
    options.ApiVersion = EOS_CONNECT_VERIFYIDTOKEN_API_LATEST;
    CHECK(alice.verify(0).result == EOS_EResult::EOS_InvalidParameters);
    CHECK(alice.verify(&options).result == EOS_EResult::EOS_InvalidParameters);
    options.IdToken = &id_token;
    CHECK(alice.verify(&options).result == EOS_EResult::EOS_Success);
    options.ApiVersion = EOS_CONNECT_VERIFYIDTOKEN_API_LATEST + 1;
    CHECK(alice.verify(&options).result == EOS_EResult::EOS_IncompatibleVersion);
    options.ApiVersion = EOS_CONNECT_VERIFYIDTOKEN_API_LATEST;
    id_token.ApiVersion = 0;
    CHECK(alice.verify(&options).result == EOS_EResult::EOS_IncompatibleVersion);

    CHECK(alice.verify(id, 0).result == EOS_EResult::EOS_InvalidParameters);
    CHECK(alice.verify(0, token.c_str()).result == EOS_EResult::EOS_InvalidParameters);
    CHECK(alice.verify(reinterpret_cast<EOS_ProductUserId>(&options), token.c_str()).result ==
          EOS_EResult::EOS_InvalidParameters);
}

TEST_CASE("an id token copy lives until the game releases it") {
    const std::size_t before = connect_id_token_count_for_testing();
    EOS_Connect_IdToken* out = 0;
    std::string id;
    {
        machine alice;
        EOS_Connect_CopyIdTokenOptions options = {};
        options.ApiVersion = EOS_CONNECT_COPYIDTOKEN_API_LATEST;
        options.LocalUserId = alice.login(EOS_EExternalCredentialType::EOS_ECT_EPIC);
        REQUIRE(alice.connect.copy_id_token(&options, &out) == EOS_EResult::EOS_Success);
        id = alice.settings.product_user_id();
    }
    CHECK(connect_id_token_count_for_testing() == before + 1);
    id_token_claims claims = title_claims();
    CHECK(check_id_token(out->JsonWebToken, id, out->ApiVersion, claims) == id_token_state::valid);
    release_connect_id_token(out);
    CHECK(connect_id_token_count_for_testing() == before);
    release_connect_id_token(out);
    release_connect_id_token(0);
    CHECK(connect_id_token_count_for_testing() == before);
}
