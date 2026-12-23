#ifndef EOSR_PLATFORM_RNG_H
#define EOSR_PLATFORM_RNG_H

#include <cstddef>

#include "common/types.h"

namespace eosr {
namespace platform {

// Also used for keys. False without a source; `out` is then untouched.
bool random_bytes(u8* out, std::size_t len);

} // namespace platform
} // namespace eosr

#endif
