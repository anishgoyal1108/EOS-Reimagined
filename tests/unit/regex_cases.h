#ifndef EOSR_TESTS_REGEX_CASES_H
#define EOSR_TESTS_REGEX_CASES_H

#include <string>
#include <vector>

namespace eosr {
namespace test {

struct regex_case {
    const char* pattern;
    const char* text;
    bool matches;
};

inline const std::vector<regex_case>& regex_cases() {
    static const std::vector<regex_case> cases = {
        // Characters, and a part of the text is enough.
        {"coop", "coop", true},
        {"coop", "a coop game", true},
        {"coop", "Coop", false},
        {"coop", "coo", false},
        {"", "coop", true},
        {"", "", true},
        {"a", "", false},
        {"a*", "", true},
        // Any character but a new line.
        {"c.p", "cap", true},
        {"c.p", "cp", false},
        {"a.b", "a\nb", false},
        {"a.b", "a\rb", true},
        // A character may have several bytes.
        {"^.$", "\xc3\xa9", true},
        {"^..$", "\xc3\xa9", false},
        {"^.$", "\xf0\x9f\x8e\xae", true},
        {"^[\xc3\xa9\xc3\xa8]$", "\xc3\xa8", true},
        {"^[\xc3\xa9\xc3\xa8]$", "\xc3", false},
        {"^[\xce\xb1-\xcf\x89]+$", "\xce\xbb\xcf\x8c\xce\xb3\xce\xbf", false},
        {"^[\xce\xb1-\xcf\x89]+$", "\xce\xbb\xce\xb3\xce\xbf", true},
        {"^[^a]$", "\xe2\x82\xac", true},
        {"\xc3\xa9+$", "\xc3\xa9\xc3\xa9", true},
        {"^..$", "\xc3(", true},
        {"\xc3", "\xc3\xa9", false},
        {"\xc3", "a\xc3", true},
        {"^.$", "\xed\xa0\x80", false},
        {"^.$", "\xc0\x80", false},
        {"^.$", "\xe0\x80\x80", false},
        {"^.$", "\xf0\x80\x80\x80", false},
        {"^.$", "\xf4\x90\x80\x80", false},
        {"^..$", "\xe2\x82", true},
        // Classes.
        {"^[abc]+$", "cab", true},
        {"^[abc]+$", "cad", false},
        {"^[a-c5-7]+$", "b6", true},
        {"^[a-c5-7]+$", "b8", false},
        {"^[^a-c]$", "d", true},
        {"^[^a-c]$", "b", false},
        {"^[^a]$", "\n", true},
        {"^[a-]+$", "-a", true},
        {"^[-a]+$", "-a", true},
        {"^[a-c-e]+$", "b-e", true},
        {"^[a-c-e]+$", "d", false},
        {"^[.*+?(){}|$]+$", ".*+?(){}|$", true},
        {"^[a^]+$", "^a", true},
        {"^[\\]\\-\\\\]+$", "]-\\", true},
        {"^[\\d_]+$", "4_2", true},
        {"^[\\w-]+$", "a-b", true},
        {"^[^\\s]+$", "a b", false},
        {"^[\\D]$", "4", false},
        {"^[\\t-\\r]$", "\n", true},
        {"^[\\d\\D]$", "\n", true},
        {"[^\\d\\D]", "a4", false},
        // Escapes.
        {"^\\d\\d$", "09", true},
        {"^\\d+$", "2024", true},
        {"^\\d+$", "20a4", false},
        {"^\\D$", "4", false},
        {"^\\D$", "a", true},
        {"^\\w+$", "a_Z9", true},
        {"^\\w+$", "a-b", false},
        {"^\\w$", "\xc3\xa9", false},
        {"^\\W$", "-", true},
        {"^\\W$", "_", false},
        {"^\\s+$", " \t\n\r\f\v", true},
        {"^\\s$", "a", false},
        {"^\\S$", " ", false},
        {"^\\S$", "a", true},
        {"^\\t\\n\\r\\f\\v$", "\t\n\r\f\v", true},
        {"^1\\.0$", "1.0", true},
        {"^1\\.0$", "1x0", false},
        {"^\\(\\[\\{\\*\\+\\?\\|\\^\\$\\\\\\/\\ $", "([{*+?|^$\\/ ", true},
        {"^]}$", "]}", true},
        // Anchors stand at the ends of the whole text.
        {"^coop", "coop-hard", true},
        {"^coop", "a coop", false},
        {"hard$", "coop-hard", true},
        {"hard$", "hard-coop", false},
        {"^coop$", "coop", true},
        {"^coop$", "coop\n", false},
        {"^b", "a\nb", false},
        {"a$", "a\nb", false},
        {"^$", "", true},
        {"^$", "a", false},
        {"a^b", "ab", false},
        // Repeats.
        {"^ab*c$", "ac", true},
        {"^ab*c$", "abbbc", true},
        {"^ab*c$", "abxc", false},
        {"^ab+c$", "ac", false},
        {"^ab+c$", "abbc", true},
        {"^ab?c$", "ac", true},
        {"^ab?c$", "abc", true},
        {"^ab?c$", "abbc", false},
        {"^a{3}$", "aaa", true},
        {"^a{3}$", "aa", false},
        {"^a{3}$", "aaaa", false},
        {"^a{2,}$", "a", false},
        {"^a{2,}$", "aa", true},
        {"^a{2,}$", "aaaaa", true},
        {"^a{0,}$", "", true},
        {"^a{2,4}$", "a", false},
        {"^a{2,4}$", "aa", true},
        {"^a{2,4}$", "aaaa", true},
        {"^a{2,4}$", "aaaaa", false},
        {"^ab{0}c$", "ac", true},
        {"^ab{0}c$", "abc", false},
        {"^ab{0,1}c$", "abc", true},
        {"^(ab){2}$", "abab", true},
        {"^(ab){2}$", "abb", false},
        {"^((a|b){2}c){2}$", "abcbac", true},
        {"^((a|b){2}c){2}$", "abcbc", false},
        {"^a*?b+?c??d{1,2}?$", "aabbdd", true},
        // Alternatives and groups.
        {"^coop|versus$", "coop-hard", true},
        {"^coop|versus$", "a versus", true},
        {"^coop|versus$", "a coop", false},
        {"^(coop|versus|duel)$", "duel", true},
        {"^(coop|versus|duel)$", "coopversus", false},
        {"^(?:coop|versus)-(eu|us)$", "versus-us", true},
        {"^(?:coop|versus)-(eu|us)$", "versus-as", false},
        {"^(a|)b$", "b", true},
        {"^(|a)b$", "ab", true},
        {"^a||c$", "zz", true},
        {"^()$", "", true},
        {"^(a(b(c)?)?)+$", "aababc", true},
        {"^(a(b(c)?)?)+$", "aacb", false},
        {"^((a*)*)*$", "aaa", true},
        {"^((a*)*)*$", "aab", false},
        {"^(a*)+$", "", true},
        {"^(a?){3}b$", "aab", true},
        {"^(^a|b)*$", "abb", true},
        {"^(^a|b)*$", "aba", false},
        {"(a|b)*c|(a|ab)*c", "xabc", true},
    };
    return cases;
}

inline const std::vector<std::string>& refused_patterns() {
    static const std::vector<std::string> patterns = {
        "(a)\\1", "(?=a)a", "(?!b)a", "(?<=a)a", "(?<!b)a", "(?i)a", "(?P<n>a)", "(?<n>a)",
        "(?>a)", "a|(?",
        "\\ba", "a\\B", "\\Aa", "a\\z", "\\x61", "\\u0061", "\\p{L}", "\\0", "[\\b]", "\\", "a\\",
        "[\\",
        "\\\xc3\xa9",
        "a++", "a**", "a*+", "a??" "?", "a{2}{3}", "a{2}*", "*a", "+a", "?a", "{2}a", "^*a",
        "a$+", "a|*", "(*a)",
        "a{", "a{}", "a{,3}", "a{x}", "a{2", "a{2,", "a{2,3", "a{2;3}", "a{3,2}", "a{ 2}",
        "[]a]", "[]", "[^]", "[^]a]", "[a", "[", "[^", "[a-", "[[:alpha:]]", "[[.a.]]", "[[=a=]]",
        "[c-a]", "[a-\\d]", "[\\d-a]",
        "[a-\\",
        "(a", "(", "((a)", "a)", ")", "(a))",
    };
    return patterns;
}

} // namespace test
} // namespace eosr

#endif
