#include "control/control_protocol.h"

namespace eosr {
namespace control {

namespace {

void put_u16_le(std::vector<u8>& out, u16 value) {
    out.push_back(static_cast<u8>(value & 0xff));
    out.push_back(static_cast<u8>((value >> 8) & 0xff));
}

void put_u32_le(std::vector<u8>& out, u32 value) {
    for (int i = 0; i < 4; i++) {
        out.push_back(static_cast<u8>((value >> (8 * i)) & 0xff));
    }
}

void put_u64_le(std::vector<u8>& out, u64 value) {
    for (int i = 0; i < 8; i++) {
        out.push_back(static_cast<u8>((value >> (8 * i)) & 0xff));
    }
}

u16 read_u16_le(const u8* p) {
    return static_cast<u16>(p[0]) | static_cast<u16>(static_cast<u16>(p[1]) << 8);
}

u32 read_u32_le(const u8* p) {
    u32 value = 0;
    for (int i = 0; i < 4; i++) {
        value |= static_cast<u32>(p[i]) << (8 * i);
    }
    return value;
}

u64 read_u64_le(const u8* p) {
    u64 value = 0;
    for (int i = 0; i < 8; i++) {
        value |= static_cast<u64>(p[i]) << (8 * i);
    }
    return value;
}

} // namespace

void encode_frame(std::vector<u8>& out, u16 command, u64 nonce, const std::vector<u8>& body) {
    out.push_back(magic_0);
    out.push_back(magic_1);
    out.push_back(magic_2);
    out.push_back(magic_3);
    put_u16_le(out, protocol_version);
    put_u16_le(out, command);
    put_u64_le(out, nonce);
    put_u32_le(out, static_cast<u32>(body.size()));
    out.insert(out.end(), body.begin(), body.end());
}

parse_state decode_frame(std::vector<u8>& buffer, frame& out) {
    if (buffer.size() < frame_header_size) {
        return parse_incomplete;
    }
    const u8* p = buffer.data();
    if (p[0] != magic_0 || p[1] != magic_1 || p[2] != magic_2 || p[3] != magic_3) {
        return parse_bad;
    }
    if (read_u16_le(p + 4) != protocol_version) {
        return parse_bad;
    }
    const u16 command = read_u16_le(p + 6);
    const u64 nonce = read_u64_le(p + 8);
    const u32 length = read_u32_le(p + 16);
    if (length > max_frame_body) {
        return parse_bad;
    }
    if (buffer.size() < frame_header_size + length) {
        return parse_incomplete;
    }
    out.command = command;
    out.nonce = nonce;
    out.body.assign(buffer.begin() + static_cast<std::ptrdiff_t>(frame_header_size),
                    buffer.begin() + static_cast<std::ptrdiff_t>(frame_header_size + length));
    buffer.erase(buffer.begin(),
                 buffer.begin() + static_cast<std::ptrdiff_t>(frame_header_size + length));
    return parse_ok;
}

} // namespace control
} // namespace eosr
