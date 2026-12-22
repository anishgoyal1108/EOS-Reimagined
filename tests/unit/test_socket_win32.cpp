#include "doctest.h"

#include <winsock2.h>

#include "platform/socket.h"

TEST_CASE("a listener asks windows for exclusive use of its port") {
    REQUIRE(eosr::platform::net_init());
    eosr::platform::socket listener;
    REQUIRE(listener.open_tcp());
    REQUIRE(listener.set_listener_options());
    int exclusive = 0;
    int length = sizeof(exclusive);
    REQUIRE(getsockopt(static_cast<SOCKET>(listener.native()), SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                       reinterpret_cast<char*>(&exclusive), &length) == 0);
    CHECK(exclusive != 0);
    eosr::platform::net_shutdown();
}
