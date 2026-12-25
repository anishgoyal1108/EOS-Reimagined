#include "doctest.h"

#include <chrono>
#include <string>
#include <thread>
#include <vector>

#include "eos_lobby.h"
#include "eos_presence.h"
#include "eos_sessions.h"
#include "eos_ui.h"

#include "common/byte_buffer.h"
#include "common/ids.h"
#include "control/control_client.h"
#include "control/control_protocol.h"
#include "core/config.h"
#include "core/join_requests.h"
#include "core/platform.h"
#include "platform/paths.h"
#include "platform/socket.h"

#include "router_instance.h"

using namespace eosr;
using platform::endpoint;
using platform::ip_loopback;

namespace {

const char* const product = "companion-join";
const u16 first_mesh_port = 29300;

void EOS_CALL ignore_login(const EOS_Connect_LoginCallbackInfo*) {}

void EOS_CALL keep_lobby(const EOS_Lobby_CreateLobbyCallbackInfo* info) {
    *static_cast<std::string*>(info->ClientData) = info->LobbyId != 0 ? info->LobbyId : "";
}

void EOS_CALL keep_session(const EOS_Sessions_UpdateSessionCallbackInfo* info) {
    *static_cast<std::string*>(info->ClientData) = info->SessionId != 0 ? info->SessionId : "";
}

struct accepted_join {
    int count = 0;
    EOS_UI_EventId event = 0;
    EOS_ProductUserId local_user = 0;
};

void EOS_CALL on_session_accepted(const EOS_Sessions_JoinSessionAcceptedCallbackInfo* info) {
    accepted_join* seen = static_cast<accepted_join*>(info->ClientData);
    seen->count++;
    seen->event = info->UiEventId;
    seen->local_user = info->LocalUserId;
}

void EOS_CALL on_lobby_accepted(const EOS_Lobby_JoinLobbyAcceptedCallbackInfo* info) {
    accepted_join* seen = static_cast<accepted_join*>(info->ClientData);
    seen->count++;
    seen->event = info->UiEventId;
    seen->local_user = info->LocalUserId;
}

struct accepted_game {
    int count = 0;
    EOS_UI_EventId event = 0;
    EOS_EpicAccountId local_user = 0;
    EOS_EpicAccountId target_user = 0;
    std::string join_info;
    const char* join_info_at = 0;
    sdk_platform* acknowledge_with = 0;
};

void EOS_CALL on_game_accepted(const EOS_Presence_JoinGameAcceptedCallbackInfo* info) {
    accepted_game* seen = static_cast<accepted_game*>(info->ClientData);
    seen->count++;
    seen->event = info->UiEventId;
    seen->local_user = info->LocalUserId;
    seen->target_user = info->TargetUserId;
    if (seen->acknowledge_with != 0) {
        EOS_UI_AcknowledgeEventIdOptions options = {};
        options.ApiVersion = EOS_UI_ACKNOWLEDGEEVENTID_API_LATEST;
        options.UiEventId = info->UiEventId;
        CHECK(seen->acknowledge_with->ui().acknowledge_event_id(&options) ==
              EOS_EResult::EOS_Success);
    }
    seen->join_info_at = info->JoinInfo;
    seen->join_info = info->JoinInfo != 0 ? info->JoinInfo : "(null)";
}

void EOS_CALL keep_presence(const EOS_Presence_SetPresenceCallbackInfo* info) {
    *static_cast<EOS_EResult*>(info->ClientData) = info->ResultCode;
}

void EOS_CALL keep_join(const EOS_Sessions_JoinSessionCallbackInfo* info) {
    *static_cast<EOS_EResult*>(info->ClientData) = info->ResultCode;
}

// A whole platform with its own profile, mesh port and control port.
struct node {
    sdk_platform sdk;
    accepted_join session_seen;
    accepted_join lobby_seen;
    accepted_game game_seen;

    node(const std::string& name, u16 discovery_port, u16 mesh_port, u16 dial_port,
         bool sign_in = true) {
        resolved_config config;
        config.data_dir = std::string(EOSR_TEST_PROFILE_DIR) + "/companion-" + name;
        config.run_dir = config.data_dir;
        platform::make_directories(config.data_dir);
        config.display_name = name;
        config.discovery_ports.first = discovery_port;
        config.discovery_ports.last = static_cast<u16>(discovery_port + 1);
        config.mesh_port = mesh_port;
        if (dial_port != 0) {
            config.peer_seeds.push_back(endpoint(ip_loopback, dial_port));
        }
        sdk.set_run_config(config);
        EOS_Platform_Options options = {};
        options.ApiVersion = EOS_PLATFORM_OPTIONS_API_LATEST;
        options.ProductId = product;
        REQUIRE(sdk.create(&options));
        if (!sign_in) {
            return;
        }

        EOS_Connect_Credentials credentials = {};
        credentials.ApiVersion = EOS_CONNECT_CREDENTIALS_API_LATEST;
        credentials.Token = "device";
        credentials.Type = EOS_EExternalCredentialType::EOS_ECT_DEVICEID_ACCESS_TOKEN;
        EOS_Connect_LoginOptions login = {};
        login.ApiVersion = EOS_CONNECT_LOGIN_API_LATEST;
        login.Credentials = &credentials;
        sdk.connect().login(&login, 0, ignore_login);
    }

    std::string id() { return sdk.settings().product_user_id(); }
    EOS_ProductUserId me() { return id_registry::instance().get_product_user_id(id()); }

    void listen_for_sessions() {
        EOS_Sessions_AddNotifyJoinSessionAcceptedOptions options = {};
        options.ApiVersion = EOS_SESSIONS_ADDNOTIFYJOINSESSIONACCEPTED_API_LATEST;
        REQUIRE(sdk.sessions().add_notify_join_session_accepted(
                    &options, &session_seen, on_session_accepted) != EOS_INVALID_NOTIFICATIONID);
    }

    void listen_for_lobbies() {
        EOS_Lobby_AddNotifyJoinLobbyAcceptedOptions options = {};
        options.ApiVersion = EOS_LOBBY_ADDNOTIFYJOINLOBBYACCEPTED_API_LATEST;
        REQUIRE(sdk.lobby().add_notify_join_lobby_accepted(
                    &options, &lobby_seen, on_lobby_accepted) != EOS_INVALID_NOTIFICATIONID);
    }

    EOS_EpicAccountId epic() {
        return id_registry::instance().get_epic_account_id(sdk.settings().epic_account_id());
    }

    void listen_for_games() {
        REQUIRE(sdk.presence().add_notify_join_game_accepted(&game_seen, on_game_accepted) !=
                EOS_INVALID_NOTIFICATIONID);
    }

    void set_presence(const char* join_info, EOS_Presence_EStatus status) {
        EOS_Presence_CreatePresenceModificationOptions create = {};
        create.ApiVersion = EOS_PRESENCE_CREATEPRESENCEMODIFICATION_API_LATEST;
        create.LocalUserId = epic();
        EOS_HPresenceModification change = 0;
        REQUIRE(sdk.presence().create_presence_modification(&create, &change) ==
                EOS_EResult::EOS_Success);
        EOS_PresenceModification_SetJoinInfoOptions join = {};
        join.ApiVersion = EOS_PRESENCEMODIFICATION_SETJOININFO_API_LATEST;
        join.JoinInfo = join_info;
        REQUIRE(sdk.presence().modification_set_join_info(change, &join) ==
                EOS_EResult::EOS_Success);
        EOS_PresenceModification_SetStatusOptions online = {};
        online.ApiVersion = EOS_PRESENCEMODIFICATION_SETSTATUS_API_LATEST;
        online.Status = status;
        REQUIRE(sdk.presence().modification_set_status(change, &online) ==
                EOS_EResult::EOS_Success);
        EOS_EResult result = EOS_EResult::EOS_UnexpectedError;
        EOS_Presence_SetPresenceOptions set = {};
        set.ApiVersion = EOS_PRESENCE_SETPRESENCE_API_LATEST;
        set.LocalUserId = epic();
        set.PresenceModificationHandle = change;
        sdk.presence().set_presence(&set, &result, keep_presence);
        sdk.tick();
        sdk.presence().modification_release(change);
        REQUIRE(result == EOS_EResult::EOS_Success);
    }

    // What this node holds of `target`: its status and join string.
    std::string known_presence(node& target) {
        EOS_Presence_CopyPresenceOptions copy = {};
        copy.ApiVersion = EOS_PRESENCE_COPYPRESENCE_API_LATEST;
        copy.LocalUserId = epic();
        copy.TargetUserId = target.epic();
        EOS_Presence_Info* info = 0;
        if (sdk.presence().copy_presence(&copy, &info) != EOS_EResult::EOS_Success) {
            return std::string();
        }
        const int status = static_cast<int>(info->Status);
        release_presence_info(info);
        EOS_Presence_GetJoinInfoOptions get = {};
        get.ApiVersion = EOS_PRESENCE_GETJOININFO_API_LATEST;
        get.LocalUserId = epic();
        get.TargetUserId = target.epic();
        char text[EOS_PRESENCEMODIFICATION_JOININFO_MAX_LENGTH + 1] = {};
        i32 length = sizeof(text);
        sdk.presence().get_join_info(&get, text, &length);
        return std::to_string(status) + text;
    }

    std::string host_lobby(u32 seats, EOS_ELobbyPermissionLevel level) {
        std::string id;
        EOS_Lobby_CreateLobbyOptions options = {};
        options.ApiVersion = EOS_LOBBY_CREATELOBBY_API_LATEST;
        options.LocalUserId = me();
        options.MaxLobbyMembers = seats;
        options.PermissionLevel = level;
        options.BucketId = "lobby-bucket";
        sdk.lobby().create_lobby(&options, &id, keep_lobby);
        sdk.tick();
        REQUIRE_FALSE(id.empty());
        return id;
    }

    std::string update_session(EOS_HSessionModification change,
                               EOS_EOnlineSessionPermissionLevel level) {
        EOS_SessionModification_SetPermissionLevelOptions permission = {};
        permission.ApiVersion = EOS_SESSIONMODIFICATION_SETPERMISSIONLEVEL_API_LATEST;
        permission.PermissionLevel = level;
        REQUIRE(sdk.sessions().modification_set_permission_level(change, &permission) ==
                EOS_EResult::EOS_Success);
        std::string id;
        EOS_Sessions_UpdateSessionOptions update = {};
        update.ApiVersion = EOS_SESSIONS_UPDATESESSION_API_LATEST;
        update.SessionModificationHandle = change;
        sdk.sessions().update_session(&update, &id, keep_session);
        sdk.tick();
        sdk.sessions().modification_release(change);
        REQUIRE_FALSE(id.empty());
        return id;
    }

    std::string host_session(const char* name, u32 seats, EOS_EOnlineSessionPermissionLevel level,
                             const char* bucket = "session-bucket") {
        EOS_Sessions_CreateSessionModificationOptions create = {};
        create.ApiVersion = EOS_SESSIONS_CREATESESSIONMODIFICATION_API_LATEST;
        create.SessionName = name;
        create.BucketId = bucket;
        create.MaxPlayers = seats;
        create.LocalUserId = me();
        EOS_HSessionModification change = 0;
        REQUIRE(sdk.sessions().create_session_modification(&create, &change) ==
                EOS_EResult::EOS_Success);
        return update_session(change, level);
    }

    void change_session(const char* name, EOS_EOnlineSessionPermissionLevel level) {
        EOS_Sessions_UpdateSessionModificationOptions open = {};
        open.ApiVersion = EOS_SESSIONS_UPDATESESSIONMODIFICATION_API_LATEST;
        open.SessionName = name;
        EOS_HSessionModification change = 0;
        REQUIRE(sdk.sessions().update_session_modification(&open, &change) ==
                EOS_EResult::EOS_Success);
        update_session(change, level);
    }

    EOS_EResult copy_session(EOS_UI_EventId event, EOS_HSessionDetails* out) {
        EOS_Sessions_CopySessionHandleByUiEventIdOptions options = {};
        options.ApiVersion = EOS_SESSIONS_COPYSESSIONHANDLEBYUIEVENTID_API_LATEST;
        options.UiEventId = event;
        return sdk.sessions().copy_session_details_by_ui_event(&options, out);
    }

    EOS_EResult copy_lobby(EOS_UI_EventId event, EOS_HLobbyDetails* out) {
        EOS_Lobby_CopyLobbyDetailsHandleByUiEventIdOptions options = {};
        options.ApiVersion = EOS_LOBBY_COPYLOBBYDETAILSHANDLEBYUIEVENTID_API_LATEST;
        options.UiEventId = event;
        return sdk.lobby().copy_lobby_details_by_ui_event(&options, out);
    }

    EOS_EResult acknowledge(EOS_UI_EventId event) {
        EOS_UI_AcknowledgeEventIdOptions options = {};
        options.ApiVersion = EOS_UI_ACKNOWLEDGEEVENTID_API_LATEST;
        options.UiEventId = event;
        return sdk.ui().acknowledge_event_id(&options);
    }

    EOS_EOnlineSessionPermissionLevel level_of(EOS_HSessionDetails details) {
        EOS_SessionDetails_Info* info = 0;
        REQUIRE(sdk.sessions().details_copy_info(details, &info) == EOS_EResult::EOS_Success);
        const EOS_EOnlineSessionPermissionLevel level = info->Settings->PermissionLevel;
        release_session_details_info(info);
        return level;
    }
};

template <class predicate>
bool run(node& a, node& b, predicate done, int max_ms = 3000) {
    const std::chrono::steady_clock::time_point deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(max_ms);
    while (!done() && std::chrono::steady_clock::now() < deadline) {
        a.sdk.tick();
        b.sdk.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return done();
}

struct reply {
    bool arrived = false;
    u16 command = 0;
    std::vector<u8> body;
    bool done = false; // of a flag and message body
    std::string message;
};

struct companion {
    platform::socket sock;
    std::vector<u8> inbuf;
    u64 nonce = 0;
    std::vector<u8> routes;

    // Connects to the control port of `self` among those the test's platforms took.
    companion(node& self, node& other) {
        for (u32 port = 55830; port <= 55839 && nonce == 0; port++) {
            sock = platform::socket();
            inbuf.clear();
            if (!sock.open_tcp() || !sock.connect(endpoint(ip_loopback, static_cast<u16>(port))) ||
                !sock.set_nonblocking(true)) {
                continue;
            }
            send(control::cmd_hello, std::vector<u8>());
            const reply hello = wait(self, other, 1000);
            byte_reader reader(hello.body.data(), hello.body.size());
            std::string text;
            std::string id;
            u64 run = 0;
            u64 count = 0;
            if (!reader.get_string(text) || !reader.get_string(id) || id != self.id()) {
                continue;
            }
            REQUIRE((reader.get_string(text) && reader.get_string(text) && reader.get_u64(run) &&
                     reader.get_var(count)));
            nonce = run;
            for (u64 i = 0; i < count; i++) {
                u8 route = 0;
                REQUIRE(reader.get_u8(route));
                routes.push_back(route);
            }
        }
        REQUIRE(nonce != 0);
    }

    void send(u16 command, const std::vector<u8>& body) {
        std::vector<u8> framed;
        control::encode_frame(framed, command, nonce, body);
        REQUIRE(sock.send(framed.data(), framed.size()) == static_cast<int>(framed.size()));
    }

    void send_text(u16 command, const std::string& text) {
        byte_writer writer;
        writer.put_string(text);
        send(command, writer.data());
    }

    reply wait(node& a, node& b, int max_ms = 3000) {
        reply out;
        run(a, b, [&]() {
            u8 chunk[4096];
            const int count = sock.recv(chunk, sizeof(chunk));
            if (count > 0) {
                inbuf.insert(inbuf.end(), chunk, chunk + count);
            }
            control::frame frame;
            if (control::decode_frame(inbuf, frame) != control::parse_ok) {
                return false;
            }
            out.arrived = true;
            out.command = frame.command;
            out.body = frame.body;
            return true;
        }, max_ms);
        byte_reader reader(out.body.data(), out.body.size());
        u8 flag = 0;
        if (reader.get_u8(flag) && reader.get_string(out.message)) {
            out.done = flag != 0;
        }
        return out;
    }

    std::string candidate(node& self, node& other) {
        send(control::cmd_list, std::vector<u8>());
        const reply list = wait(self, other);
        byte_reader reader(list.body.data(), list.body.size());
        u64 count = 0;
        std::string id;
        REQUIRE((reader.get_var(count) && count == 1 && reader.get_string(id)));
        return id;
    }

    reply join(node& self, node& other, const std::string& id, int max_ms = 3000) {
        send_text(control::cmd_join, id);
        return wait(self, other, max_ms);
    }
};

struct pair {
    node host;
    node guest;

    pair()
        : host("host", 45900, first_mesh_port, 0), guest("guest", 45910, 0, first_mesh_port) {
        REQUIRE(run(host, guest, [&]() {
            return host.sdk.connect().is_known_peer(guest.id()) &&
                   guest.sdk.connect().is_known_peer(host.id());
        }));
    }
};

const EOS_Presence_EStatus online = EOS_Presence_EStatus::EOS_PS_Online;
const EOS_Presence_EStatus offline = EOS_Presence_EStatus::EOS_PS_Offline;

void advertise(pair& p, const char* join_info, EOS_Presence_EStatus status = online) {
    p.host.set_presence(join_info, status);
    const std::string wanted =
        std::to_string(static_cast<int>(status)) + (join_info != 0 ? join_info : "");
    REQUIRE(run(p.guest, p.host, [&]() { return p.guest.known_presence(p.host) == wanted; }));
}

const EOS_EOnlineSessionPermissionLevel session_public =
    EOS_EOnlineSessionPermissionLevel::EOS_OSPF_PublicAdvertised;
const EOS_EOnlineSessionPermissionLevel session_presence =
    EOS_EOnlineSessionPermissionLevel::EOS_OSPF_JoinViaPresence;
const EOS_EOnlineSessionPermissionLevel session_invite =
    EOS_EOnlineSessionPermissionLevel::EOS_OSPF_InviteOnly;
const EOS_ELobbyPermissionLevel lobby_public = EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED;

} // namespace

struct listed_room {
    std::string room_id;
    u8 route = 0;
    std::string candidate_id;
    std::string host_name;
    std::string bucket;
    u32 players = 0;
    u32 max_players = 0;
    u8 permission = 0;
};

struct room_list {
    bool valid = false;
    u64 silent = 0;
    u64 total = 0;
    std::vector<listed_room> rows;
};

room_list read_rooms(const reply& answer) {
    room_list out;
    byte_reader reader(answer.body.data(), answer.body.size());
    u64 count = 0;
    out.valid = answer.command == control::cmd_rooms && reader.get_var(out.silent) &&
                reader.get_var(out.total) && reader.get_var(count);
    for (u64 i = 0; out.valid && i < count; i++) {
        listed_room row;
        out.valid = reader.get_string(row.room_id) && reader.get_u8(row.route) &&
                    reader.get_string(row.candidate_id) && reader.get_string(row.host_name) &&
                    reader.get_string(row.bucket) && reader.get_u32(row.players) &&
                    reader.get_u32(row.max_players) && reader.get_u8(row.permission);
        out.rows.push_back(row);
    }
    out.valid = out.valid && reader.at_end();
    return out;
}

TEST_CASE("a companion join of a session raises one event the game can copy and consume") {
    pair p;
    p.guest.listen_for_sessions();
    p.host.host_session("match", 4, session_presence);
    companion c(p.guest, p.host);
    CHECK(c.routes == std::vector<u8>({control::route_lobby, control::route_session,
                                       control::route_presence}));

    const reply answer = c.join(p.guest, p.host, c.candidate(p.guest, p.host));
    CHECK(answer.command == control::cmd_join);
    CHECK(answer.done);
    CHECK(answer.message == "accepted");
    REQUIRE(p.guest.session_seen.count == 1);
    CHECK((p.guest.session_seen.local_user == p.guest.me()));
    const EOS_UI_EventId event = p.guest.session_seen.event;
    CHECK(event != 0);

    p.host.change_session("match", session_public);
    run(p.guest, p.host, []() { return false; }, 50);
    EOS_HSessionDetails first = 0;
    EOS_HSessionDetails second = 0;
    REQUIRE(p.guest.copy_session(event, &first) == EOS_EResult::EOS_Success);
    REQUIRE(p.guest.copy_session(event, &second) == EOS_EResult::EOS_Success);
    CHECK((first != second));
    CHECK(p.guest.level_of(first) == session_presence);
    CHECK(p.guest.level_of(second) == session_presence);
    EOS_HLobbyDetails lobby = 0;
    CHECK(p.guest.copy_lobby(event, &lobby) == EOS_EResult::EOS_NotFound);

    EOS_EResult joined = EOS_EResult::EOS_UnexpectedError;
    EOS_Sessions_JoinSessionOptions join = {};
    join.ApiVersion = EOS_SESSIONS_JOINSESSION_API_LATEST;
    join.SessionName = "joined";
    join.SessionHandle = first;
    join.LocalUserId = p.guest.me();
    p.guest.sdk.sessions().join_session(&join, &joined, keep_join);
    run(p.guest, p.host, [&]() { return joined != EOS_EResult::EOS_UnexpectedError; });
    CHECK(joined == EOS_EResult::EOS_Success);
    p.guest.sdk.sessions().details_release(first);
    p.guest.sdk.sessions().details_release(second);

    CHECK(p.guest.acknowledge(event) == EOS_EResult::EOS_Success);
    CHECK(p.guest.acknowledge(event) == EOS_EResult::EOS_NotFound);
    CHECK(p.guest.copy_session(event, &first) == EOS_EResult::EOS_NotFound);
}

TEST_CASE("an invite-only session is closed to a companion join and to a peer that knows its id") {
    pair p;
    p.guest.listen_for_sessions();
    p.host.host_session("match", 4, session_invite);
    companion c(p.guest, p.host);
    const std::string candidate = c.candidate(p.guest, p.host);
    const reply refused = c.join(p.guest, p.host, candidate);
    CHECK(refused.arrived);
    CHECK_FALSE(refused.done);
    CHECK(refused.message == "no room open to you at that peer");
    CHECK(p.guest.session_seen.count == 0);

    p.host.change_session("match", session_public);
    REQUIRE(c.join(p.guest, p.host, candidate).done);
    EOS_HSessionDetails details = 0;
    REQUIRE(p.guest.copy_session(p.guest.session_seen.event, &details) ==
            EOS_EResult::EOS_Success);
    p.host.change_session("match", session_invite);
    EOS_EResult joined = EOS_EResult::EOS_UnexpectedError;
    EOS_Sessions_JoinSessionOptions join = {};
    join.ApiVersion = EOS_SESSIONS_JOINSESSION_API_LATEST;
    join.SessionName = "joined";
    join.SessionHandle = details;
    join.LocalUserId = p.guest.me();
    p.guest.sdk.sessions().join_session(&join, &joined, keep_join);
    run(p.guest, p.host, [&]() { return joined != EOS_EResult::EOS_UnexpectedError; });
    CHECK(joined == EOS_EResult::EOS_Sessions_NotAllowed);
    p.guest.sdk.sessions().details_release(details);
}

TEST_CASE("the companion is told that a room is full or that the game does not listen") {
    pair p;
    companion c(p.guest, p.host);
    const std::string candidate = c.candidate(p.guest, p.host);
    CHECK(c.join(p.guest, p.host, candidate).message == "no room open to you at that peer");

    p.host.host_session("match", 1, session_public);
    p.guest.listen_for_lobbies();
    const reply full = c.join(p.guest, p.host, candidate);
    CHECK_FALSE(full.done);
    CHECK(full.message == "the room is full");

    p.host.host_session("second", 4, session_public);
    const reply unheard = c.join(p.guest, p.host, candidate);
    CHECK_FALSE(unheard.done);
    CHECK(unheard.message == "the game does not listen for joins");

    p.guest.listen_for_sessions();
    CHECK(c.join(p.guest, p.host, candidate).done);
    CHECK(p.guest.session_seen.count == 1);
}

TEST_CASE("a companion join takes the lobby of a peer that has a lobby and a session") {
    pair p;
    p.guest.listen_for_sessions();
    p.host.host_session("match", 4, session_public);
    p.host.host_lobby(4, lobby_public);
    companion c(p.guest, p.host);
    const std::string candidate = c.candidate(p.guest, p.host);
    CHECK(c.join(p.guest, p.host, candidate).done);
    CHECK(p.guest.session_seen.count == 1); // a game that only listens for sessions gets that one

    p.guest.listen_for_lobbies();
    CHECK(c.join(p.guest, p.host, candidate).done);
    CHECK(p.guest.lobby_seen.count == 1);
    CHECK(p.guest.session_seen.count == 1);
    EOS_HSessionDetails details = 0;
    CHECK(p.guest.copy_session(p.guest.lobby_seen.event, &details) == EOS_EResult::EOS_NotFound);
}

TEST_CASE("the companion is told when the peer does not answer a join") {
    node guest("guest", 45910, first_mesh_port, 0);
    // A peer that says who it is and then answers nothing.
    test::instance silent(0x31, 45920, 0, product);
    silent.dial(first_mesh_port);
    REQUIRE(silent.start());
    guest.listen_for_lobbies();
    const auto spin = [&](int max_ms, bool (*stop)(node&)) {
        const std::chrono::steady_clock::time_point end =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(max_ms);
        while (!stop(guest) && std::chrono::steady_clock::now() < end) {
            guest.sdk.tick();
            silent.router.cb_run_frame();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    };
    spin(3000, [](node& n) { return n.sdk.network().peer_count() == 1; });
    REQUIRE(guest.sdk.network().peer_count() == 1);
    connect_infos named;
    named.product_user_id = silent.router.product_user_id();
    named.display_name = "Silent";
    byte_writer writer;
    serialize(writer, named);
    net_envelope message;
    message.type_tag = static_cast<u16>(message_type::connect_response);
    message.dest_id = guest.id();
    message.payload = writer.data();
    REQUIRE(silent.router.send(message));
    spin(3000, [](node& n) { return n.sdk.connect().known_peer_count() == 1; });

    companion c(guest, guest);
    companion lister(guest, guest);
    const std::string candidate = c.candidate(guest, guest);
    lister.send(control::cmd_rooms, std::vector<u8>());
    const reply late = c.join(guest, guest, candidate, 7000);
    CHECK(late.arrived);
    CHECK_FALSE(late.done);
    CHECK(late.message == "the peer did not answer");
    const room_list rooms = read_rooms(lister.wait(guest, guest));
    CHECK(rooms.valid);
    CHECK(rooms.silent == 1);
    CHECK(rooms.rows.empty());

    c.send_text(control::cmd_join, candidate);
    lister.send(control::cmd_rooms, std::vector<u8>());
    run(guest, guest, []() { return false; }, 50);
    silent.router.stop();
    CHECK(c.wait(guest, guest, 2000).message == "the peer did not answer");
    CHECK(read_rooms(lister.wait(guest, guest, 2000)).valid);
    CHECK(guest.lobby_seen.count == 0);
}

TEST_CASE("a companion that hangs up takes its unanswered join with it") {
    pair p;
    p.guest.listen_for_lobbies();
    p.host.host_lobby(4, lobby_public);
    // The host does not tick meanwhile, so nothing can answer the request.
    const auto waiting = [&]() { return p.guest.sdk.lobby().requests().find(1) != 0; };
    {
        companion c(p.guest, p.host);
        const std::string candidate = c.candidate(p.guest, p.host);
        c.send_text(control::cmd_join, candidate);
        REQUIRE(run(p.guest, p.guest, waiting, 2000));
    }
    REQUIRE(run(p.guest, p.guest, [&]() { return !waiting(); }, 2000));
    run(p.guest, p.host, []() { return false; }, 200);
    CHECK(p.guest.lobby_seen.count == 0);
}

TEST_CASE("a room list waits for every peer it asked and requests are bounded") {
    ui_event_store events;
    join_requests requests(events);
    const auto summarize = [](const session_infos& infos, room_summary& room) {
        room.room_id = infos.session_id;
        return true;
    };
    std::vector<session_infos> rows(1);
    rows[0].session_id = "first";
    const u64 list = requests.begin_list("1", {"a", "b"});
    requests.answer("1", "other", rows, summarize);
    requests.answer("2", "a", rows, summarize);
    CHECK(requests.find(list)->rooms.empty());
    requests.answer("1", "a", rows, summarize);
    requests.answer("1", "a", rows, summarize);
    CHECK(requests.find(list)->outcome == join_outcome::waiting);
    requests.answer("1", "b", rows, summarize);
    CHECK(requests.find(list)->outcome == join_outcome::accepted);
    CHECK(requests.find(list)->rooms.size() == 2);
    CHECK(events.live_count() == 0);

    const u64 join = requests.begin_join("2", "a", "me", "");
    rows[0].max_players = 1;
    requests.answer("2", "a", rows, [](const session_infos& infos, room_summary& room) {
        room.max_players = infos.max_players;
        return true;
    });
    CHECK(events.live_count() == 1);
    requests.run_frame([](EOS_ProductUserId, EOS_UI_EventId) { return false; });
    CHECK(requests.find(join)->outcome == join_outcome::no_listener);
    CHECK(events.live_count() == 0);

    for (std::size_t i = 2; i < join_requests::max_requests; i++) {
        CHECK(requests.begin_list("3", {"a"}) != 0);
    }
    CHECK(requests.begin_list("3", {"a"}) == 0);
}

TEST_CASE("unacknowledged events are bounded and an id names nothing after its platform") {
    EOS_UI_EventId last = 0;
    {
        ui_event_store store;
        std::vector<EOS_UI_EventId> ids;
        for (std::size_t i = 0; i < ui_event_store::max_live_events + 1; i++) {
            ids.push_back(store.mint(0, session_infos()));
        }
        CHECK(store.live_count() == ui_event_store::max_live_events);
        CHECK((store.find(ids[0], ui_event_store::route_session) == 0));
        CHECK((store.find(ids[1], ui_event_store::route_session) != 0));
        CHECK((store.find(ids[1], ui_event_store::route_lobby) == 0));
        last = ids.back();
    }
    ui_event_store next;
    CHECK(next.mint(0, lobby_infos()) > last);
    CHECK((next.find(last, ui_event_store::route_session) == 0));
}

TEST_CASE("the room list shows the open lobbies and sessions of a peer and joins the one chosen") {
    pair p;
    p.guest.listen_for_lobbies();
    p.guest.listen_for_sessions();
    p.host.host_lobby(3, EOS_ELobbyPermissionLevel::EOS_LPL_JOINVIAPRESENCE);
    p.host.host_session("first", 4, session_public);
    p.host.host_session("second", 6, session_presence);
    p.host.host_session("hidden", 8, session_invite);
    companion c(p.guest, p.host);
    const std::string candidate = c.candidate(p.guest, p.host);

    c.send(control::cmd_rooms, std::vector<u8>());
    const room_list list = read_rooms(c.wait(p.guest, p.host));
    REQUIRE(list.valid);
    CHECK(list.silent == 0);
    CHECK(list.total == 3);
    REQUIRE(list.rows.size() == 3);
    CHECK(list.rows[0].route == control::route_lobby);
    CHECK(list.rows[0].bucket == "lobby-bucket");
    CHECK(list.rows[0].players == 1);
    CHECK(list.rows[0].max_players == 3);
    CHECK(list.rows[0].permission == 1);
    std::string second;
    for (std::size_t i = 0; i < list.rows.size(); i++) {
        CHECK(list.rows[i].candidate_id == candidate);
        CHECK(list.rows[i].host_name == "host");
        if (i > 0) {
            CHECK(list.rows[i].route == control::route_session);
            CHECK(list.rows[i].bucket == "session-bucket");
            CHECK(list.rows[i].max_players != 8);
        }
        if (list.rows[i].max_players == 6) {
            second = list.rows[i].room_id;
        }
    }

    REQUIRE(c.join(p.guest, p.host, second).done);
    CHECK(p.guest.lobby_seen.count == 0);
    REQUIRE(p.guest.session_seen.count == 1);
    EOS_HSessionDetails details = 0;
    REQUIRE(p.guest.copy_session(p.guest.session_seen.event, &details) == EOS_EResult::EOS_Success);
    CHECK(p.guest.level_of(details) == session_presence);
    p.guest.sdk.sessions().details_release(details);
    CHECK(c.join(p.guest, p.host, list.rows[0].room_id).done);
    CHECK(p.guest.lobby_seen.count == 1);
    CHECK(p.guest.session_seen.count == 1);

    c.send(control::cmd_rooms, std::vector<u8>());
    const room_list again = read_rooms(c.wait(p.guest, p.host));
    REQUIRE(again.rows.size() == 3);
    CHECK(again.rows[0].room_id == list.rows[0].room_id);

    p.host.change_session("second", session_invite);
    const reply closed = c.join(p.guest, p.host, second);
    CHECK(closed.message == "no room open to you at that peer");
    CHECK(p.guest.lobby_seen.count == 1);
}

TEST_CASE("a room list is cut to its rows and texts and says how many rooms there were") {
    pair p;
    companion c(p.guest, p.host);
    c.send(control::cmd_rooms, std::vector<u8>());
    const room_list none = read_rooms(c.wait(p.guest, p.host));
    CHECK(none.valid);
    CHECK(none.rows.empty());

    // 63 plain bytes, then a character of two bytes across the 64th.
    const std::string bucket = std::string(63, 'b') + "\xc3\xa9" + std::string(400, 'c');
    for (int i = 0; i < 300; i++) {
        p.host.host_session(("s" + std::to_string(i)).c_str(), 4, session_public, bucket.c_str());
    }
    for (int i = 0; i < 100; i++) {
        p.host.host_lobby(4, lobby_public);
    }
    c.send(control::cmd_rooms, std::vector<u8>());
    const room_list list = read_rooms(c.wait(p.guest, p.host));
    REQUIRE(list.valid);
    CHECK(list.total == 300); // 200 of the sessions, the most one peer may list on one route
    REQUIRE(list.rows.size() == 256);
    CHECK(list.rows.back().bucket == std::string(63, 'b'));
}

TEST_CASE("a malformed room list or join body is refused") {
    pair p;
    p.guest.listen_for_lobbies();
    p.host.host_lobby(4, lobby_public);
    companion refused_rooms(p.guest, p.host);
    refused_rooms.send(control::cmd_rooms, std::vector<u8>(1, 7));
    const reply error = refused_rooms.wait(p.guest, p.host);
    CHECK(error.arrived);
    CHECK(error.command == control::cmd_error);
    CHECK(run(p.guest, p.host, [&]() {
        u8 byte = 0;
        return refused_rooms.sock.recv(&byte, 1) == 0;
    }, 1000));
    companion c(p.guest, p.host);
    byte_writer writer;
    writer.put_string(c.candidate(p.guest, p.host));
    writer.put_u8(7);
    c.send(control::cmd_join, writer.data());
    const reply refused = c.wait(p.guest, p.host);
    CHECK_FALSE(refused.done);
    CHECK(refused.message == "malformed join");
    CHECK(c.join(p.guest, p.host, "r-unknown").message == "unknown or stale candidate");
    CHECK(p.guest.lobby_seen.count == 0);
}

TEST_CASE("the companion adds and removes a peer by address, candidate and id") {
    pair p;
    companion c(p.guest, p.host);
    const std::string address = "127.0.0.1:" + std::to_string(first_mesh_port);
    const std::string candidate = c.candidate(p.guest, p.host);
    const auto ask = [&](u16 command, const std::string& text) {
        c.send_text(command, text);
        const reply answer = c.wait(p.guest, p.host);
        CHECK(answer.command == command);
        return answer;
    };
    const auto connected = [&]() { return p.guest.sdk.network().peer_count() == 1; };
    const auto gone = [&]() { return p.guest.sdk.network().peer_count() == 0; };

    CHECK(ask(control::cmd_add_peer, address).message == "that address is listed already");
    CHECK_FALSE(ask(control::cmd_add_peer, "127.0.0.1").done);
    CHECK_FALSE(ask(control::cmd_add_peer, "127.0.0.1:0").done);
    CHECK_FALSE(ask(control::cmd_remove_peer, "127.0.0.1:9").done);
    c.send(control::cmd_add_peer, std::vector<u8>());
    CHECK(c.wait(p.guest, p.host).message == "malformed address");
    CHECK(connected());

    CHECK(ask(control::cmd_remove_peer, candidate).done);
    REQUIRE(run(p.guest, p.host, gone, 500));
    CHECK(c.join(p.guest, p.host, candidate).message == "unknown or stale candidate");
    CHECK(ask(control::cmd_add_peer, address).message == "added for this run");
    REQUIRE(run(p.guest, p.host, connected));

    CHECK(ask(control::cmd_remove_peer, address).done);
    REQUIRE(run(p.guest, p.host, gone, 500));
    CHECK(ask(control::cmd_add_peer, p.host.id()).done);
    CHECK_FALSE(ask(control::cmd_add_peer, p.host.id()).done);
    CHECK(ask(control::cmd_add_peer, address).done);
    REQUIRE(run(p.guest, p.host, connected));
    CHECK(ask(control::cmd_remove_peer, p.host.id()).done);
    REQUIRE(run(p.guest, p.host, gone, 500));
}

TEST_CASE("the companion is told the mesh port and every address that the game dials") {
    pair p;
    companion c(p.guest, p.host);
    const std::string candidate = c.candidate(p.guest, p.host);
    struct dialed_row {
        std::string address;
        std::string candidate_id;
        u8 flags = 0;
    };
    const auto ask = [&]() {
        c.send(control::cmd_network, std::vector<u8>());
        const reply answer = c.wait(p.guest, p.host);
        CHECK(answer.command == control::cmd_network);
        byte_reader reader(answer.body.data(), answer.body.size());
        u16 port = 0;
        u64 count = 0;
        REQUIRE((reader.get_u16(port) && reader.get_var(count)));
        CHECK(port == p.guest.sdk.network().mesh_port());
        std::vector<dialed_row> rows(static_cast<std::size_t>(count));
        for (std::size_t i = 0; i < rows.size(); i++) {
            REQUIRE((reader.get_string(rows[i].address) && reader.get_string(rows[i].candidate_id) &&
                     reader.get_u8(rows[i].flags)));
        }
        CHECK(reader.at_end());
        return rows;
    };

    const std::string configured = "127.0.0.1:" + std::to_string(first_mesh_port);
    std::vector<dialed_row> rows = ask();
    REQUIRE(rows.size() == 1);
    CHECK(rows[0].address == configured);
    CHECK(rows[0].candidate_id == candidate);
    CHECK(rows[0].flags == 0);

    const std::string own = "127.0.0.1:" + std::to_string(p.guest.sdk.network().mesh_port());
    c.send_text(control::cmd_add_peer, own);
    REQUIRE(c.wait(p.guest, p.host).done);
    rows = ask();
    REQUIRE(rows.size() == 2);
    CHECK(rows[1].address == own);
    CHECK(rows[1].candidate_id.empty());
    CHECK((rows[1].flags & control::dialed_added) != 0);
    CHECK(run(p.guest, p.host, [&]() {
        return p.guest.sdk.network().dialed_addresses()[1].own;
    }));
    CHECK(ask()[1].flags == (control::dialed_added | control::dialed_own));

    CHECK(p.guest.sdk.network().dialed_addresses()[0].peer_id == p.host.id());
    p.guest.sdk.network().disconnect_peer_for_backpressure(p.host.id());
    // Only the guest ticks, so the host cannot connect again.
    CHECK(run(p.guest, p.guest, [&]() {
        return p.guest.sdk.network().dialed_addresses()[0].peer_id.empty();
    }));

    c.send_text(control::cmd_remove_peer, configured);
    REQUIRE(c.wait(p.guest, p.host).done);
    CHECK(ask().size() == 1);
}

TEST_CASE("a companion join of a join string raises one event with the string and both accounts") {
    pair p;
    p.guest.listen_for_games();
    companion c(p.guest, p.host);
    const std::string candidate = c.candidate(p.guest, p.host);
    const std::string longest(EOS_PRESENCEMODIFICATION_JOININFO_MAX_LENGTH, 'j');
    advertise(p, longest.c_str());
    const reply answer = c.join(p.guest, p.host, candidate);
    CHECK(answer.done);
    CHECK(answer.message == "accepted");
    run(p.guest, p.host, []() { return false; }, 50);
    REQUIRE(p.guest.game_seen.count == 1);
    CHECK(p.guest.game_seen.join_info == longest);
    CHECK((p.guest.game_seen.local_user == p.guest.epic()));
    CHECK((p.guest.game_seen.target_user == p.host.epic()));

    const EOS_UI_EventId event = p.guest.game_seen.event;
    CHECK(event != 0);
    EOS_HSessionDetails session = 0;
    EOS_HLobbyDetails lobby = 0;
    CHECK(p.guest.copy_session(event, &session) == EOS_EResult::EOS_NotFound);
    CHECK(p.guest.copy_lobby(event, &lobby) == EOS_EResult::EOS_NotFound);
    CHECK(p.guest.acknowledge(event) == EOS_EResult::EOS_Success);
    CHECK(p.guest.acknowledge(event) == EOS_EResult::EOS_NotFound);
}

TEST_CASE("a peer without a join string or with an offline status raises nothing") {
    pair p;
    p.guest.listen_for_games();
    companion c(p.guest, p.host);
    const std::string candidate = c.candidate(p.guest, p.host);
    const auto refused = [&]() {
        const reply answer = c.join(p.guest, p.host, candidate);
        CHECK_FALSE(answer.done);
        CHECK(answer.message == "no room open to you at that peer");
    };
    refused();
    advertise(p, "match", offline);
    refused();
    CHECK(p.guest.game_seen.count == 0);
    advertise(p, "match");
    CHECK(c.join(p.guest, p.host, candidate).done);
    advertise(p, 0);
    refused();
    CHECK(p.guest.game_seen.count == 1);
}

TEST_CASE("a companion join asks the lobby, then the session, then the join string") {
    pair p;
    companion c(p.guest, p.host);
    const std::string candidate = c.candidate(p.guest, p.host);
    const auto counts = [&]() {
        return std::to_string(p.guest.lobby_seen.count) +
               std::to_string(p.guest.session_seen.count) + std::to_string(p.guest.game_seen.count);
    };
    advertise(p, "match");
    CHECK(c.join(p.guest, p.host, candidate).message == "the game does not listen for joins");
    p.host.host_session("match", 4, session_public);
    p.host.host_lobby(4, lobby_public);

    p.guest.listen_for_games();
    CHECK(c.join(p.guest, p.host, candidate).done);
    CHECK(counts() == "001");
    p.guest.listen_for_sessions();
    CHECK(c.join(p.guest, p.host, candidate).done);
    CHECK(counts() == "011");
    p.guest.listen_for_lobbies();
    CHECK(c.join(p.guest, p.host, candidate).done);
    CHECK(counts() == "111");
}

TEST_CASE("a full lobby is reported as full when nobody listens for the join string") {
    pair p;
    p.guest.listen_for_lobbies();
    p.host.host_lobby(1, lobby_public);
    advertise(p, "match");
    companion c(p.guest, p.host);
    const std::string candidate = c.candidate(p.guest, p.host);
    CHECK(c.join(p.guest, p.host, candidate).message == "the room is full");
    p.guest.listen_for_games();
    CHECK(c.join(p.guest, p.host, candidate).message == "accepted");
    CHECK(p.guest.lobby_seen.count == 0);
    CHECK(p.guest.game_seen.count == 1);
}

TEST_CASE("each listener gets its own join string, which outlives an acknowledge") {
    pair p;
    p.guest.game_seen.acknowledge_with = &p.guest.sdk;
    p.guest.listen_for_games();
    accepted_game second;
    REQUIRE(p.guest.sdk.presence().add_notify_join_game_accepted(&second, on_game_accepted) !=
            EOS_INVALID_NOTIFICATIONID);
    const std::string text = "a join string that no small buffer holds";
    advertise(p, text.c_str());
    companion c(p.guest, p.host);
    CHECK(c.join(p.guest, p.host, c.candidate(p.guest, p.host)).done);
    REQUIRE(p.guest.game_seen.count == 1);
    CHECK(p.guest.game_seen.join_info == text);
    REQUIRE(second.count == 1);
    CHECK(second.join_info == text);
    CHECK(second.event == p.guest.game_seen.event);
    CHECK((second.join_info_at != p.guest.game_seen.join_info_at));
    CHECK(p.guest.acknowledge(p.guest.game_seen.event) == EOS_EResult::EOS_NotFound);
}

TEST_CASE("the room list shows who can be joined by a join string and joins by it alone") {
    pair p;
    p.guest.listen_for_lobbies();
    p.guest.listen_for_games();
    p.host.host_lobby(4, lobby_public);
    companion c(p.guest, p.host);
    const std::string candidate = c.candidate(p.guest, p.host);
    const auto rooms = [&]() {
        c.send(control::cmd_rooms, std::vector<u8>());
        const reply answer = c.wait(p.guest, p.host);
        CHECK(std::string(answer.body.begin(), answer.body.end()).find("secret") ==
              std::string::npos);
        return read_rooms(answer);
    };
    CHECK(rooms().rows.size() == 1);
    advertise(p, "secret");
    for (std::size_t i = 0; i < join_requests::max_requests; i++) {
        CHECK(rooms().rows.size() == 2);
    }
    const room_list list = rooms();
    REQUIRE(list.valid);
    CHECK(list.silent == 0);
    CHECK(list.total == 2);
    REQUIRE(list.rows.size() == 2);
    const listed_room& row = list.rows[1];
    CHECK(row.route == control::route_presence);
    CHECK(row.candidate_id == candidate);
    CHECK(row.host_name == "host");
    CHECK(row.bucket.empty());
    CHECK(row.max_players == 0);

    CHECK(c.join(p.guest, p.host, row.room_id).done);
    CHECK(p.guest.lobby_seen.count == 0);
    CHECK(p.guest.game_seen.count == 1);
    CHECK(p.guest.game_seen.join_info == "secret");
    advertise(p, 0);
    CHECK(c.join(p.guest, p.host, row.room_id).message == "no room open to you at that peer");
    CHECK(p.guest.lobby_seen.count == 0);
}

TEST_CASE("a peer that never signed in to connect is joined by its join string") {
    node host("host", 45900, first_mesh_port, 0, false);
    node guest("guest", 45910, 0, first_mesh_port, false);
    guest.listen_for_lobbies();
    guest.listen_for_games();
    host.host_lobby(4, lobby_public);
    host.set_presence("match", online);
    REQUIRE(run(guest, host, [&]() { return guest.known_presence(host) == "1match"; }));
    companion c(guest, host);
    const std::string candidate = c.candidate(guest, host);
    CHECK_FALSE(guest.sdk.connect().is_known_peer(host.id()));
    CHECK(c.join(guest, host, candidate).message == "accepted");
    CHECK(guest.lobby_seen.count == 0);
    CHECK(guest.game_seen.count == 1);
    CHECK(guest.game_seen.join_info == "match");
}

TEST_CASE("a room that closed after it was chosen leads to no other route") {
    pair p;
    p.guest.listen_for_sessions();
    p.guest.listen_for_games();
    advertise(p, "come in");
    p.host.host_session("chosen", 4, session_public);
    companion c(p.guest, p.host);
    c.send(control::cmd_rooms, std::vector<u8>());
    const room_list list = read_rooms(c.wait(p.guest, p.host));
    std::string chosen;
    for (std::size_t i = 0; i < list.rows.size(); i++) {
        if (list.rows[i].route == control::route_session) {
            chosen = list.rows[i].room_id;
        }
    }
    REQUIRE_FALSE(chosen.empty());
    p.host.change_session("chosen", session_invite);
    const reply closed = c.join(p.guest, p.host, chosen);
    CHECK_FALSE(closed.done);
    CHECK(closed.message == "no room open to you at that peer");
    CHECK(p.guest.game_seen.count == 0);
}

TEST_CASE("the companion's client finds the games and joins a room without leaving the thread they tick in") {
    pair p;
    p.guest.listen_for_lobbies();
    p.host.host_lobby(4, lobby_public);
    control::instance_scan scan;
    scan.start();
    u16 port = 0;
    CHECK(run(p.guest, p.host, [&]() {
        scan.poll();
        const std::vector<control::instance_info> found = scan.instances();
        for (std::size_t i = 0; i < found.size(); i++) {
            if (found[i].local_puid == p.guest.id()) {
                port = found[i].port;
            }
        }
        return port != 0;
    }));
    REQUIRE(port != 0);

    control::control_request request;
    request.start(port, control::cmd_list);
    REQUIRE(run(p.guest, p.host, [&]() { return request.poll(); }));
    REQUIRE(request.state() == control::request_state::answered);
    REQUIRE(request.candidates().size() == 1);
    CHECK(request.candidates()[0].peer_puid == p.host.id());

    request.start(port, control::cmd_rooms);
    REQUIRE(run(p.guest, p.host, [&]() { return request.poll(); }));
    REQUIRE(request.state() == control::request_state::answered);
    REQUIRE(request.rooms().rooms.size() == 1);
    const std::string room = request.rooms().rooms[0].room_id;

    request.start(port, control::cmd_join, room);
    REQUIRE(run(p.guest, p.host, [&]() { return request.poll(); }));
    CHECK(request.state() == control::request_state::answered);
    CHECK(request.accepted());
    CHECK(run(p.guest, p.host, [&]() { return p.guest.lobby_seen.count == 1; }));

    request.start(port, control::cmd_add_peer, "nonsense");
    REQUIRE(run(p.guest, p.host, [&]() { return request.poll(); }));
    CHECK(request.state() == control::request_state::answered);
    CHECK_FALSE(request.accepted());
    CHECK(request.message() == "expected address:port, or the id of a removed peer");
}
