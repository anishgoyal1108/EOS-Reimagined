#ifndef EOSR_NET_MESSAGES_H
#define EOSR_NET_MESSAGES_H

#include <string>
#include <vector>

#include "common/types.h"

namespace eosr {

// Raised with every incompatible change; the handshake pins it, so two versions never finish one.
constexpr u8 wire_protocol_version = 5;

// A frame that declares more is refused and not buffered.
constexpr u32 max_message_size = 4u * 1024u * 1024u;

enum class message_type : u16 {
    none = 0,

    emu_infos_request = 1,
    emu_infos_response = 2,

    connect_request = 10,
    connect_response = 11,
    connect_infos = 12,

    p2p_connect_request = 20,
    p2p_connect_response = 21,
    p2p_data = 22,
    p2p_data_ack = 23,
    p2p_connection_close = 24,

    session_infos = 30,
    session_search = 31,
    session_search_response = 32,
    session_join_request = 33,
    session_join_response = 34,
    session_destroy = 35,
    session_register = 36,
    session_unregister = 37,

    presence_request = 50,
    presence_info = 51,

    lobby_search = 60,
    lobby_search_response = 61,
    lobby_join_request = 62,
    lobby_join_response = 63,
    lobby_infos = 64,
    lobby_leave = 65,
    lobby_member_update = 66,
    lobby_destroy = 67,
    lobby_join_probe_request = 68,
    lobby_join_probe_response = 69,
    lobby_leave_response = 70,
    lobby_member_update_response = 71,
    lobby_join_ack = 72,
    lobby_join_ack_response = 73,

    // The router uses net_advertise itself and makes the two peer events for the interfaces.
    net_advertise = 40,
    peer_connected = 41,
    peer_disconnected = 42
};

// `payload` is the serialized message of `type_tag`; an empty `dest_id` means every peer.
struct net_envelope {
    u16 type_tag = 0;
    std::string source_id;
    std::string dest_id;
    std::string game_id;
    i64 timestamp = 0; // milliseconds since the Unix epoch
    std::vector<u8> payload;
};

// By broadcast only a hint; over the sealed mesh it tells where the peer's datagrams go.
struct net_advertise {
    std::string product_user_id;
    std::string game_id;
    u16 tcp_port = 0;
    u16 udp_port = 0;
};

// The emu-info handshake peers exchange on connect so each learns the other's app and name.
struct emu_infos {
    std::string emulator;
    std::string appid;
    std::string country;
    std::string language;
    std::string username;
};

// A peer's Connect identity.
struct connect_infos {
    std::string product_user_id;
    std::string display_name;
};

// A P2P data packet.
struct p2p_data {
    std::string socket_name;
    i32 channel = 0;
    std::vector<u8> data;
};

// Largest string value of one attribute, in bytes.
constexpr std::size_t max_attribute_value_length = 8192;

// Largest sum of the rows of one search answer: the router refuses a frame that is too large.
constexpr std::size_t max_search_answer_bytes = max_message_size / 2;

// The values of EOS_EAttributeType, as `value_type` carries them.
constexpr i32 attribute_bool = 0;
constexpr i32 attribute_int64 = 1;
constexpr i32 attribute_double = 2;
constexpr i32 attribute_string = 3;

// One key/value a session advertises. `value_type` names the member that holds the value.
struct session_attribute {
    std::string key;
    i32 value_type = 0;
    bool as_bool = false;
    i64 as_int64 = 0;
    f64 as_double = 0.0;
    std::string as_string;
    // EOS_ESessionAttributeAdvertisementType: whether a searcher may see this at all.
    i32 advertisement = 0;
};

struct session_infos {
    std::string session_id;
    std::string owner_id;   // the host's ProductUserId
    std::string bucket_id;
    std::string host_address;
    u32 max_players = 0;
    u32 open_slots = 0;
    i32 permission_level = 0; // EOS_EOnlineSessionPermissionLevel
    i32 state = 0;            // EOS_EOnlineSessionState
    bool allow_join_in_progress = false;
    bool invites_allowed = false;
    bool sanctions_enabled = false;
    // The one roster: capacity, EOS_ActiveSession and session traffic all go by it.
    std::vector<std::string> registered_players;
    std::vector<session_attribute> attributes;
};

// One condition a searcher puts on a session's attributes.
struct search_parameter {
    session_attribute attribute;
    i32 comparison_op = 0; // EOS_EComparisonOp
};

// `search_id` comes back with each answer, so a searcher can have several searches open.
struct session_search {
    std::string search_id;
    std::string session_id;     // exact-id search; empty means no id filter
    std::string target_user_id; // find a particular player's session; empty means no user filter
    u32 max_results = 0;
    std::vector<search_parameter> parameters;
};

// One reply per peer, even an empty one, so the searcher knows when that peer is done.
struct session_search_response {
    std::string search_id;
    std::vector<session_infos> sessions;
};

struct session_join_request {
    std::string session_id;
};

// Sent to every member; `reason` is an EOS_EResult.
struct session_join_response {
    std::string session_id;
    std::string player_id;
    i32 reason = 0;
};

// A host telling its members the session is gone.
struct session_destroy {
    std::string session_id;
};

// A member registering or unregistering players with the session.
struct session_members {
    std::string session_id;
    std::vector<std::string> player_ids;
};

// One key/value pair of a user's rich-presence data.
struct presence_data_record {
    std::string key;
    std::string value;
};

// Keyed by the epic account id; the join string is the game's own and opaque to us.
struct presence_info {
    std::string epic_id;
    i32 status = 0; // EOS_Presence_EStatus
    std::string product_id;
    std::string product_version;
    std::string platform;
    std::string rich_text;
    std::string product_name;
    std::string integrated_platform;
    std::string join_info;
    std::vector<presence_data_record> records;
};

// A peer asking whoever is behind an Epic account id to send its presence back.
struct presence_request {
    std::string target_epic_id;
};

// In a lobby `advertisement` of an attribute holds its EOS_ELobbyAttributeVisibility.
struct lobby_member {
    std::string user_id;
    // A lobby revision, so a member who left and came back is not taken for the old membership.
    u64 revision = 0;
    i32 platform = 0;
    std::vector<session_attribute> attributes;
};

// The owner is the source of truth and sends all of it on any change.
struct lobby_infos {
    std::string lobby_id;
    // Random, so an old snapshot cannot win when a game uses the same LobbyId again.
    u64 incarnation = 1;
    // A snapshot at or below the revision a receiver has is never installed.
    u64 revision = 0;
    std::string owner_id; // the host's ProductUserId
    std::string bucket_id;
    i32 permission_level = 0; // EOS_ELobbyPermissionLevel
    u32 max_members = 0;
    u32 available_slots = 0;
    bool allow_invites = true;
    bool allow_host_migration = false;
    bool allow_join_by_id = false;
    bool rtc_enabled = false;
    bool presence_enabled = false;
    std::vector<session_attribute> attributes;
    std::vector<lobby_member> members;
};

// A searcher asking every peer for lobbies it would want to join.
struct lobby_search {
    std::string search_id;
    std::string lobby_id;       // exact-id search; empty means no id filter
    std::string target_user_id; // find a particular player's lobby; empty means no user filter
    bool by_accept = false;     // from an accepted join; only valid with target_user_id
    u32 max_results = 0;
    std::vector<search_parameter> parameters;
};

// A peer's whole answer to one lobby search: every lobby it hosts that matched, in one reply.
struct lobby_search_response {
    std::string search_id;
    std::vector<lobby_infos> lobbies;
};

// `by_id` marks a JoinLobbyById, which the host takes only if the lobby allows it.
struct lobby_join_request {
    // The same on every retry, so a lost answer cannot take a second seat.
    u64 request_id = 0;
    std::string lobby_id;
    u64 incarnation = 1;
    bool by_id = false;
    bool by_accept = false; // from an accepted join: the peer's own claim, not a proof
    lobby_member member;
};

// A success carries the exact snapshot it produced, so its order with other states does not matter.
struct lobby_join_response {
    u64 request_id = 0;
    std::string lobby_id;
    std::string player_id;
    i32 reason = 0;
    bool has_infos = false;
    lobby_infos infos;
};

// Asked of every peer before one of them gets the join, so two lobbies with one LobbyId are safe.
struct lobby_join_probe_request {
    u64 request_id = 0;
    std::string lobby_id;
    lobby_member member;
};

struct lobby_join_probe_response {
    u64 request_id = 0;
    u64 incarnation = 1;
    i32 reason = 0;
};

// Until this arrives the new seat is provisional, and it is taken back after a time.
struct lobby_join_ack {
    u64 request_id = 0;
    std::string lobby_id;
    u64 incarnation = 1;
};

// The member's revision keeps a late leave from removing the same player after a new join.
struct lobby_leave_request {
    u64 request_id = 0;
    std::string lobby_id;
    u64 incarnation = 1;
    u64 expected_lobby_revision = 0;
    u64 expected_member_revision = 0;
};

// `member.revision` is the one expected; a stale update changes nothing and gets the current snapshot.
struct lobby_member_update {
    u64 request_id = 0;
    std::string lobby_id;
    u64 incarnation = 1;
    u64 expected_lobby_revision = 0;
    lobby_member member;
};

// A refused request may carry the current snapshot too, so the caller can catch up.
struct lobby_mutation_response {
    u64 request_id = 0;
    std::string lobby_id;
    std::string player_id;
    i32 reason = 0;
    bool has_infos = false;
    lobby_infos infos;
};

// `reason` is an EOS_ELobbyMemberStatus: a kick by default, or the lobby closing.
struct lobby_destroy {
    std::string lobby_id;
    u64 incarnation = 1;
    u64 revision = 0;
    i32 reason = 3;
};

} // namespace eosr

#endif
