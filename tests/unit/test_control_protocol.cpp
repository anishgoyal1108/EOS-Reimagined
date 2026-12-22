#include "doctest.h"

#include <string>
#include <vector>

#include "common/byte_buffer.h"
#include "control/control_protocol.h"

using namespace eosr;

namespace {

// The exact header layout the codec produces, so the tests can corrupt individual fields.
std::vector<u8> frame_of(u16 command, u64 nonce, const std::vector<u8>& body) {
    std::vector<u8> out;
    control::encode_frame(out, command, nonce, body);
    return out;
}

} // namespace

TEST_CASE("a control frame round-trips command, nonce, and body") {
    byte_writer writer;
    writer.put_string("hello-body");
    writer.put_u64(0x0102030405060708ull);
    const std::vector<u8> body = writer.data();

    std::vector<u8> stream = frame_of(control::cmd_hello, 0xdeadbeefcafef00dull, body);
    // The header is exactly frame_header_size bytes ahead of the body.
    CHECK(stream.size() == control::frame_header_size + body.size());

    control::frame decoded;
    CHECK(control::decode_frame(stream, decoded) == control::parse_ok);
    CHECK(decoded.command == control::cmd_hello);
    CHECK(decoded.nonce == 0xdeadbeefcafef00dull);
    CHECK(decoded.body == body);
    // The consumed bytes are gone.
    CHECK(stream.empty());
}

TEST_CASE("a frame with the wrong magic is refused") {
    std::vector<u8> stream = frame_of(control::cmd_list, 1, std::vector<u8>());
    stream[0] = 'G'; // e.g. the start of an HTTP "GET "
    control::frame decoded;
    CHECK(control::decode_frame(stream, decoded) == control::parse_bad);
}

TEST_CASE("a frame with an unsupported version is refused") {
    std::vector<u8> stream = frame_of(control::cmd_list, 1, std::vector<u8>());
    // The version is the u16 immediately after the four magic bytes; bump it out of range.
    stream[4] = static_cast<u8>(control::protocol_version + 7);
    control::frame decoded;
    CHECK(control::decode_frame(stream, decoded) == control::parse_bad);
}

TEST_CASE("an oversized declared length is refused before anything is buffered") {
    std::vector<u8> stream = frame_of(control::cmd_join, 1, std::vector<u8>());
    // Overwrite the u32 body-length field (the last four header bytes) with a huge value.
    const std::size_t length_offset = control::frame_header_size - 4;
    const u32 huge = control::max_frame_body + 1;
    for (int i = 0; i < 4; i++) {
        stream[length_offset + static_cast<std::size_t>(i)] =
            static_cast<u8>((huge >> (8 * i)) & 0xff);
    }
    control::frame decoded;
    CHECK(control::decode_frame(stream, decoded) == control::parse_bad);
}

TEST_CASE("a partial frame waits, then completes when the rest arrives") {
    byte_writer writer;
    writer.put_string("fragmented");
    const std::vector<u8> full = frame_of(control::cmd_list, 42, writer.data());

    // Deliver a header-only prefix: not a whole frame yet.
    std::vector<u8> buffer(full.begin(), full.begin() + control::frame_header_size);
    control::frame decoded;
    CHECK(control::decode_frame(buffer, decoded) == control::parse_incomplete);
    // Nothing consumed while incomplete.
    CHECK(buffer.size() == control::frame_header_size);

    // The rest arrives; now it decodes.
    buffer.insert(buffer.end(), full.begin() + control::frame_header_size, full.end());
    CHECK(control::decode_frame(buffer, decoded) == control::parse_ok);
    CHECK(decoded.command == control::cmd_list);
    CHECK(decoded.nonce == 42);
    CHECK(buffer.empty());
}

TEST_CASE("two coalesced frames are taken one at a time") {
    std::vector<u8> stream;
    control::encode_frame(stream, control::cmd_hello, 1, std::vector<u8>());
    byte_writer second_body;
    second_body.put_string("second");
    control::encode_frame(stream, control::cmd_join, 2, second_body.data());

    control::frame first;
    CHECK(control::decode_frame(stream, first) == control::parse_ok);
    CHECK(first.command == control::cmd_hello);
    CHECK(first.nonce == 1);

    control::frame next;
    CHECK(control::decode_frame(stream, next) == control::parse_ok);
    CHECK(next.command == control::cmd_join);
    CHECK(next.nonce == 2);
    CHECK(next.body == second_body.data());

    control::frame none;
    CHECK(control::decode_frame(stream, none) == control::parse_incomplete);
}

TEST_CASE("an empty buffer is incomplete, not malformed") {
    std::vector<u8> empty;
    control::frame decoded;
    CHECK(control::decode_frame(empty, decoded) == control::parse_incomplete);
}
