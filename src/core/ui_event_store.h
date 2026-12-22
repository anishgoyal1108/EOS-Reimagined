#ifndef EOSR_CORE_UI_EVENT_STORE_H
#define EOSR_CORE_UI_EVENT_STORE_H

#include <map>
#include <mutex>

#include "eos_common.h"
#include "eos_ui_types.h"

#include "common/types.h"
#include "net/messages.h"

namespace eosr {

// The store of accepted UI join events, owned by the platform and shared with the
// interfaces that mint, read, and consume them. An event is minted when the local control broker
// accepts a companion's join, bound to one local user, one route, and an immutable snapshot of the
// target's room. The game reads the snapshot through Copy*ByUiEventId (which does not consume
// the event, because a game may inspect it more than once) and consumes it with
// EOS_UI_AcknowledgeEventId (which does).
//
// Ids come from one counter of the process, never 0 and never reused, so a stale id finds nothing.
// Spec: wiki/developers/internals/companion-client.qmd (UI-event lifecycle)
class ui_event_store {
public:
    enum route_kind { route_lobby = 1, route_session = 2, route_presence = 3 };

    // The oldest event goes when one more is minted: a game need not acknowledge any.
    static const std::size_t max_live_events = 16;

    struct entry {
        EOS_UI_EventId id;
        route_kind route;
        EOS_ProductUserId local_user;
        lobby_infos infos; // the immutable snapshot the join is accepted against
        session_infos session; // the same for route_session
        presence_info presence;
        u64 revision;
        bool acknowledged;
    };

    ui_event_store();

    ui_event_store(const ui_event_store&) = delete;
    ui_event_store& operator=(const ui_event_store&) = delete;

    // Mint a fresh, non-zero, never-reused event id bound to `local_user` and `snapshot`.
    EOS_UI_EventId mint(EOS_ProductUserId local_user, const lobby_infos& snapshot);
    EOS_UI_EventId mint(EOS_ProductUserId local_user, const session_infos& snapshot);
    EOS_UI_EventId mint(EOS_ProductUserId local_user, const presence_info& snapshot);

    // Null if `route` never minted it or it is acknowledged. Reading does not consume the event.
    const entry* find(EOS_UI_EventId id, route_kind route) const;

    // Consume the event, recording the game's join result. False if the id is unknown or already
    // consumed, which is what turns a second acknowledge into EOS_NotFound.
    bool acknowledge(EOS_UI_EventId id, EOS_EResult result);

    // Forget an event no listener heard of.
    void drop(EOS_UI_EventId id);

    // Drop every event; the platform calls this on release so a later platform never inherits one.
    void clear();

    std::size_t live_count() const;

private:
    EOS_UI_EventId add(entry& item);

    mutable std::mutex mutex_;
    std::map<EOS_UI_EventId, entry> entries_;
    u64 next_revision_;
};

} // namespace eosr

#endif
