#include "core/callback_manager.h"

#include <atomic>
#include <utility>

#include "core/callback_manager/shared.h"
#include "core/runtime.h"
#include "core/tracer.h"

namespace eosr {

namespace {

std::atomic<u64> next_notification_trace_token(1);

} // namespace

EOS_NotificationId callback_manager::add_notification(
    i_run_callback* owner, std::unique_ptr<frame_result> result, const char* event) {
    if (owner == 0 || !result) {
        return EOS_INVALID_NOTIFICATIONID;
    }

    const std::string event_name = event != 0 ? event : std::string();
    const std::string token = std::to_string(next_notification_trace_token.fetch_add(1));
    result->set_notification_trace(event_name, token);

    EOS_NotificationId id = EOS_INVALID_NOTIFICATIONID;
    std::vector<managed_result> discarded;
    {
        std::unique_lock<std::recursive_mutex> lock(mutex_);
        // A refused registration must not add an owner: hostile callers could grow owners_ without end.
        owner_state_ptr state =
            live_notification_registrations_ < notification_registration_limit_
                ? wait_for_callback_slot_locked(lock, owner)
                : current_state_locked(owner);
        if (state &&
            live_notification_registrations_ < notification_registration_limit_) {
            state->callbacks_registered = true;
            std::map<EOS_NotificationId, notification_registration>& registrations =
                notifications_[owner];
            do {
                id = next_notification_id_++;
                if (next_notification_id_ == EOS_INVALID_NOTIFICATIONID) {
                    next_notification_id_ = first_notification_id;
                }
            } while (id == EOS_INVALID_NOTIFICATIONID || registrations.count(id) != 0);

            notification_state_ptr notification(new notification_state(state));
            registrations.insert(std::make_pair(
                id, notification_registration(state, state->callback_generation,
                                              notification, std::move(result))));
            ++live_notification_registrations_;
        } else {
            owner_state_ptr current = current_state_locked(owner);
            if (current) {
                discarded.push_back(managed_result(
                    current, current->callback_generation, EOS_INVALID_NOTIFICATIONID,
                    notification_state_ptr(), std::move(result)));
                reserve_owner_calls_locked(discarded);
            }
        }
    }

    if (!discarded.empty()) {
        free_reserved_results(discarded);
    } else if (id == EOS_INVALID_NOTIFICATIONID) {
        free_rejected_result(owner, std::move(result));
    }
    if (id != EOS_INVALID_NOTIFICATIONID) {
        global_tracer().record_notify(event_name, "register", token,
                                      std::vector<trace_field>());
    }
    return id;
}

void callback_manager::remove_notification(i_run_callback* owner, EOS_NotificationId id) {
    std::vector<managed_result> discarded;
    notification_state_ptr removed_state;
    std::string event;
    std::string token;
    bool running = false;
    {
        std::unique_lock<std::recursive_mutex> lock(mutex_);
        while (clearing_) {
            if (owner_active_on_this_thread(owner)) {
                return;
            }
            clear_finished_.wait(lock);
        }
        owner_state_ptr state = current_state_locked(owner);
        std::map<i_run_callback*, std::map<EOS_NotificationId,
            notification_registration> >::iterator registrations = notifications_.find(owner);
        if (!state || registrations == notifications_.end()) {
            return;
        }
        std::map<EOS_NotificationId, notification_registration>::iterator found =
            registrations->second.find(id);
        if (found == registrations->second.end() || found->second.owner != state ||
            found->second.generation != state->callback_generation) {
            return;
        }

        removed_state = found->second.state;
        if (found->second.result) {
            event = found->second.result->notification_event();
            token = found->second.result->notification_token();
        }
        removed_state->live = false;
        discarded.push_back(managed_result(
            state, found->second.generation, id, removed_state,
            std::move(found->second.result)));
        registrations->second.erase(found);
        if (live_notification_registrations_ != 0) {
            --live_notification_registrations_;
        }
        if (registrations->second.empty()) {
            notifications_.erase(registrations);
        }
        remove_results_for_owner_locked(
            queued_notifications_, state, discarded, id, state->callback_generation);
        remove_results_for_owner_locked(
            notifications_in_flight_, state, discarded, id, state->callback_generation);
        running = removed_state->active_calls > notification_calls_on_this_thread(removed_state);
        reserve_owner_calls_locked(discarded);
    }
    free_reserved_results(discarded);
    if (!token.empty()) {
        global_tracer().record_notify(event, "remove", token,
                                      std::vector<trace_field>());
    }
    if (running) {
        // The handler on the other thread needs the gate for its own calls and to return.
        platform_wait_outside_gate([this, removed_state]() {
            std::unique_lock<std::recursive_mutex> lock(mutex_);
            wait_until_notification_idle_locked(lock, removed_state);
        });
    }
}

void callback_manager::remove_all_notifications(i_run_callback* owner) {
    std::vector<managed_result> discarded;
    std::vector<notification_state_ptr> removed_states;
    {
        std::unique_lock<std::recursive_mutex> lock(mutex_);
        while (clearing_) {
            if (owner_active_on_this_thread(owner)) {
                return;
            }
            clear_finished_.wait(lock);
        }
        owner_state_ptr state = current_state_locked(owner);
        std::map<i_run_callback*, std::map<EOS_NotificationId,
            notification_registration> >::iterator registrations = notifications_.find(owner);
        if (!state || registrations == notifications_.end()) {
            return;
        }

        std::map<EOS_NotificationId, notification_registration>::iterator it =
            registrations->second.begin();
        while (it != registrations->second.end()) {
            if (it->second.owner == state &&
                it->second.generation == state->callback_generation) {
                it->second.state->live = false;
                removed_states.push_back(it->second.state);
                discarded.push_back(managed_result(
                    state, it->second.generation, it->first, it->second.state,
                    std::move(it->second.result)));
                registrations->second.erase(it++);
                if (live_notification_registrations_ != 0) {
                    --live_notification_registrations_;
                }
            } else {
                ++it;
            }
        }
        if (registrations->second.empty()) {
            notifications_.erase(registrations);
        }
        remove_results_for_owner_locked(
            queued_notifications_, state, discarded, EOS_INVALID_NOTIFICATIONID,
            state->callback_generation);
        remove_results_for_owner_locked(
            notifications_in_flight_, state, discarded, EOS_INVALID_NOTIFICATIONID,
            state->callback_generation);
        for (std::size_t i = 0; i < removed_states.size(); ++i) {
            wait_until_notification_idle_locked(lock, removed_states[i]);
        }
        reserve_owner_calls_locked(discarded);
    }
    free_reserved_results(discarded);
}

std::vector<EOS_NotificationId> callback_manager::notification_ids(
    i_run_callback* owner, callback_type_id type_id) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<EOS_NotificationId> out;
    owner_state_ptr state = current_state_locked(owner);
    std::map<i_run_callback*, std::map<EOS_NotificationId,
        notification_registration> >::iterator registrations = notifications_.find(owner);
    if (!state || registrations == notifications_.end()) {
        return out;
    }
    std::map<EOS_NotificationId, notification_registration>::iterator it =
        registrations->second.begin();
    for (; it != registrations->second.end(); ++it) {
        if (it->second.owner == state && it->second.state->live &&
            it->second.generation == state->callback_generation && it->second.result &&
            it->second.result->type_id() == type_id) {
            out.push_back(it->first);
        }
    }
    return out;
}

std::unique_ptr<frame_result> callback_manager::clone_notification(
    i_run_callback* owner, EOS_NotificationId id) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    owner_state_ptr state = current_state_locked(owner);
    std::map<i_run_callback*, std::map<EOS_NotificationId,
        notification_registration> >::iterator registrations = notifications_.find(owner);
    if (!state || registrations == notifications_.end()) {
        return std::unique_ptr<frame_result>();
    }
    std::map<EOS_NotificationId, notification_registration>::iterator found =
        registrations->second.find(id);
    if (found == registrations->second.end() || found->second.owner != state ||
        !found->second.state->live ||
        found->second.generation != state->callback_generation || !found->second.result) {
        return std::unique_ptr<frame_result>();
    }
    return std::unique_ptr<frame_result>(new frame_result(*found->second.result));
}

std::string callback_manager::notification_trace_token(EOS_NotificationId id) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::map<i_run_callback*, std::map<EOS_NotificationId,
        notification_registration> >::iterator owner = notifications_.begin();
    for (; owner != notifications_.end(); ++owner) {
        std::map<EOS_NotificationId, notification_registration>::iterator note =
            owner->second.find(id);
        if (note != owner->second.end() && note->second.state && note->second.state->live &&
            note->second.result) {
            return note->second.result->notification_token();
        }
    }
    return std::string();
}

bool callback_manager::queue_notification(i_run_callback* owner, EOS_NotificationId id,
                                           std::unique_ptr<frame_result> result,
                                           bool prioritize_before_callbacks) {
    if (owner == 0 || id == EOS_INVALID_NOTIFICATIONID || !result) {
        return false;
    }
    std::vector<managed_result> discarded;
    {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        owner_state_ptr state = current_state_locked(owner);
        std::map<i_run_callback*, std::map<EOS_NotificationId,
            notification_registration> >::iterator registrations = notifications_.find(owner);
        if (!clearing_ && state && registrations != notifications_.end()) {
            std::map<EOS_NotificationId, notification_registration>::iterator found =
                registrations->second.find(id);
            if (found != registrations->second.end() && found->second.owner == state &&
                found->second.state->live &&
                callbacks_live_locked(state, found->second.generation) &&
                retained_notifications_ < notification_retention_limit_) {
                managed_result queued(
                    state, found->second.generation, id, found->second.state,
                    std::move(result), retention_kind::notification);
                // Follow-up work queued by a notification's delegate gets no priority, so every Tick ends.
                queued.priority_notification =
                    prioritize_before_callbacks &&
                    !any_notification_active_on_this_thread();
                const bool wake_active_tick = queued.priority_notification && ticking_;
                queued_notifications_.push_back(std::move(queued));
                ++retained_notifications_;
                if (wake_active_tick) {
                    notification_priority_requested_ = true;
                }
                return true;
            }
        }
        if (state) {
            discarded.push_back(managed_result(
                state, state->callback_generation, id, notification_state_ptr(),
                std::move(result)));
            reserve_owner_calls_locked(discarded);
        }
    }
    if (!discarded.empty()) {
        free_reserved_results(discarded);
    } else {
        free_rejected_result(owner, std::move(result));
    }
    return false;
}

} // namespace eosr
