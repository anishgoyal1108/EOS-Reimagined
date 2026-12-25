#include "net/peer_address.h"

#include <cstddef>

namespace eosr {

namespace {

bool parse_ipv4_literal(const std::string& text, u32& out) {
    if (text.empty() || text.size() > 15) {
        return false;
    }
    u32 address = 0;
    std::size_t pos = 0;
    for (int part = 0; part < 4; part++) {
        const std::size_t start = pos;
        u32 value = 0;
        while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9') {
            value = value * 10 + static_cast<u32>(text[pos] - '0');
            if (value > 255) {
                return false;
            }
            pos++;
        }
        if (pos == start || (pos - start > 1 && text[start] == '0')) {
            return false;
        }
        address = (address << 8) | value;
        if (part < 3) {
            if (pos >= text.size() || text[pos] != '.') {
                return false;
            }
            pos++;
        }
    }
    const u32 first_octet = address >> 24;
    if (pos != text.size() || first_octet == 0 || first_octet >= 224) {
        return false;
    }
    out = address;
    return true;
}

bool parse_port(const std::string& digits, u16& out) {
    if (digits.empty() || digits.size() > 5 || digits[0] == '0') {
        return false;
    }
    u32 value = 0;
    for (std::size_t i = 0; i < digits.size(); i++) {
        if (digits[i] < '0' || digits[i] > '9') {
            return false;
        }
        value = value * 10 + static_cast<u32>(digits[i] - '0');
    }
    if (value > 0xffff) {
        return false;
    }
    out = static_cast<u16>(value);
    return true;
}

} // namespace

bool parse_peer_seed(const std::string& text, platform::endpoint& out) {
    const std::size_t colon = text.find(':');
    if (!parse_ipv4_literal(text.substr(0, colon), out.ip)) {
        return false;
    }
    return colon == std::string::npos || parse_port(text.substr(colon + 1), out.port);
}

bool parse_peer_address(const std::string& text, platform::endpoint& out) {
    return parse_peer_seed(text, out) && out.port != 0;
}

} // namespace eosr
