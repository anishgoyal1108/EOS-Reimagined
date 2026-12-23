#include "interfaces/attribute_compare.h"

#include <cmath>
#include <limits>
#include <string>

#include "common/log.h"
#include "interfaces/regex_match.h"

namespace eosr {

namespace {

const i32 distance_op = static_cast<i32>(EOS_EComparisonOp::EOS_CO_DISTANCE);
const u64 bytes_per_step = 16; // read in about the time that a pattern takes for one step

// Unsigned, because the two ends of the range are further apart than an i64 can say.
u64 distance(i64 a, i64 b) {
    return a > b ? static_cast<u64>(a) - static_cast<u64>(b)
                 : static_cast<u64>(b) - static_cast<u64>(a);
}

// Not a number comes last, or the sort would have no order to go by.
f64 distance(f64 a, f64 b) {
    if (a == b) {
        return 0.0;
    }
    const f64 apart = std::fabs(a - b);
    return std::isnan(apart) ? std::numeric_limits<f64>::infinity() : apart;
}

const session_attribute* find_comparable(const std::vector<session_attribute>& attributes,
                                         const session_attribute& wanted) {
    for (const session_attribute& attribute : attributes) {
        if (attribute.key == wanted.key) {
            return attribute.value_type == wanted.value_type ? &attribute : 0;
        }
    }
    return 0;
}

// Items stand between semicolons and are taken as they are, spaces included.
bool list_has(const std::string& list, const std::string& item, u64& steps) {
    if (!spend(steps, 1 + list.size() / bytes_per_step)) {
        return false;
    }
    std::size_t start = 0;
    while (spend(steps, 1)) {
        const std::size_t end = list.find(';', start);
        if (list.compare(start, end - start, item) == 0) {
            return true;
        }
        if (end == std::string::npos) {
            return false;
        }
        start = end + 1;
    }
    return false;
}

// By hand, because std::string::find can take the product of both lengths and cannot be stopped.
bool has_part(const std::string& text, const std::string& part, u64& steps) {
    if (!spend(steps, 1 + text.size() / bytes_per_step)) {
        return false;
    }
    if (part.empty()) {
        return true;
    }
    for (std::size_t at = text.find(part[0]);
         at != std::string::npos && text.size() - at >= part.size(); at = text.find(part[0], at + 1)) {
        if (!spend(steps, 1 + part.size() / bytes_per_step)) {
            return false;
        }
        if (text.compare(at, part.size(), part) == 0) {
            return true;
        }
    }
    return false;
}

} // namespace

bool compare_special(bool, bool, i32, u64&) {
    return false;
}

bool compare_special(i64, i64, i32 op, u64&) {
    return op == distance_op;
}

bool compare_special(f64, f64, i32 op, u64&) {
    return op == distance_op;
}

bool compare_special(const std::string& mine, const std::string& theirs, i32 op, u64& search_steps) {
    // A list that the steps do not suffice for is neither found nor ruled out.
    switch (static_cast<EOS_EComparisonOp>(op)) {
        case EOS_EComparisonOp::EOS_CO_ANYOF:
            return list_has(theirs, mine, search_steps);
        case EOS_EComparisonOp::EOS_CO_NOTANYOF:
            return !list_has(theirs, mine, search_steps) && search_steps != 0;
        case EOS_EComparisonOp::EOS_CO_ONEOF:
            return list_has(mine, theirs, search_steps);
        case EOS_EComparisonOp::EOS_CO_NOTONEOF:
            return !list_has(mine, theirs, search_steps) && search_steps != 0;
        case EOS_EComparisonOp::EOS_CO_CONTAINS:
            return has_part(mine, theirs, search_steps);
        case EOS_EComparisonOp::EOS_CO_REGEXMATCH:
            return regex_match(theirs, mine, search_steps);
        case EOS_EComparisonOp::EOS_CO_SIZE:
            return mine.size() == theirs.size();
        default:
            return false;
    }
}

bool compare_attribute(const session_attribute& mine, const session_attribute& theirs, i32 op,
                       bool unknown_op_matches, u64& search_steps) {
    if (mine.value_type != theirs.value_type) {
        return false; // a type mismatch is not a comparison, it is a different question
    }
    switch (mine.value_type) {
        case attribute_bool:
            return compare_ordered<bool>(mine.as_bool, theirs.as_bool, op, unknown_op_matches,
                                         search_steps);
        case attribute_int64:
            return compare_ordered<i64>(mine.as_int64, theirs.as_int64, op, unknown_op_matches,
                                        search_steps);
        case attribute_double:
            return compare_ordered<f64>(mine.as_double, theirs.as_double, op, unknown_op_matches,
                                        search_steps);
        default:
            return compare_ordered<std::string>(mine.as_string, theirs.as_string, op,
                                                unknown_op_matches, search_steps);
    }
}

void warn_of_refused_pattern(const search_parameter& parameter) {
    if (parameter.comparison_op != static_cast<i32>(EOS_EComparisonOp::EOS_CO_REGEXMATCH)) {
        return;
    }
    const char* const reason = regex_refusal(parameter.attribute.as_string);
    if (reason != 0) {
        log_warn(std::string("search: a pattern matches nothing, because ") + reason);
    }
}

bool prefers_distance(const std::vector<search_parameter>& parameters) {
    for (const search_parameter& parameter : parameters) {
        if (parameter.comparison_op == distance_op) {
            return true;
        }
    }
    return false;
}

bool is_nearer(const std::vector<session_attribute>& a, const std::vector<session_attribute>& b,
               const std::vector<search_parameter>& parameters) {
    for (const search_parameter& parameter : parameters) {
        if (parameter.comparison_op != distance_op) {
            continue;
        }
        const session_attribute& wanted = parameter.attribute;
        const session_attribute* first = find_comparable(a, wanted);
        const session_attribute* second = find_comparable(b, wanted);
        if (first == 0 || second == 0) {
            if (first != second) {
                return first != 0;
            }
            continue;
        }
        if (wanted.value_type == attribute_int64) {
            const u64 mine = distance(first->as_int64, wanted.as_int64);
            const u64 theirs = distance(second->as_int64, wanted.as_int64);
            if (mine != theirs) {
                return mine < theirs;
            }
        } else if (wanted.value_type == attribute_double) {
            const f64 mine = distance(first->as_double, wanted.as_double);
            const f64 theirs = distance(second->as_double, wanted.as_double);
            if (mine != theirs) {
                return mine < theirs;
            }
        }
    }
    return false;
}

} // namespace eosr
