#ifndef EOSR_CORE_UI_EVENT_STORE_H
#define EOSR_CORE_UI_EVENT_STORE_H

#include <map>
#include <mutex>

#include "eos_common.h"
#include "eos_ui_types.h"

#include "common/types.h"
#include "net/messages.h"

namespace eosr {

// The process-unique store of accepted UI join events, owned by the platform and shared with the
// interfaces that mint, read, and consume them. An event is minted when the local control broker
// accepts a companion's join, bound to one local user, one route, and an immutable snapshot of the
// target's lobby state. The game reads the snapshot through Copy*ByUiEventId (which does not consume
// the event, because a game may inspect it more than once) and consumes it with
// EOS_UI_AcknowledgeEventId (which does).
//
// Event ids are minted from a single counter that starts at 1 and only ever increments, so a null id
// (0) is never issued and a released id is never reused during a platform lifetime -- a stale id and
// a double acknowledge both simply fail to find anything.
// Spec: wiki/developers/internals/companion-client.qmd (UI-event lifecycle)
class ui_event_store {
public:
    // The only route wired for this MVP; Presence and Sessions are deferred.
    enum route_kind { route_lobby = 1 };

    struct entry {
        EOS_UI_EventId id;
        route_kind route;
        EOS_ProductUserId local_user;
        lobby_infos infos; // the immutable snapshot the join is accepted against
        u64 revision;
        bool acknowledged;
    };

    ui_event_store();

    ui_event_store(const ui_event_store&) = delete;
    ui_event_store& operator=(const ui_event_store&) = delete;

    // Mint a fresh, non-zero, never-reused event id bound to `local_user` and `snapshot`.
    EOS_UI_EventId mint(EOS_ProductUserId local_user, const lobby_infos& snapshot);

    // The event behind `id`, or null if it was never minted or has been acknowledged. Reading does
    // not consume: the game may copy a details handle more than once before it joins.
    const entry* find(EOS_UI_EventId id) const;

    // Consume the event, recording the game's join result. False if the id is unknown or already
    // consumed, which is what turns a second acknowledge into EOS_NotFound.
    bool acknowledge(EOS_UI_EventId id, EOS_EResult result);

    // Drop every event; the platform calls this on release so a later platform never inherits one.
    void clear();

    std::size_t live_count() const;

private:
    mutable std::mutex mutex_;
    std::map<EOS_UI_EventId, entry> entries_;
    EOS_UI_EventId next_id_;   // starts at 1, only increments, never reused
    u64 next_revision_;
};

} // namespace eosr

#endif
