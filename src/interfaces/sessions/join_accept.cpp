#include "interfaces/sessions.h"

#include <memory>
#include <utility>

#include "common/ids.h"
#include "core/callback_manager.h"
#include "core/ui_event_store.h"
#include "interfaces/sessions/shared.h"
#include "net/wire.h"

namespace eosr {

EOS_NotificationId sdk_sessions::add_notify_join_session_accepted(
    const EOS_Sessions_AddNotifyJoinSessionAcceptedOptions* options, void* client_data,
    EOS_Sessions_OnJoinSessionAcceptedCallback delegate) {
    if (options == 0 || delegate == 0 ||
        !version_ok(options->ApiVersion, EOS_SESSIONS_ADDNOTIFYJOINSESSIONACCEPTED_API_LATEST)) {
        return EOS_INVALID_NOTIFICATIONID;
    }
    std::unique_ptr<frame_result> result(new frame_result());
    EOS_Sessions_JoinSessionAcceptedCallbackInfo* info =
        static_cast<EOS_Sessions_JoinSessionAcceptedCallbackInfo*>(result->create_callback(
            cb_notify_join_accepted, sizeof(EOS_Sessions_JoinSessionAcceptedCallbackInfo),
            reinterpret_cast<completion_delegate>(delegate)));
    info->ClientData = client_data;
    info->LocalUserId = 0;
    info->UiEventId = 0;
    return callbacks_.add_notification(this, std::move(result), "JoinSessionAccepted");
}

bool sdk_sessions::fire_join_session_accepted(EOS_ProductUserId local_user,
                                              EOS_UI_EventId ui_event) {
    bool queued = false;
    const std::vector<EOS_NotificationId> ids =
        callbacks_.notification_ids(this, cb_notify_join_accepted);
    for (std::size_t n = 0; n < ids.size(); n++) {
        std::unique_ptr<frame_result> note = callbacks_.clone_notification(this, ids[n]);
        if (!note) {
            continue;
        }
        EOS_Sessions_JoinSessionAcceptedCallbackInfo* info =
            note->get_callback<EOS_Sessions_JoinSessionAcceptedCallbackInfo>();
        info->LocalUserId = local_user;
        info->UiEventId = ui_event;
        queued = callbacks_.queue_notification(this, ids[n], std::move(note)) || queued;
    }
    return queued;
}

EOS_EResult sdk_sessions::copy_session_details_by_ui_event(
    const EOS_Sessions_CopySessionHandleByUiEventIdOptions* options, EOS_HSessionDetails* out) {
    if (out == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    *out = 0;
    if (options == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (!version_ok(options->ApiVersion, EOS_SESSIONS_COPYSESSIONHANDLEBYUIEVENTID_API_LATEST)) {
        return EOS_EResult::EOS_IncompatibleVersion;
    }
    const ui_event_store::entry* event =
        ui_events_.find(options->UiEventId, ui_event_store::route_session);
    if (event == 0) {
        return EOS_EResult::EOS_NotFound;
    }
    std::unique_ptr<details_object> copy(new details_object());
    copy->infos = event->session;
    *out = reinterpret_cast<EOS_HSessionDetails>(details_.add(std::move(copy)));
    return EOS_EResult::EOS_Success;
}

u64 sdk_sessions::begin_join_accept(EOS_ProductUserId target_peer, EOS_ProductUserId local_user,
                                    const std::string& session_id) {
    if (target_peer == 0 || local_user == 0) {
        return 0;
    }
    const std::string search_id = std::to_string(next_search_id_++);
    const u64 id =
        requests_.begin_join(search_id, target_peer->id_str, local_user->id_str, session_id);
    if (id != 0) {
        send_peer_search(search_id, target_peer->id_str);
    }
    return id;
}

u64 sdk_sessions::begin_room_list(const std::set<std::string>& peers) {
    const std::string search_id = std::to_string(next_search_id_++);
    const u64 id = requests_.begin_list(search_id, peers);
    if (id != 0) {
        for (const std::string& peer : peers) {
            send_peer_search(search_id, peer);
        }
    }
    return id;
}

void sdk_sessions::send_peer_search(const std::string& search_id, const std::string& peer) {
    session_search query;
    query.search_id = search_id;
    query.target_user_id = peer;
    query.max_results = EOS_SESSIONS_MAX_SEARCH_RESULTS;
    byte_writer writer;
    serialize(writer, query);
    send_to(peer, message_type::session_search, writer);
}

} // namespace eosr
