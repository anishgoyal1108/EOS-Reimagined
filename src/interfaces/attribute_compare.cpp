#include "interfaces/attribute_compare.h"

#include <string>

namespace eosr {

bool compare_attribute(const session_attribute& mine, const session_attribute& theirs, i32 op,
                       bool unknown_op_matches) {
    if (mine.value_type != theirs.value_type) {
        return false; // a type mismatch is not a comparison, it is a different question
    }
    switch (mine.value_type) {
        case attribute_bool:
            return compare_ordered<i64>(mine.as_bool ? 1 : 0, theirs.as_bool ? 1 : 0, op,
                                        unknown_op_matches);
        case attribute_int64:
            return compare_ordered<i64>(mine.as_int64, theirs.as_int64, op, unknown_op_matches);
        case attribute_double:
            return compare_ordered<f64>(mine.as_double, theirs.as_double, op, unknown_op_matches);
        default:
            return compare_ordered<std::string>(mine.as_string, theirs.as_string, op,
                                                unknown_op_matches);
    }
}

} // namespace eosr
