#ifndef EOSR_INTERFACES_ATTRIBUTE_COMPARE_H
#define EOSR_INTERFACES_ATTRIBUTE_COMPARE_H

#include <algorithm>
#include <cstddef>
#include <string>
#include <vector>

#include "eos_common.h"

#include "common/types.h"
#include "net/messages.h"

namespace eosr {

inline bool is_special_op(i32 op) {
    return op >= static_cast<i32>(EOS_EComparisonOp::EOS_CO_DISTANCE) &&
           op <= static_cast<i32>(EOS_EComparisonOp::EOS_CO_SIZE);
}

// A type that a special operator has no meaning for does not match.
bool compare_special(bool mine, bool theirs, i32 op, u64& search_steps);
bool compare_special(i64 mine, i64 theirs, i32 op, u64& search_steps);
bool compare_special(f64 mine, f64 theirs, i32 op, u64& search_steps);
bool compare_special(const std::string& mine, const std::string& theirs, i32 op, u64& search_steps);

// `unknown_op_matches` answers for a number that EOS_EComparisonOp does not name.
template <class value_type>
bool compare_ordered(const value_type& mine, const value_type& theirs, i32 op,
                     bool unknown_op_matches, u64& search_steps) {
    switch (op) {
        case 0: return mine == theirs;  // EOS_CO_EQUAL
        case 1: return mine != theirs;  // EOS_CO_NOTEQUAL
        case 2: return mine > theirs;   // EOS_CO_GREATERTHAN
        case 3: return mine >= theirs;  // EOS_CO_GREATERTHANOREQUAL
        case 4: return mine < theirs;   // EOS_CO_LESSTHAN
        case 5: return mine <= theirs;  // EOS_CO_LESSTHANOREQUAL
        default:
            return is_special_op(op) ? compare_special(mine, theirs, op, search_steps)
                                     : unknown_op_matches;
    }
}

// Equality on a key that names a minimum count means "at least".
inline i32 minimum_op(i32 op) {
    return op == static_cast<i32>(EOS_EComparisonOp::EOS_CO_EQUAL)
               ? static_cast<i32>(EOS_EComparisonOp::EOS_CO_GREATERTHANOREQUAL) : op;
}

bool compare_attribute(const session_attribute& mine, const session_attribute& theirs, i32 op,
                       bool unknown_op_matches, u64& search_steps);

// For the game that set the parameter; another machine cannot fill the log with its patterns.
void warn_of_refused_pattern(const search_parameter& parameter);

// EOS_CO_DISTANCE filters nothing: it orders the results.
bool prefers_distance(const std::vector<search_parameter>& parameters);

// The first distance decides, and each later one breaks a tie.
bool is_nearer(const std::vector<session_attribute>& a, const std::vector<session_attribute>& b,
               const std::vector<search_parameter>& parameters);

template <class infos_type>
void keep_nearest(std::vector<infos_type>& found, const std::vector<search_parameter>& parameters,
                  std::size_t maximum) {
    std::stable_sort(found.begin(), found.end(), [&](const infos_type& a, const infos_type& b) {
        return is_nearer(a.attributes, b.attributes, parameters);
    });
    if (found.size() > maximum) {
        found.resize(maximum);
    }
}

} // namespace eosr

#endif
