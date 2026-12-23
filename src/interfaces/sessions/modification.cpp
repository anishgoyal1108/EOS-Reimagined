#include "interfaces/sessions.h"

#include <cstring>
#include <memory>
#include <utility>

#include "common/ids.h"
#include "interfaces/sessions/shared.h"

namespace eosr {

namespace {

std::string text_or_empty(const char* value) {
    return (value != 0) ? value : std::string();
}

} // namespace

// Copy one EOS attribute into the shape we keep and put on the wire.
bool read_attribute(const EOS_Sessions_AttributeData* data, session_attribute& out) {
    if (data == 0 || data->Key == 0 || data->Key[0] == '\0') {
        return false;
    }
    if (std::strlen(data->Key) > EOS_SESSIONMODIFICATION_MAX_SESSION_ATTRIBUTE_LENGTH) {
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
            if (data->Value.AsUtf8 == 0 ||
                std::strlen(data->Value.AsUtf8) > max_attribute_value_length) {
                return false;
            }
            out.as_string = data->Value.AsUtf8;
            return true;
        default:
            return false;
    }
}

EOS_EResult sdk_sessions::create_session_modification(
    const EOS_Sessions_CreateSessionModificationOptions* options, EOS_HSessionModification* out) {
    if (out == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    *out = 0;
    if (options == 0 ||
        !version_ok(options->ApiVersion, EOS_SESSIONS_CREATESESSIONMODIFICATION_API_LATEST) ||
        options->SessionName == 0 || options->SessionName[0] == '\0' || options->BucketId == 0 ||
        !is_local_user(options->LocalUserId)) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    // Only if the struct is new enough to have the field, and within the SDK's length.
    const i32 version = options->ApiVersion;
    const std::string override_id =
        (version >= createsessionmod_with_session_id) ? text_or_empty(options->SessionId)
                                                      : std::string();
    if (!override_id.empty() &&
        (override_id.size() < EOS_SESSIONMODIFICATION_MIN_SESSIONIDOVERRIDE_LENGTH ||
         override_id.size() > EOS_SESSIONMODIFICATION_MAX_SESSIONIDOVERRIDE_LENGTH)) {
        return EOS_EResult::EOS_InvalidParameters;
    }

    std::unique_ptr<modification_object> object(new modification_object());
    object->session_name = options->SessionName;
    object->local_user = options->LocalUserId->id_str;
    object->creating = true;
    object->infos.session_id = override_id;
    object->infos.bucket_id = options->BucketId;
    object->infos.max_players = options->MaxPlayers;
    object->infos.host_address = "127.0.0.1";
    // Sanctions could not be asked for before the field existed, so an older struct means off.
    object->infos.sanctions_enabled = (version >= createsessionmod_with_sanctions) &&
                                      (options->bSanctionsEnabled == EOS_TRUE);
    *out = reinterpret_cast<EOS_HSessionModification>(modifications_.add(std::move(object)));
    return EOS_EResult::EOS_Success;
}

EOS_EResult sdk_sessions::update_session_modification(
    const EOS_Sessions_UpdateSessionModificationOptions* options, EOS_HSessionModification* out) {
    if (out == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    *out = 0;
    if (options == 0 ||
        !version_ok(options->ApiVersion, EOS_SESSIONS_UPDATESESSIONMODIFICATION_API_LATEST) ||
        options->SessionName == 0 || options->SessionName[0] == '\0') {
        return EOS_EResult::EOS_InvalidParameters;
    }
    const session* entry = find_by_name(options->SessionName);
    if (entry == 0) {
        return EOS_EResult::EOS_NotFound;
    }

    // Starts from the session as it is, so untouched fields stay.
    std::unique_ptr<modification_object> object(new modification_object());
    object->session_name = options->SessionName;
    object->local_user = entry->local_user;
    object->creating = false;
    object->infos = entry->infos;
    *out = reinterpret_cast<EOS_HSessionModification>(modifications_.add(std::move(object)));
    return EOS_EResult::EOS_Success;
}

EOS_EResult sdk_sessions::modification_set_bucket_id(
    void* handle, const EOS_SessionModification_SetBucketIdOptions* options) {
    if (options != 0 &&
        !version_ok(options->ApiVersion, EOS_SESSIONMODIFICATION_SETBUCKETID_API_LATEST)) {
        return EOS_EResult::EOS_IncompatibleVersion;
    }
    modification_object* object = modifications_.find(handle);
    if (object == 0 || options == 0 || options->BucketId == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    object->infos.bucket_id = options->BucketId;
    return EOS_EResult::EOS_Success;
}

EOS_EResult sdk_sessions::modification_set_host_address(
    void* handle, const EOS_SessionModification_SetHostAddressOptions* options) {
    if (options != 0 &&
        !version_ok(options->ApiVersion, EOS_SESSIONMODIFICATION_SETHOSTADDRESS_API_LATEST)) {
        return EOS_EResult::EOS_IncompatibleVersion;
    }
    modification_object* object = modifications_.find(handle);
    if (object == 0 || options == 0 || options->HostAddress == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    object->infos.host_address = options->HostAddress;
    return EOS_EResult::EOS_Success;
}

EOS_EResult sdk_sessions::modification_set_permission_level(
    void* handle, const EOS_SessionModification_SetPermissionLevelOptions* options) {
    if (options != 0 &&
        !version_ok(options->ApiVersion, EOS_SESSIONMODIFICATION_SETPERMISSIONLEVEL_API_LATEST)) {
        return EOS_EResult::EOS_IncompatibleVersion;
    }
    modification_object* object = modifications_.find(handle);
    if (object == 0 || options == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    object->infos.permission_level = static_cast<i32>(options->PermissionLevel);
    return EOS_EResult::EOS_Success;
}

EOS_EResult sdk_sessions::modification_set_join_in_progress(
    void* handle, const EOS_SessionModification_SetJoinInProgressAllowedOptions* options) {
    if (options != 0 &&
        !version_ok(options->ApiVersion,
                    EOS_SESSIONMODIFICATION_SETJOININPROGRESSALLOWED_API_LATEST)) {
        return EOS_EResult::EOS_IncompatibleVersion;
    }
    modification_object* object = modifications_.find(handle);
    if (object == 0 || options == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    object->infos.allow_join_in_progress = (options->bAllowJoinInProgress == EOS_TRUE);
    return EOS_EResult::EOS_Success;
}

EOS_EResult sdk_sessions::modification_set_max_players(
    void* handle, const EOS_SessionModification_SetMaxPlayersOptions* options) {
    if (options != 0 &&
        !version_ok(options->ApiVersion, EOS_SESSIONMODIFICATION_SETMAXPLAYERS_API_LATEST)) {
        return EOS_EResult::EOS_IncompatibleVersion;
    }
    modification_object* object = modifications_.find(handle);
    if (object == 0 || options == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    object->infos.max_players = options->MaxPlayers;
    return EOS_EResult::EOS_Success;
}

EOS_EResult sdk_sessions::modification_set_invites_allowed(
    void* handle, const EOS_SessionModification_SetInvitesAllowedOptions* options) {
    if (options != 0 &&
        !version_ok(options->ApiVersion, EOS_SESSIONMODIFICATION_SETINVITESALLOWED_API_LATEST)) {
        return EOS_EResult::EOS_IncompatibleVersion;
    }
    modification_object* object = modifications_.find(handle);
    if (object == 0 || options == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    object->infos.invites_allowed = (options->bInvitesAllowed == EOS_TRUE);
    return EOS_EResult::EOS_Success;
}

EOS_EResult sdk_sessions::modification_set_allowed_platform_ids(
    void* handle, const EOS_SessionModification_SetAllowedPlatformIdsOptions* options) {
    if (options != 0 &&
        !version_ok(options->ApiVersion,
                    EOS_SESSIONMODIFICATION_SETALLOWEDPLATFORMIDS_API_LATEST)) {
        return EOS_EResult::EOS_IncompatibleVersion;
    }
    if (modifications_.find(handle) == 0 || options == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    return EOS_EResult::EOS_Success;
}

EOS_EResult sdk_sessions::modification_add_attribute(
    void* handle, const EOS_SessionModification_AddAttributeOptions* options) {
    if (options != 0 &&
        !version_ok(options->ApiVersion, EOS_SESSIONMODIFICATION_ADDATTRIBUTE_API_LATEST)) {
        return EOS_EResult::EOS_IncompatibleVersion;
    }
    modification_object* object = modifications_.find(handle);
    if (object == 0 || options == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    session_attribute attribute;
    if (!read_attribute(options->SessionAttribute, attribute)) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    attribute.advertisement = static_cast<i32>(options->AdvertisementType);

    // Replacing an attribute we already carry is not growth, so the cap only bites on a new key.
    for (std::size_t i = 0; i < object->infos.attributes.size(); i++) {
        if (object->infos.attributes[i].key == attribute.key) {
            object->infos.attributes[i] = attribute;
            return EOS_EResult::EOS_Success;
        }
    }
    if (object->infos.attributes.size() >= EOS_SESSIONMODIFICATION_MAX_SESSION_ATTRIBUTES) {
        return EOS_EResult::EOS_LimitExceeded;
    }
    object->infos.attributes.push_back(attribute);
    return EOS_EResult::EOS_Success;
}

EOS_EResult sdk_sessions::modification_remove_attribute(
    void* handle, const EOS_SessionModification_RemoveAttributeOptions* options) {
    if (options != 0 &&
        !version_ok(options->ApiVersion, EOS_SESSIONMODIFICATION_REMOVEATTRIBUTE_API_LATEST)) {
        return EOS_EResult::EOS_IncompatibleVersion;
    }
    modification_object* object = modifications_.find(handle);
    if (object == 0 || options == 0 || options->Key == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    for (std::size_t i = 0; i < object->infos.attributes.size(); i++) {
        if (object->infos.attributes[i].key == options->Key) {
            object->infos.attributes.erase(object->infos.attributes.begin() + i);
            return EOS_EResult::EOS_Success;
        }
    }
    return EOS_EResult::EOS_NotFound;
}

void sdk_sessions::modification_release(void* handle) {
    modifications_.release(handle);
}

} // namespace eosr
