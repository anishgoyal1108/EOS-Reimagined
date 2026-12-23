#ifndef EOSR_INTERFACES_CALLBACK_INFO_H
#define EOSR_INTERFACES_CALLBACK_INFO_H

#include <cstring>
#include <string>

#include "eos_common.h"

#include "common/types.h"

namespace eosr {

// Every EOS async completion info begins with these two fields.
struct common_completion_prefix {
    EOS_EResult result_code;
    void* client_data;
};

inline bool version_ok(i32 version, i32 latest) {
    return version > 0 && version <= latest;
}

// The game reads the copy through a callback struct; free_callback deletes it.
inline const char* duplicate(const std::string& text) {
    char* copy = new char[text.size() + 1];
    std::memcpy(copy, text.c_str(), text.size() + 1);
    return copy;
}

} // namespace eosr

#endif
