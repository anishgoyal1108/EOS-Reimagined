#include "interfaces/lobby.h"

#include <memory>
#include <utility>

#include "common/ids.h"
#include "core/callback_manager.h"
#include "core/ui_event_store.h"
#include "interfaces/lobby/shared.h"
#include "net/wire.h"

namespace eosr {

EOS_NotificationId sdk_lobby::add_notify_join_lobby_accepted(
    const EOS_Lobby_AddNotifyJoinLobbyAcceptedOptions* options, void* client_data,
    EOS_Lobby_OnJoinLobbyAcceptedCallback delegate) {
    if (options == 0 ||
        !version_ok(options->ApiVersion, EOS_LOBBY_ADDNOTIFYJOINLOBBYACCEPTED_API_LATEST) ||
        delegate == 0) {
        return EOS_INVALID_NOTIFICATIONID;
    }
    std::unique_ptr<frame_result> result(new frame_result());
    void* payload = result->create_callback(cb_notify_join_accepted,
                                            sizeof(EOS_Lobby_JoinLobbyAcceptedCallbackInfo),
                                            reinterpret_cast<completion_delegate>(delegate));
    EOS_Lobby_JoinLobbyAcceptedCallbackInfo* info =
        static_cast<EOS_Lobby_JoinLobbyAcceptedCallbackInfo*>(payload);
    info->ClientData = client_data;
    info->LocalUserId = 0;
    info->UiEventId = 0;
    return callbacks_.add_notification(this, std::move(result), "JoinLobbyAccepted");
}

bool sdk_lobby::fire_join_lobby_accepted(EOS_ProductUserId local_user, EOS_UI_EventId ui_event) {
    bool queued = false;
    std::vector<EOS_NotificationId> ids = callbacks_.notification_ids(this, cb_notify_join_accepted);
    for (std::size_t n = 0; n < ids.size(); n++) {
        std::unique_ptr<frame_result> note = callbacks_.clone_notification(this, ids[n]);
        if (!note) {
            continue;
        }
        EOS_Lobby_JoinLobbyAcceptedCallbackInfo* info =
            note->get_callback<EOS_Lobby_JoinLobbyAcceptedCallbackInfo>();
        info->LocalUserId = local_user;
        info->UiEventId = ui_event;
        queued = callbacks_.queue_notification(this, ids[n], std::move(note)) || queued;
    }
    return queued;
}

EOS_EResult sdk_lobby::copy_lobby_details_by_ui_event(
    const EOS_Lobby_CopyLobbyDetailsHandleByUiEventIdOptions* options, EOS_HLobbyDetails* out) {
    if (out == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    *out = 0;
    if (options == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (!version_ok(options->ApiVersion, EOS_LOBBY_COPYLOBBYDETAILSHANDLEBYUIEVENTID_API_LATEST)) {
        return EOS_EResult::EOS_IncompatibleVersion;
    }
    const ui_event_store::entry* event = ui_events_.find(options->UiEventId, ui_event_store::route_lobby);
    if (event == 0) {
        return EOS_EResult::EOS_NotFound;
    }
    // A snapshot handle, exactly like search_copy_result: the details follow the immutable snapshot
    // the event was accepted against, and a later JoinLobby with it meets the host over the mesh.
    std::unique_ptr<details_object> copy(new details_object());
    copy->infos = event->infos;
    copy->by_accept = true;
    *out = reinterpret_cast<EOS_HLobbyDetails>(details_.add(std::move(copy)));
    return EOS_EResult::EOS_Success;
}

u64 sdk_lobby::begin_join_accept(EOS_ProductUserId target_peer, EOS_ProductUserId local_user,
                                 const std::string& lobby_id) {
    if (target_peer == 0 || local_user == 0) {
        return 0;
    }
    const std::string search_id = std::to_string(next_search_id_++);
    const u64 id =
        requests_.begin_join(search_id, target_peer->id_str, local_user->id_str, lobby_id);
    if (id != 0) {
        send_accept_search(search_id, target_peer->id_str);
    }
    return id;
}

u64 sdk_lobby::begin_room_list(const std::set<std::string>& peers) {
    const std::string search_id = std::to_string(next_search_id_++);
    const u64 id = requests_.begin_list(search_id, peers);
    if (id != 0) {
        for (const std::string& peer : peers) {
            send_accept_search(search_id, peer);
        }
    }
    return id;
}

// A by-user search aimed at exactly that peer, so only the host can answer it.
void sdk_lobby::send_accept_search(const std::string& search_id, const std::string& peer) {
    lobby_search query;
    query.search_id = search_id;
    query.target_user_id = peer;
    query.by_accept = true;
    query.max_results = EOS_LOBBY_MAX_SEARCH_RESULTS;
    byte_writer writer;
    serialize(writer, query);
    send_to(peer, message_type::lobby_search, writer);
}

} // namespace eosr
