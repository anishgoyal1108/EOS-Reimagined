#include "doctest.h"

#include <string>
#include <vector>

#include "interfaces/attribute_compare.h"

using namespace eosr;

namespace {

bool matches(EOS_EComparisonOp op, const std::string& mine, const std::string& theirs, u64& steps) {
    session_attribute stored;
    stored.value_type = attribute_string;
    stored.as_string = mine;
    session_attribute wanted;
    wanted.value_type = attribute_string;
    wanted.as_string = theirs;
    return compare_attribute(stored, wanted, static_cast<i32>(op), false, steps);
}

bool matches(EOS_EComparisonOp op, const std::string& mine, const std::string& theirs) {
    u64 steps = 1000000000;
    return matches(op, mine, theirs, steps);
}

u64 steps_taken(EOS_EComparisonOp op, const std::string& mine, const std::string& theirs) {
    const u64 all = 1000000000;
    u64 steps = all;
    matches(op, mine, theirs, steps);
    return all - steps;
}

// A comparison that matches does so with one step to spare and with no fewer.
void check_fewer_steps(EOS_EComparisonOp op, const std::string& mine, const std::string& theirs) {
    CAPTURE(static_cast<i32>(op));
    const u64 taken = steps_taken(op, mine, theirs);
    REQUIRE(taken > 0);
    REQUIRE(taken < 1000);
    u64 steps = taken + 1;
    CHECK(matches(op, mine, theirs, steps));
    CHECK(steps == 1);
    for (u64 fewer = 0; fewer <= taken; ++fewer) {
        steps = fewer;
        CHECK_FALSE(matches(op, mine, theirs, steps));
        CHECK(steps == 0);
    }
}

} // namespace

TEST_CASE("a comparison finds a part wherever it begins") {
    const EOS_EComparisonOp op = EOS_EComparisonOp::EOS_CO_CONTAINS;
    CHECK(matches(op, "aaab", "aab"));
    CHECK(matches(op, "abab", "bab"));
    CHECK(matches(op, "coop-hard", "coop-hard"));
    CHECK(matches(op, "a b c", "c"));
    CHECK(matches(op, "a", ""));
    CHECK(matches(op, "", ""));
    CHECK_FALSE(matches(op, "", "a"));
    CHECK_FALSE(matches(op, "ab", "abc"));
    CHECK_FALSE(matches(op, "aab", "aba"));
    CHECK_FALSE(matches(op, "abab", "bb"));
    CHECK(matches(op, std::string("a\0b", 3), std::string("\0b", 2)));
    CHECK_FALSE(matches(op, std::string("a\0b", 3), std::string("\0c", 2)));
}

TEST_CASE("a comparison for a part takes steps for the text and for each place it may begin") {
    const EOS_EComparisonOp op = EOS_EComparisonOp::EOS_CO_CONTAINS;
    const std::string letters(8192, 'a');
    CHECK(steps_taken(op, "b", "a") == 1);
    CHECK(steps_taken(op, letters, "") == 1 + 512);
    CHECK(steps_taken(op, letters, "b") == 1 + 512);
    CHECK(steps_taken(op, letters, "a!") == 1 + 512 + 8191);
    CHECK(steps_taken(op, letters, std::string(4096, 'a') + "!") == 1 + 512 + 4096 * (1 + 256));
    CHECK(steps_taken(op, "a", std::string(1000000, 'a')) == 1);
    check_fewer_steps(op, "aaaaaaaaaaaaaaaaaaaaaaaaaab", "aab");
}
