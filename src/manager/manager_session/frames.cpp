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
