#include "interfaces/sessions.h"

#include <memory>
#include <mutex>
#include <utility>

#include "common/ids.h"
#include "interfaces/sessions/shared.h"

namespace eosr {

namespace {

// the structs CopyInfo hands the game, and the strings they point at

struct details_info_holder {
    EOS_SessionDetails_Info info;
    EOS_SessionDetails_Settings settings;
    std::string session_id;
    std::string host_address;
    std::string bucket_id;
};

struct active_info_holder {
    EOS_ActiveSession_Info info;
    details_info_holder details;
    std::string session_name;
};

struct attribute_holder {
    EOS_SessionDetails_Attribute attribute;
    EOS_Sessions_AttributeData data;
    std::string key;
    std::string value;
};

// These outlive their platform, and a pointer we never gave out is ignored.
std::mutex g_info_mutex;
std::map<void*, std::unique_ptr<details_info_holder> > g_details_infos;
std::map<void*, std::unique_ptr<active_info_holder> > g_active_infos;
std::map<void*, std::unique_ptr<attribute_holder> > g_attributes;

// Fill an EOS attribute from ours, borrowing `storage` for a string value.
void write_attribute(const session_attribute& from, EOS_Sessions_AttributeData& out,
                     std::string& key_storage, std::string& value_storage) {
    key_storage = from.key;
    out.ApiVersion = EOS_SESSIONS_ATTRIBUTEDATA_API_LATEST;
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

void fill_details_info(details_info_holder& holder, const session_infos& infos) {
    holder.session_id = infos.session_id;
    holder.host_address = infos.host_address;
    holder.bucket_id = infos.bucket_id;

    holder.settings.ApiVersion = EOS_SESSIONDETAILS_SETTINGS_API_LATEST;
    holder.settings.BucketId = holder.bucket_id.c_str();
    holder.settings.NumPublicConnections = infos.max_players;
    holder.settings.bAllowJoinInProgress = infos.allow_join_in_progress ? EOS_TRUE : EOS_FALSE;
    holder.settings.PermissionLevel =
        static_cast<EOS_EOnlineSessionPermissionLevel>(infos.permission_level);
    holder.settings.bInvitesAllowed = infos.invites_allowed ? EOS_TRUE : EOS_FALSE;
    holder.settings.bSanctionsEnabled = infos.sanctions_enabled ? EOS_TRUE : EOS_FALSE;
    holder.settings.AllowedPlatformIds = 0;
    holder.settings.AllowedPlatformIdsCount = 0;

    holder.info.ApiVersion = EOS_SESSIONDETAILS_INFO_API_LATEST;
    holder.info.SessionId = holder.session_id.c_str();
    holder.info.HostAddress = holder.host_address.c_str();
    holder.info.NumOpenPublicConnections = open_slots_of(infos);
    holder.info.Settings = &holder.settings;
    holder.info.OwnerUserId = infos.owner_id.empty()
                                  ? 0
                                  : id_registry::instance().get_product_user_id(infos.owner_id);
    holder.info.OwnerServerClientId = 0;
}

} // namespace

EOS_EResult sdk_sessions::details_copy_info(void* handle, EOS_SessionDetails_Info** out) {
    if (out == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    *out = 0;
    const details_object* object = details_.find(handle);
    if (object == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    std::unique_ptr<details_info_holder> holder(new details_info_holder());
    fill_details_info(*holder, object->infos);
    EOS_SessionDetails_Info* info = &holder->info;
    {
        std::lock_guard<std::mutex> lock(g_info_mutex);
        g_details_infos[info] = std::move(holder);
    }
    *out = info;
    return EOS_EResult::EOS_Success;
}

u32 sdk_sessions::details_attribute_count(void* handle) const {
    const details_object* object = details_.find(handle);
    return (object != 0) ? static_cast<u32>(object->infos.attributes.size()) : 0;
}

EOS_EResult sdk_sessions::details_copy_attribute_by_index(
    void* handle, const EOS_SessionDetails_CopySessionAttributeByIndexOptions* options,
    EOS_SessionDetails_Attribute** out) {
    if (out == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    *out = 0;
    if (options != 0 &&
        !version_ok(options->ApiVersion,
                    EOS_SESSIONDETAILS_COPYSESSIONATTRIBUTEBYINDEX_API_LATEST)) {
        return EOS_EResult::EOS_IncompatibleVersion;
    }
    const details_object* object = details_.find(handle);
    if (object == 0 || options == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (options->AttrIndex >= object->infos.attributes.size()) {
        return EOS_EResult::EOS_NotFound;
    }
    return emit_attribute(object->infos.attributes[options->AttrIndex], out);
}

EOS_EResult sdk_sessions::details_copy_attribute_by_key(
    void* handle, const EOS_SessionDetails_CopySessionAttributeByKeyOptions* options,
    EOS_SessionDetails_Attribute** out) {
    if (out == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    *out = 0;
    if (options != 0 &&
        !version_ok(options->ApiVersion, EOS_SESSIONDETAILS_COPYSESSIONATTRIBUTEBYKEY_API_LATEST)) {
        return EOS_EResult::EOS_IncompatibleVersion;
    }
    const details_object* object = details_.find(handle);
    if (object == 0 || options == 0 || options->AttrKey == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    for (std::size_t i = 0; i < object->infos.attributes.size(); i++) {
        if (object->infos.attributes[i].key == options->AttrKey) {
            return emit_attribute(object->infos.attributes[i], out);
        }
    }
    return EOS_EResult::EOS_NotFound;
}

EOS_EResult sdk_sessions::emit_attribute(const session_attribute& from,
                                         EOS_SessionDetails_Attribute** out) {
    std::unique_ptr<attribute_holder> holder(new attribute_holder());
    write_attribute(from, holder->data, holder->key, holder->value);
    holder->attribute.ApiVersion = EOS_SESSIONDETAILS_ATTRIBUTE_API_LATEST;
    holder->attribute.Data = &holder->data;
    holder->attribute.AdvertisementType =
        static_cast<EOS_ESessionAttributeAdvertisementType>(from.advertisement);

    EOS_SessionDetails_Attribute* attribute = &holder->attribute;
    {
        std::lock_guard<std::mutex> lock(g_info_mutex);
        g_attributes[attribute] = std::move(holder);
    }
    *out = attribute;
    return EOS_EResult::EOS_Success;
}

void sdk_sessions::details_release(void* handle) {
    details_.release(handle);
}

// ActiveSession

EOS_EResult sdk_sessions::copy_active_session_handle(
    const EOS_Sessions_CopyActiveSessionHandleOptions* options, EOS_HActiveSession* out) {
    if (out == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    *out = 0;
    if (options != 0 &&
        !version_ok(options->ApiVersion, EOS_SESSIONS_COPYACTIVESESSIONHANDLE_API_LATEST)) {
        return EOS_EResult::EOS_IncompatibleVersion;
    }
    if (options == 0 || options->SessionName == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    const session* entry = find_by_name(options->SessionName);
    if (entry == 0) {
        return EOS_EResult::EOS_NotFound;
    }
    std::unique_ptr<active_object> object(new active_object());
    object->session_name = options->SessionName;
    *out = reinterpret_cast<EOS_HActiveSession>(actives_.add(std::move(object)));
    return EOS_EResult::EOS_Success;
}

EOS_EResult sdk_sessions::active_copy_info(void* handle, EOS_ActiveSession_Info** out) {
    if (out == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    *out = 0;
    const active_object* object = actives_.find(handle);
    if (object == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    // The session may have ended; the header has no NotFound for this call.
    const session* entry = find_by_name(object->session_name);
    if (entry == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    std::unique_ptr<active_info_holder> holder(new active_info_holder());
    holder->session_name = object->session_name;
    fill_details_info(holder->details, entry->infos);
    holder->info.ApiVersion = EOS_ACTIVESESSION_INFO_API_LATEST;
    holder->info.SessionName = holder->session_name.c_str();
    holder->info.LocalUserId =
        entry->local_user.empty() ? 0
                                  : id_registry::instance().get_product_user_id(entry->local_user);
    holder->info.State = static_cast<EOS_EOnlineSessionState>(entry->infos.state);
    holder->info.SessionDetails = &holder->details.info;

    EOS_ActiveSession_Info* info = &holder->info;
    {
        std::lock_guard<std::mutex> lock(g_info_mutex);
        g_active_infos[info] = std::move(holder);
    }
    *out = info;
    return EOS_EResult::EOS_Success;
}

u32 sdk_sessions::active_registered_count(void* handle) const {
    const active_object* object = actives_.find(handle);
    const session* entry = (object != 0) ? find_by_name(object->session_name) : 0;
    return (entry != 0) ? static_cast<u32>(entry->infos.registered_players.size()) : 0;
}

EOS_ProductUserId sdk_sessions::active_registered_by_index(
    void* handle, const EOS_ActiveSession_GetRegisteredPlayerByIndexOptions* options) const {
    const active_object* object = actives_.find(handle);
    const session* entry = (object != 0) ? find_by_name(object->session_name) : 0;
    if (entry == 0 || options == 0 ||
        options->PlayerIndex >= entry->infos.registered_players.size()) {
        return 0;
    }
    return id_registry::instance().get_product_user_id(
        entry->infos.registered_players[options->PlayerIndex]);
}

void sdk_sessions::active_release(void* handle) {
    actives_.release(handle);
}

// The structs the game frees

void release_session_details_info(EOS_SessionDetails_Info* info) {
    if (info == 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_info_mutex);
    g_details_infos.erase(info);
}

void release_active_session_info(EOS_ActiveSession_Info* info) {
    if (info == 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_info_mutex);
    g_active_infos.erase(info);
}

void release_session_details_attribute(EOS_SessionDetails_Attribute* attribute) {
    if (attribute == 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_info_mutex);
    g_attributes.erase(attribute);
}

} // namespace eosr
