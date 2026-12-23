#ifndef EOSR_CORE_PEER_FP_H
#define EOSR_CORE_PEER_FP_H

#include <string>

namespace eosr {

// Two traces give a peer the same 16 hex characters without naming it; empty for anything but a 32-hex id.
std::string peer_fingerprint(const std::string& product_user_id);

} // namespace eosr

#endif
