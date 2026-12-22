#include "interfaces/lobby.h"

#include <algorithm>
#include <cstring>
#include <memory>
#include <mutex>
#include <utility>

#include "common/ids.h"
#include "core/callback_manager.h"
#include "core/runtime.h"
#include "core/settings.h"
#include "core/tracer.h"
#include "core/ui_event_store.h"
#include "interfaces/connect.h"
#include "net/message_router.h"
#include "net/wire.h"
#include "platform/rng.h"

namespace eosr {

namespace {

const callback_type_id cb_create = 1;
const callback_type_id cb_destroy = 2;
const callback_type_id cb_join = 3;
const callback_type_id cb_leave = 4;
const callback_type_id cb_update = 5;
const callback_type_id cb_promote = 6;
const callback_type_id cb_kick = 7;
const callback_type_id cb_find = 8;
const callback_type_id cb_stub = 9;
const callback_type_id cb_notification = 10;
const callback_type_id cb_notify_update = 11;
const callback_type_id cb_notify_member_update = 12;
const callback_type_id cb_notify_member_status = 13;
const callback_type_id cb_notify_join_accepted = 14;

const std::chrono::milliseconds search_timeout(5000);
const std::chrono::milliseconds join_timeout(5000);
const std::chrono::milliseconds mutation_timeout(5000);
const std::chrono::milliseconds join_ack_timeout(6000);
const std::chrono::milliseconds join_cleanup_timeout(5000);
const std::chrono::milliseconds quarantine_retry_interval(5000);
const std::size_t max_quarantine_retries_per_frame = 16;
// The authority starts its lease when it admits the member, while the client cannot start ACK
// retries until a response arrives (up to join_timeout later). Leave a scheduling margin as well.
const std::chrono::milliseconds provisional_join_timeout(12000);
const std::chrono::milliseconds retry_interval(250);
const std::size_t max_join_cache_entries = 256;
const std::size_t max_join_cache_entries_per_peer = 32;
const std::size_t max_join_operations = 4096;
const std::size_t max_deferred_authority_snapshots_per_source = 16;
const std::size_t max_publication_records = 4096;
const std::size_t max_publication_bytes_per_peer = 4u * 1024u * 1024u;
const std::size_t max_publication_bytes_total = 16u * 1024u * 1024u;
const std::size_t max_publication_retries_per_frame = 64;
const u64 max_request_replay_window = 256;
const std::size_t max_wire_user_id_length = EOS_PRODUCTUSERID_MAX_LENGTH;
const std::size_t max_wire_lobby_id_length = EOS_LOBBY_MAX_LOBBYIDOVERRIDE_LENGTH;
const std::size_t max_wire_bucket_length = EOS_LOBBYMODIFICATION_MAX_ATTRIBUTE_LENGTH;
// String values of one attribute set together, so that a lobby of 64 full members fits one frame.
const std::size_t max_lobby_value_bytes = 128 * 1024;
const std::size_t max_member_value_bytes = 32 * 1024;
const std::size_t max_search_answer_bytes = max_message_size / 2;

// How many ticks a companion-accepted join waits for the target peer to answer before it is dropped.
// Generous enough to cross the mesh yet bounded, so an unanswered accept never lingers.
const int accept_tick_budget = 1000;

const char* const key_bucket = EOS_LOBBY_SEARCH_BUCKET_ID;
const char* const key_min_members = EOS_LOBBY_SEARCH_MINCURRENTMEMBERS;
const char* const key_min_slots = EOS_LOBBY_SEARCH_MINSLOTSAVAILABLE;

struct common_completion_prefix {
    EOS_EResult result_code;
    void* client_data;
};

// The structs CopyInfo / CopyMemberInfo / CopyAttribute hand the game, and the storage behind them.
struct details_info_holder {
    EOS_LobbyDetails_Info info;
    std::string lobby_id;
    std::string bucket_id;
};

struct member_info_holder {
    EOS_LobbyDetails_MemberInfo info;
};

struct attribute_holder {
    EOS_Lobby_Attribute attribute;
    EOS_Lobby_AttributeData data;
    std::string key;
    std::string value;
};

std::mutex g_info_mutex;
std::map<void*, std::unique_ptr<details_info_holder> > g_details_infos;
std::map<void*, std::unique_ptr<member_info_holder> > g_member_infos;
std::map<void*, std::unique_ptr<attribute_holder> > g_attributes;

const char* duplicate(const std::string& text) {
    char* copy = new char[text.size() + 1];
    std::memcpy(copy, text.c_str(), text.size() + 1);
    return copy;
}

std::string generate_lobby_id() {
    static const char digits[] = "0123456789abcdef";
    u8 bytes[16];
    if (!platform::random_bytes(bytes, sizeof(bytes))) {
        return std::string();
    }
    std::string out;
    out.reserve(32);
    for (std::size_t i = 0; i < sizeof(bytes); i++) {
        out += digits[(bytes[i] >> 4) & 0xf];
        out += digits[bytes[i] & 0xf];
    }
    return out;
}

u64 generate_lobby_incarnation() {
    u64 value = 0;
    for (int attempt = 0; attempt < 2 && value == 0; ++attempt) {
        if (!platform::random_bytes(reinterpret_cast<u8*>(&value), sizeof(value))) {
            return 0;
        }
    }
    return value;
}

bool version_ok(i32 version, i32 latest) {
    return version > 0 && version <= latest;
}

bool bounded_nonempty_string(const std::string& value, std::size_t maximum) {
    if (value.empty() || value.size() > maximum) {
        return false;
    }
    for (std::size_t i = 0; i < value.size(); i++) {
        const unsigned char c = static_cast<unsigned char>(value[i]);
        if (c < 0x21 || c > 0x7e) {
            return false;
        }
    }
    return true;
}

bool valid_wire_attribute(const session_attribute& attribute) {
    if (!bounded_nonempty_string(attribute.key, EOS_LOBBYMODIFICATION_MAX_ATTRIBUTE_LENGTH) ||
        attribute.value_type < static_cast<i32>(EOS_EAttributeType::EOS_AT_BOOLEAN) ||
        attribute.value_type > static_cast<i32>(EOS_EAttributeType::EOS_AT_STRING) ||
        (attribute.advertisement != static_cast<i32>(EOS_ELobbyAttributeVisibility::EOS_LAT_PUBLIC) &&
         attribute.advertisement != static_cast<i32>(EOS_ELobbyAttributeVisibility::EOS_LAT_PRIVATE))) {
        return false;
    }
    return attribute.value_type != static_cast<i32>(EOS_EAttributeType::EOS_AT_STRING) ||
           attribute.as_string.size() <= max_attribute_value_length;
}

std::size_t string_value_bytes(const std::vector<session_attribute>& attributes) {
    std::size_t bytes = 0;
    for (const session_attribute& attribute : attributes) {
        bytes += attribute.as_string.size();
    }
    return bytes;
}

bool is_public_attribute(const session_attribute& attribute) {
    return attribute.advertisement ==
           static_cast<i32>(EOS_ELobbyAttributeVisibility::EOS_LAT_PUBLIC);
}

bool valid_wire_member(const lobby_member& member, bool require_revision = true,
                       bool require_public = false) {
    if (!bounded_nonempty_string(member.user_id, max_wire_user_id_length) ||
        (require_revision && member.revision == 0) ||
        member.attributes.size() > EOS_LOBBYMODIFICATION_MAX_ATTRIBUTES ||
        string_value_bytes(member.attributes) > max_member_value_bytes) {
        return false;
    }
    std::set<std::string> keys;
    for (std::size_t i = 0; i < member.attributes.size(); ++i) {
        if (!valid_wire_attribute(member.attributes[i]) ||
            (require_public && !is_public_attribute(member.attributes[i])) ||
            !keys.insert(member.attributes[i].key).second) {
            return false;
        }
    }
    return true;
}

bool valid_join_result(i32 value) {
    const EOS_EResult result = static_cast<EOS_EResult>(value);
    return result == EOS_EResult::EOS_Success || result == EOS_EResult::EOS_NotFound ||
           result == EOS_EResult::EOS_InvalidParameters ||
           result == EOS_EResult::EOS_Lobby_NotAllowed ||
           result == EOS_EResult::EOS_Lobby_TooManyPlayers ||
           result == EOS_EResult::EOS_Lobby_NotOwner ||
           result == EOS_EResult::EOS_Lobby_MemberUpdateOnly ||
           result == EOS_EResult::EOS_AlreadyPending ||
           result == EOS_EResult::EOS_TooManyRequests;
}

EOS_EResult preferred_probe_error(EOS_EResult current, EOS_EResult candidate) {
    // Make the final error independent of response arrival order. Policy/capacity errors are more
    // useful than NotFound; malformed/not-owner replies are deliberately least authoritative.
    const EOS_EResult order[] = {
        EOS_EResult::EOS_Lobby_TooManyPlayers,
        EOS_EResult::EOS_Lobby_NotAllowed,
        EOS_EResult::EOS_NotFound,
        EOS_EResult::EOS_Lobby_NotOwner,
        EOS_EResult::EOS_InvalidParameters,
        EOS_EResult::EOS_Lobby_MemberUpdateOnly
    };
    for (std::size_t i = 0; i < sizeof(order) / sizeof(order[0]); ++i) {
        if (current == order[i]) {
            return current;
        }
        if (candidate == order[i]) {
            return candidate;
        }
    }
    return current;
}

bool has_one_search_mode(const lobby_search& query) {
    const int modes = !query.lobby_id.empty() + !query.target_user_id.empty() +
                      !query.parameters.empty();
    return modes == 1;
}

// Whether a lobby opens to a peer that shows no invite; an invite-only one never does.
bool open_without_invite(const lobby_infos& infos, bool by_accept) {
    return infos.permission_level ==
               static_cast<i32>(EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED) ||
           (by_accept && infos.permission_level ==
                             static_cast<i32>(EOS_ELobbyPermissionLevel::EOS_LPL_JOINVIAPRESENCE));
}

bool valid_wire_search(const lobby_search& query) {
    if (!bounded_nonempty_string(query.search_id, 64) || query.max_results == 0 ||
        query.max_results > EOS_LOBBY_MAX_SEARCH_RESULTS ||
        (!query.lobby_id.empty() &&
         !bounded_nonempty_string(query.lobby_id, max_wire_lobby_id_length)) ||
        (!query.target_user_id.empty() &&
         !bounded_nonempty_string(query.target_user_id, max_wire_user_id_length)) ||
        query.parameters.size() > EOS_LOBBYMODIFICATION_MAX_ATTRIBUTES ||
        !has_one_search_mode(query) ||
        (query.by_accept && query.target_user_id.empty())) {
        return false;
    }
    std::set<std::string> keys;
    for (std::size_t i = 0; i < query.parameters.size(); ++i) {
        if (!valid_wire_attribute(query.parameters[i].attribute) ||
            query.parameters[i].comparison_op < static_cast<i32>(EOS_EComparisonOp::EOS_CO_EQUAL) ||
            query.parameters[i].comparison_op >= static_cast<i32>(EOS_EComparisonOp::EOS_CO_SIZE) ||
            !keys.insert(query.parameters[i].attribute.key).second) {
            return false;
        }
    }
    return true;
}

// The ApiVersion at which each EOS_Lobby_CreateLobbyOptions field arrived. A game built against an
// older SDK passes a *shorter* struct, so reading a field it does not have reads the game's own
// memory -- and BucketId and LobbyId are pointers we would then build a std::string from.
//
// Epic's current headers carry only _API_LATEST, so these come from the struct as it stood in the
// SDKs that shipped each version: 4 fields at v1 and 5 at v2 (the numbered structs, which stop at
// SDK 1.8), 11 at v7, and 13 at v8. That pins every field we read.
//
// Note v6 added *two* fields at once (bEnableRTCRoom and its LocalRTCOptions), which is why the
// count and the version part ways from there -- and why guessing a cutoff from a field's position
// gets LobbyId and bEnableJoinById wrong by one.
const i32 createlobby_with_allow_invites = 3;          // field 6
const i32 createlobby_with_presence = 2;               // field 5
const i32 createlobby_with_bucket_id = 4;              // field 7
const i32 createlobby_with_disable_host_migration = 5; // field 8
const i32 createlobby_with_rtc_room = 6;               // fields 9 and 10
const i32 createlobby_with_lobby_id = 7;               // field 11
const i32 createlobby_with_join_by_id = 8;             // fields 12 and 13

// JoinLobby v2 ended at bPresenceEnabled; v3 added LocalRTCOptions. JoinLobbyById was introduced
// with its RTC override already present in v1. These cutoffs are also memory-safety boundaries:
// callers using an older outer layout do not own the pointer-sized field.
const i32 joinlobby_with_local_rtc_options = 3;
const i32 joinlobbybyid_with_local_rtc_options = 1;

template <class T>
bool compare_ordered(const T& mine, const T& theirs, i32 op) {
    // EOS_EComparisonOp: 0 EQUAL, 1 NOTEQUAL, 2 GREATERTHAN, 3 GREATERTHANOREQUAL, 4 LESSTHAN,
    // 5 LESSTHANOREQUAL. The remaining ops (distance/any-of) are not answerable here and never match.
    switch (op) {
        case 0: return mine == theirs;
        case 1: return !(mine == theirs);
        case 2: return mine > theirs;
        case 3: return mine >= theirs;
        case 4: return mine < theirs;
        case 5: return mine <= theirs;
        default: return false;
    }
}

bool read_attribute(const EOS_Lobby_AttributeData* data, session_attribute& out) {
    // Attribute keys travel over the lobby wire and must use the same predicate as deletes and
    // inbound validation. Accepting a key here that peers later reject would poison every public
    // snapshot; accepting it only for PRIVATE attributes would make it impossible to remove.
    if (data == 0 || data->Key == 0 ||
        !bounded_nonempty_string(data->Key, EOS_LOBBYMODIFICATION_MAX_ATTRIBUTE_LENGTH)) {
        return false;
    }
    out.key = data->Key;
    out.value_type = static_cast<i32>(data->ValueType);
    switch (data->ValueType) {
        case EOS_EAttributeType::EOS_AT_BOOLEAN:
            out.as_bool = (data->Value.AsBool == EOS_TRUE);
            return true;
        case EOS_EAttributeType::EOS_AT_INT64:
            out.as_int64 = data->Value.AsInt64;
            return true;
        case EOS_EAttributeType::EOS_AT_DOUBLE:
            out.as_double = data->Value.AsDouble;
            return true;
        case EOS_EAttributeType::EOS_AT_STRING:
            if (data->Value.AsUtf8 == 0) {
                return false;
            }
            if (std::strlen(data->Value.AsUtf8) > max_attribute_value_length) {
                return false;
            }
            out.as_string = data->Value.AsUtf8;
            return true;
        default:
            return false;
    }
}

void write_attribute(const session_attribute& from, EOS_Lobby_AttributeData& out,
                     std::string& key_storage, std::string& value_storage) {
    key_storage = from.key;
    out.ApiVersion = EOS_LOBBY_ATTRIBUTEDATA_API_LATEST;
    out.Key = key_storage.c_str();
    out.ValueType = static_cast<EOS_EAttributeType>(from.value_type);
    switch (from.value_type) {
        case 0: out.Value.AsBool = from.as_bool ? EOS_TRUE : EOS_FALSE; break;
        case 1: out.Value.AsInt64 = from.as_int64; break;
        case 2: out.Value.AsDouble = from.as_double; break;
        default:
            value_storage = from.as_string;
            out.Value.AsUtf8 = value_storage.c_str();
            break;
    }
}

bool compare_attribute(const session_attribute& mine, const session_attribute& theirs, i32 op) {
    if (mine.value_type != theirs.value_type) {
        return false;
    }
    switch (mine.value_type) {
        case 0: return compare_ordered<i64>(mine.as_bool ? 1 : 0, theirs.as_bool ? 1 : 0, op);
        case 1: return compare_ordered<i64>(mine.as_int64, theirs.as_int64, op);
        case 2: return compare_ordered<f64>(mine.as_double, theirs.as_double, op);
        default: return compare_ordered<std::string>(mine.as_string, theirs.as_string, op);
    }
}

const session_attribute* find_attribute(const std::vector<session_attribute>& attrs,
                                        const std::string& key) {
    for (std::size_t i = 0; i < attrs.size(); i++) {
        if (attrs[i].key == key) {
            return &attrs[i];
        }
    }
    return 0;
}

void upsert_attribute(std::vector<session_attribute>& attrs, const session_attribute& value) {
    for (std::size_t i = 0; i < attrs.size(); i++) {
        if (attrs[i].key == value.key) {
            attrs[i] = value;
            return;
        }
    }
    attrs.push_back(value);
}

// Who inherits a lobby when its owner leaves: the smallest remaining member id. Every member runs
// the same rule on the same roster, so they all agree on the heir without a round trip. Empty when
// no one is left to take it.
std::string elect_owner(const std::vector<lobby_member>& members, const std::string& leaving) {
    std::string chosen;
    for (std::size_t i = 0; i < members.size(); i++) {
        const std::string& id = members[i].user_id;
        if (id == leaving) {
            continue;
        }
        if (chosen.empty() || id < chosen) {
            chosen = id;
        }
    }
    return chosen;
}

void remove_attribute(std::vector<session_attribute>& attrs, const std::string& key) {
    for (std::size_t i = 0; i < attrs.size();) {
        if (attrs[i].key == key) {
            attrs.erase(attrs.begin() + i);
        } else {
            i++;
        }
    }
}

void fill_details_info(details_info_holder& holder, const lobby_infos& infos) {
    holder.lobby_id = infos.lobby_id;
    holder.bucket_id = infos.bucket_id;
    holder.info.ApiVersion = EOS_LOBBYDETAILS_INFO_API_LATEST;
    holder.info.LobbyId = holder.lobby_id.c_str();
    holder.info.LobbyOwnerUserId =
        infos.owner_id.empty() ? 0 : id_registry::instance().get_product_user_id(infos.owner_id);
    holder.info.PermissionLevel = static_cast<EOS_ELobbyPermissionLevel>(infos.permission_level);
    // Search results intentionally carry no roster, so occupancy comes from the authority's
    // bounded count field rather than being recomputed from an empty, privacy-preserving list.
    holder.info.AvailableSlots = infos.available_slots;
    holder.info.MaxMembers = infos.max_members;
    holder.info.bAllowInvites = infos.allow_invites ? EOS_TRUE : EOS_FALSE;
    holder.info.BucketId = holder.bucket_id.c_str();
    holder.info.bAllowHostMigration = infos.allow_host_migration ? EOS_TRUE : EOS_FALSE;
    holder.info.bRTCRoomEnabled = infos.rtc_enabled ? EOS_TRUE : EOS_FALSE;
    holder.info.bAllowJoinById = infos.allow_join_by_id ? EOS_TRUE : EOS_FALSE;
    holder.info.bRejoinAfterKickRequiresInvite = EOS_FALSE;
    holder.info.bPresenceEnabled = infos.presence_enabled ? EOS_TRUE : EOS_FALSE;
    holder.info.AllowedPlatformIds = 0;
    holder.info.AllowedPlatformIdsCount = 0;
}

} // namespace

bool lobby_local_rtc_options_version_ok(const EOS_Lobby_LocalRTCOptions* options) {
    return options == 0 ||
           (options->ApiVersion > 0 &&
            options->ApiVersion <= EOS_LOBBY_LOCALRTCOPTIONS_API_LATEST);
}

namespace {

std::vector<session_attribute> public_attributes(
    const std::vector<session_attribute>& attributes) {
    std::vector<session_attribute> result;
    result.reserve(attributes.size());
    for (std::size_t i = 0; i < attributes.size(); ++i) {
        if (is_public_attribute(attributes[i])) {
            result.push_back(attributes[i]);
        }
    }
    return result;
}

// A browser result carries public lobby metadata and occupancy. Rosters are sent only to members.
static lobby_infos public_search_summary(const lobby_infos& infos) {
    lobby_infos result;
    result.lobby_id = infos.lobby_id;
    result.incarnation = infos.incarnation;
    result.revision = infos.revision;
    result.owner_id = infos.owner_id;
    result.bucket_id = infos.bucket_id;
    result.permission_level = infos.permission_level;
    result.max_members = infos.max_members;
    result.available_slots = infos.available_slots;
    result.allow_invites = infos.allow_invites;
    result.allow_host_migration = infos.allow_host_migration;
    result.allow_join_by_id = infos.allow_join_by_id;
    result.rtc_enabled = infos.rtc_enabled;
    result.presence_enabled = infos.presence_enabled;
    result.attributes = public_attributes(infos.attributes);
    return result;
}

lobby_infos public_network_snapshot(const lobby_infos& infos) {
    lobby_infos result = public_search_summary(infos);
    result.members.reserve(infos.members.size());
    for (const lobby_member& source : infos.members) {
        result.members.emplace_back();
        lobby_member& member = result.members.back();
        member.user_id = source.user_id;
        member.revision = source.revision;
        member.platform = source.platform;
        member.attributes = public_attributes(source.attributes);
    }
    return result;
}

void apply_attribute_deltas(std::vector<session_attribute>& public_store,
                            std::vector<session_attribute>& private_store,
                            const std::vector<session_attribute>& set,
                            const std::vector<std::string>& deleted) {
    for (std::size_t i = 0; i < deleted.size(); ++i) {
        remove_attribute(public_store, deleted[i]);
        remove_attribute(private_store, deleted[i]);
    }
    for (std::size_t i = 0; i < set.size(); ++i) {
        // Visibility changes are moves, not copies: a key exists in exactly one store.
        remove_attribute(public_store, set[i].key);
        remove_attribute(private_store, set[i].key);
        if (is_public_attribute(set[i])) {
            upsert_attribute(public_store, set[i]);
        } else {
            upsert_attribute(private_store, set[i]);
        }
    }
}

std::size_t combined_attribute_count(const std::vector<session_attribute>& public_store,
                                     const std::vector<session_attribute>& private_store) {
    std::set<std::string> keys;
    for (std::size_t i = 0; i < public_store.size(); ++i) {
        keys.insert(public_store[i].key);
    }
    for (std::size_t i = 0; i < private_store.size(); ++i) {
        keys.insert(private_store[i].key);
    }
    return keys.size();
}

} // namespace

void fire_lobby_update(callback_manager& callbacks, i_run_callback* owner,
                       const std::string& lobby_id);
void fire_member_update(callback_manager& callbacks, i_run_callback* owner,
                        const std::string& lobby_id, const std::string& target);
void fire_member_status(callback_manager& callbacks, i_run_callback* owner,
                        const std::string& lobby_id, const std::string& target,
                        EOS_ELobbyMemberStatus status,
                        bool prioritize_before_callbacks = false);
bool same_member_attributes(const lobby_member& a, const lobby_member& b);
bool same_wire_lobby_snapshot(const lobby_infos& a, const lobby_infos& b);
const lobby_member* find_member_const(const std::vector<lobby_member>& members,
                                      const std::string& user_id);

sdk_lobby::sdk_lobby(sdk_settings& settings, callback_manager& callbacks, message_router& network,
                     sdk_connect& connect, ui_event_store& ui_events)
    : settings_(settings), callbacks_(callbacks), network_(network), connect_(connect),
      ui_events_(ui_events), publication_retry_cursor_valid_(false),
      pending_publication_bytes_(0), next_search_id_(1), next_request_id_(1), next_membership_epoch_(1), outbound_messages_(0),
      max_join_operations_(max_join_operations),
      max_quarantine_retries_per_frame_(max_quarantine_retries_per_frame),
      max_publication_records_(max_publication_records),
      max_publication_bytes_per_peer_(max_publication_bytes_per_peer),
      max_publication_bytes_total_(max_publication_bytes_total), registered_(false) {}

sdk_lobby::~sdk_lobby() {
    emu_deinit();
}

void sdk_lobby::emu_init() {
    if (registered_) {
        return;
    }
    callbacks_.register_frame(this);
    callbacks_.register_callbacks(this);
    network_.register_listener(message_type::lobby_search, this);
    network_.register_listener(message_type::lobby_search_response, this);
    network_.register_listener(message_type::lobby_join_request, this);
    network_.register_listener(message_type::lobby_join_response, this);
    network_.register_listener(message_type::lobby_infos, this);
    network_.register_listener(message_type::lobby_leave, this);
    network_.register_listener(message_type::lobby_leave_response, this);
    network_.register_listener(message_type::lobby_member_update, this);
    network_.register_listener(message_type::lobby_member_update_response, this);
    network_.register_listener(message_type::lobby_destroy, this);
    network_.register_listener(message_type::lobby_join_probe_request, this);
    network_.register_listener(message_type::lobby_join_probe_response, this);
    network_.register_listener(message_type::lobby_join_ack, this);
    network_.register_listener(message_type::lobby_join_ack_response, this);
    network_.register_listener(message_type::peer_disconnected, this);
    network_.register_listener(message_type::peer_connected, this);
    const std::vector<std::string> peers = network_.peer_ids();
    connected_peers_.insert(peers.begin(), peers.end());
    registered_ = true;
}

void sdk_lobby::emu_deinit() {
    if (!registered_) {
        return;
    }
    network_.unregister_listener(message_type::lobby_search, this);
    network_.unregister_listener(message_type::lobby_search_response, this);
    network_.unregister_listener(message_type::lobby_join_request, this);
    network_.unregister_listener(message_type::lobby_join_response, this);
    network_.unregister_listener(message_type::lobby_infos, this);
    network_.unregister_listener(message_type::lobby_leave, this);
    network_.unregister_listener(message_type::lobby_leave_response, this);
    network_.unregister_listener(message_type::lobby_member_update, this);
    network_.unregister_listener(message_type::lobby_member_update_response, this);
    network_.unregister_listener(message_type::lobby_destroy, this);
    network_.unregister_listener(message_type::lobby_join_probe_request, this);
    network_.unregister_listener(message_type::lobby_join_probe_response, this);
    network_.unregister_listener(message_type::lobby_join_ack, this);
    network_.unregister_listener(message_type::lobby_join_ack_response, this);
    network_.unregister_listener(message_type::peer_disconnected, this);
    network_.unregister_listener(message_type::peer_connected, this);
    callbacks_.unregister_callbacks(this);
    callbacks_.unregister_frame(this);

    lobbies_.clear();
    modifications_.clear();
    searches_.clear();
    details_.clear();
    pending_finds_.clear();
    pending_joins_.clear();
    pending_accepts_.clear();
    pending_fires_.clear();
    quarantined_join_cleanups_.clear();
    quarantine_retry_cursor_.clear();
    pending_join_acks_.clear();
    pending_mutations_.clear();
    join_response_cache_.clear();
    join_response_order_.clear();
    provisional_joins_.clear();
    request_replay_windows_.clear();
    mutation_response_cache_.clear();
    mutation_response_order_.clear();
    connected_peers_.clear();
    pending_publications_.clear();
    publication_bytes_by_peer_.clear();
    retiring_publication_peers_.clear();
    publication_retry_cursor_ = publication_key();
    publication_retry_cursor_valid_ = false;
    pending_publication_bytes_ = 0;
    registered_ = false;
}

sdk_lobby::lobby* sdk_lobby::find_lobby(const std::string& lobby_id) {
    std::map<std::string, lobby>::iterator it = lobbies_.find(lobby_id);
    return (it != lobbies_.end()) ? &it->second : 0;
}

const sdk_lobby::lobby* sdk_lobby::find_lobby(const std::string& lobby_id) const {
    std::map<std::string, lobby>::const_iterator it = lobbies_.find(lobby_id);
    return (it != lobbies_.end()) ? &it->second : 0;
}

bool sdk_lobby::is_game_visible(const lobby& entry) const {
    return entry.local_state == lobby::hosting || entry.local_state == lobby::joined;
}

bool sdk_lobby::authority_available(const lobby& entry) const {
    return entry.deferred_authority_snapshot_overflow_revisions.count(
               entry.infos.owner_id) == 0 &&
           (entry.infos.owner_id == settings_.product_user_id() ||
            connected_peers_.count(entry.infos.owner_id) != 0);
}

lobby_member* sdk_lobby::find_member(lobby_infos& infos, const std::string& user_id) {
    for (std::size_t i = 0; i < infos.members.size(); i++) {
        if (infos.members[i].user_id == user_id) {
            return &infos.members[i];
        }
    }
    return 0;
}

u32 sdk_lobby::open_slots_of(const lobby_infos& infos) const {
    return infos.max_members > infos.members.size()
               ? infos.max_members - static_cast<u32>(infos.members.size())
               : 0;
}

bool sdk_lobby::is_local_user(EOS_ProductUserId user) const {
    return id_registry::instance().owns_product_user_id(user) &&
           user->id_str == settings_.product_user_id();
}

const sdk_lobby::lobby* sdk_lobby::details_live_lobby(const details_object& object) const {
    const lobby* entry = object.live_lobby_id.empty() ? 0 : find_lobby(object.live_lobby_id);
    return entry != 0 && is_game_visible(*entry) ? entry : 0;
}

const lobby_infos* sdk_lobby::details_infos(void* handle) const {
    const details_object* object = details_.find(handle);
    if (object == 0) {
        return 0;
    }
    const lobby* live = details_live_lobby(*object);
    return live != 0 ? &live->infos : &object->infos;
}

const std::vector<session_attribute>* sdk_lobby::details_private_lobby_attributes(
    void* handle) const {
    const details_object* object = details_.find(handle);
    if (object == 0) {
        return 0;
    }
    const lobby* live = details_live_lobby(*object);
    return live != 0 ? &live->private_lobby_attributes : &object->private_lobby_attributes;
}

const std::vector<session_attribute>* sdk_lobby::details_private_member_attributes(
    void* handle, const std::string& target) const {
    const details_object* object = details_.find(handle);
    if (object == 0 || target != object->local_user) {
        return 0;
    }
    const lobby* live = details_live_lobby(*object);
    return live != 0 ? &live->private_member_attributes : &object->private_member_attributes;
}

bool sdk_lobby::validate_network_lobby(const lobby_infos& infos, bool search_summary) const {
    if (!bounded_nonempty_string(infos.lobby_id, max_wire_lobby_id_length) ||
        !bounded_nonempty_string(infos.owner_id, max_wire_user_id_length) ||
        infos.bucket_id.size() > max_wire_bucket_length || infos.incarnation == 0 ||
        infos.revision == 0 ||
        infos.permission_level <
            static_cast<i32>(EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED) ||
        infos.permission_level > static_cast<i32>(EOS_ELobbyPermissionLevel::EOS_LPL_INVITEONLY) ||
        infos.max_members == 0 || infos.max_members > EOS_LOBBY_MAX_LOBBY_MEMBERS ||
        infos.available_slots > infos.max_members ||
        infos.attributes.size() > EOS_LOBBYMODIFICATION_MAX_ATTRIBUTES ||
        string_value_bytes(infos.attributes) > max_lobby_value_bytes) {
        return false;
    }
    std::set<std::string> lobby_attribute_keys;
    for (std::size_t i = 0; i < infos.attributes.size(); i++) {
        if (!valid_wire_attribute(infos.attributes[i]) ||
            !is_public_attribute(infos.attributes[i]) ||
            !lobby_attribute_keys.insert(infos.attributes[i].key).second) {
            return false;
        }
    }
    if (search_summary) {
        return infos.members.empty();
    }
    if (infos.members.empty() || infos.members.size() > infos.max_members ||
        infos.available_slots != infos.max_members - infos.members.size()) {
        return false;
    }
    bool owner_present = false;
    std::set<std::string> member_ids;
    for (std::size_t i = 0; i < infos.members.size(); i++) {
        const lobby_member& member = infos.members[i];
        if (!valid_wire_member(member, true, true) || member.revision > infos.revision ||
            !member_ids.insert(member.user_id).second) {
            return false;
        }
        owner_present = owner_present || member.user_id == infos.owner_id;
    }
    return owner_present;
}

u64 sdk_lobby::allocate_request_id() {
    if (next_request_id_ == 0) {
        next_request_id_ = 1;
    }
    return next_request_id_++;
}

u64 sdk_lobby::allocate_membership_epoch() {
    if (next_membership_epoch_ == 0) {
        next_membership_epoch_ = 1;
    }
    return next_membership_epoch_++;
}

void sdk_lobby::send_pending_join(pending_join& pending) {
    byte_writer writer;
    if (pending.probing_by_id) {
        lobby_join_probe_request probe;
        probe.request_id = pending.request.request_id;
        probe.lobby_id = pending.request.lobby_id;
        probe.member = pending.request.member;
        serialize(writer, probe);
        for (const std::string& peer : pending.awaiting_probe_peers) {
            send_to(peer, message_type::lobby_join_probe_request, writer);
        }
    } else if (!pending.target_authority.empty()) {
        serialize(writer, pending.request);
        send_to(pending.target_authority, message_type::lobby_join_request, writer);
    }
    pending.next_retry = std::chrono::steady_clock::now() + retry_interval;
}

void sdk_lobby::send_pending_join_ack(const std::string& lobby_id) {
    std::map<std::string, pending_join_ack>::iterator pending =
        pending_join_acks_.find(lobby_id);
    if (pending == pending_join_acks_.end()) {
        return;
    }
    lobby* entry = find_lobby(lobby_id);
    if (entry == 0 || entry->local_membership_epoch != pending->second.local_membership_epoch ||
        entry->infos.incarnation != pending->second.ack.incarnation) {
        pending_join_acks_.erase(pending);
        return;
    }
    byte_writer writer;
    serialize(writer, pending->second.ack);
    send_to(pending->second.target_authority, message_type::lobby_join_ack, writer);
    pending->second.next_retry = std::chrono::steady_clock::now() + retry_interval;
}

void sdk_lobby::erase_pending_join_ack(const std::string& lobby_id,
                                       u64 local_membership_epoch, u64 incarnation) {
    std::map<std::string, pending_join_ack>::iterator pending =
        pending_join_acks_.find(lobby_id);
    if (pending != pending_join_acks_.end() &&
        pending->second.local_membership_epoch == local_membership_epoch &&
        pending->second.ack.incarnation == incarnation) {
        pending_join_acks_.erase(pending);
    }
}

bool sdk_lobby::prepare_join_cleanup(pending_join& pending) {
    lobby* entry = find_lobby(pending.request.lobby_id);
    if (entry == 0 || entry->local_membership_epoch != pending.local_membership_epoch ||
        entry->infos.incarnation != pending.request.incarnation ||
        (entry->local_state != lobby::admitting && entry->local_state != lobby::joined &&
         entry->local_state != lobby::quarantined) ||
        entry->infos.owner_id.empty() ||
        entry->infos.owner_id == settings_.product_user_id()) {
        return false;
    }
    lobby_member* self = find_member(entry->infos, settings_.product_user_id());
    if (self == 0 || self->revision == 0) {
        return false;
    }

    const bool starting_cleanup = !pending.cleaning_after_ack_timeout;
    pending.cleanup_leave.request_id = allocate_request_id();
    pending.cleanup_leave.lobby_id = entry->infos.lobby_id;
    pending.cleanup_leave.incarnation = entry->infos.incarnation;
    pending.cleanup_leave.expected_lobby_revision = entry->infos.revision;
    pending.cleanup_leave.expected_member_revision = self->revision;
    pending.cleanup_target_authority = entry->infos.owner_id;
    byte_writer writer;
    serialize(writer, pending.cleanup_leave);
    pending.cleanup_request_payload = writer.data();
    pending.cleaning_after_ack_timeout = true;
    pending.awaiting_ack = false;
    erase_pending_join_ack(entry->infos.lobby_id, pending.local_membership_epoch,
                           entry->infos.incarnation);
    const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
    pending.next_retry = now;
    if (starting_cleanup) {
        pending.deadline = now + join_cleanup_timeout;
    }
    return true;
}

void sdk_lobby::send_pending_join_cleanup(pending_join& pending) {
    lobby* entry = find_lobby(pending.request.lobby_id);
    if (entry == 0 || entry->local_membership_epoch != pending.local_membership_epoch ||
        entry->infos.incarnation != pending.request.incarnation ||
        (entry->local_state != lobby::admitting && entry->local_state != lobby::joined &&
         entry->local_state != lobby::quarantined)) {
        return;
    }
    if (entry->infos.owner_id != pending.cleanup_target_authority) {
        if (!prepare_join_cleanup(pending)) {
            return;
        }
    }
    const std::chrono::steady_clock::time_point now =
        std::chrono::steady_clock::now();
    if (connected_peers_.count(pending.cleanup_target_authority) == 0) {
        // A lifecycle disconnect means there is no authenticated route. Preparing the Leave does
        // not make it an in-flight removal hazard; a separately proven admission may still recover
        // immediately if this authority reconnects before any Leave enters its transport.
        pending.next_retry = now + retry_interval;
        return;
    }
    net_envelope envelope;
    envelope.type_tag = static_cast<u16>(message_type::lobby_leave);
    envelope.source_id = settings_.product_user_id();
    envelope.dest_id = pending.cleanup_target_authority;
    envelope.game_id = settings_.product_id();
    envelope.payload = pending.cleanup_request_payload;
    ++outbound_messages_;
    const std::pair<std::set<std::string>::iterator, bool> contacted =
        pending.cleanup_contacted_authorities.insert(pending.cleanup_target_authority);
    if (!network_.send(envelope) && contacted.second) {
        pending.cleanup_contacted_authorities.erase(pending.cleanup_target_authority);
    }
    pending.next_retry = now + retry_interval;
}

void sdk_lobby::complete_join_cleanup(frame_result& result, bool membership_absence_proven) {
    std::map<frame_result*, pending_join>::iterator pending = pending_joins_.find(&result);
    if (pending == pending_joins_.end() || result.done() ||
        !pending->second.cleaning_after_ack_timeout) {
        return;
    }
    lobby* entry = find_lobby(pending->second.request.lobby_id);
    const bool same_membership =
        entry != 0 && entry->local_membership_epoch == pending->second.local_membership_epoch &&
        entry->infos.incarnation == pending->second.request.incarnation;
    if (same_membership) {
        if (membership_absence_proven) {
            lobbies_.erase(pending->second.request.lobby_id);
            quarantined_join_cleanups_.erase(pending->second.request.lobby_id);
        } else {
            // There is no portable predecessor proof after a completely lost handoff. Quarantine
            // the exact membership instead of either retaining the game callback forever or
            // erasing a seat that a successor may still host. The record remains same-ID blocking
            // and game-invisible; bounded low-rate retries continue so a transient partition can
            // still converge without retaining another game callback.
            entry->local_state = lobby::quarantined;
            pending->second.next_retry =
                std::chrono::steady_clock::now() + quarantine_retry_interval;
            quarantined_join_cleanups_[pending->second.request.lobby_id] = pending->second;
        }
    }
    erase_pending_join_ack(pending->second.request.lobby_id,
                           pending->second.local_membership_epoch,
                           pending->second.request.incarnation);
    common_completion_prefix* prefix = result.get_callback<common_completion_prefix>();
    prefix->result_code = EOS_EResult::EOS_TimedOut;
    result.set_done(true);
}

void sdk_lobby::complete_hidden_join_terminal(const std::string& lobby_id,
                                              u64 local_membership_epoch,
                                              u64 incarnation) {
    for (std::map<frame_result*, pending_join>::iterator pending = pending_joins_.begin();
         pending != pending_joins_.end(); ++pending) {
        if (pending->first->done() || pending->second.request.lobby_id != lobby_id ||
            pending->second.local_membership_epoch != local_membership_epoch ||
            pending->second.request.incarnation != incarnation) {
            continue;
        }
        const bool cleanup_started = pending->second.cleaning_after_ack_timeout;
        erase_pending_join_ack(lobby_id, pending->second.local_membership_epoch, incarnation);
        pending->second.awaiting_ack = false;
        pending->second.cleaning_after_ack_timeout = false;
        common_completion_prefix* prefix =
            pending->first->get_callback<common_completion_prefix>();
        // A terminal that overtakes the hidden admission is an ordinary pre-commit NotFound.
        // Once ACK uncertainty has already crossed into cleanup, however, preserve the bounded
        // TimedOut verdict: the terminal is authenticated removal proof, not a retroactive change
        // to the operation phase the caller already waited through.
        prefix->result_code = cleanup_started
                                  ? EOS_EResult::EOS_TimedOut
                                  : EOS_EResult::EOS_NotFound;
        pending->first->set_done(true);
    }
}

bool sdk_lobby::complete_hidden_join_if_proven(frame_result& result,
                                               pending_join& pending,
                                               lobby& entry) {
    if (result.done() || !pending.admission_confirmed ||
        entry.local_state != lobby::admitting ||
        entry.local_membership_epoch != pending.local_membership_epoch ||
        entry.infos.lobby_id != pending.request.lobby_id ||
        entry.infos.incarnation != pending.request.incarnation ||
        find_member_const(entry.infos.members, settings_.product_user_id()) == 0 ||
        !authority_available(entry)) {
        return false;
    }
    if (pending.cleaning_after_ack_timeout &&
        pending.cleanup_contacted_authorities.count(entry.infos.owner_id) != 0) {
        // This current authority may still accept an in-flight cleanup Leave for the exact member.
        // Wait for its authenticated response or for a signed owner transition away from it rather
        // than publishing Success for a seat that can disappear immediately afterward.
        return false;
    }

    erase_pending_join_ack(entry.infos.lobby_id, pending.local_membership_epoch,
                           pending.request.incarnation);
    pending.awaiting_ack = false;
    pending.cleaning_after_ack_timeout = false;
    entry.local_state = entry.infos.owner_id == settings_.product_user_id()
                            ? lobby::hosting
                            : lobby::joined;
    if (entry.local_state == lobby::hosting) {
        entry.host_tenure_start_revision = entry.infos.revision;
    }
    entry.suppress_notifications_until_join_callback = true;
    fire_member_status(callbacks_, this, entry.infos.lobby_id,
                       settings_.product_user_id(),
                       EOS_ELobbyMemberStatus::EOS_LMS_JOINED, true);
    common_completion_prefix* prefix = result.get_callback<common_completion_prefix>();
    prefix->result_code = EOS_EResult::EOS_Success;
    result.set_done(true);
    return true;
}

void sdk_lobby::mark_hidden_join_admission_confirmed(const lobby& entry) {
    for (std::map<frame_result*, pending_join>::iterator join = pending_joins_.begin();
         join != pending_joins_.end(); ++join) {
        pending_join& pending = join->second;
        if (!join->first->done() &&
            pending.request.lobby_id == entry.infos.lobby_id &&
            pending.request.incarnation == entry.infos.incarnation &&
            pending.local_membership_epoch == entry.local_membership_epoch) {
            pending.admission_confirmed = true;
        }
    }
}

void sdk_lobby::reconsider_hidden_join_after_authority_available(lobby& entry) {
    const bool available = authority_available(entry);
    for (std::map<frame_result*, pending_join>::iterator join = pending_joins_.begin();
         join != pending_joins_.end(); ++join) {
        pending_join& pending = join->second;
        if (join->first->done() || pending.request.lobby_id != entry.infos.lobby_id ||
            pending.request.incarnation != entry.infos.incarnation ||
            pending.local_membership_epoch != entry.local_membership_epoch) {
            continue;
        }
        // A validated owner transition containing this exact hidden membership proves that the
        // original authority committed its provisional seat. Keep that fact sticky across later
        // owner cycles, just like the request-bound ACK echo.
        if (entry.infos.owner_id != pending.target_authority) {
            pending.admission_confirmed = true;
        }
        if (!available) {
            continue;
        }
        if (complete_hidden_join_if_proven(*join->first, pending, entry)) {
            break;
        }
        if (pending.cleaning_after_ack_timeout &&
            pending.cleanup_target_authority == entry.infos.owner_id) {
            send_pending_join_cleanup(pending);
        }
    }
}

void sdk_lobby::complete_pending_join(frame_result& result, EOS_EResult code,
                                      const lobby_infos* authoritative,
                                      const std::string& authority) {
    std::map<frame_result*, pending_join>::iterator pending = pending_joins_.find(&result);
    if (pending == pending_joins_.end() || result.done()) {
        return;
    }
    lobby* entry = find_lobby(pending->second.request.lobby_id);
    if (code == EOS_EResult::EOS_Success) {
        if (authoritative == 0 || authority != pending->second.target_authority || entry == 0 ||
            entry->local_membership_epoch != pending->second.local_membership_epoch ||
            entry->local_state != lobby::joining ||
            !validate_network_lobby(*authoritative, false) ||
            authoritative->lobby_id != pending->second.request.lobby_id ||
            authoritative->incarnation != pending->second.request.incarnation ||
            find_member_const(authoritative->members, settings_.product_user_id()) == 0) {
            return;
        }
        if (authoritative->revision < entry->infos.revision) {
            return;
        }
        if (!pending->second.request.by_id &&
            authoritative->revision == entry->infos.revision &&
            !same_wire_lobby_snapshot(entry->infos,
                                      public_search_summary(*authoritative))) {
            // JoinLobby is bound to an authenticated details/search summary. Same-revision changes
            // to any summary-visible field (especially OwnerUserId) are equivocation, not a later
            // admission; accepting one could skip the original authority's request-bound ACK.
            return;
        }
        if (!accept_direct_authority_snapshot_ordering(*entry, *authoritative, authority)) {
            return;
        }
        // Install the authenticated snapshot into a hidden pre-commit state. No synchronous Lobby
        // API or notification may expose it until the request-bound ACK echo or a signed handoff
        // proves that the authority committed this exact membership.
        entry->infos = *authoritative;
        entry->local_state = lobby::admitting;
        if (authoritative->owner_id != authority) {
            mark_hidden_join_admission_confirmed(*entry);
        }
        // Every successfully installed hidden admission publishes exactly one LobbyUpdate after
        // its eventual Join callback, including recovery through overflow, handoff, or reconnect.
        pending->second.notify_join_lobby_update = true;
        lobby_destroy terminal;
        const bool terminated = drain_deferred_authority_records(*entry, terminal);
        if (terminated) {
            lobbies_.erase(pending->second.request.lobby_id);
            common_completion_prefix* prefix = result.get_callback<common_completion_prefix>();
            prefix->result_code = EOS_EResult::EOS_NotFound;
            result.set_done(true);
            return;
        }
        reconsider_hidden_join_after_authority_available(*entry);
        if (result.done()) {
            return;
        }
        if (!authority_available(*entry)) {
            // A retained handoff may select an owner whose disconnect was already delivered. Do
            // not publish an authority-less membership that can never receive a later disconnect;
            // keep the exact admission hidden and enter the proof-seeking cleanup path.
            if (prepare_join_cleanup(pending->second)) {
                send_pending_join_cleanup(pending->second);
            }
            return;
        }
        // The host keeps this seat provisional until it learns that this exact request-bound
        // success was installed. Keep the game callback pending until the host echoes the ACK, so
        // EOS_Success means both endpoints agree that the seat is committed.
        // Every hidden admission suppresses snapshot notifications until its game Join callback.
        // Publish one update afterward even when a newer retained authority snapshot overtook the
        // base response; otherwise that newer state would become visible with no notification.
        if (entry->infos.owner_id == authority) {
            pending_join_ack acknowledgement;
            acknowledgement.ack.request_id = pending->second.request.request_id;
            acknowledgement.ack.lobby_id = pending->second.request.lobby_id;
            acknowledgement.ack.incarnation = pending->second.request.incarnation;
            acknowledgement.target_authority = authority;
            acknowledgement.local_membership_epoch = entry->local_membership_epoch;
            const std::chrono::steady_clock::time_point now =
                std::chrono::steady_clock::now();
            acknowledgement.next_retry = now;
            acknowledgement.deadline = now + join_ack_timeout;
            pending->second.awaiting_ack = true;
            pending->second.deadline = acknowledgement.deadline;
            pending_join_acks_[acknowledgement.ack.lobby_id] = acknowledgement;
            send_pending_join_ack(acknowledgement.ack.lobby_id);
        }
        return;
    } else if (entry != 0 &&
               entry->local_membership_epoch == pending->second.local_membership_epoch &&
               (entry->local_state == lobby::joining ||
                (entry->local_state == lobby::admitting &&
                 entry->infos.incarnation == pending->second.request.incarnation))) {
        // JoinLobbyById learns the real incarnation only after its probe. The hidden joining
        // placeholder still carries its initial value, so an authenticated post-probe failure must
        // retire it by operation epoch rather than by that deliberately provisional incarnation.
        lobbies_.erase(pending->second.request.lobby_id);
    }
    common_completion_prefix* prefix = result.get_callback<common_completion_prefix>();
    prefix->result_code = code;
    result.set_done(true);
}

void sdk_lobby::advance_join_probe(frame_result& result, bool timed_out) {
    std::map<frame_result*, pending_join>::iterator pending = pending_joins_.find(&result);
    if (pending == pending_joins_.end() || !pending->second.probing_by_id || result.done()) {
        return;
    }
    if (pending->second.eligible_incarnations.empty()) {
        const bool missing = !pending->second.awaiting_probe_peers.empty();
        complete_pending_join(result,
                              (timed_out && missing) ? EOS_EResult::EOS_TimedOut
                                                     : pending->second.best_error,
                              0, std::string());
        return;
    }
    // Duplicate explicit lobby IDs resolve to the first eligible peer in lexical order.
    const auto& selected = *pending->second.eligible_incarnations.begin();
    pending->second.target_authority = selected.first;
    pending->second.request.incarnation = selected.second;
    pending->second.probing_by_id = false;
    pending->second.awaiting_probe_peers.clear();
    pending->second.eligible_incarnations.clear();
    const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
    pending->second.deadline = now + join_timeout;
    pending->second.next_retry = now;
    send_pending_join(pending->second);
}

void sdk_lobby::bound_join_cache_for_peer(const std::string& peer) {
    std::size_t peer_entries = 0;
    for (auto it = join_response_cache_.lower_bound(join_cache_key(peer, 0));
         it != join_response_cache_.end() && it->first.first == peer; ++it) {
        ++peer_entries;
    }
    while ((!join_response_order_.empty() &&
            join_response_cache_.size() >= max_join_cache_entries) ||
           peer_entries >= max_join_cache_entries_per_peer) {
        std::deque<join_cache_key>::iterator victim = join_response_order_.begin();
        if (peer_entries >= max_join_cache_entries_per_peer) {
            victim = std::find_if(join_response_order_.begin(), join_response_order_.end(),
                                  [&peer](const join_cache_key& key) {
                                      return key.first == peer;
                                  });
        }
        if (victim == join_response_order_.end()) {
            break;
        }
        if (victim->first == peer) {
            peer_entries--;
        }
        join_response_cache_.erase(*victim);
        join_response_order_.erase(victim);
    }
}

bool sdk_lobby::request_id_stale(const std::string& peer, u64 request_id) const {
    std::map<std::string, request_replay_window>::const_iterator state =
        request_replay_windows_.find(peer);
    if (state == request_replay_windows_.end()) {
        return false;
    }
    if (state->second.accepted_request_ids.count(request_id) != 0) {
        return true;
    }
    return request_id <= state->second.high_watermark &&
           state->second.high_watermark - request_id >= max_request_replay_window;
}

bool sdk_lobby::reserve_request_id(const std::string& peer, u64 request_id) {
    if (request_id_stale(peer, request_id)) {
        return false;
    }
    request_replay_window& state = request_replay_windows_[peer];
    state.high_watermark = std::max(state.high_watermark, request_id);
    state.accepted_request_ids.insert(request_id);
    std::set<u64>::iterator accepted = state.accepted_request_ids.begin();
    while (accepted != state.accepted_request_ids.end() &&
           *accepted <= state.high_watermark &&
           state.high_watermark - *accepted >= max_request_replay_window) {
        state.accepted_request_ids.erase(accepted++);
    }
    return true;
}

void sdk_lobby::refresh_cached_join_verdicts(const lobby& entry, bool terminal) {
    lobby_infos snapshot;
    for (std::map<join_cache_key, join_cache_entry>::iterator cached =
             join_response_cache_.begin();
         cached != join_response_cache_.end(); ++cached) {
        lobby_join_response& response = cached->second.response;
        if (response.reason != static_cast<i32>(EOS_EResult::EOS_Success) ||
            response.lobby_id != entry.infos.lobby_id ||
            response.infos.incarnation != entry.infos.incarnation) {
            continue;
        }
        if (terminal || find_member_const(entry.infos.members, cached->first.first) == 0) {
            response.reason = static_cast<i32>(EOS_EResult::EOS_NotFound);
            response.has_infos = false;
            response.infos = lobby_infos();
        } else {
            if (snapshot.lobby_id.empty()) {
                snapshot = public_network_snapshot(entry.infos);
            }
            response.has_infos = true;
            response.infos = snapshot;
        }
    }
}

bool sdk_lobby::has_provisional_join(const lobby& entry) const {
    for (std::map<join_cache_key, provisional_join>::const_iterator pending =
             provisional_joins_.begin();
         pending != provisional_joins_.end(); ++pending) {
        if (pending->second.lobby_id == entry.infos.lobby_id &&
            pending->second.incarnation == entry.infos.incarnation) {
            return true;
        }
    }
    return false;
}

void sdk_lobby::erase_provisional_join(const std::string& peer, const std::string& lobby_id,
                                       u64 incarnation) {
    std::map<join_cache_key, provisional_join>::iterator pending = provisional_joins_.begin();
    while (pending != provisional_joins_.end()) {
        if (pending->first.first == peer && pending->second.lobby_id == lobby_id &&
            pending->second.incarnation == incarnation) {
            provisional_joins_.erase(pending++);
        } else {
            ++pending;
        }
    }
}

void sdk_lobby::confirm_provisional_join(const std::string& peer,
                                         const std::string& lobby_id, u64 incarnation,
                                         u64 member_revision) {
    std::map<join_cache_key, provisional_join>::iterator pending = provisional_joins_.begin();
    while (pending != provisional_joins_.end()) {
        if (pending->first.first == peer && pending->second.lobby_id == lobby_id &&
            pending->second.incarnation == incarnation &&
            pending->second.member_revision == member_revision) {
            provisional_joins_.erase(pending++);
        } else {
            ++pending;
        }
    }
}

void sdk_lobby::reap_provisional_joins(std::chrono::steady_clock::time_point now, bool force) {
    typedef std::pair<join_cache_key, provisional_join> expired_join;
    std::vector<expired_join> expired;
    std::map<join_cache_key, provisional_join>::iterator pending = provisional_joins_.begin();
    while (pending != provisional_joins_.end()) {
        if (force || now > pending->second.deadline) {
            expired.push_back(*pending);
            provisional_joins_.erase(pending++);
        } else {
            ++pending;
        }
    }

    for (std::size_t i = 0; i < expired.size(); ++i) {
        const std::string& peer = expired[i].first.first;
        const provisional_join& admission = expired[i].second;
        lobby* entry = find_lobby(admission.lobby_id);
        if (entry == 0 || entry->local_state != lobby::hosting ||
            entry->infos.incarnation != admission.incarnation) {
            continue;
        }
        lobby_member* member = find_member(entry->infos, peer);
        if (member == 0 || member->revision != admission.member_revision) {
            continue;
        }
        for (std::size_t member_index = 0; member_index < entry->infos.members.size();
             ++member_index) {
            if (entry->infos.members[member_index].user_id == peer) {
                entry->infos.members.erase(entry->infos.members.begin() + member_index);
                break;
            }
        }
        entry->infos.available_slots = open_slots_of(entry->infos);
        ++entry->infos.revision;
        refresh_cached_join_verdicts(*entry, false);

        lobby_destroy notice;
        notice.lobby_id = admission.lobby_id;
        notice.incarnation = admission.incarnation;
        notice.revision = entry->infos.revision;
        notice.reason = static_cast<i32>(EOS_ELobbyMemberStatus::EOS_LMS_KICKED);
        byte_writer terminal;
        serialize(terminal, notice);
        publish_to(peer, message_type::lobby_destroy, terminal,
                   notice.lobby_id, notice.incarnation, notice.revision);
        broadcast_lobby(*entry);
        fire_member_status(callbacks_, this, admission.lobby_id, peer,
                           EOS_ELobbyMemberStatus::EOS_LMS_DISCONNECTED);
        // RoR2 subscribes to LobbyUpdateReceived, but not the more specific member-status
        // notification. Mirror authoritative roster mutations through the generic update
        // channel so its retained local details handle is refreshed on a later Tick.
        fire_lobby_update(callbacks_, this, admission.lobby_id);
    }
}

void sdk_lobby::send_pending_mutation(pending_mutation& pending) {
    net_envelope envelope;
    envelope.type_tag = static_cast<u16>(pending.request_type);
    envelope.source_id = settings_.product_user_id();
    envelope.dest_id = pending.target_authority;
    envelope.game_id = settings_.product_id();
    envelope.payload = pending.request_payload;
    network_.send(envelope);
    pending.next_retry = std::chrono::steady_clock::now() + retry_interval;
}

void sdk_lobby::begin_remote_leave(lobby& entry, callback_type_id type, std::size_t info_size,
                                   completion_delegate delegate, void* client_data) {
    lobby_member* self = find_member(entry.infos, settings_.product_user_id());
    if (self == 0 || self->revision == 0) {
        deliver_id(type, info_size, delegate, client_data, EOS_EResult::EOS_NotFound,
                   entry.infos.lobby_id);
        return;
    }
    lobby_leave_request request;
    request.request_id = allocate_request_id();
    request.lobby_id = entry.infos.lobby_id;
    request.incarnation = entry.infos.incarnation;
    request.expected_lobby_revision = entry.infos.revision;
    request.expected_member_revision = self->revision;
    byte_writer writer;
    serialize(writer, request);

    std::unique_ptr<frame_result> result(new frame_result());
    void* payload = result->create_callback(type, info_size, delegate);
    common_completion_prefix* prefix = static_cast<common_completion_prefix*>(payload);
    prefix->client_data = client_data;
    char** id_field = reinterpret_cast<char**>(static_cast<char*>(payload) +
                                               sizeof(common_completion_prefix));
    *id_field = const_cast<char*>(duplicate(entry.infos.lobby_id));

    pending_mutation pending;
    pending.kind = pending_mutation::leaving;
    pending.request_id = request.request_id;
    pending.local_membership_epoch = entry.local_membership_epoch;
    pending.lobby_id = request.lobby_id;
    pending.target_authority = entry.infos.owner_id;
    pending.request_type = message_type::lobby_leave;
    pending.request_payload = writer.data();
    const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
    pending.next_retry = now;
    pending.deadline = now + mutation_timeout;
    frame_result* const pending_result = result.get();
    pending_mutations_[pending_result] = pending;
    if (!callbacks_.add_callback(this, std::move(result))) {
        return;
    }
    std::map<frame_result*, pending_mutation>::iterator retained =
        pending_mutations_.find(pending_result);
    if (retained != pending_mutations_.end()) {
        send_pending_mutation(retained->second);
    }
}

bool sdk_lobby::valid_authoritative_snapshot_transition(
    const lobby& entry, const lobby_infos& infos, const std::string& authority,
    bool allow_equal, bool require_local_member) const {
    if (!validate_network_lobby(infos, false) || infos.lobby_id != entry.infos.lobby_id ||
        infos.incarnation != entry.infos.incarnation ||
        entry.infos.owner_id != authority ||
        (require_local_member &&
         find_member_const(infos.members, settings_.product_user_id()) == 0) ||
        infos.revision < entry.infos.revision ||
        (!allow_equal && infos.revision == entry.infos.revision)) {
        return false;
    }
    for (std::size_t i = 0; i < infos.members.size(); ++i) {
        const lobby_member* previous =
            find_member_const(entry.infos.members, infos.members[i].user_id);
        if (previous == 0) {
            continue;
        }
        const bool record_changed = previous->platform != infos.members[i].platform ||
                                    !same_member_attributes(*previous, infos.members[i]);
        if (infos.members[i].revision < previous->revision ||
            (record_changed && infos.members[i].revision <= previous->revision)) {
            return false;
        }
    }
    return true;
}

bool sdk_lobby::install_authoritative_snapshot(lobby& entry, const lobby_infos& infos,
                                               const std::string& authority,
                                               bool allow_equal) {
    if (!valid_authoritative_snapshot_transition(entry, infos, authority, allow_equal,
                                                 true)) {
        return false;
    }
    if (infos.revision == entry.infos.revision) {
        // Equal revisions are idempotent replay only. Accepting changed content here would let an
        // authenticated but contradictory response claim that a handoff was installed even though
        // the local snapshot (correctly) remains unchanged.
        if (!same_wire_lobby_snapshot(entry.infos, infos)) {
            return false;
        }
        return accept_direct_authority_snapshot_ordering(entry, infos, authority);
    }
    if (!accept_direct_authority_snapshot_ordering(entry, infos, authority)) {
        return false;
    }

    const lobby_infos previous = entry.infos;
    const lobby::local_state_kind previous_local_state = entry.local_state;
    const bool preserve_hidden_state = previous_local_state == lobby::quarantined ||
                                       previous_local_state == lobby::admitting;
    const bool suppress_notifications =
        preserve_hidden_state || entry.suppress_notifications_until_join_callback;
    entry.infos = infos;
    entry.local_state = preserve_hidden_state
                            ? previous_local_state
                            : ((infos.owner_id == settings_.product_user_id()) ? lobby::hosting
                                                                              : lobby::joined);
    if (!preserve_hidden_state && entry.local_state == lobby::hosting &&
        previous_local_state != lobby::hosting) {
        entry.host_tenure_start_revision = infos.revision;
    }
    if (preserve_hidden_state && infos.owner_id != previous.owner_id) {
        mark_hidden_join_admission_confirmed(entry);
    }
    // This snapshot has passed all semantic and monotonic validation while its sender was the
    // current authority. If it is newer than every discarded future-owner candidate, it is the
    // unambiguous proof required to retire that source's overflow marker.
    resolve_deferred_authority_snapshot_overflow(entry, authority, infos.revision);

    // Visibility transitions can arrive as an authoritative broadcast before the matching
    // mutation response. A key is present in exactly one visibility store, so the public snapshot
    // immediately dominates any retained process-local PRIVATE copy.
    for (std::size_t i = 0; i < entry.infos.attributes.size(); ++i) {
        remove_attribute(entry.private_lobby_attributes, entry.infos.attributes[i].key);
    }
    const lobby_member* local_member = find_member_const(entry.infos.members, entry.local_user);
    if (local_member != 0) {
        for (std::size_t i = 0; i < local_member->attributes.size(); ++i) {
            remove_attribute(entry.private_member_attributes, local_member->attributes[i].key);
        }
    }

    if (!suppress_notifications) {
        for (std::size_t i = 0; i < infos.members.size(); ++i) {
            const lobby_member* was =
                find_member_const(previous.members, infos.members[i].user_id);
            if (was == 0) {
                fire_member_status(callbacks_, this, infos.lobby_id, infos.members[i].user_id,
                                   EOS_ELobbyMemberStatus::EOS_LMS_JOINED);
            } else if (!same_member_attributes(*was, infos.members[i])) {
                fire_member_update(callbacks_, this, infos.lobby_id, infos.members[i].user_id);
            }
        }
        for (std::size_t i = 0; i < previous.members.size(); ++i) {
            if (find_member_const(infos.members, previous.members[i].user_id) == 0) {
                fire_member_status(callbacks_, this, infos.lobby_id,
                                   previous.members[i].user_id,
                                   EOS_ELobbyMemberStatus::EOS_LMS_LEFT);
            }
        }
        if (!infos.owner_id.empty() && infos.owner_id != previous.owner_id) {
            fire_member_status(callbacks_, this, infos.lobby_id, infos.owner_id,
                               EOS_ELobbyMemberStatus::EOS_LMS_PROMOTED);
        }
        fire_lobby_update(callbacks_, this, infos.lobby_id);
    }
    return true;
}

u64 sdk_lobby::deferred_authority_snapshot_high_watermark(
    const lobby& entry, const std::string& source) const {
    u64 high = 0;
    std::map<std::string, std::map<u64, lobby_infos> >::const_iterator retained =
        entry.deferred_authority_snapshots.find(source);
    if (retained != entry.deferred_authority_snapshots.end() &&
        !retained->second.empty()) {
        high = retained->second.rbegin()->first;
    }
    std::map<std::string, u64>::const_iterator overflow =
        entry.deferred_authority_snapshot_overflow_revisions.find(source);
    if (overflow != entry.deferred_authority_snapshot_overflow_revisions.end()) {
        high = std::max(high, overflow->second);
    }
    return high;
}

bool sdk_lobby::resolve_deferred_authority_snapshot_overflow(
    lobby& entry, const std::string& source, u64 authoritative_revision) {
    std::map<std::string, u64>::iterator overflow =
        entry.deferred_authority_snapshot_overflow_revisions.find(source);
    if (overflow == entry.deferred_authority_snapshot_overflow_revisions.end() ||
        authoritative_revision <= deferred_authority_snapshot_high_watermark(entry, source)) {
        return false;
    }
    entry.deferred_authority_snapshots.erase(source);
    entry.deferred_authority_snapshot_overflow_revisions.erase(overflow);
    return true;
}

bool sdk_lobby::accept_direct_authority_snapshot_ordering(
    lobby& entry, const lobby_infos& infos, const std::string& authority) {
    std::map<std::string, std::map<u64, lobby_infos> >::iterator source_candidates =
        entry.deferred_authority_snapshots.find(authority);
    if (source_candidates != entry.deferred_authority_snapshots.end()) {
        std::map<u64, lobby_infos>::const_iterator same_revision =
            source_candidates->second.find(infos.revision);
        if (same_revision != source_candidates->second.end() &&
            !same_wire_lobby_snapshot(same_revision->second, infos)) {
            // Authenticated content disagreement at one revision is ambiguity, not a replay.
            entry.deferred_authority_snapshot_overflow_revisions[authority] =
                std::max(deferred_authority_snapshot_high_watermark(entry, authority),
                         infos.revision);
        }
    }

    const u64 snapshot_high_watermark =
        deferred_authority_snapshot_high_watermark(entry, authority);
    const bool source_overflow =
        entry.deferred_authority_snapshot_overflow_revisions.count(authority) != 0;
    if (source_overflow && infos.revision <= snapshot_high_watermark) {
        return false;
    }

    const bool changes_owner = infos.owner_id != authority;
    std::map<std::string, lobby_destroy>::iterator retained_terminal =
        entry.deferred_authority_terminals.find(authority);
    const bool matching_terminal =
        retained_terminal != entry.deferred_authority_terminals.end() &&
        retained_terminal->second.incarnation == infos.incarnation;
    if (changes_owner &&
        (infos.revision < snapshot_high_watermark ||
         (matching_terminal && retained_terminal->second.revision > infos.revision))) {
        // Switching away from the signing source would strand a newer authenticated record.
        return false;
    }

    resolve_deferred_authority_snapshot_overflow(entry, authority, infos.revision);
    if (changes_owner) {
        // Every retained source record is now dominated (equal-revision snapshots win the drain's
        // established tie policy). Retire them before the source ceases to be current authority.
        entry.deferred_authority_snapshots.erase(authority);
        if (matching_terminal && retained_terminal->second.revision <= infos.revision) {
            entry.deferred_authority_terminals.erase(retained_terminal);
        }
    }
    return true;
}

bool sdk_lobby::accept_authoritative_absence_snapshot(
    lobby& entry, const lobby_infos& infos, const std::string& authority) {
    if (find_member_const(infos.members, settings_.product_user_id()) != 0 ||
        !valid_authoritative_snapshot_transition(entry, infos, authority, false, false)) {
        return false;
    }
    std::map<std::string, u64>::const_iterator overflow =
        entry.deferred_authority_snapshot_overflow_revisions.find(authority);
    if (overflow != entry.deferred_authority_snapshot_overflow_revisions.end() &&
        infos.revision <= deferred_authority_snapshot_high_watermark(entry, authority)) {
        return false;
    }
    // A semantically valid signed roster that omits us is terminal authority proof. When it also
    // dominates every discarded candidate, it resolves the overflow before the caller retires the
    // hidden or visible membership.
    resolve_deferred_authority_snapshot_overflow(entry, authority, infos.revision);
    return true;
}

void sdk_lobby::retain_deferred_authority_snapshot(lobby& entry,
                                                    const std::string& source,
                                                    const lobby_infos& infos) {
    std::map<u64, lobby_infos>& retained =
        entry.deferred_authority_snapshots[source];
    std::map<u64, lobby_infos>::iterator same_revision = retained.find(infos.revision);
    if (same_revision != retained.end()) {
        if (!same_wire_lobby_snapshot(same_revision->second, infos)) {
            entry.deferred_authority_snapshot_overflow_revisions[source] =
                std::max(deferred_authority_snapshot_high_watermark(entry, source),
                         infos.revision);
        }
        return;
    }
    if (retained.size() >= max_deferred_authority_snapshots_per_source) {
        entry.deferred_authority_snapshot_overflow_revisions[source] =
            std::max(deferred_authority_snapshot_high_watermark(entry, source),
                     infos.revision);
        return;
    }
    retained[infos.revision] = infos;
}

bool sdk_lobby::drain_deferred_authority_records(lobby& entry, lobby_destroy& terminal) {
    for (;;) {
        const std::string authority = entry.infos.owner_id;
        std::map<std::string, u64>::iterator overflow =
            entry.deferred_authority_snapshot_overflow_revisions.find(authority);
        if (overflow != entry.deferred_authority_snapshot_overflow_revisions.end()) {
            // Candidate history from this future owner overflowed before its authority was known.
            // A retained terminal beyond every discarded candidate is an unambiguous direct proof
            // once the predecessor chain names this source, even if the terminal arrived first.
            std::map<std::string, lobby_destroy>::iterator retained_terminal =
                entry.deferred_authority_terminals.find(authority);
            if (retained_terminal != entry.deferred_authority_terminals.end() &&
                retained_terminal->second.incarnation == entry.infos.incarnation &&
                retained_terminal->second.revision > entry.infos.revision &&
                retained_terminal->second.revision >
                    deferred_authority_snapshot_high_watermark(entry, authority)) {
                terminal = retained_terminal->second;
                entry.deferred_authority_terminals.erase(retained_terminal);
                entry.deferred_authority_snapshots.erase(authority);
                entry.deferred_authority_snapshot_overflow_revisions.erase(overflow);
                return true;
            }
            // Do not guess which discarded snapshot branch was valid. A later semantically
            // accepted directly-authoritative snapshot (or newer terminal) is required.
            return false;
        }

        std::map<std::string, std::map<u64, lobby_infos> >::iterator source_snapshots =
            entry.deferred_authority_snapshots.find(authority);
        if (source_snapshots != entry.deferred_authority_snapshots.end()) {
            std::map<u64, lobby_infos>::iterator candidate =
                source_snapshots->second.begin();
            while (candidate != source_snapshots->second.end()) {
                if (candidate->second.incarnation != entry.infos.incarnation ||
                    candidate->first <= entry.infos.revision) {
                    source_snapshots->second.erase(candidate++);
                } else {
                    ++candidate;
                }
            }
            if (source_snapshots->second.empty()) {
                entry.deferred_authority_snapshots.erase(source_snapshots);
                source_snapshots = entry.deferred_authority_snapshots.end();
            }
        }
        std::map<std::string, lobby_destroy>::iterator terminal_it =
            entry.deferred_authority_terminals.find(authority);

        const bool snapshot_ready =
            source_snapshots != entry.deferred_authority_snapshots.end();
        std::map<u64, lobby_infos>::iterator snapshot;
        if (snapshot_ready) {
            snapshot = source_snapshots->second.end();
            --snapshot;
        }
        const bool terminal_ready =
            terminal_it != entry.deferred_authority_terminals.end() &&
            terminal_it->second.incarnation == entry.infos.incarnation &&
            terminal_it->second.revision > entry.infos.revision;

        if (!terminal_ready && terminal_it != entry.deferred_authority_terminals.end()) {
            entry.deferred_authority_terminals.erase(terminal_it);
            terminal_it = entry.deferred_authority_terminals.end();
        }
        if (terminal_ready &&
            (!snapshot_ready || terminal_it->second.revision > snapshot->first)) {
            terminal = terminal_it->second;
            entry.deferred_authority_terminals.erase(terminal_it);
            return true;
        }

        if (snapshot_ready) {
            const lobby_infos next = snapshot->second;
            source_snapshots->second.erase(snapshot);
            if (source_snapshots->second.empty()) {
                entry.deferred_authority_snapshots.erase(source_snapshots);
            }
            if (find_member_const(next.members, settings_.product_user_id()) == 0) {
                // A signed roster from the authority that the predecessor chain has now selected
                // is portable absence proof even when it arrived before that handoff. Validate
                // every surviving member transition first; omission of the local member is the
                // only relaxation from an installable snapshot.
                if (!accept_authoritative_absence_snapshot(entry, next, authority)) {
                    continue;
                }
                terminal.lobby_id = next.lobby_id;
                terminal.incarnation = next.incarnation;
                terminal.revision = next.revision;
                terminal.reason = static_cast<i32>(EOS_ELobbyMemberStatus::EOS_LMS_KICKED);
                return true;
            }
            if (!install_authoritative_snapshot(entry, next, authority, false)) {
                // The record was authenticated but failed monotonic/member validation. Drop it
                // rather than let one malformed future-owner record suppress a retained terminal
                // or disconnect proof from that same authority.
                continue;
            }
            // install_authoritative_snapshot may name a new owner. Loop before considering a
            // disconnect so an already-authenticated record from that owner wins over later EOF.
            continue;
        }

        if (entry.infos.owner_id != settings_.product_user_id() &&
            connected_peers_.count(entry.infos.owner_id) == 0) {
            if (entry.local_state == lobby::admitting ||
                entry.local_state == lobby::quarantined) {
                return false;
            }
            terminal.lobby_id = entry.infos.lobby_id;
            terminal.incarnation = entry.infos.incarnation;
            terminal.revision = entry.infos.revision + 1;
            terminal.reason = static_cast<i32>(EOS_ELobbyMemberStatus::EOS_LMS_CLOSED);
            return true;
        }
        return false;
    }
}

void sdk_lobby::prune_private_member_watermarks() {
    for (std::map<std::string, lobby>::iterator lobby_it = lobbies_.begin();
         lobby_it != lobbies_.end(); ++lobby_it) {
        lobby& entry = lobby_it->second;
        std::map<std::string, u64>::iterator committed =
            entry.private_member_committed_request_ids.begin();
        while (committed != entry.private_member_committed_request_ids.end()) {
            bool older_pending = false;
            for (std::map<frame_result*, pending_mutation>::const_iterator pending =
                     pending_mutations_.begin();
                 pending != pending_mutations_.end(); ++pending) {
                if (pending->first->done() || pending->second.kind != pending_mutation::updating ||
                    pending->second.lobby_id != entry.infos.lobby_id ||
                    pending->second.local_membership_epoch != entry.local_membership_epoch ||
                    pending->second.request_id >= committed->second) {
                    continue;
                }
                if (std::find(pending->second.private_member_deleted.begin(),
                              pending->second.private_member_deleted.end(), committed->first) !=
                    pending->second.private_member_deleted.end()) {
                    older_pending = true;
                    break;
                }
                for (std::size_t i = 0; i < pending->second.private_member_set.size(); ++i) {
                    if (pending->second.private_member_set[i].key == committed->first) {
                        older_pending = true;
                        break;
                    }
                }
                if (older_pending) {
                    break;
                }
            }
            if (older_pending) {
                ++committed;
            } else {
                entry.private_member_committed_request_ids.erase(committed++);
            }
        }
    }
}

void sdk_lobby::complete_pending_mutation(frame_result& result, EOS_EResult code,
                                          const lobby_infos* authoritative,
                                          const std::string& authority) {
    std::map<frame_result*, pending_mutation>::iterator pending =
        pending_mutations_.find(&result);
    if (pending == pending_mutations_.end() || result.done() ||
        pending->second.target_authority != authority) {
        return;
    }
    lobby* entry = find_lobby(pending->second.lobby_id);
    if (entry == 0 || entry->local_membership_epoch != pending->second.local_membership_epoch) {
        // The authenticated response belongs to a membership that has already left or been
        // replaced under the same LobbyId. Complete that old call without applying its snapshot or
        // PRIVATE deltas to the new membership.
        common_completion_prefix* prefix = result.get_callback<common_completion_prefix>();
        prefix->result_code = code;
        result.set_done(true);
        return;
    }
    if (pending->second.kind == pending_mutation::updating) {
        if (code == EOS_EResult::EOS_Success) {
            if (entry == 0 || authoritative == 0 ||
                !validate_network_lobby(*authoritative, false) ||
                authoritative->lobby_id != pending->second.lobby_id ||
                authoritative->incarnation != entry->infos.incarnation ||
                authoritative->owner_id != authority ||
                find_member_const(authoritative->members, settings_.product_user_id()) == 0) {
                return;
            }
            // A retry may recover the cached acceptance after a newer authenticated broadcast has
            // already arrived. That older response still completes the call, but never rolls the
            // installed state back.
            if (entry->infos.owner_id == authority) {
                if (authoritative->revision >= entry->infos.revision &&
                    !install_authoritative_snapshot(*entry, *authoritative, authority, true)) {
                    return;
                }
            } else if (authoritative->revision > entry->infos.revision) {
                // A response from the former authority may finish after a newer signed handoff.
                // It may complete its exact request, but it cannot outrank that authority chain.
                return;
            }
            // Private effects become visible only after a valid response from the authority that
            // received this exact request. A later successful request for the same key dominates
            // an older response that happens to arrive afterward.
            for (std::size_t i = 0;
                 i < pending->second.private_member_deleted.size(); ++i) {
                const std::string& key = pending->second.private_member_deleted[i];
                std::map<std::string, u64>::iterator committed =
                    entry->private_member_committed_request_ids.find(key);
                if (committed == entry->private_member_committed_request_ids.end() ||
                    committed->second <= pending->second.request_id) {
                    remove_attribute(entry->private_member_attributes, key);
                    entry->private_member_committed_request_ids[key] =
                        pending->second.request_id;
                }
            }
            for (std::size_t i = 0; i < pending->second.private_member_set.size(); ++i) {
                const session_attribute& attribute = pending->second.private_member_set[i];
                std::map<std::string, u64>::iterator committed =
                    entry->private_member_committed_request_ids.find(attribute.key);
                if (committed == entry->private_member_committed_request_ids.end() ||
                    committed->second <= pending->second.request_id) {
                    upsert_attribute(entry->private_member_attributes, attribute);
                    entry->private_member_committed_request_ids[attribute.key] =
                        pending->second.request_id;
                }
            }
            // A watermark is needed only while an older response for the same key can still arrive.
            // Retire it as soon as those bounded pending operations are gone; cycling unique PRIVATE
            // keys must not leave a permanent tombstone per historical key.
            std::set<std::string> touched_keys;
            touched_keys.insert(pending->second.private_member_deleted.begin(),
                                pending->second.private_member_deleted.end());
            for (std::size_t i = 0; i < pending->second.private_member_set.size(); ++i) {
                touched_keys.insert(pending->second.private_member_set[i].key);
            }
            for (std::set<std::string>::const_iterator key = touched_keys.begin();
                 key != touched_keys.end(); ++key) {
                std::map<std::string, u64>::iterator committed =
                    entry->private_member_committed_request_ids.find(*key);
                if (committed == entry->private_member_committed_request_ids.end()) {
                    continue;
                }
                bool older_pending = false;
                for (std::map<frame_result*, pending_mutation>::const_iterator other =
                         pending_mutations_.begin();
                     other != pending_mutations_.end(); ++other) {
                    if (other->first == &result || other->first->done() ||
                        other->second.kind != pending_mutation::updating ||
                        other->second.lobby_id != pending->second.lobby_id ||
                        other->second.local_membership_epoch !=
                            pending->second.local_membership_epoch ||
                        other->second.request_id >= committed->second) {
                        continue;
                    }
                    if (std::find(other->second.private_member_deleted.begin(),
                                  other->second.private_member_deleted.end(), *key) !=
                        other->second.private_member_deleted.end()) {
                        older_pending = true;
                        break;
                    }
                    for (std::size_t i = 0; i < other->second.private_member_set.size(); ++i) {
                        if (other->second.private_member_set[i].key == *key) {
                            older_pending = true;
                            break;
                        }
                    }
                    if (older_pending) {
                        break;
                    }
                }
                if (!older_pending) {
                    entry->private_member_committed_request_ids.erase(committed);
                }
            }
        } else if (entry != 0 && authoritative != 0) {
            install_authoritative_snapshot(*entry, *authoritative, authority, true);
        }
    } else if (code == EOS_EResult::EOS_Success) {
        if (entry == 0 ||
            (entry->local_state != lobby::joined && entry->local_state != lobby::quarantined) ||
            entry->infos.owner_id != authority ||
            entry->local_membership_epoch != pending->second.local_membership_epoch) {
            return;
        }
        erase_pending_join_ack(pending->second.lobby_id,
                               entry->local_membership_epoch,
                               entry->infos.incarnation);
        quarantined_join_cleanups_.erase(pending->second.lobby_id);
        lobbies_.erase(pending->second.lobby_id);
    } else if (code == EOS_EResult::EOS_NotFound && authoritative != 0 &&
               (entry->local_state == lobby::joined ||
                entry->local_state == lobby::quarantined) &&
               entry->infos.owner_id == authority &&
               authoritative->lobby_id == pending->second.lobby_id &&
               authoritative->incarnation == entry->infos.incarnation &&
               authoritative->owner_id == authority &&
               accept_authoritative_absence_snapshot(*entry, *authoritative, authority)) {
        // A later Leave after a completely lost successful response receives the current signed
        // roster. Absence from that exact incarnation is authoritative revocation, so retire the
        // local ghost even though EOS reports that the member was already gone.
        erase_pending_join_ack(pending->second.lobby_id,
                               entry->local_membership_epoch,
                               entry->infos.incarnation);
        quarantined_join_cleanups_.erase(pending->second.lobby_id);
        lobbies_.erase(pending->second.lobby_id);
    } else if (entry != 0 && authoritative != 0 &&
               (entry->local_state == lobby::joined ||
                entry->local_state == lobby::quarantined) &&
               entry->local_membership_epoch == pending->second.local_membership_epoch) {
        // A stale Leave is rejected with the current authoritative member revision. Install that
        // correction so a later Leave does not repeat the same stale request forever.
        install_authoritative_snapshot(*entry, *authoritative, authority, true);
    }
    common_completion_prefix* prefix = result.get_callback<common_completion_prefix>();
    prefix->result_code = code;
    result.set_done(true);
}

void sdk_lobby::bound_mutation_cache_for_peer(const std::string& peer) {
    std::size_t peer_entries = 0;
    std::map<join_cache_key, mutation_cache_entry>::const_iterator count =
        mutation_response_cache_.begin();
    for (; count != mutation_response_cache_.end(); ++count) {
        if (count->first.first == peer) {
            ++peer_entries;
        }
    }
    while ((!mutation_response_order_.empty() &&
            mutation_response_cache_.size() >= max_join_cache_entries) ||
           peer_entries >= max_join_cache_entries_per_peer) {
        std::deque<join_cache_key>::iterator victim = mutation_response_order_.begin();
        if (peer_entries >= max_join_cache_entries_per_peer) {
            victim = std::find_if(mutation_response_order_.begin(), mutation_response_order_.end(),
                                  [&peer](const join_cache_key& key) {
                                      return key.first == peer;
                                  });
        }
        if (victim == mutation_response_order_.end()) {
            break;
        }
        if (victim->first == peer) {
            --peer_entries;
        }
        mutation_response_cache_.erase(*victim);
        mutation_response_order_.erase(victim);
    }
}

std::size_t sdk_lobby::response_cache_entry_count() const {
    return join_response_cache_.size() + mutation_response_cache_.size();
}

std::size_t sdk_lobby::pending_operation_count() const {
    return pending_finds_.size() + pending_joins_.size() + pending_mutations_.size();
}

u64 sdk_lobby::lobby_incarnation_for_test(const std::string& lobby_id) const {
    const lobby* entry = find_lobby(lobby_id);
    return entry != 0 ? entry->infos.incarnation : 0;
}

std::size_t sdk_lobby::provisional_join_count_for_test() const {
    return provisional_joins_.size();
}

void sdk_lobby::expire_provisional_joins_for_test() {
    reap_provisional_joins(std::chrono::steady_clock::now(), true);
}

void sdk_lobby::advance_join_cleanup_for_test() {
    const std::chrono::steady_clock::time_point past =
        std::chrono::steady_clock::now() - std::chrono::milliseconds(1);
    for (std::map<frame_result*, pending_join>::iterator pending = pending_joins_.begin();
         pending != pending_joins_.end(); ++pending) {
        if (pending->second.cleaning_after_ack_timeout) {
            pending->second.next_retry = past;
        } else if (pending->second.awaiting_ack) {
            pending->second.deadline = past;
        }
    }
    for (std::map<std::string, pending_join_ack>::iterator ack = pending_join_acks_.begin();
         ack != pending_join_acks_.end(); ++ack) {
        ack->second.deadline = past;
    }
}

void sdk_lobby::expire_join_cleanup_for_test() {
    const std::chrono::steady_clock::time_point past =
        std::chrono::steady_clock::now() - std::chrono::milliseconds(1);
    for (std::map<frame_result*, pending_join>::iterator pending = pending_joins_.begin();
         pending != pending_joins_.end(); ++pending) {
        if (pending->second.cleaning_after_ack_timeout) {
            pending->second.deadline = past;
        }
    }
    for (std::map<std::string, pending_join>::iterator pending =
             quarantined_join_cleanups_.begin();
         pending != quarantined_join_cleanups_.end(); ++pending) {
        pending->second.deadline = past;
        pending->second.next_retry = past;
    }
}

void sdk_lobby::expire_publication_retries_for_test() {
    const std::chrono::steady_clock::time_point past =
        std::chrono::steady_clock::now() - std::chrono::milliseconds(1);
    for (std::map<publication_key, pending_publication>::iterator pending =
             pending_publications_.begin();
         pending != pending_publications_.end(); ++pending) {
        pending->second.next_retry = past;
    }
}

void sdk_lobby::send_to(const std::string& peer, message_type type, const byte_writer& payload) {
    ++outbound_messages_;
    net_envelope envelope;
    envelope.type_tag = static_cast<u16>(type);
    envelope.source_id = settings_.product_user_id();
    envelope.dest_id = peer;
    envelope.game_id = settings_.product_id();
    envelope.payload = payload.data();
    network_.send(envelope);
}

void sdk_lobby::erase_publication(const std::string& peer, const std::string& lobby_id,
                                  u64 incarnation) {
    const publication_key key(peer, lobby_id, incarnation);
    std::map<publication_key, pending_publication>::iterator pending =
        pending_publications_.find(key);
    if (pending == pending_publications_.end()) {
        return;
    }
    const std::size_t bytes = pending->second.payload.size();
    pending_publication_bytes_ =
        pending_publication_bytes_ >= bytes ? pending_publication_bytes_ - bytes : 0;
    std::map<std::string, std::size_t>::iterator peer_bytes =
        publication_bytes_by_peer_.find(peer);
    if (peer_bytes != publication_bytes_by_peer_.end()) {
        if (peer_bytes->second <= bytes) {
            publication_bytes_by_peer_.erase(peer_bytes);
        } else {
            peer_bytes->second -= bytes;
        }
    }
    pending_publications_.erase(pending);
    if (pending_publications_.empty()) {
        publication_retry_cursor_ = publication_key();
        publication_retry_cursor_valid_ = false;
    }
}

void sdk_lobby::purge_publications_for_peer(const std::string& peer) {
    std::vector<publication_key> erase;
    for (std::map<publication_key, pending_publication>::const_iterator pending =
             pending_publications_.begin();
         pending != pending_publications_.end(); ++pending) {
        if (pending->first.peer == peer) {
            erase.push_back(pending->first);
        }
    }
    for (std::size_t i = 0; i < erase.size(); ++i) {
        erase_publication(erase[i].peer, erase[i].lobby_id, erase[i].incarnation);
    }
}

void sdk_lobby::retire_publication_peer(const std::string& peer) {
    if (peer.empty() || peer == settings_.product_user_id()) {
        return;
    }
    purge_publications_for_peer(peer);
    if (retiring_publication_peers_.insert(peer).second) {
        network_.disconnect_peer_for_backpressure(peer);
    }
}

bool sdk_lobby::retain_publication(const std::string& peer, message_type type,
                                   const std::vector<u8>& payload,
                                   const std::string& lobby_id, u64 incarnation,
                                   u64 revision) {
    const publication_key key(peer, lobby_id, incarnation);
    std::map<publication_key, pending_publication>::iterator existing =
        pending_publications_.find(key);
    if (existing != pending_publications_.end()) {
        if (revision < existing->second.revision) {
            return true;
        }
        if (revision == existing->second.revision) {
            const bool old_terminal = existing->second.type == message_type::lobby_destroy;
            const bool new_terminal = type == message_type::lobby_destroy;
            if (old_terminal || !new_terminal ||
                (existing->second.type == type && existing->second.payload == payload)) {
                return true;
            }
        }
    }

    const std::size_t old_bytes =
        existing != pending_publications_.end() ? existing->second.payload.size() : 0;
    const std::size_t peer_bytes = publication_bytes_by_peer_.count(peer) != 0
                                       ? publication_bytes_by_peer_.find(peer)->second
                                       : 0;
    const std::size_t new_peer_bytes = peer_bytes - old_bytes + payload.size();
    const std::size_t new_total_bytes =
        pending_publication_bytes_ - old_bytes + payload.size();
    const std::size_t new_records = pending_publications_.size() +
                                    (existing == pending_publications_.end() ? 1u : 0u);
    if (new_records > max_publication_records_ ||
        new_peer_bytes > max_publication_bytes_per_peer_ ||
        new_total_bytes > max_publication_bytes_total_) {
        retire_publication_peer(peer);
        return false;
    }

    pending_publication retained;
    retained.type = type;
    retained.payload = payload;
    retained.revision = revision;
    retained.next_retry = std::chrono::steady_clock::now() + retry_interval;
    pending_publications_[key] = retained;
    pending_publication_bytes_ = new_total_bytes;
    publication_bytes_by_peer_[peer] = new_peer_bytes;
    return true;
}

bool sdk_lobby::publish_to(const std::string& peer, message_type type,
                           const byte_writer& payload, const std::string& lobby_id,
                           u64 incarnation, u64 revision) {
    if (retiring_publication_peers_.count(peer) != 0) {
        return false;
    }
    const publication_key key(peer, lobby_id, incarnation);
    std::map<publication_key, pending_publication>::const_iterator existing =
        pending_publications_.find(key);
    if (existing != pending_publications_.end()) {
        if (revision < existing->second.revision) {
            return true;
        }
        if (revision == existing->second.revision) {
            const bool old_terminal = existing->second.type == message_type::lobby_destroy;
            const bool new_terminal = type == message_type::lobby_destroy;
            if (old_terminal || !new_terminal ||
                (existing->second.type == type &&
                 existing->second.payload == payload.data())) {
                return true;
            }
        }
    }

    ++outbound_messages_;
    net_envelope envelope;
    envelope.type_tag = static_cast<u16>(type);
    envelope.source_id = settings_.product_user_id();
    envelope.dest_id = peer;
    envelope.game_id = settings_.product_id();
    envelope.payload = payload.data();
    if (network_.send(envelope)) {
        erase_publication(peer, lobby_id, incarnation);
        return true;
    }
    return retain_publication(peer, type, payload.data(), lobby_id, incarnation, revision);
}

void sdk_lobby::retry_publications(std::chrono::steady_clock::time_point now) {
    if (pending_publications_.empty()) {
        publication_retry_cursor_ = publication_key();
        publication_retry_cursor_valid_ = false;
        return;
    }
    std::vector<publication_key> keys;
    keys.reserve(pending_publications_.size());
    std::map<publication_key, pending_publication>::const_iterator start =
        publication_retry_cursor_valid_
            ? pending_publications_.upper_bound(publication_retry_cursor_)
            : pending_publications_.begin();
    for (std::map<publication_key, pending_publication>::const_iterator pending = start;
         pending != pending_publications_.end(); ++pending) {
        keys.push_back(pending->first);
    }
    for (std::map<publication_key, pending_publication>::const_iterator pending =
             pending_publications_.begin();
         pending != start; ++pending) {
        keys.push_back(pending->first);
    }

    std::size_t attempts = 0;
    for (std::size_t i = 0;
         i < keys.size() && attempts < max_publication_retries_per_frame; ++i) {
        publication_retry_cursor_ = keys[i];
        publication_retry_cursor_valid_ = true;
        std::map<publication_key, pending_publication>::iterator pending =
            pending_publications_.find(keys[i]);
        if (pending == pending_publications_.end() || now < pending->second.next_retry) {
            continue;
        }
        if (retiring_publication_peers_.count(keys[i].peer) != 0) {
            erase_publication(keys[i].peer, keys[i].lobby_id, keys[i].incarnation);
            continue;
        }
        net_envelope envelope;
        envelope.type_tag = static_cast<u16>(pending->second.type);
        envelope.source_id = settings_.product_user_id();
        envelope.dest_id = keys[i].peer;
        envelope.game_id = settings_.product_id();
        envelope.payload = pending->second.payload;
        ++outbound_messages_;
        ++attempts;
        if (network_.send(envelope)) {
            erase_publication(keys[i].peer, keys[i].lobby_id, keys[i].incarnation);
        } else {
            pending = pending_publications_.find(keys[i]);
            if (pending != pending_publications_.end()) {
                pending->second.next_retry = now + retry_interval;
            }
        }
    }
}

bool sdk_lobby::can_retain_snapshot_for_members(const lobby_infos& snapshot,
                                                const std::string& except) const {
    byte_writer writer;
    const lobby_infos public_snapshot = public_network_snapshot(snapshot);
    serialize(writer, public_snapshot);
    const std::size_t payload_bytes = writer.data().size();
    std::size_t records = pending_publications_.size();
    std::size_t total_bytes = pending_publication_bytes_;
    std::map<std::string, std::size_t> peer_bytes = publication_bytes_by_peer_;
    for (std::size_t i = 0; i < snapshot.members.size(); ++i) {
        const std::string& peer = snapshot.members[i].user_id;
        if (peer == settings_.product_user_id() || peer == except) {
            continue;
        }
        if (retiring_publication_peers_.count(peer) != 0) {
            return false;
        }
        const publication_key key(peer, snapshot.lobby_id, snapshot.incarnation);
        std::map<publication_key, pending_publication>::const_iterator existing =
            pending_publications_.find(key);
        std::size_t old_bytes = 0;
        bool replace = true;
        if (existing != pending_publications_.end()) {
            old_bytes = existing->second.payload.size();
            if (snapshot.revision < existing->second.revision ||
                (snapshot.revision == existing->second.revision &&
                 existing->second.type == message_type::lobby_destroy)) {
                replace = false;
            }
        } else {
            ++records;
        }
        if (!replace) {
            continue;
        }
        total_bytes = total_bytes - old_bytes + payload_bytes;
        peer_bytes[peer] = peer_bytes[peer] - old_bytes + payload_bytes;
        if (records > max_publication_records_ ||
            peer_bytes[peer] > max_publication_bytes_per_peer_ ||
            total_bytes > max_publication_bytes_total_) {
            return false;
        }
    }
    return true;
}

void sdk_lobby::purge_obsolete_snapshot_publications(const lobby& entry) {
    std::set<std::string> members;
    for (std::size_t i = 0; i < entry.infos.members.size(); ++i) {
        members.insert(entry.infos.members[i].user_id);
    }
    std::vector<publication_key> erase;
    for (std::map<publication_key, pending_publication>::const_iterator pending =
             pending_publications_.begin();
         pending != pending_publications_.end(); ++pending) {
        if (pending->first.lobby_id == entry.infos.lobby_id &&
            pending->first.incarnation == entry.infos.incarnation &&
            pending->second.type == message_type::lobby_infos &&
            members.count(pending->first.peer) == 0) {
            erase.push_back(pending->first);
        }
    }
    for (std::size_t i = 0; i < erase.size(); ++i) {
        erase_publication(erase[i].peer, erase[i].lobby_id, erase[i].incarnation);
    }
}

void sdk_lobby::broadcast_to_members(const lobby& entry, message_type type,
                                     const byte_writer& payload, const std::string& except) {
    for (std::size_t i = 0; i < entry.infos.members.size(); i++) {
        const std::string& member = entry.infos.members[i].user_id;
        if (member == settings_.product_user_id() || member == except) {
            continue;
        }
        publish_to(member, type, payload, entry.infos.lobby_id,
                   entry.infos.incarnation, entry.infos.revision);
    }
}

void sdk_lobby::broadcast_lobby(const lobby& entry) {
    purge_obsolete_snapshot_publications(entry);
    byte_writer writer;
    const lobby_infos snapshot = public_network_snapshot(entry.infos);
    serialize(writer, snapshot);
    broadcast_to_members(entry, message_type::lobby_infos, writer, std::string());
}

void sdk_lobby::close_hosted_lobby(lobby& entry, bool permit_migration) {
    lobby_infos candidate = entry.infos;
    ++candidate.revision;
    std::string heir =
        permit_migration && entry.infos.allow_host_migration
            ? elect_owner(entry.infos.members, settings_.product_user_id())
            : std::string();
    if (!heir.empty()) {
        candidate.owner_id = heir;
        for (std::size_t i = 0; i < candidate.members.size(); i++) {
            if (candidate.members[i].user_id == settings_.product_user_id()) {
                candidate.members.erase(candidate.members.begin() + i);
                break;
            }
        }
        candidate.available_slots = open_slots_of(candidate);
        // Internal cleanup paths have no caller to retry a rejected handoff. If the bounded
        // publication outbox cannot retain every failed recipient, close the lobby instead of
        // creating a successor that might never learn it owns the lobby.
        if (!can_retain_snapshot_for_members(candidate, std::string())) {
            heir.clear();
            candidate = entry.infos;
            ++candidate.revision;
        }
    }
    entry.infos = candidate;
    if (heir.empty()) {
        // No one to hand it to: the lobby closes for everyone.
        lobby_destroy notice;
        notice.lobby_id = entry.infos.lobby_id;
        notice.incarnation = entry.infos.incarnation;
        notice.revision = entry.infos.revision;
        notice.reason = static_cast<i32>(EOS_ELobbyMemberStatus::EOS_LMS_CLOSED);
        refresh_cached_join_verdicts(entry, true);
        std::map<join_cache_key, provisional_join>::iterator provisional =
            provisional_joins_.begin();
        while (provisional != provisional_joins_.end()) {
            if (provisional->second.lobby_id == entry.infos.lobby_id &&
                provisional->second.incarnation == entry.infos.incarnation) {
                provisional_joins_.erase(provisional++);
            } else {
                ++provisional;
            }
        }
        byte_writer writer;
        serialize(writer, notice);
        broadcast_to_members(entry, message_type::lobby_destroy, writer, std::string());
        return;
    }
    // Migrate: name the heir, drop ourselves, and broadcast the new state as the outgoing owner --
    // recipients accept it because we are still the owner they know, and the heir becomes the host.
    refresh_cached_join_verdicts(entry, false);
    broadcast_lobby(entry);
}

bool sdk_lobby::deliver_id(callback_type_id type, std::size_t info_size,
                           completion_delegate delegate, void* client_data, EOS_EResult code,
                           const std::string& lobby_id) {
    if (delegate == 0) {
        return false;
    }
    std::unique_ptr<frame_result> result(new frame_result());
    void* payload = result->create_callback(type, info_size, delegate);
    common_completion_prefix* prefix = static_cast<common_completion_prefix*>(payload);
    prefix->result_code = code;
    prefix->client_data = client_data;
    // Every id-bearing lobby callback puts the LobbyId right after the common prefix.
    char** id_field = reinterpret_cast<char**>(static_cast<char*>(payload) +
                                               sizeof(common_completion_prefix));
    *id_field = const_cast<char*>(duplicate(lobby_id));
    result->set_done(true);
    return callbacks_.add_callback(this, std::move(result));
}

// A completion that carries only the common prefix and no LobbyId -- the LobbySearch Find callback,
// whose struct has no id field. Writing an id past its two fields would overflow it.
void sdk_lobby::deliver_result(callback_type_id type, std::size_t info_size,
                               completion_delegate delegate, void* client_data, EOS_EResult code) {
    if (delegate == 0) {
        return;
    }
    std::unique_ptr<frame_result> result(new frame_result());
    void* payload = result->create_callback(type, info_size, delegate);
    common_completion_prefix* prefix = static_cast<common_completion_prefix*>(payload);
    prefix->result_code = code;
    prefix->client_data = client_data;
    result->set_done(true);
    callbacks_.add_callback(this, std::move(result));
}

bool sdk_lobby::lobby_matches(const lobby_infos& infos, const lobby_search& query) const {
    // Invite and presence authorization are not implemented. No search by a game may disclose a
    // restricted lobby: exact-id probes are currently fanned out to authenticated LAN peers, so
    // treating possession as a secret bearer would be unsafe.
    if (!open_without_invite(infos, query.by_accept)) {
        return false;
    }
    if ((!query.lobby_id.empty() && infos.lobby_id != query.lobby_id) ||
        (!query.target_user_id.empty() &&
         find_member_const(infos.members, query.target_user_id) == 0)) {
        return false;
    }

    for (const search_parameter& parameter : query.parameters) {
        const std::string& key = parameter.attribute.key;
        const i32 op = parameter.comparison_op;

        if (key == key_bucket) {
            if (parameter.attribute.value_type != 3 ||
                !compare_ordered<std::string>(infos.bucket_id, parameter.attribute.as_string, op)) {
                return false;
            }
            continue;
        }
        if (key == key_min_members || key == key_min_slots) {
            const u32 count = key == key_min_slots ? infos.available_slots :
                infos.max_members - std::min(infos.max_members, infos.available_slots);
            // Equality on these EOS search keys expresses a minimum count.
            if (parameter.attribute.value_type != 1 ||
                !compare_ordered<i64>(count, parameter.attribute.as_int64, op == 0 ? 3 : op)) {
                return false;
            }
            continue;
        }

        const session_attribute* attribute = find_attribute(infos.attributes, key);
        if (attribute == 0 || !compare_attribute(*attribute, parameter.attribute, op)) {
            return false;
        }
    }
    return true;
}

std::vector<lobby_infos> sdk_lobby::hosted_search_results(const lobby_search& query) const {
    std::vector<lobby_infos> results;
    if (!query.lobby_id.empty()) {
        const lobby* entry = find_lobby(query.lobby_id);
        if (entry && entry->local_state == lobby::hosting && lobby_matches(entry->infos, query)) {
            results.push_back(public_search_summary(entry->infos));
        }
        return results;
    }
    for (const auto& item : lobbies_) {
        const lobby& entry = item.second;
        if (entry.local_state == lobby::hosting && lobby_matches(entry.infos, query)) {
            results.push_back(public_search_summary(entry.infos));
            if (results.size() == query.max_results) {
                break;
            }
        }
    }
    return results;
}

EOS_EResult sdk_lobby::emit_attribute(const session_attribute& from, EOS_Lobby_Attribute** out) {
    std::unique_ptr<attribute_holder> holder(new attribute_holder());
    write_attribute(from, holder->data, holder->key, holder->value);
    holder->attribute.ApiVersion = EOS_LOBBY_ATTRIBUTE_API_LATEST;
    holder->attribute.Data = &holder->data;
    holder->attribute.Visibility = static_cast<EOS_ELobbyAttributeVisibility>(from.advertisement);

    EOS_Lobby_Attribute* attribute = &holder->attribute;
    {
        std::lock_guard<std::mutex> lock(g_info_mutex);
        g_attributes[attribute] = std::move(holder);
    }
    *out = attribute;
    return EOS_EResult::EOS_Success;
}

// Fire a lobby-changed notification (the one a game re-reads its view on).
void fire_lobby_update(callback_manager& callbacks, i_run_callback* owner,
                       const std::string& lobby_id) {
    std::vector<EOS_NotificationId> ids = callbacks.notification_ids(owner, cb_notify_update);
    for (std::size_t n = 0; n < ids.size(); n++) {
        std::unique_ptr<frame_result> note = callbacks.clone_notification(owner, ids[n]);
        if (!note) {
            continue;
        }
        EOS_Lobby_LobbyUpdateReceivedCallbackInfo* info =
            note->get_callback<EOS_Lobby_LobbyUpdateReceivedCallbackInfo>();
        info->LobbyId = duplicate(lobby_id);
        callbacks.queue_notification(owner, ids[n], std::move(note));
    }
}

void fire_member_update(callback_manager& callbacks, i_run_callback* owner,
                        const std::string& lobby_id, const std::string& target) {
    std::vector<EOS_NotificationId> ids = callbacks.notification_ids(owner, cb_notify_member_update);
    for (std::size_t n = 0; n < ids.size(); n++) {
        std::unique_ptr<frame_result> note = callbacks.clone_notification(owner, ids[n]);
        if (!note) {
            continue;
        }
        EOS_Lobby_LobbyMemberUpdateReceivedCallbackInfo* info =
            note->get_callback<EOS_Lobby_LobbyMemberUpdateReceivedCallbackInfo>();
        info->LobbyId = duplicate(lobby_id);
        info->TargetUserId = id_registry::instance().get_product_user_id(target);
        callbacks.queue_notification(owner, ids[n], std::move(note));
    }
}

// Two members carry the same attributes? Compared in order, which is how they are applied, so a
// spurious extra notification is the worst a reorder could cause.
bool same_member_attributes(const lobby_member& a, const lobby_member& b) {
    if (a.attributes.size() != b.attributes.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.attributes.size(); i++) {
        const session_attribute& x = a.attributes[i];
        const session_attribute& y = b.attributes[i];
        if (x.key != y.key || x.value_type != y.value_type) {
            return false;
        }
        bool same = false;
        switch (x.value_type) {
            case 0: same = x.as_bool == y.as_bool; break;
            case 1: same = x.as_int64 == y.as_int64; break;
            case 2:
                same = std::memcmp(&x.as_double, &y.as_double, sizeof(f64)) == 0;
                break;
            default: same = x.as_string == y.as_string; break;
        }
        if (!same) {
            return false;
        }
    }
    return true;
}

bool same_wire_attribute(const session_attribute& a, const session_attribute& b) {
    if (a.key != b.key || a.value_type != b.value_type ||
        a.advertisement != b.advertisement) {
        return false;
    }
    switch (a.value_type) {
        case 0: return a.as_bool == b.as_bool;
        case 1: return a.as_int64 == b.as_int64;
        case 2:
            return std::memcmp(&a.as_double, &b.as_double, sizeof(f64)) == 0;
        default: return a.as_string == b.as_string;
    }
}

bool same_wire_attributes(const std::vector<session_attribute>& a,
                          const std::vector<session_attribute>& b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (!same_wire_attribute(a[i], b[i])) {
            return false;
        }
    }
    return true;
}

bool same_wire_member(const lobby_member& a, const lobby_member& b) {
    return a.user_id == b.user_id && a.revision == b.revision &&
           a.platform == b.platform && same_wire_attributes(a.attributes, b.attributes);
}

bool same_wire_lobby_snapshot(const lobby_infos& a, const lobby_infos& b) {
    if (a.lobby_id != b.lobby_id || a.incarnation != b.incarnation ||
        a.revision != b.revision || a.owner_id != b.owner_id ||
        a.bucket_id != b.bucket_id || a.permission_level != b.permission_level ||
        a.max_members != b.max_members || a.available_slots != b.available_slots ||
        a.allow_invites != b.allow_invites ||
        a.allow_host_migration != b.allow_host_migration ||
        a.allow_join_by_id != b.allow_join_by_id || a.rtc_enabled != b.rtc_enabled ||
        a.presence_enabled != b.presence_enabled ||
        !same_wire_attributes(a.attributes, b.attributes) ||
        a.members.size() != b.members.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.members.size(); ++i) {
        if (!same_wire_member(a.members[i], b.members[i])) {
            return false;
        }
    }
    return true;
}

const lobby_member* find_member_const(const std::vector<lobby_member>& members,
                                      const std::string& user_id) {
    for (std::size_t i = 0; i < members.size(); i++) {
        if (members[i].user_id == user_id) {
            return &members[i];
        }
    }
    return 0;
}

void fire_member_status(callback_manager& callbacks, i_run_callback* owner,
                        const std::string& lobby_id, const std::string& target,
                        EOS_ELobbyMemberStatus status,
                        bool prioritize_before_callbacks) {
    std::vector<EOS_NotificationId> ids = callbacks.notification_ids(owner, cb_notify_member_status);
    for (std::size_t n = 0; n < ids.size(); n++) {
        std::unique_ptr<frame_result> note = callbacks.clone_notification(owner, ids[n]);
        if (!note) {
            continue;
        }
        EOS_Lobby_LobbyMemberStatusReceivedCallbackInfo* info =
            note->get_callback<EOS_Lobby_LobbyMemberStatusReceivedCallbackInfo>();
        info->LobbyId = duplicate(lobby_id);
        info->TargetUserId =
            target.empty() ? 0 : id_registry::instance().get_product_user_id(target);
        info->CurrentStatus = status;
        callbacks.queue_notification(owner, ids[n], std::move(note),
                                     prioritize_before_callbacks);
    }
}

// --- Lobby lifecycle ---

void sdk_lobby::create_lobby(const EOS_Lobby_CreateLobbyOptions* options, void* client_data,
                             EOS_Lobby_OnCreateLobbyCallback delegate) {
    if (delegate == 0) {
        return;
    }
    if (options != 0 &&
        !version_ok(options->ApiVersion, EOS_LOBBY_CREATELOBBY_API_LATEST)) {
        deliver_id(cb_create, sizeof(EOS_Lobby_CreateLobbyCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_IncompatibleVersion, std::string());
        return;
    }
    if (options != 0 && options->ApiVersion >= createlobby_with_rtc_room &&
        !lobby_local_rtc_options_version_ok(options->LocalRTCOptions)) {
        deliver_id(cb_create, sizeof(EOS_Lobby_CreateLobbyCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_IncompatibleVersion, std::string());
        return;
    }
    if (options == 0 || !is_local_user(options->LocalUserId) ||
        options->MaxLobbyMembers == 0 ||
        options->MaxLobbyMembers > EOS_LOBBY_MAX_LOBBY_MEMBERS ||
        options->PermissionLevel < EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED ||
        options->PermissionLevel > EOS_ELobbyPermissionLevel::EOS_LPL_INVITEONLY) {
        deliver_id(cb_create, sizeof(EOS_Lobby_CreateLobbyCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_InvalidParameters, std::string());
        return;
    }
    // Every field past the first four is read only once the caller's version says it is there. The
    // fallbacks are what the SDK did before each field existed, so an older game gets the behavior
    // its own SDK would have given it.
    const i32 version = options->ApiVersion;
    const char* requested_id =
        (version >= createlobby_with_lobby_id) ? options->LobbyId : 0;

    std::string lobby_id = (requested_id != 0) ? requested_id : generate_lobby_id();
    if (!bounded_nonempty_string(lobby_id, max_wire_lobby_id_length) ||
        (requested_id != 0 &&
         lobby_id.size() < EOS_LOBBY_MIN_LOBBYIDOVERRIDE_LENGTH)) {
        deliver_id(cb_create, sizeof(EOS_Lobby_CreateLobbyCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   requested_id != 0 ? EOS_EResult::EOS_InvalidParameters
                                     : EOS_EResult::EOS_UnexpectedError,
                   std::string());
        return;
    }
    if (find_lobby(lobby_id) != 0) {
        deliver_id(cb_create, sizeof(EOS_Lobby_CreateLobbyCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_Lobby_PresenceLobbyExists, lobby_id);
        return;
    }

    lobby created;
    created.local_user = options->LocalUserId->id_str;
    created.local_state = lobby::hosting;
    created.local_membership_epoch = allocate_membership_epoch();
    created.infos.lobby_id = lobby_id;
    created.infos.incarnation = generate_lobby_incarnation();
    if (created.infos.incarnation == 0) {
        deliver_id(cb_create, sizeof(EOS_Lobby_CreateLobbyCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_UnexpectedError, std::string());
        return;
    }
    created.infos.revision = 1;
    created.host_tenure_start_revision = created.infos.revision;
    created.infos.owner_id = created.local_user;
    const char* bucket =
        (version >= createlobby_with_bucket_id) ? options->BucketId : 0;
    created.infos.bucket_id = (bucket != 0) ? bucket : std::string();
    if (created.infos.bucket_id.size() > max_wire_bucket_length) {
        deliver_id(cb_create, sizeof(EOS_Lobby_CreateLobbyCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_InvalidParameters, std::string());
        return;
    }
    created.infos.permission_level = static_cast<i32>(options->PermissionLevel);
    created.infos.max_members = options->MaxLobbyMembers;
    // Invites were allowed before a game could say otherwise, and migration was not something a
    // game could turn off, so an older struct means both stay on.
    created.infos.allow_invites = (version < createlobby_with_allow_invites) ||
                                  (options->bAllowInvites == EOS_TRUE);
    created.infos.allow_host_migration =
        (version < createlobby_with_disable_host_migration) ||
        (options->bDisableHostMigration != EOS_TRUE);
    // RTC rooms and join-by-id did not exist at all before their fields did, so an older struct
    // means off.
    created.infos.allow_join_by_id = (version >= createlobby_with_join_by_id) &&
                                     (options->bEnableJoinById == EOS_TRUE);
    created.infos.rtc_enabled = (version >= createlobby_with_rtc_room) &&
                                (options->bEnableRTCRoom == EOS_TRUE);
    created.infos.presence_enabled = (version >= createlobby_with_presence) &&
                                     (options->bPresenceEnabled == EOS_TRUE);
    lobby_member owner;
    owner.user_id = created.local_user;
    owner.revision = created.infos.revision;
    created.infos.members.push_back(owner); // the host is the first member
    created.infos.available_slots = open_slots_of(created.infos);
    if (!deliver_id(cb_create, sizeof(EOS_Lobby_CreateLobbyCallbackInfo),
                    reinterpret_cast<completion_delegate>(delegate), client_data,
                    EOS_EResult::EOS_Success, lobby_id)) {
        return;
    }
    lobbies_[lobby_id] = created;
}

void sdk_lobby::destroy_lobby(const EOS_Lobby_DestroyLobbyOptions* options, void* client_data,
                              EOS_Lobby_OnDestroyLobbyCallback delegate) {
    if (delegate == 0) {
        return;
    }
    if (options != 0 &&
        !version_ok(options->ApiVersion, EOS_LOBBY_DESTROYLOBBY_API_LATEST)) {
        deliver_id(cb_destroy, sizeof(EOS_Lobby_DestroyLobbyCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_IncompatibleVersion, std::string());
        return;
    }
    if (options == 0 || options->LobbyId == 0 || !is_local_user(options->LocalUserId)) {
        deliver_id(cb_destroy, sizeof(EOS_Lobby_DestroyLobbyCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_InvalidParameters, std::string());
        return;
    }
    const std::string lobby_id = options->LobbyId;
    lobby* entry = find_lobby(lobby_id);
    if (entry == 0 || !is_game_visible(*entry)) {
        deliver_id(cb_destroy, sizeof(EOS_Lobby_DestroyLobbyCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_NotFound, lobby_id);
        return;
    }
    // Only the owner may destroy a lobby. A joined member must use LeaveLobby; do not translate a
    // mistaken destroy into a leave because the caller needs the ownership error and its membership
    // must remain intact.
    if (entry->local_state == lobby::hosting) {
        if (!deliver_id(cb_destroy, sizeof(EOS_Lobby_DestroyLobbyCallbackInfo),
                        reinterpret_cast<completion_delegate>(delegate), client_data,
                        EOS_EResult::EOS_Success, lobby_id)) {
            return;
        }
        // Destroy is an explicit terminal operation. Host migration applies only when the owner
        // leaves or disconnects; otherwise DestroyLobby would silently keep the lobby alive.
        close_hosted_lobby(*entry, false);
        lobbies_.erase(lobby_id);
        return;
    }
    deliver_id(cb_destroy, sizeof(EOS_Lobby_DestroyLobbyCallbackInfo),
               reinterpret_cast<completion_delegate>(delegate), client_data,
               EOS_EResult::EOS_Lobby_NotOwner, lobby_id);
}

void sdk_lobby::leave_lobby(const EOS_Lobby_LeaveLobbyOptions* options, void* client_data,
                            EOS_Lobby_OnLeaveLobbyCallback delegate) {
    if (delegate == 0) {
        return;
    }
    if (options != 0 &&
        !version_ok(options->ApiVersion, EOS_LOBBY_LEAVELOBBY_API_LATEST)) {
        deliver_id(cb_leave, sizeof(EOS_Lobby_LeaveLobbyCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_IncompatibleVersion, std::string());
        return;
    }
    if (options == 0 || options->LobbyId == 0 || !is_local_user(options->LocalUserId)) {
        deliver_id(cb_leave, sizeof(EOS_Lobby_LeaveLobbyCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_InvalidParameters, std::string());
        return;
    }
    const std::string lobby_id = options->LobbyId;
    lobby* entry = find_lobby(lobby_id);
    if (entry == 0 || !is_game_visible(*entry)) {
        deliver_id(cb_leave, sizeof(EOS_Lobby_LeaveLobbyCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_NotFound, lobby_id);
        return;
    }
    if (entry->local_state == lobby::hosting) {
        if (has_provisional_join(*entry)) {
            // A graceful handoff cannot transfer the host-local admission token safely. Wait for
            // the request-bound ACK or bounded lease expiry; explicit Destroy remains terminal.
            deliver_id(cb_leave, sizeof(EOS_Lobby_LeaveLobbyCallbackInfo),
                       reinterpret_cast<completion_delegate>(delegate), client_data,
                       EOS_EResult::EOS_AlreadyPending, lobby_id);
            return;
        }
        const std::string heir = entry->infos.allow_host_migration
                                     ? elect_owner(entry->infos.members,
                                                   settings_.product_user_id())
                                     : std::string();
        const bool sole_owner =
            entry->infos.members.size() == 1 &&
            entry->infos.owner_id == settings_.product_user_id() &&
            entry->infos.members[0].user_id == settings_.product_user_id();
        if (!heir.empty()) {
            lobby_infos handoff = entry->infos;
            ++handoff.revision;
            handoff.owner_id = heir;
            for (std::size_t i = 0; i < handoff.members.size(); ++i) {
                if (handoff.members[i].user_id == settings_.product_user_id()) {
                    handoff.members.erase(handoff.members.begin() + i);
                    break;
                }
            }
            handoff.available_slots = open_slots_of(handoff);
            if (!can_retain_snapshot_for_members(handoff, std::string())) {
                deliver_id(cb_leave, sizeof(EOS_Lobby_LeaveLobbyCallbackInfo),
                           reinterpret_cast<completion_delegate>(delegate), client_data,
                           EOS_EResult::EOS_TooManyRequests, lobby_id);
                return;
            }
        }
        if (!deliver_id(cb_leave, sizeof(EOS_Lobby_LeaveLobbyCallbackInfo),
                        reinterpret_cast<completion_delegate>(delegate), client_data,
                        EOS_EResult::EOS_Success, lobby_id)) {
            return;
        }
        const std::string corr = global_tracer().pending_corr();
        close_hosted_lobby(*entry, true);
        const std::size_t erased = lobbies_.erase(lobby_id);
        // A sole owner leaving without an heir is equivalent to terminal removal, but that fact is
        // useful as evidence only after both the network close and authoritative local erase have
        // committed. Bind the redacted signal to the enclosing Leave operation; never emit it for
        // a migration handoff or from an uncorrelated internal call.
        if (sole_owner && heir.empty() && erased == 1 && !corr.empty()) {
            std::vector<trace_field> fields;
            fields.push_back(make_field(
                field_id::lobby, tv_label(global_tracer().label(label_kind::lobby, lobby_id))));
            fields.push_back(make_field(field_id::reason, tv_enum("sole_owner_leave")));
            global_tracer().record_net("lobby_terminal", fields, false, corr);
        }
        return;
    }
    begin_remote_leave(*entry, cb_leave, sizeof(EOS_Lobby_LeaveLobbyCallbackInfo),
                       reinterpret_cast<completion_delegate>(delegate), client_data);
}

EOS_EResult sdk_lobby::update_lobby_modification(
    const EOS_Lobby_UpdateLobbyModificationOptions* options, EOS_HLobbyModification* out) {
    if (out == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    *out = 0;
    if (options == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (!version_ok(options->ApiVersion, EOS_LOBBY_UPDATELOBBYMODIFICATION_API_LATEST)) {
        return EOS_EResult::EOS_IncompatibleVersion;
    }
    if (options->LobbyId == 0 || !is_local_user(options->LocalUserId)) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    lobby* entry = find_lobby(options->LobbyId);
    if (entry == 0 || !is_game_visible(*entry)) {
        return EOS_EResult::EOS_NotFound;
    }
    std::unique_ptr<modification_object> object(new modification_object());
    object->lobby_id = options->LobbyId;
    object->local_user = options->LocalUserId->id_str;
    object->creating = false;
    object->local_membership_epoch = entry->local_membership_epoch;
    object->infos = entry->infos;
    *out = reinterpret_cast<EOS_HLobbyModification>(modifications_.add(std::move(object)));
    return EOS_EResult::EOS_Success;
}

void sdk_lobby::update_lobby(const EOS_Lobby_UpdateLobbyOptions* options, void* client_data,
                             EOS_Lobby_OnUpdateLobbyCallback delegate) {
    if (delegate == 0) {
        return;
    }
    if (options != 0 &&
        !version_ok(options->ApiVersion, EOS_LOBBY_UPDATELOBBY_API_LATEST)) {
        deliver_id(cb_update, sizeof(EOS_Lobby_UpdateLobbyCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_IncompatibleVersion, std::string());
        return;
    }
    modification_object* object =
        (options != 0) ? modifications_.find(options->LobbyModificationHandle) : 0;
    if (object == 0) {
        deliver_id(cb_update, sizeof(EOS_Lobby_UpdateLobbyCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_InvalidParameters, std::string());
        return;
    }
    lobby* entry = find_lobby(object->lobby_id);
    if (entry == 0 || !is_game_visible(*entry)) {
        deliver_id(cb_update, sizeof(EOS_Lobby_UpdateLobbyCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_NotFound, object->lobby_id);
        return;
    }
    if (object->local_membership_epoch == 0 ||
        object->local_membership_epoch != entry->local_membership_epoch) {
        deliver_id(cb_update, sizeof(EOS_Lobby_UpdateLobbyCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_NotFound, object->lobby_id);
        return;
    }
    // Only the host may change lobby-wide settings; anyone may change their own member attributes.
    // A modification handle can outlive the snapshot from which it was created, so ownership and
    // validation are evaluated against current state plus this handle's explicit deltas.
    const bool is_owner = entry->infos.owner_id == settings_.product_user_id();
    const bool has_lobby_wide_delta =
        object->bucket_id_dirty || object->permission_level_dirty ||
        object->max_members_dirty || object->allow_invites_dirty ||
        !object->lobby_set.empty() || !object->lobby_deleted.empty();
    if (object->local_user != settings_.product_user_id()) {
        deliver_id(cb_update, sizeof(EOS_Lobby_UpdateLobbyCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_InvalidParameters, object->lobby_id);
        return;
    }
    if (!is_owner && has_lobby_wide_delta) {
        deliver_id(cb_update, sizeof(EOS_Lobby_UpdateLobbyCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_Lobby_NotOwner, object->lobby_id);
        return;
    }
    for (std::map<frame_result*, pending_mutation>::const_iterator pending =
             pending_mutations_.begin();
         pending != pending_mutations_.end(); ++pending) {
        if (!pending->first->done() && pending->second.kind == pending_mutation::updating &&
            pending->second.lobby_id == entry->infos.lobby_id &&
            pending->second.local_membership_epoch == entry->local_membership_epoch) {
            // Public/private visibility changes are one ordered member record. Serializing local
            // proposals prevents an older PUBLIC write from overtaking a newer PRIVATE move at
            // the authority. Keep the guard after promotion too: an old remote response must not
            // overwrite a newer synchronous owner edit.
            deliver_id(cb_update, sizeof(EOS_Lobby_UpdateLobbyCallbackInfo),
                       reinterpret_cast<completion_delegate>(delegate), client_data,
                       EOS_EResult::EOS_AlreadyPending, object->lobby_id);
            return;
        }
    }

    const u32 effective_max_members =
        object->max_members_dirty ? object->infos.max_members : entry->infos.max_members;
    std::vector<session_attribute> effective_public_lobby_attributes = entry->infos.attributes;
    std::vector<session_attribute> effective_private_lobby_attributes =
        entry->private_lobby_attributes;
    apply_attribute_deltas(effective_public_lobby_attributes,
                           effective_private_lobby_attributes, object->lobby_set,
                           object->lobby_deleted);
    lobby_member* self = find_member(entry->infos, settings_.product_user_id());
    std::vector<session_attribute> effective_public_member_attributes;
    std::vector<session_attribute> effective_private_member_attributes =
        entry->private_member_attributes;
    if (self != 0) {
        effective_public_member_attributes = self->attributes;
        // Private-only updates do not advance the authority's public member revision, so several
        // can legitimately be in flight at once. Reserve their projected keys before admitting a
        // new update; otherwise 65 stale handles could each pass a 64-key check and all commit.
        std::vector<const pending_mutation*> earlier_private_updates;
        for (std::map<frame_result*, pending_mutation>::const_iterator pending =
                 pending_mutations_.begin();
             pending != pending_mutations_.end(); ++pending) {
            if (!pending->first->done() && pending->second.kind == pending_mutation::updating &&
                pending->second.lobby_id == entry->infos.lobby_id &&
                pending->second.local_membership_epoch == entry->local_membership_epoch) {
                earlier_private_updates.push_back(&pending->second);
            }
        }
        std::sort(earlier_private_updates.begin(), earlier_private_updates.end(),
                  [](const pending_mutation* left, const pending_mutation* right) {
                      return left->request_id < right->request_id;
        });
        for (std::size_t i = 0; i < earlier_private_updates.size(); ++i) {
            // Reserve the union of in-flight additions in either visibility store. Do not credit
            // another request's uncommitted deletes: that request can fail or arrive later while
            // this one succeeds independently.
            for (std::size_t s = 0;
                 s < earlier_private_updates[i]->projected_member_set.size(); ++s) {
                const session_attribute& reserved =
                    earlier_private_updates[i]->projected_member_set[s];
                if (is_public_attribute(reserved)) {
                    remove_attribute(effective_private_member_attributes, reserved.key);
                    upsert_attribute(effective_public_member_attributes, reserved);
                } else {
                    remove_attribute(effective_public_member_attributes, reserved.key);
                    upsert_attribute(effective_private_member_attributes, reserved);
                }
            }
        }
        apply_attribute_deltas(effective_public_member_attributes,
                               effective_private_member_attributes, object->member_set,
                               object->member_deleted);
    }
    const std::string& effective_bucket_id =
        object->bucket_id_dirty ? object->infos.bucket_id : entry->infos.bucket_id;
    const i32 effective_permission_level = object->permission_level_dirty
                                               ? object->infos.permission_level
                                               : entry->infos.permission_level;
    if (effective_bucket_id.size() > max_wire_bucket_length ||
        effective_permission_level <
            static_cast<i32>(EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED) ||
        effective_permission_level >
            static_cast<i32>(EOS_ELobbyPermissionLevel::EOS_LPL_INVITEONLY) ||
        effective_max_members == 0 ||
        effective_max_members > EOS_LOBBY_MAX_LOBBY_MEMBERS ||
        effective_max_members < entry->infos.members.size() ||
        combined_attribute_count(effective_public_lobby_attributes,
                                 effective_private_lobby_attributes) >
            EOS_LOBBYMODIFICATION_MAX_ATTRIBUTES ||
        combined_attribute_count(effective_public_member_attributes,
                                 effective_private_member_attributes) >
            EOS_LOBBYMODIFICATION_MAX_ATTRIBUTES ||
        string_value_bytes(effective_public_lobby_attributes) +
                string_value_bytes(effective_private_lobby_attributes) >
            max_lobby_value_bytes ||
        string_value_bytes(effective_public_member_attributes) +
                string_value_bytes(effective_private_member_attributes) >
            max_member_value_bytes) {
        deliver_id(cb_update, sizeof(EOS_Lobby_UpdateLobbyCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_InvalidParameters, object->lobby_id);
        return;
    }

    if (is_owner) {
        // Prepare the next snapshot without exposing it. A full callback queue rejects the whole
        // operation, including its revision change and member/lobby attributes.
        lobby candidate = *entry;
        if (object->bucket_id_dirty) {
            candidate.infos.bucket_id = object->infos.bucket_id;
        }
        if (object->permission_level_dirty) {
            candidate.infos.permission_level = object->infos.permission_level;
        }
        if (object->max_members_dirty) {
            candidate.infos.max_members = object->infos.max_members;
        }
        if (object->allow_invites_dirty) {
            candidate.infos.allow_invites = object->infos.allow_invites;
        }
        candidate.infos.attributes = effective_public_lobby_attributes;
        candidate.private_lobby_attributes = effective_private_lobby_attributes;
        lobby_member* candidate_self =
            find_member(candidate.infos, settings_.product_user_id());
        if (candidate_self != 0) {
            candidate_self->attributes = effective_public_member_attributes;
            candidate.private_member_attributes = effective_private_member_attributes;
        }
        candidate.infos.available_slots = open_slots_of(candidate.infos);
        ++candidate.infos.revision;
        if (candidate_self != 0) {
            candidate_self->revision = candidate.infos.revision;
        }
        if (!deliver_id(cb_update, sizeof(EOS_Lobby_UpdateLobbyCallbackInfo),
                        reinterpret_cast<completion_delegate>(delegate), client_data,
                        EOS_EResult::EOS_Success, candidate.infos.lobby_id)) {
            return;
        }
        *entry = candidate;
        broadcast_lobby(*entry);
        // The authoritative local snapshot changed synchronously once the success completion was
        // admitted. Genuine EOS also queues one local LobbyUpdateReceived for this owner update;
        // RoR2 uses it to re-read the retained details handle on a later Tick.
        fire_lobby_update(callbacks_, this, entry->infos.lobby_id);
    } else if (self == 0 || self->revision == 0) {
        deliver_id(cb_update, sizeof(EOS_Lobby_UpdateLobbyCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_NotFound, entry->infos.lobby_id);
    } else {
        // A member's own change goes to the host, which is the source of truth and rebroadcasts.
        // Keep our installed snapshot unchanged until that authenticated echo arrives. Otherwise
        // the diff sees the optimistic copy as already current and suppresses the member-update
        // notification the caller is waiting for.
        lobby_member_update update;
        update.request_id = allocate_request_id();
        update.lobby_id = entry->infos.lobby_id;
        update.incarnation = entry->infos.incarnation;
        update.expected_lobby_revision = entry->infos.revision;
        update.member = *self;
        // The host receives a complete replacement of this member's public record. Private deltas
        // remain local and are committed only after the authenticated success response below.
        update.member.attributes = public_attributes(effective_public_member_attributes);
        byte_writer writer;
        serialize(writer, update);

        std::unique_ptr<frame_result> result(new frame_result());
        void* payload = result->create_callback(
            cb_update, sizeof(EOS_Lobby_UpdateLobbyCallbackInfo),
            reinterpret_cast<completion_delegate>(delegate));
        common_completion_prefix* prefix = static_cast<common_completion_prefix*>(payload);
        prefix->client_data = client_data;
        char** id_field = reinterpret_cast<char**>(static_cast<char*>(payload) +
                                                   sizeof(common_completion_prefix));
        *id_field = const_cast<char*>(duplicate(entry->infos.lobby_id));

        pending_mutation pending;
        pending.kind = pending_mutation::updating;
        pending.request_id = update.request_id;
        pending.local_membership_epoch = entry->local_membership_epoch;
        pending.lobby_id = update.lobby_id;
        pending.target_authority = entry->infos.owner_id;
        pending.request_type = message_type::lobby_member_update;
        pending.request_payload = writer.data();
        pending.projected_member_set = object->member_set;
        pending.projected_member_deleted = object->member_deleted;
        for (std::size_t i = 0; i < object->member_deleted.size(); ++i) {
            pending.private_member_deleted.push_back(object->member_deleted[i]);
        }
        for (std::size_t i = 0; i < object->member_set.size(); ++i) {
            if (is_public_attribute(object->member_set[i])) {
                pending.private_member_deleted.push_back(object->member_set[i].key);
            } else {
                upsert_attribute(pending.private_member_set, object->member_set[i]);
            }
        }
        const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
        pending.next_retry = now;
        pending.deadline = now + mutation_timeout;
        frame_result* const pending_result = result.get();
        pending_mutations_[pending_result] = pending;
        if (!callbacks_.add_callback(this, std::move(result))) {
            return;
        }
        std::map<frame_result*, pending_mutation>::iterator retained =
            pending_mutations_.find(pending_result);
        if (retained != pending_mutations_.end()) {
            send_pending_mutation(retained->second);
        }
    }
}

void sdk_lobby::promote_member(const EOS_Lobby_PromoteMemberOptions* options, void* client_data,
                               EOS_Lobby_OnPromoteMemberCallback delegate) {
    if (delegate == 0) {
        return;
    }
    if (options != 0 &&
        !version_ok(options->ApiVersion, EOS_LOBBY_PROMOTEMEMBER_API_LATEST)) {
        deliver_id(cb_promote, sizeof(EOS_Lobby_PromoteMemberCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_IncompatibleVersion, std::string());
        return;
    }
    if (options == 0 || options->LobbyId == 0 || !is_local_user(options->LocalUserId) ||
        !id_registry::instance().owns_product_user_id(options->TargetUserId)) {
        deliver_id(cb_promote, sizeof(EOS_Lobby_PromoteMemberCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_InvalidParameters, std::string());
        return;
    }
    const std::string lobby_id = options->LobbyId;
    lobby* entry = find_lobby(lobby_id);
    if (entry == 0 || !is_game_visible(*entry)) {
        deliver_id(cb_promote, sizeof(EOS_Lobby_PromoteMemberCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_NotFound, lobby_id);
        return;
    }
    if (entry->local_state != lobby::hosting) {
        deliver_id(cb_promote, sizeof(EOS_Lobby_PromoteMemberCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_Lobby_NotOwner, lobby_id);
        return;
    }
    const std::string target = options->TargetUserId->id_str;
    if (target == settings_.product_user_id()) {
        // Promoting the current owner cannot change ownership. Treat it as an invalid request
        // instead of converting our local state to joined and leaving the lobby with no host.
        deliver_id(cb_promote, sizeof(EOS_Lobby_PromoteMemberCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_InvalidParameters, lobby_id);
        return;
    }
    if (find_member(entry->infos, target) == 0) {
        deliver_id(cb_promote, sizeof(EOS_Lobby_PromoteMemberCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_NotFound, lobby_id);
        return;
    }
    if (has_provisional_join(*entry)) {
        deliver_id(cb_promote, sizeof(EOS_Lobby_PromoteMemberCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_AlreadyPending, lobby_id);
        return;
    }
    lobby_infos promoted = entry->infos;
    promoted.owner_id = target;
    ++promoted.revision;
    if (!can_retain_snapshot_for_members(promoted, std::string())) {
        deliver_id(cb_promote, sizeof(EOS_Lobby_PromoteMemberCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_TooManyRequests, lobby_id);
        return;
    }
    if (!deliver_id(cb_promote, sizeof(EOS_Lobby_PromoteMemberCallbackInfo),
                    reinterpret_cast<completion_delegate>(delegate), client_data,
                    EOS_EResult::EOS_Success, lobby_id)) {
        return;
    }
    // The former host stays a member; the lobby simply has a new owner, which we no longer are.
    entry->infos.owner_id = target;
    ++entry->infos.revision;
    entry->local_state = lobby::joined;
    refresh_cached_join_verdicts(*entry, false);
    broadcast_lobby(*entry);
    fire_member_status(callbacks_, this, lobby_id, target, EOS_ELobbyMemberStatus::EOS_LMS_PROMOTED);
    fire_lobby_update(callbacks_, this, lobby_id);
}

void sdk_lobby::kick_member(const EOS_Lobby_KickMemberOptions* options, void* client_data,
                            EOS_Lobby_OnKickMemberCallback delegate) {
    if (delegate == 0) {
        return;
    }
    if (options != 0 &&
        !version_ok(options->ApiVersion, EOS_LOBBY_KICKMEMBER_API_LATEST)) {
        deliver_id(cb_kick, sizeof(EOS_Lobby_KickMemberCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_IncompatibleVersion, std::string());
        return;
    }
    if (options == 0 || options->LobbyId == 0 || !is_local_user(options->LocalUserId) ||
        !id_registry::instance().owns_product_user_id(options->TargetUserId)) {
        deliver_id(cb_kick, sizeof(EOS_Lobby_KickMemberCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_InvalidParameters, std::string());
        return;
    }
    const std::string lobby_id = options->LobbyId;
    lobby* entry = find_lobby(lobby_id);
    if (entry == 0 || entry->local_state != lobby::hosting) {
        deliver_id(cb_kick, sizeof(EOS_Lobby_KickMemberCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   (entry == 0 || !is_game_visible(*entry))
                       ? EOS_EResult::EOS_NotFound
                       : EOS_EResult::EOS_Lobby_NotOwner,
                   lobby_id);
        return;
    }
    const std::string target = options->TargetUserId->id_str;
    if (target == entry->infos.owner_id || find_member(entry->infos, target) == 0) {
        deliver_id(cb_kick, sizeof(EOS_Lobby_KickMemberCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_InvalidParameters, lobby_id);
        return;
    }
    if (!deliver_id(cb_kick, sizeof(EOS_Lobby_KickMemberCallbackInfo),
                    reinterpret_cast<completion_delegate>(delegate), client_data,
                    EOS_EResult::EOS_Success, lobby_id)) {
        return;
    }
    for (std::size_t i = 0; i < entry->infos.members.size(); i++) {
        if (entry->infos.members[i].user_id == target) {
            entry->infos.members.erase(entry->infos.members.begin() + i);
            break;
        }
    }
    entry->infos.available_slots = open_slots_of(entry->infos);
    ++entry->infos.revision;
    erase_provisional_join(target, lobby_id, entry->infos.incarnation);
    refresh_cached_join_verdicts(*entry, false);
    // Tell the kicked player it is out, then bring the rest up to date.
    lobby_destroy gone;
    gone.lobby_id = lobby_id;
    gone.incarnation = entry->infos.incarnation;
    gone.revision = entry->infos.revision;
    gone.reason = static_cast<i32>(EOS_ELobbyMemberStatus::EOS_LMS_KICKED);
    byte_writer writer;
    serialize(writer, gone);
    publish_to(target, message_type::lobby_destroy, writer,
               gone.lobby_id, gone.incarnation, gone.revision);
    broadcast_lobby(*entry);
    fire_member_status(callbacks_, this, lobby_id, target, EOS_ELobbyMemberStatus::EOS_LMS_KICKED);
    fire_lobby_update(callbacks_, this, lobby_id);
}

// --- Joining ---

void sdk_lobby::join_lobby(const EOS_Lobby_JoinLobbyOptions* options, void* client_data,
                           EOS_Lobby_OnJoinLobbyCallback delegate) {
    if (delegate == 0) {
        return;
    }
    if (options != 0 &&
        !version_ok(options->ApiVersion, EOS_LOBBY_JOINLOBBY_API_LATEST)) {
        deliver_id(cb_join, sizeof(EOS_Lobby_JoinLobbyCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_IncompatibleVersion, std::string());
        return;
    }
    if (options != 0 && options->ApiVersion >= joinlobby_with_local_rtc_options &&
        !lobby_local_rtc_options_version_ok(options->LocalRTCOptions)) {
        deliver_id(cb_join, sizeof(EOS_Lobby_JoinLobbyCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_IncompatibleVersion, std::string());
        return;
    }
    details_object* details =
        (options != 0) ? details_.find(options->LobbyDetailsHandle) : 0;
    if (details == 0 || !is_local_user(options->LocalUserId)) {
        deliver_id(cb_join, sizeof(EOS_Lobby_JoinLobbyCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_InvalidParameters, std::string());
        return;
    }
    const lobby_infos& target = *details_infos(options->LobbyDetailsHandle);
    if (find_lobby(target.lobby_id) != 0) {
        deliver_id(cb_join, sizeof(EOS_Lobby_JoinLobbyCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_Lobby_PresenceLobbyExists, target.lobby_id);
        return;
    }
    if (pending_joins_.size() + quarantined_join_cleanups_.size() >= max_join_operations_) {
        deliver_id(cb_join, sizeof(EOS_Lobby_JoinLobbyCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_TooManyRequests, target.lobby_id);
        return;
    }
    if (!connect_.is_known_peer(target.owner_id)) {
        deliver_id(cb_join, sizeof(EOS_Lobby_JoinLobbyCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_Lobby_NotOwner, target.lobby_id);
        return;
    }

    start_join(target, options->LocalUserId, {}, details->by_accept,
               sizeof(EOS_Lobby_JoinLobbyCallbackInfo), client_data,
               reinterpret_cast<completion_delegate>(delegate));
}

void sdk_lobby::join_lobby_by_id(const EOS_Lobby_JoinLobbyByIdOptions* options, void* client_data,
                                 EOS_Lobby_OnJoinLobbyByIdCallback delegate) {
    if (delegate == 0) {
        return;
    }
    if (options != 0 &&
        !version_ok(options->ApiVersion, EOS_LOBBY_JOINLOBBYBYID_API_LATEST)) {
        deliver_id(cb_join, sizeof(EOS_Lobby_JoinLobbyByIdCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_IncompatibleVersion, std::string());
        return;
    }
    if (options != 0 && options->ApiVersion >= joinlobbybyid_with_local_rtc_options &&
        !lobby_local_rtc_options_version_ok(options->LocalRTCOptions)) {
        deliver_id(cb_join, sizeof(EOS_Lobby_JoinLobbyByIdCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_IncompatibleVersion, std::string());
        return;
    }
    if (options == 0 || options->LobbyId == 0 || !is_local_user(options->LocalUserId)) {
        deliver_id(cb_join, sizeof(EOS_Lobby_JoinLobbyByIdCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_InvalidParameters, std::string());
        return;
    }
    const std::string lobby_id = options->LobbyId;
    if (!bounded_nonempty_string(lobby_id, max_wire_lobby_id_length)) {
        deliver_id(cb_join, sizeof(EOS_Lobby_JoinLobbyByIdCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_InvalidParameters, lobby_id);
        return;
    }
    if (find_lobby(lobby_id) != 0) {
        deliver_id(cb_join, sizeof(EOS_Lobby_JoinLobbyByIdCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_Lobby_PresenceLobbyExists, lobby_id);
        return;
    }

    std::set<std::string> peers = connected_peers_;
    peers.erase(settings_.product_user_id());
    if (peers.empty()) {
        deliver_id(cb_join, sizeof(EOS_Lobby_JoinLobbyByIdCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_NotFound, lobby_id);
        return;
    }
    if (pending_joins_.size() + quarantined_join_cleanups_.size() >= max_join_operations_) {
        deliver_id(cb_join, sizeof(EOS_Lobby_JoinLobbyByIdCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_TooManyRequests, lobby_id);
        return;
    }

    lobby_infos target;
    target.lobby_id = lobby_id;
    start_join(std::move(target), options->LocalUserId, std::move(peers), false,
               sizeof(EOS_Lobby_JoinLobbyByIdCallbackInfo), client_data,
               reinterpret_cast<completion_delegate>(delegate));
}

void sdk_lobby::start_join(lobby_infos target, EOS_ProductUserId local_user,
                           std::set<std::string> probe_peers, bool by_accept,
                           std::size_t info_size, void* client_data,
                           completion_delegate delegate) {
    lobby joining;
    joining.local_user = local_user->id_str;
    joining.local_membership_epoch = allocate_membership_epoch();
    joining.infos = std::move(target);

    std::unique_ptr<frame_result> result(new frame_result());
    void* payload = result->create_callback(cb_join, info_size, delegate);
    common_completion_prefix* prefix = static_cast<common_completion_prefix*>(payload);
    prefix->client_data = client_data;
    char** id_field = reinterpret_cast<char**>(static_cast<char*>(payload) +
                                               sizeof(common_completion_prefix));
    *id_field = const_cast<char*>(duplicate(joining.infos.lobby_id));
    pending_join pending;
    pending.request.request_id = allocate_request_id();
    pending.request.lobby_id = joining.infos.lobby_id;
    pending.probing_by_id = !probe_peers.empty();
    pending.request.by_id = pending.probing_by_id;
    pending.request.by_accept = by_accept;
    pending.request.incarnation = pending.probing_by_id ? 0 : joining.infos.incarnation;
    pending.request.member.user_id = joining.local_user;
    pending.local_membership_epoch = joining.local_membership_epoch;
    pending.target_authority = joining.infos.owner_id;
    pending.awaiting_probe_peers = std::move(probe_peers);
    pending.deadline = std::chrono::steady_clock::now() + join_timeout;
    frame_result* const pending_result = result.get();
    pending_joins_.emplace(pending_result, std::move(pending));
    if (!callbacks_.add_callback(this, std::move(result))) {
        return;
    }
    std::map<frame_result*, pending_join>::iterator retained =
        pending_joins_.find(pending_result);
    if (retained == pending_joins_.end()) {
        return;
    }
    lobbies_.emplace(retained->second.request.lobby_id, std::move(joining));
    send_pending_join(retained->second);
}

// --- Search ---

EOS_EResult sdk_lobby::create_lobby_search(const EOS_Lobby_CreateLobbySearchOptions* options,
                                           EOS_HLobbySearch* out) {
    if (out == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    *out = 0;
    if (options == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (!version_ok(options->ApiVersion, EOS_LOBBY_CREATELOBBYSEARCH_API_LATEST)) {
        return EOS_EResult::EOS_IncompatibleVersion;
    }
    if (options->MaxResults == 0 || options->MaxResults > EOS_LOBBY_MAX_SEARCH_RESULTS) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    std::unique_ptr<search_object> object(new search_object());
    object->query.max_results = options->MaxResults;
    *out = reinterpret_cast<EOS_HLobbySearch>(searches_.add(std::move(object)));
    return EOS_EResult::EOS_Success;
}

EOS_EResult sdk_lobby::search_set_lobby_id(void* handle,
                                           const EOS_LobbySearch_SetLobbyIdOptions* options) {
    if (options == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (!version_ok(options->ApiVersion, EOS_LOBBYSEARCH_SETLOBBYID_API_LATEST)) {
        return EOS_EResult::EOS_IncompatibleVersion;
    }
    search_object* object = searches_.find(handle);
    if (object == 0 || options->LobbyId == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (!bounded_nonempty_string(options->LobbyId, max_wire_lobby_id_length)) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    object->query.lobby_id = options->LobbyId;
    return EOS_EResult::EOS_Success;
}

EOS_EResult sdk_lobby::search_set_target_user(void* handle,
                                              const EOS_LobbySearch_SetTargetUserIdOptions* options) {
    if (options == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (!version_ok(options->ApiVersion, EOS_LOBBYSEARCH_SETTARGETUSERID_API_LATEST)) {
        return EOS_EResult::EOS_IncompatibleVersion;
    }
    search_object* object = searches_.find(handle);
    if (object == 0 ||
        !id_registry::instance().owns_product_user_id(options->TargetUserId)) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (!bounded_nonempty_string(options->TargetUserId->id_str, max_wire_user_id_length)) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    object->query.target_user_id = options->TargetUserId->id_str;
    return EOS_EResult::EOS_Success;
}

EOS_EResult sdk_lobby::search_set_parameter(void* handle,
                                            const EOS_LobbySearch_SetParameterOptions* options) {
    if (options == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (!version_ok(options->ApiVersion, EOS_LOBBYSEARCH_SETPARAMETER_API_LATEST)) {
        return EOS_EResult::EOS_IncompatibleVersion;
    }
    if (options->Parameter != 0 &&
        !version_ok(options->Parameter->ApiVersion, EOS_LOBBY_ATTRIBUTEDATA_API_LATEST)) {
        return EOS_EResult::EOS_IncompatibleVersion;
    }
    search_object* object = searches_.find(handle);
    if (object == 0 || options->Parameter == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    search_parameter parameter;
    if (!read_attribute(options->Parameter, parameter.attribute)) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    parameter.comparison_op = static_cast<i32>(options->ComparisonOp);
    if (parameter.comparison_op < static_cast<i32>(EOS_EComparisonOp::EOS_CO_EQUAL) ||
        parameter.comparison_op >= static_cast<i32>(EOS_EComparisonOp::EOS_CO_SIZE)) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    for (std::size_t i = 0; i < object->query.parameters.size(); i++) {
        if (object->query.parameters[i].attribute.key == parameter.attribute.key) {
            object->query.parameters[i] = std::move(parameter);
            return EOS_EResult::EOS_Success;
        }
    }
    if (object->query.parameters.size() >= EOS_LOBBYMODIFICATION_MAX_ATTRIBUTES) {
        return EOS_EResult::EOS_LimitExceeded;
    }
    object->query.parameters.push_back(std::move(parameter));
    return EOS_EResult::EOS_Success;
}

EOS_EResult sdk_lobby::search_remove_parameter(void* handle,
                                               const EOS_LobbySearch_RemoveParameterOptions* options) {
    if (options == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (!version_ok(options->ApiVersion, EOS_LOBBYSEARCH_REMOVEPARAMETER_API_LATEST)) {
        return EOS_EResult::EOS_IncompatibleVersion;
    }
    search_object* object = searches_.find(handle);
    if (object == 0 || options->Key == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    const i32 op = static_cast<i32>(options->ComparisonOp);
    for (std::size_t i = 0; i < object->query.parameters.size(); i++) {
        if (object->query.parameters[i].attribute.key == options->Key &&
            object->query.parameters[i].comparison_op == op) {
            object->query.parameters.erase(object->query.parameters.begin() + i);
            return EOS_EResult::EOS_Success;
        }
    }
    return EOS_EResult::EOS_NotFound;
}

EOS_EResult sdk_lobby::search_set_max_results(void* handle,
                                              const EOS_LobbySearch_SetMaxResultsOptions* options) {
    if (options == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (!version_ok(options->ApiVersion, EOS_LOBBYSEARCH_SETMAXRESULTS_API_LATEST)) {
        return EOS_EResult::EOS_IncompatibleVersion;
    }
    search_object* object = searches_.find(handle);
    if (object == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (options->MaxResults == 0 || options->MaxResults > EOS_LOBBY_MAX_SEARCH_RESULTS) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    object->query.max_results = options->MaxResults;
    return EOS_EResult::EOS_Success;
}

void sdk_lobby::search_find(void* handle, const EOS_LobbySearch_FindOptions* options,
                            void* client_data, EOS_LobbySearch_OnFindCallback delegate) {
    if (delegate == 0) {
        return;
    }
    if (options != 0 &&
        !version_ok(options->ApiVersion, EOS_LOBBYSEARCH_FIND_API_LATEST)) {
        deliver_result(cb_find, sizeof(EOS_LobbySearch_FindCallbackInfo),
                       reinterpret_cast<completion_delegate>(delegate), client_data,
                       EOS_EResult::EOS_IncompatibleVersion);
        return;
    }
    search_object* object = searches_.find(handle);
    if (object == 0 || options == 0 || !is_local_user(options->LocalUserId)) {
        deliver_result(cb_find, sizeof(EOS_LobbySearch_FindCallbackInfo),
                       reinterpret_cast<completion_delegate>(delegate), client_data,
                       EOS_EResult::EOS_InvalidParameters);
        return;
    }
    if (!has_one_search_mode(object->query)) {
        deliver_result(cb_find, sizeof(EOS_LobbySearch_FindCallbackInfo),
                       reinterpret_cast<completion_delegate>(delegate), client_data,
                       EOS_EResult::EOS_InvalidParameters);
        return;
    }
    if (object->searching) {
        deliver_result(cb_find, sizeof(EOS_LobbySearch_FindCallbackInfo),
                       reinterpret_cast<completion_delegate>(delegate), client_data,
                       EOS_EResult::EOS_AlreadyPending);
        return;
    }

    // Prepare the next search entirely off-object. A completed result set remains readable until
    // the new Find has actually secured a callback slot; callback backpressure must reject the
    // operation, not erase the caller's last successful results.
    lobby_search query = object->query;
    char id[32];
    std::snprintf(id, sizeof(id), "%llu", static_cast<unsigned long long>(next_search_id_));
    query.search_id = id;
    std::vector<lobby_infos> results = hosted_search_results(query);
    // A target user may be an ordinary member; only the lobby authority advertises it. Query every
    // connected authority candidate and let each host apply the roster predicate.
    std::set<std::string> awaiting = connected_peers_;
    byte_writer request_payload;
    if (!awaiting.empty()) {
        serialize(request_payload, query);
    }

    std::unique_ptr<frame_result> result(new frame_result());
    void* payload = result->create_callback(cb_find, sizeof(EOS_LobbySearch_FindCallbackInfo),
                                            reinterpret_cast<completion_delegate>(delegate));
    common_completion_prefix* prefix = static_cast<common_completion_prefix*>(payload);
    prefix->result_code = EOS_EResult::EOS_Success;
    prefix->client_data = client_data;
    frame_result* const pending_result = result.get();
    pending_finds_[pending_result] = handle;
    if (!callbacks_.add_callback(this, std::move(result)) ||
        pending_finds_.find(pending_result) == pending_finds_.end()) {
        return;
    }

    // A dropped completion must not leave a search running or put an unobservable request on the
    // wire. Only an operation with a retained callback transitions to searching and contacts peers.
    ++next_search_id_;
    object->active_query = std::move(query);
    object->request_payload = std::move(request_payload);
    object->results.swap(results);
    object->awaiting.swap(awaiting);
    object->searching = true;
    const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
    object->next_retry = now + retry_interval;
    object->deadline = now + search_timeout;
    send_search_to_awaited_peers(*object);
    global_tracer().record_search("lobby_started", std::string(), object->awaiting.size());
}

void sdk_lobby::send_search_to_awaited_peers(const search_object& search) {
    for (const std::string& peer : search.awaiting) {
        send_to(peer, message_type::lobby_search, search.request_payload);
    }
}

u32 sdk_lobby::search_result_count(
    void* handle, const EOS_LobbySearch_GetSearchResultCountOptions* options) const {
    if (options == 0 ||
        !version_ok(options->ApiVersion, EOS_LOBBYSEARCH_GETSEARCHRESULTCOUNT_API_LATEST)) {
        return 0;
    }
    const search_object* object = searches_.find(handle);
    return (object != 0 && !object->searching) ? static_cast<u32>(object->results.size()) : 0;
}

EOS_EResult sdk_lobby::search_copy_result(
    void* handle, const EOS_LobbySearch_CopySearchResultByIndexOptions* options,
    EOS_HLobbyDetails* out) {
    if (out == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    *out = 0;
    if (options != 0 &&
        !version_ok(options->ApiVersion, EOS_LOBBYSEARCH_COPYSEARCHRESULTBYINDEX_API_LATEST)) {
        return EOS_EResult::EOS_IncompatibleVersion;
    }
    search_object* object = searches_.find(handle);
    if (object == 0 || options == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (object->searching || options->LobbyIndex >= object->results.size()) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    std::unique_ptr<details_object> copy(new details_object());
    copy->infos = object->results[options->LobbyIndex];
    const lobby* local = find_lobby(copy->infos.lobby_id);
    if (local != 0 && is_game_visible(*local) &&
        local->infos.owner_id == copy->infos.owner_id &&
        local->infos.incarnation == copy->infos.incarnation) {
        copy->private_lobby_attributes = local->private_lobby_attributes;
        copy->private_member_attributes = local->private_member_attributes;
        copy->local_user = local->local_user;
    }
    *out = reinterpret_cast<EOS_HLobbyDetails>(details_.add(std::move(copy)));
    return EOS_EResult::EOS_Success;
}

void sdk_lobby::search_release(void* handle) {
    searches_.release(handle);
}

EOS_EResult sdk_lobby::copy_lobby_details_handle(
    const EOS_Lobby_CopyLobbyDetailsHandleOptions* options, EOS_HLobbyDetails* out) {
    if (out == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    *out = 0;
    if (options == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (!version_ok(options->ApiVersion, EOS_LOBBY_COPYLOBBYDETAILSHANDLE_API_LATEST)) {
        return EOS_EResult::EOS_IncompatibleVersion;
    }
    if (options->LobbyId == 0 || !is_local_user(options->LocalUserId)) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    const lobby* entry = find_lobby(options->LobbyId);
    if (entry == 0 || !is_game_visible(*entry)) {
        return EOS_EResult::EOS_NotFound;
    }
    std::unique_ptr<details_object> copy(new details_object());
    copy->infos = entry->infos;
    copy->private_lobby_attributes = entry->private_lobby_attributes;
    copy->private_member_attributes = entry->private_member_attributes;
    copy->local_user = entry->local_user;
    copy->live_lobby_id = entry->infos.lobby_id;
    *out = reinterpret_cast<EOS_HLobbyDetails>(details_.add(std::move(copy)));
    return EOS_EResult::EOS_Success;
}

// --- Companion join path ---

EOS_NotificationId sdk_lobby::add_notify_join_lobby_accepted(
    const EOS_Lobby_AddNotifyJoinLobbyAcceptedOptions* options, void* client_data,
    EOS_Lobby_OnJoinLobbyAcceptedCallback delegate) {
    if (options == 0 ||
        !version_ok(options->ApiVersion, EOS_LOBBY_ADDNOTIFYJOINLOBBYACCEPTED_API_LATEST) ||
        delegate == 0) {
        return EOS_INVALID_NOTIFICATIONID;
    }
    std::unique_ptr<frame_result> result(new frame_result());
    void* payload = result->create_callback(cb_notify_join_accepted,
                                            sizeof(EOS_Lobby_JoinLobbyAcceptedCallbackInfo),
                                            reinterpret_cast<completion_delegate>(delegate));
    EOS_Lobby_JoinLobbyAcceptedCallbackInfo* info =
        static_cast<EOS_Lobby_JoinLobbyAcceptedCallbackInfo*>(payload);
    info->ClientData = client_data;
    info->LocalUserId = 0;
    info->UiEventId = 0;
    return callbacks_.add_notification(this, std::move(result), "JoinLobbyAccepted");
}

void sdk_lobby::fire_join_lobby_accepted(EOS_ProductUserId local_user, EOS_UI_EventId ui_event) {
    std::vector<EOS_NotificationId> ids = callbacks_.notification_ids(this, cb_notify_join_accepted);
    for (std::size_t n = 0; n < ids.size(); n++) {
        std::unique_ptr<frame_result> note = callbacks_.clone_notification(this, ids[n]);
        if (!note) {
            continue;
        }
        EOS_Lobby_JoinLobbyAcceptedCallbackInfo* info =
            note->get_callback<EOS_Lobby_JoinLobbyAcceptedCallbackInfo>();
        info->LocalUserId = local_user;
        info->UiEventId = ui_event;
        callbacks_.queue_notification(this, ids[n], std::move(note));
    }
}

EOS_EResult sdk_lobby::copy_lobby_details_by_ui_event(
    const EOS_Lobby_CopyLobbyDetailsHandleByUiEventIdOptions* options, EOS_HLobbyDetails* out) {
    if (out == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    *out = 0;
    if (options == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (!version_ok(options->ApiVersion, EOS_LOBBY_COPYLOBBYDETAILSHANDLEBYUIEVENTID_API_LATEST)) {
        return EOS_EResult::EOS_IncompatibleVersion;
    }
    const ui_event_store::entry* event = ui_events_.find(options->UiEventId);
    if (event == 0) {
        return EOS_EResult::EOS_NotFound;
    }
    // A snapshot handle, exactly like search_copy_result: the details follow the immutable snapshot
    // the event was accepted against, and a later JoinLobby with it meets the host over the mesh.
    std::unique_ptr<details_object> copy(new details_object());
    copy->infos = event->infos;
    copy->by_accept = true;
    *out = reinterpret_cast<EOS_HLobbyDetails>(details_.add(std::move(copy)));
    return EOS_EResult::EOS_Success;
}

void sdk_lobby::begin_join_accept(EOS_ProductUserId target_peer, EOS_ProductUserId local_user) {
    if (target_peer == 0 || local_user == 0) {
        return;
    }
    pending_accept pending;
    pending.target_peer = target_peer->id_str;
    pending.local_user = local_user->id_str;
    char id[32];
    std::snprintf(id, sizeof(id), "%llu", static_cast<unsigned long long>(next_search_id_++));
    pending.search_id = id;
    pending.ticks_left = accept_tick_budget;
    pending_accepts_.push_back(pending);

    // A by-user search aimed at exactly that peer: it reaches only the host, and its answer is
    // filtered to lobbies the host actually owns -- the same authority check search_find uses.
    lobby_search query;
    query.search_id = pending.search_id;
    query.target_user_id = pending.target_peer;
    query.by_accept = true;
    query.max_results = 1;
    byte_writer writer;
    serialize(writer, query);
    send_to(pending.target_peer, message_type::lobby_search, writer);
}

EOS_EResult sdk_lobby::get_rtc_room_name(const EOS_Lobby_GetRTCRoomNameOptions* options,
                                         char* out_buffer, u32* inout_buffer_length) const {
    if (inout_buffer_length == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (options == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (!version_ok(options->ApiVersion, EOS_LOBBY_GETRTCROOMNAME_API_LATEST)) {
        return EOS_EResult::EOS_IncompatibleVersion;
    }
    if (options->LobbyId == 0 || !is_local_user(options->LocalUserId)) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    const lobby* entry = find_lobby(options->LobbyId);
    if (entry == 0 || !is_game_visible(*entry)) {
        return EOS_EResult::EOS_NotFound;
    }
    if (!entry->infos.rtc_enabled) {
        return EOS_EResult::EOS_Disabled;
    }
    // The room name is the lobby id with a fixed prefix; the voice room itself is not carried.
    const std::string name = std::string("rtc:") + entry->infos.lobby_id;
    const u32 needed = static_cast<u32>(name.size()) + 1;
    if (out_buffer == 0 || *inout_buffer_length < needed) {
        *inout_buffer_length = needed;
        return EOS_EResult::EOS_LimitExceeded;
    }
    std::memcpy(out_buffer, name.c_str(), name.size() + 1);
    *inout_buffer_length = needed;
    return EOS_EResult::EOS_Success;
}

EOS_EResult sdk_lobby::is_rtc_room_connected(
    const EOS_Lobby_IsRTCRoomConnectedOptions* options, EOS_Bool* out_is_connected) const {
    if (out_is_connected != 0) {
        *out_is_connected = EOS_FALSE;
    }
    if (options == 0 || out_is_connected == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (!version_ok(options->ApiVersion, EOS_LOBBY_ISRTCROOMCONNECTED_API_LATEST)) {
        return EOS_EResult::EOS_IncompatibleVersion;
    }
    if (options->LobbyId == 0 || !is_local_user(options->LocalUserId)) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    const lobby* entry = find_lobby(options->LobbyId);
    if (entry == 0 || !is_game_visible(*entry)) {
        return EOS_EResult::EOS_NotFound;
    }
    if (!entry->infos.rtc_enabled) {
        return EOS_EResult::EOS_Disabled;
    }
    return EOS_EResult::EOS_Success; // voice rooms are not carried, so the output remains false
}

// --- Notifications ---

EOS_NotificationId sdk_lobby::add_notify_lobby_update_received(
    const EOS_Lobby_AddNotifyLobbyUpdateReceivedOptions* options, void* client_data,
    EOS_Lobby_OnLobbyUpdateReceivedCallback delegate) {
    if (options == 0 ||
        !version_ok(options->ApiVersion, EOS_LOBBY_ADDNOTIFYLOBBYUPDATERECEIVED_API_LATEST) ||
        delegate == 0) {
        return EOS_INVALID_NOTIFICATIONID;
    }
    std::unique_ptr<frame_result> result(new frame_result());
    void* payload = result->create_callback(cb_notify_update,
                                            sizeof(EOS_Lobby_LobbyUpdateReceivedCallbackInfo),
                                            reinterpret_cast<completion_delegate>(delegate));
    *static_cast<void**>(payload) = client_data;
    return callbacks_.add_notification(this, std::move(result), "LobbyUpdateReceived");
}

EOS_NotificationId sdk_lobby::add_notify_lobby_member_update_received(
    const EOS_Lobby_AddNotifyLobbyMemberUpdateReceivedOptions* options, void* client_data,
    EOS_Lobby_OnLobbyMemberUpdateReceivedCallback delegate) {
    if (options == 0 ||
        !version_ok(options->ApiVersion,
                    EOS_LOBBY_ADDNOTIFYLOBBYMEMBERUPDATERECEIVED_API_LATEST) ||
        delegate == 0) {
        return EOS_INVALID_NOTIFICATIONID;
    }
    std::unique_ptr<frame_result> result(new frame_result());
    void* payload = result->create_callback(cb_notify_member_update,
                                            sizeof(EOS_Lobby_LobbyMemberUpdateReceivedCallbackInfo),
                                            reinterpret_cast<completion_delegate>(delegate));
    *static_cast<void**>(payload) = client_data;
    return callbacks_.add_notification(this, std::move(result), "LobbyMemberUpdateReceived");
}

EOS_NotificationId sdk_lobby::add_notify_lobby_member_status_received(
    const EOS_Lobby_AddNotifyLobbyMemberStatusReceivedOptions* options, void* client_data,
    EOS_Lobby_OnLobbyMemberStatusReceivedCallback delegate) {
    if (options == 0 ||
        !version_ok(options->ApiVersion,
                    EOS_LOBBY_ADDNOTIFYLOBBYMEMBERSTATUSRECEIVED_API_LATEST) ||
        delegate == 0) {
        return EOS_INVALID_NOTIFICATIONID;
    }
    std::unique_ptr<frame_result> result(new frame_result());
    void* payload = result->create_callback(cb_notify_member_status,
                                            sizeof(EOS_Lobby_LobbyMemberStatusReceivedCallbackInfo),
                                            reinterpret_cast<completion_delegate>(delegate));
    *static_cast<void**>(payload) = client_data;
    return callbacks_.add_notification(this, std::move(result), "LobbyMemberStatusReceived");
}

void sdk_lobby::remove_notify(EOS_NotificationId id) {
    callbacks_.remove_notification(this, id);
}

EOS_NotificationId sdk_lobby::add_stub_notification(void* client_data, completion_delegate delegate,
                                                    std::size_t info_size, const char* event) {
    if (delegate == 0) {
        return EOS_INVALID_NOTIFICATIONID;
    }
    std::unique_ptr<frame_result> result(new frame_result());
    void* payload = result->create_callback(cb_notification, info_size, delegate);
    *static_cast<void**>(payload) = client_data;
    return callbacks_.add_notification(this, std::move(result), event);
}

void sdk_lobby::queue_stub_result(void* client_data, completion_delegate delegate,
                                  std::size_t info_size, EOS_EResult code) {
    if (delegate == 0) {
        return;
    }
    std::unique_ptr<frame_result> result(new frame_result());
    void* payload = result->create_callback(cb_stub, info_size, delegate);
    common_completion_prefix* prefix = static_cast<common_completion_prefix*>(payload);
    prefix->result_code = code;
    prefix->client_data = client_data;
    result->set_done(true);
    callbacks_.add_callback(this, std::move(result));
}

// --- LobbyModification sub-handle ---

bool sdk_lobby::can_modify_lobby_wide(const modification_object& object) const {
    if (object.creating) {
        return true;
    }
    const lobby* entry = find_lobby(object.lobby_id);
    return entry != 0 && is_game_visible(*entry) &&
           object.local_membership_epoch != 0 &&
           object.local_membership_epoch == entry->local_membership_epoch &&
           entry->infos.owner_id == object.local_user;
}

EOS_EResult sdk_lobby::modification_set_bucket_id(
    void* handle, const EOS_LobbyModification_SetBucketIdOptions* options) {
    if (options == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (!version_ok(options->ApiVersion, EOS_LOBBYMODIFICATION_SETBUCKETID_API_LATEST)) {
        return EOS_EResult::EOS_IncompatibleVersion;
    }
    modification_object* object = modifications_.find(handle);
    if (object == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (!can_modify_lobby_wide(*object)) {
        return EOS_EResult::EOS_Lobby_NotOwner;
    }
    if (options->BucketId == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (std::strlen(options->BucketId) > max_wire_bucket_length) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    object->infos.bucket_id = options->BucketId;
    object->bucket_id_dirty = true;
    return EOS_EResult::EOS_Success;
}

EOS_EResult sdk_lobby::modification_set_permission_level(
    void* handle, const EOS_LobbyModification_SetPermissionLevelOptions* options) {
    if (options == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (!version_ok(options->ApiVersion,
                    EOS_LOBBYMODIFICATION_SETPERMISSIONLEVEL_API_LATEST)) {
        return EOS_EResult::EOS_IncompatibleVersion;
    }
    modification_object* object = modifications_.find(handle);
    if (object == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (!can_modify_lobby_wide(*object)) {
        return EOS_EResult::EOS_Lobby_NotOwner;
    }
    if (options->PermissionLevel < EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED ||
        options->PermissionLevel > EOS_ELobbyPermissionLevel::EOS_LPL_INVITEONLY) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    object->infos.permission_level = static_cast<i32>(options->PermissionLevel);
    object->permission_level_dirty = true;
    return EOS_EResult::EOS_Success;
}

EOS_EResult sdk_lobby::modification_set_max_members(
    void* handle, const EOS_LobbyModification_SetMaxMembersOptions* options) {
    if (options == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (!version_ok(options->ApiVersion, EOS_LOBBYMODIFICATION_SETMAXMEMBERS_API_LATEST)) {
        return EOS_EResult::EOS_IncompatibleVersion;
    }
    modification_object* object = modifications_.find(handle);
    if (object == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (!can_modify_lobby_wide(*object)) {
        return EOS_EResult::EOS_Lobby_NotOwner;
    }
    const lobby* entry = object->creating ? 0 : find_lobby(object->lobby_id);
    const std::size_t effective_member_count =
        entry != 0 ? entry->infos.members.size() : object->infos.members.size();
    if (options->MaxMembers == 0 || options->MaxMembers > EOS_LOBBY_MAX_LOBBY_MEMBERS ||
        options->MaxMembers < effective_member_count) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    object->infos.max_members = options->MaxMembers;
    object->max_members_dirty = true;
    return EOS_EResult::EOS_Success;
}

EOS_EResult sdk_lobby::modification_set_invites_allowed(
    void* handle, const EOS_LobbyModification_SetInvitesAllowedOptions* options) {
    if (options == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (!version_ok(options->ApiVersion,
                    EOS_LOBBYMODIFICATION_SETINVITESALLOWED_API_LATEST)) {
        return EOS_EResult::EOS_IncompatibleVersion;
    }
    modification_object* object = modifications_.find(handle);
    if (object == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (!can_modify_lobby_wide(*object)) {
        return EOS_EResult::EOS_Lobby_NotOwner;
    }
    object->infos.allow_invites = (options->bInvitesAllowed == EOS_TRUE);
    object->allow_invites_dirty = true;
    return EOS_EResult::EOS_Success;
}

EOS_EResult sdk_lobby::modification_set_allowed_platform_ids(
    void* handle, const EOS_LobbyModification_SetAllowedPlatformIdsOptions* options) {
    if (options == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (!version_ok(options->ApiVersion,
                    EOS_LOBBYMODIFICATION_SETALLOWEDPLATFORMIDS_API_LATEST)) {
        return EOS_EResult::EOS_IncompatibleVersion;
    }
    modification_object* object = modifications_.find(handle);
    if (object == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (!can_modify_lobby_wide(*object)) {
        return EOS_EResult::EOS_Lobby_NotOwner;
    }
    return EOS_EResult::EOS_Success; // platform gating is accepted and ignored
}

EOS_EResult sdk_lobby::modification_add_attribute(
    void* handle, const EOS_LobbyModification_AddAttributeOptions* options) {
    if (options == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (!version_ok(options->ApiVersion, EOS_LOBBYMODIFICATION_ADDATTRIBUTE_API_LATEST) ||
        (options->Attribute != 0 &&
         !version_ok(options->Attribute->ApiVersion, EOS_LOBBY_ATTRIBUTEDATA_API_LATEST))) {
        return EOS_EResult::EOS_IncompatibleVersion;
    }
    modification_object* object = modifications_.find(handle);
    if (object == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (!can_modify_lobby_wide(*object)) {
        return EOS_EResult::EOS_Lobby_NotOwner;
    }
    session_attribute attribute;
    if (!read_attribute(options->Attribute, attribute)) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (options->Visibility != EOS_ELobbyAttributeVisibility::EOS_LAT_PUBLIC &&
        options->Visibility != EOS_ELobbyAttributeVisibility::EOS_LAT_PRIVATE) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    const lobby* entry = object->creating ? 0 : find_lobby(object->lobby_id);
    std::vector<session_attribute> effective_public_attributes =
        entry != 0 ? entry->infos.attributes : object->infos.attributes;
    std::vector<session_attribute> effective_private_attributes;
    if (entry != 0) {
        effective_private_attributes = entry->private_lobby_attributes;
    }
    apply_attribute_deltas(effective_public_attributes, effective_private_attributes,
                           object->lobby_set, object->lobby_deleted);
    if (combined_attribute_count(effective_public_attributes, effective_private_attributes) >=
            EOS_LOBBYMODIFICATION_MAX_ATTRIBUTES &&
        find_attribute(effective_public_attributes, attribute.key) == 0 &&
        find_attribute(effective_private_attributes, attribute.key) == 0) {
        return EOS_EResult::EOS_LimitExceeded;
    }
    remove_attribute(effective_public_attributes, attribute.key);
    remove_attribute(effective_private_attributes, attribute.key);
    if (string_value_bytes(effective_public_attributes) +
            string_value_bytes(effective_private_attributes) + attribute.as_string.size() >
        max_lobby_value_bytes) {
        return EOS_EResult::EOS_LimitExceeded;
    }
    attribute.advertisement = static_cast<i32>(options->Visibility);
    object->lobby_deleted.erase(
        std::remove(object->lobby_deleted.begin(), object->lobby_deleted.end(), attribute.key),
        object->lobby_deleted.end());
    upsert_attribute(object->lobby_set, attribute);
    return EOS_EResult::EOS_Success;
}

EOS_EResult sdk_lobby::modification_remove_attribute(
    void* handle, const EOS_LobbyModification_RemoveAttributeOptions* options) {
    if (options == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (!version_ok(options->ApiVersion, EOS_LOBBYMODIFICATION_REMOVEATTRIBUTE_API_LATEST)) {
        return EOS_EResult::EOS_IncompatibleVersion;
    }
    modification_object* object = modifications_.find(handle);
    if (object == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (!can_modify_lobby_wide(*object)) {
        return EOS_EResult::EOS_Lobby_NotOwner;
    }
    if (options->Key == 0 ||
        !bounded_nonempty_string(options->Key, EOS_LOBBYMODIFICATION_MAX_ATTRIBUTE_LENGTH)) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    remove_attribute(object->lobby_set, options->Key);
    if (std::find(object->lobby_deleted.begin(), object->lobby_deleted.end(), options->Key) !=
        object->lobby_deleted.end()) {
        return EOS_EResult::EOS_Success;
    }
    if (object->lobby_deleted.size() >= EOS_LOBBYMODIFICATION_MAX_ATTRIBUTES) {
        return EOS_EResult::EOS_LimitExceeded;
    }
    object->lobby_deleted.push_back(options->Key);
    return EOS_EResult::EOS_Success;
}

EOS_EResult sdk_lobby::modification_add_member_attribute(
    void* handle, const EOS_LobbyModification_AddMemberAttributeOptions* options) {
    if (options == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (!version_ok(options->ApiVersion,
                    EOS_LOBBYMODIFICATION_ADDMEMBERATTRIBUTE_API_LATEST) ||
        (options->Attribute != 0 &&
         !version_ok(options->Attribute->ApiVersion, EOS_LOBBY_ATTRIBUTEDATA_API_LATEST))) {
        return EOS_EResult::EOS_IncompatibleVersion;
    }
    modification_object* object = modifications_.find(handle);
    if (object == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    session_attribute attribute;
    if (!read_attribute(options->Attribute, attribute)) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (options->Visibility != EOS_ELobbyAttributeVisibility::EOS_LAT_PUBLIC &&
        options->Visibility != EOS_ELobbyAttributeVisibility::EOS_LAT_PRIVATE) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    const lobby* entry = object->creating ? 0 : find_lobby(object->lobby_id);
    if (entry != 0 &&
        (!is_game_visible(*entry) || object->local_membership_epoch == 0 ||
         object->local_membership_epoch != entry->local_membership_epoch)) {
        // A retained handle may outlive its membership and collide with a hidden or replacement
        // same-ID record. Keep validating its staged deltas against its own immutable snapshot;
        // UpdateLobby will reject the stale epoch without observing the replacement.
        entry = 0;
    }
    const std::vector<lobby_member>& effective_members =
        entry != 0 ? entry->infos.members : object->infos.members;
    const lobby_member* original = find_member_const(effective_members, object->local_user);
    std::vector<session_attribute> effective_public_attributes;
    std::vector<session_attribute> effective_private_attributes;
    if (original != 0) {
        effective_public_attributes = original->attributes;
    }
    if (entry != 0 && object->local_user == entry->local_user) {
        effective_private_attributes = entry->private_member_attributes;
    }
    apply_attribute_deltas(effective_public_attributes, effective_private_attributes,
                           object->member_set, object->member_deleted);
    if (combined_attribute_count(effective_public_attributes, effective_private_attributes) >=
            EOS_LOBBYMODIFICATION_MAX_ATTRIBUTES &&
        find_attribute(effective_public_attributes, attribute.key) == 0 &&
        find_attribute(effective_private_attributes, attribute.key) == 0) {
        return EOS_EResult::EOS_LimitExceeded;
    }
    remove_attribute(effective_public_attributes, attribute.key);
    remove_attribute(effective_private_attributes, attribute.key);
    if (string_value_bytes(effective_public_attributes) +
            string_value_bytes(effective_private_attributes) + attribute.as_string.size() >
        max_member_value_bytes) {
        return EOS_EResult::EOS_LimitExceeded;
    }
    attribute.advertisement = static_cast<i32>(options->Visibility);
    object->member_deleted.erase(
        std::remove(object->member_deleted.begin(), object->member_deleted.end(), attribute.key),
        object->member_deleted.end());
    upsert_attribute(object->member_set, attribute);
    return EOS_EResult::EOS_Success;
}

EOS_EResult sdk_lobby::modification_remove_member_attribute(
    void* handle, const EOS_LobbyModification_RemoveMemberAttributeOptions* options) {
    if (options == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (!version_ok(options->ApiVersion,
                    EOS_LOBBYMODIFICATION_REMOVEMEMBERATTRIBUTE_API_LATEST)) {
        return EOS_EResult::EOS_IncompatibleVersion;
    }
    modification_object* object = modifications_.find(handle);
    if (object == 0 || options->Key == 0 ||
        !bounded_nonempty_string(options->Key, EOS_LOBBYMODIFICATION_MAX_ATTRIBUTE_LENGTH)) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    remove_attribute(object->member_set, options->Key);
    if (std::find(object->member_deleted.begin(), object->member_deleted.end(), options->Key) !=
        object->member_deleted.end()) {
        return EOS_EResult::EOS_Success;
    }
    if (object->member_deleted.size() >= EOS_LOBBYMODIFICATION_MAX_ATTRIBUTES) {
        return EOS_EResult::EOS_LimitExceeded;
    }
    object->member_deleted.push_back(options->Key);
    return EOS_EResult::EOS_Success;
}

void sdk_lobby::modification_release(void* handle) {
    modifications_.release(handle);
}

// --- LobbyDetails sub-handle ---

EOS_EResult sdk_lobby::details_copy_info(void* handle,
                                        const EOS_LobbyDetails_CopyInfoOptions* options,
                                        EOS_LobbyDetails_Info** out) {
    if (out == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    *out = 0;
    if (options != 0 &&
        !version_ok(options->ApiVersion, EOS_LOBBYDETAILS_COPYINFO_API_LATEST)) {
        return EOS_EResult::EOS_IncompatibleVersion;
    }
    const lobby_infos* infos = details_infos(handle);
    if (infos == 0 || options == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    std::unique_ptr<details_info_holder> holder(new details_info_holder());
    fill_details_info(*holder, *infos);
    EOS_LobbyDetails_Info* info = &holder->info;
    {
        std::lock_guard<std::mutex> lock(g_info_mutex);
        g_details_infos[info] = std::move(holder);
    }
    *out = info;
    return EOS_EResult::EOS_Success;
}

EOS_ProductUserId sdk_lobby::details_get_lobby_owner(
    void* handle, const EOS_LobbyDetails_GetLobbyOwnerOptions* options) {
    if (options == 0 ||
        !version_ok(options->ApiVersion, EOS_LOBBYDETAILS_GETLOBBYOWNER_API_LATEST)) {
        return 0;
    }
    const lobby_infos* infos = details_infos(handle);
    if (infos == 0 || infos->owner_id.empty()) {
        return 0;
    }
    return id_registry::instance().get_product_user_id(infos->owner_id);
}

u32 sdk_lobby::details_attribute_count(
    void* handle, const EOS_LobbyDetails_GetAttributeCountOptions* options) const {
    if (options == 0 ||
        !version_ok(options->ApiVersion, EOS_LOBBYDETAILS_GETATTRIBUTECOUNT_API_LATEST)) {
        return 0;
    }
    const lobby_infos* infos = details_infos(handle);
    return (infos != 0)
               ? static_cast<u32>(infos->attributes.size() +
                                  details_private_lobby_attributes(handle)->size())
               : 0;
}

EOS_EResult sdk_lobby::details_copy_attribute_by_index(
    void* handle, const EOS_LobbyDetails_CopyAttributeByIndexOptions* options,
    EOS_Lobby_Attribute** out) {
    if (out == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    *out = 0;
    if (options != 0 &&
        !version_ok(options->ApiVersion,
                    EOS_LOBBYDETAILS_COPYATTRIBUTEBYINDEX_API_LATEST)) {
        return EOS_EResult::EOS_IncompatibleVersion;
    }
    const lobby_infos* infos = details_infos(handle);
    if (infos == 0 || options == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    const std::size_t public_count = infos->attributes.size();
    if (options->AttrIndex < public_count) {
        return emit_attribute(infos->attributes[options->AttrIndex], out);
    }
    const std::size_t private_index = options->AttrIndex - public_count;
    const std::vector<session_attribute>* private_attributes =
        details_private_lobby_attributes(handle);
    if (private_index >= private_attributes->size()) {
        return EOS_EResult::EOS_NotFound;
    }
    return emit_attribute((*private_attributes)[private_index], out);
}

EOS_EResult sdk_lobby::details_copy_attribute_by_key(
    void* handle, const EOS_LobbyDetails_CopyAttributeByKeyOptions* options,
    EOS_Lobby_Attribute** out) {
    if (out == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    *out = 0;
    if (options != 0 &&
        !version_ok(options->ApiVersion, EOS_LOBBYDETAILS_COPYATTRIBUTEBYKEY_API_LATEST)) {
        return EOS_EResult::EOS_IncompatibleVersion;
    }
    const lobby_infos* infos = details_infos(handle);
    if (infos == 0 || options == 0 || options->AttrKey == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    const session_attribute* attribute = find_attribute(infos->attributes, options->AttrKey);
    if (attribute == 0) {
        attribute = find_attribute(*details_private_lobby_attributes(handle), options->AttrKey);
    }
    if (attribute == 0) {
        return EOS_EResult::EOS_NotFound;
    }
    return emit_attribute(*attribute, out);
}

u32 sdk_lobby::details_member_count(void* handle,
                                    const EOS_LobbyDetails_GetMemberCountOptions* options) const {
    if (options == 0 ||
        !version_ok(options->ApiVersion, EOS_LOBBYDETAILS_GETMEMBERCOUNT_API_LATEST)) {
        return 0;
    }
    const lobby_infos* infos = details_infos(handle);
    return (infos != 0) ? static_cast<u32>(infos->members.size()) : 0;
}

EOS_ProductUserId sdk_lobby::details_member_by_index(
    void* handle, const EOS_LobbyDetails_GetMemberByIndexOptions* options) const {
    if (options == 0 ||
        !version_ok(options->ApiVersion, EOS_LOBBYDETAILS_GETMEMBERBYINDEX_API_LATEST)) {
        return 0;
    }
    const lobby_infos* infos = details_infos(handle);
    if (infos == 0 || options->MemberIndex >= infos->members.size()) {
        return 0;
    }
    return id_registry::instance().get_product_user_id(
        infos->members[options->MemberIndex].user_id);
}

EOS_EResult sdk_lobby::details_copy_member_info(
    void* handle, const EOS_LobbyDetails_CopyMemberInfoOptions* options,
    EOS_LobbyDetails_MemberInfo** out) {
    if (out == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    *out = 0;
    if (options != 0 &&
        !version_ok(options->ApiVersion, EOS_LOBBYDETAILS_COPYMEMBERINFO_API_LATEST)) {
        return EOS_EResult::EOS_IncompatibleVersion;
    }
    const lobby_infos* infos = details_infos(handle);
    if (infos == 0 || options == 0 ||
        !id_registry::instance().owns_product_user_id(options->TargetUserId)) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    const std::string target = options->TargetUserId->id_str;
    for (std::size_t i = 0; i < infos->members.size(); i++) {
        if (infos->members[i].user_id != target) {
            continue;
        }
        std::unique_ptr<member_info_holder> holder(new member_info_holder());
        holder->info.ApiVersion = EOS_LOBBYDETAILS_MEMBERINFO_API_LATEST;
        holder->info.UserId = id_registry::instance().get_product_user_id(target);
        holder->info.Platform = static_cast<EOS_OnlinePlatformType>(infos->members[i].platform);
        holder->info.bAllowsCrossplay = EOS_TRUE;
        EOS_LobbyDetails_MemberInfo* info = &holder->info;
        {
            std::lock_guard<std::mutex> lock(g_info_mutex);
            g_member_infos[info] = std::move(holder);
        }
        *out = info;
        return EOS_EResult::EOS_Success;
    }
    return EOS_EResult::EOS_NotFound;
}

u32 sdk_lobby::details_member_attribute_count(
    void* handle, const EOS_LobbyDetails_GetMemberAttributeCountOptions* options) const {
    if (options == 0 ||
        !version_ok(options->ApiVersion,
                    EOS_LOBBYDETAILS_GETMEMBERATTRIBUTECOUNT_API_LATEST)) {
        return 0;
    }
    const lobby_infos* infos = details_infos(handle);
    if (infos == 0 ||
        !id_registry::instance().owns_product_user_id(options->TargetUserId)) {
        return 0;
    }
    const std::string target = options->TargetUserId->id_str;
    const lobby_member* member = find_member_const(infos->members, target);
    if (member == 0) {
        return 0;
    }
    const std::vector<session_attribute>* private_attributes =
        details_private_member_attributes(handle, target);
    return static_cast<u32>(member->attributes.size() +
                            (private_attributes != 0 ? private_attributes->size() : 0));
}

EOS_EResult sdk_lobby::details_copy_member_attribute_by_index(
    void* handle, const EOS_LobbyDetails_CopyMemberAttributeByIndexOptions* options,
    EOS_Lobby_Attribute** out) {
    if (out == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    *out = 0;
    if (options != 0 &&
        !version_ok(options->ApiVersion,
                    EOS_LOBBYDETAILS_COPYMEMBERATTRIBUTEBYINDEX_API_LATEST)) {
        return EOS_EResult::EOS_IncompatibleVersion;
    }
    const lobby_infos* infos = details_infos(handle);
    if (infos == 0 || options == 0 ||
        !id_registry::instance().owns_product_user_id(options->TargetUserId)) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    const std::string target = options->TargetUserId->id_str;
    const lobby_member* member = find_member_const(infos->members, target);
    if (member == 0) {
        return EOS_EResult::EOS_NotFound;
    }
    const std::vector<session_attribute>* private_attributes =
        details_private_member_attributes(handle, target);
    const std::size_t public_count = member->attributes.size();
    if (options->AttrIndex < public_count) {
        return emit_attribute(member->attributes[options->AttrIndex], out);
    }
    const std::size_t private_index = options->AttrIndex - public_count;
    if (private_attributes == 0 || private_index >= private_attributes->size()) {
        return EOS_EResult::EOS_NotFound;
    }
    return emit_attribute((*private_attributes)[private_index], out);
}

EOS_EResult sdk_lobby::details_copy_member_attribute_by_key(
    void* handle, const EOS_LobbyDetails_CopyMemberAttributeByKeyOptions* options,
    EOS_Lobby_Attribute** out) {
    if (out == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    *out = 0;
    if (options != 0 &&
        !version_ok(options->ApiVersion,
                    EOS_LOBBYDETAILS_COPYMEMBERATTRIBUTEBYKEY_API_LATEST)) {
        return EOS_EResult::EOS_IncompatibleVersion;
    }
    const lobby_infos* infos = details_infos(handle);
    if (infos == 0 || options == 0 ||
        !id_registry::instance().owns_product_user_id(options->TargetUserId) ||
        options->AttrKey == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    const std::string target = options->TargetUserId->id_str;
    const lobby_member* member = find_member_const(infos->members, target);
    if (member == 0) {
        return EOS_EResult::EOS_NotFound;
    }
    const std::vector<session_attribute>* private_attributes =
        details_private_member_attributes(handle, target);
    const session_attribute* attribute = find_attribute(member->attributes, options->AttrKey);
    if (attribute == 0 && private_attributes != 0) {
        attribute = find_attribute(*private_attributes, options->AttrKey);
    }
    return attribute != 0 ? emit_attribute(*attribute, out) : EOS_EResult::EOS_NotFound;
}

void sdk_lobby::details_release(void* handle) {
    details_.release(handle);
}

// --- network ---

bool sdk_lobby::on_network_message(const net_envelope& message) {
    if (message.source_id.empty() || message.source_id == settings_.product_user_id()) {
        return true;
    }

    if (message.type_tag == static_cast<u16>(message_type::peer_connected)) {
        // A connection lifecycle boundary starts a new authenticated generation. Never carry an
        // authoritative publication queued for an older socket into it.
        purge_publications_for_peer(message.source_id);
        retiring_publication_peers_.erase(message.source_id);
        connected_peers_.insert(message.source_id);
        std::vector<std::string> ids;
        ids.reserve(lobbies_.size());
        for (std::map<std::string, lobby>::const_iterator scan = lobbies_.begin();
             scan != lobbies_.end(); ++scan) {
            if (scan->second.infos.owner_id == message.source_id) {
                ids.push_back(scan->first);
            }
        }
        for (std::size_t i = 0; i < ids.size(); ++i) {
            lobby* entry = find_lobby(ids[i]);
            if (entry == 0 || entry->infos.owner_id != message.source_id) {
                continue;
            }
            reconsider_hidden_join_after_authority_available(*entry);
            std::map<std::string, pending_join>::iterator quarantine =
                quarantined_join_cleanups_.find(ids[i]);
            if (quarantine != quarantined_join_cleanups_.end() &&
                entry->local_state == lobby::quarantined &&
                entry->local_membership_epoch ==
                    quarantine->second.local_membership_epoch &&
                entry->infos.incarnation == quarantine->second.request.incarnation &&
                quarantine->second.cleanup_target_authority == message.source_id) {
                send_pending_join_cleanup(quarantine->second);
            }
        }
        return true;
    }

    if (message.type_tag == static_cast<u16>(message_type::peer_disconnected)) {
        purge_publications_for_peer(message.source_id);
        retiring_publication_peers_.erase(message.source_id);
        connected_peers_.erase(message.source_id);

        // A disconnected identity cannot reuse an old request cache entry after reconnecting. This
        // also releases its bounded share immediately rather than waiting for global FIFO eviction.
        std::deque<join_cache_key>::iterator order = join_response_order_.begin();
        while (order != join_response_order_.end()) {
            if (order->first == message.source_id) {
                join_response_cache_.erase(*order);
                order = join_response_order_.erase(order);
            } else {
                ++order;
            }
        }
        std::deque<join_cache_key>::iterator mutation_order =
            mutation_response_order_.begin();
        while (mutation_order != mutation_response_order_.end()) {
            if (mutation_order->first == message.source_id) {
                mutation_response_cache_.erase(*mutation_order);
                mutation_order = mutation_response_order_.erase(mutation_order);
            } else {
                ++mutation_order;
            }
        }
        request_replay_windows_.erase(message.source_id);

        std::map<join_cache_key, provisional_join>::iterator provisional =
            provisional_joins_.begin();
        while (provisional != provisional_joins_.end()) {
            if (provisional->first.first == message.source_id) {
                provisional_joins_.erase(provisional++);
            } else {
                ++provisional;
            }
        }
        std::map<std::string, pending_join_ack>::iterator pending_ack =
            pending_join_acks_.begin();
        while (pending_ack != pending_join_acks_.end()) {
            if (pending_ack->second.target_authority == message.source_id) {
                pending_join_acks_.erase(pending_ack++);
            } else {
                ++pending_ack;
            }
        }

        std::map<frame_result*, void*>::iterator pending_find = pending_finds_.begin();
        for (; pending_find != pending_finds_.end(); ++pending_find) {
            search_object* search = searches_.find(pending_find->second);
            if (search != 0) {
                search->awaiting.erase(message.source_id);
            }
        }

        std::vector<frame_result*> probes_ready;
        std::map<frame_result*, pending_join>::iterator pending_join_it = pending_joins_.begin();
        for (; pending_join_it != pending_joins_.end(); ++pending_join_it) {
            pending_join& pending = pending_join_it->second;
            if (pending.probing_by_id) {
                pending.awaiting_probe_peers.erase(message.source_id);
                pending.eligible_incarnations.erase(message.source_id);
                if (pending.awaiting_probe_peers.empty()) {
                    probes_ready.push_back(pending_join_it->first);
                }
            } else if ((pending.cleaning_after_ack_timeout
                            ? pending.cleanup_target_authority
                            : pending.target_authority) == message.source_id &&
                       !pending_join_it->first->done()) {
                if (pending.cleaning_after_ack_timeout) {
                    // A predecessor may already have handed the lobby to a successor whose signed
                    // handoff was lost on this link. Its disconnect alone therefore proves neither
                    // absence nor authority; the bounded cleanup will quarantine if no proof lands.
                    continue;
                } else if (pending.awaiting_ack && prepare_join_cleanup(pending)) {
                    // The ACK may already have reached this authority and enabled a graceful
                    // handoff whose echo/snapshot was lost to us. Convert the hidden admission to
                    // the same proof-seeking cleanup path; owner loss alone cannot erase it.
                    continue;
                } else {
                    // A handoff containing our PUID may describe an older membership and is not
                    // proof that this exact join request was admitted. Fail the pending operation;
                    // the host's provisional-admission lease retires any unacknowledged seat.
                    complete_pending_join(*pending_join_it->first,
                                          EOS_EResult::EOS_TimedOut, 0,
                                          std::string());
                }
            }
        }
        std::map<frame_result*, pending_mutation>::iterator pending_mutation_it =
            pending_mutations_.begin();
        for (; pending_mutation_it != pending_mutations_.end(); ++pending_mutation_it) {
            if (pending_mutation_it->second.target_authority == message.source_id &&
                !pending_mutation_it->first->done()) {
                complete_pending_mutation(*pending_mutation_it->first,
                                          EOS_EResult::EOS_TimedOut, 0,
                                          message.source_id);
            }
        }

        // A peer that leaves takes its membership with it. If it owned a lobby we are in, that
        // lobby is gone; if it was a member of one we host, we drop it and tell the rest. We work
        // from a snapshot of the lobby ids and re-look-up each, because a notification fired here
        // may re-enter and change the lobby map, which would invalidate a live iterator.
        std::vector<std::string> ids;
        ids.reserve(lobbies_.size());
        std::map<std::string, lobby>::const_iterator scan = lobbies_.begin();
        for (; scan != lobbies_.end(); ++scan) {
            ids.push_back(scan->first);
        }
        for (std::size_t k = 0; k < ids.size(); k++) {
            lobby* entry = find_lobby(ids[k]);
            if (entry == 0) {
                continue; // a fired notification already removed it
            }
            if (entry->local_state != lobby::hosting &&
                entry->infos.owner_id == message.source_id) {
                bool cleanup_waits_for_proof = entry->local_state == lobby::admitting ||
                                               entry->local_state == lobby::quarantined;
                for (std::map<frame_result*, pending_join>::const_iterator pending =
                         pending_joins_.begin();
                     !cleanup_waits_for_proof && pending != pending_joins_.end(); ++pending) {
                    cleanup_waits_for_proof =
                        !pending->first->done() &&
                        pending->second.cleaning_after_ack_timeout &&
                        pending->second.cleanup_target_authority == message.source_id &&
                        pending->second.request.lobby_id == entry->infos.lobby_id &&
                        pending->second.request.incarnation == entry->infos.incarnation &&
                        pending->second.local_membership_epoch == entry->local_membership_epoch;
                }
                if (cleanup_waits_for_proof) {
                    // The disconnected identity may be only the predecessor we still know. Keep
                    // the exact hidden membership until portable authority/absence proof arrives.
                    continue;
                }
                // Abrupt loss has no signed cutover/ack. Independent survivors may have different
                // rosters and would elect different heirs, creating split-brain authorities and
                // zombie seats. Fail closed; graceful LeaveLobby/PromoteMember still performs the
                // explicit owner-signed migration path.
                erase_pending_join_ack(ids[k], entry->local_membership_epoch,
                                       entry->infos.incarnation);
                lobbies_.erase(ids[k]);
                fire_member_status(callbacks_, this, ids[k], message.source_id,
                                   EOS_ELobbyMemberStatus::EOS_LMS_CLOSED);
            } else if (entry->local_state == lobby::hosting &&
                       find_member(entry->infos, message.source_id) != 0) {
                for (std::size_t i = 0; i < entry->infos.members.size(); i++) {
                    if (entry->infos.members[i].user_id == message.source_id) {
                        entry->infos.members.erase(entry->infos.members.begin() + i);
                        break;
                    }
                }
                entry->infos.available_slots = open_slots_of(entry->infos);
                ++entry->infos.revision;
                broadcast_lobby(*entry);
                fire_member_status(callbacks_, this, ids[k], message.source_id,
                                   EOS_ELobbyMemberStatus::EOS_LMS_DISCONNECTED);
                fire_lobby_update(callbacks_, this, ids[k]);
            }
        }
        for (std::size_t i = 0; i < probes_ready.size(); ++i) {
            advance_join_probe(*probes_ready[i], false);
        }
        return true;
    }

    if (message.game_id != settings_.product_id()) {
        return true;
    }

    byte_reader reader(message.payload.data(), message.payload.size());

    if (message.type_tag == static_cast<u16>(message_type::lobby_search)) {
        lobby_search query;
        if (!deserialize(reader, query) || !reader.at_end() || !valid_wire_search(query)) {
            return true;
        }
        lobby_search_response answer;
        answer.search_id = query.search_id;
        answer.lobbies = hosted_search_results(query);
        // The router refuses a frame that is too large, and the searcher would get no row at all.
        std::size_t answer_bytes = 0;
        for (std::size_t i = 0; i < answer.lobbies.size(); ++i) {
            byte_writer row;
            serialize(row, answer.lobbies[i]);
            answer_bytes += row.data().size();
            if (answer_bytes > max_search_answer_bytes) {
                answer.lobbies.resize(i);
                break;
            }
        }
        global_tracer().record_search("lobby_request", message.source_id,
                                      answer.lobbies.size());
        byte_writer writer;
        serialize(writer, answer);
        send_to(message.source_id, message_type::lobby_search_response, writer);
        return true;
    }

    if (message.type_tag == static_cast<u16>(message_type::lobby_search_response)) {
        lobby_search_response answer;
        if (!deserialize(reader, answer) || !reader.at_end()) {
            return true;
        }
        std::map<frame_result*, void*>::iterator it = pending_finds_.begin();
        for (; it != pending_finds_.end(); ++it) {
            search_object* object = searches_.find(it->second);
            if (object == 0 || !object->searching ||
                object->active_query.search_id != answer.search_id) {
                continue;
            }
            const auto peer = object->awaiting.find(message.source_id);
            if (peer == object->awaiting.end()) {
                global_tracer().record_search("lobby_unexpected_response", message.source_id,
                                              answer.lobbies.size(), true);
                continue;
            }
            bool valid = true;
            for (std::size_t l = 0; l < answer.lobbies.size(); ++l) {
                if (!validate_network_lobby(answer.lobbies[l], true) ||
                    answer.lobbies[l].owner_id != message.source_id ||
                    (object->active_query.target_user_id.empty() &&
                     !lobby_matches(answer.lobbies[l], object->active_query))) {
                    valid = false;
                    break;
                }
            }
            if (!valid) {
                global_tracer().record_search("lobby_malformed_response", message.source_id,
                                              answer.lobbies.size(), true);
                continue;
            }
            global_tracer().record_search("lobby_response", message.source_id,
                                          answer.lobbies.size());
            object->awaiting.erase(peer);
            // Each authority supplies one accepted reply; only rows in this reply can share
            // both owner and lobby ID. Keep arrival order for CopySearchResultByIndex.
            std::map<std::string, std::size_t> positions;
            for (lobby_infos& row : answer.lobbies) {
                if (object->results.size() >= object->active_query.max_results) {
                    break;
                }
                const auto position = positions.emplace(row.lobby_id, object->results.size());
                if (position.second) {
                    object->results.push_back(std::move(row));
                } else {
                    lobby_infos& existing = object->results[position.first->second];
                    if (existing.revision < row.revision) {
                        existing = std::move(row);
                    }
                }
            }
            break;
        }
        // A companion-accepted join resolves through the same responses: the peer we targeted has
        // answered with the lobby it hosts, so mint the UI event and schedule the notification.
        for (std::size_t a = 0; a < pending_accepts_.size();) {
            if (pending_accepts_[a].search_id != answer.search_id ||
                pending_accepts_[a].target_peer != message.source_id) {
                ++a;
                continue;
            }
            const lobby_infos* found = 0;
            for (std::size_t l = 0; l < answer.lobbies.size(); l++) {
                // Only a lobby the responder actually hosts is a real target; a result naming another
                // owner would redirect the join to an unrelated peer.
                if (answer.lobbies[l].owner_id == message.source_id &&
                    validate_network_lobby(answer.lobbies[l], true)) {
                    found = &answer.lobbies[l];
                    break;
                }
            }
            if (found == 0) {
                ++a; // keep waiting until the tick budget runs out
                continue;
            }
            EOS_ProductUserId local =
                id_registry::instance().get_product_user_id(pending_accepts_[a].local_user);
            const EOS_UI_EventId event = ui_events_.mint(local, *found);
            pending_fire fire;
            fire.local_user = pending_accepts_[a].local_user;
            fire.ui_event = event;
            pending_fires_.push_back(fire);
            pending_accepts_.erase(pending_accepts_.begin() + a);
        }
        return true;
    }

    if (message.type_tag == static_cast<u16>(message_type::lobby_join_request)) {
        lobby_join_request request;
        if (!deserialize(reader, request) || !reader.at_end() || request.request_id == 0 ||
            request.incarnation == 0 ||
            !bounded_nonempty_string(request.lobby_id, max_wire_lobby_id_length) ||
            !valid_wire_member(request.member, false, true)) {
            return true;
        }
        const join_cache_key cache_key(message.source_id, request.request_id);
        std::map<join_cache_key, join_cache_entry>::const_iterator cached =
            join_response_cache_.find(cache_key);
        lobby_join_response answer;
        answer.request_id = request.request_id;
        answer.lobby_id = request.lobby_id;
        answer.player_id = message.source_id;
        if (cached != join_response_cache_.end()) {
            if (cached->second.request_payload == message.payload) {
                answer = cached->second.response;
                if (answer.reason == static_cast<i32>(EOS_EResult::EOS_Success)) {
                    lobby* current = find_lobby(answer.lobby_id);
                    if (current == 0 || current->local_state != lobby::hosting ||
                        current->infos.incarnation != request.incarnation ||
                        find_member(current->infos, message.source_id) == 0) {
                        // A kick, teardown, or same-id recreation supersedes the old admission.
                        // Graceful ownership transfer is blocked while an admission is
                        // provisional, so a former host never needs to relay a lost success.
                        answer.reason = static_cast<i32>(EOS_EResult::EOS_NotFound);
                        answer.has_infos = false;
                        answer.infos = lobby_infos();
                    } else if (current->infos.revision > answer.infos.revision) {
                        // Preserve the cached admission verdict but carry the newest snapshot in
                        // the response itself. A separate correction could otherwise arrive first
                        // and be discarded while the receiver is still in its joining state.
                        answer.infos = public_network_snapshot(current->infos);
                    }
                }
            } else {
                answer.reason = static_cast<i32>(EOS_EResult::EOS_InvalidParameters);
            }
            byte_writer cached_writer;
            serialize(cached_writer, answer);
            send_to(message.source_id, message_type::lobby_join_response, cached_writer);
            return true;
        }

        // Exact retries are answered from the cache above. Accepted operation IDs remain in a
        // bounded connection-scoped replay window, so an evicted Join/Leave/update cannot execute
        // again. Unseen IDs may arrive modestly out of order across operations and lobbies.
        if (request_id_stale(message.source_id, request.request_id)) {
            answer.reason = static_cast<i32>(EOS_EResult::EOS_InvalidParameters);
            byte_writer replay_writer;
            serialize(replay_writer, answer);
            send_to(message.source_id, message_type::lobby_join_response, replay_writer);
            return true;
        }

        lobby* entry = find_lobby(request.lobby_id);
        bool added = false;
        request.member.user_id = message.source_id;
        const bool known_peer = connect_.is_known_peer(message.source_id);
        if (!known_peer) {
            answer.reason = static_cast<i32>(EOS_EResult::EOS_Lobby_NotOwner);
        } else if (entry == 0 || entry->local_state != lobby::hosting ||
                   entry->infos.incarnation != request.incarnation) {
            answer.reason = static_cast<i32>(EOS_EResult::EOS_NotFound);
        } else if (!reserve_request_id(message.source_id, request.request_id)) {
            answer.reason = static_cast<i32>(EOS_EResult::EOS_InvalidParameters);
        } else if (request.by_id &&
                   (!entry->infos.allow_join_by_id ||
                    entry->infos.permission_level != static_cast<i32>(
                        EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED))) {
            // JoinLobbyById probes currently fan out across authenticated peers. Until an invite or
            // presence proof binds the request to its intended authority, restricted admission must
            // fail closed even when the host opted into the public by-id API.
            answer.reason = static_cast<i32>(EOS_EResult::EOS_Lobby_NotAllowed);
        } else if (find_member(entry->infos, message.source_id) != 0) {
            bool admission_pending = false;
            const join_cache_key first_for_peer(message.source_id, 0);
            for (auto provisional = provisional_joins_.lower_bound(first_for_peer);
                 provisional != provisional_joins_.end() &&
                 provisional->first.first == message.source_id; ++provisional) {
                if (provisional->second.lobby_id == request.lobby_id &&
                    provisional->second.incarnation == request.incarnation) {
                    admission_pending = true;
                    break;
                }
            }
            // An exact retry was answered from its cache above. A different request cannot claim
            // an unconfirmed seat because its ACK would not prove delivery of the first verdict.
            if (admission_pending) {
                answer.reason = static_cast<i32>(EOS_EResult::EOS_AlreadyPending);
            } else {
                answer.reason = static_cast<i32>(EOS_EResult::EOS_Success);
            }
        } else if (!request.by_id && !open_without_invite(entry->infos, request.by_accept)) {
            // Invite and presence authorization are not implemented yet. Exact-id knowledge is
            // not authorization, so fail closed instead of admitting a peer into a restricted
            // lobby. An already-seated member above remains idempotently successful.
            answer.reason = static_cast<i32>(EOS_EResult::EOS_Lobby_NotAllowed);
        } else if (entry->infos.members.size() >= entry->infos.max_members) {
            answer.reason = static_cast<i32>(EOS_EResult::EOS_Lobby_TooManyPlayers);
        } else if (provisional_joins_.size() >= max_join_cache_entries) {
            answer.reason = static_cast<i32>(EOS_EResult::EOS_TooManyRequests);
        } else {
            request.member.revision = entry->infos.revision + 1;
            entry->infos.members.push_back(request.member);
            entry->infos.available_slots = open_slots_of(entry->infos);
            ++entry->infos.revision;
            answer.reason = static_cast<i32>(EOS_EResult::EOS_Success);
            added = true;
        }
        if (answer.reason == static_cast<i32>(EOS_EResult::EOS_Success)) {
            answer.has_infos = true;
            answer.infos = public_network_snapshot(entry->infos);
        }

        bound_join_cache_for_peer(message.source_id);
        byte_writer writer;
        serialize(writer, answer);
        byte_writer snapshot;
        if (added) {
            serialize(snapshot, answer.infos);
        }
        join_response_cache_.emplace(cache_key, join_cache_entry{message.payload, std::move(answer)});
        join_response_order_.push_back(cache_key);
        if (added) {
            provisional_join admission;
            admission.lobby_id = request.lobby_id;
            admission.incarnation = request.incarnation;
            admission.member_revision = request.member.revision;
            admission.deadline =
                std::chrono::steady_clock::now() + provisional_join_timeout;
            provisional_joins_[cache_key] = std::move(admission);
        }
        send_to(message.source_id, message_type::lobby_join_response, writer);
        if (added) {
            broadcast_to_members(*entry, message_type::lobby_infos, snapshot, message.source_id);
            fire_member_status(callbacks_, this, entry->infos.lobby_id, message.source_id,
                               EOS_ELobbyMemberStatus::EOS_LMS_JOINED);
            fire_lobby_update(callbacks_, this, entry->infos.lobby_id);
        }
        return true;
    }

    if (message.type_tag == static_cast<u16>(message_type::lobby_join_probe_request)) {
        lobby_join_probe_request probe;
        if (!deserialize(reader, probe) || !reader.at_end() || probe.request_id == 0 ||
            !bounded_nonempty_string(probe.lobby_id, max_wire_lobby_id_length) ||
            !valid_wire_member(probe.member, false, true)) {
            return true;
        }
        lobby_join_probe_response answer;
        answer.request_id = probe.request_id;
        lobby* entry = find_lobby(probe.lobby_id);
        if (!connect_.is_known_peer(message.source_id)) {
            answer.reason = static_cast<i32>(EOS_EResult::EOS_Lobby_NotOwner);
        } else if (entry == 0 || entry->local_state != lobby::hosting) {
            answer.reason = static_cast<i32>(EOS_EResult::EOS_NotFound);
        } else if (!entry->infos.allow_join_by_id ||
                   entry->infos.permission_level != static_cast<i32>(
                       EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED)) {
            answer.reason = static_cast<i32>(EOS_EResult::EOS_Lobby_NotAllowed);
        } else if (entry->infos.members.size() >= entry->infos.max_members &&
                   find_member(entry->infos, message.source_id) == 0) {
            answer.reason = static_cast<i32>(EOS_EResult::EOS_Lobby_TooManyPlayers);
        } else {
            answer.reason = static_cast<i32>(EOS_EResult::EOS_Success);
            answer.incarnation = entry->infos.incarnation;
        }
        byte_writer writer;
        serialize(writer, answer);
        send_to(message.source_id, message_type::lobby_join_probe_response, writer);
        return true;
    }

    if (message.type_tag == static_cast<u16>(message_type::lobby_join_probe_response)) {
        lobby_join_probe_response answer;
        if (!deserialize(reader, answer) || !reader.at_end() || answer.request_id == 0 ||
            !valid_join_result(answer.reason)) {
            return true;
        }
        std::map<frame_result*, pending_join>::iterator it = pending_joins_.begin();
        for (; it != pending_joins_.end(); ++it) {
            pending_join& pending = it->second;
            if (pending.request.request_id != answer.request_id || !pending.probing_by_id ||
                pending.awaiting_probe_peers.erase(message.source_id) == 0) {
                continue;
            }
            const EOS_EResult reason = static_cast<EOS_EResult>(answer.reason);
            if (reason == EOS_EResult::EOS_Success && answer.incarnation != 0) {
                pending.eligible_incarnations.emplace(message.source_id, answer.incarnation);
            } else if (reason == EOS_EResult::EOS_Success) {
                pending.best_error = preferred_probe_error(
                    pending.best_error, EOS_EResult::EOS_InvalidParameters);
            } else {
                pending.best_error = preferred_probe_error(pending.best_error, reason);
            }
            if (pending.awaiting_probe_peers.empty()) {
                advance_join_probe(*it->first, false);
            }
            break;
        }
        return true;
    }

    if (message.type_tag == static_cast<u16>(message_type::lobby_join_response)) {
        lobby_join_response answer;
        if (!deserialize(reader, answer) || !reader.at_end() || answer.request_id == 0 ||
            !valid_join_result(answer.reason) ||
            (answer.reason == static_cast<i32>(EOS_EResult::EOS_Success)) != answer.has_infos) {
            return true;
        }
        if (!bounded_nonempty_string(answer.lobby_id, max_wire_lobby_id_length) ||
            answer.player_id != settings_.product_user_id()) {
            return true;
        }
        std::map<frame_result*, pending_join>::iterator it = pending_joins_.begin();
        for (; it != pending_joins_.end(); ++it) {
            pending_join& pending = it->second;
            if (pending.request.request_id != answer.request_id || pending.probing_by_id ||
                pending.request.lobby_id != answer.lobby_id ||
                pending.target_authority != message.source_id) {
                continue;
            }
            const EOS_EResult reason = static_cast<EOS_EResult>(answer.reason);
            complete_pending_join(*it->first, reason, answer.has_infos ? &answer.infos : 0,
                                  message.source_id);
            break;
        }
        return true;
    }

    if (message.type_tag == static_cast<u16>(message_type::lobby_join_ack)) {
        lobby_join_ack acknowledgement;
        if (!deserialize(reader, acknowledgement) || !reader.at_end() ||
            acknowledgement.request_id == 0 || acknowledgement.incarnation == 0 ||
            !bounded_nonempty_string(acknowledgement.lobby_id,
                                     max_wire_lobby_id_length) ||
            !connect_.is_known_peer(message.source_id)) {
            return true;
        }
        const join_cache_key key(message.source_id, acknowledgement.request_id);
        std::map<join_cache_key, provisional_join>::iterator provisional =
            provisional_joins_.find(key);
        bool accepted = false;
        if (provisional != provisional_joins_.end() &&
            provisional->second.lobby_id == acknowledgement.lobby_id &&
            provisional->second.incarnation == acknowledgement.incarnation) {
            lobby* entry = find_lobby(acknowledgement.lobby_id);
            lobby_member* member = entry != 0 ? find_member(entry->infos, message.source_id) : 0;
            if (entry != 0 && entry->local_state == lobby::hosting &&
                entry->infos.incarnation == acknowledgement.incarnation && member != 0 &&
                member->revision == provisional->second.member_revision) {
                provisional_joins_.erase(provisional);
                accepted = true;
            }
        } else {
            // ACKs are retried until an echo is received. Once the provisional record is gone, an
            // exact cached success plus the still-present member makes duplicate ACKs idempotent.
            std::map<join_cache_key, join_cache_entry>::const_iterator cached =
                join_response_cache_.find(key);
            lobby* entry = find_lobby(acknowledgement.lobby_id);
            accepted = cached != join_response_cache_.end() &&
                       cached->second.response.reason ==
                           static_cast<i32>(EOS_EResult::EOS_Success) &&
                       cached->second.response.lobby_id == acknowledgement.lobby_id &&
                       cached->second.response.infos.incarnation ==
                           acknowledgement.incarnation &&
                       entry != 0 && entry->infos.incarnation == acknowledgement.incarnation &&
                       find_member(entry->infos, message.source_id) != 0;
        }
        if (accepted) {
            byte_writer response;
            serialize(response, acknowledgement);
            send_to(message.source_id, message_type::lobby_join_ack_response, response);
        }
        return true;
    }

    if (message.type_tag == static_cast<u16>(message_type::lobby_join_ack_response)) {
        lobby_join_ack acknowledgement;
        if (!deserialize(reader, acknowledgement) || !reader.at_end() ||
            acknowledgement.request_id == 0 || acknowledgement.incarnation == 0 ||
            !bounded_nonempty_string(acknowledgement.lobby_id,
                                     max_wire_lobby_id_length)) {
            return true;
        }
        std::map<std::string, pending_join_ack>::iterator pending =
            pending_join_acks_.find(acknowledgement.lobby_id);
        if (pending != pending_join_acks_.end() &&
            pending->second.target_authority == message.source_id &&
            pending->second.ack.request_id == acknowledgement.request_id &&
            pending->second.ack.incarnation == acknowledgement.incarnation) {
            const u64 membership_epoch = pending->second.local_membership_epoch;
            for (std::map<frame_result*, pending_join>::iterator join =
                     pending_joins_.begin();
                 join != pending_joins_.end(); ++join) {
                if (!join->second.awaiting_ack || join->first->done() ||
                    join->second.request.request_id != acknowledgement.request_id ||
                    join->second.request.lobby_id != acknowledgement.lobby_id ||
                    join->second.request.incarnation != acknowledgement.incarnation) {
                    continue;
                }
                lobby* entry = find_lobby(acknowledgement.lobby_id);
                if (entry == 0 || entry->local_membership_epoch != membership_epoch ||
                    entry->infos.incarnation != acknowledgement.incarnation ||
                    find_member(entry->infos, settings_.product_user_id()) == 0) {
                    break;
                }
                join->second.acknowledgement_confirmed = true;
                join->second.admission_confirmed = true;
                erase_pending_join_ack(acknowledgement.lobby_id, membership_epoch,
                                       acknowledgement.incarnation);
                if (!complete_hidden_join_if_proven(*join->first, join->second,
                                                    *entry)) {
                    // An ACK echo confirms that the original host committed the seat, but it does
                    // not choose between conflicting signed state at the same or a later revision.
                    // Keep the admission hidden and seek explicit removal/convergence proof.
                    // Retain the confirmed-ACK fact until a dominating direct record arrives or
                    // the ordinary ACK deadline moves this admission into cleanup.
                    if (join->second.cleaning_after_ack_timeout &&
                        authority_available(*entry)) {
                        send_pending_join_cleanup(join->second);
                    }
                }
                break;
            }
        }
        return true;
    }

    if (message.type_tag == static_cast<u16>(message_type::lobby_infos)) {
        lobby_infos infos;
        if (!deserialize(reader, infos) || !reader.at_end() ||
            !validate_network_lobby(infos, false)) {
            return true;
        }
        lobby* entry = find_lobby(infos.lobby_id);
        if (entry == 0 || entry->local_state == lobby::hosting) {
            return true;
        }
        if (connected_peers_.count(message.source_id) == 0) {
            return true;
        }
        if (entry->local_state == lobby::joining) {
            // Any authenticated future-owner record may overtake the predecessor handoff. Bind it
            // to this exact pending incarnation, then defer authority validation until the signed
            // chain can be drained after the base join response.
            std::map<frame_result*, pending_join>::iterator pending = pending_joins_.begin();
            for (; pending != pending_joins_.end(); ++pending) {
                if (pending->second.request.lobby_id != infos.lobby_id ||
                    pending->second.probing_by_id ||
                    pending->second.request.incarnation != infos.incarnation) {
                    continue;
                }
                retain_deferred_authority_snapshot(*entry, message.source_id, infos);
                break;
            }
            return true;
        }
        if (infos.incarnation != entry->infos.incarnation) {
            return true;
        }
        if (entry->infos.owner_id == message.source_id &&
            infos.revision == entry->infos.revision) {
            if (same_wire_lobby_snapshot(entry->infos, infos)) {
                // An exact idempotent replay is also a valid direct proof if it happens to be
                // newer than every candidate seen before this source gained authority.
                resolve_deferred_authority_snapshot_overflow(*entry, message.source_id,
                                                             infos.revision);
            } else {
                // Equal-revision authenticated content disagreement is equivocation, not a stale
                // replay. Keep the membership hidden until a later direct record dominates it.
                entry->deferred_authority_snapshot_overflow_revisions[message.source_id] =
                    std::max(deferred_authority_snapshot_high_watermark(
                                 *entry, message.source_id),
                             infos.revision);
            }
            reconsider_hidden_join_after_authority_available(*entry);
            return true;
        }
        const bool current_authority_overflow =
            entry->infos.owner_id == message.source_id &&
            entry->deferred_authority_snapshot_overflow_revisions.count(
                message.source_id) != 0;
        if (current_authority_overflow &&
            infos.revision > deferred_authority_snapshot_high_watermark(
                                 *entry, message.source_id)) {
            const bool local_absent =
                find_member_const(infos.members, settings_.product_user_id()) == 0;
            if (local_absent) {
                // Absence is a terminal transition rather than an install, but it must satisfy
                // the same monotonic checks for every surviving member before it can resolve the
                // discarded candidate history.
                if (!accept_authoritative_absence_snapshot(*entry, infos,
                                                           message.source_id)) {
                    // Preserve equivocation evidence: a different snapshot at this same revision
                    // must not later clear the ambiguity merely because this first one was
                    // semantically invalid.
                    retain_deferred_authority_snapshot(*entry, message.source_id, infos);
                    return true;
                }
                retain_deferred_authority_snapshot(*entry, message.source_id, infos);
            } else {
                // Keep the overflow marker until the replacement has passed semantic validation.
                // A merely wire-valid record must not reopen the hidden commit path.
                if (!install_authoritative_snapshot(*entry, infos, message.source_id, false)) {
                    retain_deferred_authority_snapshot(*entry, message.source_id, infos);
                    return true;
                }
            }
        } else {
            retain_deferred_authority_snapshot(*entry, message.source_id, infos);
        }
        lobby_destroy terminal;
        if (drain_deferred_authority_records(*entry, terminal)) {
            const std::string lobby_id = entry->infos.lobby_id;
            const u64 incarnation = entry->infos.incarnation;
            const bool was_hidden = !is_game_visible(*entry);
            if (was_hidden) {
                complete_hidden_join_terminal(lobby_id, entry->local_membership_epoch,
                                              incarnation);
            }
            refresh_cached_join_verdicts(*entry, true);
            erase_pending_join_ack(lobby_id, entry->local_membership_epoch, incarnation);
            quarantined_join_cleanups_.erase(lobby_id);
            lobbies_.erase(lobby_id);
            if (!was_hidden) {
                fire_member_status(callbacks_, this, lobby_id, settings_.product_user_id(),
                                   static_cast<EOS_ELobbyMemberStatus>(terminal.reason));
            }
            return true;
        }
        reconsider_hidden_join_after_authority_available(*entry);
        if (!authority_available(*entry)) {
            for (std::map<frame_result*, pending_join>::iterator join =
                     pending_joins_.begin();
                 join != pending_joins_.end(); ++join) {
                pending_join& pending = join->second;
                if (join->first->done() ||
                    (!pending.awaiting_ack && !pending.cleaning_after_ack_timeout) ||
                    pending.request.lobby_id != infos.lobby_id ||
                    pending.request.incarnation != infos.incarnation ||
                    pending.local_membership_epoch != entry->local_membership_epoch) {
                    continue;
                }
                if (pending.awaiting_ack && pending.acknowledgement_confirmed) {
                    continue;
                }
                if (prepare_join_cleanup(pending)) {
                    send_pending_join_cleanup(pending);
                }
            }
            std::map<std::string, pending_join>::iterator unavailable_quarantine =
                quarantined_join_cleanups_.find(infos.lobby_id);
            if (unavailable_quarantine != quarantined_join_cleanups_.end() &&
                unavailable_quarantine->second.local_membership_epoch ==
                    entry->local_membership_epoch &&
                unavailable_quarantine->second.request.incarnation ==
                    entry->infos.incarnation &&
                prepare_join_cleanup(unavailable_quarantine->second)) {
                send_pending_join_cleanup(unavailable_quarantine->second);
            }
            return true;
        }
        std::map<std::string, pending_join>::iterator quarantine =
            quarantined_join_cleanups_.find(infos.lobby_id);
        if (quarantine != quarantined_join_cleanups_.end() &&
            entry->local_state == lobby::quarantined &&
            entry->local_membership_epoch == quarantine->second.local_membership_epoch &&
            entry->infos.incarnation == quarantine->second.request.incarnation &&
            entry->infos.owner_id != quarantine->second.cleanup_target_authority) {
            if (entry->infos.owner_id == settings_.product_user_id()) {
                close_hosted_lobby(*entry, true);
                lobbies_.erase(infos.lobby_id);
                quarantined_join_cleanups_.erase(quarantine);
            } else if (prepare_join_cleanup(quarantine->second)) {
                quarantine->second.deadline =
                    std::chrono::steady_clock::now() + join_cleanup_timeout;
                send_pending_join_cleanup(quarantine->second);
            }
        }
        return true;
    }

    if (message.type_tag == static_cast<u16>(message_type::lobby_leave)) {
        lobby_leave_request request;
        if (!deserialize(reader, request) || !reader.at_end() || request.request_id == 0 ||
            request.incarnation == 0 ||
            request.expected_lobby_revision == 0 || request.expected_member_revision == 0 ||
            request.expected_member_revision > request.expected_lobby_revision ||
            !bounded_nonempty_string(request.lobby_id, max_wire_lobby_id_length)) {
            return true;
        }
        const join_cache_key cache_key(message.source_id, request.request_id);
        std::map<join_cache_key, mutation_cache_entry>::const_iterator cached =
            mutation_response_cache_.find(cache_key);
        if (cached != mutation_response_cache_.end()) {
            net_envelope reply;
            reply.type_tag = static_cast<u16>(message_type::lobby_leave_response);
            reply.source_id = settings_.product_user_id();
            reply.dest_id = message.source_id;
            reply.game_id = settings_.product_id();
            if (cached->second.request_type == message_type::lobby_leave &&
                cached->second.request_payload == message.payload) {
                reply.type_tag = static_cast<u16>(cached->second.response_type);
                reply.payload = cached->second.response_payload;
            } else {
                lobby_mutation_response conflict;
                conflict.request_id = request.request_id;
                conflict.lobby_id = request.lobby_id;
                conflict.player_id = message.source_id;
                conflict.reason = static_cast<i32>(EOS_EResult::EOS_InvalidParameters);
                byte_writer conflict_writer;
                serialize(conflict_writer, conflict);
                reply.payload = conflict_writer.data();
            }
            network_.send(reply);
            return true;
        }

        lobby_mutation_response answer;
        answer.request_id = request.request_id;
        answer.lobby_id = request.lobby_id;
        answer.player_id = message.source_id;
        lobby* entry = find_lobby(request.lobby_id);
        bool removed = false;
        if (!connect_.is_known_peer(message.source_id)) {
            answer.reason = static_cast<i32>(EOS_EResult::EOS_Lobby_NotOwner);
        } else if (entry == 0) {
            answer.reason = static_cast<i32>(EOS_EResult::EOS_NotFound);
        } else if (entry->infos.incarnation != request.incarnation) {
            answer.reason = static_cast<i32>(EOS_EResult::EOS_NotFound);
        } else if (!reserve_request_id(message.source_id, request.request_id)) {
            answer.reason = static_cast<i32>(EOS_EResult::EOS_InvalidParameters);
        } else if (entry->local_state != lobby::hosting) {
            answer.reason = static_cast<i32>(EOS_EResult::EOS_NotFound);
            if (entry->infos.owner_id != settings_.product_user_id() &&
                find_member_const(entry->infos.members, message.source_id) != 0) {
                // PromoteMember leaves the predecessor's exact signed handoff record locally.
                // Echo it on a cleanup retry so a client that lost the one-shot broadcast can
                // validate the authority transition and either commit or retarget safely.
                answer.has_infos = true;
                answer.infos = public_network_snapshot(entry->infos);
            }
        } else if (entry->host_tenure_start_revision == 0 ||
                   request.expected_lobby_revision <
                       entry->host_tenure_start_revision) {
            // The request was prepared before this identity's current host tenure. Even if an
            // A->B->A owner cycle preserved the member revision, a delayed cleanup from A's old
            // tenure cannot remove a seat after B already proved and published its admission.
            answer.reason =
                static_cast<i32>(EOS_EResult::EOS_Lobby_MemberUpdateOnly);
            answer.has_infos = true;
            answer.infos = public_network_snapshot(entry->infos);
        } else {
            lobby_member* member = find_member(entry->infos, message.source_id);
            if (member == 0) {
                answer.reason = static_cast<i32>(EOS_EResult::EOS_NotFound);
                answer.has_infos = true;
                answer.infos = public_network_snapshot(entry->infos);
            } else if (member->revision != request.expected_member_revision) {
                answer.reason = static_cast<i32>(EOS_EResult::EOS_Lobby_MemberUpdateOnly);
                answer.has_infos = true;
                answer.infos = public_network_snapshot(entry->infos);
            } else {
                erase_provisional_join(message.source_id, request.lobby_id,
                                       request.incarnation);
                for (std::size_t i = 0; i < entry->infos.members.size(); ++i) {
                    if (entry->infos.members[i].user_id == message.source_id) {
                        entry->infos.members.erase(entry->infos.members.begin() + i);
                        break;
                    }
                }
                entry->infos.available_slots = open_slots_of(entry->infos);
                ++entry->infos.revision;
                answer.reason = static_cast<i32>(EOS_EResult::EOS_Success);
                removed = true;
            }
        }

        byte_writer answer_writer;
        serialize(answer_writer, answer);
        bound_mutation_cache_for_peer(message.source_id);
        mutation_cache_entry cache_entry;
        cache_entry.request_type = message_type::lobby_leave;
        cache_entry.request_payload = message.payload;
        cache_entry.response_type = message_type::lobby_leave_response;
        cache_entry.response_payload = answer_writer.data();
        mutation_response_cache_[cache_key] = cache_entry;
        mutation_response_order_.push_back(cache_key);
        send_to(message.source_id, message_type::lobby_leave_response, answer_writer);
        if (removed) {
            broadcast_lobby(*entry);
            fire_member_status(callbacks_, this, entry->infos.lobby_id, message.source_id,
                               EOS_ELobbyMemberStatus::EOS_LMS_LEFT);
            fire_lobby_update(callbacks_, this, entry->infos.lobby_id);
        }
        return true;
    }

    if (message.type_tag == static_cast<u16>(message_type::lobby_member_update)) {
        lobby_member_update request;
        if (!deserialize(reader, request) || !reader.at_end() || request.request_id == 0 ||
            request.incarnation == 0 ||
            request.expected_lobby_revision == 0 ||
            request.member.revision > request.expected_lobby_revision ||
            !bounded_nonempty_string(request.lobby_id, max_wire_lobby_id_length) ||
            !valid_wire_member(request.member, true, true)) {
            return true;
        }
        const join_cache_key cache_key(message.source_id, request.request_id);
        std::map<join_cache_key, mutation_cache_entry>::const_iterator cached =
            mutation_response_cache_.find(cache_key);
        if (cached != mutation_response_cache_.end()) {
            net_envelope reply;
            reply.type_tag = static_cast<u16>(message_type::lobby_member_update_response);
            reply.source_id = settings_.product_user_id();
            reply.dest_id = message.source_id;
            reply.game_id = settings_.product_id();
            if (cached->second.request_type == message_type::lobby_member_update &&
                cached->second.request_payload == message.payload) {
                reply.type_tag = static_cast<u16>(cached->second.response_type);
                reply.payload = cached->second.response_payload;
            } else {
                lobby_mutation_response conflict;
                conflict.request_id = request.request_id;
                conflict.lobby_id = request.lobby_id;
                conflict.player_id = message.source_id;
                conflict.reason = static_cast<i32>(EOS_EResult::EOS_InvalidParameters);
                byte_writer conflict_writer;
                serialize(conflict_writer, conflict);
                reply.payload = conflict_writer.data();
            }
            network_.send(reply);
            return true;
        }

        lobby_mutation_response answer;
        answer.request_id = request.request_id;
        answer.lobby_id = request.lobby_id;
        answer.player_id = message.source_id;
        lobby* entry = find_lobby(request.lobby_id);
        bool changed = false;
        if (!connect_.is_known_peer(message.source_id)) {
            answer.reason = static_cast<i32>(EOS_EResult::EOS_Lobby_NotOwner);
        } else if (entry == 0) {
            answer.reason = static_cast<i32>(EOS_EResult::EOS_NotFound);
        } else if (entry->infos.incarnation != request.incarnation) {
            answer.reason = static_cast<i32>(EOS_EResult::EOS_NotFound);
        } else if (!reserve_request_id(message.source_id, request.request_id)) {
            answer.reason = static_cast<i32>(EOS_EResult::EOS_InvalidParameters);
        } else if (entry->local_state != lobby::hosting) {
            answer.reason = static_cast<i32>(EOS_EResult::EOS_NotFound);
        } else {
            lobby_member* member = find_member(entry->infos, message.source_id);
            if (member == 0) {
                answer.reason = static_cast<i32>(EOS_EResult::EOS_NotFound);
            } else if (member->revision != request.member.revision) {
                answer.reason = static_cast<i32>(EOS_EResult::EOS_Lobby_MemberUpdateOnly);
                answer.has_infos = true;
                answer.infos = public_network_snapshot(entry->infos);
            } else {
                confirm_provisional_join(message.source_id, request.lobby_id,
                                         request.incarnation, request.member.revision);
                lobby_member accepted = request.member;
                accepted.user_id = message.source_id;
                if (!same_member_attributes(*member, accepted) ||
                    member->platform != accepted.platform) {
                    ++entry->infos.revision;
                    accepted.revision = entry->infos.revision;
                    *member = accepted;
                    changed = true;
                }
                answer.reason = static_cast<i32>(EOS_EResult::EOS_Success);
                answer.has_infos = true;
                answer.infos = public_network_snapshot(entry->infos);
            }
        }

        byte_writer answer_writer;
        serialize(answer_writer, answer);
        bound_mutation_cache_for_peer(message.source_id);
        mutation_cache_entry cache_entry;
        cache_entry.request_type = message_type::lobby_member_update;
        cache_entry.request_payload = message.payload;
        cache_entry.response_type = message_type::lobby_member_update_response;
        cache_entry.response_payload = answer_writer.data();
        mutation_response_cache_[cache_key] = cache_entry;
        mutation_response_order_.push_back(cache_key);
        send_to(message.source_id, message_type::lobby_member_update_response, answer_writer);
        if (changed) {
            broadcast_lobby(*entry);
            fire_member_update(callbacks_, this, entry->infos.lobby_id, message.source_id);
            fire_lobby_update(callbacks_, this, entry->infos.lobby_id);
        }
        return true;
    }

    if (message.type_tag == static_cast<u16>(message_type::lobby_leave_response) ||
        message.type_tag == static_cast<u16>(message_type::lobby_member_update_response)) {
        lobby_mutation_response answer;
        if (!deserialize(reader, answer) || !reader.at_end() || answer.request_id == 0 ||
            !valid_join_result(answer.reason) ||
            !bounded_nonempty_string(answer.lobby_id, max_wire_lobby_id_length) ||
            answer.player_id != settings_.product_user_id() ||
            (answer.has_infos && !validate_network_lobby(answer.infos, false))) {
            return true;
        }
        if (message.type_tag == static_cast<u16>(message_type::lobby_leave_response)) {
            for (std::map<frame_result*, pending_join>::iterator join =
                     pending_joins_.begin();
                 join != pending_joins_.end(); ++join) {
                pending_join& pending = join->second;
                if (!pending.cleaning_after_ack_timeout || join->first->done() ||
                    pending.cleanup_leave.request_id != answer.request_id ||
                    pending.cleanup_leave.lobby_id != answer.lobby_id ||
                    pending.cleanup_target_authority != message.source_id) {
                    continue;
                }
                lobby* entry = find_lobby(answer.lobby_id);
                const bool same_membership =
                    entry != 0 &&
                    entry->local_membership_epoch == pending.local_membership_epoch &&
                    entry->infos.incarnation == pending.cleanup_leave.incarnation;
                const bool predecessor_handoff =
                    same_membership && answer.has_infos &&
                    answer.infos.lobby_id == pending.cleanup_leave.lobby_id &&
                    answer.infos.incarnation == pending.cleanup_leave.incarnation &&
                    entry->infos.owner_id == message.source_id &&
                    answer.infos.revision > entry->infos.revision &&
                    answer.infos.owner_id != message.source_id &&
                    find_member_const(answer.infos.members,
                                      settings_.product_user_id()) != 0 &&
                    install_authoritative_snapshot(*entry, answer.infos,
                                                   message.source_id, true);
                if (predecessor_handoff) {
                    // Graceful migration is blocked until the predecessor has committed this exact
                    // seat. Its authenticated handoff therefore proves the lost ACK echo even when
                    // cleanup already began; an earlier Leave cannot succeed after authority moved.
                    lobby_destroy terminal;
                    if (drain_deferred_authority_records(*entry, terminal)) {
                        const u64 incarnation = entry->infos.incarnation;
                        complete_hidden_join_terminal(answer.lobby_id,
                                                      entry->local_membership_epoch,
                                                      incarnation);
                        refresh_cached_join_verdicts(*entry, true);
                        erase_pending_join_ack(answer.lobby_id,
                                               entry->local_membership_epoch,
                                               incarnation);
                        quarantined_join_cleanups_.erase(answer.lobby_id);
                        lobbies_.erase(answer.lobby_id);
                        return true;
                    }
                    reconsider_hidden_join_after_authority_available(*entry);
                    if (!join->first->done() && prepare_join_cleanup(pending)) {
                        send_pending_join_cleanup(pending);
                    }
                    return true;
                }
                if (answer.reason == static_cast<i32>(EOS_EResult::EOS_Success)) {
                    // This exact authenticated cleanup request removed the seat. Only now may the
                    // timed-out join forget its local copy.
                    complete_join_cleanup(*join->first, true);
                    return true;
                }
                const bool authoritative_absence =
                    same_membership && answer.has_infos &&
                    answer.reason == static_cast<i32>(EOS_EResult::EOS_NotFound) &&
                    answer.infos.lobby_id == pending.cleanup_leave.lobby_id &&
                    answer.infos.incarnation == pending.cleanup_leave.incarnation &&
                    answer.infos.owner_id == message.source_id &&
                    entry->infos.owner_id == message.source_id &&
                    accept_authoritative_absence_snapshot(*entry, answer.infos,
                                                          message.source_id);
                if (authoritative_absence) {
                    complete_join_cleanup(*join->first, true);
                    return true;
                }
                if (same_membership && answer.has_infos &&
                    answer.infos.owner_id == message.source_id &&
                    find_member_const(answer.infos.members,
                                      settings_.product_user_id()) != 0 &&
                    install_authoritative_snapshot(*entry, answer.infos,
                                                   message.source_id, true)) {
                    reconsider_hidden_join_after_authority_available(*entry);
                    if (!join->first->done() && prepare_join_cleanup(pending)) {
                        // A changed member revision makes the old cached leave permanently stale.
                        // Start a new idempotent leave from the corrected authoritative snapshot.
                        send_pending_join_cleanup(pending);
                    }
                }
                return true;
            }
            std::map<std::string, pending_join>::iterator quarantine =
                quarantined_join_cleanups_.find(answer.lobby_id);
            if (quarantine != quarantined_join_cleanups_.end()) {
                pending_join& pending = quarantine->second;
                if (pending.cleanup_leave.request_id == answer.request_id &&
                    pending.cleanup_target_authority == message.source_id) {
                    lobby* entry = find_lobby(answer.lobby_id);
                    const bool same_membership =
                        entry != 0 && entry->local_state == lobby::quarantined &&
                        entry->local_membership_epoch == pending.local_membership_epoch &&
                        entry->infos.incarnation == pending.request.incarnation;
                    if (same_membership &&
                        answer.reason == static_cast<i32>(EOS_EResult::EOS_Success)) {
                        lobbies_.erase(answer.lobby_id);
                        quarantined_join_cleanups_.erase(quarantine);
                        return true;
                    }
                    const bool authoritative_absence =
                        same_membership && answer.has_infos &&
                        answer.reason == static_cast<i32>(EOS_EResult::EOS_NotFound) &&
                        answer.infos.lobby_id == pending.request.lobby_id &&
                        answer.infos.incarnation == pending.request.incarnation &&
                        entry->infos.owner_id == message.source_id &&
                        answer.infos.owner_id == message.source_id &&
                        accept_authoritative_absence_snapshot(*entry, answer.infos,
                                                              message.source_id);
                    if (authoritative_absence) {
                        lobbies_.erase(answer.lobby_id);
                        quarantined_join_cleanups_.erase(quarantine);
                        return true;
                    }
                    if (same_membership && answer.has_infos &&
                        entry->infos.owner_id == message.source_id &&
                        find_member_const(answer.infos.members,
                                          settings_.product_user_id()) != 0 &&
                        install_authoritative_snapshot(*entry, answer.infos,
                                                       message.source_id, true)) {
                        lobby_destroy terminal;
                        if (drain_deferred_authority_records(*entry, terminal)) {
                            const u64 incarnation = entry->infos.incarnation;
                            refresh_cached_join_verdicts(*entry, true);
                            erase_pending_join_ack(answer.lobby_id,
                                                   entry->local_membership_epoch,
                                                   incarnation);
                            lobbies_.erase(answer.lobby_id);
                            quarantined_join_cleanups_.erase(quarantine);
                            return true;
                        }
                        if (entry->infos.owner_id == settings_.product_user_id()) {
                            // A late self-promotion cannot be surfaced after TimedOut. Execute the
                            // equivalent owner Leave internally so peers receive a signed
                            // migration/closure and the quarantined seat converges.
                            close_hosted_lobby(*entry, true);
                            lobbies_.erase(answer.lobby_id);
                            quarantined_join_cleanups_.erase(quarantine);
                            return true;
                        }
                        if (prepare_join_cleanup(pending)) {
                            pending.deadline =
                                std::chrono::steady_clock::now() + join_cleanup_timeout;
                            send_pending_join_cleanup(pending);
                        }
                    }
                    return true;
                }
            }
        }
        const pending_mutation::kind_type kind =
            message.type_tag == static_cast<u16>(message_type::lobby_leave_response)
                ? pending_mutation::leaving
                : pending_mutation::updating;
        std::map<frame_result*, pending_mutation>::iterator it = pending_mutations_.begin();
        for (; it != pending_mutations_.end(); ++it) {
            pending_mutation& pending = it->second;
            if (pending.kind != kind || pending.request_id != answer.request_id ||
                pending.lobby_id != answer.lobby_id ||
                pending.target_authority != message.source_id) {
                continue;
            }
            if (kind == pending_mutation::updating &&
                answer.reason == static_cast<i32>(EOS_EResult::EOS_Success) &&
                !answer.has_infos) {
                return true;
            }
            complete_pending_mutation(*it->first, static_cast<EOS_EResult>(answer.reason),
                                      answer.has_infos ? &answer.infos : 0,
                                      message.source_id);
            break;
        }
        return true;
    }

    if (message.type_tag == static_cast<u16>(message_type::lobby_destroy)) {
        lobby_destroy notice;
        if (!deserialize(reader, notice) || !reader.at_end() ||
            !bounded_nonempty_string(notice.lobby_id, max_wire_lobby_id_length) ||
            notice.incarnation == 0 || notice.revision == 0 ||
            (notice.reason != static_cast<i32>(EOS_ELobbyMemberStatus::EOS_LMS_KICKED) &&
             notice.reason != static_cast<i32>(EOS_ELobbyMemberStatus::EOS_LMS_CLOSED))) {
            return true;
        }
        lobby* entry = find_lobby(notice.lobby_id);
        if (entry == 0 || entry->local_state == lobby::hosting ||
            connected_peers_.count(message.source_id) == 0) {
            return true;
        }
        if (entry != 0 && entry->local_state == lobby::joining) {
            // Defer any same-incarnation future-owner terminal until the signed handoff chain says
            // whether this source had authority at that revision.
            std::map<frame_result*, pending_join>::iterator pending = pending_joins_.begin();
            for (; pending != pending_joins_.end(); ++pending) {
                if (!pending->second.probing_by_id &&
                    pending->second.request.lobby_id == notice.lobby_id &&
                    pending->second.request.incarnation == notice.incarnation) {
                    std::map<std::string, lobby_destroy>::iterator retained =
                        entry->deferred_authority_terminals.find(message.source_id);
                    if (retained == entry->deferred_authority_terminals.end() ||
                        notice.revision > retained->second.revision) {
                        entry->deferred_authority_terminals[message.source_id] = notice;
                    }
                    return true;
                }
            }
        }
        if (entry->local_state == lobby::joining ||
            entry->infos.incarnation != notice.incarnation) {
            return true;
        }
        std::map<std::string, lobby_destroy>::iterator retained =
            entry->deferred_authority_terminals.find(message.source_id);
        if (retained == entry->deferred_authority_terminals.end() ||
            notice.revision > retained->second.revision) {
            entry->deferred_authority_terminals[message.source_id] = notice;
        }
        lobby_destroy terminal;
        if (drain_deferred_authority_records(*entry, terminal)) {
            const u64 incarnation = entry->infos.incarnation;
            const bool was_hidden = !is_game_visible(*entry);
            if (was_hidden) {
                complete_hidden_join_terminal(notice.lobby_id,
                                              entry->local_membership_epoch,
                                              incarnation);
            }
            refresh_cached_join_verdicts(*entry, true);
            erase_pending_join_ack(notice.lobby_id, entry->local_membership_epoch,
                                   incarnation);
            quarantined_join_cleanups_.erase(notice.lobby_id);
            lobbies_.erase(notice.lobby_id);
            if (!was_hidden) {
                // The reason on the wire tells us whether this was a kick aimed at us or closure.
                fire_member_status(callbacks_, this, notice.lobby_id,
                                   settings_.product_user_id(),
                                   static_cast<EOS_ELobbyMemberStatus>(terminal.reason));
            }
        }
        return true;
    }

    return false;
}

// --- i_run_callback ---

bool sdk_lobby::cb_run_frame() {
    // Age out targeted resolves the peer never answered. The companion learns of the failure by the
    // join simply never producing a callback.
    for (std::size_t a = 0; a < pending_accepts_.size();) {
        if (--pending_accepts_[a].ticks_left <= 0) {
            pending_accepts_.erase(pending_accepts_.begin() + a);
        } else {
            ++a;
        }
    }
    // Deliver any minted join-accepted events on the tick, matching how the UI interface re-fires a
    // stored notification from its own frame rather than from inside network dispatch.
    if (!pending_fires_.empty()) {
        std::vector<pending_fire> fires;
        fires.swap(pending_fires_);
        for (std::size_t i = 0; i < fires.size(); i++) {
            EOS_ProductUserId local =
                id_registry::instance().get_product_user_id(fires[i].local_user);
            fire_join_lobby_accepted(local, fires[i].ui_event);
        }
    }
    const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
    retry_publications(now);
    reap_provisional_joins(now, false);

    std::vector<std::string> retry_acks;
    std::map<std::string, pending_join_ack>::iterator acknowledgement =
        pending_join_acks_.begin();
    while (acknowledgement != pending_join_acks_.end()) {
        lobby* entry = find_lobby(acknowledgement->first);
        if (now > acknowledgement->second.deadline || entry == 0 ||
            entry->local_membership_epoch !=
                acknowledgement->second.local_membership_epoch ||
            entry->infos.incarnation != acknowledgement->second.ack.incarnation) {
            pending_join_acks_.erase(acknowledgement++);
        } else {
            if (now >= acknowledgement->second.next_retry) {
                retry_acks.push_back(acknowledgement->first);
            }
            ++acknowledgement;
        }
    }
    for (std::size_t i = 0; i < retry_acks.size(); ++i) {
        send_pending_join_ack(retry_acks[i]);
    }

    std::vector<std::string> quarantined_ids;
    quarantined_ids.reserve(quarantined_join_cleanups_.size());
    std::map<std::string, pending_join>::const_iterator retry_start =
        quarantine_retry_cursor_.empty()
            ? quarantined_join_cleanups_.begin()
            : quarantined_join_cleanups_.upper_bound(quarantine_retry_cursor_);
    for (std::map<std::string, pending_join>::const_iterator pending = retry_start;
         pending != quarantined_join_cleanups_.end(); ++pending) {
        quarantined_ids.push_back(pending->first);
    }
    for (std::map<std::string, pending_join>::const_iterator pending =
             quarantined_join_cleanups_.begin();
         pending != retry_start; ++pending) {
        quarantined_ids.push_back(pending->first);
    }
    std::size_t quarantine_retries = 0;
    for (std::size_t i = 0; i < quarantined_ids.size(); ++i) {
        quarantine_retry_cursor_ = quarantined_ids[i];
        std::map<std::string, pending_join>::iterator pending =
            quarantined_join_cleanups_.find(quarantined_ids[i]);
        if (pending == quarantined_join_cleanups_.end()) {
            continue;
        }
        lobby* entry = find_lobby(pending->first);
        if (entry == 0 || entry->local_state != lobby::quarantined ||
            entry->local_membership_epoch != pending->second.local_membership_epoch ||
            entry->infos.incarnation != pending->second.request.incarnation) {
            quarantined_join_cleanups_.erase(pending);
            continue;
        }
        if (entry->infos.owner_id == settings_.product_user_id()) {
            close_hosted_lobby(*entry, true);
            lobbies_.erase(quarantined_ids[i]);
            quarantined_join_cleanups_.erase(pending);
            continue;
        }
        if (now >= pending->second.next_retry &&
            quarantine_retries < max_quarantine_retries_per_frame_) {
            send_pending_join_cleanup(pending->second);
            pending->second.next_retry = now + quarantine_retry_interval;
            ++quarantine_retries;
            if (quarantine_retries == max_quarantine_retries_per_frame_) {
                break;
            }
        }
    }
    if (quarantined_join_cleanups_.empty()) {
        quarantine_retry_cursor_.clear();
    }
    return true;
}

bool sdk_lobby::run_callbacks(frame_result& result) {
    const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();

    std::map<frame_result*, void*>::iterator find_it = pending_finds_.find(&result);
    if (find_it != pending_finds_.end()) {
        search_object* object = searches_.find(find_it->second);
        if (object == 0) {
            global_tracer().record_search("lobby_cancelled", std::string(), 0);
            // Releasing a search is cancellation. Keep the pending mapping until this Tick frees
            // its retained slot, but replace the game's original delegate with a no-op.
            result.create_callback(cb_find, sizeof(EOS_LobbySearch_FindCallbackInfo), 0);
            result.set_done(true);
            return true;
        }
        if (object->awaiting.empty() || now > object->deadline) {
            const bool timed_out = !object->awaiting.empty();
            object->searching = false;
            object->request_payload = byte_writer();
            global_tracer().record_search(
                timed_out ? "lobby_timeout" : "lobby_complete", std::string(),
                object->results.size(), timed_out);
            return true;
        }
        if (now >= object->next_retry) {
            send_search_to_awaited_peers(*object);
            object->next_retry = now + retry_interval;
        }
        return false;
    }

    std::map<frame_result*, pending_join>::iterator join_it = pending_joins_.find(&result);
    if (join_it != pending_joins_.end()) {
        if (result.done()) {
            return true;
        }
        if (join_it->second.cleaning_after_ack_timeout) {
            lobby* entry = find_lobby(join_it->second.request.lobby_id);
            if (entry == 0 ||
                entry->local_membership_epoch != join_it->second.local_membership_epoch ||
                entry->infos.incarnation != join_it->second.request.incarnation) {
                complete_join_cleanup(result, true);
                return true;
            }
            if (now > join_it->second.deadline) {
                // The retry window is bounded, but absence is not inferred from silence. Move the
                // exact membership into the hidden, same-ID-blocking quarantine so a successor's
                // committed seat remains locally accountable until late proof resolves it.
                complete_join_cleanup(result, false);
                return true;
            }
            if (now >= join_it->second.next_retry) {
                send_pending_join_cleanup(join_it->second);
            }
            return false;
        }
        if (now > join_it->second.deadline) {
            if (join_it->second.probing_by_id) {
                advance_join_probe(result, true);
                return result.done();
            }
            if (join_it->second.awaiting_ack) {
                if (prepare_join_cleanup(join_it->second)) {
                    // The ACK may have committed the seat even though every echo was lost. Switch
                    // to a real retrying Leave transaction; the join callback stays pending until
                    // authenticated convergence rather than reporting a potentially false timeout.
                    send_pending_join_cleanup(join_it->second);
                } else {
                    lobby* current = find_lobby(join_it->second.request.lobby_id);
                    const bool membership_retired =
                        current == 0 ||
                        current->local_membership_epoch !=
                            join_it->second.local_membership_epoch ||
                        current->infos.incarnation != join_it->second.request.incarnation;
                    join_it->second.cleaning_after_ack_timeout = true;
                    join_it->second.awaiting_ack = false;
                    complete_join_cleanup(result, membership_retired);
                    return true;
                }
                return false;
            }
            complete_pending_join(result, EOS_EResult::EOS_TimedOut, 0, std::string());
            return true;
        }
        if (!join_it->second.awaiting_ack && now >= join_it->second.next_retry) {
            send_pending_join(join_it->second);
        }
        return false;
    }
    std::map<frame_result*, pending_mutation>::iterator mutation_it =
        pending_mutations_.find(&result);
    if (mutation_it != pending_mutations_.end()) {
        if (result.done()) {
            return true;
        }
        if (now > mutation_it->second.deadline) {
            complete_pending_mutation(result, EOS_EResult::EOS_TimedOut, 0,
                                      mutation_it->second.target_authority);
            return true;
        }
        if (now >= mutation_it->second.next_retry) {
            send_pending_mutation(mutation_it->second);
        }
        return false;
    }
    return false;
}

void sdk_lobby::free_callback(frame_result& result) {
    bool publish_join_update = false;
    std::string joined_lobby_id;
    std::map<frame_result*, pending_join>::iterator joined = pending_joins_.find(&result);
    if (joined != pending_joins_.end() && result.type_id() == cb_join && result.done()) {
        common_completion_prefix* prefix = result.get_callback<common_completion_prefix>();
        if (prefix->result_code == EOS_EResult::EOS_Success) {
            lobby* entry = find_lobby(joined->second.request.lobby_id);
            if (entry != 0 &&
                entry->local_membership_epoch == joined->second.local_membership_epoch &&
                entry->infos.incarnation == joined->second.request.incarnation &&
                is_game_visible(*entry)) {
                entry->suppress_notifications_until_join_callback = false;
                publish_join_update = joined->second.notify_join_lobby_update;
                joined_lobby_id = joined->second.request.lobby_id;
            }
        }
    }
    pending_finds_.erase(&result);
    pending_joins_.erase(&result);
    pending_mutations_.erase(&result);
    prune_private_member_watermarks();

    const callback_type_id type = result.type_id();
    if (type == cb_create || type == cb_destroy || type == cb_join || type == cb_leave ||
        type == cb_update || type == cb_promote || type == cb_kick) {
        // Every id-bearing lobby callback owns a duplicated LobbyId right after the common prefix.
        char** id_field = reinterpret_cast<char**>(
            reinterpret_cast<char*>(result.get_callback<common_completion_prefix>()) +
            sizeof(common_completion_prefix));
        delete[] *id_field;
        *id_field = 0;
    } else if (type == cb_notify_update) {
        EOS_Lobby_LobbyUpdateReceivedCallbackInfo* info =
            result.get_callback<EOS_Lobby_LobbyUpdateReceivedCallbackInfo>();
        delete[] const_cast<char*>(info->LobbyId);
        info->LobbyId = 0;
    } else if (type == cb_notify_member_update) {
        EOS_Lobby_LobbyMemberUpdateReceivedCallbackInfo* info =
            result.get_callback<EOS_Lobby_LobbyMemberUpdateReceivedCallbackInfo>();
        delete[] const_cast<char*>(info->LobbyId);
        info->LobbyId = 0;
    } else if (type == cb_notify_member_status) {
        EOS_Lobby_LobbyMemberStatusReceivedCallbackInfo* info =
            result.get_callback<EOS_Lobby_LobbyMemberStatusReceivedCallbackInfo>();
        delete[] const_cast<char*>(info->LobbyId);
        info->LobbyId = 0;
    }
    if (publish_join_update) {
        // free_callback runs only after the Join delegate returns, so this event is queued behind
        // the established JOINED -> Join callback prefix even when the ACK arrived before any Tick.
        fire_lobby_update(callbacks_, this, joined_lobby_id);
    }
}

// --- the structs the game frees ---

void release_lobby_details_info(EOS_LobbyDetails_Info* info) {
    if (info == 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_info_mutex);
    g_details_infos.erase(info);
}

void release_lobby_details_member_info(EOS_LobbyDetails_MemberInfo* info) {
    if (info == 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_info_mutex);
    g_member_infos.erase(info);
}

void release_lobby_attribute(EOS_Lobby_Attribute* attribute) {
    if (attribute == 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_info_mutex);
    g_attributes.erase(attribute);
}

} // namespace eosr
