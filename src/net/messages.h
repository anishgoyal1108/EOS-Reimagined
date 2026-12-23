#ifndef EOSR_NET_MESSAGES_H
#define EOSR_NET_MESSAGES_H

#include <string>
#include <vector>

#include "common/types.h"

namespace eosr {

// Bumped when the envelope or message layout changes in an incompatible way. Version 2 introduced
// authenticated mesh: a peer runs the Noise handshake before it is anything to us, and every frame
// after it is sealed. It is pinned into the handshake transcript, so a peer of another version
// cannot complete one -- there is no downgrade to refuse, only a handshake that does not finish.
// Version 3 makes Lobby mutation retries idempotent and Lobby state monotonic. Version 4 adds the
// request-bound Lobby admission acknowledgement used to retire provisional seats safely.
// Version 5 marks the Lobby search and join that follow a join accepted outside the game.
constexpr u8 wire_protocol_version = 5;

// Largest message body we accept from a peer; a larger declared frame is treated as
// malformed rather than buffered, so a peer cannot exhaust memory.
constexpr u32 max_message_size = 4u * 1024u * 1024u;

// The kind of message an envelope carries. Replaces the protobuf oneof discriminator.
// More tags are added as their interfaces are implemented.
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

    // Discovery and peer lifecycle. net_advertise travels over UDP and is consumed by the
    // router itself; the peer_connected / peer_disconnected envelopes are synthesized by the
    // router and dispatched to the interfaces so they can track the roster.
    net_advertise = 40,
    peer_connected = 41,
    peer_disconnected = 42
};

// The top-level frame that carries one sub-message between peers. `payload` holds the
// already-serialized sub-message; the router dispatches on `type_tag` and the interface
// decodes the payload. `dest_id` empty means broadcast.
struct net_envelope {
    u16 type_tag = 0;
    std::string source_id;
    std::string dest_id;
    std::string game_id;
    i64 timestamp = 0; // milliseconds since the Unix epoch
    std::vector<u8> payload;
};

// What an instance broadcasts so peers can find it: who it is, which game it is running, the TCP
// port its mesh listener is accepting on, and the UDP port its P2P datagrams should be sent to.
//
// Broadcast, this is only a hint -- anyone can send one, and nothing in it is believed. The same
// message is also sent to each established peer over the sealed mesh, and *there* it is how a peer
// tells us where to aim its datagrams: the port comes from a frame its key sealed, and the address
// from the connection that key authenticated, so neither is anyone's to redirect.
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

// A session a host is advertising: everything a searcher needs to decide whether it wants in, and
// how to reach it.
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
    // Who is in the session. This is the one roster: it is what EOS_ActiveSession reports, what
    // capacity is measured against, and who session traffic goes to. A player who leaves comes off
    // it, which is what gives their seat back. Only someone on it may move anyone else on or off.
    std::vector<std::string> registered_players;
    std::vector<session_attribute> attributes;
};

// One condition a searcher puts on a session's attributes.
struct search_parameter {
    session_attribute attribute;
    i32 comparison_op = 0; // EOS_EComparisonOp
};

// A searcher asking every peer for sessions it would want to join. `search_id` comes back on each
// answer so a searcher with several searches in flight knows which one was answered.
struct session_search {
    std::string search_id;
    std::string session_id;     // exact-id search; empty means no id filter
    std::string target_user_id; // find a particular player's session; empty means no user filter
    u32 max_results = 0;
    std::vector<search_parameter> parameters;
};

// A host answering a search with one session that matched it.
// A peer's whole answer to one search: every session it hosts that matched, in a single reply. One
// reply per peer -- even an empty one -- is what lets the searcher know that peer is done.
struct session_search_response {
    std::string search_id;
    std::vector<session_infos> sessions;
};

// A player asking a host to let it in. The host decides: it is the one that knows whether the
// session is full and whether it even knows this player.
struct session_join_request {
    std::string session_id;
};

// The host's verdict, sent to every member so they all learn who joined. `reason` is an
// EOS_EResult: Success, or why not.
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

// A user's rich presence, keyed by their Epic account id. This is what one peer knows and tells
// the others about itself: its status, what it is playing, the free-text line a friend sees, and
// the opaque join string a game hands back to rejoin whatever the user is in.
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

// One member of a lobby: who they are, the platform they are on, and the attributes they published
// about themselves. A lobby attribute reuses session_attribute -- the same key/typed-value shape --
// with its `advertisement` field carrying the lobby's EOS_ELobbyAttributeVisibility.
struct lobby_member {
    std::string user_id;
    // The authority assigns a new value whenever this member record changes. It uses the lobby
    // revision, so a record removed and later re-added cannot be mistaken for the old membership.
    u64 revision = 0;
    i32 platform = 0;
    std::vector<session_attribute> attributes;
};

// A lobby a host is advertising: the Sessions shape, plus members that carry their own attributes
// and an owner with authority over the roster. The owner is the source of truth and broadcasts the
// whole thing on any change.
struct lobby_infos {
    std::string lobby_id;
    // Random identity of this logical lobby lifetime. Reusing the same caller-supplied LobbyId
    // creates a new incarnation so delayed snapshots from the prior lifetime cannot win by revision.
    u64 incarnation = 1;
    // Increased by the authority for every accepted state transition. A receiver never installs a
    // snapshot at or below the revision it already has.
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

// A player asking a host to let it into a lobby, carrying the attributes it wants to join with.
// `by_id` is set when the request came from JoinLobbyById, which the host only honours if the lobby
// enabled join-by-id.
struct lobby_join_request {
    // Stable across retries. The authority caches the first verdict for (source, request_id), so a
    // lost response cannot consume a second seat or emit a second JOINED notification.
    u64 request_id = 0;
    std::string lobby_id;
    u64 incarnation = 1;
    bool by_id = false;
    bool by_accept = false; // from an accepted join: the peer's own claim, not a proof
    lobby_member member;
};

// The host's verdict on a join, sent to the joiner. A success contains the exact authoritative
// snapshot produced by that mutation, removing response/state reordering ambiguity.
struct lobby_join_response {
    u64 request_id = 0;
    std::string lobby_id;
    std::string player_id;
    i32 reason = 0;
    bool has_infos = false;
    lobby_infos infos;
};

// JoinLobbyById first asks every connected peer a non-mutating eligibility question. Only after all
// answers (or the probe deadline) does it choose the lexicographically first successful authority
// and send that one peer the mutating join request. This makes duplicate explicit LobbyIds safe.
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

// The joiner confirms that it installed the exact successful admission. Until this arrives the
// authority treats the new seat as provisional and revokes it after a bounded lease.
struct lobby_join_ack {
    u64 request_id = 0;
    std::string lobby_id;
    u64 incarnation = 1;
};

// A member telling the host it is leaving. Both revisions identify the exact membership the
// caller observed; the per-member revision is what prevents a delayed leave from removing a later
// rejoin of the same ProductUserId.
struct lobby_leave_request {
    u64 request_id = 0;
    std::string lobby_id;
    u64 incarnation = 1;
    u64 expected_lobby_revision = 0;
    u64 expected_member_revision = 0;
};

// A member proposing a replacement for its own member record. `member.revision` is the expected
// current member revision. The host authenticates the source, then either advances it or returns
// the current authoritative snapshot without applying stale bytes.
struct lobby_member_update {
    u64 request_id = 0;
    std::string lobby_id;
    u64 incarnation = 1;
    u64 expected_lobby_revision = 0;
    lobby_member member;
};

// Common response shape for leave and member-update requests. Update success always carries the
// exact accepted snapshot. A stale request may also carry the current snapshot so the caller can
// converge before attempting another mutation.
struct lobby_mutation_response {
    u64 request_id = 0;
    std::string lobby_id;
    std::string player_id;
    i32 reason = 0;
    bool has_infos = false;
    lobby_infos infos;
};

// The host telling a member the lobby is gone for it. `reason` is an EOS_ELobbyMemberStatus so the
// member can tell a kick (3, EOS_LMS_KICKED) from the whole lobby closing (5, EOS_LMS_CLOSED); it
// defaults to a kick because that is the targeted case, and a full teardown sets it explicitly.
struct lobby_destroy {
    std::string lobby_id;
    u64 incarnation = 1;
    u64 revision = 0;
    i32 reason = 3;
};

} // namespace eosr

#endif
