#include "interfaces/sessions.h"

#include <cstdio>
#include <memory>
#include <utility>

#include "common/ids.h"
#include "core/callback_manager.h"
#include "core/runtime.h"
#include "core/settings.h"
#include "core/tracer.h"
#include "interfaces/sessions/shared.h"
#include "net/message_router.h"
#include "net/wire.h"

namespace eosr {

namespace {

// Well-known keys a searcher may use that are not session attributes at all but questions about
// the session itself. The reference emulator looked them up as attributes, failed to find them,
// and so matched nothing; we answer them properly.
const char* const key_bucket = EOS_SESSIONS_SEARCH_BUCKET_ID;
const char* const key_empty_only = EOS_SESSIONS_SEARCH_EMPTY_SERVERS_ONLY;
const char* const key_nonempty_only = EOS_SESSIONS_SEARCH_NONEMPTY_SERVERS_ONLY;
const char* const key_min_slots = EOS_SESSIONS_SEARCH_MINSLOTSAVAILABLE;

template <class value_type>
bool compare_ordered(value_type mine, value_type theirs, i32 op) {
    switch (op) {
        case 0: return mine == theirs;  // EOS_CO_EQUAL
        case 1: return mine != theirs;  // EOS_CO_NOTEQUAL
        case 2: return mine > theirs;   // EOS_CO_GREATERTHAN
        case 3: return mine >= theirs;  // EOS_CO_GREATERTHANOREQUAL
        case 4: return mine < theirs;   // EOS_CO_LESSTHAN
        case 5: return mine <= theirs;  // EOS_CO_LESSTHANOREQUAL
        // Distance, any-of, contains and the rest are not implemented. We let them match rather
        // than silently returning nothing to a game that uses one.
        default: return true;
    }
}

bool compare_attribute(const session_attribute& mine, const session_attribute& theirs, i32 op) {
    if (mine.value_type != theirs.value_type) {
        return false; // a type mismatch is not a comparison, it is a different question
    }
    switch (mine.value_type) {
        case 0: return compare_ordered<i64>(mine.as_bool ? 1 : 0, theirs.as_bool ? 1 : 0, op);
        case 1: return compare_ordered<i64>(mine.as_int64, theirs.as_int64, op);
        case 2: return compare_ordered<f64>(mine.as_double, theirs.as_double, op);
        default: return compare_ordered<std::string>(mine.as_string, theirs.as_string, op);
    }
}

} // namespace

EOS_EResult sdk_sessions::create_session_search(
    const EOS_Sessions_CreateSessionSearchOptions* options, EOS_HSessionSearch* out) {
    if (out == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    *out = 0;
    if (options == 0 ||
        !version_ok(options->ApiVersion, EOS_SESSIONS_CREATESESSIONSEARCH_API_LATEST) ||
        options->MaxSearchResults == 0 ||
        options->MaxSearchResults > EOS_SESSIONS_MAX_SEARCH_RESULTS) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    std::unique_ptr<search_object> object(new search_object());
    object->max_results = options->MaxSearchResults;
    object->searching = false;
    *out = reinterpret_cast<EOS_HSessionSearch>(searches_.add(std::move(object)));
    return EOS_EResult::EOS_Success;
}

EOS_EResult sdk_sessions::search_set_session_id(void* handle,
                                                const EOS_SessionSearch_SetSessionIdOptions* options) {
    search_object* object = searches_.find(handle);
    if (object == 0 || options == 0 ||
        !version_ok(options->ApiVersion, EOS_SESSIONSEARCH_SETSESSIONID_API_LATEST) ||
        options->SessionId == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    object->query.session_id = options->SessionId;
    return EOS_EResult::EOS_Success;
}

EOS_EResult sdk_sessions::search_set_target_user(
    void* handle, const EOS_SessionSearch_SetTargetUserIdOptions* options) {
    search_object* object = searches_.find(handle);
    if (object == 0 || options == 0 ||
        !version_ok(options->ApiVersion, EOS_SESSIONSEARCH_SETTARGETUSERID_API_LATEST) ||
        !id_registry::instance().owns_product_user_id(options->TargetUserId)) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    object->query.target_user_id = options->TargetUserId->id_str;
    return EOS_EResult::EOS_Success;
}

EOS_EResult sdk_sessions::search_set_parameter(void* handle,
                                               const EOS_SessionSearch_SetParameterOptions* options) {
    search_object* object = searches_.find(handle);
    if (object == 0 || options == 0 ||
        !version_ok(options->ApiVersion, EOS_SESSIONSEARCH_SETPARAMETER_API_LATEST)) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    search_parameter parameter;
    if (!read_attribute(options->Parameter, parameter.attribute)) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    parameter.comparison_op = static_cast<i32>(options->ComparisonOp);

    // A key may carry several comparisons, all of which must hold, so the same key with the same
    // operator replaces, and with a different operator adds.
    for (std::size_t i = 0; i < object->query.parameters.size(); i++) {
        if (object->query.parameters[i].attribute.key == parameter.attribute.key &&
            object->query.parameters[i].comparison_op == parameter.comparison_op) {
            object->query.parameters[i] = parameter;
            return EOS_EResult::EOS_Success;
        }
    }
    object->query.parameters.push_back(parameter);
    return EOS_EResult::EOS_Success;
}

EOS_EResult sdk_sessions::search_remove_parameter(
    void* handle, const EOS_SessionSearch_RemoveParameterOptions* options) {
    search_object* object = searches_.find(handle);
    if (object == 0 || options == 0 ||
        !version_ok(options->ApiVersion, EOS_SESSIONSEARCH_REMOVEPARAMETER_API_LATEST) ||
        options->Key == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    // Look the key up rather than indexing it: creating an empty entry for a key that was never
    // set would make every session fail to match it, and the search would find nothing.
    for (std::size_t i = 0; i < object->query.parameters.size(); i++) {
        if (object->query.parameters[i].attribute.key == options->Key &&
            object->query.parameters[i].comparison_op == static_cast<i32>(options->ComparisonOp)) {
            object->query.parameters.erase(object->query.parameters.begin() + i);
            return EOS_EResult::EOS_Success;
        }
    }
    return EOS_EResult::EOS_NotFound;
}

EOS_EResult sdk_sessions::search_set_max_results(
    void* handle, const EOS_SessionSearch_SetMaxResultsOptions* options) {
    search_object* object = searches_.find(handle);
    if (object == 0 || options == 0 ||
        !version_ok(options->ApiVersion, EOS_SESSIONSEARCH_SETMAXSEARCHRESULTS_API_LATEST) ||
        options->MaxSearchResults == 0 ||
        options->MaxSearchResults > EOS_SESSIONS_MAX_SEARCH_RESULTS) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    object->max_results = options->MaxSearchResults;
    return EOS_EResult::EOS_Success;
}

void sdk_sessions::search_find(void* handle, const EOS_SessionSearch_FindOptions* options,
                               void* client_data, EOS_SessionSearch_OnFindCallback delegate) {
    if (delegate == 0) {
        return;
    }
    search_object* object = searches_.find(handle);
    const bool has_local_user =
        options != 0 && options->ApiVersion >= sessionsearch_find_with_local_user;
    if (
        object == 0 || options == 0 ||
        !version_ok(options->ApiVersion, EOS_SESSIONSEARCH_FIND_API_LATEST) ||
        // A version-1 struct is ApiVersion and nothing else, so there is no local user in it to
        // require -- and looking for one would read past the end of what the game handed us.
        (has_local_user &&
         !id_registry::instance().owns_product_user_id(options->LocalUserId))
    ) {
        deliver(cb_find, sizeof(EOS_SessionSearch_FindCallbackInfo),
                reinterpret_cast<completion_delegate>(delegate), client_data,
                EOS_EResult::EOS_InvalidParameters);
        return;
    }
    // A search has to ask something, and it cannot ask two contradictory things at once.
    const bool by_id = !object->query.session_id.empty();
    const bool by_user = !object->query.target_user_id.empty();
    if ((!by_id && !by_user && object->query.parameters.empty()) || (by_id && by_user)) {
        deliver(cb_find, sizeof(EOS_SessionSearch_FindCallbackInfo),
                reinterpret_cast<completion_delegate>(delegate), client_data,
                EOS_EResult::EOS_InvalidParameters);
        return;
    }
    if (object->searching) {
        deliver(cb_find, sizeof(EOS_SessionSearch_FindCallbackInfo),
                reinterpret_cast<completion_delegate>(delegate), client_data,
                EOS_EResult::EOS_AlreadyPending);
        return;
    }

    // Build the prospective search state away from the public handle. If callback admission is
    // rejected, the caller must retain the last completed result set and a non-pending search.
    session_search query = object->query;
    char id[32];
    std::snprintf(id, sizeof(id), "%llu", static_cast<unsigned long long>(next_search_id_));
    query.search_id = id;
    query.max_results = object->max_results;
    std::vector<session_infos> results;

    // A host finds what it is hosting, but never a session it merely joined: those are the host's
    // to surface, and a searcher should not turn up games it is already in. This is the local twin
    // of the rule that only a host advertises over the network.
    std::map<std::string, session>::const_iterator local = sessions_.begin();
    for (; local != sessions_.end(); ++local) {
        if (results.size() >= object->max_results) {
            break;
        }
        if (local->second.local_state == session::hosting &&
            session_matches(local->second.infos, query)) {
            results.push_back(local->second.infos);
        }
    }

    // Ask every peer. Each one answers, even with nothing, so the search finishes as soon as they
    // all have rather than waiting out the deadline.
    byte_writer writer;
    serialize(writer, query);
    const std::vector<std::string> peers = network_.peer_ids();
    std::set<std::string> awaiting;
    for (std::size_t i = 0; i < peers.size(); i++) {
        if (by_user && peers[i] != query.target_user_id) {
            continue; // only that player can answer a search aimed at them
        }
        awaiting.insert(peers[i]);
    }

    std::unique_ptr<frame_result> result(new frame_result());
    EOS_SessionSearch_FindCallbackInfo* info = static_cast<EOS_SessionSearch_FindCallbackInfo*>(
        result->create_callback(cb_find, sizeof(EOS_SessionSearch_FindCallbackInfo),
                                reinterpret_cast<completion_delegate>(delegate)));
    // A search that finds nothing still succeeded; it just found nothing.
    info->ResultCode = EOS_EResult::EOS_Success;
    info->ClientData = client_data;
    frame_result* raw = result.get();
    pending_finds_[raw] = handle;
    if (!callbacks_.add_callback(this, std::move(result)) ||
        pending_finds_.find(raw) == pending_finds_.end()) {
        return;
    }

    ++next_search_id_;
    object->query = query;
    object->results.swap(results);
    object->awaiting.swap(awaiting);
    object->searching = true;
    object->deadline = std::chrono::steady_clock::now() + search_timeout;
    for (std::size_t i = 0; i < peers.size(); ++i) {
        if (object->awaiting.count(peers[i]) != 0) {
            send_to(peers[i], message_type::session_search, writer);
        }
    }
    global_tracer().record_search("sessions_started", std::string(), object->awaiting.size());
}

u32 sdk_sessions::search_result_count(void* handle) const {
    const search_object* object = searches_.find(handle);
    if (object == 0 || object->searching) {
        return 0; // nothing to read until the search has settled
    }
    return static_cast<u32>(object->results.size());
}

EOS_EResult sdk_sessions::search_copy_result(
    void* handle, const EOS_SessionSearch_CopySearchResultByIndexOptions* options,
    EOS_HSessionDetails* out) {
    if (out == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    *out = 0;
    search_object* object = searches_.find(handle);
    if (object == 0 || options == 0 ||
        !version_ok(options->ApiVersion, EOS_SESSIONSEARCH_COPYSEARCHRESULTBYINDEX_API_LATEST)) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    // The header lists only InvalidParameters for a bad index (and there is nothing to copy while
    // the search is still running), so both are InvalidParameters, not NotFound.
    if (object->searching || options->SessionIndex >= object->results.size()) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    std::unique_ptr<details_object> copy(new details_object());
    copy->infos = object->results[options->SessionIndex];
    *out = reinterpret_cast<EOS_HSessionDetails>(details_.add(std::move(copy)));
    return EOS_EResult::EOS_Success;
}

void sdk_sessions::search_release(void* handle) {
    // Keep an in-flight result linked after releasing its search. The next tick recognizes the
    // missing handle, turns the result into a no-op completion, and releases its retained slot.
    // Erasing the link here would make run_callbacks return false forever for an unowned result.
    searches_.release(handle);
}

// Does this session answer that question?
bool sdk_sessions::session_matches(const session_infos& infos, const session_search& query) const {
    if (!values_fit(infos)) {
        return false;
    }
    // A session nobody may find is not found.
    if (infos.permission_level == static_cast<i32>(EOS_EOnlineSessionPermissionLevel::EOS_OSPF_InviteOnly)) {
        return false;
    }
    // A match already running that the host closed is not joinable, so it is not offered.
    if (infos.state == static_cast<i32>(EOS_EOnlineSessionState::EOS_OSS_InProgress) &&
        !infos.allow_join_in_progress) {
        return false;
    }
    if (!query.session_id.empty() && infos.session_id != query.session_id) {
        return false;
    }
    if (!query.target_user_id.empty() && !contains(infos.registered_players, query.target_user_id)) {
        return false;
    }

    for (std::size_t i = 0; i < query.parameters.size(); i++) {
        const search_parameter& parameter = query.parameters[i];
        const std::string& key = parameter.attribute.key;
        const i32 op = parameter.comparison_op;

        // The well-known keys ask about the session itself rather than about an attribute of it.
        if (key == key_bucket) {
            if (parameter.attribute.value_type != 3 ||
                !compare_ordered<std::string>(infos.bucket_id, parameter.attribute.as_string, op)) {
                return false;
            }
            continue;
        }
        if (key == key_empty_only) {
            if (infos.registered_players.size() > 1) {
                return false; // the host alone still counts as empty
            }
            continue;
        }
        if (key == key_nonempty_only) {
            if (infos.registered_players.size() <= 1) {
                return false;
            }
            continue;
        }
        if (key == key_min_slots) {
            if (!compare_ordered<i64>(static_cast<i64>(open_slots_of(infos)),
                                      parameter.attribute.as_int64,
                                      op == 0 ? 3 : op)) { // an exact-equal minimum means "at least"
                return false;
            }
            continue;
        }

        bool matched = false;
        for (std::size_t a = 0; a < infos.attributes.size(); a++) {
            if (infos.attributes[a].key != key) {
                continue;
            }
            if (!compare_attribute(infos.attributes[a], parameter.attribute, op)) {
                return false;
            }
            matched = true;
            break;
        }
        if (!matched) {
            return false; // the session does not carry the key at all
        }
    }
    return true;
}

bool sdk_sessions::on_session_search(const net_envelope& message) {
    byte_reader reader(message.payload.data(), message.payload.size());
    session_search query;
    if (!deserialize(reader, query) || !reader.at_end()) {
        return true;
    }
    session_search_response answer;
    answer.search_id = query.search_id;

    // The one place a different game is turned away. We answer regardless, though: a searcher
    // waits on every peer it asked, and an empty answer is what lets it stop waiting. We answer
    // only for sessions we host -- a copy of a session we merely joined is the host's to
    // advertise, not ours, or a searcher would see the same session from every member.
    if (message.game_id == settings_.product_id()) {
        std::map<std::string, session>::const_iterator it = sessions_.begin();
        std::size_t answer_bytes = 0;
        for (; it != sessions_.end(); ++it) {
            if (it->second.local_state == session::hosting &&
                session_matches(it->second.infos, query)) {
                byte_writer row;
                serialize(row, it->second.infos);
                if (answer_bytes + row.data().size() > max_search_answer_bytes) {
                    continue;
                }
                answer_bytes += row.data().size();
                answer.sessions.push_back(it->second.infos);
                if (answer.sessions.size() == query.max_results) {
                    break;
                }
            }
        }
    }
    global_tracer().record_search("sessions_request", message.source_id,
                                  answer.sessions.size());
    byte_writer writer;
    serialize(writer, answer);
    send_to(message.source_id, message_type::session_search_response, writer);
    return true;
}

bool sdk_sessions::on_session_search_response(const net_envelope& message) {
    byte_reader reader(message.payload.data(), message.payload.size());
    // Not our game's answer, so not ours to read.
    if (message.game_id != settings_.product_id()) {
        return true;
    }
    session_search_response answer;
    if (!deserialize(reader, answer) || !reader.at_end()) {
        return true;
    }
    std::map<frame_result*, void*>::iterator it = pending_finds_.begin();
    for (; it != pending_finds_.end(); ++it) {
        search_object* object = searches_.find(it->second);
        if (object == 0 || !object->searching || object->query.search_id != answer.search_id) {
            continue;
        }
        // Only a peer we actually asked can answer this search; an unsolicited response, with a
        // guessed search id, is ignored rather than allowed to plant results.
        if (object->awaiting.find(message.source_id) == object->awaiting.end()) {
            global_tracer().record_search("sessions_unexpected_response", message.source_id,
                                          answer.sessions.size(), true);
            continue;
        }
        global_tracer().record_search("sessions_response", message.source_id,
                                      answer.sessions.size());
        object->awaiting.erase(message.source_id);
        for (std::size_t s = 0; s < answer.sessions.size(); s++) {
            if (object->results.size() >= object->max_results) {
                break;
            }
            // Do not trust the responder to have filtered honestly: re-test each session
            // against our own query, so a peer cannot return one that does not match.
            if (session_matches(answer.sessions[s], object->query)) {
                object->results.push_back(answer.sessions[s]);
            }
        }
    }
    requests_.answer(answer.search_id, message.source_id, answer.sessions,
                     [&](const session_infos& infos, room_summary& room) {
        if (infos.owner_id != message.source_id || infos.session_id.empty() ||
            infos.session_id.size() > EOS_SESSIONMODIFICATION_MAX_SESSIONIDOVERRIDE_LENGTH ||
            !session_matches(infos, session_search())) {
            return false;
        }
        room.room_id = infos.session_id;
        room.owner_id = infos.owner_id;
        room.bucket_id = infos.bucket_id;
        room.permission_level = infos.permission_level;
        room.players = static_cast<u32>(infos.registered_players.size());
        room.max_players = infos.max_players;
        return true;
    });
    return true;
}

} // namespace eosr
