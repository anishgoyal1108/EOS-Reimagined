#ifndef EOSR_INTERFACES_REGEX_MATCH_H
#define EOSR_INTERFACES_REGEX_MATCH_H

#include <cstddef>
#include <string>

#include "common/types.h"

namespace eosr {

constexpr std::size_t max_regex_length = 512; // bytes
constexpr u32 max_regex_parts = 1000; // characters, classes, anchors and jumps, with every repeat written out

// What the text searches of other machines may take of one Tick, a few milliseconds in all.
constexpr u64 search_steps_per_tick = 1000000;

// False, with none left, once the steps do not suffice.
bool spend(u64& steps, u64 count);

// Why a search takes no such pattern, or null.
const char* regex_refusal(const std::string& pattern);

// Whether the pattern matches a part of the text; false once `steps`, which it counts down, is used up.
bool regex_match(const std::string& pattern, const std::string& text, u64& steps);

} // namespace eosr

#endif
