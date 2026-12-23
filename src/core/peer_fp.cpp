#include "core/peer_fp.h"

#include <vector>

#include "common/crypto.h"
#include "common/types.h"

namespace eosr {

namespace {

const char* const peer_domain = "eosr-trace-peer-v1"; // 18 bytes, the domain separator
const std::size_t product_user_id_len = 32;           // 32 lowercase-hex characters
const std::size_t fingerprint_bytes = 8;              // first 8 digest bytes -> 16 hex characters

} // namespace

std::string peer_fingerprint(const std::string& product_user_id) {
    if (!is_lower_hex(product_user_id, product_user_id_len)) {
        return std::string();
    }
    // Both parts have a fixed length, so they need no separator.
    std::string input(peer_domain);
    input += product_user_id;

    const std::vector<u8> digest = sha256(reinterpret_cast<const u8*>(input.data()), input.size());
    return to_hex(digest.data(), fingerprint_bytes);
}

} // namespace eosr
