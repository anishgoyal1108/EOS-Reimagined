#ifndef EOSR_CORE_JOIN_REQUESTS_H
#define EOSR_CORE_JOIN_REQUESTS_H

#include <chrono>
#include <set>
#include <string>
#include <vector>

#include "eos_ui_types.h"

#include "common/ids.h"
#include "common/types.h"
#include "core/ui_event_store.h"

namespace eosr {

enum class join_outcome { waiting, accepted, no_room, room_full, no_answer, no_listener };

struct room_summary {
    std::string room_id;
    std::string owner_id;
    std::string bucket_id;
    u32 players = 0;
    u32 max_players = 0;
    i32 permission_level = 0;
    bool has_seats = true; // false for a join string
};

// What the companion asked one interface for: a join to raise in the game, or a list of rooms.
struct join_request {
    u64 id = 0;
    bool listing = false;
    std::string search_id;
    std::string local_user;
    std::string room_id; // the one room to join; empty takes any
    std::set<std::string> awaiting;
    std::chrono::steady_clock::time_point deadline;
    EOS_UI_EventId ui_event = 0;
    join_outcome outcome = join_outcome::waiting; // a list ends as accepted
    std::vector<room_summary> rooms;
};

// Lobby, Sessions and Presence each hold one of these; it is used on the tick thread only.
class join_requests {
public:
    static const std::size_t max_requests = 16;

    explicit join_requests(ui_event_store& events);

    // Zero when too many requests wait already.
    u64 begin_join(const std::string& search_id, const std::string& peer,
                   const std::string& local_user, const std::string& room_id);
    u64 begin_list(const std::string& search_id, const std::set<std::string>& peers);

    const join_request* find(u64 id) const;
    // Forgets a request, and its event if the game has not been told of it.
    void drop(u64 id);
    void clear() { requests_.clear(); }

    void peer_gone(const std::string& peer);

    // `summarize` returns false for a row the peer had no right to send.
    template <class row, class summarize_fn>
    void answer(const std::string& search_id, const std::string& peer,
                const std::vector<row>& rows, summarize_fn summarize) {
        join_request* request = take_answer(search_id, peer);
        if (request == 0) {
            return;
        }
        const row* found = 0;
        bool full = false;
        for (std::size_t i = 0; i < rows.size() && found == 0; i++) {
            room_summary room;
            if (!summarize(rows[i], room) ||
                (!request->room_id.empty() && request->room_id != room.room_id)) {
                continue;
            }
            if (request->listing) {
                request->rooms.push_back(room);
            } else if (room.has_seats && room.players >= room.max_players) {
                full = true;
            } else {
                found = &rows[i];
            }
        }
        if (request->listing) {
            if (request->awaiting.empty()) {
                request->outcome = join_outcome::accepted;
            }
        } else if (found != 0) {
            request->ui_event = events_.mint(
                id_registry::instance().get_product_user_id(request->local_user), *found);
        } else {
            request->outcome = full ? join_outcome::room_full : join_outcome::no_room;
        }
    }

    // Once a frame. `fire(local_user, event)` returns whether any listener was notified.
    template <class fire_fn>
    void run_frame(fire_fn fire) {
        expire(std::chrono::steady_clock::now());
        for (std::size_t i = 0; i < requests_.size(); i++) {
            join_request& request = requests_[i];
            if (request.outcome != join_outcome::waiting || request.ui_event == 0) {
                continue;
            }
            if (fire(id_registry::instance().get_product_user_id(request.local_user),
                     request.ui_event)) {
                request.outcome = join_outcome::accepted;
            } else {
                events_.drop(request.ui_event);
                request.outcome = join_outcome::no_listener;
            }
        }
    }

private:
    join_request* add(const std::string& search_id);
    join_request* take_answer(const std::string& search_id, const std::string& peer);
    void expire(std::chrono::steady_clock::time_point now);

    ui_event_store& events_;
    std::vector<join_request> requests_;
    u64 next_id_;
};

} // namespace eosr

#endif
