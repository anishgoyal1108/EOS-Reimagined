#include "interfaces/lobby.h"

#include <memory>
#include <utility>

#include "common/ids.h"
#include "core/callback_manager.h"
#include "interfaces/lobby/shared.h"

namespace eosr {

// Fire a lobby-changed notification (the one a game re-reads its view on).
void fire_lobby_update(callback_manager& callbacks, i_run_callback* owner,
                       const std::string& lobby_id) {
    std::vector<EOS_NotificationId> ids = callbacks.notification_ids(owner, cb_notify_update);
    for (std::size_t n = 0; n < ids.size(); n++) {
        std::unique_ptr<frame_result> note = callbacks.clone_notification(owner, ids[n]);
        if (!note) {
            continue;
        }
        EOS_Lobby_LobbyUpdateReceivedCallbackInfo* info =
            note->get_callback<EOS_Lobby_LobbyUpdateReceivedCallbackInfo>();
        info->LobbyId = duplicate(lobby_id);
        callbacks.queue_notification(owner, ids[n], std::move(note));
    }
}

void fire_member_update(callback_manager& callbacks, i_run_callback* owner,
                        const std::string& lobby_id, const std::string& target) {
    std::vector<EOS_NotificationId> ids = callbacks.notification_ids(owner, cb_notify_member_update);
    for (std::size_t n = 0; n < ids.size(); n++) {
        std::unique_ptr<frame_result> note = callbacks.clone_notification(owner, ids[n]);
        if (!note) {
            continue;
        }
        EOS_Lobby_LobbyMemberUpdateReceivedCallbackInfo* info =
            note->get_callback<EOS_Lobby_LobbyMemberUpdateReceivedCallbackInfo>();
        info->LobbyId = duplicate(lobby_id);
        info->TargetUserId = id_registry::instance().get_product_user_id(target);
        callbacks.queue_notification(owner, ids[n], std::move(note));
    }
}

void fire_member_status(callback_manager& callbacks, i_run_callback* owner,
                        const std::string& lobby_id, const std::string& target,
                        EOS_ELobbyMemberStatus status,
                        bool prioritize_before_callbacks) {
    std::vector<EOS_NotificationId> ids = callbacks.notification_ids(owner, cb_notify_member_status);
    for (std::size_t n = 0; n < ids.size(); n++) {
        std::unique_ptr<frame_result> note = callbacks.clone_notification(owner, ids[n]);
        if (!note) {
            continue;
        }
        EOS_Lobby_LobbyMemberStatusReceivedCallbackInfo* info =
            note->get_callback<EOS_Lobby_LobbyMemberStatusReceivedCallbackInfo>();
        info->LobbyId = duplicate(lobby_id);
        info->TargetUserId =
            target.empty() ? 0 : id_registry::instance().get_product_user_id(target);
        info->CurrentStatus = status;
        callbacks.queue_notification(owner, ids[n], std::move(note),
                                     prioritize_before_callbacks);
    }
}

EOS_NotificationId sdk_lobby::add_notify_lobby_update_received(
    const EOS_Lobby_AddNotifyLobbyUpdateReceivedOptions* options, void* client_data,
    EOS_Lobby_OnLobbyUpdateReceivedCallback delegate) {
    if (options == 0 ||
        !version_ok(options->ApiVersion, EOS_LOBBY_ADDNOTIFYLOBBYUPDATERECEIVED_API_LATEST) ||
        delegate == 0) {
        return EOS_INVALID_NOTIFICATIONID;
    }
    std::unique_ptr<frame_result> result(new frame_result());
    void* payload = result->create_callback(cb_notify_update,
                                            sizeof(EOS_Lobby_LobbyUpdateReceivedCallbackInfo),
                                            reinterpret_cast<completion_delegate>(delegate));
    *static_cast<void**>(payload) = client_data;
    return callbacks_.add_notification(this, std::move(result), "LobbyUpdateReceived");
}

EOS_NotificationId sdk_lobby::add_notify_lobby_member_update_received(
    const EOS_Lobby_AddNotifyLobbyMemberUpdateReceivedOptions* options, void* client_data,
    EOS_Lobby_OnLobbyMemberUpdateReceivedCallback delegate) {
    if (options == 0 ||
        !version_ok(options->ApiVersion,
                    EOS_LOBBY_ADDNOTIFYLOBBYMEMBERUPDATERECEIVED_API_LATEST) ||
        delegate == 0) {
        return EOS_INVALID_NOTIFICATIONID;
    }
    std::unique_ptr<frame_result> result(new frame_result());
    void* payload = result->create_callback(cb_notify_member_update,
                                            sizeof(EOS_Lobby_LobbyMemberUpdateReceivedCallbackInfo),
                                            reinterpret_cast<completion_delegate>(delegate));
    *static_cast<void**>(payload) = client_data;
    return callbacks_.add_notification(this, std::move(result), "LobbyMemberUpdateReceived");
}

EOS_NotificationId sdk_lobby::add_notify_lobby_member_status_received(
    const EOS_Lobby_AddNotifyLobbyMemberStatusReceivedOptions* options, void* client_data,
    EOS_Lobby_OnLobbyMemberStatusReceivedCallback delegate) {
    if (options == 0 ||
        !version_ok(options->ApiVersion,
                    EOS_LOBBY_ADDNOTIFYLOBBYMEMBERSTATUSRECEIVED_API_LATEST) ||
        delegate == 0) {
        return EOS_INVALID_NOTIFICATIONID;
    }
    std::unique_ptr<frame_result> result(new frame_result());
    void* payload = result->create_callback(cb_notify_member_status,
                                            sizeof(EOS_Lobby_LobbyMemberStatusReceivedCallbackInfo),
                                            reinterpret_cast<completion_delegate>(delegate));
    *static_cast<void**>(payload) = client_data;
    return callbacks_.add_notification(this, std::move(result), "LobbyMemberStatusReceived");
}

void sdk_lobby::remove_notify(EOS_NotificationId id) {
    callbacks_.remove_notification(this, id);
}

EOS_NotificationId sdk_lobby::add_stub_notification(void* client_data, completion_delegate delegate,
                                                    std::size_t info_size, const char* event) {
    if (delegate == 0) {
        return EOS_INVALID_NOTIFICATIONID;
    }
    std::unique_ptr<frame_result> result(new frame_result());
    void* payload = result->create_callback(cb_notification, info_size, delegate);
    *static_cast<void**>(payload) = client_data;
    return callbacks_.add_notification(this, std::move(result), event);
}

void sdk_lobby::queue_stub_result(void* client_data, completion_delegate delegate,
                                  std::size_t info_size, EOS_EResult code) {
    if (delegate == 0) {
        return;
    }
    std::unique_ptr<frame_result> result(new frame_result());
    void* payload = result->create_callback(cb_stub, info_size, delegate);
    common_completion_prefix* prefix = static_cast<common_completion_prefix*>(payload);
    prefix->result_code = code;
    prefix->client_data = client_data;
    result->set_done(true);
    callbacks_.add_callback(this, std::move(result));
}

} // namespace eosr
