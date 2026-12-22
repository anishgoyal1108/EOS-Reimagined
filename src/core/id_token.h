#ifndef EOSR_CORE_ID_TOKEN_H
#define EOSR_CORE_ID_TOKEN_H

#include <cstddef>
#include <string>

#include "common/types.h"

namespace eosr {

class identity;

constexpr std::size_t max_id_token_length = 4096;
// Longer than Epic's hour: LAN machines share no clock.
constexpr i64 id_token_lifetime_seconds = 24 * 60 * 60;

struct id_token_claims {
    std::string client_id;
    std::string product_id;
    std::string sandbox_id;
    std::string deployment_id;
    bool has_account = false;
    i64 issued_at = 0;
};

enum class id_token_state { valid, expired, invalid };

// A JWT signed with the profile key; empty when it would be too long or cannot be signed.
std::string make_id_token(const identity& signer, const id_token_claims& claims);

// Checks `token` for this player and the title in `claims`, which then hold what a genuine token says.
id_token_state check_id_token(const char* token, const std::string& product_user_id, i64 now,
                              id_token_claims& claims);

} // namespace eosr

#endif
