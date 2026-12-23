#include "interfaces/lobby.h"

#include <algorithm>
#include <cstdio>
#include <memory>
#include <utility>

#include "common/ids.h"
#include "core/callback_manager.h"
#include "core/runtime.h"
#include "core/tracer.h"
#include "interfaces/lobby/shared.h"
#include "net/wire.h"

namespace eosr {

namespace {

const std::chrono::milliseconds search_timeout(5000);

const char* const key_bucket = EOS_LOBBY_SEARCH_BUCKET_ID;
const char* const key_min_members = EOS_LOBBY_SEARCH_MINCURRENTMEMBERS;
const char* const key_min_slots = EOS_LOBBY_SEARCH_MINSLOTSAVAILABLE;

bool has_one_search_mode(const lobby_search& query) {
    const int modes = !query.lobby_id.empty() + !query.target_user_id.empty() +
                      !query.parameters.empty();
    return modes == 1;
}

} // namespace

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

namespace {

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

} // namespace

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

bool sdk_lobby::on_lobby_search(const net_envelope& message) {
    byte_reader reader(message.payload.data(), message.payload.size());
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

bool sdk_lobby::on_lobby_search_response(const net_envelope& message) {
    byte_reader reader(message.payload.data(), message.payload.size());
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
    // For a companion's join only a lobby the responder hosts is a real target.
    requests_.answer(answer.search_id, message.source_id, answer.lobbies,
                     [&](const lobby_infos& infos, room_summary& room) {
        if (infos.owner_id != message.source_id || !validate_network_lobby(infos, true) ||
            !open_without_invite(infos, true)) {
            return false;
        }
        room.room_id = infos.lobby_id;
        room.owner_id = infos.owner_id;
        room.bucket_id = infos.bucket_id;
        room.permission_level = infos.permission_level;
        room.players = infos.max_members - infos.available_slots;
        room.max_players = infos.max_members;
        return true;
    });
    return true;
}

} // namespace eosr
