#include "doctest.h"

#include <chrono>
#include <string>
#include <vector>

#include "interfaces/regex_match.h"
#include "regex_cases.h"

using namespace eosr;

namespace {

bool matches(const std::string& pattern, const std::string& text) {
    u64 steps = search_steps_per_tick;
    return regex_match(pattern, text, steps);
}

// With steps enough for the largest pattern.
bool fits(const std::string& pattern, const std::string& text) {
    u64 steps = 100 * search_steps_per_tick;
    return regex_match(pattern, text, steps);
}

std::string repeated(const std::string& piece, std::size_t count) {
    std::string all;
    for (std::size_t i = 0; i < count; ++i) {
        all += piece;
    }
    return all;
}

} // namespace

TEST_CASE("a pattern matches what its constructs say") {
    for (const test::regex_case& one : test::regex_cases()) {
        CAPTURE(one.pattern);
        CAPTURE(one.text);
        CHECK(regex_refusal(one.pattern) == nullptr);
        CHECK(matches(one.pattern, one.text) == one.matches);
    }
}

TEST_CASE("a pattern with a construct that is not supported matches nothing") {
    for (const std::string& pattern : test::refused_patterns()) {
        CAPTURE(pattern);
        CHECK(regex_refusal(pattern) != nullptr);
        CHECK_FALSE(matches(pattern, "a"));
        CHECK_FALSE(matches(pattern, pattern));
    }
}

TEST_CASE("a zero byte in a pattern is a character like any other") {
    const std::string zero(1, '\0');
    CHECK(matches("[[" + zero + "]", zero));
    CHECK(matches("^a" + zero + "+$", "a" + zero + zero));
    CHECK_FALSE(matches("a" + zero + "b", "ab"));
    CHECK(regex_refusal("\\" + zero) != nullptr);
}

TEST_CASE("a pattern of 512 bytes is taken and a longer one is not") {
    const std::string longest(512, 'a');
    CHECK(matches(longest, longest));
    CHECK(regex_refusal(longest + "a") != nullptr);
    CHECK_FALSE(matches(longest + "a", longest + "a"));
}

TEST_CASE("a pattern has at most a thousand parts with its repeats written out") {
    CHECK(fits("a{1000}", std::string(1000, 'a')));
    CHECK_FALSE(fits("a{1000}", std::string(999, 'a')));
    CHECK(fits("(a{10}){100}", std::string(1000, 'a')));
    CHECK(fits("a{998}b?", std::string(998, 'a')));
    for (const char* pattern : {"a{1001}", "a{1000}b", "a{1000,}", "(a{10}){101}", "a{0,501}",
                                "a{4294967297}",
                                "(((a?){99}){99}){99}", "(a{1000}b){0}", "a{999}b?", "a{999}|b"}) {
        CAPTURE(pattern);
        CHECK(regex_refusal(pattern) != nullptr);
        CHECK_FALSE(fits(pattern, std::string(8000, 'a')));
    }
}

TEST_CASE("a pattern of brackets alone is read without going deep") {
    CHECK(matches(repeated("(", 255) + "a" + repeated(")", 255), "a"));
    CHECK(regex_refusal(std::string(512, '(')) != nullptr);
    CHECK(regex_refusal(std::string(1000000, '(')) != nullptr);
    CHECK_FALSE(matches(repeated("(?:", 170), "a"));
}

TEST_CASE("a text of 8192 bytes is searched to its end and a longer one is not") {
    const std::string longest = std::string(8191, 'a') + "b";
    CHECK(matches("b$", longest));
    CHECK_FALSE(matches("b$", "a" + longest));
}

TEST_CASE("the steps of a tick end every comparison") {
    u64 steps = search_steps_per_tick;
    CHECK(regex_match("^coop$", "coop", steps));
    const u64 used = search_steps_per_tick - steps;
    CHECK(used > 0);
    CHECK(used < 200);

    steps = used + 1;
    CHECK(regex_match("^coop$", "coop", steps));
    CHECK(steps == 1);
    CHECK_FALSE(regex_match("^coop$", "coop", steps));
    CHECK(steps == 0);
    for (u64 fewer = 1; fewer < used; ++fewer) {
        steps = fewer;
        CHECK_FALSE(regex_match("^coop$", "coop", steps));
        CHECK(steps == 0);
    }

    steps = search_steps_per_tick;
    CHECK_FALSE(regex_match("a{1001}", "a", steps));
    CHECK(search_steps_per_tick - steps > 1000);
}

TEST_CASE("reading a pattern takes steps and stops at the ceiling") {
    u64 steps = search_steps_per_tick;
    CHECK_FALSE(regex_match(std::string(511, 'a') + "(", "a", steps));
    CHECK(search_steps_per_tick - steps > 4000);
    steps = search_steps_per_tick;
    CHECK_FALSE(regex_match("(a{999}){1000}", "a", steps));
    CHECK(search_steps_per_tick - steps < 10000);
}

TEST_CASE("no pattern holds a comparison for long") {
    const std::string letters = std::string(8191, 'a') + "!";
    std::string classes = "([";
    for (char c = '!'; c < 'Z'; c = static_cast<char>(c + 2)) {
        classes += c == '[' || c == ']' || c == '-' ? '!' : c;
    }
    const std::vector<std::string> hostile = {
        "(a+)+$", "(a|aa)+$", "(a*)*x", "(.*)*x$", "(a?){300}a{300}$", "((a?){30}){10}x",
        "(a?a?){200}x",
        "(((a*)*)*)*x", "(.{0,30}){10}y", ".*.*.*.*.*.*.*.*x", classes + "]?){400}x",
        "([\xc3\xa9-\xc3\xaf" "b]|a?){150}x",
    };
    for (const std::string& pattern : hostile) {
        CAPTURE(pattern);
        CHECK(regex_refusal(pattern) == nullptr);
        const auto start = std::chrono::steady_clock::now();
        CHECK_FALSE(matches(pattern, letters));
        CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(1));
    }
}
