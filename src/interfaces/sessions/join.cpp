#include "interfaces/sessions.h"

#include <memory>
#include <utility>

#include "common/ids.h"
#include "core/callback_manager.h"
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

} // namespace eosr
