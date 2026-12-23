#include "interfaces/lobby.h"

#include <cstring>

#include "common/ids.h"
#include "core/settings.h"
#include "interfaces/callback_info.h"
#include "interfaces/lobby/shared.h"

namespace eosr {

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

// Whether a lobby opens to a peer that shows no invite; an invite-only one never does.
bool open_without_invite(const lobby_infos& infos, bool by_accept) {
    return infos.permission_level ==
               static_cast<i32>(EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED) ||
           (by_accept && infos.permission_level ==
                             static_cast<i32>(EOS_ELobbyPermissionLevel::EOS_LPL_JOINVIAPRESENCE));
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

void remove_attribute(std::vector<session_attribute>& attrs, const std::string& key) {
    for (std::size_t i = 0; i < attrs.size();) {
        if (attrs[i].key == key) {
            attrs.erase(attrs.begin() + i);
        } else {
            i++;
        }
    }
}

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
lobby_infos public_search_summary(const lobby_infos& infos) {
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

static_assert(offsetof(EOS_Lobby_CreateLobbyCallbackInfo, LobbyId) ==
                  offsetof(lobby_id_completion, lobby_id), "LobbyId follows the common prefix");
static_assert(offsetof(EOS_Lobby_DestroyLobbyCallbackInfo, LobbyId) ==
                  offsetof(lobby_id_completion, lobby_id), "LobbyId follows the common prefix");
static_assert(offsetof(EOS_Lobby_JoinLobbyCallbackInfo, LobbyId) ==
                  offsetof(lobby_id_completion, lobby_id), "LobbyId follows the common prefix");
static_assert(offsetof(EOS_Lobby_LeaveLobbyCallbackInfo, LobbyId) ==
                  offsetof(lobby_id_completion, lobby_id), "LobbyId follows the common prefix");
static_assert(offsetof(EOS_Lobby_UpdateLobbyCallbackInfo, LobbyId) ==
                  offsetof(lobby_id_completion, lobby_id), "LobbyId follows the common prefix");
static_assert(offsetof(EOS_Lobby_PromoteMemberCallbackInfo, LobbyId) ==
                  offsetof(lobby_id_completion, lobby_id), "LobbyId follows the common prefix");
static_assert(offsetof(EOS_Lobby_KickMemberCallbackInfo, LobbyId) ==
                  offsetof(lobby_id_completion, lobby_id), "LobbyId follows the common prefix");

void fill_lobby_id_completion(void* payload, void* client_data, const std::string& lobby_id) {
    lobby_id_completion* info = static_cast<lobby_id_completion*>(payload);
    info->client_data = client_data;
    info->lobby_id = duplicate(lobby_id);
}

void remove_member(lobby_infos& infos, const std::string& user_id) {
    for (std::size_t i = 0; i < infos.members.size(); ++i) {
        if (infos.members[i].user_id == user_id) {
            infos.members.erase(infos.members.begin() + i);
            break;
        }
    }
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

bool same_attribute_value(const session_attribute& a, const session_attribute& b) {
    if (a.key != b.key || a.value_type != b.value_type) {
        return false;
    }
    switch (a.value_type) {
        case attribute_bool: return a.as_bool == b.as_bool;
        case attribute_int64: return a.as_int64 == b.as_int64;
        case attribute_double:
            return std::memcmp(&a.as_double, &b.as_double, sizeof(f64)) == 0;
        default: return a.as_string == b.as_string;
    }
}

bool same_wire_attribute(const session_attribute& a, const session_attribute& b) {
    return a.advertisement == b.advertisement && same_attribute_value(a, b);
}

// Two members carry the same attributes? Compared in order, which is how they are applied, so a
// spurious extra notification is the worst a reorder could cause.
bool same_member_attributes(const lobby_member& a, const lobby_member& b) {
    if (a.attributes.size() != b.attributes.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.attributes.size(); i++) {
        if (!same_attribute_value(a.attributes[i], b.attributes[i])) {
            return false;
        }
    }
    return true;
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

} // namespace eosr
