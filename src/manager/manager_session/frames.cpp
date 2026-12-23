#include "manager/manager_session.h"

#include "common/crypto.h"
#include "manager/manager_session/shared.h"
#include "net/wire.h"

namespace eosr {
namespace manager {

using namespace platform;

namespace {

const std::size_t stream_chunk = 4096;
const std::size_t max_outbox_bytes = 4 * 1024 * 1024;

} // namespace

void write_be32(u8 out[4], u32 value) {
    out[0] = static_cast<u8>((value >> 24) & 0xff);
    out[1] = static_cast<u8>((value >> 16) & 0xff);
    out[2] = static_cast<u8>((value >> 8) & 0xff);
    out[3] = static_cast<u8>(value & 0xff);
}

bool manager_session::seal_frame(peer_channel& channel, const std::vector<u8>& plain,
                                 std::vector<u8>& framed) const {
    const std::size_t sealed_len = plain.size() + aead_tag_len;
    if (sealed_len > max_message_size) {
        return false;
    }
    u8 prefix[frame_prefix_len];
    write_be32(prefix, static_cast<u32>(sealed_len));
    // The length rides along as associated data, so a frame cannot be re-cut without failing its tag.
    std::vector<u8> sealed;
    if (!channel.seal(plain, prefix, sizeof(prefix), sealed)) {
        return false;
    }
    framed.clear();
    framed.reserve(sizeof(prefix) + sealed.size());
    framed.insert(framed.end(), prefix, prefix + sizeof(prefix));
    framed.insert(framed.end(), sealed.begin(), sealed.end());
    return true;
}

bool manager_session::flush_outbox(socket& connection, std::vector<u8>& outbox) {
    while (!outbox.empty()) {
        const int count = connection.send(outbox.data(), outbox.size());
        if (count > 0) {
            outbox.erase(outbox.begin(), outbox.begin() + count);
            continue;
        }
        if (count < 0 && connection.last_error() == sock_error::would_block) {
            return true; // backpressure, not a broken connection
        }
        return false;
    }
    return true;
}

bool manager_session::queue_and_flush(peer& entry, const std::vector<u8>& framed) {
    if (entry.outbox.size() + framed.size() > max_outbox_bytes) {
        return false;
    }
    entry.outbox.insert(entry.outbox.end(), framed.begin(), framed.end());
    return flush_outbox(entry.connection, entry.outbox);
}

manager_session::frame_state manager_session::take_frame(std::vector<u8>& buffer,
                                                         std::vector<u8>& body) const {
    if (buffer.size() >= frame_prefix_len) {
        const u32 declared = (static_cast<u32>(buffer[0]) << 24) |
                             (static_cast<u32>(buffer[1]) << 16) |
                             (static_cast<u32>(buffer[2]) << 8) | static_cast<u32>(buffer[3]);
        if (declared > max_message_size) {
            buffer.clear();
            return frame_refused;
        }
    }
    std::size_t consumed = 0;
    if (!try_deframe(buffer.data(), buffer.size(), body, consumed)) {
        return frame_none;
    }
    buffer.erase(buffer.begin(), buffer.begin() + consumed);
    return frame_ready;
}

manager_session::stream_health manager_session::read_stream(socket& sock,
                                                            std::vector<u8>& buffer) {
    u8 temp[stream_chunk];
    while (true) {
        const int count = sock.recv(temp, sizeof(temp));
        if (count > 0) {
            buffer.insert(buffer.end(), temp, temp + count);
            continue;
        }
        if (count == 0 || sock.last_error() != sock_error::would_block) {
            return stream_closed;
        }
        return stream_alive;
    }
}

} // namespace manager
} // namespace eosr
