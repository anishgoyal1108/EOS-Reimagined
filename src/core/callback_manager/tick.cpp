#include "core/callback_manager.h"

#include <exception>
#include <utility>

#include "common/eos_names.h"
#include "core/runtime.h"
#include "core/tracer.h"

namespace eosr {

void callback_manager::set_max_tick_budget(std::chrono::milliseconds budget) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    max_tick_budget_ = budget;
}

void callback_manager::record_callback_for(const frame_result& result) {
    tracer& trace = global_tracer();
    if (!trace.enabled() || result.trace_fn().empty() || !result.has_payload()) {
        return;
    }
    const callback_info_head* head = result.get_callback<callback_info_head>();
    trace_result_code code;
    code.code = static_cast<i32>(head->ResultCode);
    code.name = result_name(head->ResultCode);
    trace.record_callback(result.trace_fn(), result.trace_corr(), code,
                          result.trace_payload());
}

std::exception_ptr callback_manager::run_frame_owners(
    const std::vector<frame_registration>& frames) {
    std::exception_ptr callback_exception;
    for (std::size_t i = 0; i < frames.size(); ++i) {
        frame_registration entry = frames[i];
        {
            std::lock_guard<std::recursive_mutex> lock(mutex_);
            if (!frame_live_locked(entry.owner, entry.generation)) {
                continue;
            }
            reserve_owner_call_locked(entry.owner);
            calling_owner_ = entry.owner;
        }
        try {
            entry.owner->owner->cb_run_frame();
        } catch (...) {
            // An owner can reach the game's log delegate, which may throw; Tick cleans up, then rethrows.
            callback_exception = std::current_exception();
        }
        finish_owner_call(entry.owner);
        calling_owner_.reset();
        if (callback_exception) {
            break;
        }
    }
    return callback_exception;
}

void callback_manager::promote_priority_notifications_locked(
    std::size_t& notifications_remaining, std::size_t& priority_promotions_remaining,
    bool& defer_for_priority) {
    // Only marked events, and one retention window of them at most, so an unbudgeted Tick still ends.
    std::deque<managed_result>::iterator queued = queued_notifications_.begin();
    while (queued != queued_notifications_.end() &&
           priority_promotions_remaining != 0) {
        if (!queued->priority_notification) {
            ++queued;
            continue;
        }
        notifications_in_flight_.push_back(std::move(*queued));
        queued = queued_notifications_.erase(queued);
        ++notifications_remaining;
        --priority_promotions_remaining;
    }
    notification_priority_requested_ = false;
    if (priority_promotions_remaining == 0) {
        for (std::deque<managed_result>::const_iterator deferred =
                 queued_notifications_.begin();
             deferred != queued_notifications_.end(); ++deferred) {
            if (deferred->priority_notification) {
                // The allowance is used up; callbacks wait too, so the marked event still comes before them.
                defer_for_priority = true;
                break;
            }
        }
    }
}

bool callback_manager::take_next_locked(
    std::size_t& callbacks_remaining, std::size_t& notifications_remaining,
    bool& prefer_notification, bool& process_notification, managed_result& item, bool& live) {
    std::deque<managed_result>::iterator priority_notification =
        notifications_in_flight_.end();
    for (std::deque<managed_result>::iterator queued =
             notifications_in_flight_.begin();
         queued != notifications_in_flight_.end(); ++queued) {
        if (queued->priority_notification) {
            priority_notification = queued;
            break;
        }
    }
    const bool has_priority_notification =
        priority_notification != notifications_in_flight_.end();
    process_notification = notifications_remaining != 0 &&
        (has_priority_notification || callbacks_remaining == 0 ||
         prefer_notification);
    if (process_notification) {
        if (notifications_in_flight_.empty()) {
            notifications_remaining = 0;
            return false;
        }
        if (has_priority_notification) {
            item = std::move(*priority_notification);
            notifications_in_flight_.erase(priority_notification);
        } else {
            item = std::move(notifications_in_flight_.front());
            notifications_in_flight_.pop_front();
        }
        --notifications_remaining;
        prefer_notification = false;
        if (item.owner && item.result) {
            reserve_owner_call_locked(item.owner);
            reserve_notification_call_locked(item.notification);
            live = callbacks_live_locked(item.owner, item.generation) &&
                   item.notification && item.notification->live;
        }
    } else {
        if (callbacks_in_flight_.empty()) {
            callbacks_remaining = 0;
            return false;
        }
        item = std::move(callbacks_in_flight_.front());
        callbacks_in_flight_.pop_front();
        --callbacks_remaining;
        prefer_notification = true;
        if (item.owner && item.result) {
            reserve_owner_call_locked(item.owner);
            live = callbacks_live_locked(item.owner, item.generation);
        }
    }
    return true;
}

void callback_manager::finish_delivery() {
    if (delivering_.result) {
        release_retention(delivering_);
        calling_owner_->owner->free_callback(*delivering_.result);
        delivering_.result.reset();
    }
    finish_notification_call(delivering_.notification);
    finish_owner_call(calling_owner_);
    delivering_ = managed_result();
    calling_owner_.reset();
}

void callback_manager::deliver_notification(managed_result& item, bool live,
                                            std::exception_ptr& callback_exception) {
    if (live) {
        try {
            platform_external_callback_scope external_callback;
            if (external_callback.admitted()) {
                item.result->fire();
            }
        } catch (...) {
            callback_exception = std::current_exception();
        }
    }
    finish_delivery();
}

void callback_manager::deliver_callback(managed_result& item, bool live,
                                        std::exception_ptr& callback_exception) {
    bool deliver = false;
    if (live) {
        deliver = item.result->callback_ok_timeout() && item.result->done();
        if (!deliver && item.result->callback_ok_timeout()) {
            deliver = calling_owner_->owner->run_callbacks(*item.result);
        }
    }

    bool still_live = false;
    try {
        {
            std::lock_guard<std::recursive_mutex> lock(mutex_);
            still_live = callbacks_live_locked(item.owner, item.generation);
        }

        if (deliver && still_live) {
            record_callback_for(*item.result);
            // The game's log callback may have released the platform, so the owner is checked again.
            {
                std::lock_guard<std::recursive_mutex> lock(mutex_);
                still_live = callbacks_live_locked(item.owner, item.generation);
            }
            if (still_live) {
                platform_external_callback_scope external_callback;
                if (external_callback.admitted()) {
                    item.result->fire();
                }
            }
        }
        if (!deliver && still_live) {
            std::lock_guard<std::recursive_mutex> lock(mutex_);
            if (callbacks_live_locked(item.owner, item.generation)) {
                callbacks_to_run_.push_back(std::move(item));
            }
        }
    } catch (...) {
        callback_exception = std::current_exception();
    }
    finish_delivery();
}

void callback_manager::deliver_queued(std::chrono::milliseconds budget, bool& prefer_notification,
                                      std::size_t priority_promotions_remaining,
                                      std::exception_ptr& callback_exception) {
    std::size_t callbacks_remaining = 0;
    std::size_t notifications_remaining = 0;
    {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        callbacks_in_flight_.swap(callbacks_to_run_);
        notifications_in_flight_.swap(queued_notifications_);
        callbacks_remaining = callbacks_in_flight_.size();
        notifications_remaining = notifications_in_flight_.size();
        // The frame producers' events are in this snapshot; from here the marker on each event decides.
        notification_priority_requested_ = false;
    }

    const std::chrono::steady_clock::time_point deadline =
        std::chrono::steady_clock::now() + budget;
    const bool budgeted = budget.count() > 0;
    bool processed_any = false;

    while (!callback_exception &&
           (callbacks_remaining != 0 || notifications_remaining != 0)) {
        if (processed_any && budgeted && std::chrono::steady_clock::now() >= deadline) {
            break;
        }

        bool process_notification = false;
        bool defer_for_priority = false;
        managed_result& item = delivering_;
        bool live = false;
        {
            std::lock_guard<std::recursive_mutex> lock(mutex_);
            if (notification_priority_requested_) {
                promote_priority_notifications_locked(notifications_remaining,
                                                      priority_promotions_remaining,
                                                      defer_for_priority);
            }
            if (!defer_for_priority) {
                if (!take_next_locked(callbacks_remaining, notifications_remaining,
                                      prefer_notification, process_notification, item, live)) {
                    continue;
                }
            }
        }
        if (defer_for_priority) {
            break;
        }
        processed_any = true;

        if (!item.owner || !item.result) {
            continue;
        }

        // Moving `item` back into the queue clears item.owner, but its reservation must still be finished.
        calling_owner_ = item.owner;

        if (process_notification) {
            deliver_notification(item, live, callback_exception);
        } else {
            deliver_callback(item, live, callback_exception);
        }
    }
}

void callback_manager::merge_next_tick_locked(std::vector<managed_result>& discarded) {
    while (!callbacks_next_tick_.empty()) {
        managed_result item = std::move(callbacks_next_tick_.front());
        callbacks_next_tick_.pop_front();
        if (callbacks_live_locked(item.owner, item.generation)) {
            callbacks_to_run_.push_back(std::move(item));
        } else {
            discarded.push_back(std::move(item));
        }
    }
}

void callback_manager::requeue_undelivered_locked(std::vector<managed_result>& discarded) {
    std::deque<managed_result> callback_carry;
    while (!callbacks_in_flight_.empty()) {
        callback_carry.push_back(std::move(callbacks_in_flight_.front()));
        callbacks_in_flight_.pop_front();
    }
    while (!callbacks_to_run_.empty()) {
        callback_carry.push_back(std::move(callbacks_to_run_.front()));
        callbacks_to_run_.pop_front();
    }
    callbacks_to_run_.swap(callback_carry);

    std::deque<managed_result> notification_carry;
    while (!notifications_in_flight_.empty()) {
        notification_carry.push_back(std::move(notifications_in_flight_.front()));
        notifications_in_flight_.pop_front();
    }
    while (!queued_notifications_.empty()) {
        notification_carry.push_back(std::move(queued_notifications_.front()));
        queued_notifications_.pop_front();
    }
    queued_notifications_.swap(notification_carry);

    merge_next_tick_locked(discarded);
}

void callback_manager::finish_tick() {
    std::vector<managed_result> discarded;
    {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        requeue_undelivered_locked(discarded);
        reserve_owner_calls_locked(discarded);
    }

    free_reserved_results(discarded);

    // A cleanup hook can queue work; it is merged for the next Tick while ticking_ still holds off another.
    discarded.clear();
    {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        merge_next_tick_locked(discarded);
        reserve_owner_calls_locked(discarded);
    }
    free_reserved_results(discarded);

    std::lock_guard<std::recursive_mutex> lock(mutex_);
    ticking_ = false;
}

std::string callback_manager::finish_abandoned_tick() {
    {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (!ticking_) {
            return std::string();
        }
    }
    std::string handler;
    if (delivering_.result) {
        const std::string& event = delivering_.result->notification_event();
        const std::string& function = delivering_.result->trace_fn();
        handler = !event.empty() ? event : !function.empty() ? function : "completion";
    }
    finish_delivery();
    finish_tick();
    return handler;
}

void callback_manager::tick() {
    std::vector<frame_registration> frames;
    std::chrono::milliseconds budget(0);
    std::size_t priority_promotions_remaining = 0;
    {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (ticking_ || clearing_) {
            return;
        }
        ticking_ = true;
        frames = frames_to_run_;
        budget = max_tick_budget_;
        priority_promotions_remaining = notification_retention_limit_;
        notification_priority_requested_ = false;
    }

    std::exception_ptr callback_exception = run_frame_owners(frames);

    deliver_queued(budget, next_delivery_is_notification_, priority_promotions_remaining,
                   callback_exception);
    finish_tick();
    if (callback_exception) {
        std::rethrow_exception(callback_exception);
    }
}

} // namespace eosr
