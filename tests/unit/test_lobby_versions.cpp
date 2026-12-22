#include "doctest.h"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "eos_common.h"
#include "eos_lobby_types.h"

#include "common/ids.h"
#include "core/callback_manager.h"
#include "core/settings.h"
#include "core/ui_event_store.h"
#include "interfaces/connect.h"
#include "interfaces/lobby.h"
#include "net/message_router.h"

using namespace eosr;

namespace {

EOS_EResult g_result;
int g_callback_count;
std::string g_lobby_id;

void reset_callback() {
    g_result = EOS_EResult::EOS_UnexpectedError;
    g_callback_count = 0;
    g_lobby_id.clear();
}

void EOS_CALL on_create(const EOS_Lobby_CreateLobbyCallbackInfo* info) {
    g_result = info != 0 ? info->ResultCode : EOS_EResult::EOS_UnexpectedError;
    g_lobby_id = (info != 0 && info->LobbyId != 0) ? info->LobbyId : "";
    ++g_callback_count;
}

void capture_result(EOS_EResult result) {
    g_result = result;
    ++g_callback_count;
}

void EOS_CALL on_destroy(const EOS_Lobby_DestroyLobbyCallbackInfo* info) {
    capture_result(info != 0 ? info->ResultCode : EOS_EResult::EOS_UnexpectedError);
}

void EOS_CALL on_leave(const EOS_Lobby_LeaveLobbyCallbackInfo* info) {
    capture_result(info != 0 ? info->ResultCode : EOS_EResult::EOS_UnexpectedError);
}

void EOS_CALL on_update(const EOS_Lobby_UpdateLobbyCallbackInfo* info) {
    capture_result(info != 0 ? info->ResultCode : EOS_EResult::EOS_UnexpectedError);
}

void EOS_CALL on_join(const EOS_Lobby_JoinLobbyCallbackInfo* info) {
    capture_result(info != 0 ? info->ResultCode : EOS_EResult::EOS_UnexpectedError);
}

void EOS_CALL on_join_by_id(const EOS_Lobby_JoinLobbyByIdCallbackInfo* info) {
    capture_result(info != 0 ? info->ResultCode : EOS_EResult::EOS_UnexpectedError);
}

void EOS_CALL on_promote(const EOS_Lobby_PromoteMemberCallbackInfo* info) {
    capture_result(info != 0 ? info->ResultCode : EOS_EResult::EOS_UnexpectedError);
}

void EOS_CALL on_kick(const EOS_Lobby_KickMemberCallbackInfo* info) {
    capture_result(info != 0 ? info->ResultCode : EOS_EResult::EOS_UnexpectedError);
}

void EOS_CALL on_find(const EOS_LobbySearch_FindCallbackInfo* info) {
    g_result = info != 0 ? info->ResultCode : EOS_EResult::EOS_UnexpectedError;
    ++g_callback_count;
}

void EOS_CALL on_lobby_update(const EOS_Lobby_LobbyUpdateReceivedCallbackInfo*) {}
void EOS_CALL on_member_update(const EOS_Lobby_LobbyMemberUpdateReceivedCallbackInfo*) {}
void EOS_CALL on_member_status(const EOS_Lobby_LobbyMemberStatusReceivedCallbackInfo*) {}

std::vector<i32> unsupported_versions(i32 latest) {
    std::vector<i32> versions;
    versions.push_back(0);
    versions.push_back(latest + 1);
    return versions;
}

void expect_incompatible(i32 latest, const std::function<EOS_EResult(i32)>& call) {
    const std::vector<i32> versions = unsupported_versions(latest);
    for (std::size_t i = 0; i < versions.size(); ++i) {
        CAPTURE(versions[i]);
        CHECK(call(versions[i]) == EOS_EResult::EOS_IncompatibleVersion);
    }
}

void expect_zero(i32 latest, const std::function<std::uintptr_t(i32)>& call) {
    const std::vector<i32> versions = unsupported_versions(latest);
    for (std::size_t i = 0; i < versions.size(); ++i) {
        CAPTURE(versions[i]);
        CHECK(call(versions[i]) == 0);
    }
}

void expect_invalid_notification(
    i32 latest, const std::function<EOS_NotificationId(i32)>& call) {
    const std::vector<i32> versions = unsupported_versions(latest);
    for (std::size_t i = 0; i < versions.size(); ++i) {
        CAPTURE(versions[i]);
        CHECK(call(versions[i]) == EOS_INVALID_NOTIFICATIONID);
    }
}

struct version_fixture {
    sdk_settings settings;
    callback_manager callbacks;
    message_router network;
    sdk_connect connect;
    ui_event_store events;
    sdk_lobby lobby;

    version_fixture()
        : connect(settings, callbacks, network),
          lobby(settings, callbacks, network, connect, events) {
        lobby.emu_init();
        reset_callback();
    }

    ~version_fixture() { lobby.emu_deinit(); }

    EOS_ProductUserId me() {
        return id_registry::instance().get_product_user_id(settings.product_user_id());
    }

    std::string host() {
        EOS_Lobby_CreateLobbyOptions options = {};
        options.ApiVersion = EOS_LOBBY_CREATELOBBY_API_LATEST;
        options.LocalUserId = me();
        options.MaxLobbyMembers = 4;
        options.PermissionLevel = EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED;
        options.BucketId = "versions";
        options.bAllowInvites = EOS_TRUE;
        reset_callback();
        lobby.create_lobby(&options, 0, on_create);
        CHECK(g_callback_count == 0);
        callbacks.tick();
        REQUIRE(g_result == EOS_EResult::EOS_Success);
        REQUIRE_FALSE(g_lobby_id.empty());
        return g_lobby_id;
    }

    EOS_HLobbyDetails details_for(const std::string& id) {
        EOS_Lobby_CopyLobbyDetailsHandleOptions options = {};
        options.ApiVersion = EOS_LOBBY_COPYLOBBYDETAILSHANDLE_API_LATEST;
        options.LocalUserId = me();
        options.LobbyId = id.c_str();
        EOS_HLobbyDetails details = 0;
        REQUIRE(lobby.copy_lobby_details_handle(&options, &details) == EOS_EResult::EOS_Success);
        return details;
    }
};

void expect_deferred_incompatible(callback_manager& callbacks, i32 latest,
                                  const std::function<void(i32)>& call) {
    const std::vector<i32> versions = unsupported_versions(latest);
    for (std::size_t i = 0; i < versions.size(); ++i) {
        CAPTURE(versions[i]);
        reset_callback();
        call(versions[i]);
        CHECK(g_callback_count == 0);
        callbacks.tick();
        CHECK(g_callback_count == 1);
        CHECK(g_result == EOS_EResult::EOS_IncompatibleVersion);
    }
}

void expect_deferred_result(callback_manager& callbacks, EOS_EResult expected,
                            const std::function<void()>& call) {
    reset_callback();
    call();
    CHECK(g_callback_count == 0);
    callbacks.tick();
    CHECK(g_callback_count == 1);
    CHECK(g_result == expected);
}

EOS_Lobby_AttributeData string_attribute(const char* key, const char* value) {
    EOS_Lobby_AttributeData data = {};
    data.ApiVersion = EOS_LOBBY_ATTRIBUTEDATA_API_LATEST;
    data.Key = key;
    data.ValueType = EOS_EAttributeType::EOS_AT_STRING;
    data.Value.AsUtf8 = value;
    return data;
}

} // namespace

TEST_CASE("Lobby lifecycle accepts historical versions and defers unsupported-version errors") {
    version_fixture fx;

    EOS_Lobby_CreateLobbyOptions create = {};
    create.LocalUserId = fx.me();
    create.MaxLobbyMembers = 4;
    create.PermissionLevel = EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED;
    expect_deferred_incompatible(fx.callbacks, EOS_LOBBY_CREATELOBBY_API_LATEST,
        [&](i32 version) {
            create.ApiVersion = version;
            fx.lobby.create_lobby(&create, 0, on_create);
        });

    const std::string id = fx.host();
    EOS_Lobby_DestroyLobbyOptions destroy = {};
    destroy.LocalUserId = fx.me();
    destroy.LobbyId = id.c_str();
    expect_deferred_incompatible(fx.callbacks, EOS_LOBBY_DESTROYLOBBY_API_LATEST,
        [&](i32 version) {
            destroy.ApiVersion = version;
            fx.lobby.destroy_lobby(&destroy, 0, on_destroy);
        });

    EOS_Lobby_LeaveLobbyOptions leave = {};
    leave.LocalUserId = fx.me();
    leave.LobbyId = id.c_str();
    expect_deferred_incompatible(fx.callbacks, EOS_LOBBY_LEAVELOBBY_API_LATEST,
        [&](i32 version) {
            leave.ApiVersion = version;
            fx.lobby.leave_lobby(&leave, 0, on_leave);
        });

    EOS_Lobby_UpdateLobbyModificationOptions open = {};
    open.LocalUserId = fx.me();
    open.LobbyId = id.c_str();
    expect_incompatible(EOS_LOBBY_UPDATELOBBYMODIFICATION_API_LATEST,
        [&](i32 version) {
            open.ApiVersion = version;
            EOS_HLobbyModification rejected = reinterpret_cast<EOS_HLobbyModification>(1);
            const EOS_EResult result = fx.lobby.update_lobby_modification(&open, &rejected);
            CHECK(rejected == 0);
            return result;
        });

    open.ApiVersion = EOS_LOBBY_UPDATELOBBYMODIFICATION_API_LATEST;
    EOS_HLobbyModification modification = 0;
    REQUIRE(fx.lobby.update_lobby_modification(&open, &modification) == EOS_EResult::EOS_Success);
    EOS_Lobby_UpdateLobbyOptions update = {};
    update.LobbyModificationHandle = modification;
    expect_deferred_incompatible(fx.callbacks, EOS_LOBBY_UPDATELOBBY_API_LATEST,
        [&](i32 version) {
            update.ApiVersion = version;
            fx.lobby.update_lobby(&update, 0, on_update);
        });

    EOS_Lobby_JoinLobbyOptions join = {};
    join.LocalUserId = fx.me();
    expect_deferred_incompatible(fx.callbacks, EOS_LOBBY_JOINLOBBY_API_LATEST,
        [&](i32 version) {
            join.ApiVersion = version;
            fx.lobby.join_lobby(&join, 0, on_join);
        });

    // RoR2's exact JoinLobby v4 is historical but supported; it reaches normal parameter
    // validation rather than being rejected as an incompatible layout.
    reset_callback();
    join.ApiVersion = 4;
    fx.lobby.join_lobby(&join, 0, on_join);
    CHECK(g_callback_count == 0);
    fx.callbacks.tick();
    CHECK(g_result == EOS_EResult::EOS_InvalidParameters);

    EOS_Lobby_JoinLobbyByIdOptions join_by_id = {};
    join_by_id.LocalUserId = fx.me();
    join_by_id.LobbyId = "missing";
    expect_deferred_incompatible(fx.callbacks, EOS_LOBBY_JOINLOBBYBYID_API_LATEST,
        [&](i32 version) {
            join_by_id.ApiVersion = version;
            fx.lobby.join_lobby_by_id(&join_by_id, 0, on_join_by_id);
        });

    fx.lobby.modification_release(modification);
}

TEST_CASE("Lobby nested LocalRTCOptions versions honor historical outer layouts") {
    version_fixture fx;

    EOS_Lobby_LocalRTCOptions rtc = {};
    CHECK(lobby_local_rtc_options_version_ok(0));
    rtc.ApiVersion = 0;
    CHECK_FALSE(lobby_local_rtc_options_version_ok(&rtc));
    rtc.ApiVersion = 1; // the layout used by RoR2's EOS SDK
    CHECK(lobby_local_rtc_options_version_ok(&rtc));
    rtc.ApiVersion = EOS_LOBBY_LOCALRTCOPTIONS_API_LATEST;
    CHECK(lobby_local_rtc_options_version_ok(&rtc));
    rtc.ApiVersion = EOS_LOBBY_LOCALRTCOPTIONS_API_LATEST + 1;
    CHECK_FALSE(lobby_local_rtc_options_version_ok(&rtc));

    EOS_Lobby_CreateLobbyOptions create = {};
    create.LocalUserId = fx.me();
    create.MaxLobbyMembers = 4;
    create.PermissionLevel = EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED;
    create.bAllowInvites = EOS_TRUE;
    create.ApiVersion = 5; // LocalRTCOptions arrived in outer v6.
    create.LocalRTCOptions = reinterpret_cast<const EOS_Lobby_LocalRTCOptions*>(1);
    expect_deferred_result(fx.callbacks, EOS_EResult::EOS_Success,
                           [&]() { fx.lobby.create_lobby(&create, 0, on_create); });

    create.ApiVersion = 6;
    create.bEnableRTCRoom = EOS_TRUE;
    create.LocalRTCOptions = &rtc;
    const std::vector<i32> invalid_nested =
        unsupported_versions(EOS_LOBBY_LOCALRTCOPTIONS_API_LATEST);
    for (std::size_t i = 0; i < invalid_nested.size(); ++i) {
        CAPTURE(invalid_nested[i]);
        rtc.ApiVersion = invalid_nested[i];
        expect_deferred_result(fx.callbacks, EOS_EResult::EOS_IncompatibleVersion,
                               [&]() { fx.lobby.create_lobby(&create, 0, on_create); });
    }
    for (i32 version = 1; version <= EOS_LOBBY_LOCALRTCOPTIONS_API_LATEST; ++version) {
        CAPTURE(version);
        rtc.ApiVersion = version;
        expect_deferred_result(fx.callbacks, EOS_EResult::EOS_Success,
                               [&]() { fx.lobby.create_lobby(&create, 0, on_create); });
    }

    EOS_Lobby_JoinLobbyOptions join = {};
    join.LocalUserId = fx.me();
    join.ApiVersion = 2; // LocalRTCOptions arrived in outer v3.
    join.LocalRTCOptions = reinterpret_cast<const EOS_Lobby_LocalRTCOptions*>(1);
    expect_deferred_result(fx.callbacks, EOS_EResult::EOS_InvalidParameters,
                           [&]() { fx.lobby.join_lobby(&join, 0, on_join); });

    join.ApiVersion = 3;
    join.LocalRTCOptions = &rtc;
    for (std::size_t i = 0; i < invalid_nested.size(); ++i) {
        CAPTURE(invalid_nested[i]);
        rtc.ApiVersion = invalid_nested[i];
        expect_deferred_result(fx.callbacks, EOS_EResult::EOS_IncompatibleVersion,
                               [&]() { fx.lobby.join_lobby(&join, 0, on_join); });
    }
    for (i32 version = 1; version <= EOS_LOBBY_LOCALRTCOPTIONS_API_LATEST; ++version) {
        CAPTURE(version);
        rtc.ApiVersion = version;
        expect_deferred_result(fx.callbacks, EOS_EResult::EOS_InvalidParameters,
                               [&]() { fx.lobby.join_lobby(&join, 0, on_join); });
    }
    join.ApiVersion = 4; // RoR2's JoinLobby outer layout.
    rtc.ApiVersion = 1;
    expect_deferred_result(fx.callbacks, EOS_EResult::EOS_InvalidParameters,
                           [&]() { fx.lobby.join_lobby(&join, 0, on_join); });

    EOS_Lobby_JoinLobbyByIdOptions join_by_id = {};
    join_by_id.ApiVersion = 1; // LocalRTCOptions was already present in outer v1.
    join_by_id.LocalUserId = fx.me();
    join_by_id.LocalRTCOptions = &rtc;
    for (std::size_t i = 0; i < invalid_nested.size(); ++i) {
        CAPTURE(invalid_nested[i]);
        rtc.ApiVersion = invalid_nested[i];
        expect_deferred_result(fx.callbacks, EOS_EResult::EOS_IncompatibleVersion,
                               [&]() { fx.lobby.join_lobby_by_id(&join_by_id, 0, on_join_by_id); });
    }
    for (i32 version = 1; version <= EOS_LOBBY_LOCALRTCOPTIONS_API_LATEST; ++version) {
        CAPTURE(version);
        rtc.ApiVersion = version;
        expect_deferred_result(fx.callbacks, EOS_EResult::EOS_InvalidParameters,
                               [&]() { fx.lobby.join_lobby_by_id(&join_by_id, 0, on_join_by_id); });
    }
    join_by_id.ApiVersion = 2; // RoR2's JoinLobbyById outer layout.
    rtc.ApiVersion = 1;
    expect_deferred_result(fx.callbacks, EOS_EResult::EOS_InvalidParameters,
                           [&]() { fx.lobby.join_lobby_by_id(&join_by_id, 0, on_join_by_id); });
}

TEST_CASE("Lobby search returns the documented unsupported-version result shape") {
    version_fixture fx;
    EOS_Lobby_CreateLobbySearchOptions create = {};
    create.MaxResults = 10;
    expect_incompatible(EOS_LOBBY_CREATELOBBYSEARCH_API_LATEST,
        [&](i32 version) {
            create.ApiVersion = version;
            EOS_HLobbySearch rejected = reinterpret_cast<EOS_HLobbySearch>(1);
            const EOS_EResult result = fx.lobby.create_lobby_search(&create, &rejected);
            CHECK(rejected == 0);
            return result;
        });

    create.ApiVersion = EOS_LOBBY_CREATELOBBYSEARCH_API_LATEST;
    EOS_HLobbySearch search = 0;
    REQUIRE(fx.lobby.create_lobby_search(&create, &search) == EOS_EResult::EOS_Success);

    EOS_LobbySearch_SetLobbyIdOptions by_id = {};
    by_id.LobbyId = "target";
    expect_incompatible(EOS_LOBBYSEARCH_SETLOBBYID_API_LATEST, [&](i32 version) {
        by_id.ApiVersion = version;
        return fx.lobby.search_set_lobby_id(search, &by_id);
    });

    EOS_LobbySearch_SetTargetUserIdOptions by_user = {};
    by_user.TargetUserId = fx.me();
    expect_incompatible(EOS_LOBBYSEARCH_SETTARGETUSERID_API_LATEST, [&](i32 version) {
        by_user.ApiVersion = version;
        return fx.lobby.search_set_target_user(search, &by_user);
    });

    EOS_Lobby_AttributeData attribute = string_attribute("build_id", "1");
    EOS_LobbySearch_SetParameterOptions parameter = {};
    parameter.Parameter = &attribute;
    parameter.ComparisonOp = EOS_EComparisonOp::EOS_CO_EQUAL;
    expect_incompatible(EOS_LOBBYSEARCH_SETPARAMETER_API_LATEST, [&](i32 version) {
        parameter.ApiVersion = version;
        return fx.lobby.search_set_parameter(search, &parameter);
    });

    EOS_LobbySearch_RemoveParameterOptions remove = {};
    remove.Key = "build_id";
    remove.ComparisonOp = EOS_EComparisonOp::EOS_CO_EQUAL;
    expect_incompatible(EOS_LOBBYSEARCH_REMOVEPARAMETER_API_LATEST, [&](i32 version) {
        remove.ApiVersion = version;
        return fx.lobby.search_remove_parameter(search, &remove);
    });

    EOS_LobbySearch_SetMaxResultsOptions maximum = {};
    maximum.MaxResults = 1;
    expect_incompatible(EOS_LOBBYSEARCH_SETMAXRESULTS_API_LATEST, [&](i32 version) {
        maximum.ApiVersion = version;
        return fx.lobby.search_set_max_results(search, &maximum);
    });

    EOS_LobbySearch_FindOptions find = {};
    find.LocalUserId = fx.me();
    expect_deferred_incompatible(fx.callbacks, EOS_LOBBYSEARCH_FIND_API_LATEST,
        [&](i32 version) {
            find.ApiVersion = version;
            fx.lobby.search_find(search, &find, 0, on_find);
        });

    EOS_LobbySearch_GetSearchResultCountOptions count = {};
    expect_zero(EOS_LOBBYSEARCH_GETSEARCHRESULTCOUNT_API_LATEST, [&](i32 version) {
        count.ApiVersion = version;
        return static_cast<std::uintptr_t>(fx.lobby.search_result_count(search, &count));
    });

    EOS_LobbySearch_CopySearchResultByIndexOptions copy = {};
    expect_incompatible(EOS_LOBBYSEARCH_COPYSEARCHRESULTBYINDEX_API_LATEST,
        [&](i32 version) {
            copy.ApiVersion = version;
            EOS_HLobbyDetails rejected = reinterpret_cast<EOS_HLobbyDetails>(1);
            const EOS_EResult result = fx.lobby.search_copy_result(search, &copy, &rejected);
            CHECK(rejected == 0);
            return result;
        });

    fx.lobby.search_release(search);
}

TEST_CASE("Lobby modification mutators reject zero and future option layouts") {
    version_fixture fx;
    const std::string id = fx.host();
    EOS_Lobby_UpdateLobbyModificationOptions open = {};
    open.ApiVersion = EOS_LOBBY_UPDATELOBBYMODIFICATION_API_LATEST;
    open.LocalUserId = fx.me();
    open.LobbyId = id.c_str();
    EOS_HLobbyModification modification = 0;
    REQUIRE(fx.lobby.update_lobby_modification(&open, &modification) == EOS_EResult::EOS_Success);

    EOS_LobbyModification_SetBucketIdOptions bucket = {};
    bucket.BucketId = "versions";
    expect_incompatible(EOS_LOBBYMODIFICATION_SETBUCKETID_API_LATEST, [&](i32 version) {
        bucket.ApiVersion = version;
        return fx.lobby.modification_set_bucket_id(modification, &bucket);
    });

    EOS_LobbyModification_SetPermissionLevelOptions permission = {};
    permission.PermissionLevel = EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED;
    expect_incompatible(EOS_LOBBYMODIFICATION_SETPERMISSIONLEVEL_API_LATEST,
        [&](i32 version) {
            permission.ApiVersion = version;
            return fx.lobby.modification_set_permission_level(modification, &permission);
        });

    EOS_LobbyModification_SetMaxMembersOptions members = {};
    members.MaxMembers = 4;
    expect_incompatible(EOS_LOBBYMODIFICATION_SETMAXMEMBERS_API_LATEST, [&](i32 version) {
        members.ApiVersion = version;
        return fx.lobby.modification_set_max_members(modification, &members);
    });

    EOS_LobbyModification_SetInvitesAllowedOptions invites = {};
    invites.bInvitesAllowed = EOS_TRUE;
    expect_incompatible(EOS_LOBBYMODIFICATION_SETINVITESALLOWED_API_LATEST,
        [&](i32 version) {
            invites.ApiVersion = version;
            return fx.lobby.modification_set_invites_allowed(modification, &invites);
        });

    EOS_LobbyModification_SetAllowedPlatformIdsOptions platforms = {};
    expect_incompatible(EOS_LOBBYMODIFICATION_SETALLOWEDPLATFORMIDS_API_LATEST,
        [&](i32 version) {
            platforms.ApiVersion = version;
            return fx.lobby.modification_set_allowed_platform_ids(modification, &platforms);
        });

    EOS_Lobby_AttributeData attribute = string_attribute("mode", "rainstorm");
    EOS_LobbyModification_AddAttributeOptions add = {};
    add.Attribute = &attribute;
    add.Visibility = EOS_ELobbyAttributeVisibility::EOS_LAT_PUBLIC;
    expect_incompatible(EOS_LOBBYMODIFICATION_ADDATTRIBUTE_API_LATEST, [&](i32 version) {
        add.ApiVersion = version;
        return fx.lobby.modification_add_attribute(modification, &add);
    });

    EOS_LobbyModification_RemoveAttributeOptions remove = {};
    remove.Key = "mode";
    expect_incompatible(EOS_LOBBYMODIFICATION_REMOVEATTRIBUTE_API_LATEST, [&](i32 version) {
        remove.ApiVersion = version;
        return fx.lobby.modification_remove_attribute(modification, &remove);
    });

    EOS_LobbyModification_AddMemberAttributeOptions add_member = {};
    add_member.Attribute = &attribute;
    add_member.Visibility = EOS_ELobbyAttributeVisibility::EOS_LAT_PUBLIC;
    expect_incompatible(EOS_LOBBYMODIFICATION_ADDMEMBERATTRIBUTE_API_LATEST,
        [&](i32 version) {
            add_member.ApiVersion = version;
            return fx.lobby.modification_add_member_attribute(modification, &add_member);
        });

    EOS_LobbyModification_RemoveMemberAttributeOptions remove_member = {};
    remove_member.Key = "mode";
    expect_incompatible(EOS_LOBBYMODIFICATION_REMOVEMEMBERATTRIBUTE_API_LATEST,
        [&](i32 version) {
            remove_member.ApiVersion = version;
            return fx.lobby.modification_remove_member_attribute(modification, &remove_member);
        });

    fx.lobby.modification_release(modification);
}

TEST_CASE("Lobby details getters and copies fail safely for unsupported option layouts") {
    version_fixture fx;
    const std::string id = fx.host();
    EOS_HLobbyDetails details = fx.details_for(id);

    EOS_Lobby_CopyLobbyDetailsHandleOptions copy_handle = {};
    copy_handle.LocalUserId = fx.me();
    copy_handle.LobbyId = id.c_str();
    expect_incompatible(EOS_LOBBY_COPYLOBBYDETAILSHANDLE_API_LATEST,
        [&](i32 version) {
            copy_handle.ApiVersion = version;
            EOS_HLobbyDetails rejected = reinterpret_cast<EOS_HLobbyDetails>(1);
            const EOS_EResult result =
                fx.lobby.copy_lobby_details_handle(&copy_handle, &rejected);
            CHECK(rejected == 0);
            return result;
        });

    EOS_LobbyDetails_CopyInfoOptions copy_info = {};
    expect_incompatible(EOS_LOBBYDETAILS_COPYINFO_API_LATEST, [&](i32 version) {
        copy_info.ApiVersion = version;
        EOS_LobbyDetails_Info* out = reinterpret_cast<EOS_LobbyDetails_Info*>(1);
        const EOS_EResult result = fx.lobby.details_copy_info(details, &copy_info, &out);
        CHECK(out == 0);
        return result;
    });

    EOS_LobbyDetails_GetLobbyOwnerOptions owner = {};
    expect_zero(EOS_LOBBYDETAILS_GETLOBBYOWNER_API_LATEST, [&](i32 version) {
        owner.ApiVersion = version;
        return reinterpret_cast<std::uintptr_t>(fx.lobby.details_get_lobby_owner(details, &owner));
    });

    EOS_LobbyDetails_GetAttributeCountOptions attribute_count = {};
    expect_zero(EOS_LOBBYDETAILS_GETATTRIBUTECOUNT_API_LATEST, [&](i32 version) {
        attribute_count.ApiVersion = version;
        return static_cast<std::uintptr_t>(
            fx.lobby.details_attribute_count(details, &attribute_count));
    });

    EOS_LobbyDetails_CopyAttributeByIndexOptions by_index = {};
    expect_incompatible(EOS_LOBBYDETAILS_COPYATTRIBUTEBYINDEX_API_LATEST,
        [&](i32 version) {
            by_index.ApiVersion = version;
            EOS_Lobby_Attribute* out = reinterpret_cast<EOS_Lobby_Attribute*>(1);
            const EOS_EResult result =
                fx.lobby.details_copy_attribute_by_index(details, &by_index, &out);
            CHECK(out == 0);
            return result;
        });

    EOS_LobbyDetails_CopyAttributeByKeyOptions by_key = {};
    by_key.AttrKey = "missing";
    expect_incompatible(EOS_LOBBYDETAILS_COPYATTRIBUTEBYKEY_API_LATEST,
        [&](i32 version) {
            by_key.ApiVersion = version;
            EOS_Lobby_Attribute* out = reinterpret_cast<EOS_Lobby_Attribute*>(1);
            const EOS_EResult result =
                fx.lobby.details_copy_attribute_by_key(details, &by_key, &out);
            CHECK(out == 0);
            return result;
        });

    EOS_LobbyDetails_GetMemberCountOptions member_count = {};
    expect_zero(EOS_LOBBYDETAILS_GETMEMBERCOUNT_API_LATEST, [&](i32 version) {
        member_count.ApiVersion = version;
        return static_cast<std::uintptr_t>(fx.lobby.details_member_count(details, &member_count));
    });

    EOS_LobbyDetails_GetMemberByIndexOptions member = {};
    expect_zero(EOS_LOBBYDETAILS_GETMEMBERBYINDEX_API_LATEST, [&](i32 version) {
        member.ApiVersion = version;
        return reinterpret_cast<std::uintptr_t>(fx.lobby.details_member_by_index(details, &member));
    });

    EOS_LobbyDetails_CopyMemberInfoOptions member_info = {};
    member_info.TargetUserId = fx.me();
    expect_incompatible(EOS_LOBBYDETAILS_COPYMEMBERINFO_API_LATEST, [&](i32 version) {
        member_info.ApiVersion = version;
        EOS_LobbyDetails_MemberInfo* out = reinterpret_cast<EOS_LobbyDetails_MemberInfo*>(1);
        const EOS_EResult result = fx.lobby.details_copy_member_info(details, &member_info, &out);
        CHECK(out == 0);
        return result;
    });

    EOS_LobbyDetails_GetMemberAttributeCountOptions member_attribute_count = {};
    member_attribute_count.TargetUserId = fx.me();
    expect_zero(EOS_LOBBYDETAILS_GETMEMBERATTRIBUTECOUNT_API_LATEST, [&](i32 version) {
        member_attribute_count.ApiVersion = version;
        return static_cast<std::uintptr_t>(
            fx.lobby.details_member_attribute_count(details, &member_attribute_count));
    });

    EOS_LobbyDetails_CopyMemberAttributeByIndexOptions member_attribute_by_index = {};
    member_attribute_by_index.TargetUserId = fx.me();
    expect_incompatible(EOS_LOBBYDETAILS_COPYMEMBERATTRIBUTEBYINDEX_API_LATEST,
        [&](i32 version) {
            member_attribute_by_index.ApiVersion = version;
            EOS_Lobby_Attribute* out = reinterpret_cast<EOS_Lobby_Attribute*>(1);
            const EOS_EResult result = fx.lobby.details_copy_member_attribute_by_index(
                details, &member_attribute_by_index, &out);
            CHECK(out == 0);
            return result;
        });

    EOS_LobbyDetails_CopyMemberAttributeByKeyOptions member_attribute = {};
    member_attribute.TargetUserId = fx.me();
    member_attribute.AttrKey = "missing";
    expect_incompatible(EOS_LOBBYDETAILS_COPYMEMBERATTRIBUTEBYKEY_API_LATEST,
        [&](i32 version) {
            member_attribute.ApiVersion = version;
            EOS_Lobby_Attribute* out = reinterpret_cast<EOS_Lobby_Attribute*>(1);
            const EOS_EResult result = fx.lobby.details_copy_member_attribute_by_key(
                details, &member_attribute, &out);
            CHECK(out == 0);
            return result;
        });

    fx.lobby.details_release(details);
}

TEST_CASE("Lobby notification registration rejects unsupported option layouts") {
    version_fixture fx;

    EOS_Lobby_AddNotifyLobbyUpdateReceivedOptions update = {};
    expect_invalid_notification(EOS_LOBBY_ADDNOTIFYLOBBYUPDATERECEIVED_API_LATEST,
        [&](i32 version) {
            update.ApiVersion = version;
            return fx.lobby.add_notify_lobby_update_received(&update, 0, on_lobby_update);
        });

    EOS_Lobby_AddNotifyLobbyMemberUpdateReceivedOptions member_update = {};
    expect_invalid_notification(EOS_LOBBY_ADDNOTIFYLOBBYMEMBERUPDATERECEIVED_API_LATEST,
        [&](i32 version) {
            member_update.ApiVersion = version;
            return fx.lobby.add_notify_lobby_member_update_received(
                &member_update, 0, on_member_update);
        });

    EOS_Lobby_AddNotifyLobbyMemberStatusReceivedOptions member_status = {};
    expect_invalid_notification(EOS_LOBBY_ADDNOTIFYLOBBYMEMBERSTATUSRECEIVED_API_LATEST,
        [&](i32 version) {
            member_status.ApiVersion = version;
            return fx.lobby.add_notify_lobby_member_status_received(
                &member_status, 0, on_member_status);
        });

    update.ApiVersion = EOS_LOBBY_ADDNOTIFYLOBBYUPDATERECEIVED_API_LATEST;
    const EOS_NotificationId valid =
        fx.lobby.add_notify_lobby_update_received(&update, 0, on_lobby_update);
    REQUIRE(valid != EOS_INVALID_NOTIFICATIONID);
    fx.lobby.remove_notify(valid);
}

TEST_CASE("Lobby rejects fabricated ProductUserId handles without dereferencing them") {
    version_fixture fx;
    EOS_ProductUserId fabricated = reinterpret_cast<EOS_ProductUserId>(
        static_cast<std::uintptr_t>(1));

    EOS_Lobby_CreateLobbyOptions create = {};
    create.ApiVersion = EOS_LOBBY_CREATELOBBY_API_LATEST;
    create.LocalUserId = fabricated;
    create.MaxLobbyMembers = 4;
    create.PermissionLevel = EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED;
    create.BucketId = "fabricated";
    expect_deferred_result(fx.callbacks, EOS_EResult::EOS_InvalidParameters, [&]() {
        fx.lobby.create_lobby(&create, 0, on_create);
    });
    CHECK(g_lobby_id.empty());

    const std::string id = fx.host();
    EOS_HLobbyDetails details = fx.details_for(id);

    EOS_Lobby_DestroyLobbyOptions destroy = {};
    destroy.ApiVersion = EOS_LOBBY_DESTROYLOBBY_API_LATEST;
    destroy.LocalUserId = fabricated;
    destroy.LobbyId = id.c_str();
    expect_deferred_result(fx.callbacks, EOS_EResult::EOS_InvalidParameters, [&]() {
        fx.lobby.destroy_lobby(&destroy, 0, on_destroy);
    });

    EOS_Lobby_LeaveLobbyOptions leave = {};
    leave.ApiVersion = EOS_LOBBY_LEAVELOBBY_API_LATEST;
    leave.LocalUserId = fabricated;
    leave.LobbyId = id.c_str();
    expect_deferred_result(fx.callbacks, EOS_EResult::EOS_InvalidParameters, [&]() {
        fx.lobby.leave_lobby(&leave, 0, on_leave);
    });

    EOS_Lobby_UpdateLobbyModificationOptions open = {};
    open.ApiVersion = EOS_LOBBY_UPDATELOBBYMODIFICATION_API_LATEST;
    open.LocalUserId = fabricated;
    open.LobbyId = id.c_str();
    EOS_HLobbyModification rejected_modification =
        reinterpret_cast<EOS_HLobbyModification>(static_cast<std::uintptr_t>(1));
    CHECK(fx.lobby.update_lobby_modification(&open, &rejected_modification) ==
          EOS_EResult::EOS_InvalidParameters);
    CHECK(rejected_modification == 0);

    EOS_Lobby_CopyLobbyDetailsHandleOptions copy_details = {};
    copy_details.ApiVersion = EOS_LOBBY_COPYLOBBYDETAILSHANDLE_API_LATEST;
    copy_details.LocalUserId = fabricated;
    copy_details.LobbyId = id.c_str();
    EOS_HLobbyDetails rejected_details =
        reinterpret_cast<EOS_HLobbyDetails>(static_cast<std::uintptr_t>(1));
    CHECK(fx.lobby.copy_lobby_details_handle(&copy_details, &rejected_details) ==
          EOS_EResult::EOS_InvalidParameters);
    CHECK(rejected_details == 0);

    EOS_Lobby_GetRTCRoomNameOptions room_name = {};
    room_name.ApiVersion = EOS_LOBBY_GETRTCROOMNAME_API_LATEST;
    room_name.LocalUserId = fabricated;
    room_name.LobbyId = id.c_str();
    char room_buffer[32] = {};
    u32 room_length = static_cast<u32>(sizeof(room_buffer));
    CHECK(fx.lobby.get_rtc_room_name(&room_name, room_buffer, &room_length) ==
          EOS_EResult::EOS_InvalidParameters);

    EOS_Lobby_IsRTCRoomConnectedOptions connected = {};
    connected.ApiVersion = EOS_LOBBY_ISRTCROOMCONNECTED_API_LATEST;
    connected.LocalUserId = fabricated;
    connected.LobbyId = id.c_str();
    EOS_Bool is_connected = EOS_TRUE;
    CHECK(fx.lobby.is_rtc_room_connected(&connected, &is_connected) ==
          EOS_EResult::EOS_InvalidParameters);
    CHECK(is_connected == EOS_FALSE);

    EOS_Lobby_JoinLobbyOptions join = {};
    join.ApiVersion = EOS_LOBBY_JOINLOBBY_API_LATEST;
    join.LobbyDetailsHandle = details;
    join.LocalUserId = fabricated;
    expect_deferred_result(fx.callbacks, EOS_EResult::EOS_InvalidParameters, [&]() {
        fx.lobby.join_lobby(&join, 0, on_join);
    });

    EOS_Lobby_JoinLobbyByIdOptions join_by_id = {};
    join_by_id.ApiVersion = EOS_LOBBY_JOINLOBBYBYID_API_LATEST;
    join_by_id.LobbyId = id.c_str();
    join_by_id.LocalUserId = fabricated;
    expect_deferred_result(fx.callbacks, EOS_EResult::EOS_InvalidParameters, [&]() {
        fx.lobby.join_lobby_by_id(&join_by_id, 0, on_join_by_id);
    });

    EOS_Lobby_PromoteMemberOptions promote = {};
    promote.ApiVersion = EOS_LOBBY_PROMOTEMEMBER_API_LATEST;
    promote.LobbyId = id.c_str();
    promote.LocalUserId = fabricated;
    promote.TargetUserId = fx.me();
    expect_deferred_result(fx.callbacks, EOS_EResult::EOS_InvalidParameters, [&]() {
        fx.lobby.promote_member(&promote, 0, on_promote);
    });
    promote.LocalUserId = fx.me();
    promote.TargetUserId = fabricated;
    expect_deferred_result(fx.callbacks, EOS_EResult::EOS_InvalidParameters, [&]() {
        fx.lobby.promote_member(&promote, 0, on_promote);
    });

    EOS_Lobby_KickMemberOptions kick = {};
    kick.ApiVersion = EOS_LOBBY_KICKMEMBER_API_LATEST;
    kick.LobbyId = id.c_str();
    kick.LocalUserId = fabricated;
    kick.TargetUserId = fx.me();
    expect_deferred_result(fx.callbacks, EOS_EResult::EOS_InvalidParameters, [&]() {
        fx.lobby.kick_member(&kick, 0, on_kick);
    });
    kick.LocalUserId = fx.me();
    kick.TargetUserId = fabricated;
    expect_deferred_result(fx.callbacks, EOS_EResult::EOS_InvalidParameters, [&]() {
        fx.lobby.kick_member(&kick, 0, on_kick);
    });

    EOS_Lobby_CreateLobbySearchOptions create_search = {};
    create_search.ApiVersion = EOS_LOBBY_CREATELOBBYSEARCH_API_LATEST;
    create_search.MaxResults = 1;
    EOS_HLobbySearch search = 0;
    REQUIRE(fx.lobby.create_lobby_search(&create_search, &search) == EOS_EResult::EOS_Success);

    EOS_LobbySearch_SetTargetUserIdOptions target = {};
    target.ApiVersion = EOS_LOBBYSEARCH_SETTARGETUSERID_API_LATEST;
    target.TargetUserId = fabricated;
    CHECK(fx.lobby.search_set_target_user(search, &target) ==
          EOS_EResult::EOS_InvalidParameters);

    EOS_LobbySearch_FindOptions find = {};
    find.ApiVersion = EOS_LOBBYSEARCH_FIND_API_LATEST;
    find.LocalUserId = fabricated;
    expect_deferred_result(fx.callbacks, EOS_EResult::EOS_InvalidParameters, [&]() {
        fx.lobby.search_find(search, &find, 0, on_find);
    });

    EOS_LobbyDetails_CopyMemberInfoOptions member_info = {};
    member_info.ApiVersion = EOS_LOBBYDETAILS_COPYMEMBERINFO_API_LATEST;
    member_info.TargetUserId = fabricated;
    EOS_LobbyDetails_MemberInfo* rejected_member =
        reinterpret_cast<EOS_LobbyDetails_MemberInfo*>(static_cast<std::uintptr_t>(1));
    CHECK(fx.lobby.details_copy_member_info(details, &member_info, &rejected_member) ==
          EOS_EResult::EOS_InvalidParameters);
    CHECK(rejected_member == 0);

    EOS_LobbyDetails_GetMemberAttributeCountOptions member_attribute_count = {};
    member_attribute_count.ApiVersion = EOS_LOBBYDETAILS_GETMEMBERATTRIBUTECOUNT_API_LATEST;
    member_attribute_count.TargetUserId = fabricated;
    CHECK(fx.lobby.details_member_attribute_count(details, &member_attribute_count) == 0);

    EOS_LobbyDetails_CopyMemberAttributeByIndexOptions member_attribute_by_index = {};
    member_attribute_by_index.ApiVersion =
        EOS_LOBBYDETAILS_COPYMEMBERATTRIBUTEBYINDEX_API_LATEST;
    member_attribute_by_index.TargetUserId = fabricated;
    EOS_Lobby_Attribute* rejected_attribute =
        reinterpret_cast<EOS_Lobby_Attribute*>(static_cast<std::uintptr_t>(1));
    CHECK(fx.lobby.details_copy_member_attribute_by_index(
              details, &member_attribute_by_index, &rejected_attribute) ==
          EOS_EResult::EOS_InvalidParameters);
    CHECK(rejected_attribute == 0);

    EOS_LobbyDetails_CopyMemberAttributeByKeyOptions member_attribute_by_key = {};
    member_attribute_by_key.ApiVersion = EOS_LOBBYDETAILS_COPYMEMBERATTRIBUTEBYKEY_API_LATEST;
    member_attribute_by_key.TargetUserId = fabricated;
    member_attribute_by_key.AttrKey = "missing";
    rejected_attribute =
        reinterpret_cast<EOS_Lobby_Attribute*>(static_cast<std::uintptr_t>(1));
    CHECK(fx.lobby.details_copy_member_attribute_by_key(
              details, &member_attribute_by_key, &rejected_attribute) ==
          EOS_EResult::EOS_InvalidParameters);
    CHECK(rejected_attribute == 0);

    fx.lobby.search_release(search);
    fx.lobby.details_release(details);
}
