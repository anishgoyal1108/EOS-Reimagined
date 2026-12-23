#include "core/identity.h"

#include <cstring>
#include <sstream>
#include <vector>

#include "common/crypto.h"
#include "common/log.h"
#include "platform/rng.h"

namespace eosr {

namespace {

// The 32 hex characters of an EOS id are the first half of a SHA-256 digest.
const std::size_t id_bytes = 16;

const std::size_t max_profile_bytes = 64 * 1024;

// They keep the three hashes of one key apart; a change to a derivation raises its suffix.
const char* const profile_domain = "eosr-profile-v1";
const char* const eaid_domain = "eosr-eaid-v1";
const char* const puid_domain = "eosr-puid-v1";

const char* const profile_comment =
    "# EOS Reimagined profile. This key is your identity: keep it secret, and back it up -- there\n"
    "# is nobody who can reissue it. Copy this file to another machine to be the same player there.";

bool hex_digit(char character, int& value) {
    if (character >= '0' && character <= '9') {
        value = character - '0';
    } else if (character >= 'a' && character <= 'f') {
        value = 10 + (character - 'a');
    } else if (character >= 'A' && character <= 'F') {
        value = 10 + (character - 'A');
    } else {
        return false;
    }
    return true;
}

bool from_hex(const std::string& text, u8* out, std::size_t len) {
    if (text.size() != len * 2) {
        return false;
    }
    for (std::size_t i = 0; i < len; i++) {
        int high = 0;
        int low = 0;
        if (!hex_digit(text[i * 2], high) || !hex_digit(text[i * 2 + 1], low)) {
            return false;
        }
        out[i] = static_cast<u8>((high << 4) | low);
    }
    return true;
}

// The one hash of the static key that both ids hang off.
std::vector<u8> profile_hash(const u8* public_key) {
    canonical_encoder encoder;
    encoder.field(profile_domain).field(public_key, profile_key_len);
    return sha256(encoder.data().data(), encoder.data().size());
}

std::string id_from(const canonical_encoder& encoder) {
    const std::vector<u8> digest = sha256(encoder.data().data(), encoder.data().size());
    return to_hex(digest.data(), id_bytes);
}

std::string profile_path(const std::string& directory, int slot, const char* extension) {
    // Slot zero is the ordinary single instance; the others are for more copies of the game on this machine.
    std::string name = "profile";
    if (slot != 0) {
        name += "-";
        name += static_cast<char>('0' + slot);
    }
    return directory + "/" + name + extension;
}

// `kept` says that a file is there which we could not read, so it may still hold a key.
bool read_profile(const std::string& path, u8* secret, bool& kept) {
    std::string text;
    const platform::file_read read = platform::read_file_capped(path, max_profile_bytes, text);
    kept = read == platform::file_read::unreadable || read == platform::file_read::too_large;
    if (read != platform::file_read::ok) {
        return false;
    }
    std::istringstream file(text);
    std::string line;
    while (std::getline(file, line)) {
        // Comments and CRLF are allowed, so a profile survives being edited or carried between systems.
        while (!line.empty() && (line[line.size() - 1] == '\r' || line[line.size() - 1] == ' ')) {
            line.erase(line.size() - 1);
        }
        const std::string prefix = "key ";
        if (line.empty() || line[0] == '#' || line.compare(0, prefix.size(), prefix) != 0) {
            continue;
        }
        return from_hex(line.substr(prefix.size()), secret, profile_key_len);
    }
    return false;
}

bool write_profile(const std::string& path, const u8* secret) {
    std::string text = profile_comment;
    text += "\nkey ";
    text += to_hex(secret, profile_key_len);
    text += "\n";
    return platform::write_private_file(path, text);
}

} // namespace

std::string derive_epic_account_id(const u8 public_key[profile_key_len]) {
    const std::vector<u8> profile = profile_hash(public_key);
    canonical_encoder encoder;
    encoder.field(eaid_domain).field(profile.data(), profile.size());
    return id_from(encoder);
}

std::string derive_product_user_id(const u8 public_key[profile_key_len],
                                   const std::string& product_id, const std::string& sandbox_id,
                                   const std::string& deployment_id) {
    const std::vector<u8> profile = profile_hash(public_key);
    canonical_encoder encoder;
    encoder.field(puid_domain)
        .field(profile.data(), profile.size())
        .field(product_id)
        .field(sandbox_id)
        .field(deployment_id);
    return id_from(encoder);
}

identity::identity() : has_key_(false), persistent_(false) {
    std::memset(secret_, 0, sizeof(secret_));
    std::memset(public_, 0, sizeof(public_));
}

identity::~identity() {
    secure_wipe(secret_, sizeof(secret_));
}

bool identity::adopt_key(const u8 secret[profile_key_len]) {
    // An all-zero secret would give every instance the same identity, so a zeroed file is no profile.
    u8 bits = 0;
    for (std::size_t i = 0; i < profile_key_len; i++) {
        bits |= secret[i];
    }
    if (bits == 0) {
        return false;
    }
    std::memcpy(secret_, secret, profile_key_len);
    x25519_public_key(public_, secret_);
    has_key_ = true;
    rederive();
    return true;
}

bool identity::generate_ephemeral() {
    u8 secret[profile_key_len] = {0};
    const bool ok = platform::random_bytes(secret, profile_key_len) && adopt_key(secret);
    secure_wipe(secret, sizeof(secret));
    persistent_ = false;
    return ok;
}

bool identity::load_or_create(const std::string& directory) {
    if (directory.empty() || !platform::make_directories(directory)) {
        return false;
    }
    for (int slot = 0; slot < max_local_profiles; slot++) {
        // Another local copy of the game may hold the slot; we take the next one.
        if (!slot_.acquire(profile_path(directory, slot, ".lock"))) {
            continue;
        }
        const std::string key_path = profile_path(directory, slot, ".key");

        u8 secret[profile_key_len] = {0};
        bool kept = false;
        if (read_profile(key_path, secret, kept) && adopt_key(secret)) {
            secure_wipe(secret, sizeof(secret));
            persistent_ = true;
            return true;
        }
        // Kept on disk, so this instance is the same player the next time it runs.
        if (!platform::random_bytes(secret, profile_key_len) || !adopt_key(secret)) {
            secure_wipe(secret, sizeof(secret));
            slot_.release();
            return false;
        }
        persistent_ = !kept && write_profile(key_path, secret);
        secure_wipe(secret, sizeof(secret));
        if (kept) {
            log_warn("identity: the profile could not be read and is left as it is; this identity "
                     "lasts only for this run");
        } else if (!persistent_) {
            log_warn("identity: the profile could not be written; this identity lasts only for "
                     "this run");
        }
        return true;
    }
    return false;
}

void identity::bind_product(const std::string& product_id, const std::string& sandbox_id,
                            const std::string& deployment_id) {
    product_id_ = product_id;
    sandbox_id_ = sandbox_id;
    deployment_id_ = deployment_id;
    rederive();
}

void identity::rederive() {
    if (!has_key_) {
        epic_account_id_.clear();
        product_user_id_.clear();
        return;
    }
    epic_account_id_ = derive_epic_account_id(public_);
    product_user_id_ = derive_product_user_id(public_, product_id_, sandbox_id_, deployment_id_);
}

bool identity::sign(const std::string& message, u8 out_signature[xeddsa_signature_len]) const {
    u8 random[xeddsa_random_len];
    if (!has_key_ || !platform::random_bytes(random, sizeof(random))) {
        return false;
    }
    xeddsa_sign(out_signature, secret_, reinterpret_cast<const u8*>(message.data()), message.size(),
                random);
    secure_wipe(random, sizeof(random));
    return true;
}

std::string identity::export_key() const {
    if (!has_key_) {
        return std::string();
    }
    return to_hex(secret_, profile_key_len);
}

bool identity::import_key(const std::string& hex) {
    u8 secret[profile_key_len] = {0};
    const bool ok = from_hex(hex, secret, profile_key_len) && adopt_key(secret);
    secure_wipe(secret, sizeof(secret));
    if (ok) {
        // The key on disk is still the old one, and the next run loads that.
        persistent_ = false;
    }
    return ok;
}

} // namespace eosr
