#include "doctest.h"

#include <chrono>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "common/ids.h"
#include "core/callback_manager.h"
#include "core/settings.h"
#include "interfaces/p2p.h"
#include "net/message_router.h"
#include "net/messages.h"
#include "platform/socket.h"

#include "router_instance.h"

using namespace eosr;
using namespace eosr::test;

namespace {

const u16 mesh_port = 29300;
const u8 low_seed = 0x11;
const u8 high_seed = 0x71;

EOS_P2P_SocketId socket_named(const char* name) {
    EOS_P2P_SocketId socket = {};
    socket.ApiVersion = EOS_P2P_SOCKETID_API_LATEST;
    std::strncpy(socket.SocketName, name, EOS_P2P_SOCKETID_SOCKETNAME_SIZE - 1);
    return socket;
}

// One game with its P2P interface. What it sends waits in `sent` until a test delivers it.
struct player {
    sdk_settings settings;
    callback_manager callbacks;
    instance side;
    sdk_p2p p2p;
    std::vector<net_envelope> sent;
    int room = 1 << 20; // how many more envelopes the test transport takes
    message_type refused = message_type::none; // and the one kind it never takes
    // r: request, n: new connection, b: back again, i: interrupted, c: closed
    std::string events;
    std::string sockets; // the first letter of the socket of each event
    EOS_EConnectionClosedReason reason = EOS_EConnectionClosedReason::EOS_CCR_Unknown;

    explicit player(u8 seed, int grace_ms = 30000, u16 discovery_port = 29310, u16 port = 0)
        : side(seed, discovery_port, port), p2p(settings, callbacks, side.router) {
        seed_profile(settings.profile(), seed);
        EOS_Platform_Options options = {};
        options.ApiVersion = EOS_PLATFORM_OPTIONS_API_LATEST;
        options.ProductId = game;
        settings.apply_platform_options(&options);
        REQUIRE(settings.product_user_id() == side.router.product_user_id());
        side.config.peer_timeout = ms(grace_ms);
        side.router.set_config(side.config);
        p2p.emu_init();
        p2p.add_notify_connection_request(0, this, on_request);
        p2p.add_notify_connection_established(this, on_established);
        p2p.add_notify_connection_interrupted(this, on_interrupted);
        p2p.add_notify_connection_closed(this, on_closed);
    }

    ~player() { p2p.emu_deinit(); }

    // Without a network of its own: a test carries every envelope by hand.
    void use_test_transport() {
        side.router.set_test_outbound_transport(
            [this](const net_envelope& envelope, const std::vector<u8>&) {
                if (room == 0 || envelope.type_tag == static_cast<u16>(refused)) {
                    return false;
                }
                room--;
                sent.push_back(envelope);
                return true;
            });
    }

    void note(char event, const EOS_P2P_SocketId* socket) {
        events += event;
        sockets += socket->SocketName[0];
    }

    static void EOS_CALL on_request(const EOS_P2P_OnIncomingConnectionRequestInfo* info) {
        static_cast<player*>(info->ClientData)->note('r', info->SocketId);
    }
    static void EOS_CALL on_established(const EOS_P2P_OnPeerConnectionEstablishedInfo* info) {
        const bool again = info->ConnectionType == EOS_EConnectionEstablishedType::EOS_CET_Reconnection;
        static_cast<player*>(info->ClientData)->note(again ? 'b' : 'n', info->SocketId);
    }
    static void EOS_CALL on_interrupted(const EOS_P2P_OnPeerConnectionInterruptedInfo* info) {
        static_cast<player*>(info->ClientData)->note('i', info->SocketId);
    }
    static void EOS_CALL on_closed(const EOS_P2P_OnRemoteConnectionClosedInfo* info) {
        static_cast<player*>(info->ClientData)->note('c', info->SocketId);
        static_cast<player*>(info->ClientData)->reason = info->Reason;
    }

    const std::string& id() const { return settings.product_user_id(); }

    static EOS_ProductUserId handle(const std::string& id) {
        return id_registry::instance().get_product_user_id(id);
    }

    void frame() {
        side.router.cb_run_frame();
        callbacks.tick();
    }

    void frames_for(int duration_ms) {
        const std::chrono::steady_clock::time_point end =
            std::chrono::steady_clock::now() + ms(duration_ms);
        while (std::chrono::steady_clock::now() < end) {
            frame();
            std::this_thread::sleep_for(ms(1));
        }
        frame();
        frame();
    }

    void peer_event(message_type type, const player& other) {
        net_envelope event;
        event.type_tag = static_cast<u16>(type);
        event.source_id = other.id();
        p2p.on_network_message(event);
    }
    void lose(const player& other) { peer_event(message_type::peer_disconnected, other); }
    void meet(const player& other) { peer_event(message_type::peer_connected, other); }

    EOS_EResult accept(const player& other, const char* name = "game") {
        EOS_P2P_SocketId socket = socket_named(name);
        EOS_P2P_AcceptConnectionOptions options = {};
        options.ApiVersion = EOS_P2P_ACCEPTCONNECTION_API_LATEST;
        options.LocalUserId = handle(id());
        options.RemoteUserId = handle(other.id());
        options.SocketId = &socket;
        return p2p.accept_connection(&options);
    }

    EOS_EResult close(const player& other, const char* name = "game") {
        EOS_P2P_SocketId socket = socket_named(name != 0 ? name : "");
        EOS_P2P_CloseConnectionOptions options = {};
        options.ApiVersion = EOS_P2P_CLOSECONNECTION_API_LATEST;
        options.LocalUserId = handle(id());
        options.RemoteUserId = handle(other.id());
        options.SocketId = name != 0 ? &socket : 0;
        return p2p.close_connection(&options);
    }

    EOS_EResult send(const player& other, const std::string& text, bool reliable = true,
                     bool may_wait = false, bool accepted_only = false) {
        EOS_P2P_SocketId socket = socket_named("game");
        EOS_P2P_SendPacketOptions options = {};
        options.ApiVersion = EOS_P2P_SENDPACKET_API_LATEST;
        options.LocalUserId = handle(id());
        options.RemoteUserId = handle(other.id());
        options.SocketId = &socket;
        options.DataLengthBytes = static_cast<u32>(text.size());
        options.Data = text.empty() ? 0 : text.data();
        options.bAllowDelayedDelivery = may_wait ? EOS_TRUE : EOS_FALSE;
        options.Reliability = reliable ? EOS_EPacketReliability::EOS_PR_ReliableOrdered
                                       : EOS_EPacketReliability::EOS_PR_UnreliableUnordered;
        options.bDisableAutoAcceptConnection = accepted_only ? EOS_TRUE : EOS_FALSE;
        return p2p.send_packet(&options);
    }

    // Everything the game can read now, one word per packet.
    std::string receive() {
        std::string all;
        for (;;) {
            EOS_P2P_ReceivePacketOptions options = {};
            options.ApiVersion = EOS_P2P_RECEIVEPACKET_API_LATEST;
            options.LocalUserId = handle(id());
            options.MaxDataSizeBytes = 64;
            EOS_ProductUserId from = 0;
            EOS_P2P_SocketId socket = {};
            u8 channel = 0;
            char data[64];
            u32 size = 0;
            if (p2p.receive_packet(&options, &from, &socket, &channel, data, &size) !=
                EOS_EResult::EOS_Success) {
                return all;
            }
            all += std::string(data, size) + " ";
        }
    }

    EOS_P2P_PacketQueueInfo queues() const {
        EOS_P2P_PacketQueueInfo info = {};
        p2p.get_packet_queue_info(&info);
        return info;
    }
};

// Carries what waits from one player to the other, answers included, until nobody has anything.
void deliver(player& a, player& b) {
    while (!a.sent.empty() || !b.sent.empty()) {
        for (int turn = 0; turn < 2; turn++) {
            player& from = turn == 0 ? a : b;
            player& to = turn == 0 ? b : a;
            std::vector<net_envelope> batch;
            batch.swap(from.sent);
            for (std::size_t i = 0; i < batch.size(); i++) {
                REQUIRE(batch[i].dest_id == to.id());
                to.p2p.on_network_message(batch[i]);
            }
        }
    }
    a.frame();
    b.frame();
}

// Two games without a real network, with one connection open between them.
struct open_pair {
    player a;
    player b;

    explicit open_pair(int grace_ms = 30000) : a(low_seed, grace_ms), b(high_seed, grace_ms) {
        a.use_test_transport();
        b.use_test_transport();
        open("game");
        REQUIRE(a.events == "n");
        REQUIRE(b.events == "rn");
        forget_events();
    }

    void open(const char* name) {
        REQUIRE(a.accept(b, name) == EOS_EResult::EOS_Success);
        deliver(a, b);
        REQUIRE(b.accept(a, name) == EOS_EResult::EOS_Success);
        deliver(a, b);
    }

    void forget_events() {
        a.events.clear();
        a.sockets.clear();
        b.events.clear();
        b.sockets.clear();
    }

    // What is under way when the mesh loses the connection never arrives.
    void lose() {
        a.sent.clear();
        b.sent.clear();
        a.lose(b);
        b.lose(a);
        a.sent.clear();
        b.sent.clear();
        a.frame();
        b.frame();
    }

    void meet() {
        a.sent.clear();
        b.sent.clear();
        a.meet(b);
        b.meet(a);
        deliver(a, b);
    }
};

// Two games without a real network; b has asked a for a connection and a has not answered.
struct asked_pair {
    player a;
    player b;

    asked_pair() : a(low_seed), b(high_seed) {
        a.use_test_transport();
        b.use_test_transport();
        REQUIRE(b.accept(a) == EOS_EResult::EOS_Success);
        deliver(a, b);
        REQUIRE(a.events == "r");
        REQUIRE(b.events.empty());
    }
};

// Runs two games on a real network until each has heard exactly these events.
bool until(player& a, player& b, const std::string& a_events, const std::string& b_events) {
    const std::chrono::steady_clock::time_point end = std::chrono::steady_clock::now() + ms(8000);
    while ((a.events != a_events || b.events != b_events) &&
           std::chrono::steady_clock::now() < end) {
        a.frame();
        b.frame();
        std::this_thread::sleep_for(ms(1));
    }
    return a.events == a_events && b.events == b_events;
}

} // namespace

TEST_CASE("a lost peer interrupts the connection at once and closes it after the grace time") {
    open_pair pair(300);
    pair.a.lose(pair.b);
    pair.a.frame();
    CHECK(pair.a.events == "i");
    pair.a.frames_for(100);
    CHECK(pair.a.events == "i");
    pair.a.frames_for(300);
    CHECK(pair.a.events == "ic");
    CHECK(pair.a.reason == EOS_EConnectionClosedReason::EOS_CCR_ConnectionClosed);
    pair.a.frames_for(400);
    CHECK(pair.a.events == "ic");
}

TEST_CASE("a peer that returns within the grace time establishes the connection again") {
    open_pair pair(300);
    pair.lose();
    pair.meet();
    CHECK(pair.a.events == "ib");
    CHECK(pair.b.events == "ib");
    pair.a.frames_for(400);
    pair.b.frames_for(1);
    CHECK(pair.a.events == "ib");
    CHECK(pair.b.events == "ib");
    CHECK(pair.a.send(pair.b, "one", false) == EOS_EResult::EOS_Success);
    CHECK(pair.b.send(pair.a, "two") == EOS_EResult::EOS_Success);
    deliver(pair.a, pair.b);
    CHECK(pair.b.receive() == "one ");
    CHECK(pair.a.receive() == "two ");
}

TEST_CASE("both sides come back whichever of them adopts the new connection first") {
    for (int which = 0; which < 2; which++) {
        CAPTURE(which);
        open_pair pair;
        player& first = which == 0 ? pair.a : pair.b;
        player& second = which == 0 ? pair.b : pair.a;
        first.lose(second);
        first.meet(second);
        first.frame();
        CHECK(first.events == "i");
        CHECK(second.events.empty());
        second.lose(first);
        second.meet(first);
        deliver(first, second);
        CHECK(first.events == "ib");
        CHECK(second.events == "ib");
    }
}

TEST_CASE("a side that never noticed the loss confirms the connection of the one that did") {
    open_pair pair;
    pair.a.lose(pair.b);
    pair.a.meet(pair.b);
    deliver(pair.a, pair.b);
    CHECK(pair.a.events == "ib");
    CHECK(pair.b.events.empty());
}

TEST_CASE("a restarted game is asked again and only its own yes establishes the connection") {
    for (int answers = 0; answers < 2; answers++) {
        CAPTURE(answers);
        open_pair pair(600);
        player again(high_seed);
        again.use_test_transport();
        pair.a.lose(pair.b);
        pair.a.frames_for(400);
        pair.a.meet(again);
        again.meet(pair.a);
        deliver(pair.a, again);
        pair.a.frames_for(400); // the grace time began again with the return
        CHECK(pair.a.events == "i");
        CHECK(again.events == "r");
        if (answers == 1) {
            REQUIRE(again.accept(pair.a) == EOS_EResult::EOS_Success);
            deliver(pair.a, again);
            CHECK(again.events == "rn");
        }
        pair.a.frames_for(700);
        CHECK(pair.a.events == (answers == 1 ? "ib" : "ic"));
        // The request that nobody answered does not stay open over there.
        const std::size_t told = pair.a.sent.size();
        CHECK(told == static_cast<std::size_t>(answers == 1 ? 0 : 1));
        deliver(pair.a, again);
        CHECK(again.accept(pair.a) == EOS_EResult::EOS_Success);
        CHECK(again.events == (answers == 1 ? "rn" : "r"));
    }
}

TEST_CASE("a restarted game that asks by itself finds the connection still accepted") {
    open_pair pair;
    player again(high_seed);
    again.use_test_transport();
    pair.a.lose(pair.b);
    pair.a.meet(again);
    again.meet(pair.a);
    deliver(pair.a, again);
    CHECK(pair.a.events == "i");
    CHECK(again.events == "r");
    CHECK(again.send(pair.a, "hello", true, true) == EOS_EResult::EOS_Success);
    deliver(pair.a, again);
    CHECK(pair.a.events == "ib");
    CHECK(again.events == "rn");
    CHECK(pair.a.receive() == "hello ");
}

TEST_CASE("sending to a peer whose request waits accepts it") {
    for (int kind = 0; kind < 4; kind++) {
        CAPTURE(kind);
        asked_pair pair;
        CHECK(pair.a.send(pair.b, "one", kind % 2 == 0, kind >= 2) == EOS_EResult::EOS_Success);
        CHECK(pair.a.send(pair.b, "two") == EOS_EResult::EOS_Success);
        CHECK(pair.a.queues().OutgoingPacketQueueCurrentPacketCount == 0);
        deliver(pair.a, pair.b);
        CHECK(pair.a.events == "rn");
        CHECK(pair.b.events == "n");
        CHECK(pair.b.receive() == "one two ");
        CHECK(pair.b.send(pair.a, "three") == EOS_EResult::EOS_Success);
        deliver(pair.a, pair.b);
        CHECK(pair.a.receive() == "three ");
    }
}

TEST_CASE("an empty packet accepts a waiting request and arrives") {
    asked_pair pair;
    CHECK(pair.a.send(pair.b, "", true, true) == EOS_EResult::EOS_Success);
    deliver(pair.a, pair.b);
    CHECK(pair.a.events == "rn");
    CHECK(pair.b.events == "n");
    CHECK(pair.b.queues().IncomingPacketQueueCurrentPacketCount == 1);
    CHECK(pair.b.queues().IncomingPacketQueueCurrentSizeBytes == 0);
}

TEST_CASE("sending without auto-accept leaves a waiting request as it is") {
    asked_pair pair;
    CHECK(pair.a.send(pair.b, "one", true, true, true) == EOS_EResult::EOS_NoConnection);
    CHECK(pair.a.sent.empty());
    CHECK(pair.a.queues().OutgoingPacketQueueCurrentPacketCount == 0);
    pair.a.frame();
    CHECK(pair.a.events == "r");
    CHECK(pair.a.accept(pair.b) == EOS_EResult::EOS_Success);
    CHECK(pair.a.send(pair.b, "two", true, false, true) == EOS_EResult::EOS_Success);
    deliver(pair.a, pair.b);
    CHECK(pair.a.events == "rn");
    CHECK(pair.b.events == "n");
    CHECK(pair.b.receive() == "two ");
}

TEST_CASE("without auto-accept a connection the game asked for itself counts as accepted") {
    player a(low_seed);
    player b(high_seed);
    a.use_test_transport();
    CHECK(a.send(b, "none", true, true, true) == EOS_EResult::EOS_NoConnection);
    CHECK(a.sent.empty());
    REQUIRE(a.accept(b) == EOS_EResult::EOS_Success);
    CHECK(a.send(b, "one", true, true, true) == EOS_EResult::EOS_Success);
    a.lose(b);
    CHECK(a.send(b, "two", true, true, true) == EOS_EResult::EOS_Success);
    CHECK(a.queues().OutgoingPacketQueueCurrentPacketCount == 2);
}

TEST_CASE("a full outgoing queue does not keep a waiting request from being accepted") {
    asked_pair pair;
    player third(0x41);
    EOS_P2P_SetPacketQueueSizeOptions limit = {};
    limit.ApiVersion = EOS_P2P_SETPACKETQUEUESIZE_API_LATEST;
    limit.OutgoingPacketQueueMaxSizeBytes = 3;
    REQUIRE(pair.a.p2p.set_packet_queue_size(&limit) == EOS_EResult::EOS_Success);
    REQUIRE(pair.a.send(third, "one", true, true) == EOS_EResult::EOS_Success);
    REQUIRE(pair.a.send(third, "two", true, true) == EOS_EResult::EOS_LimitExceeded);
    pair.a.sent.clear();
    CHECK(pair.a.send(pair.b, "three", true, true) == EOS_EResult::EOS_Success);
    deliver(pair.a, pair.b);
    CHECK(pair.a.events == "rn");
    CHECK(pair.b.receive() == "three ");
}

TEST_CASE("a packet that is too large does not accept a waiting request") {
    asked_pair pair;
    const std::string large(EOS_P2P_MAX_PACKET_SIZE + 1, 'x');
    CHECK(pair.a.send(pair.b, large) == EOS_EResult::EOS_LimitExceeded);
    CHECK(pair.a.sent.empty());
    pair.a.frame();
    CHECK(pair.a.events == "r");
}

TEST_CASE("a peer that takes its request back is forgotten without a closed event") {
    asked_pair pair;
    CHECK(pair.b.close(pair.a) == EOS_EResult::EOS_Success);
    deliver(pair.a, pair.b);
    CHECK(pair.a.events == "r");
    CHECK(pair.b.events == "c");
    CHECK(pair.a.send(pair.b, "one", true, true, true) == EOS_EResult::EOS_NoConnection);
}

TEST_CASE("a game that closes a request it never accepted hears no closed event") {
    for (int every = 0; every < 2; every++) {
        CAPTURE(every);
        asked_pair pair;
        if (every == 1) {
            EOS_P2P_SocketId socket = socket_named("game");
            EOS_P2P_CloseConnectionsOptions options = {};
            options.ApiVersion = EOS_P2P_CLOSECONNECTIONS_API_LATEST;
            options.LocalUserId = player::handle(pair.a.id());
            options.SocketId = &socket;
            CHECK(pair.a.p2p.close_connections(&options) == EOS_EResult::EOS_Success);
        } else {
            CHECK(pair.a.close(pair.b) == EOS_EResult::EOS_Success);
        }
        deliver(pair.a, pair.b);
        CHECK(pair.a.events == "r");
        CHECK(pair.b.events == "c");
        CHECK(pair.b.reason == EOS_EConnectionClosedReason::EOS_CCR_ClosedByPeer);
    }
}

TEST_CASE("a request that is gone before the game hears it is not reported") {
    for (int how = 0; how < 3; how++) {
        CAPTURE(how);
        player a(low_seed);
        player b(high_seed);
        a.use_test_transport();
        b.use_test_transport();
        REQUIRE(b.accept(a) == EOS_EResult::EOS_Success);
        REQUIRE(b.accept(a, "voice") == EOS_EResult::EOS_Success);
        REQUIRE(b.sent.size() == 2);
        a.p2p.on_network_message(b.sent[0]);
        if (how != 1) {
            a.p2p.on_network_message(b.sent[1]);
        }
        b.sent.clear();
        if (how == 0) {
            REQUIRE(b.close(a) == EOS_EResult::EOS_Success);
            deliver(a, b);
        } else if (how == 1) {
            a.lose(b);
        } else {
            REQUIRE(a.close(b) == EOS_EResult::EOS_Success);
        }
        a.frame();
        CHECK(a.events == (how == 1 ? "" : "r"));
        CHECK(a.sockets == (how == 1 ? "" : "v"));
    }
}

TEST_CASE("a lost peer takes every socket of its own and nothing of another peer") {
    open_pair pair(300);
    pair.open("voice");
    player third(0x41);
    third.use_test_transport();
    REQUIRE(pair.a.accept(third) == EOS_EResult::EOS_Success);
    deliver(pair.a, third);
    REQUIRE(third.accept(pair.a) == EOS_EResult::EOS_Success);
    deliver(pair.a, third);
    pair.forget_events();

    pair.a.lose(pair.b);
    pair.a.frame();
    CHECK(pair.a.events == "ii");
    CHECK(pair.a.sockets == "gv");
    pair.a.frames_for(400);
    CHECK(pair.a.events == "iicc");
    CHECK(pair.a.sockets == "gvgv");
    pair.a.sent.clear();
    CHECK(third.send(pair.a, "still") == EOS_EResult::EOS_Success);
    deliver(pair.a, third);
    CHECK(pair.a.receive() == "still ");
}

TEST_CASE("a game that closes an interrupted connection hears closed once") {
    open_pair pair(200);
    pair.lose();
    CHECK(pair.a.close(pair.b) == EOS_EResult::EOS_Success);
    pair.a.frame();
    CHECK(pair.a.events == "ic");
    CHECK(pair.a.reason == EOS_EConnectionClosedReason::EOS_CCR_ClosedByLocalUser);
    pair.a.frames_for(300);
    CHECK(pair.a.events == "ic");
    pair.a.sent.clear();
    pair.a.meet(pair.b);
    CHECK(pair.a.sent.empty());
}

TEST_CASE("accepting an interrupted connection again changes nothing") {
    open_pair pair;
    pair.lose();
    CHECK(pair.a.accept(pair.b) == EOS_EResult::EOS_Success);
    pair.a.frame();
    CHECK(pair.a.events == "i");
    pair.meet();
    CHECK(pair.a.events == "ib");
    CHECK(pair.b.events == "ib");
}

TEST_CASE("what a game sends to an interrupted peer waits for it in order") {
    open_pair pair;
    pair.lose();
    CHECK(pair.a.send(pair.b, "one") == EOS_EResult::EOS_Success);
    CHECK(pair.a.send(pair.b, "lost", false) == EOS_EResult::EOS_Success);
    CHECK(pair.a.send(pair.b, "two", false, true) == EOS_EResult::EOS_Success);
    CHECK(pair.a.send(pair.b, "three", true, false, true) == EOS_EResult::EOS_Success);
    CHECK(pair.a.queues().OutgoingPacketQueueCurrentPacketCount == 3);

    EOS_P2P_SetPacketQueueSizeOptions limit = {};
    limit.ApiVersion = EOS_P2P_SETPACKETQUEUESIZE_API_LATEST;
    limit.OutgoingPacketQueueMaxSizeBytes = 12;
    REQUIRE(pair.a.p2p.set_packet_queue_size(&limit) == EOS_EResult::EOS_Success);
    CHECK(pair.a.send(pair.b, "four") == EOS_EResult::EOS_LimitExceeded);
    CHECK(pair.a.send(pair.b, "lost", false) == EOS_EResult::EOS_Success);

    pair.meet();
    CHECK(pair.b.receive() == "one two three ");
    CHECK(pair.a.queues().OutgoingPacketQueueCurrentPacketCount == 0);
}

TEST_CASE("unread packets stay readable while interrupted and both queues end with the connection") {
    open_pair pair(300);
    CHECK(pair.b.send(pair.a, "one") == EOS_EResult::EOS_Success);
    CHECK(pair.b.send(pair.a, "two") == EOS_EResult::EOS_Success);
    deliver(pair.a, pair.b);
    pair.lose();
    CHECK(pair.a.queues().IncomingPacketQueueCurrentPacketCount == 2);
    CHECK(pair.a.receive() == "one two ");

    pair.meet();
    CHECK(pair.b.send(pair.a, "three") == EOS_EResult::EOS_Success);
    deliver(pair.a, pair.b);
    pair.lose();
    CHECK(pair.a.send(pair.b, "four") == EOS_EResult::EOS_Success);
    CHECK(pair.a.queues().IncomingPacketQueueCurrentPacketCount == 1);
    CHECK(pair.a.queues().OutgoingPacketQueueCurrentPacketCount == 1);
    pair.a.frames_for(400);
    CHECK(pair.a.queues().IncomingPacketQueueCurrentPacketCount == 0);
    CHECK(pair.a.queues().OutgoingPacketQueueCurrentPacketCount == 0);
}

TEST_CASE("a request nobody accepted leaves with its peer and is made again when it returns") {
    player a(low_seed, 200);
    player b(high_seed);
    a.use_test_transport();
    b.use_test_transport();
    REQUIRE(b.accept(a) == EOS_EResult::EOS_Success);
    deliver(a, b);
    REQUIRE(a.events == "r");
    a.lose(b);
    b.lose(a);
    a.frames_for(300);
    CHECK(a.events == "r");
    a.meet(b);
    b.meet(a);
    deliver(a, b);
    CHECK(a.events == "rr");
    CHECK(a.accept(b) == EOS_EResult::EOS_Success);
    deliver(a, b);
    CHECK(a.events == "rrn");
    CHECK(b.events == "n");
}

TEST_CASE("a connection the peer never agreed to is not interrupted and closes as failed") {
    player a(low_seed, 200);
    player b(high_seed);
    a.use_test_transport();
    REQUIRE(a.accept(b) == EOS_EResult::EOS_Success);
    a.frames_for(300);
    CHECK(a.events.empty());

    a.lose(b);
    a.meet(b);
    a.frames_for(300);
    CHECK(a.events.empty()); // back again, so it waits for the other game as before

    a.lose(b);
    a.frames_for(300);
    CHECK(a.events == "c");
    CHECK(a.reason == EOS_EConnectionClosedReason::EOS_CCR_ConnectionFailed);
}

TEST_CASE("a flood of connection events does not hide the end of an interrupted connection") {
    open_pair pair(900);
    player flooder(0x41);
    net_envelope close;
    p2p_data payload;
    payload.socket_name = "flood";
    payload.channel = 0;
    byte_writer writer;
    serialize(writer, payload);
    close.type_tag = static_cast<u16>(message_type::p2p_connection_close);
    close.source_id = flooder.id();
    close.payload = writer.data();

    pair.lose();
    // One pause ends the grace time, so the first of the three frames has to notice it.
    std::this_thread::sleep_for(ms(950));
    for (int frame = 0; frame < 3; frame++) {
        for (std::size_t i = 0; i < sdk_p2p::pending_connection_event_capacity(); i++) {
            pair.a.accept(flooder, "flood");
            pair.a.p2p.on_network_message(close);
        }
        pair.a.sent.clear();
        const std::size_t before = pair.a.events.size();
        pair.a.frame();
        CHECK(pair.a.events.size() - before == sdk_p2p::pending_connection_event_capacity());
    }
    std::size_t ended = 0;
    for (std::size_t i = 0; i < pair.a.events.size(); i++) {
        ended += pair.a.events[i] == 'c' && pair.a.sockets[i] == 'g';
    }
    CHECK(ended == 1);
}

TEST_CASE("the grace time does not run while the game does not") {
    open_pair pair(1300);
    pair.lose();
    std::this_thread::sleep_for(ms(1500));
    pair.a.frame();
    pair.a.frame();
    CHECK(pair.a.events == "i");
    pair.b.frame();
    pair.meet();
    pair.a.frames_for(500);
    CHECK(pair.a.events == "ib");
    CHECK(pair.b.events == "ib");
}

TEST_CASE("a connection the mesh had to replace comes back on both sides and carries packets") {
    for (int which = 0; which < 2; which++) {
        CAPTURE(which);
        REQUIRE(platform::net_init());
        player a(which == 0 ? low_seed : high_seed, 30000, 29310, mesh_port);
        player b(which == 0 ? high_seed : low_seed, 30000, 29320, mesh_port + 20);
        relay to_b(mesh_port + 20);
        a.side.config.replace_after = ms(500);
        b.side.config.replace_after = ms(500);
        a.side.dial(to_b.local.port);
        REQUIRE(a.side.start());
        REQUIRE(b.side.start());
        const auto until = [&](const std::string& a_events, const std::string& b_events) {
            const std::chrono::steady_clock::time_point end =
                std::chrono::steady_clock::now() + ms(8000);
            while ((a.events != a_events || b.events != b_events) &&
                   std::chrono::steady_clock::now() < end) {
                to_b.run();
                a.frame();
                b.frame();
                std::this_thread::sleep_for(ms(1));
            }
            return a.events == a_events && b.events == b_events;
        };
        REQUIRE(pump(a.side, b.side, [&]() {
            to_b.run();
            return meshed(a.side, b.side);
        }, 4000));
        REQUIRE(a.accept(b) == EOS_EResult::EOS_Success);
        REQUIRE(until("", "r"));
        REQUIRE(b.accept(a) == EOS_EResult::EOS_Success);
        REQUIRE(until("n", "rn"));

        to_b.deafen(true, true);
        CHECK(until("ni", "rni"));
        CHECK(a.send(b, "one") == EOS_EResult::EOS_Success);
        CHECK(until("nib", "rnib"));
        CHECK(a.send(b, "two") == EOS_EResult::EOS_Success);
        CHECK(b.send(a, "three") == EOS_EResult::EOS_Success);
        std::string at_a;
        std::string at_b;
        CHECK(pump(a.side, b.side, [&]() {
            to_b.run();
            at_a += a.receive();
            at_b += b.receive();
            return at_a == "three " && at_b == "one two ";
        }, 2000));
        a.frame();
        b.frame();
        CHECK(a.events == "nib");
        CHECK(b.events == "rnib");
        platform::net_shutdown();
    }
}

TEST_CASE("a restarted game that only sends is connected again over the mesh") {
    for (int which = 0; which < 2; which++) {
        CAPTURE(which);
        REQUIRE(platform::net_init());
        const u8 seed = which == 0 ? high_seed : low_seed;
        player a(which == 0 ? low_seed : high_seed, 30000, 29310, mesh_port);
        std::unique_ptr<player> b(new player(seed, 30000, 29320));
        b->side.dial(mesh_port);
        REQUIRE(a.side.start());
        REQUIRE(b->side.start());
        REQUIRE(pump(a.side, b->side, [&]() { return meshed(a.side, b->side); }, 4000));
        REQUIRE(b->send(a, "", true, true) == EOS_EResult::EOS_Success);
        REQUIRE(until(a, *b, "r", ""));
        REQUIRE(a.accept(*b) == EOS_EResult::EOS_Success);
        REQUIRE(until(a, *b, "rn", "n"));

        b.reset();
        b.reset(new player(seed, 30000, 29320));
        b->side.dial(mesh_port);
        REQUIRE(b->side.start());
        REQUIRE(until(a, *b, "rni", "r"));
        CHECK(b->send(a, "", true, true) == EOS_EResult::EOS_Success);
        CHECK(until(a, *b, "rnib", "rn"));
        CHECK(a.send(*b, "one") == EOS_EResult::EOS_Success);
        CHECK(b->send(a, "two") == EOS_EResult::EOS_Success);
        std::string at_a;
        std::string at_b;
        CHECK(pump(a.side, b->side, [&]() {
            at_a += a.receive();
            at_b += b->receive();
            return at_a == "  two " && at_b == "one ";
        }, 2000));
        a.frame();
        b->frame();
        CHECK(a.events == "rnib");
        CHECK(b->events == "rn");
        b.reset();
        platform::net_shutdown();
    }
}

TEST_CASE("a restarted game that never answers hears a request and nothing else") {
    REQUIRE(platform::net_init());
    player a(low_seed, 3000, 29310, mesh_port);
    std::unique_ptr<player> b(new player(high_seed, 30000, 29320));
    b->side.dial(mesh_port);
    REQUIRE(a.side.start());
    REQUIRE(b->side.start());
    REQUIRE(pump(a.side, b->side, [&]() { return meshed(a.side, b->side); }, 4000));
    REQUIRE(b->accept(a) == EOS_EResult::EOS_Success);
    REQUIRE(until(a, *b, "r", ""));
    REQUIRE(a.accept(*b) == EOS_EResult::EOS_Success);
    REQUIRE(until(a, *b, "rn", "n"));

    b.reset();
    b.reset(new player(high_seed, 30000, 29320));
    b->side.dial(mesh_port);
    REQUIRE(b->side.start());
    REQUIRE(until(a, *b, "rni", "r"));
    CHECK(until(a, *b, "rnic", "r"));
    CHECK(a.reason == EOS_EConnectionClosedReason::EOS_CCR_ConnectionClosed);
    // The close reaches the other game within these frames.
    pump(a.side, b->side, []() { return false; }, 200);
    b->frame();
    CHECK(b->events == "r");
    CHECK(b->send(a, "", true, true, true) == EOS_EResult::EOS_NoConnection);
    CHECK(meshed(a.side, b->side));
    b.reset();
    platform::net_shutdown();
}

TEST_CASE("a packet the mesh does not take is refused and can be sent again") {
    open_pair pair;
    pair.a.room = 1;
    CHECK(pair.a.send(pair.b, "one") == EOS_EResult::EOS_Success);
    CHECK(pair.a.send(pair.b, "two") == EOS_EResult::EOS_LimitExceeded);
    CHECK(pair.a.send(pair.b, "two", true, true) == EOS_EResult::EOS_LimitExceeded);
    CHECK(pair.a.send(pair.b, "any", false) == EOS_EResult::EOS_LimitExceeded);
    CHECK(pair.a.queues().OutgoingPacketQueueCurrentPacketCount == 0);
    pair.a.room = 2;
    CHECK(pair.a.send(pair.b, "two") == EOS_EResult::EOS_Success);
    CHECK(pair.a.send(pair.b, "any", false) == EOS_EResult::EOS_Success);
    deliver(pair.a, pair.b);
    CHECK(pair.b.receive() == "one two any ");
}

TEST_CASE("held packets the mesh does not take yet stay held in order") {
    open_pair pair;
    pair.lose();
    CHECK(pair.a.send(pair.b, "one") == EOS_EResult::EOS_Success);
    CHECK(pair.a.send(pair.b, "two") == EOS_EResult::EOS_Success);
    CHECK(pair.a.send(pair.b, "three") == EOS_EResult::EOS_Success);
    pair.a.room = 3; // the request, the answer and one packet
    pair.meet();
    CHECK(pair.a.events == "ib");
    CHECK(pair.b.events == "ib");
    CHECK(pair.b.receive() == "one ");
    CHECK(pair.a.queues().OutgoingPacketQueueCurrentPacketCount == 2);

    pair.a.room = 1;
    CHECK(pair.a.send(pair.b, "four") == EOS_EResult::EOS_LimitExceeded);
    CHECK(pair.a.queues().OutgoingPacketQueueCurrentPacketCount == 1);
    pair.a.room = 2;
    pair.a.frame();
    CHECK(pair.a.queues().OutgoingPacketQueueCurrentPacketCount == 0);
    CHECK(pair.a.send(pair.b, "four") == EOS_EResult::EOS_Success);
    deliver(pair.a, pair.b);
    CHECK(pair.b.receive() == "two three four ");
}

TEST_CASE("closing an open connection drops what is still held") {
    open_pair pair;
    pair.lose();
    CHECK(pair.a.send(pair.b, "old") == EOS_EResult::EOS_Success);
    pair.a.room = 2; // the request and the answer
    pair.meet();
    CHECK(pair.a.queues().OutgoingPacketQueueCurrentPacketCount == 1);
    pair.a.room = 100;
    CHECK(pair.a.close(pair.b) == EOS_EResult::EOS_Success);
    CHECK(pair.a.queues().OutgoingPacketQueueCurrentPacketCount == 0);
    deliver(pair.a, pair.b);
    pair.open("game");
    CHECK(pair.b.receive() == "");
}

TEST_CASE("an answer the mesh does not take yet goes out before any packet") {
    for (int way = 0; way < 3; way++) {
        CAPTURE(way);
        asked_pair pair;
        pair.a.room = 0;
        if (way == 0) {
            CHECK(pair.a.accept(pair.b) == EOS_EResult::EOS_Success);
        } else {
            CHECK(pair.a.send(pair.b, "one") == EOS_EResult::EOS_LimitExceeded);
        }
        pair.a.room = 100;
        pair.a.refused = message_type::p2p_connect_response;
        CHECK(pair.a.send(pair.b, "one") == EOS_EResult::EOS_LimitExceeded);
        CHECK(pair.a.sent.empty());
        pair.a.refused = message_type::none;
        if (way == 1) {
            pair.a.frame();
            CHECK(pair.a.sent.size() == 1);
        }
        CHECK(pair.a.send(pair.b, "one") == EOS_EResult::EOS_Success);
        pair.a.frame();
        CHECK(pair.a.sent.size() == 2);
        deliver(pair.a, pair.b);
        CHECK(pair.a.events == "rn");
        CHECK(pair.b.events == "n");
        CHECK(pair.b.receive() == "one ");
    }
}

TEST_CASE("a request the mesh does not take yet is made on a later tick") {
    for (int way = 0; way < 2; way++) {
        CAPTURE(way);
        player a(low_seed);
        player b(high_seed);
        a.use_test_transport();
        b.use_test_transport();
        a.room = 0;
        if (way == 0) {
            CHECK(a.accept(b) == EOS_EResult::EOS_Success);
        }
        CHECK(a.send(b, "one", true, true) == EOS_EResult::EOS_Success);
        a.room = 100;
        a.frame();
        a.frame();
        CHECK(a.sent.size() == 1);
        deliver(a, b);
        CHECK(b.events == "r");
        CHECK(b.accept(a) == EOS_EResult::EOS_Success);
        deliver(a, b);
        CHECK(a.events == "n");
        CHECK(b.receive() == "one ");
    }
}

TEST_CASE("an interrupted connection comes back though the mesh takes nothing at first") {
    for (int way = 0; way < 3; way++) {
        CAPTURE(way);
        open_pair pair;
        if (way == 2) {
            pair.b.lose(pair.a); // a never noticed
        } else {
            pair.lose();
        }
        pair.a.room = 0;
        if (way == 0) {
            pair.a.meet(pair.b);
        } else {
            pair.b.meet(pair.a);
            deliver(pair.a, pair.b);
        }
        CHECK(pair.b.events == "i");
        pair.a.room = 100;
        pair.a.frame();
        deliver(pair.a, pair.b);
        CHECK(pair.a.events == (way == 2 ? "" : "ib"));
        CHECK(pair.b.events == "ib");
    }
}

TEST_CASE("a peer that stops reading loses no packet the game was told is sent") {
    REQUIRE(platform::net_init());
    player a(low_seed, 30000, 29310, mesh_port);
    player b(high_seed, 30000, 29320, mesh_port + 20);
    relay to_b(mesh_port + 20);
    a.side.dial(to_b.local.port);
    REQUIRE(a.side.start());
    REQUIRE(b.side.start());
    const auto run_until = [&](const std::function<bool()>& done) {
        return pump(a.side, b.side, [&]() {
            for (int i = 0; i < 64; i++) {
                to_b.run();
            }
            a.callbacks.tick();
            b.callbacks.tick();
            return done();
        }, 10000);
    };
    REQUIRE(run_until([&]() { return meshed(a.side, b.side); }));
    REQUIRE(a.accept(b) == EOS_EResult::EOS_Success);
    REQUIRE(run_until([&]() { return b.events == "r"; }));
    REQUIRE(b.accept(a) == EOS_EResult::EOS_Success);
    REQUIRE(run_until([&]() { return a.events == "n"; }));

    to_b.deafen(false, true);
    std::string expected;
    std::string read;
    int count = 0;
    const auto send_next = [&]() {
        std::string packet = std::to_string(count);
        packet.resize(EOS_P2P_MAX_PACKET_SIZE, '.');
        if (a.send(b, packet) != EOS_EResult::EOS_Success) {
            return false;
        }
        count++;
        expected += packet.substr(0, 64) + " "; // receive() reads that much of each
        return true;
    };
    while (count < 20000 && send_next()) {
    }
    CHECK(count < 20000);
    to_b.deafen(false, false);
    CHECK(run_until([&]() {
        read += b.receive();
        return read.size() >= expected.size();
    }));
    CHECK(send_next());
    run_until([&]() {
        read += b.receive();
        return read.size() >= expected.size();
    });
    CHECK((read == expected));
    CHECK(a.send(b, "any", false) == EOS_EResult::EOS_Success);
    CHECK(a.side.router.datagrams_sent() == 1);
    CHECK(a.events == "n");
    CHECK(b.events == "rn");
    platform::net_shutdown();
}

TEST_CASE("a close the mesh does not take yet is made on a later tick") {
    for (int way = 0; way < 3; way++) {
        CAPTURE(way);
        open_pair pair;
        const auto close = [&]() {
            EOS_P2P_SocketId socket = socket_named("game");
            EOS_P2P_CloseConnectionsOptions options = {};
            options.ApiVersion = EOS_P2P_CLOSECONNECTIONS_API_LATEST;
            options.LocalUserId = player::handle(pair.a.id());
            options.SocketId = &socket;
            return way == 2 ? pair.a.p2p.close_connections(&options)
                            : pair.a.close(pair.b, way == 0 ? "game" : 0);
        };
        CHECK(pair.a.send(pair.b, "last") == EOS_EResult::EOS_Success);
        pair.a.room = 0;
        CHECK(close() == EOS_EResult::EOS_Success);
        CHECK(close() == EOS_EResult::EOS_Success);
        pair.a.frame();
        CHECK(pair.a.events == "c");
        CHECK(pair.a.reason == EOS_EConnectionClosedReason::EOS_CCR_ClosedByLocalUser);
        CHECK(pair.a.send(pair.b, "more", true, true, true) == EOS_EResult::EOS_NoConnection);

        CHECK(pair.b.send(pair.a, "nothing") == EOS_EResult::EOS_Success);
        deliver(pair.a, pair.b);
        CHECK(pair.b.receive() == "last ");
        CHECK(pair.b.events == "");
        pair.a.room = 100;
        pair.a.frame();
        pair.a.frame();
        CHECK(pair.a.sent.size() == 1);
        deliver(pair.a, pair.b);
        CHECK(pair.b.events == "c");
        CHECK(pair.b.reason == EOS_EConnectionClosedReason::EOS_CCR_ClosedByPeer);
        CHECK(pair.a.events == "c");
        CHECK(pair.a.receive() == "");

        CHECK(pair.b.accept(pair.a) == EOS_EResult::EOS_Success);
        deliver(pair.a, pair.b);
        CHECK(pair.a.events == "cr");
    }
}

TEST_CASE("a request turned down while the mesh takes nothing is turned down later") {
    asked_pair pair;
    pair.a.room = 0;
    CHECK(pair.a.close(pair.b) == EOS_EResult::EOS_Success);
    CHECK(pair.b.accept(pair.a) == EOS_EResult::EOS_Success);
    deliver(pair.a, pair.b);
    pair.a.room = 100;
    pair.a.frame();
    deliver(pair.a, pair.b);
    CHECK(pair.a.events == "r");
    CHECK(pair.b.events == "c");
}

TEST_CASE("a connection opened again before the peer has the close is a new one") {
    for (int way = 0; way < 2; way++) {
        CAPTURE(way);
        open_pair pair;
        pair.a.room = 0;
        CHECK(pair.a.close(pair.b) == EOS_EResult::EOS_Success);
        if (way == 0) {
            CHECK(pair.a.accept(pair.b) == EOS_EResult::EOS_Success);
        }
        CHECK(pair.a.send(pair.b, "new", true, true, way == 0) == EOS_EResult::EOS_Success);
        CHECK(pair.b.send(pair.a, "old") == EOS_EResult::EOS_Success);
        deliver(pair.a, pair.b);
        CHECK(pair.a.events == "c");
        pair.a.room = 100;
        pair.a.refused = message_type::p2p_connection_close;
        pair.a.frame();
        CHECK(pair.a.sent.empty());
        pair.a.refused = message_type::none;
        pair.a.frame();
        pair.a.frame();
        CHECK(pair.a.sent.size() == 2);
        deliver(pair.a, pair.b);
        CHECK(pair.b.events == "cr");
        CHECK(pair.b.accept(pair.a) == EOS_EResult::EOS_Success);
        deliver(pair.a, pair.b);
        CHECK(pair.a.events == "cn");
        CHECK(pair.b.events == "crn");
        CHECK(pair.a.receive() == "");
        CHECK(pair.b.receive() == "new ");
    }
}

TEST_CASE("a yes to the closed connection does not open the new one") {
    for (int way = 0; way < 2; way++) {
        CAPTURE(way);
        player a(low_seed);
        player b(high_seed);
        a.use_test_transport();
        b.use_test_transport();
        player& first = way == 0 ? a : b;
        player& second = way == 0 ? b : a;
        CHECK(first.accept(second) == EOS_EResult::EOS_Success);
        deliver(a, b);
        a.room = 0;
        CHECK(a.close(b) == EOS_EResult::EOS_Success);
        CHECK(a.accept(b) == EOS_EResult::EOS_Success);
        CHECK(b.accept(a) == EOS_EResult::EOS_Success); // an answer, or the request once more
        deliver(a, b);
        CHECK(a.events == (way == 0 ? "c" : "r"));
        a.room = 100;
        a.frame();
        deliver(a, b);
        CHECK(b.events == (way == 0 ? "rncr" : "cr"));
        CHECK(b.accept(a) == EOS_EResult::EOS_Success);
        CHECK(b.send(a, "hello") == EOS_EResult::EOS_Success);
        deliver(a, b);
        CHECK(a.events == (way == 0 ? "cn" : "rn"));
        CHECK(a.receive() == "hello ");
    }
}

TEST_CASE("a peer that closes too needs no close and does not end the new connection") {
    for (int way = 0; way < 2; way++) {
        CAPTURE(way);
        open_pair pair;
        pair.a.room = 0;
        CHECK(pair.a.close(pair.b) == EOS_EResult::EOS_Success);
        if (way == 1) {
            CHECK(pair.a.accept(pair.b) == EOS_EResult::EOS_Success);
        }
        CHECK(pair.b.close(pair.a) == EOS_EResult::EOS_Success);
        deliver(pair.a, pair.b);
        pair.a.room = 100;
        pair.a.frame();
        CHECK(pair.a.sent.size() == (way == 0 ? 0 : 1));
        deliver(pair.a, pair.b);
        CHECK(pair.a.events == "c");
        CHECK(pair.b.events == (way == 0 ? "c" : "cr"));
    }
}

TEST_CASE("a peer that closes too and asks anew is heard") {
    open_pair pair;
    pair.a.room = 0;
    CHECK(pair.a.close(pair.b) == EOS_EResult::EOS_Success);
    CHECK(pair.b.close(pair.a) == EOS_EResult::EOS_Success);
    CHECK(pair.b.accept(pair.a) == EOS_EResult::EOS_Success);
    deliver(pair.a, pair.b);
    CHECK(pair.a.events == "cr");
}

TEST_CASE("a close the mesh never took does not reach the peer it meets again") {
    for (int way = 0; way < 4; way++) {
        CAPTURE(way);
        open_pair pair;
        pair.a.room = 0;
        CHECK(pair.a.close(pair.b) == EOS_EResult::EOS_Success);
        if (way % 2 == 1) {
            CHECK(pair.a.accept(pair.b) == EOS_EResult::EOS_Success);
        }
        pair.b.lose(pair.a);
        if (way < 2) { // else a never noticed
            pair.a.lose(pair.b);
            pair.a.frame();
        }
        pair.a.room = 100;
        pair.meet();
        CHECK(pair.a.events == (way % 2 == 0 ? "cr" : "cn"));
        CHECK(pair.b.events == (way % 2 == 0 ? "i" : "ib"));
    }
}

TEST_CASE("the close at the end of the grace time is made again too") {
    open_pair pair(300);
    pair.a.lose(pair.b);
    pair.a.meet(pair.b);
    pair.a.room = 0;
    for (int i = 0; i < 5000 && pair.a.events != "ic"; i++) {
        pair.a.frame();
        std::this_thread::sleep_for(ms(1));
    }
    CHECK(pair.a.events == "ic");
    pair.a.room = 100;
    pair.a.frame();
    CHECK(pair.a.sent.size() == 2); // the request and the close
    deliver(pair.a, pair.b);
    CHECK(pair.a.events == "ic");
    CHECK(pair.b.events == "c");
}

TEST_CASE("a packet sent before the game hears of a close opens no connection") {
    open_pair pair(100);
    pair.a.lose(pair.b);
    pair.a.sent.clear();
    for (int i = 0; i < 5000 && pair.a.sent.empty(); i++) {
        pair.a.frame();
        std::this_thread::sleep_for(ms(1));
    }
    REQUIRE(pair.a.sent.size() == 1); // the close, one frame before its event
    REQUIRE(pair.a.events == "i");
    CHECK(pair.a.send(pair.b, "late", false) == EOS_EResult::EOS_Success);
    CHECK(pair.a.send(pair.b, "later", true, true) == EOS_EResult::EOS_Success);
    CHECK(pair.a.sent.size() == 1);
    pair.a.frame();
    CHECK(pair.a.events == "ic");
    CHECK(pair.a.reason == EOS_EConnectionClosedReason::EOS_CCR_ConnectionClosed);
    CHECK(pair.a.close(pair.b) == EOS_EResult::EOS_Success);
    pair.a.frame();
    CHECK(pair.a.events == "ic");
    CHECK(pair.a.send(pair.b, "anew") == EOS_EResult::EOS_Success);
    CHECK(pair.a.sent.size() == 2);
}

TEST_CASE("a close nobody takes is given up after the grace time, a connection opened anew is not") {
    for (int way = 0; way < 2; way++) {
        CAPTURE(way);
        open_pair pair(300);
        pair.a.room = 0;
        CHECK(pair.a.close(pair.b) == EOS_EResult::EOS_Success);
        if (way == 1) {
            CHECK(pair.a.accept(pair.b) == EOS_EResult::EOS_Success);
        }
        pair.a.frames_for(400);
        pair.a.room = 100;
        pair.a.frame();
        CHECK(pair.a.sent.size() == (way == 0 ? 0 : 2));
        CHECK(pair.a.events == "c");
    }
}

TEST_CASE("closes that wait do not keep the game from opening another connection") {
    open_pair pair;
    for (int i = 1; i < EOS_P2P_MAX_CONNECTIONS; i++) {
        REQUIRE(pair.a.accept(pair.b, std::to_string(i).c_str()) == EOS_EResult::EOS_Success);
    }
    CHECK(pair.a.accept(pair.b, "new") == EOS_EResult::EOS_LimitExceeded);
    pair.a.room = 0;
    CHECK(pair.a.close(pair.b, 0) == EOS_EResult::EOS_Success);
    CHECK(pair.a.accept(pair.b, "new") == EOS_EResult::EOS_Success);
    pair.a.sent.clear();
    pair.a.room = 100;
    pair.a.frame();
    CHECK(pair.a.sent.size() == EOS_P2P_MAX_CONNECTIONS); // one close less, and the request
}

TEST_CASE("a peer that reads again hears that the connection was closed meanwhile") {
    REQUIRE(platform::net_init());
    player a(low_seed, 30000, 29310, mesh_port);
    player b(high_seed, 30000, 29320, mesh_port + 20);
    relay to_b(mesh_port + 20);
    a.side.dial(to_b.local.port);
    REQUIRE(a.side.start());
    REQUIRE(b.side.start());
    const auto run_until = [&](const std::function<bool()>& done) {
        return pump(a.side, b.side, [&]() {
            for (int i = 0; i < 64; i++) {
                to_b.run();
            }
            a.callbacks.tick();
            b.callbacks.tick();
            return done();
        }, 10000);
    };
    REQUIRE(run_until([&]() { return meshed(a.side, b.side); }));
    REQUIRE(a.accept(b) == EOS_EResult::EOS_Success);
    REQUIRE(run_until([&]() { return b.events == "r"; }));
    REQUIRE(b.accept(a) == EOS_EResult::EOS_Success);
    REQUIRE(run_until([&]() { return a.events == "n"; }));

    to_b.deafen(false, true);
    std::string packet(EOS_P2P_MAX_PACKET_SIZE, '.');
    for (int count = 0; count < 20000; count++) {
        if (a.send(b, packet) == EOS_EResult::EOS_Success) {
            continue;
        }
        if (packet.empty()) {
            break;
        }
        packet.pop_back();
    }
    REQUIRE(packet.empty());
    CHECK(a.close(b) == EOS_EResult::EOS_Success);
    to_b.deafen(false, false);
    CHECK(run_until([&]() { return b.events == "rnc"; }));
    CHECK(a.events == "nc");
    platform::net_shutdown();
}
