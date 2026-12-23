#include "interfaces/lobby.h"

#include <algorithm>
#include <cstring>

#include "interfaces/lobby/shared.h"

namespace eosr {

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
    const modification_object* object = modifications_.find(handle);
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

} // namespace eosr
