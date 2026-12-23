#ifndef EOSR_CORE_IDENTITY_H
#define EOSR_CORE_IDENTITY_H

#include <cstddef>
#include <string>

#include "common/crypto.h"
#include "common/types.h"
#include "platform/paths.h"

namespace eosr {

// A profile is an X25519 keypair, so its secret half is one X25519 secret key.
constexpr std::size_t profile_key_len = 32;

// As many as there are discovery slots, so an instance with a port always finds a profile too.
constexpr int max_local_profiles = 10;

// The router derives these from the key a peer proved, so a claimed id is never believed.
std::string derive_epic_account_id(const u8 public_key[profile_key_len]);
std::string derive_product_user_id(const u8 public_key[profile_key_len],
                                   const std::string& product_id, const std::string& sandbox_id,
                                   const std::string& deployment_id);

// Each local copy of a game takes a slot of its own: with one shared id they would never meet.
class identity {
public:
    identity();
    ~identity();

    identity(const identity&) = delete;
    identity& operator=(const identity&) = delete;

    // False when no slot is free or no profile can be read or written; the key in memory then stays.
    bool load_or_create(const std::string& directory);

    // A key that is stored nowhere, for an instance without a writable directory.
    bool generate_ephemeral();
    bool adopt_key(const u8 secret[profile_key_len]);

    // One profile is another product user in each game, as in EOS; the epic account id stays the same.
    void bind_product(const std::string& product_id, const std::string& sandbox_id,
                      const std::string& deployment_id);

    bool has_key() const { return has_key_; }
    // False when the identity lasts only for this run because nothing could be written to disk.
    bool is_persistent() const { return persistent_; }

    const u8* secret_key() const { return secret_; }
    const u8* public_key() const { return public_; }

    // False when there is no key or no system random source.
    bool sign(const std::string& message, u8 out_signature[xeddsa_signature_len]) const;

    const std::string& epic_account_id() const { return epic_account_id_; }
    const std::string& product_user_id() const { return product_user_id_; }

    // 64 lowercase hex characters; whoever holds them is this player.
    std::string export_key() const;
    bool import_key(const std::string& hex);

private:
    void rederive();

    u8 secret_[profile_key_len];
    u8 public_[profile_key_len];
    bool has_key_;
    bool persistent_;
    platform::file_lock slot_;

    std::string product_id_;
    std::string sandbox_id_;
    std::string deployment_id_;
    std::string epic_account_id_;
    std::string product_user_id_;
};

} // namespace eosr

#endif
