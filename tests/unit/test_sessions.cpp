#include "doctest.h"

#include <chrono>
#include <cstdint>
#include <cstring>
#include <functional>
#include <limits>
#include <string>
#include <thread>
#include <vector>

#include "eos_common.h"
#include "eos_sessions_types.h"

#include "common/ids.h"
#include "common/log.h"
#include "core/callback_manager.h"
#include "core/settings.h"
#include "common/byte_buffer.h"
#include "interfaces/connect.h"
#include "interfaces/sessions.h"
#include "net/message_router.h"
#include "net/messages.h"
#include "net/wire.h"
#include "regex_cases.h"

using namespace eosr;

namespace {

EOS_EResult g_update_result;
std::string g_update_id;
bool g_update_fired;

void EOS_CALL on_update(const EOS_Sessions_UpdateSessionCallbackInfo* info) {
    g_update_fired = true;
    g_update_result = info->ResultCode;
    g_update_id = (info->SessionId != 0) ? info->SessionId : "";
}

EOS_EResult g_simple_result;
bool g_simple_fired;
void EOS_CALL on_simple(const EOS_Sessions_StartSessionCallbackInfo* info) {
    g_simple_fired = true;
    g_simple_result = info->ResultCode;
}

u32 g_registered_count;
EOS_ProductUserId g_registered_player;
void EOS_CALL on_registered(const EOS_Sessions_RegisterPlayersCallbackInfo* info) {
    g_simple_fired = true;
    g_simple_result = info->ResultCode;
    g_registered_count = info->RegisteredPlayersCount;
    g_registered_player =
        (info->RegisteredPlayersCount > 0 && info->RegisteredPlayers != 0)
            ? info->RegisteredPlayers[0]
            : 0;
}

void EOS_CALL on_unregistered(const EOS_Sessions_UnregisterPlayersCallbackInfo* info) {
    g_simple_fired = true;
    g_simple_result = info->ResultCode;
    g_registered_count = info->UnregisteredPlayersCount;
    g_registered_player =
        (info->UnregisteredPlayersCount > 0 && info->UnregisteredPlayers != 0)
            ? info->UnregisteredPlayers[0]
            : 0;
}

EOS_EResult g_find_result;
bool g_find_fired;
void EOS_CALL on_find(const EOS_SessionSearch_FindCallbackInfo* info) {
    g_find_fired = true;
    g_find_result = info->ResultCode;
}

void EOS_CALL on_counted_update(const EOS_Sessions_UpdateSessionCallbackInfo* info) {
    ++*static_cast<u32*>(info->ClientData);
}

void EOS_CALL on_counted_simple(const EOS_Sessions_StartSessionCallbackInfo* info) {
    ++*static_cast<u32*>(info->ClientData);
}

void EOS_CALL on_counted_registered(const EOS_Sessions_RegisterPlayersCallbackInfo* info) {
    ++*static_cast<u32*>(info->ClientData);
}

void EOS_CALL on_counted_unregistered(const EOS_Sessions_UnregisterPlayersCallbackInfo* info) {
    ++*static_cast<u32*>(info->ClientData);
}

// Everything a session needs, wired together the way the platform wires it.
struct sessions_fixture {
    sdk_settings settings;
    callback_manager callbacks;
    message_router network;
    sdk_connect connect;
    ui_event_store events;
    sdk_sessions sessions;

    sessions_fixture() : connect(settings, callbacks, network), sessions(settings, callbacks, network, connect, events) {
        sessions.emu_init();
        g_update_fired = false;
        g_simple_fired = false;
        g_find_fired = false;
        g_update_result = EOS_EResult::EOS_UnexpectedError;
        g_simple_result = EOS_EResult::EOS_UnexpectedError;
        g_find_result = EOS_EResult::EOS_UnexpectedError;
        g_registered_count = 0;
        g_registered_player = 0;
    }
    ~sessions_fixture() { sessions.emu_deinit(); }

    EOS_ProductUserId me() {
        return id_registry::instance().get_product_user_id(settings.product_user_id());
    }

    // Host a session, returning its id.
    std::string host(const char* name, const char* bucket, u32 max_players) {
        EOS_Sessions_CreateSessionModificationOptions create = {};
        create.ApiVersion = EOS_SESSIONS_CREATESESSIONMODIFICATION_API_LATEST;
        create.SessionName = name;
        create.BucketId = bucket;
        create.MaxPlayers = max_players;
        create.LocalUserId = me();
        EOS_HSessionModification handle = 0;
        REQUIRE(sessions.create_session_modification(&create, &handle) == EOS_EResult::EOS_Success);

        EOS_Sessions_UpdateSessionOptions update = {};
        update.ApiVersion = EOS_SESSIONS_UPDATESESSION_API_LATEST;
        update.SessionModificationHandle = handle;
        sessions.update_session(&update, 0, on_update);
        callbacks.tick();
        sessions.modification_release(handle);
        return g_update_id;
    }
};

EOS_Sessions_AttributeData string_attribute(const char* key, const char* value) {
    EOS_Sessions_AttributeData data = {};
    data.ApiVersion = EOS_SESSIONS_ATTRIBUTEDATA_API_LATEST;
    data.Key = key;
    data.ValueType = EOS_EAttributeType::EOS_AT_STRING;
    data.Value.AsUtf8 = value;
    return data;
}

EOS_Sessions_AttributeData int_attribute(const char* key, i64 value) {
    EOS_Sessions_AttributeData data = {};
    data.ApiVersion = EOS_SESSIONS_ATTRIBUTEDATA_API_LATEST;
    data.Key = key;
    data.ValueType = EOS_EAttributeType::EOS_AT_INT64;
    data.Value.AsInt64 = value;
    return data;
}

u32 find_attribute_count(sessions_fixture& fx, const EOS_Sessions_AttributeData& wanted,
                         EOS_EComparisonOp comparison) {
    EOS_Sessions_CreateSessionSearchOptions create = {};
    create.ApiVersion = EOS_SESSIONS_CREATESESSIONSEARCH_API_LATEST;
    create.MaxSearchResults = 10;
    EOS_HSessionSearch search = 0;
    REQUIRE(fx.sessions.create_session_search(&create, &search) == EOS_EResult::EOS_Success);
    EOS_SessionSearch_SetParameterOptions parameter = {};
    parameter.ApiVersion = EOS_SESSIONSEARCH_SETPARAMETER_API_LATEST;
    parameter.Parameter = &wanted;
    parameter.ComparisonOp = comparison;
    REQUIRE(fx.sessions.search_set_parameter(search, &parameter) == EOS_EResult::EOS_Success);
    EOS_SessionSearch_FindOptions find = {};
    find.ApiVersion = EOS_SESSIONSEARCH_FIND_API_LATEST;
    find.LocalUserId = fx.me();
    fx.sessions.search_find(search, &find, 0, on_find);
    fx.callbacks.tick();
    REQUIRE(g_find_result == EOS_EResult::EOS_Success);
    const u32 count = fx.sessions.search_result_count(search);
    fx.sessions.search_release(search);
    return count;
}

EOS_Sessions_AttributeData double_attribute(const char* key, f64 value) {
    EOS_Sessions_AttributeData data = {};
    data.ApiVersion = EOS_SESSIONS_ATTRIBUTEDATA_API_LATEST;
    data.Key = key;
    data.ValueType = EOS_EAttributeType::EOS_AT_DOUBLE;
    data.Value.AsDouble = value;
    return data;
}

EOS_Sessions_AttributeData bool_attribute(const char* key, bool value) {
    EOS_Sessions_AttributeData data = {};
    data.ApiVersion = EOS_SESSIONS_ATTRIBUTEDATA_API_LATEST;
    data.Key = key;
    data.ValueType = EOS_EAttributeType::EOS_AT_BOOLEAN;
    data.Value.AsBool = value ? EOS_TRUE : EOS_FALSE;
    return data;
}

std::string host_with(sessions_fixture& fx, const char* name,
                      const std::vector<EOS_Sessions_AttributeData>& attributes) {
    EOS_Sessions_CreateSessionModificationOptions create = {};
    create.ApiVersion = EOS_SESSIONS_CREATESESSIONMODIFICATION_API_LATEST;
    create.SessionName = name;
    create.BucketId = "Coop";
    create.MaxPlayers = 4;
    create.LocalUserId = fx.me();
    EOS_HSessionModification handle = 0;
    REQUIRE(fx.sessions.create_session_modification(&create, &handle) == EOS_EResult::EOS_Success);
    for (const EOS_Sessions_AttributeData& attribute : attributes) {
        EOS_SessionModification_AddAttributeOptions add = {};
        add.ApiVersion = EOS_SESSIONMODIFICATION_ADDATTRIBUTE_API_LATEST;
        add.SessionAttribute = &attribute;
        add.AdvertisementType = EOS_ESessionAttributeAdvertisementType::EOS_SAAT_Advertise;
        REQUIRE(fx.sessions.modification_add_attribute(handle, &add) == EOS_EResult::EOS_Success);
    }
    EOS_Sessions_UpdateSessionOptions update = {};
    update.ApiVersion = EOS_SESSIONS_UPDATESESSION_API_LATEST;
    update.SessionModificationHandle = handle;
    fx.sessions.update_session(&update, 0, on_update);
    fx.callbacks.tick();
    fx.sessions.modification_release(handle);
    REQUIRE(g_update_result == EOS_EResult::EOS_Success);
    return g_update_id;
}

std::vector<std::string> nearest_ids(sessions_fixture& fx,
                                     const std::vector<EOS_Sessions_AttributeData>& wanted,
                                     u32 maximum) {
    EOS_Sessions_CreateSessionSearchOptions create = {};
    create.ApiVersion = EOS_SESSIONS_CREATESESSIONSEARCH_API_LATEST;
    create.MaxSearchResults = maximum;
    EOS_HSessionSearch search = 0;
    REQUIRE(fx.sessions.create_session_search(&create, &search) == EOS_EResult::EOS_Success);
    for (const EOS_Sessions_AttributeData& attribute : wanted) {
        EOS_SessionSearch_SetParameterOptions parameter = {};
        parameter.ApiVersion = EOS_SESSIONSEARCH_SETPARAMETER_API_LATEST;
        parameter.Parameter = &attribute;
        parameter.ComparisonOp = EOS_EComparisonOp::EOS_CO_DISTANCE;
        REQUIRE(fx.sessions.search_set_parameter(search, &parameter) == EOS_EResult::EOS_Success);
    }
    EOS_SessionSearch_FindOptions find = {};
    find.ApiVersion = EOS_SESSIONSEARCH_FIND_API_LATEST;
    find.LocalUserId = fx.me();
    fx.sessions.search_find(search, &find, 0, on_find);
    fx.callbacks.tick();
    std::vector<std::string> ids;
    for (u32 i = 0; i < fx.sessions.search_result_count(search); ++i) {
        EOS_SessionSearch_CopySearchResultByIndexOptions pick = {};
        pick.ApiVersion = EOS_SESSIONSEARCH_COPYSEARCHRESULTBYINDEX_API_LATEST;
        pick.SessionIndex = i;
        EOS_HSessionDetails details = 0;
        REQUIRE(fx.sessions.search_copy_result(search, &pick, &details) == EOS_EResult::EOS_Success);
        EOS_SessionDetails_Info* info = 0;
        REQUIRE(fx.sessions.details_copy_info(details, &info) == EOS_EResult::EOS_Success);
        ids.push_back(info->SessionId);
        release_session_details_info(info);
        fx.sessions.details_release(details);
    }
    fx.sessions.search_release(search);
    return ids;
}

EOS_HSessionDetails own_details(sessions_fixture& fx, const std::string& id) {
    EOS_Sessions_CreateSessionSearchOptions create = {};
    create.ApiVersion = EOS_SESSIONS_CREATESESSIONSEARCH_API_LATEST;
    create.MaxSearchResults = 1;
    EOS_HSessionSearch search = 0;
    REQUIRE(fx.sessions.create_session_search(&create, &search) == EOS_EResult::EOS_Success);
    EOS_SessionSearch_SetSessionIdOptions by_id = {};
    by_id.ApiVersion = EOS_SESSIONSEARCH_SETSESSIONID_API_LATEST;
    by_id.SessionId = id.c_str();
    REQUIRE(fx.sessions.search_set_session_id(search, &by_id) == EOS_EResult::EOS_Success);
    EOS_SessionSearch_FindOptions find = {};
    find.ApiVersion = EOS_SESSIONSEARCH_FIND_API_LATEST;
    find.LocalUserId = fx.me();
    fx.sessions.search_find(search, &find, 0, on_find);
    fx.callbacks.tick();
    EOS_SessionSearch_CopySearchResultByIndexOptions pick = {};
    pick.ApiVersion = EOS_SESSIONSEARCH_COPYSEARCHRESULTBYINDEX_API_LATEST;
    EOS_HSessionDetails details = 0;
    REQUIRE(fx.sessions.search_copy_result(search, &pick, &details) == EOS_EResult::EOS_Success);
    fx.sessions.search_release(search);
    return details;
}

EOS_HActiveSession copy_active(sessions_fixture& fx, const char* name) {
    EOS_Sessions_CopyActiveSessionHandleOptions copy = {};
    copy.ApiVersion = EOS_SESSIONS_COPYACTIVESESSIONHANDLE_API_LATEST;
    copy.SessionName = name;
    EOS_HActiveSession active = 0;
    REQUIRE(fx.sessions.copy_active_session_handle(&copy, &active) == EOS_EResult::EOS_Success);
    return active;
}

EOS_EOnlineSessionState active_state(sessions_fixture& fx, EOS_HActiveSession active) {
    EOS_ActiveSession_Info* info = 0;
    REQUIRE(fx.sessions.active_copy_info(active, &info) == EOS_EResult::EOS_Success);
    REQUIRE((info != 0));
    const EOS_EOnlineSessionState state = info->State;
    release_active_session_info(info);
    return state;
}

u32 active_max_players(sessions_fixture& fx, EOS_HActiveSession active) {
    EOS_ActiveSession_Info* info = 0;
    REQUIRE(fx.sessions.active_copy_info(active, &info) == EOS_EResult::EOS_Success);
    REQUIRE((info != 0));
    REQUIRE((info->SessionDetails != 0));
    REQUIRE((info->SessionDetails->Settings != 0));
    const u32 max_players = info->SessionDetails->Settings->NumPublicConnections;
    release_active_session_info(info);
    return max_players;
}

void register_now(sessions_fixture& fx, const char* name, EOS_ProductUserId* players, u32 count) {
    EOS_Sessions_RegisterPlayersOptions add = {};
    add.ApiVersion = EOS_SESSIONS_REGISTERPLAYERS_API_LATEST;
    add.SessionName = name;
    add.PlayersToRegister = players;
    add.PlayersToRegisterCount = count;
    g_simple_fired = false;
    fx.sessions.register_players(&add, 0, on_registered);
    fx.callbacks.tick();
    REQUIRE(g_simple_fired);
    REQUIRE(g_simple_result == EOS_EResult::EOS_Success);
}

EOS_ProductUserId fabricated_product_user_id() {
    return reinterpret_cast<EOS_ProductUserId>(static_cast<std::uintptr_t>(1));
}

} // namespace

TEST_CASE("Session APIs reject fabricated product-user handles without dereferencing them") {
    sessions_fixture fx;

    EOS_Sessions_CreateSessionModificationOptions create = {};
    create.ApiVersion = EOS_SESSIONS_CREATESESSIONMODIFICATION_API_LATEST;
    create.SessionName = "bad-owner";
    create.BucketId = "Region:Coop";
    create.MaxPlayers = 4;
    create.LocalUserId = fabricated_product_user_id();
    EOS_HSessionModification modification =
        reinterpret_cast<EOS_HSessionModification>(static_cast<std::uintptr_t>(1));
    CHECK(fx.sessions.create_session_modification(&create, &modification) ==
          EOS_EResult::EOS_InvalidParameters);
    CHECK((modification == 0));

    fx.host("safe-session", "Region:Coop", 4);
    EOS_ProductUserId players[] = {fabricated_product_user_id()};
    EOS_Sessions_RegisterPlayersOptions add = {};
    add.ApiVersion = EOS_SESSIONS_REGISTERPLAYERS_API_LATEST;
    add.SessionName = "safe-session";
    add.PlayersToRegister = players;
    add.PlayersToRegisterCount = 1;
    g_simple_fired = false;
    fx.sessions.register_players(&add, 0, on_registered);
    CHECK_FALSE(g_simple_fired);
    fx.callbacks.tick();
    CHECK(g_simple_fired);
    CHECK(g_simple_result == EOS_EResult::EOS_InvalidParameters);
    CHECK(g_registered_count == 0);
    CHECK((g_registered_player == 0));

    EOS_Sessions_UnregisterPlayersOptions remove = {};
    remove.ApiVersion = EOS_SESSIONS_UNREGISTERPLAYERS_API_LATEST;
    remove.SessionName = "safe-session";
    remove.PlayersToUnregister = players;
    remove.PlayersToUnregisterCount = 1;
    g_simple_fired = false;
    g_simple_result = EOS_EResult::EOS_UnexpectedError;
    fx.sessions.unregister_players(&remove, 0, on_unregistered);
    CHECK_FALSE(g_simple_fired);
    fx.callbacks.tick();
    CHECK(g_simple_fired);
    CHECK(g_simple_result == EOS_EResult::EOS_InvalidParameters);
    CHECK(g_registered_count == 0);
    CHECK((g_registered_player == 0));

    EOS_Sessions_CreateSessionSearchOptions create_search = {};
    create_search.ApiVersion = EOS_SESSIONS_CREATESESSIONSEARCH_API_LATEST;
    create_search.MaxSearchResults = 4;
    EOS_HSessionSearch search = 0;
    REQUIRE(fx.sessions.create_session_search(&create_search, &search) == EOS_EResult::EOS_Success);

    EOS_SessionSearch_SetTargetUserIdOptions target = {};
    target.ApiVersion = EOS_SESSIONSEARCH_SETTARGETUSERID_API_LATEST;
    target.TargetUserId = fabricated_product_user_id();
    CHECK(fx.sessions.search_set_target_user(search, &target) ==
          EOS_EResult::EOS_InvalidParameters);

    EOS_SessionSearch_SetSessionIdOptions session_id = {};
    session_id.ApiVersion = EOS_SESSIONSEARCH_SETSESSIONID_API_LATEST;
    session_id.SessionId = "safe-session-id";
    REQUIRE(fx.sessions.search_set_session_id(search, &session_id) == EOS_EResult::EOS_Success);
    EOS_SessionSearch_FindOptions find = {};
    find.ApiVersion = EOS_SESSIONSEARCH_FIND_API_LATEST;
    find.LocalUserId = fabricated_product_user_id();
    g_find_fired = false;
    fx.sessions.search_find(search, &find, 0, on_find);
    CHECK_FALSE(g_find_fired);
    fx.callbacks.tick();
    CHECK(g_find_fired);
    CHECK(g_find_result == EOS_EResult::EOS_InvalidParameters);
    fx.sessions.search_release(search);

    EOS_Sessions_IsUserInSessionOptions membership = {};
    membership.ApiVersion = EOS_SESSIONS_ISUSERINSESSION_API_LATEST;
    membership.SessionName = "safe-session";
    membership.TargetUserId = fabricated_product_user_id();
    CHECK(fx.sessions.is_user_in_session(&membership) == EOS_EResult::EOS_InvalidParameters);
}

TEST_CASE("creating a session gives it an id and seats the host") {
    sessions_fixture fx;
    const std::string id = fx.host("my-game", "Region:Coop", 4);

    CHECK(g_update_fired);
    CHECK(g_update_result == EOS_EResult::EOS_Success);
    CHECK(id.size() == 32); // a session id nobody else will pick

    // The host is in its own session and registered, which is what lets it later admit others.
    EOS_Sessions_CopyActiveSessionHandleOptions copy = {};
    copy.ApiVersion = EOS_SESSIONS_COPYACTIVESESSIONHANDLE_API_LATEST;
    copy.SessionName = "my-game";
    EOS_HActiveSession active = 0;
    REQUIRE(fx.sessions.copy_active_session_handle(&copy, &active) == EOS_EResult::EOS_Success);
    CHECK(fx.sessions.active_registered_count(active) == 1);

    EOS_ActiveSession_Info* info = 0;
    REQUIRE(fx.sessions.active_copy_info(active, &info) == EOS_EResult::EOS_Success);
    REQUIRE((info != 0));
    CHECK(std::string(info->SessionName) == "my-game");
    CHECK(info->State == EOS_EOnlineSessionState::EOS_OSS_Pending);
    REQUIRE((info->SessionDetails != 0));
    CHECK(std::string(info->SessionDetails->Settings->BucketId) == "Region:Coop");
    // Open connections are the capacity minus the players actually registered.
    CHECK(info->SessionDetails->NumOpenPublicConnections == 3);
    release_active_session_info(info);
    fx.sessions.active_release(active);
}

TEST_CASE("a session cannot be created twice under the same name") {
    sessions_fixture fx;
    fx.host("my-game", "b", 4);
    REQUIRE(g_update_result == EOS_EResult::EOS_Success);

    fx.host("my-game", "b", 4);
    CHECK(g_update_result == EOS_EResult::EOS_Sessions_SessionAlreadyExists);
}

TEST_CASE("a session runs through its states and refuses the illegal ones") {
    sessions_fixture fx;
    fx.host("my-game", "b", 4);

    EOS_Sessions_StartSessionOptions start = {};
    start.ApiVersion = EOS_SESSIONS_STARTSESSION_API_LATEST;
    start.SessionName = "my-game";
    fx.sessions.start_session(&start, 0, on_simple);
    fx.callbacks.tick();
    CHECK(g_simple_result == EOS_EResult::EOS_Success);

    // Starting one that is already running is not a state it can reach.
    g_simple_fired = false;
    fx.sessions.start_session(&start, 0, on_simple);
    fx.callbacks.tick();
    CHECK(g_simple_result == EOS_EResult::EOS_InvalidParameters);

    EOS_Sessions_EndSessionOptions end = {};
    end.ApiVersion = EOS_SESSIONS_ENDSESSION_API_LATEST;
    end.SessionName = "my-game";
    fx.sessions.end_session(&end, 0, reinterpret_cast<EOS_Sessions_OnEndSessionCallback>(on_simple));
    fx.callbacks.tick();
    CHECK(g_simple_result == EOS_EResult::EOS_Success);

    // And it can be started again once it has ended.
    fx.sessions.start_session(&start, 0, on_simple);
    fx.callbacks.tick();
    CHECK(g_simple_result == EOS_EResult::EOS_Success);

    // A session that does not exist cannot be started.
    start.SessionName = "no-such-game";
    fx.sessions.start_session(&start, 0, on_simple);
    fx.callbacks.tick();
    CHECK(g_simple_result == EOS_EResult::EOS_NotFound);
}

TEST_CASE("modifying a session keeps what it was not asked to change") {
    sessions_fixture fx;
    const std::string id = fx.host("my-game", "Region:Coop", 4);

    EOS_Sessions_UpdateSessionModificationOptions modify = {};
    modify.ApiVersion = EOS_SESSIONS_UPDATESESSIONMODIFICATION_API_LATEST;
    modify.SessionName = "my-game";
    EOS_HSessionModification handle = 0;
    REQUIRE(fx.sessions.update_session_modification(&modify, &handle) == EOS_EResult::EOS_Success);

    // Change only the player cap.
    EOS_SessionModification_SetMaxPlayersOptions players = {};
    players.ApiVersion = EOS_SESSIONMODIFICATION_SETMAXPLAYERS_API_LATEST;
    players.MaxPlayers = 8;
    CHECK(fx.sessions.modification_set_max_players(handle, &players) == EOS_EResult::EOS_Success);

    EOS_Sessions_UpdateSessionOptions update = {};
    update.ApiVersion = EOS_SESSIONS_UPDATESESSION_API_LATEST;
    update.SessionModificationHandle = handle;
    fx.sessions.update_session(&update, 0, on_update);
    fx.callbacks.tick();
    CHECK(g_update_result == EOS_EResult::EOS_Success);
    // The id survives a modification; a game cannot rewrite it by staging one.
    CHECK(g_update_id == id);
    fx.sessions.modification_release(handle);

    EOS_Sessions_CopyActiveSessionHandleOptions copy = {};
    copy.ApiVersion = EOS_SESSIONS_COPYACTIVESESSIONHANDLE_API_LATEST;
    copy.SessionName = "my-game";
    EOS_HActiveSession active = 0;
    REQUIRE(fx.sessions.copy_active_session_handle(&copy, &active) == EOS_EResult::EOS_Success);
    EOS_ActiveSession_Info* info = 0;
    REQUIRE(fx.sessions.active_copy_info(active, &info) == EOS_EResult::EOS_Success);
    CHECK(info->SessionDetails->Settings->NumPublicConnections == 8);
    // The bucket was never touched, so it is still there.
    CHECK(std::string(info->SessionDetails->Settings->BucketId) == "Region:Coop");
    release_active_session_info(info);
    fx.sessions.active_release(active);
}

TEST_CASE("attributes round-trip through a session and can be read back by key") {
    sessions_fixture fx;
    EOS_Sessions_CreateSessionModificationOptions create = {};
    create.ApiVersion = EOS_SESSIONS_CREATESESSIONMODIFICATION_API_LATEST;
    create.SessionName = "my-game";
    create.BucketId = "b";
    create.MaxPlayers = 4;
    create.LocalUserId = fx.me();
    EOS_HSessionModification handle = 0;
    REQUIRE(fx.sessions.create_session_modification(&create, &handle) == EOS_EResult::EOS_Success);

    EOS_Sessions_AttributeData map_name = string_attribute("map", "crab-island");
    EOS_SessionModification_AddAttributeOptions add = {};
    add.ApiVersion = EOS_SESSIONMODIFICATION_ADDATTRIBUTE_API_LATEST;
    add.SessionAttribute = &map_name;
    add.AdvertisementType = EOS_ESessionAttributeAdvertisementType::EOS_SAAT_Advertise;
    CHECK(fx.sessions.modification_add_attribute(handle, &add) == EOS_EResult::EOS_Success);

    // A key with no value is not an attribute.
    EOS_Sessions_AttributeData broken = string_attribute("bad", 0);
    add.SessionAttribute = &broken;
    CHECK(fx.sessions.modification_add_attribute(handle, &add) == EOS_EResult::EOS_InvalidParameters);

    EOS_Sessions_UpdateSessionOptions update = {};
    update.ApiVersion = EOS_SESSIONS_UPDATESESSION_API_LATEST;
    update.SessionModificationHandle = handle;
    fx.sessions.update_session(&update, 0, on_update);
    fx.callbacks.tick();
    fx.sessions.modification_release(handle);

    // Find our own session so we can read its details back.
    EOS_Sessions_CreateSessionSearchOptions search_options = {};
    search_options.ApiVersion = EOS_SESSIONS_CREATESESSIONSEARCH_API_LATEST;
    search_options.MaxSearchResults = 10;
    EOS_HSessionSearch search = 0;
    REQUIRE(fx.sessions.create_session_search(&search_options, &search) == EOS_EResult::EOS_Success);

    EOS_Sessions_AttributeData wanted = string_attribute("map", "crab-island");
    EOS_SessionSearch_SetParameterOptions parameter = {};
    parameter.ApiVersion = EOS_SESSIONSEARCH_SETPARAMETER_API_LATEST;
    parameter.Parameter = &wanted;
    parameter.ComparisonOp = EOS_EComparisonOp::EOS_CO_EQUAL;
    CHECK(fx.sessions.search_set_parameter(search, &parameter) == EOS_EResult::EOS_Success);

    EOS_SessionSearch_FindOptions find = {};
    find.ApiVersion = EOS_SESSIONSEARCH_FIND_API_LATEST;
    find.LocalUserId = fx.me();
    fx.sessions.search_find(search, &find, 0, on_find);
    fx.callbacks.tick(); // no peers, so it settles at once
    CHECK(g_find_result == EOS_EResult::EOS_Success);
    REQUIRE(fx.sessions.search_result_count(search) == 1);

    EOS_SessionSearch_CopySearchResultByIndexOptions pick = {};
    pick.ApiVersion = EOS_SESSIONSEARCH_COPYSEARCHRESULTBYINDEX_API_LATEST;
    pick.SessionIndex = 0;
    EOS_HSessionDetails details = 0;
    REQUIRE(fx.sessions.search_copy_result(search, &pick, &details) == EOS_EResult::EOS_Success);

    CHECK(fx.sessions.details_attribute_count(details) == 1);
    EOS_SessionDetails_CopySessionAttributeByKeyOptions by_key = {};
    by_key.ApiVersion = EOS_SESSIONDETAILS_COPYSESSIONATTRIBUTEBYKEY_API_LATEST;
    by_key.AttrKey = "map";
    EOS_SessionDetails_Attribute* attribute = 0;
    REQUIRE(fx.sessions.details_copy_attribute_by_key(details, &by_key, &attribute) ==
            EOS_EResult::EOS_Success);
    REQUIRE((attribute != 0));
    CHECK(std::string(attribute->Data->Key) == "map");
    CHECK(std::string(attribute->Data->Value.AsUtf8) == "crab-island");
    CHECK(attribute->AdvertisementType ==
          EOS_ESessionAttributeAdvertisementType::EOS_SAAT_Advertise);
    release_session_details_attribute(attribute);

    by_key.AttrKey = "nope";
    CHECK(fx.sessions.details_copy_attribute_by_key(details, &by_key, &attribute) ==
          EOS_EResult::EOS_NotFound);

    fx.sessions.details_release(details);
    fx.sessions.search_release(search);
}

TEST_CASE("a search only returns the sessions that answer it") {
    sessions_fixture fx;
    // Two sessions, telling them apart by an attribute and by their bucket.
    EOS_Sessions_CreateSessionModificationOptions create = {};
    create.ApiVersion = EOS_SESSIONS_CREATESESSIONMODIFICATION_API_LATEST;
    create.BucketId = "Coop";
    create.MaxPlayers = 4;
    create.LocalUserId = fx.me();

    const char* names[] = {"easy", "hard"};
    const i64 levels[] = {1, 9};
    for (int i = 0; i < 2; i++) {
        create.SessionName = names[i];
        EOS_HSessionModification handle = 0;
        REQUIRE(fx.sessions.create_session_modification(&create, &handle) == EOS_EResult::EOS_Success);
        EOS_Sessions_AttributeData level = int_attribute("difficulty", levels[i]);
        EOS_SessionModification_AddAttributeOptions add = {};
        add.ApiVersion = EOS_SESSIONMODIFICATION_ADDATTRIBUTE_API_LATEST;
        add.SessionAttribute = &level;
        add.AdvertisementType = EOS_ESessionAttributeAdvertisementType::EOS_SAAT_Advertise;
        CHECK(fx.sessions.modification_add_attribute(handle, &add) == EOS_EResult::EOS_Success);
        EOS_Sessions_UpdateSessionOptions update = {};
        update.ApiVersion = EOS_SESSIONS_UPDATESESSION_API_LATEST;
        update.SessionModificationHandle = handle;
        fx.sessions.update_session(&update, 0, on_update);
        fx.callbacks.tick();
        fx.sessions.modification_release(handle);
    }

    EOS_Sessions_CreateSessionSearchOptions search_options = {};
    search_options.ApiVersion = EOS_SESSIONS_CREATESESSIONSEARCH_API_LATEST;
    search_options.MaxSearchResults = 10;
    EOS_HSessionSearch search = 0;
    REQUIRE(fx.sessions.create_session_search(&search_options, &search) == EOS_EResult::EOS_Success);

    // Only the hard one is above difficulty 5.
    EOS_Sessions_AttributeData wanted = int_attribute("difficulty", 5);
    EOS_SessionSearch_SetParameterOptions parameter = {};
    parameter.ApiVersion = EOS_SESSIONSEARCH_SETPARAMETER_API_LATEST;
    parameter.Parameter = &wanted;
    parameter.ComparisonOp = EOS_EComparisonOp::EOS_CO_GREATERTHAN;
    CHECK(fx.sessions.search_set_parameter(search, &parameter) == EOS_EResult::EOS_Success);

    EOS_SessionSearch_FindOptions find = {};
    find.ApiVersion = EOS_SESSIONSEARCH_FIND_API_LATEST;
    find.LocalUserId = fx.me();
    fx.sessions.search_find(search, &find, 0, on_find);
    fx.callbacks.tick();
    CHECK(fx.sessions.search_result_count(search) == 1);
    fx.sessions.search_release(search);
}

TEST_CASE("a session search with an operator nobody knows lets the session match") {
    sessions_fixture fx;
    host_with(fx, "unknown-operator", {int_attribute("difficulty", 1)});
    EOS_Sessions_AttributeData others[] = {
        int_attribute("difficulty", 5), string_attribute(EOS_SESSIONS_SEARCH_BUCKET_ID, "Versus"),
        int_attribute(EOS_SESSIONS_SEARCH_MINSLOTSAVAILABLE, 99)};
    for (EOS_Sessions_AttributeData& attribute : others) {
        CHECK(find_attribute_count(fx, attribute, EOS_EComparisonOp::EOS_CO_EQUAL) == 0);
        for (int op : {-1, 14}) {
            CHECK(find_attribute_count(fx, attribute, static_cast<EOS_EComparisonOp>(op)) == 1);
        }
    }
}

TEST_CASE("a session search by distance lists the nearest first and leaves none out") {
    sessions_fixture fx;
    const std::string far_above = host_with(fx, "a", {int_attribute("skill", 90)});
    const std::string below = host_with(fx, "b", {int_attribute("skill", 7)});
    const std::string above = host_with(fx, "c", {int_attribute("skill", 13)});
    const std::string equal = host_with(fx, "d", {int_attribute("skill", 10)});
    host_with(fx, "e", {string_attribute("skill", "10")});
    host_with(fx, "f", {});

    const std::vector<EOS_Sessions_AttributeData> wanted = {int_attribute("skill", 10)};
    CHECK(nearest_ids(fx, wanted, 10) ==
          std::vector<std::string>{equal, below, above, far_above});
    CHECK(nearest_ids(fx, wanted, 2) == std::vector<std::string>{equal, below});
    CHECK(find_attribute_count(fx, string_attribute("skill", "10"),
                               EOS_EComparisonOp::EOS_CO_DISTANCE) == 0);
}

TEST_CASE("a second distance of a session search breaks a tie of the first") {
    sessions_fixture fx;
    const std::string slow = host_with(
        fx, "a", {int_attribute("skill", 5), int_attribute("ping", 80)});
    const std::string fast = host_with(
        fx, "b", {int_attribute("skill", 5), int_attribute("ping", 20)});
    const std::string better = host_with(
        fx, "c", {int_attribute("skill", 6), int_attribute("ping", 300)});
    CHECK(nearest_ids(fx, {int_attribute("skill", 6), int_attribute("ping", 0)}, 10) ==
          std::vector<std::string>{better, fast, slow});
}

TEST_CASE("a session distance holds at the ends of the range and without a number") {
    sessions_fixture fx;
    const std::string lowest = host_with(
        fx, "a", {int_attribute("score", std::numeric_limits<i64>::min())});
    const std::string zero = host_with(fx, "b", {int_attribute("score", 0)});
    CHECK(nearest_ids(fx, {int_attribute("score", std::numeric_limits<i64>::max())}, 10) ==
          std::vector<std::string>{zero, lowest});

    const std::string nothing = host_with(
        fx, "c", {double_attribute("rank", std::numeric_limits<f64>::quiet_NaN())});
    const std::string high = host_with(fx, "d", {double_attribute("rank", 8.5)});
    const std::string low = host_with(fx, "e", {double_attribute("rank", 1.25)});
    CHECK(nearest_ids(fx, {double_attribute("rank", 1.0)}, 10) ==
          std::vector<std::string>{low, high, nothing});

    host_with(fx, "f", {double_attribute("reach", 2.0)});
    const std::string endless = host_with(
        fx, "g", {double_attribute("reach", std::numeric_limits<f64>::infinity())});
    CHECK(nearest_ids(fx, {double_attribute("reach", std::numeric_limits<f64>::infinity())}, 1) ==
          std::vector<std::string>{endless});

    host_with(fx, "h", {bool_attribute("open", true)});
    CHECK(find_attribute_count(fx, bool_attribute("open", true),
                               EOS_EComparisonOp::EOS_CO_DISTANCE) == 0);
}

TEST_CASE("a session search by distance on a special key") {
    sessions_fixture fx;
    host_with(fx, "a", {});
    CHECK(find_attribute_count(fx, int_attribute(EOS_SESSIONS_SEARCH_MINSLOTSAVAILABLE, 99),
                               EOS_EComparisonOp::EOS_CO_DISTANCE) == 1);
    CHECK(find_attribute_count(fx, string_attribute(EOS_SESSIONS_SEARCH_BUCKET_ID, "Coop"),
                               EOS_EComparisonOp::EOS_CO_DISTANCE) == 0);
}

TEST_CASE("a session search for any of a list") {
    sessions_fixture fx;
    host_with(fx, "a", {string_attribute("mode", "coop"), int_attribute("level", 5),
                        bool_attribute("open", true)});
    CHECK(find_attribute_count(fx, string_attribute("mode", "versus;coop;duel"),
                               EOS_EComparisonOp::EOS_CO_ANYOF) == 1);
    CHECK(find_attribute_count(fx, string_attribute("mode", "coop"),
                               EOS_EComparisonOp::EOS_CO_ANYOF) == 1);
    CHECK(find_attribute_count(fx, string_attribute("mode", "coop;"),
                               EOS_EComparisonOp::EOS_CO_ANYOF) == 1);
    CHECK(find_attribute_count(fx, string_attribute("mode", "versus;duel"),
                               EOS_EComparisonOp::EOS_CO_ANYOF) == 0);
    CHECK(find_attribute_count(fx, string_attribute("mode", "co;op"),
                               EOS_EComparisonOp::EOS_CO_ANYOF) == 0);
    CHECK(find_attribute_count(fx, string_attribute("mode", "coops; coop"),
                               EOS_EComparisonOp::EOS_CO_ANYOF) == 0);
    CHECK(find_attribute_count(fx, string_attribute("mode", "Coop"),
                               EOS_EComparisonOp::EOS_CO_ANYOF) == 0);
    CHECK(find_attribute_count(fx, string_attribute("mode", ""),
                               EOS_EComparisonOp::EOS_CO_ANYOF) == 0);
    CHECK(find_attribute_count(fx, string_attribute("absent", "coop"),
                               EOS_EComparisonOp::EOS_CO_ANYOF) == 0);
    CHECK(find_attribute_count(fx, string_attribute(EOS_SESSIONS_SEARCH_BUCKET_ID, "Versus;Coop"),
                               EOS_EComparisonOp::EOS_CO_ANYOF) == 1);
    CHECK(find_attribute_count(fx, string_attribute(EOS_SESSIONS_SEARCH_BUCKET_ID, "Versus"),
                               EOS_EComparisonOp::EOS_CO_ANYOF) == 0);
    CHECK(find_attribute_count(fx, int_attribute("level", 5), EOS_EComparisonOp::EOS_CO_ANYOF) == 0);
    CHECK(find_attribute_count(fx, bool_attribute("open", true), EOS_EComparisonOp::EOS_CO_ANYOF) == 0);
    CHECK(find_attribute_count(fx, int_attribute(EOS_SESSIONS_SEARCH_MINSLOTSAVAILABLE, 1),
                               EOS_EComparisonOp::EOS_CO_ANYOF) == 0);
}

TEST_CASE("a session search for none of a list") {
    sessions_fixture fx;
    host_with(fx, "a", {string_attribute("mode", "coop"), int_attribute("level", 5),
                        bool_attribute("open", true)});
    CHECK(find_attribute_count(fx, string_attribute("mode", "versus;coop;duel"),
                               EOS_EComparisonOp::EOS_CO_NOTANYOF) == 0);
    CHECK(find_attribute_count(fx, string_attribute("mode", "coop"),
                               EOS_EComparisonOp::EOS_CO_NOTANYOF) == 0);
    CHECK(find_attribute_count(fx, string_attribute("mode", "coop;"),
                               EOS_EComparisonOp::EOS_CO_NOTANYOF) == 0);
    CHECK(find_attribute_count(fx, string_attribute("mode", "versus;duel"),
                               EOS_EComparisonOp::EOS_CO_NOTANYOF) == 1);
    CHECK(find_attribute_count(fx, string_attribute("mode", "co;op"),
                               EOS_EComparisonOp::EOS_CO_NOTANYOF) == 1);
    CHECK(find_attribute_count(fx, string_attribute("mode", "coops; coop"),
                               EOS_EComparisonOp::EOS_CO_NOTANYOF) == 1);
    CHECK(find_attribute_count(fx, string_attribute("mode", "Coop"),
                               EOS_EComparisonOp::EOS_CO_NOTANYOF) == 1);
    CHECK(find_attribute_count(fx, string_attribute("mode", ""),
                               EOS_EComparisonOp::EOS_CO_NOTANYOF) == 1);
    CHECK(find_attribute_count(fx, string_attribute("absent", "coop"),
                               EOS_EComparisonOp::EOS_CO_NOTANYOF) == 0);
    CHECK(find_attribute_count(fx, string_attribute(EOS_SESSIONS_SEARCH_BUCKET_ID, "Versus;Coop"),
                               EOS_EComparisonOp::EOS_CO_NOTANYOF) == 0);
    CHECK(find_attribute_count(fx, string_attribute(EOS_SESSIONS_SEARCH_BUCKET_ID, "Versus"),
                               EOS_EComparisonOp::EOS_CO_NOTANYOF) == 1);
    CHECK(find_attribute_count(fx, int_attribute("level", 5), EOS_EComparisonOp::EOS_CO_NOTANYOF) == 0);
    CHECK(find_attribute_count(fx, bool_attribute("open", true), EOS_EComparisonOp::EOS_CO_NOTANYOF) == 0);
    CHECK(find_attribute_count(fx, int_attribute(EOS_SESSIONS_SEARCH_MINSLOTSAVAILABLE, 1),
                               EOS_EComparisonOp::EOS_CO_NOTANYOF) == 0);
}

TEST_CASE("a session search for one of a collection") {
    sessions_fixture fx;
    host_with(fx, "a", {string_attribute("mode", "coop;duel"), int_attribute("level", 5),
                        bool_attribute("open", true)});
    CHECK(find_attribute_count(fx, string_attribute("mode", "coop"),
                               EOS_EComparisonOp::EOS_CO_ONEOF) == 1);
    CHECK(find_attribute_count(fx, string_attribute("mode", "duel"),
                               EOS_EComparisonOp::EOS_CO_ONEOF) == 1);
    CHECK(find_attribute_count(fx, string_attribute("mode", "versus"),
                               EOS_EComparisonOp::EOS_CO_ONEOF) == 0);
    CHECK(find_attribute_count(fx, string_attribute("mode", "co"),
                               EOS_EComparisonOp::EOS_CO_ONEOF) == 0);
    CHECK(find_attribute_count(fx, string_attribute("mode", "coop;duel"),
                               EOS_EComparisonOp::EOS_CO_ONEOF) == 0);
    CHECK(find_attribute_count(fx, string_attribute("mode", "Coop"),
                               EOS_EComparisonOp::EOS_CO_ONEOF) == 0);
    CHECK(find_attribute_count(fx, string_attribute("absent", "coop"),
                               EOS_EComparisonOp::EOS_CO_ONEOF) == 0);
    CHECK(find_attribute_count(fx, string_attribute(EOS_SESSIONS_SEARCH_BUCKET_ID, "Coop"),
                               EOS_EComparisonOp::EOS_CO_ONEOF) == 1);
    CHECK(find_attribute_count(fx, int_attribute("level", 5), EOS_EComparisonOp::EOS_CO_ONEOF) == 0);
    CHECK(find_attribute_count(fx, bool_attribute("open", true), EOS_EComparisonOp::EOS_CO_ONEOF) == 0);
    CHECK(find_attribute_count(fx, int_attribute(EOS_SESSIONS_SEARCH_MINSLOTSAVAILABLE, 1),
                               EOS_EComparisonOp::EOS_CO_ONEOF) == 0);
}

TEST_CASE("a session search for none of a collection") {
    sessions_fixture fx;
    host_with(fx, "a", {string_attribute("mode", "coop;duel"), int_attribute("level", 5),
                        bool_attribute("open", true)});
    CHECK(find_attribute_count(fx, string_attribute("mode", "coop"),
                               EOS_EComparisonOp::EOS_CO_NOTONEOF) == 0);
    CHECK(find_attribute_count(fx, string_attribute("mode", "duel"),
                               EOS_EComparisonOp::EOS_CO_NOTONEOF) == 0);
    CHECK(find_attribute_count(fx, string_attribute("mode", "versus"),
                               EOS_EComparisonOp::EOS_CO_NOTONEOF) == 1);
    CHECK(find_attribute_count(fx, string_attribute("mode", "co"),
                               EOS_EComparisonOp::EOS_CO_NOTONEOF) == 1);
    CHECK(find_attribute_count(fx, string_attribute("mode", "coop;duel"),
                               EOS_EComparisonOp::EOS_CO_NOTONEOF) == 1);
    CHECK(find_attribute_count(fx, string_attribute("mode", "Coop"),
                               EOS_EComparisonOp::EOS_CO_NOTONEOF) == 1);
    CHECK(find_attribute_count(fx, string_attribute("absent", "coop"),
                               EOS_EComparisonOp::EOS_CO_NOTONEOF) == 0);
    CHECK(find_attribute_count(fx, string_attribute(EOS_SESSIONS_SEARCH_BUCKET_ID, "Coop"),
                               EOS_EComparisonOp::EOS_CO_NOTONEOF) == 0);
    CHECK(find_attribute_count(fx, int_attribute("level", 5), EOS_EComparisonOp::EOS_CO_NOTONEOF) == 0);
    CHECK(find_attribute_count(fx, bool_attribute("open", true), EOS_EComparisonOp::EOS_CO_NOTONEOF) == 0);
    CHECK(find_attribute_count(fx, int_attribute(EOS_SESSIONS_SEARCH_MINSLOTSAVAILABLE, 1),
                               EOS_EComparisonOp::EOS_CO_NOTONEOF) == 0);
}

TEST_CASE("a session search for a part of a text") {
    sessions_fixture fx;
    host_with(fx, "a", {string_attribute("mode", "coop-hard"), int_attribute("level", 5),
                        bool_attribute("open", true)});
    CHECK(find_attribute_count(fx, string_attribute("mode", "hard"),
                               EOS_EComparisonOp::EOS_CO_CONTAINS) == 1);
    CHECK(find_attribute_count(fx, string_attribute("mode", "coop-hard"),
                               EOS_EComparisonOp::EOS_CO_CONTAINS) == 1);
    CHECK(find_attribute_count(fx, string_attribute("mode", ""),
                               EOS_EComparisonOp::EOS_CO_CONTAINS) == 1);
    CHECK(find_attribute_count(fx, string_attribute("mode", "Hard"),
                               EOS_EComparisonOp::EOS_CO_CONTAINS) == 0);
    CHECK(find_attribute_count(fx, string_attribute("mode", "coop-harder"),
                               EOS_EComparisonOp::EOS_CO_CONTAINS) == 0);
    CHECK(find_attribute_count(fx, string_attribute("absent", "hard"),
                               EOS_EComparisonOp::EOS_CO_CONTAINS) == 0);
    CHECK(find_attribute_count(fx, string_attribute(EOS_SESSIONS_SEARCH_BUCKET_ID, "oo"),
                               EOS_EComparisonOp::EOS_CO_CONTAINS) == 1);
    CHECK(find_attribute_count(fx, string_attribute(EOS_SESSIONS_SEARCH_BUCKET_ID, "Coop!"),
                               EOS_EComparisonOp::EOS_CO_CONTAINS) == 0);
    CHECK(find_attribute_count(fx, int_attribute("level", 5), EOS_EComparisonOp::EOS_CO_CONTAINS) == 0);
    CHECK(find_attribute_count(fx, bool_attribute("open", true), EOS_EComparisonOp::EOS_CO_CONTAINS) == 0);
    CHECK(find_attribute_count(fx, int_attribute(EOS_SESSIONS_SEARCH_MINSLOTSAVAILABLE, 1),
                               EOS_EComparisonOp::EOS_CO_CONTAINS) == 0);
}

TEST_CASE("a session search for a pattern") {
    sessions_fixture fx;
    host_with(fx, "a", {string_attribute("mode", "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaa!"), int_attribute("level", 5),
                        bool_attribute("open", true)});
    CHECK(find_attribute_count(fx, string_attribute("mode", "(a+)+$"),
                               EOS_EComparisonOp::EOS_CO_REGEXMATCH) == 0);
    CHECK(find_attribute_count(fx, string_attribute("mode", "(((a?){99}){99}){99}"),
                               EOS_EComparisonOp::EOS_CO_REGEXMATCH) == 0);
    CHECK(find_attribute_count(fx, string_attribute("mode", "("),
                               EOS_EComparisonOp::EOS_CO_REGEXMATCH) == 0);
    CHECK(find_attribute_count(fx, string_attribute("mode", "a"),
                               EOS_EComparisonOp::EOS_CO_REGEXMATCH) == 1);
    CHECK(find_attribute_count(fx, string_attribute("mode", "^a{30}!$"),
                               EOS_EComparisonOp::EOS_CO_REGEXMATCH) == 1);
    CHECK(find_attribute_count(fx, string_attribute("absent", "a*"),
                               EOS_EComparisonOp::EOS_CO_REGEXMATCH) == 0);
    CHECK(find_attribute_count(fx, string_attribute(EOS_SESSIONS_SEARCH_BUCKET_ID, "^Co{2}p$"),
                               EOS_EComparisonOp::EOS_CO_REGEXMATCH) == 1);
    CHECK(find_attribute_count(fx, string_attribute(EOS_SESSIONS_SEARCH_BUCKET_ID, "^Co{3}p$"),
                               EOS_EComparisonOp::EOS_CO_REGEXMATCH) == 0);
    CHECK(find_attribute_count(fx, int_attribute("level", 5), EOS_EComparisonOp::EOS_CO_REGEXMATCH) == 0);
    CHECK(find_attribute_count(fx, bool_attribute("open", true), EOS_EComparisonOp::EOS_CO_REGEXMATCH) == 0);
    CHECK(find_attribute_count(fx, int_attribute(EOS_SESSIONS_SEARCH_MINSLOTSAVAILABLE, 1),
                               EOS_EComparisonOp::EOS_CO_REGEXMATCH) == 0);
}

namespace {

session_search pattern_query(const std::string& key, const std::string& pattern) {
    session_search query;
    query.search_id = "from-a-peer";
    query.max_results = 10;
    query.parameters.resize(1);
    query.parameters[0].attribute.key = key;
    query.parameters[0].attribute.value_type = attribute_string;
    query.parameters[0].attribute.as_string = pattern;
    query.parameters[0].comparison_op = static_cast<i32>(EOS_EComparisonOp::EOS_CO_REGEXMATCH);
    return query;
}

// The rows that the host sends to a peer that asks.
std::size_t answered_rows(sessions_fixture& fx, const session_search& query) {
    std::size_t rows = 0;
    bool answered = false;
    fx.network.set_test_outbound_transport([&](const net_envelope& envelope, const std::vector<u8>&) {
        byte_reader reader(envelope.payload.data(), envelope.payload.size());
        session_search_response answer;
        answered = envelope.type_tag == static_cast<u16>(message_type::session_search_response) &&
                   deserialize(reader, answer);
        rows = answer.sessions.size();
        return true;
    });
    byte_writer writer;
    serialize(writer, query);
    net_envelope envelope;
    envelope.type_tag = static_cast<u16>(message_type::session_search);
    envelope.source_id = std::string(32, 'a');
    envelope.game_id = fx.settings.product_id();
    envelope.payload = writer.data();
    fx.sessions.on_network_message(envelope);
    fx.network.set_test_outbound_transport(message_router::test_outbound_transport());
    REQUIRE(answered);
    return rows;
}

} // namespace

TEST_CASE("a session search takes every construct of a pattern on the host") {
    const std::vector<test::regex_case>& cases = test::regex_cases();
    const std::size_t per_session = 50;
    for (std::size_t from = 0; from < cases.size(); from += per_session) {
        sessions_fixture fx;
        std::vector<std::string> keys;
        for (std::size_t i = 0; i < per_session; ++i) {
            keys.push_back("text" + std::to_string(i));
        }
        std::vector<EOS_Sessions_AttributeData> texts;
        for (std::size_t i = from; i < cases.size() && i < from + per_session; ++i) {
            texts.push_back(string_attribute(keys[i - from].c_str(), cases[i].text));
        }
        host_with(fx, "a", texts);
        for (std::size_t i = 0; i < texts.size(); ++i) {
            const test::regex_case& one = cases[from + i];
            CAPTURE(one.pattern);
            CAPTURE(one.text);
            const std::size_t expected = one.matches ? 1 : 0;
            CHECK(find_attribute_count(fx, string_attribute(keys[i].c_str(), one.pattern),
                                       EOS_EComparisonOp::EOS_CO_REGEXMATCH) == expected);
            CHECK(answered_rows(fx, pattern_query(keys[i], one.pattern)) == expected);
        }
    }
}

TEST_CASE("a session search by a pattern that is not supported finds nothing") {
    sessions_fixture fx;
    host_with(fx, "a", {string_attribute("mode", "a")});
    CHECK(answered_rows(fx, pattern_query("mode", "a")) == 1);
    std::vector<std::string> patterns = test::refused_patterns();
    patterns.push_back(std::string(513, 'a'));
    patterns.push_back("a{1001}");
    patterns.push_back("(((a?){99}){99}){99}");
    for (const std::string& pattern : patterns) {
        CAPTURE(pattern);
        CHECK(find_attribute_count(fx, string_attribute("mode", pattern.c_str()),
                                   EOS_EComparisonOp::EOS_CO_REGEXMATCH) == 0);
        CHECK(answered_rows(fx, pattern_query("mode", pattern)) == 0);
    }
}

TEST_CASE("the session searches of other machines cannot hold a tick with patterns") {
    sessions_fixture fx;
    const std::string letters = std::string(8191, 'a') + "!";
    host_with(fx, "a", {string_attribute("mode", letters.c_str())});
    REQUIRE(answered_rows(fx, pattern_query("mode", "^a")) == 1);
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < 1000; ++i) {
        CHECK(answered_rows(fx, pattern_query("mode", "(a?){300}a{300}$")) == 0);
    }
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(2));
    CHECK(answered_rows(fx, pattern_query("mode", "^a")) == 0);
    // The game's own search has steps of its own, and the next tick brings new ones for the others.
    CHECK(find_attribute_count(fx, string_attribute("mode", "^a"),
                               EOS_EComparisonOp::EOS_CO_REGEXMATCH) == 1);
    CHECK(answered_rows(fx, pattern_query("mode", "^a")) == 1);
}

namespace {

std::vector<std::string> g_warnings;

void EOS_CALL keep_warning(const EOS_LogMessage* message) {
    g_warnings.push_back(message->Message);
}

} // namespace

namespace {

// Every comparison here matches and takes about 8,700 steps, so a tick has them for 114.
void check_steps_of_other_machines(sessions_fixture& fx, EOS_EComparisonOp op, const std::string& mine,
                                   const std::string& theirs) {
    CAPTURE(static_cast<i32>(op));
    host_with(fx, "a", {string_attribute("mode", mine.c_str())});
    session_search query = pattern_query("mode", theirs);
    query.parameters[0].comparison_op = static_cast<i32>(op);
    fx.callbacks.tick();
    for (int i = 0; i < 114; ++i) {
        CHECK(answered_rows(fx, query) == 1);
    }
    CHECK(answered_rows(fx, query) == 0);
    CHECK(answered_rows(fx, pattern_query("mode", "")) == 0);
    session_search same = pattern_query("mode", mine);
    same.parameters[0].comparison_op = static_cast<i32>(EOS_EComparisonOp::EOS_CO_EQUAL);
    CHECK(answered_rows(fx, same) == 1);
    // The game's own search has steps of its own, and the next tick brings new ones for the others.
    CHECK(find_attribute_count(fx, string_attribute("mode", theirs.c_str()), op) == 1);
    CHECK(answered_rows(fx, query) == 1);
}

} // namespace

TEST_CASE("the session searches of other machines share the steps of a tick for a part of a text") {
    sessions_fixture fx;
    check_steps_of_other_machines(fx, EOS_EComparisonOp::EOS_CO_CONTAINS, std::string(8191, 'a') + "!", "a!");
}

TEST_CASE("the session searches of other machines share the steps of a tick for a list") {
    const std::string list = std::string(8191, ';') + "x";
    const struct {
        EOS_EComparisonOp op;
        std::string mine;
        std::string theirs;
    } cases[] = {
        {EOS_EComparisonOp::EOS_CO_ANYOF, "x", list},
        {EOS_EComparisonOp::EOS_CO_NOTANYOF, "y", list},
        {EOS_EComparisonOp::EOS_CO_ONEOF, list, "x"},
        {EOS_EComparisonOp::EOS_CO_NOTONEOF, list, "y"},
    };
    for (const auto& one : cases) {
        sessions_fixture fx;
        check_steps_of_other_machines(fx, one.op, one.mine, one.theirs);
    }
}

TEST_CASE("a session search has the steps of a tick for the sessions of its own game") {
    const std::string list = std::string(8191, ';') + "x";
    const struct {
        EOS_EComparisonOp op;
        std::string mine;
        std::string theirs;
    } cases[] = {
        {EOS_EComparisonOp::EOS_CO_ANYOF, "x", list},
        {EOS_EComparisonOp::EOS_CO_NOTANYOF, "y", list},
        {EOS_EComparisonOp::EOS_CO_ONEOF, list, "x"},
        {EOS_EComparisonOp::EOS_CO_NOTONEOF, list, "y"},
        {EOS_EComparisonOp::EOS_CO_CONTAINS, std::string(8191, 'a') + "!", "a!"},
    };
    for (const auto& one : cases) {
        CAPTURE(static_cast<i32>(one.op));
        sessions_fixture fx;
        for (int i = 0; i < 115; ++i) {
            host_with(fx, std::to_string(i).c_str(), {string_attribute("mode", one.mine.c_str())});
        }
        EOS_Sessions_CreateSessionSearchOptions create = {};
        create.ApiVersion = EOS_SESSIONS_CREATESESSIONSEARCH_API_LATEST;
        create.MaxSearchResults = 200;
        EOS_HSessionSearch search = 0;
        REQUIRE(fx.sessions.create_session_search(&create, &search) == EOS_EResult::EOS_Success);
        const EOS_Sessions_AttributeData wanted = string_attribute("mode", one.theirs.c_str());
        EOS_SessionSearch_SetParameterOptions parameter = {};
        parameter.ApiVersion = EOS_SESSIONSEARCH_SETPARAMETER_API_LATEST;
        parameter.Parameter = &wanted;
        parameter.ComparisonOp = one.op;
        REQUIRE(fx.sessions.search_set_parameter(search, &parameter) == EOS_EResult::EOS_Success);
        EOS_SessionSearch_FindOptions find = {};
        find.ApiVersion = EOS_SESSIONSEARCH_FIND_API_LATEST;
        find.LocalUserId = fx.me();
        for (int i = 0; i < 2; ++i) {
            fx.sessions.search_find(search, &find, 0, on_find);
            fx.callbacks.tick();
            CHECK(fx.sessions.search_result_count(search) == 114);
        }
        fx.sessions.search_release(search);
    }
}

TEST_CASE("a session search warns the game once of a pattern that is not supported") {
    sessions_fixture fx;
    host_with(fx, "a", {string_attribute("mode", "a")});
    g_warnings.clear();
    logger::instance().set_callback(keep_warning);
    CHECK(answered_rows(fx, pattern_query("mode", "(a)\\1")) == 0);
    CHECK(answered_rows(fx, pattern_query("mode", "a{1001}")) == 0);
    CHECK(find_attribute_count(fx, string_attribute("mode", "a"), EOS_EComparisonOp::EOS_CO_REGEXMATCH) == 1);
    CHECK(find_attribute_count(fx, string_attribute("mode", "(a"), EOS_EComparisonOp::EOS_CO_CONTAINS) == 0);
    CHECK(find_attribute_count(fx, int_attribute("mode", 1), EOS_EComparisonOp::EOS_CO_REGEXMATCH) == 0);
    CHECK(g_warnings.empty());
    CHECK(find_attribute_count(fx, string_attribute("mode", "secret(a"),
                               EOS_EComparisonOp::EOS_CO_REGEXMATCH) == 0);
    REQUIRE(g_warnings.size() == 1);
    CHECK(g_warnings[0] == "search: a pattern matches nothing, because a group is not closed");
    EOS_Sessions_CreateSessionSearchOptions create = {};
    create.ApiVersion = EOS_SESSIONS_CREATESESSIONSEARCH_API_LATEST;
    create.MaxSearchResults = 10;
    EOS_HSessionSearch search = 0;
    REQUIRE(fx.sessions.create_session_search(&create, &search) == EOS_EResult::EOS_Success);
    const auto set = [&](const char* pattern) {
        const auto data = string_attribute("mode", pattern);
        EOS_SessionSearch_SetParameterOptions parameter = {};
        parameter.ApiVersion = EOS_SESSIONSEARCH_SETPARAMETER_API_LATEST;
        parameter.Parameter = &data;
        parameter.ComparisonOp = EOS_EComparisonOp::EOS_CO_REGEXMATCH;
        return fx.sessions.search_set_parameter(search, &parameter);
    };
    CHECK(set("a{1001}") == EOS_EResult::EOS_Success);
    CHECK(set("*") == EOS_EResult::EOS_Success);
    CHECK(set("a") == EOS_EResult::EOS_Success);
    fx.sessions.search_release(search);
    CHECK(g_warnings.size() == 3);
    logger::instance().set_callback(0);
}

TEST_CASE("a session search for a size") {
    sessions_fixture fx;
    host_with(fx, "a", {string_attribute("mode", "coop"), int_attribute("level", 5),
                        bool_attribute("open", true)});
    CHECK(find_attribute_count(fx, string_attribute("mode", "duel"),
                               EOS_EComparisonOp::EOS_CO_SIZE) == 1);
    CHECK(find_attribute_count(fx, string_attribute("mode", "coop"),
                               EOS_EComparisonOp::EOS_CO_SIZE) == 1);
    CHECK(find_attribute_count(fx, string_attribute("mode", "coops"),
                               EOS_EComparisonOp::EOS_CO_SIZE) == 0);
    CHECK(find_attribute_count(fx, string_attribute("mode", "4"),
                               EOS_EComparisonOp::EOS_CO_SIZE) == 0);
    CHECK(find_attribute_count(fx, string_attribute("mode", ""),
                               EOS_EComparisonOp::EOS_CO_SIZE) == 0);
    CHECK(find_attribute_count(fx, string_attribute("absent", "coop"),
                               EOS_EComparisonOp::EOS_CO_SIZE) == 0);
    CHECK(find_attribute_count(fx, string_attribute(EOS_SESSIONS_SEARCH_BUCKET_ID, "Duel"),
                               EOS_EComparisonOp::EOS_CO_SIZE) == 1);
    CHECK(find_attribute_count(fx, string_attribute(EOS_SESSIONS_SEARCH_BUCKET_ID, "Versus"),
                               EOS_EComparisonOp::EOS_CO_SIZE) == 0);
    CHECK(find_attribute_count(fx, int_attribute("level", 5), EOS_EComparisonOp::EOS_CO_SIZE) == 0);
    CHECK(find_attribute_count(fx, bool_attribute("open", true), EOS_EComparisonOp::EOS_CO_SIZE) == 0);
    CHECK(find_attribute_count(fx, int_attribute(EOS_SESSIONS_SEARCH_MINSLOTSAVAILABLE, 1),
                               EOS_EComparisonOp::EOS_CO_SIZE) == 0);
}

TEST_CASE("a search must ask something, and cannot ask two things at once") {
    sessions_fixture fx;
    EOS_Sessions_CreateSessionSearchOptions search_options = {};
    search_options.ApiVersion = EOS_SESSIONS_CREATESESSIONSEARCH_API_LATEST;
    search_options.MaxSearchResults = 10;
    EOS_HSessionSearch search = 0;
    REQUIRE(fx.sessions.create_session_search(&search_options, &search) == EOS_EResult::EOS_Success);

    EOS_SessionSearch_FindOptions find = {};
    find.ApiVersion = EOS_SESSIONSEARCH_FIND_API_LATEST;
    find.LocalUserId = fx.me();

    // Nothing set at all.
    fx.sessions.search_find(search, &find, 0, on_find);
    fx.callbacks.tick();
    CHECK(g_find_result == EOS_EResult::EOS_InvalidParameters);

    // A session id and a target user are two different questions.
    EOS_SessionSearch_SetSessionIdOptions by_id = {};
    by_id.ApiVersion = EOS_SESSIONSEARCH_SETSESSIONID_API_LATEST;
    by_id.SessionId = "abc";
    CHECK(fx.sessions.search_set_session_id(search, &by_id) == EOS_EResult::EOS_Success);
    EOS_SessionSearch_SetTargetUserIdOptions by_user = {};
    by_user.ApiVersion = EOS_SESSIONSEARCH_SETTARGETUSERID_API_LATEST;
    by_user.TargetUserId = fx.me();
    CHECK(fx.sessions.search_set_target_user(search, &by_user) == EOS_EResult::EOS_Success);

    fx.sessions.search_find(search, &find, 0, on_find);
    fx.callbacks.tick();
    CHECK(g_find_result == EOS_EResult::EOS_InvalidParameters);
    fx.sessions.search_release(search);
}

TEST_CASE("removing a parameter that was never set does not poison the search") {
    sessions_fixture fx;
    fx.host("my-game", "Coop", 4);

    EOS_Sessions_CreateSessionSearchOptions search_options = {};
    search_options.ApiVersion = EOS_SESSIONS_CREATESESSIONSEARCH_API_LATEST;
    search_options.MaxSearchResults = 10;
    EOS_HSessionSearch search = 0;
    REQUIRE(fx.sessions.create_session_search(&search_options, &search) == EOS_EResult::EOS_Success);

    EOS_SessionSearch_RemoveParameterOptions remove = {};
    remove.ApiVersion = EOS_SESSIONSEARCH_REMOVEPARAMETER_API_LATEST;
    remove.Key = "never-set";
    remove.ComparisonOp = EOS_EComparisonOp::EOS_CO_EQUAL;
    CHECK(fx.sessions.search_remove_parameter(search, &remove) == EOS_EResult::EOS_NotFound);

    // The search still works: asking for the bucket finds the session.
    EOS_Sessions_AttributeData bucket = string_attribute(EOS_SESSIONS_SEARCH_BUCKET_ID, "Coop");
    EOS_SessionSearch_SetParameterOptions parameter = {};
    parameter.ApiVersion = EOS_SESSIONSEARCH_SETPARAMETER_API_LATEST;
    parameter.Parameter = &bucket;
    parameter.ComparisonOp = EOS_EComparisonOp::EOS_CO_EQUAL;
    CHECK(fx.sessions.search_set_parameter(search, &parameter) == EOS_EResult::EOS_Success);

    EOS_SessionSearch_FindOptions find = {};
    find.ApiVersion = EOS_SESSIONSEARCH_FIND_API_LATEST;
    find.LocalUserId = fx.me();
    fx.sessions.search_find(search, &find, 0, on_find);
    fx.callbacks.tick();
    CHECK(fx.sessions.search_result_count(search) == 1);
    fx.sessions.search_release(search);
}

TEST_CASE("an invite-only session is not offered to a searcher") {
    sessions_fixture fx;
    EOS_Sessions_CreateSessionModificationOptions create = {};
    create.ApiVersion = EOS_SESSIONS_CREATESESSIONMODIFICATION_API_LATEST;
    create.SessionName = "private";
    create.BucketId = "Coop";
    create.MaxPlayers = 4;
    create.LocalUserId = fx.me();
    EOS_HSessionModification handle = 0;
    REQUIRE(fx.sessions.create_session_modification(&create, &handle) == EOS_EResult::EOS_Success);

    EOS_SessionModification_SetPermissionLevelOptions permission = {};
    permission.ApiVersion = EOS_SESSIONMODIFICATION_SETPERMISSIONLEVEL_API_LATEST;
    permission.PermissionLevel = EOS_EOnlineSessionPermissionLevel::EOS_OSPF_InviteOnly;
    CHECK(fx.sessions.modification_set_permission_level(handle, &permission) == EOS_EResult::EOS_Success);

    EOS_Sessions_UpdateSessionOptions update = {};
    update.ApiVersion = EOS_SESSIONS_UPDATESESSION_API_LATEST;
    update.SessionModificationHandle = handle;
    fx.sessions.update_session(&update, 0, on_update);
    fx.callbacks.tick();
    fx.sessions.modification_release(handle);

    EOS_Sessions_CreateSessionSearchOptions search_options = {};
    search_options.ApiVersion = EOS_SESSIONS_CREATESESSIONSEARCH_API_LATEST;
    search_options.MaxSearchResults = 10;
    EOS_HSessionSearch search = 0;
    REQUIRE(fx.sessions.create_session_search(&search_options, &search) == EOS_EResult::EOS_Success);
    EOS_Sessions_AttributeData bucket = string_attribute(EOS_SESSIONS_SEARCH_BUCKET_ID, "Coop");
    EOS_SessionSearch_SetParameterOptions parameter = {};
    parameter.ApiVersion = EOS_SESSIONSEARCH_SETPARAMETER_API_LATEST;
    parameter.Parameter = &bucket;
    parameter.ComparisonOp = EOS_EComparisonOp::EOS_CO_EQUAL;
    fx.sessions.search_set_parameter(search, &parameter);

    EOS_SessionSearch_FindOptions find = {};
    find.ApiVersion = EOS_SESSIONSEARCH_FIND_API_LATEST;
    find.LocalUserId = fx.me();
    fx.sessions.search_find(search, &find, 0, on_find);
    fx.callbacks.tick();
    CHECK(g_find_result == EOS_EResult::EOS_Success);
    CHECK(fx.sessions.search_result_count(search) == 0); // found, but not offered
    fx.sessions.search_release(search);
}

TEST_CASE("destroying a session takes it away") {
    sessions_fixture fx;
    fx.host("my-game", "b", 4);

    EOS_Sessions_DestroySessionOptions destroy = {};
    destroy.ApiVersion = EOS_SESSIONS_DESTROYSESSION_API_LATEST;
    destroy.SessionName = "my-game";
    fx.sessions.destroy_session(&destroy, 0,
                                reinterpret_cast<EOS_Sessions_OnDestroySessionCallback>(on_simple));
    fx.callbacks.tick();
    CHECK(g_simple_result == EOS_EResult::EOS_Success);

    EOS_Sessions_CopyActiveSessionHandleOptions copy = {};
    copy.ApiVersion = EOS_SESSIONS_COPYACTIVESESSIONHANDLE_API_LATEST;
    copy.SessionName = "my-game";
    EOS_HActiveSession active = 0;
    CHECK(fx.sessions.copy_active_session_handle(&copy, &active) == EOS_EResult::EOS_NotFound);
}

TEST_CASE("a released sub-handle stops working and can be released again safely") {
    sessions_fixture fx;
    EOS_Sessions_CreateSessionModificationOptions create = {};
    create.ApiVersion = EOS_SESSIONS_CREATESESSIONMODIFICATION_API_LATEST;
    create.SessionName = "my-game";
    create.BucketId = "b";
    create.MaxPlayers = 4;
    create.LocalUserId = fx.me();
    EOS_HSessionModification handle = 0;
    REQUIRE(fx.sessions.create_session_modification(&create, &handle) == EOS_EResult::EOS_Success);

    EOS_SessionModification_SetMaxPlayersOptions players = {};
    players.ApiVersion = EOS_SESSIONMODIFICATION_SETMAXPLAYERS_API_LATEST;
    players.MaxPlayers = 8;
    CHECK(fx.sessions.modification_set_max_players(handle, &players) == EOS_EResult::EOS_Success);

    fx.sessions.modification_release(handle);

    // Using it afterwards is refused rather than followed into freed memory.
    CHECK(fx.sessions.modification_set_max_players(handle, &players) ==
          EOS_EResult::EOS_InvalidParameters);
    // And releasing it again, or releasing something we never handed out, does nothing.
    fx.sessions.modification_release(handle);
    fx.sessions.modification_release(reinterpret_cast<void*>(0xdeadbeef));
    fx.sessions.modification_release(0);
}

TEST_CASE("an active session handle is a live view, not a snapshot") {
    sessions_fixture fx;
    fx.host("my-game", "b", 4);

    EOS_Sessions_CopyActiveSessionHandleOptions copy = {};
    copy.ApiVersion = EOS_SESSIONS_COPYACTIVESESSIONHANDLE_API_LATEST;
    copy.SessionName = "my-game";
    EOS_HActiveSession active = 0;
    REQUIRE(fx.sessions.copy_active_session_handle(&copy, &active) == EOS_EResult::EOS_Success);
    REQUIRE(fx.sessions.active_registered_count(active) == 1);

    // Someone joins, on the handle the game is already holding.
    EOS_ProductUserId newcomer = id_registry::instance().get_product_user_id(std::string(32, 'a'));
    EOS_Sessions_RegisterPlayersOptions add = {};
    add.ApiVersion = EOS_SESSIONS_REGISTERPLAYERS_API_LATEST;
    add.SessionName = "my-game";
    add.PlayersToRegister = &newcomer;
    add.PlayersToRegisterCount = 1;
    fx.sessions.register_players(&add, 0, reinterpret_cast<EOS_Sessions_OnRegisterPlayersCallback>(on_simple));
    fx.callbacks.tick();
    REQUIRE(g_simple_result == EOS_EResult::EOS_Success);

    CHECK(fx.sessions.active_registered_count(active) == 2);
    EOS_ActiveSession_Info* info = 0;
    REQUIRE(fx.sessions.active_copy_info(active, &info) == EOS_EResult::EOS_Success);
    CHECK(info->SessionDetails->NumOpenPublicConnections == 2); // a seat fewer, on the old handle
    release_active_session_info(info);

    // And they leave again, giving the seat back.
    EOS_Sessions_UnregisterPlayersOptions remove = {};
    remove.ApiVersion = EOS_SESSIONS_UNREGISTERPLAYERS_API_LATEST;
    remove.SessionName = "my-game";
    remove.PlayersToUnregister = &newcomer;
    remove.PlayersToUnregisterCount = 1;
    fx.sessions.unregister_players(&remove, 0,
                                   reinterpret_cast<EOS_Sessions_OnUnregisterPlayersCallback>(on_simple));
    fx.callbacks.tick();
    CHECK(fx.sessions.active_registered_count(active) == 1);

    // Once the session is gone the handle is no longer a usable one.
    EOS_Sessions_DestroySessionOptions destroy = {};
    destroy.ApiVersion = EOS_SESSIONS_DESTROYSESSION_API_LATEST;
    destroy.SessionName = "my-game";
    fx.sessions.destroy_session(&destroy, 0,
                                reinterpret_cast<EOS_Sessions_OnDestroySessionCallback>(on_simple));
    fx.callbacks.tick();
    CHECK(fx.sessions.active_registered_count(active) == 0);
    CHECK(fx.sessions.active_copy_info(active, &info) == EOS_EResult::EOS_InvalidParameters);
    fx.sessions.active_release(active);
}

namespace {

net_envelope forged_join_response(const std::string& from, const std::string& session_id,
                                  const std::string& player_id, EOS_EResult reason) {
    session_join_response answer;
    answer.session_id = session_id;
    answer.player_id = player_id;
    answer.reason = static_cast<i32>(reason);
    byte_writer writer;
    serialize(writer, answer);
    net_envelope envelope;
    envelope.type_tag = static_cast<u16>(message_type::session_join_response);
    envelope.source_id = from;
    envelope.game_id = "";
    envelope.payload = writer.data();
    return envelope;
}

} // namespace

TEST_CASE("a forged verdict from a non-host cannot erase a hosted session") {
    sessions_fixture fx;
    const std::string id = fx.host("my-game", "b", 4);
    const std::string foreign_peer(32, 'f');

    // The attacker claims our own join failed, hoping we drop the session we host.
    fx.sessions.on_network_message(
        forged_join_response(foreign_peer, id, fx.settings.product_user_id(),
                             EOS_EResult::EOS_Sessions_TooManyPlayers));

    EOS_Sessions_CopyActiveSessionHandleOptions copy = {};
    copy.ApiVersion = EOS_SESSIONS_COPYACTIVESESSIONHANDLE_API_LATEST;
    copy.SessionName = "my-game";
    EOS_HActiveSession active = 0;
    CHECK(fx.sessions.copy_active_session_handle(&copy, &active) == EOS_EResult::EOS_Success);
    CHECK(fx.sessions.active_registered_count(active) == 1);
    fx.sessions.active_release(active);
}

TEST_CASE("a forged verdict from a non-host cannot stuff the roster with ghosts") {
    sessions_fixture fx;
    const std::string id = fx.host("my-game", "b", 4);
    const std::string foreign_peer(32, 'f');
    const std::string ghost(32, 'a');

    // The attacker says a player it invented has joined, hoping to fill the session.
    fx.sessions.on_network_message(
        forged_join_response(foreign_peer, id, ghost, EOS_EResult::EOS_Success));

    EOS_Sessions_CopyActiveSessionHandleOptions copy = {};
    copy.ApiVersion = EOS_SESSIONS_COPYACTIVESESSIONHANDLE_API_LATEST;
    copy.SessionName = "my-game";
    EOS_HActiveSession active = 0;
    REQUIRE(fx.sessions.copy_active_session_handle(&copy, &active) == EOS_EResult::EOS_Success);
    CHECK(fx.sessions.active_registered_count(active) == 1); // still just the host; no ghost
    fx.sessions.active_release(active);
}

TEST_CASE("a session join request with trailing bytes cannot consume a seat") {
    sessions_fixture fx;
    const std::string session_id = fx.host("my-game", "b", 4);
    const std::string peer_id(32, 'a');

    // The host accepts join requests only from a peer Connect has authenticated.
    connect_infos peer;
    peer.product_user_id = peer_id;
    peer.display_name = "RemotePlayer";
    byte_writer connect_writer;
    serialize(connect_writer, peer);
    net_envelope connect_envelope;
    connect_envelope.type_tag = static_cast<u16>(message_type::connect_response);
    connect_envelope.source_id = peer_id;
    connect_envelope.payload = connect_writer.data();
    REQUIRE(fx.connect.on_network_message(connect_envelope));
    REQUIRE(fx.connect.is_known_peer(peer_id));

    session_join_request request;
    request.session_id = session_id;
    byte_writer writer;
    serialize(writer, request);
    net_envelope envelope;
    envelope.type_tag = static_cast<u16>(message_type::session_join_request);
    envelope.source_id = peer_id;
    envelope.game_id = fx.settings.product_id();
    envelope.payload = writer.data();
    envelope.payload.push_back(0xa5);
    CHECK(fx.sessions.on_network_message(envelope));

    EOS_Sessions_CopyActiveSessionHandleOptions copy = {};
    copy.ApiVersion = EOS_SESSIONS_COPYACTIVESESSIONHANDLE_API_LATEST;
    copy.SessionName = "my-game";
    EOS_HActiveSession active = 0;
    REQUIRE(fx.sessions.copy_active_session_handle(&copy, &active) == EOS_EResult::EOS_Success);
    CHECK(fx.sessions.active_registered_count(active) == 1);
    fx.sessions.active_release(active);
}

TEST_CASE("a participant cannot remove the session owner from the roster") {
    sessions_fixture fx;
    const std::string id = fx.host("my-game", "b", 4);
    EOS_ProductUserId participant =
        id_registry::instance().get_product_user_id(std::string(32, 'a'));

    EOS_Sessions_RegisterPlayersOptions add = {};
    add.ApiVersion = EOS_SESSIONS_REGISTERPLAYERS_API_LATEST;
    add.SessionName = "my-game";
    add.PlayersToRegister = &participant;
    add.PlayersToRegisterCount = 1;
    fx.sessions.register_players(
        &add, 0, reinterpret_cast<EOS_Sessions_OnRegisterPlayersCallback>(on_simple));
    fx.callbacks.tick();
    REQUIRE(g_simple_result == EOS_EResult::EOS_Success);

    session_members update;
    update.session_id = id;
    update.player_ids.push_back(fx.settings.product_user_id());
    byte_writer writer;
    serialize(writer, update);
    net_envelope envelope;
    envelope.type_tag = static_cast<u16>(message_type::session_unregister);
    envelope.source_id = participant->id_str;
    envelope.game_id = fx.settings.product_id();
    envelope.payload = writer.data();
    fx.sessions.on_network_message(envelope);

    EOS_Sessions_CopyActiveSessionHandleOptions copy = {};
    copy.ApiVersion = EOS_SESSIONS_COPYACTIVESESSIONHANDLE_API_LATEST;
    copy.SessionName = "my-game";
    EOS_HActiveSession active = 0;
    REQUIRE(fx.sessions.copy_active_session_handle(&copy, &active) == EOS_EResult::EOS_Success);
    CHECK(fx.sessions.active_registered_count(active) == 2);
    fx.sessions.active_release(active);
}

TEST_CASE("register players reports the successfully registered players") {
    sessions_fixture fx;
    fx.host("my-game", "b", 4);
    EOS_ProductUserId participant =
        id_registry::instance().get_product_user_id(std::string(32, 'a'));

    EOS_Sessions_RegisterPlayersOptions add = {};
    add.ApiVersion = EOS_SESSIONS_REGISTERPLAYERS_API_LATEST;
    add.SessionName = "my-game";
    add.PlayersToRegister = &participant;
    add.PlayersToRegisterCount = 1;
    fx.sessions.register_players(&add, 0, on_registered);
    fx.callbacks.tick();

    REQUIRE(g_simple_result == EOS_EResult::EOS_Success);
    CHECK(g_registered_count == 1);
    CHECK(g_registered_player == participant);
}

TEST_CASE("a search ignores an unrequested non-matching response") {
    sessions_fixture fx;
    EOS_Sessions_CreateSessionSearchOptions create = {};
    create.ApiVersion = EOS_SESSIONS_CREATESESSIONSEARCH_API_LATEST;
    create.MaxSearchResults = 10;
    EOS_HSessionSearch search = 0;
    REQUIRE(fx.sessions.create_session_search(&create, &search) == EOS_EResult::EOS_Success);

    EOS_Sessions_AttributeData bucket = string_attribute("bucket", "wanted");
    EOS_SessionSearch_SetParameterOptions parameter = {};
    parameter.ApiVersion = EOS_SESSIONSEARCH_SETPARAMETER_API_LATEST;
    parameter.Parameter = &bucket;
    parameter.ComparisonOp = EOS_EComparisonOp::EOS_CO_EQUAL;
    REQUIRE(fx.sessions.search_set_parameter(search, &parameter) == EOS_EResult::EOS_Success);

    EOS_SessionSearch_FindOptions find = {};
    find.ApiVersion = EOS_SESSIONSEARCH_FIND_API_LATEST;
    find.LocalUserId = fx.me();
    fx.sessions.search_find(search, &find, 0, on_find);

    session_infos non_matching;
    non_matching.session_id = std::string(32, '9');
    non_matching.owner_id = std::string(32, 'a');
    non_matching.bucket_id = "different";
    non_matching.max_players = 4;
    non_matching.state = static_cast<i32>(EOS_EOnlineSessionState::EOS_OSS_Pending);
    session_search_response response;
    response.search_id = "1";
    response.sessions.push_back(non_matching);
    byte_writer writer;
    serialize(writer, response);
    net_envelope envelope;
    envelope.type_tag = static_cast<u16>(message_type::session_search_response);
    envelope.source_id = std::string(32, 'a');
    envelope.game_id = fx.settings.product_id();
    envelope.payload = writer.data();
    fx.sessions.on_network_message(envelope);
    fx.callbacks.tick();

    CHECK(g_find_fired);
    CHECK(fx.sessions.search_result_count(search) == 0);
    fx.sessions.search_release(search);
}

TEST_CASE("a queued update callback is not leaked when the callbacks are cleared") {
    sessions_fixture fx;
    EOS_Sessions_CreateSessionModificationOptions create = {};
    create.ApiVersion = EOS_SESSIONS_CREATESESSIONMODIFICATION_API_LATEST;
    create.SessionName = "my-game";
    create.BucketId = "b";
    create.MaxPlayers = 4;
    create.LocalUserId = fx.me();
    EOS_HSessionModification handle = 0;
    REQUIRE(fx.sessions.create_session_modification(&create, &handle) == EOS_EResult::EOS_Success);

    EOS_Sessions_UpdateSessionOptions update = {};
    update.ApiVersion = EOS_SESSIONS_UPDATESESSION_API_LATEST;
    update.SessionModificationHandle = handle;
    fx.sessions.update_session(&update, 0, on_update); // queued, deliberately never ticked
    fx.sessions.modification_release(handle);

    // Drop the queue the way platform release does. Under ASan this proves the strings were freed.
    fx.callbacks.clear();
    CHECK(true);
}

// Full structs with an old version; reading a newer field would change the answer.

// SessionId arrived at version 3, bSanctionsEnabled after it.
TEST_CASE("an older CreateSessionModification struct has no session id or sanctions flag") {
    sessions_fixture fx;
    EOS_Sessions_CreateSessionModificationOptions create = {};
    create.SessionName = "old-game";
    create.BucketId = "Coop";
    create.MaxPlayers = 4;
    create.LocalUserId = fx.me();
    // Longer than the SDK allows, so version 3 must refuse it and older ones must not see it.
    create.SessionId = "this-pinned-session-id-is-far-longer-than-the-sixty-four-characters-the-sdk-allows";
    create.bSanctionsEnabled = EOS_TRUE;

    SUBCASE("version 1 ignores both") {
        create.ApiVersion = 1;
        EOS_HSessionModification handle = 0;
        // If we had read SessionId, its length would have been rejected outright.
        REQUIRE(fx.sessions.create_session_modification(&create, &handle) ==
                EOS_EResult::EOS_Success);
        fx.sessions.modification_release(handle);
    }
    SUBCASE("version 2 ignores both") {
        create.ApiVersion = 2;
        EOS_HSessionModification handle = 0;
        REQUIRE(fx.sessions.create_session_modification(&create, &handle) ==
                EOS_EResult::EOS_Success);
        fx.sessions.modification_release(handle);
    }
    SUBCASE("version 3 does have the session id, and its length is checked") {
        create.ApiVersion = 3;
        EOS_HSessionModification handle = 0;
        CHECK(fx.sessions.create_session_modification(&create, &handle) ==
              EOS_EResult::EOS_InvalidParameters);
        CHECK(handle == 0);
    }
}

TEST_CASE("an older SessionSearch_Find struct has no local user, so we must not require one") {
    sessions_fixture fx;
    fx.host("hosted", "Coop", 4);

    EOS_Sessions_CreateSessionSearchOptions create = {};
    create.ApiVersion = EOS_SESSIONS_CREATESESSIONSEARCH_API_LATEST;
    create.MaxSearchResults = 10;
    EOS_HSessionSearch search = 0;
    REQUIRE(fx.sessions.create_session_search(&create, &search) == EOS_EResult::EOS_Success);

    EOS_SessionSearch_SetParameterOptions parameter = {};
    parameter.ApiVersion = EOS_SESSIONSEARCH_SETPARAMETER_API_LATEST;
    EOS_Sessions_AttributeData bucket = {};
    bucket.ApiVersion = EOS_SESSIONS_ATTRIBUTEDATA_API_LATEST;
    bucket.Key = EOS_SESSIONS_SEARCH_BUCKET_ID;
    bucket.ValueType = EOS_ESessionAttributeType::EOS_AT_STRING;
    bucket.Value.AsUtf8 = "Coop";
    parameter.Parameter = &bucket;
    parameter.ComparisonOp = EOS_EComparisonOp::EOS_CO_EQUAL;
    REQUIRE(fx.sessions.search_set_parameter(search, &parameter) == EOS_EResult::EOS_Success);

    EOS_SessionSearch_FindOptions find = {};
    find.ApiVersion = 1;
    find.LocalUserId = 0; // there is no such field at version 1; whatever is here is not ours
    g_find_fired = false;
    fx.sessions.search_find(search, &find, 0, on_find);
    fx.callbacks.tick();

    REQUIRE(g_find_fired);
    CHECK(g_find_result == EOS_EResult::EOS_Success);
    fx.sessions.search_release(search);
}

TEST_CASE("the callback cap drops a Session join before pending state or optimistic insertion") {
    sessions_fixture fx;
    const std::string hosted_id = fx.host("source", "cap", 4);

    // Another name for the same session takes the way of a remote result.
    EOS_Sessions_CreateSessionSearchOptions create = {};
    create.ApiVersion = EOS_SESSIONS_CREATESESSIONSEARCH_API_LATEST;
    create.MaxSearchResults = 10;
    EOS_HSessionSearch search = 0;
    REQUIRE(fx.sessions.create_session_search(&create, &search) == EOS_EResult::EOS_Success);
    EOS_SessionSearch_SetSessionIdOptions by_id = {};
    by_id.ApiVersion = EOS_SESSIONSEARCH_SETSESSIONID_API_LATEST;
    by_id.SessionId = hosted_id.c_str();
    REQUIRE(fx.sessions.search_set_session_id(search, &by_id) == EOS_EResult::EOS_Success);
    EOS_SessionSearch_FindOptions find = {};
    find.ApiVersion = EOS_SESSIONSEARCH_FIND_API_LATEST;
    find.LocalUserId = fx.me();
    fx.sessions.search_find(search, &find, 0, on_find);
    fx.callbacks.tick();
    REQUIRE(fx.sessions.search_result_count(search) == 1);
    EOS_SessionSearch_CopySearchResultByIndexOptions pick = {};
    pick.ApiVersion = EOS_SESSIONSEARCH_COPYSEARCHRESULTBYINDEX_API_LATEST;
    pick.SessionIndex = 0;
    EOS_HSessionDetails details = 0;
    REQUIRE(fx.sessions.search_copy_result(search, &pick, &details) == EOS_EResult::EOS_Success);
    fx.sessions.search_release(search);

    const std::size_t limit = callback_manager::default_callback_retention_limit();
    EOS_Sessions_StartSessionOptions missing = {};
    missing.ApiVersion = EOS_SESSIONS_STARTSESSION_API_LATEST;
    missing.SessionName = "missing";
    for (std::size_t i = 0; i < limit; ++i) {
        fx.sessions.start_session(&missing, 0, on_simple);
    }
    REQUIRE(fx.callbacks.retained_callback_count() == limit);

    EOS_Sessions_JoinSessionOptions join = {};
    join.ApiVersion = EOS_SESSIONS_JOINSESSION_API_LATEST;
    join.SessionName = "joined-copy";
    join.SessionHandle = details;
    join.LocalUserId = fx.me();
    fx.sessions.join_session(
        &join, 0, reinterpret_cast<EOS_Sessions_OnJoinSessionCallback>(on_simple));
    CHECK(fx.callbacks.retained_callback_count() == limit);
    CHECK(fx.sessions.pending_operation_count() == 0);

    EOS_Sessions_CopyActiveSessionHandleOptions copy = {};
    copy.ApiVersion = EOS_SESSIONS_COPYACTIVESESSIONHANDLE_API_LATEST;
    copy.SessionName = join.SessionName;
    EOS_HActiveSession active = 0;
    CHECK(fx.sessions.copy_active_session_handle(&copy, &active) == EOS_EResult::EOS_NotFound);
    CHECK(active == 0);

    fx.callbacks.tick();
    REQUIRE(fx.callbacks.retained_callback_count() == 0);
    fx.sessions.join_session(
        &join, 0, reinterpret_cast<EOS_Sessions_OnJoinSessionCallback>(on_simple));
    CHECK(fx.callbacks.retained_callback_count() == 1);
    CHECK(fx.sessions.pending_operation_count() == 1);
    REQUIRE(fx.sessions.copy_active_session_handle(&copy, &active) == EOS_EResult::EOS_Success);
    fx.sessions.active_release(active);
    fx.sessions.details_release(details);
}

TEST_CASE("the callback cap preserves completed Session search results and sends nothing") {
    sessions_fixture fx;
    const std::string known_id = fx.host("cap-known", "cap", 4);
    EOS_Sessions_CreateSessionSearchOptions create = {};
    create.ApiVersion = EOS_SESSIONS_CREATESESSIONSEARCH_API_LATEST;
    create.MaxSearchResults = 10;
    EOS_HSessionSearch search = 0;
    REQUIRE(fx.sessions.create_session_search(&create, &search) == EOS_EResult::EOS_Success);
    EOS_SessionSearch_SetSessionIdOptions by_id = {};
    by_id.ApiVersion = EOS_SESSIONSEARCH_SETSESSIONID_API_LATEST;
    by_id.SessionId = known_id.c_str();
    REQUIRE(fx.sessions.search_set_session_id(search, &by_id) == EOS_EResult::EOS_Success);

    EOS_SessionSearch_FindOptions find = {};
    find.ApiVersion = EOS_SESSIONSEARCH_FIND_API_LATEST;
    find.LocalUserId = fx.me();
    fx.sessions.search_find(search, &find, 0, on_find);
    fx.callbacks.tick();
    REQUIRE(g_find_fired);
    REQUIRE(g_find_result == EOS_EResult::EOS_Success);
    REQUIRE(fx.sessions.search_result_count(search) == 1);

    // Change the query, but keep the last completed answer visible until this new Find is admitted.
    by_id.SessionId = "cap-search-missing";
    REQUIRE(fx.sessions.search_set_session_id(search, &by_id) == EOS_EResult::EOS_Success);
    g_find_fired = false;
    g_find_result = EOS_EResult::EOS_UnexpectedError;

    const std::size_t limit = callback_manager::default_callback_retention_limit();
    EOS_Sessions_StartSessionOptions missing = {};
    missing.ApiVersion = EOS_SESSIONS_STARTSESSION_API_LATEST;
    missing.SessionName = "missing";
    for (std::size_t i = 0; i < limit; ++i) {
        fx.sessions.start_session(&missing, 0, on_simple);
    }

    const std::size_t outbound_before = fx.sessions.outbound_message_count();
    fx.sessions.search_find(search, &find, 0, on_find);
    CHECK(fx.callbacks.retained_callback_count() == limit);
    CHECK(fx.sessions.pending_operation_count() == 0);
    CHECK(fx.sessions.search_result_count(search) == 1);
    CHECK_FALSE(g_find_fired);
    CHECK(g_find_result == EOS_EResult::EOS_UnexpectedError);
    CHECK(fx.sessions.outbound_message_count() == outbound_before);

    EOS_SessionSearch_CopySearchResultByIndexOptions copy = {};
    copy.ApiVersion = EOS_SESSIONSEARCH_COPYSEARCHRESULTBYINDEX_API_LATEST;
    copy.SessionIndex = 0;
    EOS_HSessionDetails old_result = 0;
    REQUIRE(fx.sessions.search_copy_result(search, &copy, &old_result) == EOS_EResult::EOS_Success);
    EOS_SessionDetails_Info* old_info = 0;
    REQUIRE(fx.sessions.details_copy_info(old_result, &old_info) == EOS_EResult::EOS_Success);
    REQUIRE(old_info != 0);
    CHECK(std::string(old_info->SessionId) == known_id);
    release_session_details_info(old_info);
    fx.sessions.details_release(old_result);

    fx.callbacks.tick();
    REQUIRE(fx.callbacks.retained_callback_count() == 0);
    g_find_fired = false;
    g_find_result = EOS_EResult::EOS_UnexpectedError;
    fx.sessions.search_find(search, &find, 0, on_find);
    CHECK(fx.sessions.pending_operation_count() == 1);
    fx.callbacks.tick();
    CHECK(g_find_fired);
    CHECK(g_find_result == EOS_EResult::EOS_Success);
    CHECK(fx.sessions.pending_operation_count() == 0);
    CHECK(fx.sessions.search_result_count(search) == 0);
    fx.sessions.search_release(search);
}

TEST_CASE("the full callback cap rejects stateful Session mutations before state or traffic") {
    sessions_fixture fx;
    fx.host("my-game", "cap", 4);

    EOS_ProductUserId observer =
        id_registry::instance().get_product_user_id(std::string(32, 'a'));
    register_now(fx, "my-game", &observer, 1);
    EOS_HActiveSession active = copy_active(fx, "my-game");
    REQUIRE(active_state(fx, active) == EOS_EOnlineSessionState::EOS_OSS_Pending);
    REQUIRE(fx.sessions.active_registered_count(active) == 2);
    const std::size_t outbound_before = fx.sessions.outbound_message_count();

    const std::size_t limit = callback_manager::default_callback_retention_limit();
    REQUIRE(limit == 4096);
    EOS_Sessions_StartSessionOptions missing = {};
    missing.ApiVersion = EOS_SESSIONS_STARTSESSION_API_LATEST;
    missing.SessionName = "missing";
    for (std::size_t i = 0; i < limit; ++i) {
        fx.sessions.start_session(&missing, 0, on_simple);
    }
    REQUIRE(fx.callbacks.retained_callback_count() == limit);

    u32 start_callbacks = 0;
    EOS_Sessions_StartSessionOptions start = {};
    start.ApiVersion = EOS_SESSIONS_STARTSESSION_API_LATEST;
    start.SessionName = "my-game";
    fx.sessions.start_session(&start, &start_callbacks, on_counted_simple);
    CHECK(start_callbacks == 0);
    CHECK(fx.callbacks.retained_callback_count() == limit);
    CHECK(active_state(fx, active) == EOS_EOnlineSessionState::EOS_OSS_Pending);
    CHECK(fx.sessions.active_registered_count(active) == 2);
    CHECK(fx.sessions.outbound_message_count() == outbound_before);

    // The array has to be freed and the roster stay as it was.
    EOS_ProductUserId newcomer =
        id_registry::instance().get_product_user_id(std::string(32, 'b'));
    EOS_Sessions_RegisterPlayersOptions add = {};
    add.ApiVersion = EOS_SESSIONS_REGISTERPLAYERS_API_LATEST;
    add.SessionName = "my-game";
    add.PlayersToRegister = &newcomer;
    add.PlayersToRegisterCount = 1;
    u32 register_callbacks = 0;
    fx.sessions.register_players(&add, &register_callbacks, on_counted_registered);
    CHECK(register_callbacks == 0);
    CHECK(fx.callbacks.retained_callback_count() == limit);
    CHECK(active_state(fx, active) == EOS_EOnlineSessionState::EOS_OSS_Pending);
    CHECK(fx.sessions.active_registered_count(active) == 2);
    CHECK(fx.sessions.outbound_message_count() == outbound_before);

    fx.callbacks.tick();
    REQUIRE(fx.callbacks.retained_callback_count() == 0);

    fx.sessions.start_session(&start, &start_callbacks, on_counted_simple);
    CHECK(start_callbacks == 0);
    CHECK(fx.callbacks.retained_callback_count() == 1);
    CHECK(active_state(fx, active) == EOS_EOnlineSessionState::EOS_OSS_InProgress);
    CHECK(fx.sessions.active_registered_count(active) == 2);
    CHECK(fx.sessions.outbound_message_count() == outbound_before + 1);

    fx.sessions.register_players(&add, &register_callbacks, on_counted_registered);
    CHECK(register_callbacks == 0);
    CHECK(fx.callbacks.retained_callback_count() == 2);
    CHECK(active_state(fx, active) == EOS_EOnlineSessionState::EOS_OSS_InProgress);
    CHECK(fx.sessions.active_registered_count(active) == 3);
    CHECK(fx.sessions.outbound_message_count() == outbound_before + 3);

    fx.callbacks.tick();
    CHECK(start_callbacks == 1);
    CHECK(register_callbacks == 1);
    CHECK(fx.callbacks.retained_callback_count() == 0);
    fx.sessions.active_release(active);
}

TEST_CASE("releasing an in-flight Session search cancels and frees it on the next Tick") {
    sessions_fixture fx;
    const std::size_t cycles = 64;

    for (std::size_t i = 0; i < cycles; ++i) {
        CAPTURE(i);
        EOS_Sessions_CreateSessionSearchOptions create = {};
        create.ApiVersion = EOS_SESSIONS_CREATESESSIONSEARCH_API_LATEST;
        create.MaxSearchResults = 10;
        EOS_HSessionSearch search = 0;
        REQUIRE(fx.sessions.create_session_search(&create, &search) == EOS_EResult::EOS_Success);

        EOS_SessionSearch_SetSessionIdOptions by_id = {};
        by_id.ApiVersion = EOS_SESSIONSEARCH_SETSESSIONID_API_LATEST;
        by_id.SessionId = "cancel-before-tick";
        REQUIRE(fx.sessions.search_set_session_id(search, &by_id) == EOS_EResult::EOS_Success);

        EOS_SessionSearch_FindOptions find = {};
        find.ApiVersion = EOS_SESSIONSEARCH_FIND_API_LATEST;
        find.LocalUserId = fx.me();
        g_find_fired = false;
        fx.sessions.search_find(search, &find, 0, on_find);
        REQUIRE(fx.callbacks.retained_callback_count() == 1);
        REQUIRE(fx.sessions.pending_operation_count() == 1);

        fx.sessions.search_release(search);
        CHECK(fx.callbacks.retained_callback_count() == 1);
        CHECK(fx.sessions.pending_operation_count() == 1);

        fx.callbacks.tick();
        CHECK_FALSE(g_find_fired);
        CHECK(fx.callbacks.retained_callback_count() == 0);
        CHECK(fx.sessions.pending_operation_count() == 0);
    }
}

TEST_CASE("a companion join takes no session its peer has no right to offer") {
    sessions_fixture fx;
    const std::string peer = "0002aaaabbbbccccddddeeeeffff0099";
    session_infos good;
    good.session_id = "offered";
    good.owner_id = peer;
    good.max_players = 4;
    good.open_slots = 4;
    good.state = static_cast<i32>(EOS_EOnlineSessionState::EOS_OSS_Pending);
    const auto outcome = [&](const session_infos& row) {
        const u64 id = fx.sessions.begin_join_accept(
            id_registry::instance().get_product_user_id(peer), fx.me());
        session_search_response answer;
        answer.search_id = std::to_string(id);
        answer.sessions.push_back(row);
        byte_writer writer;
        serialize(writer, answer);
        net_envelope envelope;
        envelope.type_tag = static_cast<u16>(message_type::session_search_response);
        envelope.source_id = peer;
        envelope.payload = writer.data();
        fx.sessions.on_network_message(envelope);
        return fx.sessions.requests().find(id)->outcome;
    };
    CHECK(outcome(good) == join_outcome::waiting);
    CHECK(fx.events.live_count() == 1);
    session_infos other = good;
    other.owner_id = "0002aaaabbbbccccddddeeeeffff0098";
    CHECK(outcome(other) == join_outcome::no_room);
    other = good;
    other.permission_level =
        static_cast<i32>(EOS_EOnlineSessionPermissionLevel::EOS_OSPF_InviteOnly);
    CHECK(outcome(other) == join_outcome::no_room);
    other = good;
    other.session_id = std::string(65, 'x');
    CHECK(outcome(other) == join_outcome::no_room);
    CHECK(fx.events.live_count() == 1);
}

TEST_CASE("a session string value holds as many bytes as a lobby one") {
    sessions_fixture fx;
    fx.host("game", "Coop", 4);
    EOS_Sessions_UpdateSessionModificationOptions open = {};
    open.ApiVersion = EOS_SESSIONS_UPDATESESSIONMODIFICATION_API_LATEST;
    open.SessionName = "game";
    EOS_HSessionModification modification = 0;
    REQUIRE(fx.sessions.update_session_modification(&open, &modification) ==
            EOS_EResult::EOS_Success);
    EOS_Sessions_CreateSessionSearchOptions create = {};
    create.ApiVersion = EOS_SESSIONS_CREATESESSIONSEARCH_API_LATEST;
    create.MaxSearchResults = 10;
    EOS_HSessionSearch search = 0;
    REQUIRE(fx.sessions.create_session_search(&create, &search) == EOS_EResult::EOS_Success);

    const auto add = [&](const std::string& value) {
        EOS_Sessions_AttributeData data = string_attribute("rules", value.c_str());
        EOS_SessionModification_AddAttributeOptions options = {};
        options.ApiVersion = EOS_SESSIONMODIFICATION_ADDATTRIBUTE_API_LATEST;
        options.SessionAttribute = &data;
        return fx.sessions.modification_add_attribute(modification, &options);
    };
    const auto ask = [&](const std::string& value) {
        EOS_Sessions_AttributeData data = string_attribute("rules", value.c_str());
        EOS_SessionSearch_SetParameterOptions options = {};
        options.ApiVersion = EOS_SESSIONSEARCH_SETPARAMETER_API_LATEST;
        options.Parameter = &data;
        options.ComparisonOp = EOS_EComparisonOp::EOS_CO_EQUAL;
        return fx.sessions.search_set_parameter(search, &options);
    };
    const std::string longest(8192, 'v');
    CHECK(add(longest) == EOS_EResult::EOS_Success);
    CHECK(add(longest + "v") == EOS_EResult::EOS_InvalidParameters);
    CHECK(ask(longest) == EOS_EResult::EOS_Success);
    CHECK(ask(longest + "v") == EOS_EResult::EOS_InvalidParameters);

    EOS_Sessions_UpdateSessionOptions update = {};
    update.ApiVersion = EOS_SESSIONS_UPDATESESSION_API_LATEST;
    update.SessionModificationHandle = modification;
    fx.sessions.update_session(&update, 0, on_update);
    fx.callbacks.tick();
    EOS_SessionSearch_FindOptions find = {};
    find.ApiVersion = EOS_SESSIONSEARCH_FIND_API_LATEST;
    find.LocalUserId = fx.me();
    fx.sessions.search_find(search, &find, 0, on_find);
    fx.callbacks.tick();
    CHECK(fx.sessions.search_result_count(search) == 1);
    fx.sessions.search_release(search);
    fx.sessions.modification_release(modification);
}

TEST_CASE("a session with a longer string value is not taken from a peer") {
    sessions_fixture fx;
    const std::string peer = "0002aaaabbbbccccddddeeeeffff0097";
    EOS_UI_EventId event = 0;
    EOS_Sessions_AddNotifyJoinSessionAcceptedOptions listen = {};
    listen.ApiVersion = EOS_SESSIONS_ADDNOTIFYJOINSESSIONACCEPTED_API_LATEST;
    fx.sessions.add_notify_join_session_accepted(
        &listen, &event, [](const EOS_Sessions_JoinSessionAcceptedCallbackInfo* info) {
            *static_cast<EOS_UI_EventId*>(info->ClientData) = info->UiEventId;
        });
    session_infos row;
    row.session_id = "offered";
    row.owner_id = peer;
    row.max_players = 4;
    row.open_slots = 4;
    row.state = static_cast<i32>(EOS_EOnlineSessionState::EOS_OSS_Pending);
    row.attributes.resize(1);
    row.attributes[0].key = "rules";
    row.attributes[0].value_type = static_cast<i32>(EOS_EAttributeType::EOS_AT_STRING);
    const auto from_peer = [&](message_type type, const byte_writer& payload) {
        net_envelope envelope;
        envelope.type_tag = static_cast<u16>(type);
        envelope.source_id = peer;
        envelope.payload = payload.data();
        fx.sessions.on_network_message(envelope);
    };
    const auto offer = [&](std::size_t length) {
        const u64 id = fx.sessions.begin_join_accept(
            id_registry::instance().get_product_user_id(peer), fx.me());
        row.attributes[0].as_string = std::string(length, 'v');
        session_search_response answer;
        answer.search_id = fx.sessions.requests().find(id)->search_id;
        answer.sessions.push_back(row);
        byte_writer writer;
        serialize(writer, answer);
        from_peer(message_type::session_search_response, writer);
        return fx.sessions.requests().find(id)->outcome;
    };
    CHECK(offer(8193) == join_outcome::no_room);
    REQUIRE(offer(8192) == join_outcome::waiting);
    fx.callbacks.tick();
    REQUIRE(event != 0);

    EOS_Sessions_CopySessionHandleByUiEventIdOptions copy = {};
    copy.ApiVersion = EOS_SESSIONS_COPYSESSIONHANDLEBYUIEVENTID_API_LATEST;
    copy.UiEventId = event;
    EOS_HSessionDetails details = 0;
    REQUIRE(fx.sessions.copy_session_details_by_ui_event(&copy, &details) ==
            EOS_EResult::EOS_Success);
    EOS_Sessions_JoinSessionOptions join = {};
    join.ApiVersion = EOS_SESSIONS_JOINSESSION_API_LATEST;
    join.SessionName = "joined";
    join.SessionHandle = details;
    join.LocalUserId = fx.me();
    fx.sessions.join_session(&join, 0, [](const EOS_Sessions_JoinSessionCallbackInfo*) {});
    const EOS_HActiveSession active = copy_active(fx, "joined");
    for (const std::size_t length : {8193, 8192}) {
        row.max_players = 6;
        row.attributes[0].as_string = std::string(length, 'v');
        byte_writer writer;
        serialize(writer, row);
        from_peer(message_type::session_infos, writer);
        CHECK(active_max_players(fx, active) == (length == 8192 ? 6 : 4));
    }
    fx.sessions.active_release(active);
    fx.sessions.details_release(details);
}

TEST_CASE("a player who left the roster may not register others") {
    sessions_fixture fx;
    fx.host("roster", "Region:Coop", 4);
    EOS_ProductUserId self[] = {fx.me()};
    EOS_Sessions_UnregisterPlayersOptions remove = {};
    remove.ApiVersion = EOS_SESSIONS_UNREGISTERPLAYERS_API_LATEST;
    remove.SessionName = "roster";
    remove.PlayersToUnregister = self;
    remove.PlayersToUnregisterCount = 1;
    fx.sessions.unregister_players(&remove, 0, on_unregistered);
    fx.callbacks.tick();
    REQUIRE(g_simple_result == EOS_EResult::EOS_Success);

    EOS_ProductUserId other[] = {id_registry::instance().get_product_user_id(std::string(32, '5'))};
    EOS_Sessions_RegisterPlayersOptions add = {};
    add.ApiVersion = EOS_SESSIONS_REGISTERPLAYERS_API_LATEST;
    add.SessionName = "roster";
    add.PlayersToRegister = other;
    add.PlayersToRegisterCount = 1;
    fx.sessions.register_players(&add, 0, on_registered);
    fx.callbacks.tick();
    CHECK(g_simple_result == EOS_EResult::EOS_Sessions_NotAllowed);
}

TEST_CASE("a session join without an answer gives up its own session only") {
    sessions_fixture fx;
    const std::string id = fx.host("m-hosted", "Region:Coop", 4);
    EOS_Sessions_CreateSessionSearchOptions create = {};
    create.ApiVersion = EOS_SESSIONS_CREATESESSIONSEARCH_API_LATEST;
    create.MaxSearchResults = 1;
    EOS_HSessionSearch search = 0;
    REQUIRE(fx.sessions.create_session_search(&create, &search) == EOS_EResult::EOS_Success);
    EOS_SessionSearch_SetSessionIdOptions by_id = {};
    by_id.ApiVersion = EOS_SESSIONSEARCH_SETSESSIONID_API_LATEST;
    by_id.SessionId = id.c_str();
    REQUIRE(fx.sessions.search_set_session_id(search, &by_id) == EOS_EResult::EOS_Success);
    EOS_SessionSearch_FindOptions find = {};
    find.ApiVersion = EOS_SESSIONSEARCH_FIND_API_LATEST;
    find.LocalUserId = fx.me();
    fx.sessions.search_find(search, &find, 0, on_find);
    fx.callbacks.tick();
    EOS_SessionSearch_CopySearchResultByIndexOptions pick = {};
    pick.ApiVersion = EOS_SESSIONSEARCH_COPYSEARCHRESULTBYINDEX_API_LATEST;
    EOS_HSessionDetails details = 0;
    REQUIRE(fx.sessions.search_copy_result(search, &pick, &details) == EOS_EResult::EOS_Success);

    EOS_Sessions_JoinSessionOptions join = {};
    join.ApiVersion = EOS_SESSIONS_JOINSESSION_API_LATEST;
    join.SessionHandle = details;
    join.LocalUserId = fx.me();
    const char* const names[] = {"a-joined", "z-joined"};
    for (std::size_t i = 0; i < 2; i++) {
        join.SessionName = names[i];
        fx.sessions.join_session(
            &join, 0, reinterpret_cast<EOS_Sessions_OnJoinSessionCallback>(on_simple));
    }
    fx.callbacks.tick();
    CHECK(fx.sessions.pending_operation_count() == 2);
    CHECK_FALSE(g_simple_fired);
    std::this_thread::sleep_for(std::chrono::milliseconds(5100));
    fx.callbacks.tick();
    CHECK(fx.sessions.pending_operation_count() == 0);
    CHECK(g_simple_result == EOS_EResult::EOS_TimedOut);

    EOS_Sessions_CopyActiveSessionHandleOptions copy = {};
    copy.ApiVersion = EOS_SESSIONS_COPYACTIVESESSIONHANDLE_API_LATEST;
    copy.SessionName = names[0];
    EOS_HActiveSession active = 0;
    CHECK(fx.sessions.copy_active_session_handle(&copy, &active) == EOS_EResult::EOS_NotFound);
    copy.SessionName = "m-hosted";
    CHECK(fx.sessions.copy_active_session_handle(&copy, &active) == EOS_EResult::EOS_Success);
    fx.sessions.active_release(active);
    fx.sessions.details_release(details);
    fx.sessions.search_release(search);
}

TEST_CASE("another player is no local user of a session call") {
    sessions_fixture fx;
    EOS_ProductUserId other = id_registry::instance().get_product_user_id(std::string(32, 'a'));

    EOS_Sessions_CreateSessionModificationOptions create = {};
    create.ApiVersion = EOS_SESSIONS_CREATESESSIONMODIFICATION_API_LATEST;
    create.SessionName = "foreign";
    create.BucketId = "Coop";
    create.MaxPlayers = 4;
    create.LocalUserId = other;
    EOS_HSessionModification modification = 0;
    CHECK(fx.sessions.create_session_modification(&create, &modification) ==
          EOS_EResult::EOS_InvalidParameters);
    CHECK(modification == 0);

    const std::string id = fx.host("mine", "Coop", 4);
    EOS_HSessionDetails details = own_details(fx, id);
    EOS_Sessions_JoinSessionOptions join = {};
    join.ApiVersion = EOS_SESSIONS_JOINSESSION_API_LATEST;
    join.SessionName = "joined";
    join.SessionHandle = details;
    join.LocalUserId = other;
    fx.sessions.join_session(&join, 0,
                             reinterpret_cast<EOS_Sessions_OnJoinSessionCallback>(on_simple));
    fx.callbacks.tick();
    CHECK(g_simple_result == EOS_EResult::EOS_InvalidParameters);
    CHECK(fx.sessions.pending_operation_count() == 0);
    fx.sessions.details_release(details);

    EOS_Sessions_CreateSessionSearchOptions options = {};
    options.ApiVersion = EOS_SESSIONS_CREATESESSIONSEARCH_API_LATEST;
    options.MaxSearchResults = 1;
    EOS_HSessionSearch search = 0;
    REQUIRE(fx.sessions.create_session_search(&options, &search) == EOS_EResult::EOS_Success);
    EOS_SessionSearch_SetSessionIdOptions by_id = {};
    by_id.ApiVersion = EOS_SESSIONSEARCH_SETSESSIONID_API_LATEST;
    by_id.SessionId = id.c_str();
    REQUIRE(fx.sessions.search_set_session_id(search, &by_id) == EOS_EResult::EOS_Success);
    EOS_SessionSearch_FindOptions find = {};
    find.ApiVersion = EOS_SESSIONSEARCH_FIND_API_LATEST;
    find.LocalUserId = other;
    fx.sessions.search_find(search, &find, 0, on_find);
    fx.callbacks.tick();
    CHECK(g_find_result == EOS_EResult::EOS_InvalidParameters);
    fx.sessions.search_release(search);
}

TEST_CASE("a host's update cannot give its session to another player") {
    sessions_fixture fx;
    const std::string peer = "0002aaaabbbbccccddddeeeeffff0096";
    const std::string other = "0002aaaabbbbccccddddeeeeffff0095";
    EOS_UI_EventId event = 0;
    EOS_Sessions_AddNotifyJoinSessionAcceptedOptions listen = {};
    listen.ApiVersion = EOS_SESSIONS_ADDNOTIFYJOINSESSIONACCEPTED_API_LATEST;
    fx.sessions.add_notify_join_session_accepted(
        &listen, &event, [](const EOS_Sessions_JoinSessionAcceptedCallbackInfo* info) {
            *static_cast<EOS_UI_EventId*>(info->ClientData) = info->UiEventId;
        });
    session_infos row;
    row.session_id = "offered";
    row.owner_id = peer;
    row.max_players = 4;
    row.state = static_cast<i32>(EOS_EOnlineSessionState::EOS_OSS_Pending);
    const auto send = [&](const std::string& from, message_type type, const byte_writer& payload) {
        net_envelope envelope;
        envelope.type_tag = static_cast<u16>(type);
        envelope.source_id = from;
        envelope.payload = payload.data();
        fx.sessions.on_network_message(envelope);
    };
    const u64 accept = fx.sessions.begin_join_accept(
        id_registry::instance().get_product_user_id(peer), fx.me());
    session_search_response answer;
    answer.search_id = fx.sessions.requests().find(accept)->search_id;
    answer.sessions.push_back(row);
    byte_writer offer;
    serialize(offer, answer);
    send(peer, message_type::session_search_response, offer);
    fx.callbacks.tick();
    REQUIRE(event != 0);
    EOS_Sessions_CopySessionHandleByUiEventIdOptions copy = {};
    copy.ApiVersion = EOS_SESSIONS_COPYSESSIONHANDLEBYUIEVENTID_API_LATEST;
    copy.UiEventId = event;
    EOS_HSessionDetails details = 0;
    REQUIRE(fx.sessions.copy_session_details_by_ui_event(&copy, &details) ==
            EOS_EResult::EOS_Success);
    EOS_Sessions_JoinSessionOptions join = {};
    join.ApiVersion = EOS_SESSIONS_JOINSESSION_API_LATEST;
    join.SessionName = "joined";
    join.SessionHandle = details;
    join.LocalUserId = fx.me();
    fx.sessions.join_session(&join, 0, [](const EOS_Sessions_JoinSessionCallbackInfo*) {});
    const EOS_HActiveSession active = copy_active(fx, "joined");

    const auto update = [&](const std::string& from, const std::string& owner, u32 max_players) {
        row.owner_id = owner;
        row.max_players = max_players;
        byte_writer writer;
        serialize(writer, row);
        send(from, message_type::session_infos, writer);
        return active_max_players(fx, active);
    };
    CHECK(update(peer, other, 5) == 4);
    CHECK(update(other, other, 6) == 4);
    CHECK(update(peer, peer, 7) == 7);
    fx.sessions.active_release(active);
    fx.sessions.details_release(details);
}

TEST_CASE("a host seats a joiner by the state of its session") {
    sessions_fixture fx;
    const std::string id = fx.host("match", "Coop", 4);
    const std::string peer(32, 'a');
    const auto send = [&](message_type type, const byte_writer& payload) {
        net_envelope envelope;
        envelope.type_tag = static_cast<u16>(type);
        envelope.source_id = peer;
        envelope.game_id = fx.settings.product_id();
        envelope.payload = payload.data();
        return envelope;
    };
    connect_infos infos;
    infos.product_user_id = peer;
    byte_writer hello;
    serialize(hello, infos);
    REQUIRE(fx.connect.on_network_message(send(message_type::connect_response, hello)));
    REQUIRE(fx.connect.is_known_peer(peer));

    const EOS_HActiveSession active = copy_active(fx, "match");
    const auto seated = [&]() {
        session_join_request request;
        request.session_id = id;
        byte_writer writer;
        serialize(writer, request);
        fx.sessions.on_network_message(send(message_type::session_join_request, writer));
        return fx.sessions.active_registered_count(active) == 2;
    };
    const auto leave = [&]() {
        session_members notice;
        notice.session_id = id;
        notice.player_ids.push_back(peer);
        byte_writer writer;
        serialize(writer, notice);
        fx.sessions.on_network_message(send(message_type::session_unregister, writer));
        REQUIRE(fx.sessions.active_registered_count(active) == 1);
    };
    const auto allow_join_in_progress = [&](EOS_Bool allowed) {
        EOS_Sessions_UpdateSessionModificationOptions open = {};
        open.ApiVersion = EOS_SESSIONS_UPDATESESSIONMODIFICATION_API_LATEST;
        open.SessionName = "match";
        EOS_HSessionModification modification = 0;
        REQUIRE(fx.sessions.update_session_modification(&open, &modification) ==
                EOS_EResult::EOS_Success);
        EOS_SessionModification_SetJoinInProgressAllowedOptions allow = {};
        allow.ApiVersion = EOS_SESSIONMODIFICATION_SETJOININPROGRESSALLOWED_API_LATEST;
        allow.bAllowJoinInProgress = allowed;
        REQUIRE(fx.sessions.modification_set_join_in_progress(modification, &allow) ==
                EOS_EResult::EOS_Success);
        EOS_Sessions_UpdateSessionOptions update = {};
        update.ApiVersion = EOS_SESSIONS_UPDATESESSION_API_LATEST;
        update.SessionModificationHandle = modification;
        fx.sessions.update_session(&update, 0, on_update);
        fx.callbacks.tick();
        fx.sessions.modification_release(modification);
    };

    CHECK(seated());
    leave();
    EOS_Sessions_StartSessionOptions start = {};
    start.ApiVersion = EOS_SESSIONS_STARTSESSION_API_LATEST;
    start.SessionName = "match";
    fx.sessions.start_session(&start, 0, on_simple);
    fx.callbacks.tick();
    CHECK_FALSE(seated());
    allow_join_in_progress(EOS_TRUE);
    CHECK(seated());
    allow_join_in_progress(EOS_FALSE);
    CHECK(seated()); // a seat already taken stays
    leave();

    EOS_Sessions_EndSessionOptions end = {};
    end.ApiVersion = EOS_SESSIONS_ENDSESSION_API_LATEST;
    end.SessionName = "match";
    fx.sessions.end_session(&end, 0,
                            reinterpret_cast<EOS_Sessions_OnEndSessionCallback>(on_simple));
    fx.callbacks.tick();
    REQUIRE(active_state(fx, active) == EOS_EOnlineSessionState::EOS_OSS_Ended);
    CHECK_FALSE(seated());
    fx.sessions.active_release(active);
}

TEST_CASE("a session call answers a version it does not know as the header says") {
    sessions_fixture fx;
    const std::string id = fx.host("match", "Coop", 4);
    const EOS_Sessions_AttributeData level = int_attribute("level", 1);
    EOS_Sessions_UpdateSessionModificationOptions open = {};
    open.ApiVersion = EOS_SESSIONS_UPDATESESSIONMODIFICATION_API_LATEST;
    open.SessionName = "match";
    EOS_HSessionModification modification = 0;
    REQUIRE(fx.sessions.update_session_modification(&open, &modification) ==
            EOS_EResult::EOS_Success);
    EOS_Sessions_CreateSessionSearchOptions create = {};
    create.ApiVersion = EOS_SESSIONS_CREATESESSIONSEARCH_API_LATEST;
    create.MaxSearchResults = 1;
    EOS_HSessionSearch search = 0;
    REQUIRE(fx.sessions.create_session_search(&create, &search) == EOS_EResult::EOS_Success);
    const EOS_HSessionDetails details = own_details(fx, id);

    const auto refuses = [](i32 latest, const std::function<EOS_EResult(i32)>& call) {
        CHECK(call(0) == EOS_EResult::EOS_IncompatibleVersion);
        CHECK(call(latest + 1) == EOS_EResult::EOS_IncompatibleVersion);
        CHECK(call(latest) != EOS_EResult::EOS_IncompatibleVersion);
    };
    refuses(EOS_SESSIONMODIFICATION_SETBUCKETID_API_LATEST, [&](i32 version) {
        EOS_SessionModification_SetBucketIdOptions options = {};
        options.ApiVersion = version;
        options.BucketId = "Coop";
        return fx.sessions.modification_set_bucket_id(modification, &options);
    });
    refuses(EOS_SESSIONMODIFICATION_SETHOSTADDRESS_API_LATEST, [&](i32 version) {
        EOS_SessionModification_SetHostAddressOptions options = {};
        options.ApiVersion = version;
        options.HostAddress = "host";
        return fx.sessions.modification_set_host_address(modification, &options);
    });
    refuses(EOS_SESSIONMODIFICATION_SETPERMISSIONLEVEL_API_LATEST, [&](i32 version) {
        EOS_SessionModification_SetPermissionLevelOptions options = {};
        options.ApiVersion = version;
        return fx.sessions.modification_set_permission_level(modification, &options);
    });
    refuses(EOS_SESSIONMODIFICATION_SETJOININPROGRESSALLOWED_API_LATEST, [&](i32 version) {
        EOS_SessionModification_SetJoinInProgressAllowedOptions options = {};
        options.ApiVersion = version;
        return fx.sessions.modification_set_join_in_progress(modification, &options);
    });
    refuses(EOS_SESSIONMODIFICATION_SETMAXPLAYERS_API_LATEST, [&](i32 version) {
        EOS_SessionModification_SetMaxPlayersOptions options = {};
        options.ApiVersion = version;
        return fx.sessions.modification_set_max_players(modification, &options);
    });
    refuses(EOS_SESSIONMODIFICATION_SETINVITESALLOWED_API_LATEST, [&](i32 version) {
        EOS_SessionModification_SetInvitesAllowedOptions options = {};
        options.ApiVersion = version;
        return fx.sessions.modification_set_invites_allowed(modification, &options);
    });
    refuses(EOS_SESSIONMODIFICATION_SETALLOWEDPLATFORMIDS_API_LATEST, [&](i32 version) {
        EOS_SessionModification_SetAllowedPlatformIdsOptions options = {};
        options.ApiVersion = version;
        return fx.sessions.modification_set_allowed_platform_ids(modification, &options);
    });
    refuses(EOS_SESSIONMODIFICATION_ADDATTRIBUTE_API_LATEST, [&](i32 version) {
        EOS_SessionModification_AddAttributeOptions options = {};
        options.ApiVersion = version;
        options.SessionAttribute = &level;
        return fx.sessions.modification_add_attribute(modification, &options);
    });
    refuses(EOS_SESSIONMODIFICATION_REMOVEATTRIBUTE_API_LATEST, [&](i32 version) {
        EOS_SessionModification_RemoveAttributeOptions options = {};
        options.ApiVersion = version;
        options.Key = "level";
        return fx.sessions.modification_remove_attribute(modification, &options);
    });
    refuses(EOS_SESSIONSEARCH_SETSESSIONID_API_LATEST, [&](i32 version) {
        EOS_SessionSearch_SetSessionIdOptions options = {};
        options.ApiVersion = version;
        options.SessionId = "match";
        return fx.sessions.search_set_session_id(search, &options);
    });
    refuses(EOS_SESSIONSEARCH_SETTARGETUSERID_API_LATEST, [&](i32 version) {
        EOS_SessionSearch_SetTargetUserIdOptions options = {};
        options.ApiVersion = version;
        options.TargetUserId = fx.me();
        return fx.sessions.search_set_target_user(search, &options);
    });
    refuses(EOS_SESSIONSEARCH_SETPARAMETER_API_LATEST, [&](i32 version) {
        EOS_SessionSearch_SetParameterOptions options = {};
        options.ApiVersion = version;
        options.Parameter = &level;
        return fx.sessions.search_set_parameter(search, &options);
    });
    refuses(EOS_SESSIONSEARCH_REMOVEPARAMETER_API_LATEST, [&](i32 version) {
        EOS_SessionSearch_RemoveParameterOptions options = {};
        options.ApiVersion = version;
        options.Key = "level";
        return fx.sessions.search_remove_parameter(search, &options);
    });
    refuses(EOS_SESSIONSEARCH_SETMAXSEARCHRESULTS_API_LATEST, [&](i32 version) {
        EOS_SessionSearch_SetMaxResultsOptions options = {};
        options.ApiVersion = version;
        options.MaxSearchResults = 1;
        return fx.sessions.search_set_max_results(search, &options);
    });
    refuses(EOS_SESSIONSEARCH_COPYSEARCHRESULTBYINDEX_API_LATEST, [&](i32 version) {
        EOS_SessionSearch_CopySearchResultByIndexOptions options = {};
        options.ApiVersion = version;
        EOS_HSessionDetails out = 0;
        return fx.sessions.search_copy_result(search, &options, &out);
    });
    refuses(EOS_SESSIONDETAILS_COPYSESSIONATTRIBUTEBYINDEX_API_LATEST, [&](i32 version) {
        EOS_SessionDetails_CopySessionAttributeByIndexOptions options = {};
        options.ApiVersion = version;
        EOS_SessionDetails_Attribute* out = 0;
        return fx.sessions.details_copy_attribute_by_index(details, &options, &out);
    });
    refuses(EOS_SESSIONDETAILS_COPYSESSIONATTRIBUTEBYKEY_API_LATEST, [&](i32 version) {
        EOS_SessionDetails_CopySessionAttributeByKeyOptions options = {};
        options.ApiVersion = version;
        options.AttrKey = "level";
        EOS_SessionDetails_Attribute* out = 0;
        return fx.sessions.details_copy_attribute_by_key(details, &options, &out);
    });
    refuses(EOS_SESSIONS_COPYACTIVESESSIONHANDLE_API_LATEST, [&](i32 version) {
        EOS_Sessions_CopyActiveSessionHandleOptions options = {};
        options.ApiVersion = version;
        options.SessionName = "missing";
        EOS_HActiveSession out = 0;
        return fx.sessions.copy_active_session_handle(&options, &out);
    });
    refuses(EOS_SESSIONS_ISUSERINSESSION_API_LATEST, [&](i32 version) {
        EOS_Sessions_IsUserInSessionOptions options = {};
        options.ApiVersion = version;
        options.SessionName = "match";
        options.TargetUserId = fx.me();
        return fx.sessions.is_user_in_session(&options);
    });
    fx.sessions.details_release(details);
    fx.sessions.search_release(search);
    fx.sessions.modification_release(modification);
}

TEST_CASE("a finished session is not joined by a handle that says so") {
    sessions_fixture fx;
    const std::string id = fx.host("match", "Coop", 4);
    EOS_Sessions_StartSessionOptions start = {};
    start.ApiVersion = EOS_SESSIONS_STARTSESSION_API_LATEST;
    start.SessionName = "match";
    fx.sessions.start_session(&start, 0, on_simple);
    fx.callbacks.tick();
    EOS_Sessions_EndSessionOptions end = {};
    end.ApiVersion = EOS_SESSIONS_ENDSESSION_API_LATEST;
    end.SessionName = "match";
    fx.sessions.end_session(&end, 0,
                            reinterpret_cast<EOS_Sessions_OnEndSessionCallback>(on_simple));
    fx.callbacks.tick();

    const EOS_HSessionDetails details = own_details(fx, id);
    EOS_Sessions_JoinSessionOptions join = {};
    join.ApiVersion = EOS_SESSIONS_JOINSESSION_API_LATEST;
    join.SessionName = "joined";
    join.SessionHandle = details;
    join.LocalUserId = fx.me();
    fx.sessions.join_session(&join, 0,
                             reinterpret_cast<EOS_Sessions_OnJoinSessionCallback>(on_simple));
    CHECK(fx.sessions.pending_operation_count() == 0);
    fx.callbacks.tick();
    CHECK(g_simple_result == EOS_EResult::EOS_Sessions_NotAllowed);
    fx.sessions.details_release(details);
}
