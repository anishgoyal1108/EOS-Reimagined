#include "core/ui_event_store.h"

#include "common/log.h"

namespace eosr {

ui_event_store::ui_event_store() : next_id_(1), next_revision_(1) {}

EOS_UI_EventId ui_event_store::mint(EOS_ProductUserId local_user, const lobby_infos& snapshot) {
    std::lock_guard<std::mutex> lock(mutex_);
    entry item;
    item.id = next_id_++;
    item.route = route_lobby;
    item.local_user = local_user;
    item.infos = snapshot;
    item.revision = next_revision_++;
    item.acknowledged = false;
    entries_[item.id] = item;
    return item.id;
}

const ui_event_store::entry* ui_event_store::find(EOS_UI_EventId id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (id == 0) {
        return 0;
    }
    std::map<EOS_UI_EventId, entry>::const_iterator it = entries_.find(id);
    // std::map node addresses are stable across other inserts/erases, and every caller runs on the
    // tick thread, so handing back the node pointer is safe until this same event is acknowledged.
    return (it != entries_.end()) ? &it->second : 0;
}

bool ui_event_store::acknowledge(EOS_UI_EventId id, EOS_EResult result) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (id == 0) {
        return false;
    }
    std::map<EOS_UI_EventId, entry>::iterator it = entries_.find(id);
    if (it == entries_.end()) {
        return false;
    }
    // The id is dropped but never reissued, so a second acknowledge of the same id finds nothing.
    log_info("ui_event_store: acknowledged event, result=" +
             std::to_string(static_cast<int>(result)));
    entries_.erase(it);
    return true;
}

void ui_event_store::clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    entries_.clear();
}

std::size_t ui_event_store::live_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return entries_.size();
}

} // namespace eosr
