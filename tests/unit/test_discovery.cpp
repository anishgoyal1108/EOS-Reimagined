#include "doctest.h"

#include <chrono>
#include <functional>
#include <string>
#include <thread>
#include <vector>

#include <cstring>

#include "eos_types.h"

#include "common/byte_buffer.h"
#include "common/ids.h"
#include "core/callback_manager.h"
#include "core/i_run_network.h"
#include "core/settings.h"
#include "core/ui_event_store.h"
#include "interfaces/connect.h"
#include "interfaces/friends.h"
#include "interfaces/p2p.h"
#include "interfaces/lobby.h"
#include "interfaces/presence.h"
#include "interfaces/sessions.h"
#include "interfaces/userinfo.h"
#include "core/config.h"
#include "core/peer_fp.h"
#include "core/runtime.h"
#include "core/tracer.h"
#include "net/message_router.h"
#include "net/messages.h"
#include "net/wire.h"
#include "platform/socket.h"

#include "fixed_profile.h"
#include "regex_cases.h"

using namespace eosr;

namespace {

// The title is part of the product user id.
const char* const test_game = "same-game";

identity& alice_profile() {
    static identity profile;
    static const bool ready = (test::seed_profile(profile, 0xa1), true);
    (void)ready;
    return profile;
}

identity& bob_profile() {
    static identity profile;
    static const bool ready = (test::seed_profile(profile, 0xb2), true);
    (void)ready;
    return profile;
}

std::string alice_id() { return test::id_in(alice_profile(), test_game); }
std::string bob_id() { return test::id_in(bob_profile(), test_game); }

// Records the peer-lifecycle envelopes the router synthesizes, and any payload it carries.
struct event_listener : i_run_network {
    std::vector<std::string> connected;
    std::vector<std::string> disconnected;
    std::vector<std::string> messages;

    bool on_network_message(const net_envelope& msg) {
        if (msg.type_tag == static_cast<u16>(message_type::peer_connected)) {
            connected.push_back(msg.source_id);
        } else if (msg.type_tag == static_cast<u16>(message_type::peer_disconnected)) {
            disconnected.push_back(msg.source_id);
        } else {
            byte_reader reader(msg.payload.data(), msg.payload.size());
            emu_infos info;
            if (deserialize(reader, info)) {
                messages.push_back(info.username);
            }
        }
        return true;
    }
};

// Counts frames and flags any that failed to decode, which is what a truncated stream looks like.
struct counting_listener : i_run_network {
    int count;
    int corrupt;

    counting_listener() : count(0), corrupt(0) {}

    bool on_network_message(const net_envelope& msg) {
        byte_reader reader(msg.payload.data(), msg.payload.size());
        emu_infos info;
        if (deserialize(reader, info)) {
            count++;
        } else {
            corrupt++;
        }
        return true;
    }
};

// A private discovery range on loopback, so the tests never advertise onto the real network.
net_config discovery_config(u16 first) {
    net_config config;
    config.discovery_port_first = first;
    config.discovery_port_last = static_cast<u16>(first + 3);
    config.broadcast_addresses.push_back(platform::ip_loopback);
    return config;
}

net_config seeded_config(u16 first) {
    net_config config;
    config.discovery_port_first = first;
    config.discovery_port_last = static_cast<u16>(first + 3);
    config.broadcast_addresses.push_back(0xc0000201u); // TEST-NET-1, never a local broadcast
    config.peer_seed_addresses.push_back(platform::ip_loopback);
    return config;
}

bool start_router(message_router& router, const identity& profile, const std::string& game,
                  u16 first) {
    router.set_identity(profile, game, "", "");
    router.set_config(discovery_config(first));
    return router.start();
}

net_envelope make_hello(const std::string& source, const std::string& dest,
                        const std::string& username) {
    emu_infos info;
    info.username = username;
    byte_writer writer;
    serialize(writer, info);
    net_envelope envelope;
    envelope.type_tag = static_cast<u16>(message_type::emu_infos_response);
    envelope.source_id = source;
    envelope.dest_id = dest;
    envelope.payload = writer.data();
    return envelope;
}

// Over real sockets and in real time.
template <class predicate>
void pump(message_router& a, message_router& b, predicate done, int max_ms = 4000) {
    for (int elapsed = 0; elapsed < max_ms && !done(); elapsed += 10) {
        a.cb_run_frame();
        b.cb_run_frame();
        if (!done()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
}

} // namespace

TEST_CASE("two instances discover each other and mesh over loopback") {
    REQUIRE(platform::net_init());
    message_router alice;
    message_router bob;
    REQUIRE(start_router(alice, alice_profile(), "same-game", 45710));
    REQUIRE(start_router(bob, bob_profile(), "same-game", 45710));

    event_listener alice_events;
    event_listener bob_events;
    alice.register_listener(message_type::peer_connected, &alice_events);
    bob.register_listener(message_type::peer_connected, &bob_events);

    pump(alice, bob, [&]() {
        return !alice.peer_ids().empty() && !bob.peer_ids().empty();
    });

    REQUIRE(alice.peer_ids().size() == 1);
    REQUIRE(bob.peer_ids().size() == 1);
    CHECK(alice.peer_ids()[0] == bob_id());
    CHECK(bob.peer_ids()[0] == alice_id());

    // Each side was told its peer arrived.
    REQUIRE(alice_events.connected.size() == 1);
    CHECK(alice_events.connected[0] == bob_id());
    REQUIRE(bob_events.connected.size() == 1);
    CHECK(bob_events.connected[0] == alice_id());

    alice.stop();
    bob.stop();
    platform::net_shutdown();
}

TEST_CASE("two instances mesh through unicast seeds over the configured discovery range") {
    REQUIRE(platform::net_init());
    message_router alice;
    message_router bob;
    alice.set_identity(alice_profile(), test_game, "", "");
    bob.set_identity(bob_profile(), test_game, "", "");
    alice.set_config(seeded_config(45900));
    bob.set_config(seeded_config(45900));
    REQUIRE(alice.start());
    REQUIRE(bob.start());

    pump(alice, bob, [&]() {
        return !alice.peer_ids().empty() && !bob.peer_ids().empty();
    });

    REQUIRE(alice.peer_ids().size() == 1);
    REQUIRE(bob.peer_ids().size() == 1);
    CHECK(alice.peer_ids()[0] == bob_id());
    CHECK(bob.peer_ids()[0] == alice_id());

    alice.stop();
    bob.stop();
    platform::net_shutdown();
}

TEST_CASE("a meshed peer receives a directly addressed message") {
    REQUIRE(platform::net_init());
    message_router alice;
    message_router bob;
    REQUIRE(start_router(alice, alice_profile(), "same-game", 45720));
    REQUIRE(start_router(bob, bob_profile(), "same-game", 45720));

    event_listener bob_events;
    bob.register_listener(message_type::emu_infos_response, &bob_events);

    pump(alice, bob, [&]() { return !alice.peer_ids().empty(); });
    REQUIRE(alice.peer_ids().size() == 1);

    CHECK(alice.send(make_hello(alice_id(), bob_id(), "InfernusHawk")));
    pump(alice, bob, [&]() { return !bob_events.messages.empty(); });

    REQUIRE(bob_events.messages.size() == 1);
    CHECK(bob_events.messages[0] == "InfernusHawk");

    alice.stop();
    bob.stop();
    platform::net_shutdown();
}

TEST_CASE("a broadcast with no destination reaches every peer") {
    REQUIRE(platform::net_init());
    message_router alice;
    message_router bob;
    REQUIRE(start_router(alice, alice_profile(), "same-game", 45730));
    REQUIRE(start_router(bob, bob_profile(), "same-game", 45730));

    event_listener bob_events;
    bob.register_listener(message_type::emu_infos_response, &bob_events);

    pump(alice, bob, [&]() { return !alice.peer_ids().empty(); });
    REQUIRE(alice.peer_ids().size() == 1);

    CHECK(alice.send(make_hello(alice_id(), std::string(), "Broadcaster")));
    pump(alice, bob, [&]() { return !bob_events.messages.empty(); });

    REQUIRE(bob_events.messages.size() == 1);
    CHECK(bob_events.messages[0] == "Broadcaster");

    alice.stop();
    bob.stop();
    platform::net_shutdown();
}

TEST_CASE("instances running a different game never mesh") {
    REQUIRE(platform::net_init());
    message_router alice;
    message_router stranger;
    REQUIRE(start_router(alice, alice_profile(), "game-one", 45740));
    REQUIRE(start_router(stranger, bob_profile(), "game-two", 45740));

    // Both advertise into the same range, but the game ids differ, so neither adopts the other.
    pump(alice, stranger, [&]() { return false; }, 1500);

    CHECK(alice.peer_ids().empty());
    CHECK(stranger.peer_ids().empty());

    alice.stop();
    stranger.stop();
    platform::net_shutdown();
}

TEST_CASE("sending to an unknown peer fails rather than going nowhere quietly") {
    REQUIRE(platform::net_init());
    message_router alice;
    REQUIRE(start_router(alice, alice_profile(), "same-game", 45750));

    CHECK_FALSE(alice.send(make_hello(alice_id(), bob_id(), "Nobody")));

    alice.stop();
    platform::net_shutdown();
}

TEST_CASE("a peer that hangs up is dropped promptly") {
    REQUIRE(platform::net_init());
    message_router alice;
    message_router bob;
    REQUIRE(start_router(alice, alice_profile(), "same-game", 45770));
    REQUIRE(start_router(bob, bob_profile(), "same-game", 45770));

    event_listener alice_events;
    alice.register_listener(message_type::peer_disconnected, &alice_events);

    pump(alice, bob, [&]() { return !alice.peer_ids().empty() && !bob.peer_ids().empty(); });
    REQUIRE(alice.peer_ids().size() == 1);

    bob.stop(); // the peer's process goes away, closing its side of the connection

    // Well inside the advertisement timeout: the hangup itself is what tells us.
    for (int i = 0; i < 20 && !alice.peer_ids().empty(); i++) {
        alice.cb_run_frame();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(alice.peer_ids().empty());
    REQUIRE(alice_events.disconnected.size() == 1);
    CHECK(alice_events.disconnected[0] == bob_id());

    alice.stop();
    platform::net_shutdown();
}

TEST_CASE("a peer that closes with its final handshake message is never adopted") {
    REQUIRE(platform::net_init());
    message_router alice;
    message_router bob;
    REQUIRE(start_router(alice, alice_profile(), "same-game", 45775));
    REQUIRE(start_router(bob, bob_profile(), "same-game", 45775));

    message_router& dialer = (alice_id() < bob_id()) ? alice : bob;
    message_router& accepter = (alice_id() < bob_id()) ? bob : alice;
    event_listener events;
    accepter.register_listener(message_type::peer_connected, &events);
    accepter.register_listener(message_type::peer_disconnected, &events);

    // Stopped before the third message is read, so the proof and the end of the stream come together.
    accepter.cb_run_frame();
    for (int i = 0; i < 200 && dialer.peer_ids().empty(); i++) {
        dialer.cb_run_frame();
        if (!dialer.peer_ids().empty()) {
            break;
        }
        accepter.cb_run_frame();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(dialer.peer_ids().size() == 1);
    REQUIRE(accepter.peer_ids().empty());

    dialer.stop();
    accepter.cb_run_frame();

    CHECK(accepter.peer_ids().empty());
    CHECK(events.connected.empty());
    CHECK(events.disconnected.empty());

    alice.stop();
    bob.stop();
    platform::net_shutdown();
}

TEST_CASE("a burst that fills the send buffer neither drops the peer nor corrupts the stream") {
    REQUIRE(platform::net_init());
    message_router alice;
    message_router bob;
    REQUIRE(start_router(alice, alice_profile(), "same-game", 45780));
    REQUIRE(start_router(bob, bob_profile(), "same-game", 45780));

    counting_listener bob_counts;
    bob.register_listener(message_type::emu_infos_response, &bob_counts);

    pump(alice, bob, [&]() { return !alice.peer_ids().empty(); });
    REQUIRE(alice.peer_ids().size() == 1);

    // Until the kernel takes no more, so the size of its buffer does not matter.
    const int max_messages = 4000;
    const std::string big(4000, 'x');
    int sent = 0;
    while (sent < max_messages && alice.pending_output_bytes() == 0) {
        CHECK(alice.send(make_hello(alice_id(), bob_id(), big)));
        sent++;
    }
    // If this fails the test proved nothing: we never actually filled the buffer.
    REQUIRE(alice.pending_output_bytes() > 0);
    // The peer is alive. A full buffer said "not now", not "never".
    CHECK(alice.peer_ids().size() == 1);

    pump(alice, bob, [&]() { return bob_counts.count >= sent; }, 15000);

    CHECK(alice.peer_ids().size() == 1);          // still meshed
    CHECK(alice.pending_output_bytes() == 0);     // the backlog drained
    CHECK(bob_counts.count == sent);              // every frame arrived
    CHECK(bob_counts.corrupt == 0);               // and none was truncated
    CHECK(sent > 0);

    alice.stop();
    bob.stop();
    platform::net_shutdown();
}

namespace {

void EOS_CALL on_connect_login(const EOS_Connect_LoginCallbackInfo*) {}

int g_request_count = 0;
std::string g_request_peer;
std::string g_request_socket;
void EOS_CALL on_request(const EOS_P2P_OnIncomingConnectionRequestInfo* info) {
    g_request_count++;
    g_request_peer = (info->RemoteUserId != 0) ? info->RemoteUserId->id_str : std::string();
    g_request_socket = (info->SocketId != 0) ? info->SocketId->SocketName : std::string();
}

int g_alice_established = 0;
int g_bob_established = 0;
void EOS_CALL on_alice_established(const EOS_P2P_OnPeerConnectionEstablishedInfo*) {
    g_alice_established++;
}
void EOS_CALL on_bob_established(const EOS_P2P_OnPeerConnectionEstablishedInfo*) {
    g_bob_established++;
}

} // namespace

TEST_CASE("two ordinary instances negotiate a connection and exchange a packet") {
    REQUIRE(platform::net_init());
    g_request_count = 0;
    g_alice_established = 0;
    g_bob_established = 0;

    // A flush for every record cost 100 ms a frame, so ordinary ones share one flush a second.
    sdk_settings alice_settings;
    sdk_settings bob_settings;
    EOS_Platform_Options options = {};
    options.ApiVersion = EOS_PLATFORM_OPTIONS_API_LATEST;
    options.ProductId = "co-op-game";
    alice_settings.apply_platform_options(&options);
    bob_settings.apply_platform_options(&options);
    REQUIRE(alice_settings.product_user_id() != bob_settings.product_user_id());

    callback_manager alice_callbacks;
    callback_manager bob_callbacks;
    message_router alice_net;
    message_router bob_net;
    sdk_p2p alice(alice_settings, alice_callbacks, alice_net);
    sdk_p2p bob(bob_settings, bob_callbacks, bob_net);
    alice.emu_init();
    bob.emu_init();

    REQUIRE(start_router(alice_net, alice_settings.profile(),
                         alice_settings.product_id(), 45760));
    REQUIRE(start_router(bob_net, bob_settings.profile(),
                         bob_settings.product_id(), 45760));

    EOS_ProductUserId alice_id_h =
        id_registry::instance().get_product_user_id(alice_settings.product_user_id());
    EOS_ProductUserId bob_id_h =
        id_registry::instance().get_product_user_id(bob_settings.product_user_id());

    // Bob listens for someone wanting to talk to him, and both watch for the connection opening.
    REQUIRE(bob.add_notify_connection_request(0, 0, on_request) != EOS_INVALID_NOTIFICATIONID);
    REQUIRE(bob.add_notify_connection_established(0, on_bob_established) !=
            EOS_INVALID_NOTIFICATIONID);
    REQUIRE(alice.add_notify_connection_established(0, on_alice_established) !=
            EOS_INVALID_NOTIFICATIONID);

    pump(alice_net, bob_net, [&]() {
        return !alice_net.peer_ids().empty() && !bob_net.peer_ids().empty();
    });
    REQUIRE(alice_net.peer_ids().size() == 1);
    REQUIRE(bob_net.peer_ids().size() == 1);

    // Delayed delivery holds the packet until the peer agrees.
    EOS_P2P_SocketId socket = {};
    socket.ApiVersion = EOS_P2P_SOCKETID_API_LATEST;
    std::strncpy(socket.SocketName, "game", EOS_P2P_SOCKETID_SOCKETNAME_SIZE - 1);
    const u8 payload[] = {0xc0, 0xff, 0xee};

    EOS_P2P_SendPacketOptions send = {};
    send.ApiVersion = EOS_P2P_SENDPACKET_API_LATEST;
    send.LocalUserId = alice_id_h;
    send.RemoteUserId = bob_id_h;
    send.SocketId = &socket;
    send.Channel = 7;
    send.DataLengthBytes = sizeof(payload);
    send.Data = payload;
    send.bAllowDelayedDelivery = EOS_TRUE;
    send.bDisableAutoAcceptConnection = EOS_FALSE;
    REQUIRE(alice.send_packet(&send) == EOS_EResult::EOS_Success);

    // Bob is asked to connect, exactly as a game would learn of it.
    pump(alice_net, bob_net, [&]() {
        bob_callbacks.tick();
        return g_request_count > 0;
    });
    REQUIRE(g_request_count == 1);
    CHECK(g_request_peer == alice_settings.product_user_id());
    CHECK(g_request_socket == "game");

    // Nothing has been delivered: Bob has not agreed yet.
    EOS_P2P_GetNextReceivedPacketSizeOptions size_options = {};
    size_options.ApiVersion = EOS_P2P_GETNEXTRECEIVEDPACKETSIZE_API_LATEST;
    size_options.LocalUserId = bob_id_h;
    u32 size = 0;
    CHECK(bob.get_next_received_packet_size(&size_options, &size) == EOS_EResult::EOS_NotFound);

    // Bob accepts. Now both sides are agreed, and Alice's held packet goes out.
    EOS_P2P_AcceptConnectionOptions accept = {};
    accept.ApiVersion = EOS_P2P_ACCEPTCONNECTION_API_LATEST;
    accept.LocalUserId = bob_id_h;
    accept.RemoteUserId = alice_id_h;
    accept.SocketId = &socket;
    REQUIRE(bob.accept_connection(&accept) == EOS_EResult::EOS_Success);

    pump(alice_net, bob_net, [&]() {
        alice_callbacks.tick();
        bob_callbacks.tick();
        return bob.get_next_received_packet_size(&size_options, &size) == EOS_EResult::EOS_Success;
    });
    REQUIRE(size == 3);

    // Both sides were told the connection came up.
    CHECK(g_bob_established == 1);
    CHECK(g_alice_established == 1);

    EOS_P2P_ReceivePacketOptions receive = {};
    receive.ApiVersion = EOS_P2P_RECEIVEPACKET_API_LATEST;
    receive.LocalUserId = bob_id_h;
    receive.MaxDataSizeBytes = 16;
    EOS_ProductUserId from = 0;
    EOS_P2P_SocketId from_socket = {};
    u8 channel = 0;
    u8 buffer[16] = {0};
    u32 written = 0;
    REQUIRE(bob.receive_packet(&receive, &from, &from_socket, &channel, buffer, &written) ==
            EOS_EResult::EOS_Success);

    // The bytes Alice sent are the bytes Bob got, tagged with her id, her socket and her channel.
    CHECK(written == 3);
    CHECK(buffer[0] == 0xc0);
    CHECK(buffer[1] == 0xff);
    CHECK(buffer[2] == 0xee);
    CHECK(channel == 7);
    CHECK(std::string(from_socket.SocketName) == "game");
    REQUIRE((from != 0));
    CHECK(from->id_str == alice_settings.product_user_id());

    alice.emu_deinit();
    bob.emu_deinit();
    alice_net.stop();
    bob_net.stop();
    platform::net_shutdown();
}

TEST_CASE("connect learns about a peer that joins the mesh") {
    REQUIRE(platform::net_init());

    sdk_settings alice_settings;
    sdk_settings bob_settings;
    alice_settings.set_username("Alice");
    bob_settings.set_username("Bob");
    EOS_Platform_Options options = {};
    options.ApiVersion = EOS_PLATFORM_OPTIONS_API_LATEST;
    options.ProductId = "co-op-game";
    alice_settings.apply_platform_options(&options);
    bob_settings.apply_platform_options(&options);

    callback_manager alice_callbacks;
    callback_manager bob_callbacks;
    message_router alice_net;
    message_router bob_net;
    sdk_connect alice(alice_settings, alice_callbacks, alice_net);
    sdk_connect bob(bob_settings, bob_callbacks, bob_net);
    alice.emu_init();
    bob.emu_init();

    REQUIRE(start_router(alice_net, alice_settings.profile(),
                         alice_settings.product_id(), 45790));
    REQUIRE(start_router(bob_net, bob_settings.profile(),
                         bob_settings.product_id(), 45790));

    // Both log in, which is what makes them willing to introduce themselves.
    EOS_Connect_Credentials credentials = {};
    credentials.ApiVersion = EOS_CONNECT_CREDENTIALS_API_LATEST;
    credentials.Token = "device";
    credentials.Type = EOS_EExternalCredentialType::EOS_ECT_DEVICEID_ACCESS_TOKEN;
    EOS_Connect_LoginOptions login = {};
    login.ApiVersion = EOS_CONNECT_LOGIN_API_LATEST;
    login.Credentials = &credentials;
    alice.login(&login, 0, on_connect_login);
    bob.login(&login, 0, on_connect_login);
    alice_callbacks.tick();
    bob_callbacks.tick();

    pump(alice_net, bob_net, [&]() {
        return alice.known_peer_count() > 0 && bob.known_peer_count() > 0;
    });

    CHECK(alice.known_peer_count() == 1);
    CHECK(bob.known_peer_count() == 1);

    alice.emu_deinit();
    bob.emu_deinit();
    alice_net.stop();
    bob_net.stop();
    platform::net_shutdown();
}

namespace {

bool g_host_updated = false;
std::string g_hosted_id;
void EOS_CALL on_host_update(const EOS_Sessions_UpdateSessionCallbackInfo* info) {
    g_host_updated = info->ResultCode == EOS_EResult::EOS_Success;
    g_hosted_id = (info->SessionId != 0) ? info->SessionId : "";
}

bool g_found = false;
void EOS_CALL on_found(const EOS_SessionSearch_FindCallbackInfo* info) {
    g_found = info->ResultCode == EOS_EResult::EOS_Success;
}

bool g_joined = false;
EOS_EResult g_join_result = EOS_EResult::EOS_UnexpectedError;
void EOS_CALL on_joined(const EOS_Sessions_JoinSessionCallbackInfo* info) {
    g_joined = true;
    g_join_result = info->ResultCode;
}

void EOS_CALL ignore_login(const EOS_Connect_LoginCallbackInfo*) {}
void EOS_CALL on_left(const EOS_Sessions_DestroySessionCallbackInfo*) {}

} // namespace

TEST_CASE("one instance hosts a game and another finds it and joins") {
    REQUIRE(platform::net_init());
    g_host_updated = false;
    g_found = false;
    g_joined = false;

    // Two ordinary instances of the same game.
    sdk_settings host_settings;
    sdk_settings guest_settings;
    EOS_Platform_Options options = {};
    options.ApiVersion = EOS_PLATFORM_OPTIONS_API_LATEST;
    options.ProductId = "co-op-game";
    host_settings.apply_platform_options(&options);
    guest_settings.apply_platform_options(&options);
    REQUIRE(host_settings.product_user_id() != guest_settings.product_user_id());

    callback_manager host_cb;
    callback_manager guest_cb;
    message_router host_net;
    message_router guest_net;
    sdk_connect host_connect(host_settings, host_cb, host_net);
    sdk_connect guest_connect(guest_settings, guest_cb, guest_net);
    ui_event_store host_events;
    ui_event_store guest_events;
    sdk_sessions host(host_settings, host_cb, host_net, host_connect, host_events);
    sdk_sessions guest(guest_settings, guest_cb, guest_net, guest_connect, guest_events);
    host_connect.emu_init();
    guest_connect.emu_init();
    host.emu_init();
    guest.emu_init();

    REQUIRE(start_router(host_net, host_settings.profile(), host_settings.product_id(), 45800));
    REQUIRE(start_router(guest_net, guest_settings.profile(), guest_settings.product_id(), 45800));

    // Both log in, so each learns the other is a real player it has met.
    EOS_Connect_Credentials credentials = {};
    credentials.ApiVersion = EOS_CONNECT_CREDENTIALS_API_LATEST;
    credentials.Token = "device";
    credentials.Type = EOS_EExternalCredentialType::EOS_ECT_DEVICEID_ACCESS_TOKEN;
    EOS_Connect_LoginOptions login = {};
    login.ApiVersion = EOS_CONNECT_LOGIN_API_LATEST;
    login.Credentials = &credentials;
    host_connect.login(&login, 0, ignore_login);
    guest_connect.login(&login, 0, ignore_login);
    host_cb.tick();
    guest_cb.tick();

    // The host has to know the guest before it will seat it.
    pump(host_net, guest_net, [&]() {
        return host_connect.known_peer_count() > 0 && guest_connect.known_peer_count() > 0;
    });
    REQUIRE(host_connect.known_peer_count() == 1);

    EOS_ProductUserId host_id =
        id_registry::instance().get_product_user_id(host_settings.product_user_id());
    EOS_ProductUserId guest_id =
        id_registry::instance().get_product_user_id(guest_settings.product_user_id());

    // The host puts a game up, with a map the guest can search for.
    EOS_Sessions_CreateSessionModificationOptions create = {};
    create.ApiVersion = EOS_SESSIONS_CREATESESSIONMODIFICATION_API_LATEST;
    create.SessionName = "my-game";
    create.BucketId = "Region:Coop";
    create.MaxPlayers = 4;
    create.LocalUserId = host_id;
    EOS_HSessionModification modification = 0;
    REQUIRE(host.create_session_modification(&create, &modification) == EOS_EResult::EOS_Success);

    EOS_Sessions_AttributeData map_name = {};
    map_name.ApiVersion = EOS_SESSIONS_ATTRIBUTEDATA_API_LATEST;
    map_name.Key = "map";
    map_name.ValueType = EOS_EAttributeType::EOS_AT_STRING;
    map_name.Value.AsUtf8 = "crab-island";
    EOS_SessionModification_AddAttributeOptions add = {};
    add.ApiVersion = EOS_SESSIONMODIFICATION_ADDATTRIBUTE_API_LATEST;
    add.SessionAttribute = &map_name;
    add.AdvertisementType = EOS_ESessionAttributeAdvertisementType::EOS_SAAT_Advertise;
    REQUIRE(host.modification_add_attribute(modification, &add) == EOS_EResult::EOS_Success);

    EOS_Sessions_UpdateSessionOptions update = {};
    update.ApiVersion = EOS_SESSIONS_UPDATESESSION_API_LATEST;
    update.SessionModificationHandle = modification;
    host.update_session(&update, 0, on_host_update);
    host_cb.tick();
    host.modification_release(modification);
    REQUIRE(g_host_updated);
    REQUIRE(g_hosted_id.size() == 32);

    // The guest goes looking for a game on that map.
    EOS_Sessions_CreateSessionSearchOptions search_options = {};
    search_options.ApiVersion = EOS_SESSIONS_CREATESESSIONSEARCH_API_LATEST;
    search_options.MaxSearchResults = 10;
    EOS_HSessionSearch search = 0;
    REQUIRE(guest.create_session_search(&search_options, &search) == EOS_EResult::EOS_Success);

    EOS_Sessions_AttributeData wanted = map_name;
    EOS_SessionSearch_SetParameterOptions parameter = {};
    parameter.ApiVersion = EOS_SESSIONSEARCH_SETPARAMETER_API_LATEST;
    parameter.Parameter = &wanted;
    parameter.ComparisonOp = EOS_EComparisonOp::EOS_CO_EQUAL;
    REQUIRE(guest.search_set_parameter(search, &parameter) == EOS_EResult::EOS_Success);

    EOS_SessionSearch_FindOptions find = {};
    find.ApiVersion = EOS_SESSIONSEARCH_FIND_API_LATEST;
    find.LocalUserId = guest_id;
    guest.search_find(search, &find, 0, on_found);

    pump(host_net, guest_net, [&]() {
        host_cb.tick();
        guest_cb.tick();
        return g_found;
    });
    REQUIRE(g_found);
    REQUIRE(guest.search_result_count(search) == 1);

    // It is the host's game, described exactly as the host described it.
    EOS_SessionSearch_CopySearchResultByIndexOptions pick = {};
    pick.ApiVersion = EOS_SESSIONSEARCH_COPYSEARCHRESULTBYINDEX_API_LATEST;
    pick.SessionIndex = 0;
    EOS_HSessionDetails details = 0;
    REQUIRE(guest.search_copy_result(search, &pick, &details) == EOS_EResult::EOS_Success);

    EOS_SessionDetails_Info* info = 0;
    REQUIRE(guest.details_copy_info(details, &info) == EOS_EResult::EOS_Success);
    REQUIRE((info != 0));
    CHECK(std::string(info->SessionId) == g_hosted_id);
    CHECK(std::string(info->Settings->BucketId) == "Region:Coop");
    CHECK(info->Settings->NumPublicConnections == 4);
    CHECK(info->NumOpenPublicConnections == 3); // the host has a seat
    REQUIRE((info->OwnerUserId != 0));
    CHECK(info->OwnerUserId->id_str == host_settings.product_user_id());
    release_session_details_info(info);

    // And the guest joins it.
    EOS_Sessions_JoinSessionOptions join = {};
    join.ApiVersion = EOS_SESSIONS_JOINSESSION_API_LATEST;
    join.SessionName = "joined-game";
    join.SessionHandle = details;
    join.LocalUserId = guest_id;
    guest.join_session(&join, 0, on_joined);

    pump(host_net, guest_net, [&]() {
        host_cb.tick();
        guest_cb.tick();
        return g_joined;
    });
    REQUIRE(g_joined);
    CHECK(g_join_result == EOS_EResult::EOS_Success);

    // The host seated the guest: two players, and a seat fewer to give.
    EOS_Sessions_CopyActiveSessionHandleOptions copy = {};
    copy.ApiVersion = EOS_SESSIONS_COPYACTIVESESSIONHANDLE_API_LATEST;
    copy.SessionName = "my-game";
    EOS_HActiveSession active = 0;
    REQUIRE(host.copy_active_session_handle(&copy, &active) == EOS_EResult::EOS_Success);
    CHECK(host.active_registered_count(active) == 2);

    EOS_ActiveSession_Info* active_info = 0;
    REQUIRE(host.active_copy_info(active, &active_info) == EOS_EResult::EOS_Success);
    CHECK(active_info->SessionDetails->NumOpenPublicConnections == 2);
    release_active_session_info(active_info);

    // And the guest holds the same game, under its own name for it.
    copy.SessionName = "joined-game";
    EOS_HActiveSession guest_active = 0;
    REQUIRE(guest.copy_active_session_handle(&copy, &guest_active) == EOS_EResult::EOS_Success);
    CHECK(guest.active_registered_count(guest_active) == 2);

    guest.active_release(guest_active);

    // The seat has to come back.
    EOS_Sessions_DestroySessionOptions leave = {};
    leave.ApiVersion = EOS_SESSIONS_DESTROYSESSION_API_LATEST;
    leave.SessionName = "joined-game";
    guest.destroy_session(&leave, 0, on_left);
    pump(host_net, guest_net, [&]() {
        host_cb.tick();
        guest_cb.tick();
        return host.active_registered_count(active) == 1;
    });
    CHECK(host.active_registered_count(active) == 1);

    EOS_ActiveSession_Info* after_leaving = 0;
    REQUIRE(host.active_copy_info(active, &after_leaving) == EOS_EResult::EOS_Success);
    CHECK(after_leaving->SessionDetails->NumOpenPublicConnections == 3); // the seat is back
    release_active_session_info(after_leaving);

    // It changes its mind and comes back.
    g_joined = false;
    guest.join_session(&join, 0, on_joined);
    pump(host_net, guest_net, [&]() {
        host_cb.tick();
        guest_cb.tick();
        return g_joined;
    });
    REQUIRE(g_join_result == EOS_EResult::EOS_Success);
    CHECK(host.active_registered_count(active) == 2);

    // Two results would mean that the guest also shows the session it only joined.
    EOS_Sessions_CreateSessionSearchOptions again_options = {};
    again_options.ApiVersion = EOS_SESSIONS_CREATESESSIONSEARCH_API_LATEST;
    again_options.MaxSearchResults = 10;
    EOS_HSessionSearch again = 0;
    REQUIRE(guest.create_session_search(&again_options, &again) == EOS_EResult::EOS_Success);
    EOS_Sessions_AttributeData again_bucket = {};
    again_bucket.ApiVersion = EOS_SESSIONS_ATTRIBUTEDATA_API_LATEST;
    again_bucket.Key = EOS_SESSIONS_SEARCH_BUCKET_ID;
    again_bucket.ValueType = EOS_EAttributeType::EOS_AT_STRING;
    again_bucket.Value.AsUtf8 = "Region:Coop";
    EOS_SessionSearch_SetParameterOptions again_param = {};
    again_param.ApiVersion = EOS_SESSIONSEARCH_SETPARAMETER_API_LATEST;
    again_param.Parameter = &again_bucket;
    again_param.ComparisonOp = EOS_EComparisonOp::EOS_CO_EQUAL;
    REQUIRE(guest.search_set_parameter(again, &again_param) == EOS_EResult::EOS_Success);
    EOS_SessionSearch_FindOptions again_find = {};
    again_find.ApiVersion = EOS_SESSIONSEARCH_FIND_API_LATEST;
    again_find.LocalUserId = guest_id;
    g_found = false;
    guest.search_find(again, &again_find, 0, on_found);
    pump(host_net, guest_net, [&]() {
        host_cb.tick();
        guest_cb.tick();
        return g_found;
    });
    REQUIRE(g_found);
    CHECK(guest.search_result_count(again) == 1); // the host's game, once, not the joined copy too
    guest.search_release(again);

    // Now the host quits, and the game the guest was in is gone.
    EOS_Sessions_DestroySessionOptions shut_down = {};
    shut_down.ApiVersion = EOS_SESSIONS_DESTROYSESSION_API_LATEST;
    shut_down.SessionName = "my-game";
    host.destroy_session(&shut_down, 0, on_left);
    pump(host_net, guest_net, [&]() {
        host_cb.tick();
        guest_cb.tick();
        return guest.copy_active_session_handle(&copy, &guest_active) == EOS_EResult::EOS_NotFound;
    });
    copy.SessionName = "joined-game";
    CHECK(guest.copy_active_session_handle(&copy, &guest_active) == EOS_EResult::EOS_NotFound);

    host.active_release(active);
    guest.details_release(details);
    guest.search_release(search);
    host.emu_deinit();
    guest.emu_deinit();
    host_connect.emu_deinit();
    guest_connect.emu_deinit();
    host_net.stop();
    guest_net.stop();
    platform::net_shutdown();
}

namespace {

bool g_presence_changed = false;
std::string g_changed_epic;
void EOS_CALL on_presence_changed(const EOS_Presence_PresenceChangedCallbackInfo* info) {
    g_presence_changed = true;
    if (info->PresenceUserId != 0) {
        g_changed_epic = info->PresenceUserId->id_str;
    }
}

bool g_e2e_set = false;
void EOS_CALL on_e2e_set(const EOS_Presence_SetPresenceCallbackInfo* info) {
    g_e2e_set = info->ResultCode == EOS_EResult::EOS_Success;
}

bool g_e2e_query = false;
EOS_EResult g_e2e_query_result = EOS_EResult::EOS_UnexpectedError;
void EOS_CALL on_e2e_query(const EOS_Presence_QueryPresenceCallbackInfo* info) {
    g_e2e_query = true;
    g_e2e_query_result = info->ResultCode;
}

} // namespace

TEST_CASE("one instance sets rich presence and another sees it over the mesh") {
    REQUIRE(platform::net_init());
    g_presence_changed = false;
    g_changed_epic.clear();
    g_e2e_set = false;
    g_e2e_query = false;

    sdk_settings host_settings;
    sdk_settings guest_settings;
    EOS_Platform_Options options = {};
    options.ApiVersion = EOS_PLATFORM_OPTIONS_API_LATEST;
    options.ProductId = "presence-game";
    host_settings.apply_platform_options(&options);
    guest_settings.apply_platform_options(&options);
    REQUIRE(host_settings.epic_account_id() != guest_settings.epic_account_id());

    callback_manager host_cb;
    callback_manager guest_cb;
    message_router host_net;
    message_router guest_net;
    ui_event_store host_events;
    ui_event_store guest_events;
    sdk_presence host(host_settings, host_cb, host_net, host_events);
    sdk_presence guest(guest_settings, guest_cb, guest_net, guest_events);
    host.emu_init();
    guest.emu_init();

    REQUIRE(start_router(host_net, host_settings.profile(), host_settings.product_id(), 45810));
    REQUIRE(start_router(guest_net, guest_settings.profile(), guest_settings.product_id(), 45810));

    pump(host_net, guest_net, [&]() {
        return !host_net.peer_ids().empty() && !guest_net.peer_ids().empty();
    });
    REQUIRE(!guest_net.peer_ids().empty());

    EOS_EpicAccountId host_epic =
        id_registry::instance().get_epic_account_id(host_settings.epic_account_id());
    EOS_EpicAccountId guest_epic =
        id_registry::instance().get_epic_account_id(guest_settings.epic_account_id());

    // The guest wants to be told when a friend's presence changes.
    const EOS_NotificationId note =
        guest.add_notify_on_presence_changed(0, on_presence_changed);
    REQUIRE(note != EOS_INVALID_NOTIFICATIONID);

    // The host drops into a game, away from the menu, with a join string.
    EOS_Presence_CreatePresenceModificationOptions create = {};
    create.ApiVersion = EOS_PRESENCE_CREATEPRESENCEMODIFICATION_API_LATEST;
    create.LocalUserId = host_epic;
    EOS_HPresenceModification modification = 0;
    REQUIRE(host.create_presence_modification(&create, &modification) == EOS_EResult::EOS_Success);

    EOS_PresenceModification_SetStatusOptions status = {};
    status.ApiVersion = EOS_PRESENCEMODIFICATION_SETSTATUS_API_LATEST;
    status.Status = EOS_Presence_EStatus::EOS_PS_Away;
    REQUIRE(host.modification_set_status(modification, &status) == EOS_EResult::EOS_Success);

    EOS_PresenceModification_SetRawRichTextOptions rich = {};
    rich.ApiVersion = EOS_PRESENCEMODIFICATION_SETRAWRICHTEXT_API_LATEST;
    rich.RichText = "In the caves";
    REQUIRE(host.modification_set_raw_rich_text(modification, &rich) == EOS_EResult::EOS_Success);

    EOS_PresenceModification_SetJoinInfoOptions join = {};
    join.ApiVersion = EOS_PRESENCEMODIFICATION_SETJOININFO_API_LATEST;
    join.JoinInfo = "session:crab-island";
    REQUIRE(host.modification_set_join_info(modification, &join) == EOS_EResult::EOS_Success);

    EOS_Presence_SetPresenceOptions set = {};
    set.ApiVersion = EOS_PRESENCE_SETPRESENCE_API_LATEST;
    set.LocalUserId = host_epic;
    set.PresenceModificationHandle = modification;
    host.set_presence(&set, 0, on_e2e_set);
    host_cb.tick();
    host.modification_release(modification);
    REQUIRE(g_e2e_set);

    // Only SetPresence sets the join string, so it shows that the host's update has arrived.
    EOS_Presence_GetJoinInfoOptions get = {};
    get.ApiVersion = EOS_PRESENCE_GETJOININFO_API_LATEST;
    get.LocalUserId = guest_epic;
    get.TargetUserId = host_epic;
    pump(host_net, guest_net, [&]() {
        host_cb.tick();
        guest_cb.tick();
        char probe[128];
        i32 probe_length = sizeof(probe);
        return guest.get_join_info(&get, probe, &probe_length) == EOS_EResult::EOS_Success;
    });

    // The notification fired, naming the host as the one who changed.
    REQUIRE(g_presence_changed);
    CHECK(g_changed_epic == host_settings.epic_account_id());

    // The whole presence is there, exactly as the host set it.
    EOS_Presence_CopyPresenceOptions copy = {};
    copy.ApiVersion = EOS_PRESENCE_COPYPRESENCE_API_LATEST;
    copy.LocalUserId = guest_epic;
    copy.TargetUserId = host_epic;
    EOS_Presence_Info* info = 0;
    REQUIRE(guest.copy_presence(&copy, &info) == EOS_EResult::EOS_Success);
    REQUIRE((info != 0));
    CHECK(info->Status == EOS_Presence_EStatus::EOS_PS_Away);
    CHECK(std::string(info->RichText) == "In the caves");
    CHECK(info->UserId == host_epic);
    CHECK(std::string(info->ProductId) == "presence-game");
    release_presence_info(info);

    char buffer[128];
    i32 length = sizeof(buffer);
    REQUIRE(guest.get_join_info(&get, buffer, &length) == EOS_EResult::EOS_Success);
    CHECK(std::string(buffer) == "session:crab-island");

    // And a QueryPresence aimed at the host is answered over the wire.
    EOS_Presence_QueryPresenceOptions query = {};
    query.ApiVersion = EOS_PRESENCE_QUERYPRESENCE_API_LATEST;
    query.LocalUserId = guest_epic;
    query.TargetUserId = host_epic;
    guest.query_presence(&query, 0, on_e2e_query);
    pump(host_net, guest_net, [&]() {
        host_cb.tick();
        guest_cb.tick();
        return g_e2e_query;
    });
    REQUIRE(g_e2e_query);
    CHECK(g_e2e_query_result == EOS_EResult::EOS_Success);

    guest.remove_notify_on_presence_changed(note);
    host.emu_deinit();
    guest.emu_deinit();
    host_net.stop();
    guest_net.stop();
    platform::net_shutdown();
}

// The searcher must see the session once, from its host and not from the other member.
namespace {

struct mesh_node {
    sdk_settings settings;
    callback_manager cb;
    message_router net;
    sdk_connect connect;
    ui_event_store events;
    sdk_sessions sessions;

    mesh_node() : connect(settings, cb, net), sessions(settings, cb, net, connect, events) {}

    void start(const char* product, u16 port) {
        EOS_Platform_Options options = {};
        options.ApiVersion = EOS_PLATFORM_OPTIONS_API_LATEST;
        options.ProductId = product;
        settings.apply_platform_options(&options);
        connect.emu_init();
        sessions.emu_init();
        REQUIRE(start_router(net, settings.profile(), settings.product_id(), port));

        EOS_Connect_Credentials credentials = {};
        credentials.ApiVersion = EOS_CONNECT_CREDENTIALS_API_LATEST;
        credentials.Token = "device";
        credentials.Type = EOS_EExternalCredentialType::EOS_ECT_DEVICEID_ACCESS_TOKEN;
        EOS_Connect_LoginOptions login = {};
        login.ApiVersion = EOS_CONNECT_LOGIN_API_LATEST;
        login.Credentials = &credentials;
        connect.login(&login, 0, ignore_login);
        cb.tick();
    }

    void stop() {
        sessions.emu_deinit();
        connect.emu_deinit();
        net.stop();
    }

    EOS_ProductUserId id() {
        return id_registry::instance().get_product_user_id(settings.product_user_id());
    }
};

template <class predicate>
void pump3(mesh_node& a, mesh_node& b, mesh_node& c, predicate done, int max_ms = 8000) {
    for (int elapsed = 0; elapsed < max_ms && !done(); elapsed += 10) {
        a.net.cb_run_frame();
        b.net.cb_run_frame();
        c.net.cb_run_frame();
        a.cb.tick();
        b.cb.tick();
        c.cb.tick();
        if (!done()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
}

EOS_HSessionSearch bucket_search(sdk_sessions& sessions, EOS_ProductUserId who, const char* bucket) {
    EOS_Sessions_CreateSessionSearchOptions options = {};
    options.ApiVersion = EOS_SESSIONS_CREATESESSIONSEARCH_API_LATEST;
    options.MaxSearchResults = 10;
    EOS_HSessionSearch search = 0;
    REQUIRE(sessions.create_session_search(&options, &search) == EOS_EResult::EOS_Success);
    EOS_Sessions_AttributeData key = {};
    key.ApiVersion = EOS_SESSIONS_ATTRIBUTEDATA_API_LATEST;
    key.Key = EOS_SESSIONS_SEARCH_BUCKET_ID;
    key.ValueType = EOS_EAttributeType::EOS_AT_STRING;
    key.Value.AsUtf8 = bucket;
    EOS_SessionSearch_SetParameterOptions parameter = {};
    parameter.ApiVersion = EOS_SESSIONSEARCH_SETPARAMETER_API_LATEST;
    parameter.Parameter = &key;
    parameter.ComparisonOp = EOS_EComparisonOp::EOS_CO_EQUAL;
    REQUIRE(sessions.search_set_parameter(search, &parameter) == EOS_EResult::EOS_Success);
    return search;
}

} // namespace

TEST_CASE("a participant does not re-advertise the host's session to a third searcher") {
    REQUIRE(platform::net_init());
    mesh_node a;
    mesh_node b;
    mesh_node c;
    a.start("mesh-coop", 45820);
    b.start("mesh-coop", 45820);
    c.start("mesh-coop", 45820);

    // All three know one another.
    pump3(a, b, c, [&]() {
        return a.connect.known_peer_count() >= 2 && b.connect.known_peer_count() >= 2 &&
               c.connect.known_peer_count() >= 2;
    });
    REQUIRE(a.connect.known_peer_count() == 2);
    REQUIRE(c.connect.known_peer_count() == 2);

    // A hosts a game.
    EOS_Sessions_CreateSessionModificationOptions create = {};
    create.ApiVersion = EOS_SESSIONS_CREATESESSIONMODIFICATION_API_LATEST;
    create.SessionName = "game";
    create.BucketId = "Coop";
    create.MaxPlayers = 4;
    create.LocalUserId = a.id();
    EOS_HSessionModification modification = 0;
    REQUIRE(a.sessions.create_session_modification(&create, &modification) == EOS_EResult::EOS_Success);
    EOS_Sessions_UpdateSessionOptions update = {};
    update.ApiVersion = EOS_SESSIONS_UPDATESESSION_API_LATEST;
    update.SessionModificationHandle = modification;
    g_host_updated = false;
    a.sessions.update_session(&update, 0, on_host_update);
    a.cb.tick();
    a.sessions.modification_release(modification);
    REQUIRE(g_host_updated);

    // B finds it and joins it.
    EOS_HSessionSearch b_search = bucket_search(b.sessions, b.id(), "Coop");
    EOS_SessionSearch_FindOptions b_find = {};
    b_find.ApiVersion = EOS_SESSIONSEARCH_FIND_API_LATEST;
    b_find.LocalUserId = b.id();
    g_found = false;
    b.sessions.search_find(b_search, &b_find, 0, on_found);
    pump3(a, b, c, [&]() { return g_found; });
    REQUIRE(b.sessions.search_result_count(b_search) == 1);

    EOS_SessionSearch_CopySearchResultByIndexOptions pick = {};
    pick.ApiVersion = EOS_SESSIONSEARCH_COPYSEARCHRESULTBYINDEX_API_LATEST;
    pick.SessionIndex = 0;
    EOS_HSessionDetails b_details = 0;
    REQUIRE(b.sessions.search_copy_result(b_search, &pick, &b_details) == EOS_EResult::EOS_Success);
    EOS_Sessions_JoinSessionOptions join = {};
    join.ApiVersion = EOS_SESSIONS_JOINSESSION_API_LATEST;
    join.SessionName = "joined";
    join.SessionHandle = b_details;
    join.LocalUserId = b.id();
    g_joined = false;
    b.sessions.join_session(&join, 0, on_joined);
    pump3(a, b, c, [&]() { return g_joined; });
    REQUIRE(g_join_result == EOS_EResult::EOS_Success);

    // Now C searches. A answers (it hosts the game); B must stay silent (it only joined). One match.
    EOS_HSessionSearch c_search = bucket_search(c.sessions, c.id(), "Coop");
    EOS_SessionSearch_FindOptions c_find = {};
    c_find.ApiVersion = EOS_SESSIONSEARCH_FIND_API_LATEST;
    c_find.LocalUserId = c.id();
    g_found = false;
    c.sessions.search_find(c_search, &c_find, 0, on_found);
    pump3(a, b, c, [&]() { return g_found; });
    REQUIRE(g_found);
    CHECK(c.sessions.search_result_count(c_search) == 1);

    c.sessions.search_release(c_search);
    b.sessions.details_release(b_details);
    b.sessions.search_release(b_search);
    a.stop();
    b.stop();
    c.stop();
    platform::net_shutdown();
}

TEST_CASE("a host whose sessions do not fit one answer still lists those that do") {
    REQUIRE(platform::net_init());
    mesh_node a;
    mesh_node b;
    a.start("mesh-large", 45820);
    b.start("mesh-large", 45820);
    pump3(a, b, b, [&]() {
        return a.connect.known_peer_count() == 1 && b.connect.known_peer_count() == 1;
    });
    REQUIRE(b.connect.known_peer_count() == 1);

    const std::string value(max_attribute_value_length, 'v');
    const char* const names[] = {"1", "2", "3", "4", "5", "6", "7", "8", "9 small"};
    for (std::size_t i = 0; i < 9; i++) {
        EOS_Sessions_CreateSessionModificationOptions create = {};
        create.ApiVersion = EOS_SESSIONS_CREATESESSIONMODIFICATION_API_LATEST;
        create.SessionName = names[i];
        create.BucketId = "Coop";
        create.MaxPlayers = i == 8 ? 2 : 4;
        create.LocalUserId = a.id();
        EOS_HSessionModification modification = 0;
        REQUIRE(a.sessions.create_session_modification(&create, &modification) ==
                EOS_EResult::EOS_Success);
        for (int k = 0; k < (i == 8 ? 0 : EOS_SESSIONMODIFICATION_MAX_SESSION_ATTRIBUTES); k++) {
            const std::string key = std::to_string(k);
            EOS_Sessions_AttributeData data = {};
            data.ApiVersion = EOS_SESSIONS_ATTRIBUTEDATA_API_LATEST;
            data.Key = key.c_str();
            data.ValueType = EOS_EAttributeType::EOS_AT_STRING;
            data.Value.AsUtf8 = value.c_str();
            EOS_SessionModification_AddAttributeOptions add = {};
            add.ApiVersion = EOS_SESSIONMODIFICATION_ADDATTRIBUTE_API_LATEST;
            add.SessionAttribute = &data;
            add.AdvertisementType = EOS_ESessionAttributeAdvertisementType::EOS_SAAT_Advertise;
            REQUIRE(a.sessions.modification_add_attribute(modification, &add) ==
                    EOS_EResult::EOS_Success);
        }
        EOS_Sessions_UpdateSessionOptions update = {};
        update.ApiVersion = EOS_SESSIONS_UPDATESESSION_API_LATEST;
        update.SessionModificationHandle = modification;
        a.sessions.update_session(&update, 0, on_host_update);
        a.cb.tick();
        a.sessions.modification_release(modification);
    }

    EOS_HSessionSearch search = bucket_search(b.sessions, b.id(), "Coop");
    EOS_SessionSearch_FindOptions find = {};
    find.ApiVersion = EOS_SESSIONSEARCH_FIND_API_LATEST;
    find.LocalUserId = b.id();
    g_found = false;
    b.sessions.search_find(search, &find, 0, on_found);
    pump3(a, b, b, [&]() { return g_found; });
    CHECK(g_found);
    const u32 rows = b.sessions.search_result_count(search);
    CHECK(rows == 4); // three of half a MiB each and the small one
    u32 small = 0;
    for (u32 i = 0; i < rows; i++) {
        EOS_SessionSearch_CopySearchResultByIndexOptions pick = {};
        pick.ApiVersion = EOS_SESSIONSEARCH_COPYSEARCHRESULTBYINDEX_API_LATEST;
        pick.SessionIndex = i;
        EOS_HSessionDetails details = 0;
        REQUIRE(b.sessions.search_copy_result(search, &pick, &details) == EOS_EResult::EOS_Success);
        EOS_SessionDetails_Info* info = 0;
        REQUIRE(b.sessions.details_copy_info(details, &info) == EOS_EResult::EOS_Success);
        small += info->Settings->NumPublicConnections == 2 ? 1 : 0;
        release_session_details_info(info);
        b.sessions.details_release(details);
    }
    CHECK(small == 1);
    b.sessions.search_release(search);
    a.stop();
    b.stop();
    platform::net_shutdown();
}

namespace {

struct source_listener : i_run_network {
    std::vector<std::string> sources;

    bool on_network_message(const net_envelope& msg) {
        sources.push_back(msg.source_id);
        return true;
    }
};

} // namespace

TEST_CASE("a peer cannot present a frame under another peer's id") {
    REQUIRE(platform::net_init());
    message_router alice;
    message_router bob;
    REQUIRE(start_router(alice, alice_profile(), "same-game", 45760));
    REQUIRE(start_router(bob, bob_profile(), "same-game", 45760));

    source_listener seen;
    alice.register_listener(message_type::emu_infos_response, &seen);
    pump(alice, bob, [&]() { return !alice.peer_ids().empty() && !bob.peer_ids().empty(); });
    REQUIRE(!bob.peer_ids().empty());

    // Bob sends a frame that claims to come from a third identity.
    const std::string spoofed = "9999999999999999999999999999999c";
    CHECK(bob.send(make_hello(spoofed, alice_id(), "Impostor")));
    pump(alice, bob, [&]() { return !seen.sources.empty(); });

    REQUIRE(seen.sources.size() == 1);
    // Alice sees it as from bob -- the socket it came on -- not the id bob wrote into it.
    CHECK(seen.sources[0] == bob_id());
    CHECK(seen.sources[0] != spoofed);

    alice.stop();
    bob.stop();
    platform::net_shutdown();
}

TEST_CASE("a frame tagged for a different game is not delivered") {
    REQUIRE(platform::net_init());
    message_router alice;
    message_router bob;
    REQUIRE(start_router(alice, alice_profile(), "same-game", 45770));
    REQUIRE(start_router(bob, bob_profile(), "same-game", 45770));

    source_listener seen;
    alice.register_listener(message_type::emu_infos_response, &seen);
    pump(alice, bob, [&]() { return !alice.peer_ids().empty() && !bob.peer_ids().empty(); });
    REQUIRE(!bob.peer_ids().empty());

    // Bob sends alice a frame stamped as a different game, then one for the game they share.
    net_envelope wrong_game = make_hello(bob_id(), alice_id(), "WrongGame");
    wrong_game.game_id = "some-other-game";
    CHECK(bob.send(wrong_game));
    net_envelope right_game = make_hello(bob_id(), alice_id(), "RightGame");
    right_game.game_id = "same-game";
    CHECK(bob.send(right_game));
    pump(alice, bob, [&]() { return !seen.sources.empty(); });

    // Only the frame for the shared game arrived; the other was dropped before dispatch.
    REQUIRE(seen.sources.size() == 1);
    CHECK(seen.sources[0] == bob_id());

    alice.stop();
    bob.stop();
    platform::net_shutdown();
}

namespace {

bool g_l_created = false;
std::string g_l_id;
void EOS_CALL on_l_create(const EOS_Lobby_CreateLobbyCallbackInfo* info) {
    g_l_created = info->ResultCode == EOS_EResult::EOS_Success;
    g_l_id = (info->LobbyId != 0) ? info->LobbyId : "";
}
bool g_l_found = false;
void EOS_CALL on_l_find(const EOS_LobbySearch_FindCallbackInfo* info) {
    g_l_found = info->ResultCode == EOS_EResult::EOS_Success;
}
bool g_l_joined = false;
EOS_EResult g_l_join_result = EOS_EResult::EOS_UnexpectedError;
void EOS_CALL on_l_join(const EOS_Lobby_JoinLobbyCallbackInfo* info) {
    g_l_joined = true;
    g_l_join_result = info->ResultCode;
}
void EOS_CALL on_l_kick(const EOS_Lobby_KickMemberCallbackInfo*) {}
void EOS_CALL on_l_update(const EOS_Lobby_UpdateLobbyCallbackInfo*) {}

u32 lobby_member_count(sdk_lobby& lobby, const std::string& id, EOS_ProductUserId who) {
    EOS_Lobby_CopyLobbyDetailsHandleOptions copy = {};
    copy.ApiVersion = EOS_LOBBY_COPYLOBBYDETAILSHANDLE_API_LATEST;
    copy.LobbyId = id.c_str();
    copy.LocalUserId = who;
    EOS_HLobbyDetails details = 0;
    if (lobby.copy_lobby_details_handle(&copy, &details) != EOS_EResult::EOS_Success) {
        return 0;
    }
    EOS_LobbyDetails_GetMemberCountOptions count = {};
    count.ApiVersion = EOS_LOBBYDETAILS_GETMEMBERCOUNT_API_LATEST;
    const u32 n = lobby.details_member_count(details, &count);
    lobby.details_release(details);
    return n;
}

EOS_ProductUserId lobby_owner(sdk_lobby& lobby, const std::string& id, EOS_ProductUserId who) {
    EOS_Lobby_CopyLobbyDetailsHandleOptions copy = {};
    copy.ApiVersion = EOS_LOBBY_COPYLOBBYDETAILSHANDLE_API_LATEST;
    copy.LobbyId = id.c_str();
    copy.LocalUserId = who;
    EOS_HLobbyDetails details = 0;
    if (lobby.copy_lobby_details_handle(&copy, &details) != EOS_EResult::EOS_Success) {
        return 0;
    }
    EOS_LobbyDetails_GetLobbyOwnerOptions owner = {};
    owner.ApiVersion = EOS_LOBBYDETAILS_GETLOBBYOWNER_API_LATEST;
    EOS_ProductUserId result = lobby.details_get_lobby_owner(details, &owner);
    lobby.details_release(details);
    return result;
}

} // namespace

TEST_CASE("one instance opens a lobby and another finds it and joins") {
    REQUIRE(platform::net_init());
    g_l_created = false;
    g_l_found = false;
    g_l_joined = false;

    sdk_settings host_settings;
    sdk_settings guest_settings;
    EOS_Platform_Options options = {};
    options.ApiVersion = EOS_PLATFORM_OPTIONS_API_LATEST;
    options.ProductId = "lobby-coop";
    host_settings.apply_platform_options(&options);
    guest_settings.apply_platform_options(&options);

    callback_manager host_cb;
    callback_manager guest_cb;
    message_router host_net;
    message_router guest_net;
    sdk_connect host_connect(host_settings, host_cb, host_net);
    sdk_connect guest_connect(guest_settings, guest_cb, guest_net);
    ui_event_store host_events;
    ui_event_store guest_events;
    sdk_lobby host(host_settings, host_cb, host_net, host_connect, host_events);
    sdk_lobby guest(guest_settings, guest_cb, guest_net, guest_connect, guest_events);
    host_connect.emu_init();
    guest_connect.emu_init();
    host.emu_init();
    guest.emu_init();

    REQUIRE(start_router(host_net, host_settings.profile(), host_settings.product_id(), 45830));
    REQUIRE(start_router(guest_net, guest_settings.profile(), guest_settings.product_id(), 45830));

    EOS_Connect_Credentials credentials = {};
    credentials.ApiVersion = EOS_CONNECT_CREDENTIALS_API_LATEST;
    credentials.Token = "device";
    credentials.Type = EOS_EExternalCredentialType::EOS_ECT_DEVICEID_ACCESS_TOKEN;
    EOS_Connect_LoginOptions login = {};
    login.ApiVersion = EOS_CONNECT_LOGIN_API_LATEST;
    login.Credentials = &credentials;
    host_connect.login(&login, 0, ignore_login);
    guest_connect.login(&login, 0, ignore_login);
    host_cb.tick();
    guest_cb.tick();
    pump(host_net, guest_net, [&]() {
        return host_connect.known_peer_count() > 0 && guest_connect.known_peer_count() > 0;
    });
    REQUIRE(host_connect.known_peer_count() == 1);

    EOS_ProductUserId host_id =
        id_registry::instance().get_product_user_id(host_settings.product_user_id());
    EOS_ProductUserId guest_id =
        id_registry::instance().get_product_user_id(guest_settings.product_user_id());

    // The host opens a lobby.
    EOS_Lobby_CreateLobbyOptions create = {};
    create.ApiVersion = EOS_LOBBY_CREATELOBBY_API_LATEST;
    create.LocalUserId = host_id;
    create.MaxLobbyMembers = 4;
    create.PermissionLevel = EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED;
    create.BucketId = "Coop";
    create.bAllowInvites = EOS_TRUE;
    create.bEnableJoinById = EOS_TRUE; // the guest joins this lobby by id
    host.create_lobby(&create, 0, on_l_create);
    host_cb.tick();
    REQUIRE(g_l_created);
    const std::string lobby_id = g_l_id;

    // The guest searches for it and joins.
    EOS_Lobby_CreateLobbySearchOptions search_options = {};
    search_options.ApiVersion = EOS_LOBBY_CREATELOBBYSEARCH_API_LATEST;
    search_options.MaxResults = 10;
    EOS_HLobbySearch search = 0;
    REQUIRE(guest.create_lobby_search(&search_options, &search) == EOS_EResult::EOS_Success);
    EOS_Lobby_AttributeData bucket = {};
    bucket.ApiVersion = EOS_LOBBY_ATTRIBUTEDATA_API_LATEST;
    bucket.Key = EOS_LOBBY_SEARCH_BUCKET_ID;
    bucket.ValueType = EOS_EAttributeType::EOS_AT_STRING;
    bucket.Value.AsUtf8 = "Coop";
    EOS_LobbySearch_SetParameterOptions parameter = {};
    parameter.ApiVersion = EOS_LOBBYSEARCH_SETPARAMETER_API_LATEST;
    parameter.Parameter = &bucket;
    parameter.ComparisonOp = EOS_EComparisonOp::EOS_CO_EQUAL;
    REQUIRE(guest.search_set_parameter(search, &parameter) == EOS_EResult::EOS_Success);
    EOS_LobbySearch_FindOptions find = {};
    find.ApiVersion = EOS_LOBBYSEARCH_FIND_API_LATEST;
    find.LocalUserId = guest_id;
    guest.search_find(search, &find, 0, on_l_find);
    pump(host_net, guest_net, [&]() {
        host_cb.tick();
        guest_cb.tick();
        return g_l_found;
    });
    REQUIRE(guest.search_result_count(search) == 1);

    EOS_LobbySearch_CopySearchResultByIndexOptions pick = {};
    pick.ApiVersion = EOS_LOBBYSEARCH_COPYSEARCHRESULTBYINDEX_API_LATEST;
    pick.LobbyIndex = 0;
    EOS_HLobbyDetails result_details = 0;
    REQUIRE(guest.search_copy_result(search, &pick, &result_details) == EOS_EResult::EOS_Success);

    // The host is unknown until it answers, and the join has to learn it from there.
    EOS_Lobby_JoinLobbyByIdOptions join = {};
    join.ApiVersion = EOS_LOBBY_JOINLOBBYBYID_API_LATEST;
    join.LobbyId = lobby_id.c_str();
    join.LocalUserId = guest_id;
    guest.join_lobby_by_id(&join, 0, reinterpret_cast<EOS_Lobby_OnJoinLobbyByIdCallback>(on_l_join));
    pump(host_net, guest_net, [&]() {
        host_cb.tick();
        guest_cb.tick();
        return g_l_joined;
    });
    REQUIRE(g_l_join_result == EOS_EResult::EOS_Success);

    // Both sides now see two members.
    pump(host_net, guest_net, [&]() {
        host_cb.tick();
        guest_cb.tick();
        return lobby_member_count(host, lobby_id, host_id) == 2 &&
               lobby_member_count(guest, lobby_id, guest_id) == 2;
    });
    CHECK(lobby_member_count(host, lobby_id, host_id) == 2);
    CHECK(lobby_member_count(guest, lobby_id, guest_id) == 2);

    EOS_Lobby_PromoteMemberOptions promote = {};
    promote.ApiVersion = EOS_LOBBY_PROMOTEMEMBER_API_LATEST;
    promote.LobbyId = lobby_id.c_str();
    promote.LocalUserId = host_id;
    promote.TargetUserId = guest_id;
    host.promote_member(&promote, 0, reinterpret_cast<EOS_Lobby_OnPromoteMemberCallback>(on_l_kick));
    pump(host_net, guest_net, [&]() {
        host_cb.tick();
        guest_cb.tick();
        return lobby_owner(guest, lobby_id, guest_id) == guest_id &&
               lobby_owner(host, lobby_id, host_id) == guest_id;
    });
    CHECK(lobby_owner(guest, lobby_id, guest_id) == guest_id);
    CHECK(lobby_owner(host, lobby_id, host_id) == guest_id);

    // The guest, now the owner, kicks the former host, whose copy of the lobby goes away.
    EOS_Lobby_KickMemberOptions kick = {};
    kick.ApiVersion = EOS_LOBBY_KICKMEMBER_API_LATEST;
    kick.LobbyId = lobby_id.c_str();
    kick.LocalUserId = guest_id;
    kick.TargetUserId = host_id;
    guest.kick_member(&kick, 0, on_l_kick);
    pump(host_net, guest_net, [&]() {
        host_cb.tick();
        guest_cb.tick();
        return lobby_member_count(host, lobby_id, host_id) == 0;
    });
    CHECK(lobby_member_count(guest, lobby_id, guest_id) == 1); // just the new owner
    CHECK(lobby_member_count(host, lobby_id, host_id) == 0);   // kicked out

    guest.details_release(result_details);
    guest.search_release(search);
    host.emu_deinit();
    guest.emu_deinit();
    host_connect.emu_deinit();
    guest_connect.emu_deinit();
    host_net.stop();
    guest_net.stop();
    platform::net_shutdown();
}

namespace {

struct lobby_mesh_node : mesh_node {
    sdk_lobby lobby;

    lobby_mesh_node() : lobby(settings, cb, net, connect, events) {}

    void start_all(const char* product, u16 port) {
        lobby.emu_init();
        start(product, port);
    }

    void stop_all() {
        lobby.emu_deinit();
        stop();
    }
};

void host_session_score(mesh_node& node, const char* name, i64 score) {
    EOS_Sessions_CreateSessionModificationOptions create = {};
    create.ApiVersion = EOS_SESSIONS_CREATESESSIONMODIFICATION_API_LATEST;
    create.SessionName = name;
    create.BucketId = "Coop";
    create.MaxPlayers = 4;
    create.LocalUserId = node.id();
    EOS_HSessionModification modification = 0;
    REQUIRE(node.sessions.create_session_modification(&create, &modification) ==
            EOS_EResult::EOS_Success);
    EOS_Sessions_AttributeData data = {};
    data.ApiVersion = EOS_SESSIONS_ATTRIBUTEDATA_API_LATEST;
    data.Key = "score";
    data.ValueType = EOS_EAttributeType::EOS_AT_INT64;
    data.Value.AsInt64 = score;
    EOS_SessionModification_AddAttributeOptions add = {};
    add.ApiVersion = EOS_SESSIONMODIFICATION_ADDATTRIBUTE_API_LATEST;
    add.SessionAttribute = &data;
    add.AdvertisementType = EOS_ESessionAttributeAdvertisementType::EOS_SAAT_Advertise;
    REQUIRE(node.sessions.modification_add_attribute(modification, &add) ==
            EOS_EResult::EOS_Success);
    EOS_Sessions_UpdateSessionOptions update = {};
    update.ApiVersion = EOS_SESSIONS_UPDATESESSION_API_LATEST;
    update.SessionModificationHandle = modification;
    g_host_updated = false;
    node.sessions.update_session(&update, 0, on_host_update);
    node.cb.tick();
    node.sessions.modification_release(modification);
    REQUIRE(g_host_updated);
}

void host_lobby_score(lobby_mesh_node& node, i64 score) {
    EOS_Lobby_CreateLobbyOptions create = {};
    create.ApiVersion = EOS_LOBBY_CREATELOBBY_API_LATEST;
    create.LocalUserId = node.id();
    create.MaxLobbyMembers = 4;
    create.PermissionLevel = EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED;
    create.BucketId = "Coop";
    g_l_created = false;
    node.lobby.create_lobby(&create, 0, on_l_create);
    node.cb.tick();
    REQUIRE(g_l_created);
    EOS_Lobby_UpdateLobbyModificationOptions open = {};
    open.ApiVersion = EOS_LOBBY_UPDATELOBBYMODIFICATION_API_LATEST;
    open.LobbyId = g_l_id.c_str();
    open.LocalUserId = node.id();
    EOS_HLobbyModification modification = 0;
    REQUIRE(node.lobby.update_lobby_modification(&open, &modification) ==
            EOS_EResult::EOS_Success);
    EOS_Lobby_AttributeData data = {};
    data.ApiVersion = EOS_LOBBY_ATTRIBUTEDATA_API_LATEST;
    data.Key = "score";
    data.ValueType = EOS_EAttributeType::EOS_AT_INT64;
    data.Value.AsInt64 = score;
    EOS_LobbyModification_AddAttributeOptions add = {};
    add.ApiVersion = EOS_LOBBYMODIFICATION_ADDATTRIBUTE_API_LATEST;
    add.Attribute = &data;
    add.Visibility = EOS_ELobbyAttributeVisibility::EOS_LAT_PUBLIC;
    REQUIRE(node.lobby.modification_add_attribute(modification, &add) ==
            EOS_EResult::EOS_Success);
    EOS_Lobby_UpdateLobbyOptions update = {};
    update.ApiVersion = EOS_LOBBY_UPDATELOBBY_API_LATEST;
    update.LobbyModificationHandle = modification;
    node.lobby.update_lobby(&update, 0, on_l_update);
    node.cb.tick();
    node.lobby.modification_release(modification);
}

} // namespace

TEST_CASE("a distance search over real routers keeps the nearest sessions of every host") {
    REQUIRE(platform::net_init());
    mesh_node a;
    mesh_node b;
    mesh_node c;
    a.start("mesh-near", 45820);
    b.start("mesh-near", 45820);
    c.start("mesh-near", 45820);
    pump3(a, b, c, [&]() {
        return a.connect.known_peer_count() == 2 && b.connect.known_peer_count() == 2 &&
               c.connect.known_peer_count() == 2;
    });
    REQUIRE(c.connect.known_peer_count() == 2);
    host_session_score(a, "1", 90);
    host_session_score(a, "2", 50);
    host_session_score(a, "3", 12);
    host_session_score(b, "1", 80);
    host_session_score(b, "2", 70);
    host_session_score(b, "3", 9);

    EOS_Sessions_CreateSessionSearchOptions options = {};
    options.ApiVersion = EOS_SESSIONS_CREATESESSIONSEARCH_API_LATEST;
    options.MaxSearchResults = 2;
    EOS_HSessionSearch search = 0;
    REQUIRE(c.sessions.create_session_search(&options, &search) == EOS_EResult::EOS_Success);
    EOS_Sessions_AttributeData wanted = {};
    wanted.ApiVersion = EOS_SESSIONS_ATTRIBUTEDATA_API_LATEST;
    wanted.Key = "score";
    wanted.ValueType = EOS_EAttributeType::EOS_AT_INT64;
    wanted.Value.AsInt64 = 10;
    EOS_SessionSearch_SetParameterOptions parameter = {};
    parameter.ApiVersion = EOS_SESSIONSEARCH_SETPARAMETER_API_LATEST;
    parameter.Parameter = &wanted;
    parameter.ComparisonOp = EOS_EComparisonOp::EOS_CO_DISTANCE;
    REQUIRE(c.sessions.search_set_parameter(search, &parameter) == EOS_EResult::EOS_Success);
    EOS_SessionSearch_FindOptions find = {};
    find.ApiVersion = EOS_SESSIONSEARCH_FIND_API_LATEST;
    find.LocalUserId = c.id();
    g_found = false;
    c.sessions.search_find(search, &find, 0, on_found);
    pump3(a, b, c, [&]() { return g_found; });
    REQUIRE(g_found);

    std::vector<i64> scores;
    for (u32 i = 0; i < c.sessions.search_result_count(search); ++i) {
        EOS_SessionSearch_CopySearchResultByIndexOptions pick = {};
        pick.ApiVersion = EOS_SESSIONSEARCH_COPYSEARCHRESULTBYINDEX_API_LATEST;
        pick.SessionIndex = i;
        EOS_HSessionDetails details = 0;
        REQUIRE(c.sessions.search_copy_result(search, &pick, &details) == EOS_EResult::EOS_Success);
        EOS_SessionDetails_CopySessionAttributeByKeyOptions key = {};
        key.ApiVersion = EOS_SESSIONDETAILS_COPYSESSIONATTRIBUTEBYKEY_API_LATEST;
        key.AttrKey = "score";
        EOS_SessionDetails_Attribute* attribute = 0;
        REQUIRE(c.sessions.details_copy_attribute_by_key(details, &key, &attribute) ==
                EOS_EResult::EOS_Success);
        scores.push_back(attribute->Data->Value.AsInt64);
        release_session_details_attribute(attribute);
        c.sessions.details_release(details);
    }
    CHECK(scores == std::vector<i64>{9, 12});
    c.sessions.search_release(search);
    a.stop();
    b.stop();
    c.stop();
    platform::net_shutdown();
}

TEST_CASE("a distance search over real routers keeps the nearest lobbies of every host") {
    REQUIRE(platform::net_init());
    lobby_mesh_node a;
    lobby_mesh_node b;
    lobby_mesh_node c;
    a.start_all("mesh-near-lobby", 45820);
    b.start_all("mesh-near-lobby", 45820);
    c.start_all("mesh-near-lobby", 45820);
    pump3(a, b, c, [&]() {
        return a.connect.known_peer_count() == 2 && b.connect.known_peer_count() == 2 &&
               c.connect.known_peer_count() == 2;
    });
    REQUIRE(c.connect.known_peer_count() == 2);
    // The ids are random, so with this many a host that does not sort almost surely sends a far one.
    for (i64 score = 20; score < 28; ++score) {
        host_lobby_score(a, score * 10);
        host_lobby_score(b, score * 10 + 5);
    }
    host_lobby_score(a, 12);
    host_lobby_score(b, 9);

    EOS_Lobby_CreateLobbySearchOptions options = {};
    options.ApiVersion = EOS_LOBBY_CREATELOBBYSEARCH_API_LATEST;
    options.MaxResults = 2;
    EOS_HLobbySearch search = 0;
    REQUIRE(c.lobby.create_lobby_search(&options, &search) == EOS_EResult::EOS_Success);
    EOS_Lobby_AttributeData wanted = {};
    wanted.ApiVersion = EOS_LOBBY_ATTRIBUTEDATA_API_LATEST;
    wanted.Key = "score";
    wanted.ValueType = EOS_EAttributeType::EOS_AT_INT64;
    wanted.Value.AsInt64 = 10;
    EOS_LobbySearch_SetParameterOptions parameter = {};
    parameter.ApiVersion = EOS_LOBBYSEARCH_SETPARAMETER_API_LATEST;
    parameter.Parameter = &wanted;
    parameter.ComparisonOp = EOS_EComparisonOp::EOS_CO_DISTANCE;
    REQUIRE(c.lobby.search_set_parameter(search, &parameter) == EOS_EResult::EOS_Success);
    EOS_LobbySearch_FindOptions find = {};
    find.ApiVersion = EOS_LOBBYSEARCH_FIND_API_LATEST;
    find.LocalUserId = c.id();
    g_l_found = false;
    c.lobby.search_find(search, &find, 0, on_l_find);
    pump3(a, b, c, [&]() { return g_l_found; });
    REQUIRE(g_l_found);

    std::vector<i64> scores;
    for (u32 i = 0; i < c.lobby.search_result_count(search); ++i) {
        EOS_LobbySearch_CopySearchResultByIndexOptions pick = {};
        pick.ApiVersion = EOS_LOBBYSEARCH_COPYSEARCHRESULTBYINDEX_API_LATEST;
        pick.LobbyIndex = i;
        EOS_HLobbyDetails details = 0;
        REQUIRE(c.lobby.search_copy_result(search, &pick, &details) == EOS_EResult::EOS_Success);
        EOS_LobbyDetails_CopyAttributeByKeyOptions key = {};
        key.ApiVersion = EOS_LOBBYDETAILS_COPYATTRIBUTEBYKEY_API_LATEST;
        key.AttrKey = "score";
        EOS_Lobby_Attribute* attribute = 0;
        REQUIRE(c.lobby.details_copy_attribute_by_key(details, &key, &attribute) ==
                EOS_EResult::EOS_Success);
        scores.push_back(attribute->Data->Value.AsInt64);
        release_lobby_attribute(attribute);
        c.lobby.details_release(details);
    }
    CHECK(scores == std::vector<i64>{9, 12});
    c.lobby.search_release(search);
    a.stop_all();
    b.stop_all();
    c.stop_all();
    platform::net_shutdown();
}

TEST_CASE("an awaited lobby search peer cannot return a lobby owned by somebody else") {
    REQUIRE(platform::net_init());

    sdk_settings search_settings;
    EOS_Platform_Options options = {};
    options.ApiVersion = EOS_PLATFORM_OPTIONS_API_LATEST;
    options.ProductId = "lobby-search-owner";
    search_settings.apply_platform_options(&options);

    callback_manager callbacks;
    message_router search_router;
    message_router responder_router;
    sdk_connect connect(search_settings, callbacks, search_router);
    ui_event_store events;
    sdk_lobby lobby(search_settings, callbacks, search_router, connect, events);
    connect.emu_init();
    lobby.emu_init();

    identity responder_profile;
    test::seed_profile(responder_profile, 0xc3);
    const std::string responder_id =
        test::id_in(responder_profile, search_settings.product_id());
    const std::string unrelated_owner(32, 'f');
    REQUIRE(start_router(search_router, search_settings.profile(),
                         search_settings.product_id(), 45840));
    REQUIRE(start_router(responder_router, responder_profile, search_settings.product_id(), 45840));
    pump(search_router, responder_router, [&]() {
        return !search_router.peer_ids().empty() && !responder_router.peer_ids().empty();
    });
    REQUIRE(search_router.peer_ids().size() == 1);

    EOS_Lobby_CreateLobbySearchOptions create = {};
    create.ApiVersion = EOS_LOBBY_CREATELOBBYSEARCH_API_LATEST;
    create.MaxResults = 10;
    EOS_HLobbySearch search = 0;
    REQUIRE(lobby.create_lobby_search(&create, &search) == EOS_EResult::EOS_Success);
    EOS_Lobby_AttributeData bucket = {};
    bucket.ApiVersion = EOS_LOBBY_ATTRIBUTEDATA_API_LATEST;
    bucket.Key = EOS_LOBBY_SEARCH_BUCKET_ID;
    bucket.ValueType = EOS_EAttributeType::EOS_AT_STRING;
    bucket.Value.AsUtf8 = "Coop";
    EOS_LobbySearch_SetParameterOptions parameter = {};
    parameter.ApiVersion = EOS_LOBBYSEARCH_SETPARAMETER_API_LATEST;
    parameter.Parameter = &bucket;
    parameter.ComparisonOp = EOS_EComparisonOp::EOS_CO_EQUAL;
    REQUIRE(lobby.search_set_parameter(search, &parameter) == EOS_EResult::EOS_Success);

    EOS_LobbySearch_FindOptions find = {};
    find.ApiVersion = EOS_LOBBYSEARCH_FIND_API_LATEST;
    find.LocalUserId = id_registry::instance().get_product_user_id(
        search_settings.product_user_id());
    g_l_found = false;
    lobby.search_find(search, &find, 0, on_l_find);

    lobby_search_response planted;
    planted.search_id = "1";
    lobby_infos result;
    result.lobby_id = std::string(32, '4');
    result.revision = 1;
    result.owner_id = unrelated_owner;
    result.bucket_id = "Coop";
    result.permission_level =
        static_cast<i32>(EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED);
    result.max_members = 4;
    result.available_slots = 3;
    planted.lobbies.push_back(result);
    byte_writer writer;
    serialize(writer, planted);
    net_envelope envelope;
    envelope.type_tag = static_cast<u16>(message_type::lobby_search_response);
    envelope.source_id = responder_id;
    envelope.game_id = search_settings.product_id();
    envelope.payload = writer.data();
    lobby.on_network_message(envelope);

    // The malformed answer counts for nothing; the later empty one ends the search.
    lobby_search_response empty;
    empty.search_id = "1";
    byte_writer empty_writer;
    serialize(empty_writer, empty);
    envelope.payload = empty_writer.data();
    lobby.on_network_message(envelope);
    callbacks.tick();

    REQUIRE(g_l_found);
    CHECK(lobby.search_result_count(search) == 0);

    lobby.search_release(search);
    lobby.emu_deinit();
    connect.emu_deinit();
    search_router.stop();
    responder_router.stop();
    platform::net_shutdown();
}

TEST_CASE("an answer reaches only the session search that asked") {
    REQUIRE(platform::net_init());

    sdk_settings settings;
    EOS_Platform_Options options = {};
    options.ApiVersion = EOS_PLATFORM_OPTIONS_API_LATEST;
    options.ProductId = "session-search-ids";
    settings.apply_platform_options(&options);

    callback_manager callbacks;
    message_router router;
    message_router peer_router;
    sdk_connect connect(settings, callbacks, router);
    ui_event_store events;
    sdk_sessions sessions(settings, callbacks, router, connect, events);
    connect.emu_init();
    sessions.emu_init();

    identity peer_profile;
    test::seed_profile(peer_profile, 0xc4);
    const std::string peer_id = test::id_in(peer_profile, settings.product_id());
    REQUIRE(start_router(router, settings.profile(), settings.product_id(), 45840));
    REQUIRE(start_router(peer_router, peer_profile, settings.product_id(), 45840));
    pump(router, peer_router, [&]() {
        return !router.peer_ids().empty() && !peer_router.peer_ids().empty();
    });
    REQUIRE(router.peer_ids().size() == 1);

    session_infos found;
    found.session_id = std::string(32, '4');
    found.owner_id = peer_id;
    found.bucket_id = "coop";
    found.max_players = 4;
    found.state = static_cast<i32>(EOS_EOnlineSessionState::EOS_OSS_Pending);

    EOS_HSessionSearch searches[2] = {0, 0};
    for (std::size_t i = 0; i < 2; ++i) {
        EOS_Sessions_CreateSessionSearchOptions create = {};
        create.ApiVersion = EOS_SESSIONS_CREATESESSIONSEARCH_API_LATEST;
        create.MaxSearchResults = 10;
        REQUIRE(sessions.create_session_search(&create, &searches[i]) ==
                EOS_EResult::EOS_Success);
        EOS_SessionSearch_SetSessionIdOptions by_id = {};
        by_id.ApiVersion = EOS_SESSIONSEARCH_SETSESSIONID_API_LATEST;
        by_id.SessionId = found.session_id.c_str();
        REQUIRE(sessions.search_set_session_id(searches[i], &by_id) == EOS_EResult::EOS_Success);
        EOS_SessionSearch_FindOptions find = {};
        find.ApiVersion = EOS_SESSIONSEARCH_FIND_API_LATEST;
        find.LocalUserId = id_registry::instance().get_product_user_id(
            settings.product_user_id());
        sessions.search_find(searches[i], &find, 0, on_found);
    }
    REQUIRE(sessions.pending_operation_count() == 2);

    for (std::size_t i = 0; i < 2; ++i) {
        session_search_response answer;
        answer.search_id = i == 0 ? "2" : "1";
        if (i == 0) {
            answer.sessions.push_back(found);
        }
        byte_writer writer;
        serialize(writer, answer);
        net_envelope envelope;
        envelope.type_tag = static_cast<u16>(message_type::session_search_response);
        envelope.source_id = peer_id;
        envelope.game_id = settings.product_id();
        envelope.payload = writer.data();
        sessions.on_network_message(envelope);
    }
    callbacks.tick();
    CHECK(sessions.pending_operation_count() == 0);
    CHECK(sessions.search_result_count(searches[0]) == 0);
    CHECK(sessions.search_result_count(searches[1]) == 1);

    sessions.search_release(searches[0]);
    sessions.search_release(searches[1]);
    sessions.emu_deinit();
    connect.emu_deinit();
    router.stop();
    peer_router.stop();
    platform::net_shutdown();
}

TEST_CASE("reliability picks the transport, and an unreliable packet really does take the datagram path") {
    REQUIRE(platform::net_init());
    g_request_count = 0;
    g_alice_established = 0;
    g_bob_established = 0;

    sdk_settings alice_settings;
    sdk_settings bob_settings;
    EOS_Platform_Options options = {};
    options.ApiVersion = EOS_PLATFORM_OPTIONS_API_LATEST;
    options.ProductId = "co-op-game";
    alice_settings.apply_platform_options(&options);
    bob_settings.apply_platform_options(&options);

    callback_manager alice_callbacks;
    callback_manager bob_callbacks;
    message_router alice_net;
    message_router bob_net;
    sdk_p2p alice(alice_settings, alice_callbacks, alice_net);
    sdk_p2p bob(bob_settings, bob_callbacks, bob_net);
    alice.emu_init();
    bob.emu_init();

    REQUIRE(start_router(alice_net, alice_settings.profile(), alice_settings.product_id(), 45850));
    REQUIRE(start_router(bob_net, bob_settings.profile(), bob_settings.product_id(), 45850));

    EOS_ProductUserId alice_id_h =
        id_registry::instance().get_product_user_id(alice_settings.product_user_id());
    EOS_ProductUserId bob_id_h =
        id_registry::instance().get_product_user_id(bob_settings.product_user_id());
    REQUIRE(bob.add_notify_connection_request(0, 0, on_request) != EOS_INVALID_NOTIFICATIONID);

    pump(alice_net, bob_net, [&]() {
        return !alice_net.peer_ids().empty() && !bob_net.peer_ids().empty();
    });
    REQUIRE(alice_net.peer_ids().size() == 1);

    EOS_P2P_SocketId socket = {};
    socket.ApiVersion = EOS_P2P_SOCKETID_API_LATEST;
    std::strncpy(socket.SocketName, "game", EOS_P2P_SOCKETID_SOCKETNAME_SIZE - 1);

    // A reliable packet opens the connection, so only the next one tests the datagrams.
    const u8 hello[] = {0x01};
    EOS_P2P_SendPacketOptions send = {};
    send.ApiVersion = EOS_P2P_SENDPACKET_API_LATEST;
    send.LocalUserId = alice_id_h;
    send.RemoteUserId = bob_id_h;
    send.SocketId = &socket;
    send.Channel = 1;
    send.DataLengthBytes = sizeof(hello);
    send.Data = hello;
    send.bAllowDelayedDelivery = EOS_TRUE;
    send.Reliability = EOS_EPacketReliability::EOS_PR_ReliableOrdered;
    REQUIRE(alice.send_packet(&send) == EOS_EResult::EOS_Success);

    pump(alice_net, bob_net, [&]() {
        bob_callbacks.tick();
        return g_request_count > 0;
    });
    EOS_P2P_AcceptConnectionOptions accept = {};
    accept.ApiVersion = EOS_P2P_ACCEPTCONNECTION_API_LATEST;
    accept.LocalUserId = bob_id_h;
    accept.RemoteUserId = alice_id_h;
    accept.SocketId = &socket;
    REQUIRE(bob.accept_connection(&accept) == EOS_EResult::EOS_Success);

    EOS_P2P_GetNextReceivedPacketSizeOptions size_options = {};
    size_options.ApiVersion = EOS_P2P_GETNEXTRECEIVEDPACKETSIZE_API_LATEST;
    size_options.LocalUserId = bob_id_h;
    u32 size = 0;
    pump(alice_net, bob_net, [&]() {
        alice_callbacks.tick();
        bob_callbacks.tick();
        return bob.get_next_received_packet_size(&size_options, &size) == EOS_EResult::EOS_Success;
    });
    REQUIRE(size == sizeof(hello));

    // The reliable packet took the mesh, as it must: nothing has gone by datagram.
    CHECK(alice_net.datagrams_sent() == 0);
    CHECK(bob_net.datagrams_received() == 0);

    EOS_P2P_ReceivePacketOptions receive = {};
    receive.ApiVersion = EOS_P2P_RECEIVEPACKET_API_LATEST;
    receive.LocalUserId = bob_id_h;
    receive.MaxDataSizeBytes = 16;
    EOS_ProductUserId from = 0;
    EOS_P2P_SocketId from_socket = {};
    u8 channel = 0;
    u8 buffer[16] = {0};
    u32 written = 0;
    REQUIRE(bob.receive_packet(&receive, &from, &from_socket, &channel, buffer, &written) ==
            EOS_EResult::EOS_Success);

    // The port came with the sealed advertisement that each side sends on meeting.
    const u8 movement[] = {0x10, 0x20, 0x30, 0x40};
    send.Channel = 2;
    send.DataLengthBytes = sizeof(movement);
    send.Data = movement;
    send.Reliability = EOS_EPacketReliability::EOS_PR_UnreliableUnordered;

    pump(alice_net, bob_net, [&]() {
        if (alice_net.datagrams_sent() == 0) {
            alice.send_packet(&send);
        }
        alice_callbacks.tick();
        bob_callbacks.tick();
        return bob.get_next_received_packet_size(&size_options, &size) == EOS_EResult::EOS_Success;
    });

    // It went as a datagram, and it arrived as one.
    CHECK(alice_net.datagrams_sent() >= 1);
    CHECK(bob_net.datagrams_received() >= 1);

    // And it is the same packet the game handed us: the transport changed, the contract did not.
    REQUIRE(bob.receive_packet(&receive, &from, &from_socket, &channel, buffer, &written) ==
            EOS_EResult::EOS_Success);
    CHECK(written == sizeof(movement));
    CHECK(channel == 2);
    CHECK(std::memcmp(buffer, movement, sizeof(movement)) == 0);
    // Who it is from is the key that opened it, not anything the datagram said about itself.
    REQUIRE(from != 0);
    CHECK(from->id_str == alice_settings.product_user_id());
    CHECK(std::string(from_socket.SocketName) == "game");

    // A reliable packet still takes the mesh, even now that the datagram path is there to take.
    const u64 datagrams_before = alice_net.datagrams_sent();
    const u8 important[] = {0xaa, 0xbb};
    send.Channel = 3;
    send.DataLengthBytes = sizeof(important);
    send.Data = important;
    send.Reliability = EOS_EPacketReliability::EOS_PR_ReliableOrdered;
    REQUIRE(alice.send_packet(&send) == EOS_EResult::EOS_Success);

    pump(alice_net, bob_net, [&]() {
        alice_callbacks.tick();
        bob_callbacks.tick();
        return bob.get_next_received_packet_size(&size_options, &size) == EOS_EResult::EOS_Success;
    });
    REQUIRE(bob.receive_packet(&receive, &from, &from_socket, &channel, buffer, &written) ==
            EOS_EResult::EOS_Success);
    CHECK(channel == 3);
    CHECK(alice_net.datagrams_sent() == datagrams_before);

    alice.emu_deinit();
    bob.emu_deinit();
    alice_net.stop();
    bob_net.stop();
    platform::net_shutdown();
}

namespace {

struct social_node {
    sdk_settings settings;
    callback_manager cb;
    message_router net;
    sdk_connect connect;
    sdk_friends friends;
    sdk_userinfo userinfo;

    social_node()
        : connect(settings, cb, net), friends(settings, cb, net),
          userinfo(settings, cb, net, connect) {}

    void start(const char* product, const char* username, u16 port) {
        EOS_Platform_Options options = {};
        options.ApiVersion = EOS_PLATFORM_OPTIONS_API_LATEST;
        options.ProductId = product;
        settings.apply_platform_options(&options);
        settings.set_username(username);
        connect.emu_init();
        friends.emu_init();
        userinfo.emu_init();
        REQUIRE(start_router(net, settings.profile(), settings.product_id(), port));

        EOS_Connect_Credentials credentials = {};
        credentials.ApiVersion = EOS_CONNECT_CREDENTIALS_API_LATEST;
        credentials.Token = "device";
        credentials.Type = EOS_EExternalCredentialType::EOS_ECT_DEVICEID_ACCESS_TOKEN;
        EOS_Connect_LoginOptions login = {};
        login.ApiVersion = EOS_CONNECT_LOGIN_API_LATEST;
        login.Credentials = &credentials;
        connect.login(&login, 0, ignore_login);
        cb.tick();
    }
    void stop() {
        userinfo.emu_deinit();
        friends.emu_deinit();
        connect.emu_deinit();
        net.stop();
    }
    EOS_EpicAccountId epic() {
        return id_registry::instance().get_epic_account_id(settings.epic_account_id());
    }
    i32 friend_count() {
        EOS_Friends_GetFriendsCountOptions count = {};
        count.ApiVersion = EOS_FRIENDS_GETFRIENDSCOUNT_API_LATEST;
        count.LocalUserId = epic();
        return friends.get_friends_count(&count);
    }
};

template <class predicate>
void pump_social(social_node& a, social_node& b, predicate done, int max_ms = 8000) {
    for (int elapsed = 0; elapsed < max_ms && !done(); elapsed += 10) {
        a.net.cb_run_frame();
        b.net.cb_run_frame();
        a.cb.tick();
        b.cb.tick();
        if (!done()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
}

int g_e2e_updates;
EOS_EFriendsStatus g_e2e_update_cur;
std::string g_e2e_update_target;
void EOS_CALL on_e2e_friends_update(const EOS_Friends_OnFriendsUpdateInfo* info) {
    g_e2e_updates++;
    g_e2e_update_cur = info->CurrentStatus;
    g_e2e_update_target = (info->TargetUserId != 0) ? info->TargetUserId->id_str : std::string();
}

} // namespace

TEST_CASE("two instances become friends over the mesh with names and part on hangup") {
    REQUIRE(platform::net_init());
    g_e2e_updates = 0;
    g_e2e_update_cur = EOS_EFriendsStatus::EOS_FS_NotFriends;
    g_e2e_update_target.clear();

    social_node alice;
    social_node bob;
    alice.start("social-game", "Alice", 45820);
    bob.start("social-game", "Bob", 45820);
    REQUIRE(alice.settings.epic_account_id() != bob.settings.epic_account_id());
    const std::string bob_epic = bob.settings.epic_account_id();

    EOS_Friends_AddNotifyFriendsUpdateOptions notify = {};
    notify.ApiVersion = EOS_FRIENDS_ADDNOTIFYFRIENDSUPDATE_API_LATEST;
    const EOS_NotificationId note =
        alice.friends.add_notify_friends_update(&notify, 0, on_e2e_friends_update);
    REQUIRE(note != EOS_INVALID_NOTIFICATIONID);

    // The name comes last, after discovery, mesh and login, so it shows that all of them ran.
    EOS_UserInfo_CopyUserInfoOptions copy = {};
    copy.ApiVersion = EOS_USERINFO_COPYUSERINFO_API_LATEST;
    copy.LocalUserId = alice.epic();
    copy.TargetUserId = bob.epic();
    bool name_seen = false;
    pump_social(alice, bob, [&]() {
        EOS_UserInfo* info = 0;
        if (alice.userinfo.copy_user_info(&copy, &info) != EOS_EResult::EOS_Success || info == 0) {
            return false;
        }
        name_seen = (info->DisplayName != 0) && std::string(info->DisplayName) == "Bob";
        release_user_info(info);
        return name_seen;
    });
    REQUIRE(name_seen);

    // Bob is a friend, under the id his key derived, and the update fired naming him.
    CHECK(alice.friend_count() == 1);
    EOS_Friends_GetStatusOptions gs = {};
    gs.ApiVersion = EOS_FRIENDS_GETSTATUS_API_LATEST;
    gs.LocalUserId = alice.epic();
    gs.TargetUserId = bob.epic();
    CHECK(alice.friends.get_status(&gs) == EOS_EFriendsStatus::EOS_FS_Friends);
    CHECK(g_e2e_updates >= 1);
    CHECK(g_e2e_update_cur == EOS_EFriendsStatus::EOS_FS_Friends);
    CHECK(g_e2e_update_target == bob_epic);

    const int updates_before_hangup = g_e2e_updates;
    bob.stop();
    for (int i = 0; i < 400 && alice.friend_count() != 0; i++) {
        alice.net.cb_run_frame();
        alice.cb.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(alice.friend_count() == 0);
    CHECK(alice.friends.get_status(&gs) == EOS_EFriendsStatus::EOS_FS_NotFriends);
    // The reverse FriendsUpdate fired, naming Bob dropping to NotFriends.
    CHECK(g_e2e_updates > updates_before_hangup);
    CHECK(g_e2e_update_cur == EOS_EFriendsStatus::EOS_FS_NotFriends);
    CHECK(g_e2e_update_target == bob_epic);

    // And his info is no longer resolvable.
    EOS_UserInfo* gone = reinterpret_cast<EOS_UserInfo*>(1);
    CHECK(alice.userinfo.copy_user_info(&copy, &gone) == EOS_EResult::EOS_NotFound);
    CHECK((gone == 0));

    alice.friends.remove_notify_friends_update(note);
    alice.stop();
    platform::net_shutdown();
}

TEST_CASE("a real mesh writes its lifecycle into the trace") {
    REQUIRE(platform::net_init());

    const std::string dir = std::string(EOSR_TEST_PROFILE_DIR) + "/net-trace";
    platform::make_directories(dir);
    platform::remove_file(dir + "/trace.jsonl");
    platform::remove_file(dir + "/runtime.json");

    resolved_config config;
    config.data_dir = dir;
    config.run_dir = dir;            // runner mode: a known directory to read back
    config.trace_dir = dir;
    config.level = trace_level::lifecycle;
    config.trace_max_bytes = 1048576;
    config.trace_max_rotated_files = 2;
    config.display_name = "Marlowe";

    tracer& trace = global_tracer();
    trace.stop();
    trace.start(config);
    CHECK(trace.enabled());
    if (!trace.enabled()) {
        platform::net_shutdown();
        return;
    }

    bool meshed = false;
    {
        message_router alice;
        message_router bob;
        const bool alice_started = start_router(alice, alice_profile(), test_game, 45730);
        const bool bob_started = start_router(bob, bob_profile(), test_game, 45730);
        CHECK(alice_started);
        CHECK(bob_started);
        if (alice_started && bob_started) {
            pump(alice, bob, [&]() {
                return !alice.peer_ids().empty() && !bob.peer_ids().empty();
            });
            meshed = alice.peer_ids().size() == 1 && bob.peer_ids().size() == 1;
            CHECK(meshed);
        }
        alice.stop();
        bob.stop();
    }
    trace.stop();
    platform::net_shutdown();

    std::string text;
    const platform::file_read read =
        platform::read_file_capped(dir + "/trace.jsonl", 4 * 1024 * 1024, text);
    CHECK(read == platform::file_read::ok);
    if (read != platform::file_read::ok || !meshed) {
        return;
    }

    // Two instances with one slot would never have met.
    CHECK(text.find("\"event\":\"listen\"") != std::string::npos);
    CHECK(text.find("\"port\":45730") != std::string::npos);
    CHECK(text.find("\"port\":45731") != std::string::npos);

    const std::size_t at_discover = text.find("\"event\":\"discover\"");
    const std::size_t at_handshake = text.find("\"reason\":\"complete\"");
    const std::size_t at_adopt = text.find("\"event\":\"adopt\"");
    CHECK(at_discover != std::string::npos);
    CHECK(at_handshake != std::string::npos);
    CHECK(at_adopt != std::string::npos);
    CHECK(at_discover < at_handshake);
    CHECK(at_handshake < at_adopt);
    CHECK(text.find("\"event\":\"drop\"") != std::string::npos);
    CHECK(text.find("\"reason\":\"local_shutdown\"") != std::string::npos);

    // The fingerprint joins two traces; the raw id must not show in either.
    CHECK(text.find("\"peer_fp\":\"" + peer_fingerprint(alice_id()) + "\"") !=
          std::string::npos);
    CHECK(text.find("\"peer_fp\":\"" + peer_fingerprint(bob_id()) + "\"") != std::string::npos);
    CHECK(text.find(alice_id()) == std::string::npos);
    CHECK(text.find(bob_id()) == std::string::npos);
}

TEST_CASE("a session search takes a row only from the host that owns it") {
    REQUIRE(platform::net_init());
    mesh_node peer;
    mesh_node guest;
    peer.start("mesh-owner", 45820);
    guest.start("mesh-owner", 45820);
    pump(peer.net, guest.net, [&]() { return guest.connect.known_peer_count() == 1; });
    REQUIRE(guest.connect.known_peer_count() == 1);

    g_found = false;
    EOS_HSessionSearch search = bucket_search(guest.sessions, guest.id(), "Coop");
    EOS_SessionSearch_FindOptions find = {};
    find.ApiVersion = EOS_SESSIONSEARCH_FIND_API_LATEST;
    find.LocalUserId = guest.id();
    guest.sessions.search_find(search, &find, 0, on_found);
    session_search_response answer;
    answer.search_id = "1";
    answer.sessions.resize(2);
    for (session_infos& row : answer.sessions) {
        row.bucket_id = "Coop";
        row.max_players = 4;
        row.state = static_cast<i32>(EOS_EOnlineSessionState::EOS_OSS_Pending);
    }
    answer.sessions[0].session_id = "someone-elses";
    answer.sessions[0].owner_id = std::string(32, 'a');
    answer.sessions[1].session_id = "its-own";
    answer.sessions[1].owner_id = peer.settings.product_user_id();
    byte_writer writer;
    serialize(writer, answer);
    net_envelope envelope;
    envelope.type_tag = static_cast<u16>(message_type::session_search_response);
    envelope.source_id = peer.settings.product_user_id();
    envelope.game_id = guest.settings.product_id();
    envelope.payload = writer.data();
    guest.sessions.on_network_message(envelope);
    guest.cb.tick();
    REQUIRE(g_found);
    REQUIRE(guest.sessions.search_result_count(search) == 1);

    EOS_SessionSearch_CopySearchResultByIndexOptions pick = {};
    pick.ApiVersion = EOS_SESSIONSEARCH_COPYSEARCHRESULTBYINDEX_API_LATEST;
    EOS_HSessionDetails details = 0;
    REQUIRE(guest.sessions.search_copy_result(search, &pick, &details) == EOS_EResult::EOS_Success);
    EOS_SessionDetails_Info* info = 0;
    REQUIRE(guest.sessions.details_copy_info(details, &info) == EOS_EResult::EOS_Success);
    CHECK(std::string(info->SessionId) == "its-own");
    release_session_details_info(info);
    guest.sessions.details_release(details);
    guest.sessions.search_release(search);
    guest.stop();
    peer.stop();
    platform::net_shutdown();
}

TEST_CASE("a session search tests an answer by every construct of its pattern") {
    REQUIRE(platform::net_init());
    mesh_node peer;
    mesh_node guest;
    peer.start("mesh-pattern", 45820);
    guest.start("mesh-pattern", 45820);
    pump(peer.net, guest.net, [&]() { return guest.connect.known_peer_count() == 1; });
    REQUIRE(guest.connect.known_peer_count() == 1);

    u32 searches = 0;
    for (const test::regex_case& one : test::regex_cases()) {
        CAPTURE(one.pattern);
        CAPTURE(one.text);
        EOS_Sessions_CreateSessionSearchOptions create = {};
        create.ApiVersion = EOS_SESSIONS_CREATESESSIONSEARCH_API_LATEST;
        create.MaxSearchResults = 10;
        EOS_HSessionSearch search = 0;
        REQUIRE(guest.sessions.create_session_search(&create, &search) == EOS_EResult::EOS_Success);
        EOS_Sessions_AttributeData wanted = {};
        wanted.ApiVersion = EOS_SESSIONS_ATTRIBUTEDATA_API_LATEST;
        wanted.Key = "mode";
        wanted.ValueType = EOS_EAttributeType::EOS_AT_STRING;
        wanted.Value.AsUtf8 = one.pattern;
        EOS_SessionSearch_SetParameterOptions parameter = {};
        parameter.ApiVersion = EOS_SESSIONSEARCH_SETPARAMETER_API_LATEST;
        parameter.Parameter = &wanted;
        parameter.ComparisonOp = EOS_EComparisonOp::EOS_CO_REGEXMATCH;
        REQUIRE(guest.sessions.search_set_parameter(search, &parameter) == EOS_EResult::EOS_Success);
        EOS_SessionSearch_FindOptions find = {};
        find.ApiVersion = EOS_SESSIONSEARCH_FIND_API_LATEST;
        find.LocalUserId = guest.id();
        g_found = false;
        guest.sessions.search_find(search, &find, 0, on_found);

        session_search_response answer;
        answer.search_id = std::to_string(++searches);
        answer.sessions.resize(1);
        session_infos& row = answer.sessions[0];
        row.session_id = "theirs";
        row.owner_id = peer.settings.product_user_id();
        row.state = static_cast<i32>(EOS_EOnlineSessionState::EOS_OSS_Pending);
        row.attributes.resize(1);
        row.attributes[0].key = "mode";
        row.attributes[0].value_type = attribute_string;
        row.attributes[0].as_string = one.text;
        byte_writer writer;
        serialize(writer, answer);
        net_envelope envelope;
        envelope.type_tag = static_cast<u16>(message_type::session_search_response);
        envelope.source_id = peer.settings.product_user_id();
        envelope.game_id = guest.settings.product_id();
        envelope.payload = writer.data();
        guest.sessions.on_network_message(envelope);
        guest.cb.tick();
        CHECK(g_found);
        CHECK(guest.sessions.search_result_count(search) == (one.matches ? 1u : 0u));
        guest.sessions.search_release(search);
    }
    guest.stop();
    peer.stop();
    platform::net_shutdown();
}

TEST_CASE("a session search has the steps of a tick for each answer") {
    REQUIRE(platform::net_init());
    mesh_node peer;
    mesh_node guest;
    peer.start("mesh-steps", 45820);
    guest.start("mesh-steps", 45820);
    pump(peer.net, guest.net, [&]() { return guest.connect.known_peer_count() == 1; });
    REQUIRE(guest.connect.known_peer_count() == 1);

    u32 searches = 0;
    const std::string list = std::string(8191, ';') + "x";
    const struct {
        EOS_EComparisonOp op;
        std::string mine;
        std::string theirs;
    } cases[] = {
        {EOS_EComparisonOp::EOS_CO_ANYOF, "x", list},
        {EOS_EComparisonOp::EOS_CO_NOTANYOF, "y", list},
        {EOS_EComparisonOp::EOS_CO_ONEOF, list, "x"},
        {EOS_EComparisonOp::EOS_CO_NOTONEOF, list, "y"},
        {EOS_EComparisonOp::EOS_CO_CONTAINS, std::string(8191, 'a') + "!", "a!"},
    };
    for (const auto& one : cases) {
        CAPTURE(static_cast<i32>(one.op));
        EOS_Sessions_CreateSessionSearchOptions create = {};
        create.ApiVersion = EOS_SESSIONS_CREATESESSIONSEARCH_API_LATEST;
        create.MaxSearchResults = 200;
        EOS_HSessionSearch search = 0;
        REQUIRE(guest.sessions.create_session_search(&create, &search) == EOS_EResult::EOS_Success);
        EOS_Sessions_AttributeData wanted = {};
        wanted.ApiVersion = EOS_SESSIONS_ATTRIBUTEDATA_API_LATEST;
        wanted.Key = "mode";
        wanted.ValueType = EOS_EAttributeType::EOS_AT_STRING;
        wanted.Value.AsUtf8 = one.theirs.c_str();
        EOS_SessionSearch_SetParameterOptions parameter = {};
        parameter.ApiVersion = EOS_SESSIONSEARCH_SETPARAMETER_API_LATEST;
        parameter.Parameter = &wanted;
        parameter.ComparisonOp = one.op;
        REQUIRE(guest.sessions.search_set_parameter(search, &parameter) == EOS_EResult::EOS_Success);
        for (int turn = 0; turn < 2; ++turn) {
            EOS_SessionSearch_FindOptions find = {};
            find.ApiVersion = EOS_SESSIONSEARCH_FIND_API_LATEST;
            find.LocalUserId = guest.id();
            g_found = false;
            guest.sessions.search_find(search, &find, 0, on_found);

            session_search_response answer;
            answer.search_id = std::to_string(++searches);
            session_infos row;
            row.session_id = "theirs";
            row.owner_id = peer.settings.product_user_id();
            row.state = static_cast<i32>(EOS_EOnlineSessionState::EOS_OSS_Pending);
            row.attributes.resize(1);
            row.attributes[0].key = "mode";
            row.attributes[0].value_type = attribute_string;
            row.attributes[0].as_string = one.mine;
            answer.sessions.resize(115, row);
            byte_writer writer;
            serialize(writer, answer);
            net_envelope envelope;
            envelope.type_tag = static_cast<u16>(message_type::session_search_response);
            envelope.source_id = peer.settings.product_user_id();
            envelope.game_id = guest.settings.product_id();
            envelope.payload = writer.data();
            guest.sessions.on_network_message(envelope);
            guest.cb.tick();
            CHECK(g_found);
            CHECK(guest.sessions.search_result_count(search) == 114);
        }
        guest.sessions.search_release(search);
    }
    guest.stop();
    peer.stop();
    platform::net_shutdown();
}

TEST_CASE("two session searches answered in one tick have their own steps") {
    REQUIRE(platform::net_init());
    mesh_node peer;
    mesh_node guest;
    peer.start("mesh-steps", 45820);
    guest.start("mesh-steps", 45820);
    pump(peer.net, guest.net, [&]() { return guest.connect.known_peer_count() == 1; });
    REQUIRE(guest.connect.known_peer_count() == 1);

    EOS_HSessionSearch searches[2] = {};
    for (EOS_HSessionSearch& search : searches) {
        EOS_Sessions_CreateSessionSearchOptions create = {};
        create.ApiVersion = EOS_SESSIONS_CREATESESSIONSEARCH_API_LATEST;
        create.MaxSearchResults = 200;
        REQUIRE(guest.sessions.create_session_search(&create, &search) == EOS_EResult::EOS_Success);
        EOS_Sessions_AttributeData wanted = {};
        wanted.ApiVersion = EOS_SESSIONS_ATTRIBUTEDATA_API_LATEST;
        wanted.Key = "mode";
        wanted.ValueType = EOS_EAttributeType::EOS_AT_STRING;
        wanted.Value.AsUtf8 = "a!";
        EOS_SessionSearch_SetParameterOptions parameter = {};
        parameter.ApiVersion = EOS_SESSIONSEARCH_SETPARAMETER_API_LATEST;
        parameter.Parameter = &wanted;
        parameter.ComparisonOp = EOS_EComparisonOp::EOS_CO_CONTAINS;
        REQUIRE(guest.sessions.search_set_parameter(search, &parameter) == EOS_EResult::EOS_Success);
        EOS_SessionSearch_FindOptions find = {};
        find.ApiVersion = EOS_SESSIONSEARCH_FIND_API_LATEST;
        find.LocalUserId = guest.id();
        guest.sessions.search_find(search, &find, 0, on_found);
    }
    for (int i = 1; i <= 2; ++i) {
        session_search_response answer;
        answer.search_id = std::to_string(i);
        session_infos row;
        row.session_id = "theirs";
        row.owner_id = peer.settings.product_user_id();
        row.state = static_cast<i32>(EOS_EOnlineSessionState::EOS_OSS_Pending);
        row.attributes.resize(1);
        row.attributes[0].key = "mode";
        row.attributes[0].value_type = attribute_string;
        row.attributes[0].as_string = std::string(8191, 'a') + "!";
        answer.sessions.resize(114, row);
        byte_writer writer;
        serialize(writer, answer);
        net_envelope envelope;
        envelope.type_tag = static_cast<u16>(message_type::session_search_response);
        envelope.source_id = peer.settings.product_user_id();
        envelope.game_id = guest.settings.product_id();
        envelope.payload = writer.data();
        guest.sessions.on_network_message(envelope);
    }
    guest.cb.tick();
    for (EOS_HSessionSearch search : searches) {
        CHECK(guest.sessions.search_result_count(search) == 114);
        guest.sessions.search_release(search);
    }
    guest.stop();
    peer.stop();
    platform::net_shutdown();
}

TEST_CASE("a handle from before the start does not open a closed match") {
    REQUIRE(platform::net_init());
    mesh_node host;
    mesh_node guest;
    host.start("mesh-state", 45820);
    guest.start("mesh-state", 45820);
    pump(host.net, guest.net, [&]() {
        return host.connect.known_peer_count() == 1 && guest.connect.known_peer_count() == 1;
    });
    REQUIRE(host.connect.known_peer_count() == 1);
    REQUIRE(guest.connect.known_peer_count() == 1);
    host_session_score(host, "match", 1);

    // This handle goes on saying that the session is pending.
    g_found = false;
    EOS_HSessionSearch search = bucket_search(guest.sessions, guest.id(), "Coop");
    EOS_SessionSearch_FindOptions find = {};
    find.ApiVersion = EOS_SESSIONSEARCH_FIND_API_LATEST;
    find.LocalUserId = guest.id();
    guest.sessions.search_find(search, &find, 0, on_found);
    const auto until = [&](const bool& done) {
        pump(host.net, guest.net, [&]() {
            host.cb.tick();
            guest.cb.tick();
            return done;
        });
    };
    until(g_found);
    REQUIRE(guest.sessions.search_result_count(search) == 1);
    EOS_SessionSearch_CopySearchResultByIndexOptions pick = {};
    pick.ApiVersion = EOS_SESSIONSEARCH_COPYSEARCHRESULTBYINDEX_API_LATEST;
    EOS_HSessionDetails details = 0;
    REQUIRE(guest.sessions.search_copy_result(search, &pick, &details) == EOS_EResult::EOS_Success);

    const auto join = [&](const char* name) {
        EOS_Sessions_JoinSessionOptions options = {};
        options.ApiVersion = EOS_SESSIONS_JOINSESSION_API_LATEST;
        options.SessionName = name;
        options.SessionHandle = details;
        options.LocalUserId = guest.id();
        g_joined = false;
        guest.sessions.join_session(&options, 0, on_joined);
        until(g_joined);
        REQUIRE(g_joined);
        return g_join_result;
    };
    const auto allow_join_in_progress = [&]() {
        EOS_Sessions_UpdateSessionModificationOptions open = {};
        open.ApiVersion = EOS_SESSIONS_UPDATESESSIONMODIFICATION_API_LATEST;
        open.SessionName = "match";
        EOS_HSessionModification modification = 0;
        REQUIRE(host.sessions.update_session_modification(&open, &modification) ==
                EOS_EResult::EOS_Success);
        EOS_SessionModification_SetJoinInProgressAllowedOptions allow = {};
        allow.ApiVersion = EOS_SESSIONMODIFICATION_SETJOININPROGRESSALLOWED_API_LATEST;
        allow.bAllowJoinInProgress = EOS_TRUE;
        REQUIRE(host.sessions.modification_set_join_in_progress(modification, &allow) ==
                EOS_EResult::EOS_Success);
        EOS_Sessions_UpdateSessionOptions update = {};
        update.ApiVersion = EOS_SESSIONS_UPDATESESSION_API_LATEST;
        update.SessionModificationHandle = modification;
        host.sessions.update_session(&update, 0, on_host_update);
        host.cb.tick();
        host.sessions.modification_release(modification);
    };
    EOS_Sessions_StartSessionOptions start = {};
    start.ApiVersion = EOS_SESSIONS_STARTSESSION_API_LATEST;
    start.SessionName = "match";
    host.sessions.start_session(&start, 0, [](const EOS_Sessions_StartSessionCallbackInfo*) {});
    host.cb.tick();

    CHECK(join("closed") == EOS_EResult::EOS_Sessions_NotAllowed);
    allow_join_in_progress();
    CHECK(join("open") == EOS_EResult::EOS_Success);

    guest.sessions.details_release(details);
    guest.sessions.search_release(search);
    guest.stop();
    host.stop();
    platform::net_shutdown();
}

TEST_CASE("an attribute that is not advertised stays with the host of the session") {
    struct answer_listener : i_run_network {
        std::size_t rows = 0;
        std::size_t attributes = 0;

        bool on_network_message(const net_envelope& msg) {
            byte_reader reader(msg.payload.data(), msg.payload.size());
            session_search_response answer;
            REQUIRE(deserialize(reader, answer));
            for (const session_infos& row : answer.sessions) {
                rows++;
                attributes += row.attributes.size();
            }
            return true;
        }
    };
    REQUIRE(platform::net_init());
    answer_listener sent;
    mesh_node host;
    mesh_node guest;
    host.start("mesh-hidden", 45820);
    guest.start("mesh-hidden", 45820);
    pump(host.net, guest.net, [&]() {
        return host.connect.known_peer_count() == 1 && guest.connect.known_peer_count() == 1;
    });
    REQUIRE(host.connect.known_peer_count() == 1);
    REQUIRE(guest.connect.known_peer_count() == 1);
    host_session_score(host, "match", 7);
    guest.net.register_listener(message_type::session_search_response, &sent);

    const auto open = [](mesh_node& node) {
        EOS_Sessions_UpdateSessionModificationOptions options = {};
        options.ApiVersion = EOS_SESSIONS_UPDATESESSIONMODIFICATION_API_LATEST;
        options.SessionName = "match";
        EOS_HSessionModification modification = 0;
        REQUIRE(node.sessions.update_session_modification(&options, &modification) ==
                EOS_EResult::EOS_Success);
        return modification;
    };
    EOS_HSessionModification modification = open(host);
    EOS_Sessions_AttributeData data = {};
    data.ApiVersion = EOS_SESSIONS_ATTRIBUTEDATA_API_LATEST;
    data.Key = "hidden";
    data.ValueType = EOS_EAttributeType::EOS_AT_INT64;
    data.Value.AsInt64 = 7;
    EOS_SessionModification_AddAttributeOptions add = {};
    add.ApiVersion = EOS_SESSIONMODIFICATION_ADDATTRIBUTE_API_LATEST;
    add.SessionAttribute = &data;
    add.AdvertisementType = EOS_ESessionAttributeAdvertisementType::EOS_SAAT_DontAdvertise;
    REQUIRE(host.sessions.modification_add_attribute(modification, &add) ==
            EOS_EResult::EOS_Success);
    EOS_Sessions_UpdateSessionOptions update = {};
    update.ApiVersion = EOS_SESSIONS_UPDATESESSION_API_LATEST;
    update.SessionModificationHandle = modification;
    host.sessions.update_session(&update, 0, on_host_update);
    host.cb.tick();
    host.sessions.modification_release(modification);

    const auto tick = [&](const std::function<bool()>& done) {
        pump(host.net, guest.net, [&]() {
            host.cb.tick();
            guest.cb.tick();
            return done();
        });
    };
    const auto search_by = [&](const char* key) {
        EOS_Sessions_CreateSessionSearchOptions options = {};
        options.ApiVersion = EOS_SESSIONS_CREATESESSIONSEARCH_API_LATEST;
        options.MaxSearchResults = 10;
        EOS_HSessionSearch search = 0;
        REQUIRE(guest.sessions.create_session_search(&options, &search) ==
                EOS_EResult::EOS_Success);
        data.Key = key;
        EOS_SessionSearch_SetParameterOptions parameter = {};
        parameter.ApiVersion = EOS_SESSIONSEARCH_SETPARAMETER_API_LATEST;
        parameter.Parameter = &data;
        parameter.ComparisonOp = EOS_EComparisonOp::EOS_CO_EQUAL;
        REQUIRE(guest.sessions.search_set_parameter(search, &parameter) ==
                EOS_EResult::EOS_Success);
        EOS_SessionSearch_FindOptions find = {};
        find.ApiVersion = EOS_SESSIONSEARCH_FIND_API_LATEST;
        find.LocalUserId = guest.id();
        g_found = false;
        guest.sessions.search_find(search, &find, 0, on_found);
        tick([]() { return g_found; });
        REQUIRE(g_found);
        return search;
    };
    EOS_HSessionSearch search = search_by("hidden");
    CHECK(guest.sessions.search_result_count(search) == 0);
    CHECK(sent.rows == 0);
    guest.sessions.search_release(search);

    search = search_by("score");
    REQUIRE(guest.sessions.search_result_count(search) == 1);
    CHECK(sent.rows == 1);
    CHECK(sent.attributes == 1);
    EOS_SessionSearch_CopySearchResultByIndexOptions pick = {};
    pick.ApiVersion = EOS_SESSIONSEARCH_COPYSEARCHRESULTBYINDEX_API_LATEST;
    EOS_HSessionDetails details = 0;
    REQUIRE(guest.sessions.search_copy_result(search, &pick, &details) == EOS_EResult::EOS_Success);
    CHECK(guest.sessions.details_attribute_count(details) == 1);
    EOS_SessionDetails_CopySessionAttributeByKeyOptions by_key = {};
    by_key.ApiVersion = EOS_SESSIONDETAILS_COPYSESSIONATTRIBUTEBYKEY_API_LATEST;
    by_key.AttrKey = "hidden";
    EOS_SessionDetails_Attribute* attribute = 0;
    CHECK(guest.sessions.details_copy_attribute_by_key(details, &by_key, &attribute) ==
          EOS_EResult::EOS_NotFound);
    release_session_details_attribute(attribute);

    // A member learns no more than a searcher.
    EOS_Sessions_JoinSessionOptions join = {};
    join.ApiVersion = EOS_SESSIONS_JOINSESSION_API_LATEST;
    join.SessionName = "match";
    join.SessionHandle = details;
    join.LocalUserId = guest.id();
    g_joined = false;
    guest.sessions.join_session(&join, 0, on_joined);
    tick([]() { return g_joined; });
    REQUIRE(g_joined);
    REQUIRE(g_join_result == EOS_EResult::EOS_Success);
    EOS_Sessions_StartSessionOptions start = {};
    start.ApiVersion = EOS_SESSIONS_STARTSESSION_API_LATEST;
    start.SessionName = "match";
    host.sessions.start_session(&start, 0, [](const EOS_Sessions_StartSessionCallbackInfo*) {});
    EOS_Sessions_CopyActiveSessionHandleOptions copy = {};
    copy.ApiVersion = EOS_SESSIONS_COPYACTIVESESSIONHANDLE_API_LATEST;
    copy.SessionName = "match";
    EOS_HActiveSession active = 0;
    REQUIRE(guest.sessions.copy_active_session_handle(&copy, &active) == EOS_EResult::EOS_Success);
    bool started = false;
    tick([&]() {
        EOS_ActiveSession_Info* info = 0;
        if (guest.sessions.active_copy_info(active, &info) == EOS_EResult::EOS_Success) {
            started = info->State == EOS_EOnlineSessionState::EOS_OSS_InProgress;
            release_active_session_info(info);
        }
        return started;
    });
    REQUIRE(started);
    const auto holds = [&](mesh_node& node, const char* key) {
        const EOS_HSessionModification change = open(node);
        EOS_SessionModification_RemoveAttributeOptions remove = {};
        remove.ApiVersion = EOS_SESSIONMODIFICATION_REMOVEATTRIBUTE_API_LATEST;
        remove.Key = key;
        const EOS_EResult result = node.sessions.modification_remove_attribute(change, &remove);
        node.sessions.modification_release(change);
        return result == EOS_EResult::EOS_Success;
    };
    CHECK(holds(guest, "score"));
    CHECK_FALSE(holds(guest, "hidden"));
    CHECK(holds(host, "hidden"));

    guest.sessions.active_release(active);
    guest.sessions.details_release(details);
    guest.sessions.search_release(search);
    guest.stop();
    host.stop();
    platform::net_shutdown();
}
