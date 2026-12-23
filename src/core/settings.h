#ifndef EOSR_CORE_SETTINGS_H
#define EOSR_CORE_SETTINGS_H

#include <string>

#include "eos_types.h"

#include "common/types.h"
#include "core/identity.h"

namespace eosr {

// Starts with an ephemeral key; the platform replaces it with the profile on disk. The username names nobody.
class sdk_settings {
public:
    sdk_settings();

    // A null pointer is ignored, and a null option string counts as empty.
    void apply_platform_options(const EOS_Platform_Options* options);

    // False when there is no profile to take; the ephemeral key then stays.
    bool load_identity(const std::string& directory);

    void set_username(const std::string& username);

    // No service hears of these, but a game reads back what it set.
    void set_override_country(const std::string& country) { override_country_ = country; }
    void set_override_locale(const std::string& locale) { override_locale_ = locale; }

    const std::string& username() const { return username_; }
    // The same profile gives the same ids on every run.
    const std::string& epic_account_id() const { return identity_.epic_account_id(); }
    const std::string& product_user_id() const { return identity_.product_user_id(); }

    // The profile itself, for the handshake: it needs the secret key to prove this identity.
    identity& profile() { return identity_; }
    const identity& profile() const { return identity_; }

    const std::string& product_id() const { return product_id_; }
    const std::string& sandbox_id() const { return sandbox_id_; }
    const std::string& deployment_id() const { return deployment_id_; }
    const std::string& client_id() const { return client_id_; }
    const std::string& client_secret() const { return client_secret_; }
    const std::string& encryption_key() const { return encryption_key_; }
    const std::string& cache_directory() const { return cache_directory_; }
    const std::string& override_country() const { return override_country_; }
    const std::string& override_locale() const { return override_locale_; }
    bool is_server() const { return is_server_; }
    u64 flags() const { return flags_; }
    u32 tick_budget_ms() const { return tick_budget_ms_; }

private:
    void clear_platform_options();

    identity identity_;
    std::string username_;

    std::string product_id_;
    std::string sandbox_id_;
    std::string deployment_id_;
    std::string client_id_;
    std::string client_secret_;
    std::string encryption_key_;
    std::string cache_directory_;
    std::string override_country_;
    std::string override_locale_;
    bool is_server_;
    u64 flags_;
    u32 tick_budget_ms_;
};

} // namespace eosr

#endif
