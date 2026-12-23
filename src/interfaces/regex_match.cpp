#include "interfaces/regex_match.h"

#include <algorithm>
#include <cstring>
#include <vector>

#include "net/messages.h"

namespace eosr {

namespace {

const u32 no_char = 0xffffffff;
const u32 last_char = 0x1100ff;
const u32 unlimited = 0xffffffff;
const u64 steps_per_comparison = 100;
const u64 steps_per_pattern_byte = 8; // reading one costs that much more than visiting a part

const char* const too_large = "it is too large with its repeats written out";
const char* const unknown_escape = "it has an escape that is not supported";
const char* const open_class = "a class is not closed";

struct char_range {
    u32 first;
    u32 last;
};

enum class part_kind { char_class, choice, jump, text_start, text_end };

// Targets are relative, so a repeat is a plain copy.
struct regex_part {
    part_kind kind;
    i32 first;  // the first range of a class, or a target
    i32 second; // the number of ranges, or the other target
};

struct open_group {
    std::size_t start;
    std::size_t branch;
    std::vector<std::size_t> exits;
};

bool is_digit(char c) {
    return c >= '0' && c <= '9';
}

// A byte that is no valid UTF-8 is a character of its own, above all others.
u32 next_char(const std::string& text, std::size_t& at) {
    const u32 lead = static_cast<u8>(text[at++]);
    if (lead < 0x80) {
        return lead;
    }
    const std::size_t more = lead >= 0xc2 && lead < 0xe0 ? 1 : lead >= 0xe0 && lead < 0xf0 ? 2
                           : lead >= 0xf0 && lead < 0xf5 ? 3 : 0;
    if (more == 0 || text.size() - at < more) {
        return 0x110000 + lead;
    }
    u32 value = lead & (0x3fu >> more);
    for (std::size_t i = 0; i < more; ++i) {
        const u32 byte = static_cast<u8>(text[at + i]);
        if ((byte & 0xc0) != 0x80) {
            return 0x110000 + lead;
        }
        value = (value << 6) | (byte & 0x3f);
    }
    if ((more == 2 && value < 0x800) || (more == 3 && value < 0x10000) || value > 0x10ffff ||
        (value >= 0xd800 && value < 0xe000)) {
        return 0x110000 + lead;
    }
    at += more;
    return value;
}

std::vector<char_range> sorted(std::vector<char_range> ranges) {
    std::sort(ranges.begin(), ranges.end(), [](const char_range& a, const char_range& b) {
        return a.first < b.first;
    });
    std::vector<char_range> merged;
    for (const char_range& range : ranges) {
        if (!merged.empty() && range.first <= merged.back().last + 1) {
            merged.back().last = std::max(merged.back().last, range.last);
        } else {
            merged.push_back(range);
        }
    }
    return merged;
}

std::vector<char_range> all_but(const std::vector<char_range>& ranges) {
    std::vector<char_range> others;
    u32 next = 0;
    for (const char_range& range : sorted(ranges)) {
        if (range.first > next) {
            others.push_back(char_range{next, range.first - 1});
        }
        next = range.last + 1;
    }
    if (next <= last_char) {
        others.push_back(char_range{next, last_char});
    }
    return others;
}

// The class behind \d, \w or \s and their opposites; empty for any other letter.
const std::vector<char_range>& named_class(char name) {
    static const std::vector<char_range> digits = {{'0', '9'}};
    static const std::vector<char_range> words = {{'0', '9'}, {'A', 'Z'}, {'_', '_'}, {'a', 'z'}};
    static const std::vector<char_range> spaces = {{'\t', '\r'}, {' ', ' '}};
    static const std::vector<char_range> no_digits = all_but(digits);
    static const std::vector<char_range> no_words = all_but(words);
    static const std::vector<char_range> no_spaces = all_but(spaces);
    static const std::vector<char_range> none;
    switch (name) {
        case 'd': return digits;
        case 'w': return words;
        case 's': return spaces;
        case 'D': return no_digits;
        case 'W': return no_words;
        case 'S': return no_spaces;
        default: return none;
    }
}

u32 escaped_char(char c) {
    switch (c) {
        case 't': return '\t';
        case 'n': return '\n';
        case 'r': return '\r';
        case 'f': return '\f';
        case 'v': return '\v';
        default: break;
    }
    const char* const marks = "!\"#$%&'()*+,-./:;<=>?@[\\]^_`{|}~ ";
    const bool plain = c != '\0' && std::strchr(marks, c) != 0;
    return plain ? static_cast<u32>(c) : no_char;
}

// Behind a repeat's open brace: {n}, {n,} or {n,m}.
bool read_counts(const std::string& pattern, std::size_t& at, u32& least, u32& most) {
    const auto read_count = [&](u32& count) {
        if (at == pattern.size() || !is_digit(pattern[at])) {
            return false;
        }
        for (count = 0; at < pattern.size() && is_digit(pattern[at]); ++at) {
            // Any count over the ceiling is as good as another.
            count = std::min<u32>(count * 10 + static_cast<u32>(pattern[at] - '0'), max_regex_parts + 1);
        }
        return true;
    };
    if (!read_count(least)) {
        return false;
    }
    most = least;
    if (at < pattern.size() && pattern[at] == ',') {
        ++at;
        if (!read_count(most)) {
            most = unlimited;
        }
    }
    return at < pattern.size() && pattern[at++] == '}' && least <= most;
}

// Behind a class's open bracket; null, or what is wrong with it.
const char* read_class(const std::string& pattern, std::size_t& at, std::vector<char_range>& ranges) {
    const bool negated = at < pattern.size() && pattern[at] == '^';
    if (negated) {
        ++at;
    }
    if (at < pattern.size() && pattern[at] == ']') {
        return "a class is empty";
    }
    while (true) {
        if (at == pattern.size()) {
            return open_class;
        }
        u32 first = next_char(pattern, at);
        if (first == ']') {
            break;
        }
        if (first == '[' && at < pattern.size() &&
            std::string(":.=").find(pattern[at]) != std::string::npos) {
            return "it names a class in brackets";
        }
        bool one_char = true;
        if (first == '\\') {
            if (at == pattern.size()) {
                return open_class;
            }
            const char escaped = pattern[at++];
            const std::vector<char_range>& named = named_class(escaped);
            one_char = named.empty();
            ranges.insert(ranges.end(), named.begin(), named.end());
            first = escaped_char(escaped);
            if (one_char && first == no_char) {
                return unknown_escape;
            }
        }
        u32 last = first;
        if (pattern.size() - at > 1 && pattern[at] == '-' && pattern[at + 1] != ']') {
            ++at;
            last = next_char(pattern, at);
            if (last == '\\') {
                last = at < pattern.size() ? escaped_char(pattern[at++]) : no_char;
            }
            if (!one_char || last == no_char || last < first) {
                return "a range has no two ends in order";
            }
        }
        if (one_char) {
            ranges.push_back(char_range{first, last});
        }
    }
    ranges = negated ? all_but(ranges) : sorted(ranges);
    return 0;
}

class regex_program {
public:
    // Null, or why the pattern is not taken.
    const char* read(const std::string& pattern);
    bool matches(const std::string& text, u64& steps) const;
    u64 parts_written() const { return parts_written_; }

private:
    void add_class(const std::vector<char_range>& ranges);
    void end_branches(const open_group& group);
    bool repeat(std::size_t from, u32 least, u32 most);

    std::vector<regex_part> parts_;
    std::vector<char_range> ranges_;
    u64 parts_written_ = 0;
};

void regex_program::add_class(const std::vector<char_range>& ranges) {
    parts_.push_back(regex_part{part_kind::char_class, static_cast<i32>(ranges_.size()),
                                static_cast<i32>(ranges.size())});
    ranges_.insert(ranges_.end(), ranges.begin(), ranges.end());
}

void regex_program::end_branches(const open_group& group) {
    for (std::size_t exit : group.exits) {
        parts_[exit].first = static_cast<i32>(parts_.size() - exit);
    }
}

bool regex_program::repeat(std::size_t from, u32 least, u32 most) {
    const std::vector<regex_part> unit(parts_.begin() + from, parts_.end());
    const i32 length = static_cast<i32>(unit.size());
    parts_.erase(parts_.begin() + from, parts_.end());
    const u32 copies = most == unlimited ? std::max<u32>(least, 1) : most;
    for (u32 i = 0; i < copies; ++i) {
        if (i >= least) {
            parts_.push_back(regex_part{part_kind::choice, 1, most == unlimited ? length + 2 : length + 1});
        }
        parts_.insert(parts_.end(), unit.begin(), unit.end());
        parts_written_ += unit.size() + 1;
        if (parts_.size() > max_regex_parts) {
            return false;
        }
    }
    if (most == unlimited) {
        parts_.push_back(least == 0 ? regex_part{part_kind::jump, -(length + 1), 0}
                                    : regex_part{part_kind::choice, -length, 1});
    }
    return true;
}

const char* regex_program::read(const std::string& pattern) {
    if (pattern.size() > max_regex_length) {
        return "it is longer than 512 bytes";
    }
    // A list and no recursion, however many brackets a pattern opens.
    std::vector<open_group> groups(1);
    std::size_t atom = 0;
    bool repeatable = false;
    for (std::size_t at = 0; at < pattern.size();) {
        const std::size_t start = parts_.size();
        const u32 c = next_char(pattern, at);
        switch (c) {
            case '(':
                if (at < pattern.size() && pattern[at] == '?') {
                    if (pattern.compare(at, 2, "?:") != 0) {
                        return "it has a group that is not supported";
                    }
                    at += 2;
                }
                groups.push_back(open_group{start, start, {}});
                repeatable = false;
                continue;
            case ')':
                if (groups.size() == 1) {
                    return "a group is closed that was not opened";
                }
                end_branches(groups.back());
                atom = groups.back().start;
                groups.pop_back();
                repeatable = true;
                continue;
            case '|': {
                open_group& group = groups.back();
                parts_.insert(parts_.begin() + group.branch,
                              regex_part{part_kind::choice, 1, static_cast<i32>(start - group.branch + 2)});
                group.exits.push_back(parts_.size());
                parts_.push_back(regex_part{part_kind::jump, 0, 0});
                group.branch = parts_.size();
                repeatable = false;
                break;
            }
            case '*':
            case '+':
            case '?':
            case '{': {
                u32 least = c == '+' ? 1 : 0;
                u32 most = c == '?' ? 1 : unlimited;
                if (!repeatable) {
                    return "a repeat has nothing to repeat";
                }
                if (c == '{' && !read_counts(pattern, at, least, most)) {
                    return "a counted repeat is not {n}, {n,} or {n,m}";
                }
                if (!repeat(atom, least, most)) {
                    return too_large;
                }
                // A lazy repeat finds another match but gives the same answer.
                if (at < pattern.size() && pattern[at] == '?') {
                    ++at;
                }
                repeatable = false;
                break;
            }
            case '^':
            case '$':
                parts_.push_back(regex_part{c == '^' ? part_kind::text_start : part_kind::text_end, 0, 0});
                repeatable = false;
                break;
            case '.': {
                static const std::vector<char_range> no_newline = all_but({{'\n', '\n'}});
                add_class(no_newline);
                atom = start;
                repeatable = true;
                break;
            }
            case '[': {
                std::vector<char_range> ranges;
                const char* const fault = read_class(pattern, at, ranges);
                if (fault != 0) {
                    return fault;
                }
                add_class(ranges);
                atom = start;
                repeatable = true;
                break;
            }
            case '\\': {
                if (at == pattern.size()) {
                    return "it ends in a backslash";
                }
                const char escaped = pattern[at++];
                const std::vector<char_range>& named = named_class(escaped);
                const u32 value = escaped_char(escaped);
                if (named.empty() && value == no_char) {
                    return unknown_escape;
                }
                if (named.empty()) {
                    add_class({{value, value}});
                } else {
                    add_class(named);
                }
                atom = start;
                repeatable = true;
                break;
            }
            default:
                add_class({{c, c}});
                atom = start;
                repeatable = true;
                break;
        }
        if (parts_.size() > max_regex_parts) {
            return too_large;
        }
    }
    if (groups.size() > 1) {
        return "a group is not closed";
    }
    end_branches(groups.back());
    return 0;
}

// Follows every way through the pattern at once, so no text makes it start over.
bool regex_program::matches(const std::string& text, u64& steps) const {
    std::vector<std::size_t> pending(1, 0);
    std::vector<std::size_t> readers;
    std::vector<std::size_t> visited(parts_.size(), 0);
    std::size_t round = 0;
    for (std::size_t at = 0;;) {
        const bool at_start = at == 0;
        const bool at_end = at == text.size();
        ++round;
        readers.clear();
        while (!pending.empty()) {
            const std::size_t place = pending.back();
            pending.pop_back();
            if (place == parts_.size()) {
                return true;
            }
            if (visited[place] == round) {
                continue;
            }
            visited[place] = round;
            if (!spend(steps, 1)) {
                return false;
            }
            const regex_part& part = parts_[place];
            if (part.kind == part_kind::char_class) {
                readers.push_back(place);
            } else if (part.kind == part_kind::choice) {
                pending.push_back(place + part.second);
                pending.push_back(place + part.first);
            } else if (part.kind == part_kind::jump) {
                pending.push_back(place + part.first);
            } else if (part.kind == part_kind::text_start ? at_start : at_end) {
                pending.push_back(place + 1);
            }
        }
        if (at_end) {
            return false;
        }
        const u32 c = next_char(text, at);
        for (std::size_t place : readers) {
            const char_range* const ranges = ranges_.data() + parts_[place].first;
            const char_range* const end = ranges + parts_[place].second;
            if (!spend(steps, static_cast<u64>(parts_[place].second))) {
                return false;
            }
            if (std::any_of(ranges, end, [c](const char_range& range) {
                    return c >= range.first && c <= range.last;
                })) {
                pending.push_back(place + 1);
            }
        }
        // A match may begin at any character.
        pending.push_back(0);
    }
}

} // namespace

bool spend(u64& steps, u64 count) {
    if (count >= steps) {
        steps = 0;
        return false;
    }
    steps -= count;
    return true;
}

const char* regex_refusal(const std::string& pattern) {
    return regex_program().read(pattern);
}

bool regex_match(const std::string& pattern, const std::string& text, u64& steps) {
    if (text.size() > max_attribute_value_length ||
        !spend(steps, steps_per_comparison +
                          steps_per_pattern_byte * std::min(pattern.size(), max_regex_length))) {
        return false;
    }
    regex_program program;
    const char* const fault = program.read(pattern);
    return spend(steps, program.parts_written()) && fault == 0 && program.matches(text, steps);
}

} // namespace eosr
