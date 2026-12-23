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
        }
        try {
            entry.owner->owner->cb_run_frame();
        } catch (...) {
            // Frame owners are internal producers, but they may dispatch router listeners or
            // synchronously reach the game's logging delegate. Preserve the same Tick invariant as
            // a throwing completion: release the active lease here, carry all callback work below,
            // restore ticking_, and only then rethrow the original C++ or structured exception.
            callback_exception = std::current_exception();
        }
        finish_owner_call(entry.owner);
        if (callback_exception) {
            break;
        }
    }
    return callback_exception;
}

void callback_manager::promote_priority_notifications_locked(
    std::size_t& notifications_remaining, std::size_t& priority_promotions_remaining,
    bool& defer_for_priority) {
    // A callback or concurrent producer may queue a barrier event after this Tick took
    // its snapshot. Admit only exact marked events, and at most one retention window,
    // so unrelated/reentrant traffic cannot turn an unbudgeted Tick into an infinite
    // drain. Any remainder stays marked for the next Tick.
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
                // The bounded current-pass allowance is exhausted. Carry callback work
                // too, so the exact marked event still precedes it on the next Tick.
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

void callback_manager::deliver_notification(managed_result& item, const owner_state_ptr& call_owner,
                                            bool live, std::exception_ptr& callback_exception) {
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
    release_retention(item);
    call_owner->owner->free_callback(*item.result);
    item.result.reset();
    finish_notification_call(item.notification);
    finish_owner_call(call_owner);
}

void callback_manager::deliver_callback(managed_result& item, const owner_state_ptr& call_owner,
                                        bool live, std::exception_ptr& callback_exception) {
    bool deliver = false;
    if (live) {
        deliver = item.result->callback_ok_timeout() && item.result->done();
        if (!deliver && item.result->callback_ok_timeout()) {
            deliver = call_owner->owner->run_callbacks(*item.result);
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
            // Tracing may synchronously reach the game's log callback, which may itself Release
            // the platform. Revalidate the owner epoch before crossing the final delegate
            // boundary. Keep tracing and revalidation in this guarded region too: a managed
            // logging delegate can unwind through either operation just like the result
            // delegate below, and the common cleanup after this block must still release the
            // result, retention charge, and active owner lease before Tick rethrows.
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
    if (item.result) {
        release_retention(item);
        call_owner->owner->free_callback(*item.result);
        item.result.reset();
    }
    finish_owner_call(call_owner);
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
        // Frame producers are already part of this snapshot. Per-event priority markers, rather
        // than a global preference bit, select their exact events below.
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
        managed_result item;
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

        // The result may be moved back into callbacks_to_run_ when it is not ready. Keep the
        // owner-generation lease separately so the reservation made above is always finished
        // exactly once even after managed_result's move constructor clears item.owner.
        const owner_state_ptr call_owner = item.owner;

        if (process_notification) {
            deliver_notification(item, call_owner, live, callback_exception);
            if (callback_exception) {
                break;
            }
            continue;
        }

        deliver_callback(item, call_owner, live, callback_exception);
        if (callback_exception) {
            break;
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

void callback_manager::tick() {
    std::vector<frame_registration> frames;
    std::chrono::milliseconds budget(0);
    bool prefer_notification = false;
    std::size_t priority_promotions_remaining = 0;
    {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (ticking_ || clearing_) {
            return;
        }
        ticking_ = true;
        frames = frames_to_run_;
        budget = max_tick_budget_;
        prefer_notification = next_delivery_is_notification_;
        priority_promotions_remaining = notification_retention_limit_;
        notification_priority_requested_ = false;
    }

    std::exception_ptr callback_exception = run_frame_owners(frames);

    deliver_queued(budget, prefer_notification, priority_promotions_remaining, callback_exception);

    std::vector<managed_result> discarded;
    {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        requeue_undelivered_locked(discarded);
        reserve_owner_calls_locked(discarded);
        next_delivery_is_notification_ = prefer_notification;
    }

    free_reserved_results(discarded);

    // A cleanup hook can enqueue work re-entrantly. Keep the manager in ticking mode until that
    // hook returns, then merge its work for exactly the next Tick before another Tick may enter.
    discarded.clear();
    {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        while (!callbacks_next_tick_.empty()) {
            managed_result item = std::move(callbacks_next_tick_.front());
            callbacks_next_tick_.pop_front();
            if (callbacks_live_locked(item.owner, item.generation)) {
                callbacks_to_run_.push_back(std::move(item));
            } else {
                discarded.push_back(std::move(item));
            }
        }
        reserve_owner_calls_locked(discarded);
    }
    free_reserved_results(discarded);

    {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        ticking_ = false;
    }
    if (callback_exception) {
        std::rethrow_exception(callback_exception);
    }
}

} // namespace eosr
