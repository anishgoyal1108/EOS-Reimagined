#include "core/id_token.h"

#include <vector>

#include "common/crypto.h"
#include "common/json_writer.h"
#include "core/config_file.h"
#include "core/identity.h"

namespace eosr {

namespace {

// The XEdDSA text's name for its curve25519 form; plain "EdDSA" would promise an Ed25519 key.
const char* const algorithm = "XEd25519";
const char* const issuer = "eosr";
const char* const account_type = "epicgames";

bool read_object(const std::string& part, config_file& out) {
    std::vector<u8> bytes;
    std::string error;
    return base64url_decode(part, bytes) &&
           parse_config_file(std::string(bytes.begin(), bytes.end()), out, error);
}

bool says(const config_file& object, const char* name, const std::string& expected) {
    std::string value;
    return object.get_string(name, value) == lookup::ok && value == expected;
}

} // namespace

std::string make_id_token(const identity& signer, const id_token_claims& claims) {
    json_writer header;
    header.begin_object();
    header.field_string("alg", algorithm);
    header.field_string("typ", "JWT");
    header.field_string("kid", base64url_encode(signer.public_key(), profile_key_len));
    header.end_object();

    json_writer payload;
    payload.begin_object();
    payload.field_string("iss", issuer);
    payload.field_string("sub", signer.product_user_id());
    payload.field_string("aud", claims.client_id);
    payload.field_int("iat", claims.issued_at);
    payload.field_int("exp", claims.issued_at + id_token_lifetime_seconds);
    payload.field_string("pfpid", claims.product_id);
    payload.field_string("pfsid", claims.sandbox_id);
    payload.field_string("pfdid", claims.deployment_id);
    if (claims.has_account) {
        payload.field_string("eat", account_type);
        payload.field_string("eaid", signer.product_user_id());
    }
    payload.end_object();

    const std::string text = base64url_encode(header.str()) + "." + base64url_encode(payload.str());
    u8 signature[xeddsa_signature_len];
    if (!signer.sign(text, signature)) {
        return std::string();
    }
    const std::string token = text + "." + base64url_encode(signature, sizeof(signature));
    return token.size() <= max_id_token_length ? token : std::string();
}

id_token_state check_id_token(const char* token, const std::string& product_user_id, i64 now,
                              id_token_claims& claims) {
    std::string text;
    while (*token != '\0' && text.size() <= max_id_token_length) {
        text += *token++;
    }
    const std::size_t first = text.find('.');
    const std::size_t second = first == std::string::npos ? first : text.find('.', first + 1);
    if (text.size() > max_id_token_length || second == std::string::npos) {
        return id_token_state::invalid;
    }

    config_file header;
    std::string key_text;
    std::vector<u8> key;
    if (!read_object(text.substr(0, first), header) || !says(header, "alg", algorithm) ||
        header.get_string("kid", key_text) != lookup::ok || !base64url_decode(key_text, key) ||
        key.size() != profile_key_len ||
        derive_product_user_id(key.data(), claims.product_id, claims.sandbox_id,
                               claims.deployment_id) != product_user_id) {
        return id_token_state::invalid;
    }

    std::vector<u8> signature;
    if (!base64url_decode(text.substr(second + 1), signature) ||
        signature.size() != xeddsa_signature_len ||
        !xeddsa_check(signature.data(), key.data(), reinterpret_cast<const u8*>(text.data()),
                      second)) {
        return id_token_state::invalid;
    }

    config_file payload;
    id_token_claims read = claims;
    i64 expires_at = 0;
    if (!read_object(text.substr(first + 1, second - first - 1), payload) ||
        !says(payload, "iss", issuer) || !says(payload, "sub", product_user_id) ||
        !says(payload, "pfpid", claims.product_id) || !says(payload, "pfsid", claims.sandbox_id) ||
        !says(payload, "pfdid", claims.deployment_id) ||
        payload.get_string("aud", read.client_id) != lookup::ok ||
        payload.get_int("iat", read.issued_at) != lookup::ok ||
        payload.get_int("exp", expires_at) != lookup::ok) {
        return id_token_state::invalid;
    }
    std::string account;
    read.has_account = payload.get_string("eat", account) != lookup::missing;
    if (read.has_account &&
        (account != account_type || !says(payload, "eaid", product_user_id))) {
        return id_token_state::invalid;
    }
    claims = read;
    return now < expires_at ? id_token_state::valid : id_token_state::expired;
}

} // namespace eosr
