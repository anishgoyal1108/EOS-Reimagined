#ifndef EOSR_INTERFACES_ATTRIBUTE_COMPARE_H
#define EOSR_INTERFACES_ATTRIBUTE_COMPARE_H

#include "eos_common.h"

#include "common/types.h"
#include "net/messages.h"

namespace eosr {

// `unknown_op_matches` answers for the operators nobody implements: distance, any-of, contains.
template <class value_type>
bool compare_ordered(const value_type& mine, const value_type& theirs, i32 op,
                     bool unknown_op_matches) {
    switch (op) {
        case 0: return mine == theirs;  // EOS_CO_EQUAL
        case 1: return mine != theirs;  // EOS_CO_NOTEQUAL
        case 2: return mine > theirs;   // EOS_CO_GREATERTHAN
        case 3: return mine >= theirs;  // EOS_CO_GREATERTHANOREQUAL
        case 4: return mine < theirs;   // EOS_CO_LESSTHAN
        case 5: return mine <= theirs;  // EOS_CO_LESSTHANOREQUAL
        default: return unknown_op_matches;
    }
}

// Equality on a key that names a minimum count means "at least".
inline i32 minimum_op(i32 op) {
    return op == static_cast<i32>(EOS_EComparisonOp::EOS_CO_EQUAL)
               ? static_cast<i32>(EOS_EComparisonOp::EOS_CO_GREATERTHANOREQUAL) : op;
}

bool compare_attribute(const session_attribute& mine, const session_attribute& theirs, i32 op,
                       bool unknown_op_matches);

} // namespace eosr

#endif
