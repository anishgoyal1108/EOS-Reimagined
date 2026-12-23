#include "interfaces/sessions.h"

#include <memory>
#include <utility>

#include "common/ids.h"
#include "core/callback_manager.h"
#include "core/settings.h"
#include "interfaces/connect.h"
#include "interfaces/sessions/shared.h"
#include "net/wire.h"

namespace eosr {

void sdk_sessions::join_session(const EOS_Sessions_JoinSessionOptions* options, void* client_data,
                                EOS_Sessions_OnJoinSessionCallback delegate) {
    if (delegate == 0) {
        return;
    }
    details_object* found = (options != 0) ? details_.find(options->SessionHandle) : 0;
    if (options == 0 || !version_ok(options->ApiVersion, EOS_SESSIONS_JOINSESSION_API_LATEST) ||
        options->SessionName == 0 || options->SessionName[0] == '\0' || found == 0 ||
        !id_registry::instance().owns_product_user_id(options->LocalUserId)) {
        deliver(cb_join, sizeof(EOS_Sessions_JoinSessionCallbackInfo),
                reinterpret_cast<completion_delegate>(delegate), client_data,
                EOS_EResult::EOS_InvalidParameters);
        return;
    }
    if (find_by_name(options->SessionName) != 0) {
        deliver(cb_join, sizeof(EOS_Sessions_JoinSessionCallbackInfo),
                reinterpret_cast<completion_delegate>(delegate), client_data,
                EOS_EResult::EOS_Sessions_SessionAlreadyExists);
        return;
    }

    // A match already under way is only joinable if the host said so.
    const i32 state = found->infos.state;
    const bool in_progress = state == static_cast<i32>(EOS_EOnlineSessionState::EOS_OSS_InProgress);
    const bool pending = state == static_cast<i32>(EOS_EOnlineSessionState::EOS_OSS_Pending);
    if (!(pending || (in_progress && found->infos.allow_join_in_progress))) {
        deliver(cb_join, sizeof(EOS_Sessions_JoinSessionCallbackInfo),
                reinterpret_cast<completion_delegate>(delegate), client_data,
                EOS_EResult::EOS_Sessions_NotAllowed);
        return;
    }

    session joining;
    joining.infos = found->infos;
    joining.local_user = options->LocalUserId->id_str;
    joining.local_state = session::joining;
    // We do not decide whether we are in; the host does. The result stays open until it answers.
    // Retain that result before recording an optimistic session or sending the request, so callback
    // backpressure drops the entire newest operation rather than leaving a dangling pending key.
    session_join_request request;
    request.session_id = found->infos.session_id;
    byte_writer writer;
    serialize(writer, request);

    std::unique_ptr<frame_result> result(new frame_result());
    EOS_Sessions_JoinSessionCallbackInfo* info = static_cast<EOS_Sessions_JoinSessionCallbackInfo*>(
        result->create_callback(cb_join, sizeof(EOS_Sessions_JoinSessionCallbackInfo),
                                reinterpret_cast<completion_delegate>(delegate)));
    info->ResultCode = EOS_EResult::EOS_TimedOut; // stands until the host says otherwise
    info->ClientData = client_data;
    frame_result* raw = result.get();
    pending_join waiting;
    waiting.session_id = found->infos.session_id;
    waiting.deadline = std::chrono::steady_clock::now() + join_timeout;
    pending_joins_[raw] = waiting;
    if (!callbacks_.add_callback(this, std::move(result)) ||
        pending_joins_.find(raw) == pending_joins_.end()) {
        return;
    }

    sessions_[options->SessionName] = joining;
    send_to(found->infos.owner_id, message_type::session_join_request, writer);
}

bool sdk_sessions::on_session_join_request(const net_envelope& message) {
    byte_reader reader(message.payload.data(), message.payload.size());
    session_join_request request;
    if (!deserialize(reader, request) || !reader.at_end()) {
        return true;
    }
    session* entry = find_by_id(request.session_id);

    session_join_response answer;
    answer.session_id = request.session_id;
    answer.player_id = message.source_id;
    if (entry == 0 || entry->local_state != session::hosting) {
        answer.reason = static_cast<i32>(EOS_EResult::EOS_NotFound);
    } else if (!connect_.is_known_peer(message.source_id)) {
        // We will not seat a player we have never met.
        answer.reason = static_cast<i32>(EOS_EResult::EOS_Sessions_NotAllowed);
    } else if (contains(entry->infos.registered_players, message.source_id)) {
        answer.reason = static_cast<i32>(EOS_EResult::EOS_Success);
    } else if (entry->infos.permission_level ==
               static_cast<i32>(EOS_EOnlineSessionPermissionLevel::EOS_OSPF_InviteOnly)) {
        answer.reason = static_cast<i32>(EOS_EResult::EOS_Sessions_NotAllowed);
    } else if (entry->infos.registered_players.size() >= entry->infos.max_players) {
        answer.reason = static_cast<i32>(EOS_EResult::EOS_Sessions_TooManyPlayers);
    } else {
        entry->infos.registered_players.push_back(message.source_id);
        entry->infos.open_slots = open_slots_of(entry->infos);
        answer.reason = static_cast<i32>(EOS_EResult::EOS_Success);
    }

    byte_writer writer;
    serialize(writer, answer);
    // Everyone in the session hears the verdict, so they all learn who is in.
    send_to(message.source_id, message_type::session_join_response, writer);
    if (entry != 0 && answer.reason == static_cast<i32>(EOS_EResult::EOS_Success)) {
        send_to_members(*entry, message_type::session_join_response, writer, message.source_id);
        broadcast_session(*entry);
    }
    return true;
}

bool sdk_sessions::on_session_join_response(const net_envelope& message) {
    byte_reader reader(message.payload.data(), message.payload.size());
    session_join_response answer;
    if (!deserialize(reader, answer) || !reader.at_end()) {
        return true;
    }
    session* entry = find_by_id(answer.session_id);
    if (entry == 0) {
        return true;
    }
    // Only the host of a session pronounces on who is in it. A verdict from anyone else -- a
    // peer that does not own this session -- is a forgery, and is ignored rather than allowed
    // to erase the session or push a ghost onto its roster.
    if (message.source_id != entry->infos.owner_id) {
        return true;
    }
    const EOS_EResult code = static_cast<EOS_EResult>(answer.reason);

    // A verdict about someone else just updates our picture of who is in.
    if (answer.player_id != settings_.product_user_id()) {
        if (code == EOS_EResult::EOS_Success &&
            !contains(entry->infos.registered_players, answer.player_id)) {
            entry->infos.registered_players.push_back(answer.player_id);
            entry->infos.open_slots = open_slots_of(entry->infos);
        }
        return true;
    }

    // A verdict about us means something only while we are waiting on a join we started. An
    // unsolicited one -- about a session we host, or already joined -- is ignored, so it cannot
    // tear a live session out from under the game.
    bool waiting = false;
    std::map<frame_result*, pending_join>::iterator it = pending_joins_.begin();
    for (; it != pending_joins_.end(); ++it) {
        if (it->second.session_id != answer.session_id) {
            continue;
        }
        EOS_Sessions_JoinSessionCallbackInfo* info =
            it->first->get_callback<EOS_Sessions_JoinSessionCallbackInfo>();
        info->ResultCode = code;
        it->first->set_done(true);
        waiting = true;
        break;
    }
    if (!waiting) {
        return true;
    }
    if (code == EOS_EResult::EOS_Success) {
        entry->local_state = session::joined;
        if (!contains(entry->infos.registered_players, settings_.product_user_id())) {
            entry->infos.registered_players.push_back(settings_.product_user_id());
        }
        entry->infos.open_slots = open_slots_of(entry->infos);
    } else if (entry->local_state == session::joining) {
        // The host refused. Drop the session we optimistically recorded when we asked.
        std::map<std::string, session>::iterator dead = sessions_.begin();
        for (; dead != sessions_.end(); ++dead) {
            if (dead->second.infos.session_id == answer.session_id) {
                sessions_.erase(dead);
                break;
            }
        }
    }
    return true;
}

} // namespace eosr
