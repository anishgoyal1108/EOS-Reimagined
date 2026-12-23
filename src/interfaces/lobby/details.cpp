#include "interfaces/lobby.h"

#include <memory>
#include <mutex>
#include <utility>

#include "common/ids.h"
#include "interfaces/lobby/shared.h"

namespace eosr {

namespace {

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

void write_attribute(const session_attribute& from, EOS_Lobby_AttributeData& out,
                     std::string& key_storage, std::string& value_storage) {
    key_storage = from.key;
    out.ApiVersion = EOS_LOBBY_ATTRIBUTEDATA_API_LATEST;
    out.Key = key_storage.c_str();
    out.ValueType = static_cast<EOS_EAttributeType>(from.value_type);
    switch (from.value_type) {
        case attribute_bool: out.Value.AsBool = from.as_bool ? EOS_TRUE : EOS_FALSE; break;
        case attribute_int64: out.Value.AsInt64 = from.as_int64; break;
        case attribute_double: out.Value.AsDouble = from.as_double; break;
        default:
            value_storage = from.as_string;
            out.Value.AsUtf8 = value_storage.c_str();
            break;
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
