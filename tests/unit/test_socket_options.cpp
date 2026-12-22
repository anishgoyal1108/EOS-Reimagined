#include "doctest.h"

#include <chrono>
#include <thread>

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#endif

#include "platform/socket.h"

using eosr::platform::endpoint;
using eosr::platform::ip_loopback;

namespace {

const int buffer_bytes = 512 * 1024;

int option_of(const eosr::platform::socket& s, int level, int name) {
    int value = -1;
#if defined(_WIN32)
    int length = sizeof(value);
    const int result = getsockopt(static_cast<SOCKET>(s.native()), level, name,
                                  reinterpret_cast<char*>(&value), &length);
#else
    socklen_t length = sizeof(value);
    const int result = getsockopt(static_cast<int>(s.native()), level, name, &value, &length);
#endif
    REQUIRE(result == 0);
    return value;
}

// What the system grants a socket that asks for our size; a Linux limit can be lower.
int granted(int name) {
    eosr::platform::socket s;
    REQUIRE(s.open_udp());
    const char* value = reinterpret_cast<const char*>(&buffer_bytes);
#if defined(_WIN32)
    const SOCKET handle = static_cast<SOCKET>(s.native());
#else
    const int handle = static_cast<int>(s.native());
#endif
    REQUIRE(setsockopt(handle, SOL_SOCKET, name, value, sizeof(buffer_bytes)) == 0);
    const int size = option_of(s, SOL_SOCKET, name);
    return size < buffer_bytes ? size : buffer_bytes;
}

bool wait_readable(const eosr::platform::socket& s) {
    const eosr::platform::native_socket handle = s.native();
    bool ready = false;
    eosr::platform::poll_readable(&handle, 1, 1000, &ready);
    return ready;
}

struct tcp_pair {
    eosr::platform::socket listener;
    eosr::platform::socket client;
    eosr::platform::socket server;

    tcp_pair() {
        endpoint local;
        endpoint from;
        REQUIRE(listener.open_tcp());
        REQUIRE(listener.bind(endpoint(ip_loopback, 0)));
        REQUIRE(listener.local_endpoint(local));
        REQUIRE(listener.listen(1));
        REQUIRE(client.open_tcp());
        REQUIRE(client.connect(local));
        REQUIRE(wait_readable(listener));
        REQUIRE(listener.accept(server, from));
    }
};

} // namespace

TEST_CASE("opened and accepted tcp sockets send small frames at once") {
    REQUIRE(eosr::platform::net_init());
    {
        const tcp_pair pair;
        CHECK(option_of(pair.client, IPPROTO_TCP, TCP_NODELAY) != 0);
        CHECK(option_of(pair.server, IPPROTO_TCP, TCP_NODELAY) != 0);
    }
    eosr::platform::net_shutdown();
}

TEST_CASE("a udp socket has room for the datagrams of a game that is not reading") {
    REQUIRE(eosr::platform::net_init());
    {
        eosr::platform::socket s;
        REQUIRE(s.open_udp());
        CHECK(option_of(s, SOL_SOCKET, SO_RCVBUF) >= granted(SO_RCVBUF));
        CHECK(option_of(s, SOL_SOCKET, SO_SNDBUF) >= granted(SO_SNDBUF));
    }
    eosr::platform::net_shutdown();
}

#if defined(_WIN32)
TEST_CASE("opened and accepted tcp sockets have large buffers on windows") {
    REQUIRE(eosr::platform::net_init());
    {
        const tcp_pair pair;
        CHECK(option_of(pair.client, SOL_SOCKET, SO_RCVBUF) >= buffer_bytes);
        CHECK(option_of(pair.client, SOL_SOCKET, SO_SNDBUF) >= buffer_bytes);
        CHECK(option_of(pair.server, SOL_SOCKET, SO_RCVBUF) >= buffer_bytes);
        CHECK(option_of(pair.server, SOL_SOCKET, SO_SNDBUF) >= buffer_bytes);
    }
    eosr::platform::net_shutdown();
}
#endif

TEST_CASE("a datagram sent to a closed port does not make the next receive fail") {
    REQUIRE(eosr::platform::net_init());
    {
        eosr::platform::socket s;
        endpoint local;
        REQUIRE(s.open_udp());
        REQUIRE(s.bind(endpoint(ip_loopback, 0)));
        REQUIRE(s.local_endpoint(local));
        REQUIRE(s.set_nonblocking(true));

        eosr::platform::socket closed;
        endpoint nobody;
        REQUIRE(closed.open_udp());
        REQUIRE(closed.bind(endpoint(ip_loopback, 0)));
        REQUIRE(closed.local_endpoint(nobody));
        closed.close();

        const u8 byte = 0x2a;
        REQUIRE(s.send_to(&byte, 1, nobody) == 1);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        REQUIRE(s.send_to(&byte, 1, local) == 1);
        REQUIRE(wait_readable(s));
        u8 received = 0;
        endpoint from;
        CHECK(s.recv_from(&received, 1, from) == 1);
        CHECK(received == byte);
    }
    eosr::platform::net_shutdown();
}
