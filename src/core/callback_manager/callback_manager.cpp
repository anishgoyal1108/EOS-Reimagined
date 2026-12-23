#include "core/callback_manager.h"

#include <algorithm>
#include <atomic>
#include <exception>
#include <utility>

#include "common/eos_names.h"
#include "core/runtime.h"
#include "core/tracer.h"

namespace eosr {

namespace {

const EOS_NotificationId first_notification_id = 1;
const std::size_t production_callback_retention_limit = 4096;
const std::size_t production_notification_retention_limit = 4096;
const std::size_t production_notification_registration_limit = 4096;
std::atomic<u64> next_notification_trace_token(1);

struct active_call {
    const callback_manager* manager;
    const void* state;
    i_run_callback* owner;
    active_call* next;
};

// Plain pointers: a thread_local with a destructor keeps the library loaded until its thread ends.
thread_local active_call* active_owner_calls = 0;
thread_local active_call* active_notification_calls = 0;

void mark_active_call(active_call*& calls, const callback_manager* manager, const void* state,
                      i_run_callback* owner) {
    active_call* call = new active_call();
    call->manager = manager;
    call->state = state;
    call->owner = owner;
    call->next = calls;
    calls = call;
}

void unmark_active_call(active_call*& calls, const callback_manager* manager, const void* state) {
    for (active_call** link = &calls; *link != 0; link = &(*link)->next) {
        active_call* call = *link;
        if (call->manager == manager && call->state == state) {
            *link = call->next;
            delete call;
            return;
        }
    }
}

std::size_t count_active_calls(const active_call* calls, const callback_manager* manager,
                               const void* state) {
    std::size_t count = 0;
    for (const active_call* call = calls; call != 0; call = call->next) {
        if (call->manager == manager && call->state == state) {
            ++count;
        }
    }
    return count;
}

std::uint64_t next_generation(std::uint64_t value) {
    ++value;
    return value == 0 ? 1 : value;
}

} // namespace

callback_manager::frame_registration::frame_registration()
    : generation(0) {
}

callback_manager::frame_registration::frame_registration(
    const owner_state_ptr& owner_value, std::uint64_t generation_value)
    : owner(owner_value), generation(generation_value) {
}

callback_manager::managed_result::managed_result()
    : generation(0), notification_id(EOS_INVALID_NOTIFICATIONID),
      retention(retention_kind::none), priority_notification(false) {
}

callback_manager::managed_result::managed_result(
    const owner_state_ptr& owner_value, std::uint64_t generation_value,
    EOS_NotificationId id_value, const notification_state_ptr& notification_value,
    std::unique_ptr<frame_result> result_value, retention_kind retention_value)
    : owner(owner_value), generation(generation_value), notification_id(id_value),
      notification(notification_value), result(std::move(result_value)),
      retention(retention_value), priority_notification(false) {
}

callback_manager::managed_result::managed_result(managed_result&& other)
    : owner(std::move(other.owner)), generation(other.generation),
      notification_id(other.notification_id),
      notification(std::move(other.notification)), result(std::move(other.result)),
      retention(other.retention), priority_notification(other.priority_notification) {
    other.retention = retention_kind::none;
    other.priority_notification = false;
}

callback_manager::managed_result& callback_manager::managed_result::operator=(
    managed_result&& other) {
    if (this != &other) {
        owner = std::move(other.owner);
        generation = other.generation;
        notification_id = other.notification_id;
        notification = std::move(other.notification);
        result = std::move(other.result);
        retention = other.retention;
        priority_notification = other.priority_notification;
        other.retention = retention_kind::none;
        other.priority_notification = false;
    }
    return *this;
}

callback_manager::notification_registration::notification_registration()
    : generation(0) {
}

callback_manager::notification_registration::notification_registration(
    const owner_state_ptr& owner_value, std::uint64_t generation_value,
    const notification_state_ptr& state_value,
    std::unique_ptr<frame_result> result_value)
    : owner(owner_value), generation(generation_value), state(state_value),
      result(std::move(result_value)) {
}

callback_manager::notification_registration::notification_registration(
    notification_registration&& other)
    : owner(std::move(other.owner)), generation(other.generation),
      state(std::move(other.state)), result(std::move(other.result)) {
}

callback_manager::notification_registration&
callback_manager::notification_registration::operator=(notification_registration&& other) {
    if (this != &other) {
        owner = std::move(other.owner);
        generation = other.generation;
        state = std::move(other.state);
        result = std::move(other.result);
    }
    return *this;
}

callback_manager::callback_manager()
    : max_tick_budget_(0),
      callback_retention_limit_(production_callback_retention_limit),
      notification_retention_limit_(production_notification_retention_limit),
      notification_registration_limit_(production_notification_registration_limit),
      retained_callbacks_(0), retained_notifications_(0),
      live_notification_registrations_(0),
      next_notification_id_(first_notification_id),
      next_delivery_is_notification_(false), notification_priority_requested_(false),
      ticking_(false), clearing_(false) {
}

std::size_t callback_manager::default_callback_retention_limit() {
    return production_callback_retention_limit;
}

std::size_t callback_manager::default_notification_retention_limit() {
    return production_notification_retention_limit;
}

std::size_t callback_manager::default_notification_registration_limit() {
    return production_notification_registration_limit;
}

callback_manager::owner_state_ptr callback_manager::current_state_locked(
    i_run_callback* owner) const {
    std::map<i_run_callback*, owner_state_ptr>::const_iterator found = owners_.find(owner);
    return found != owners_.end() ? found->second : owner_state_ptr();
}

callback_manager::owner_state_ptr callback_manager::ensure_state_locked(i_run_callback* owner) {
    owner_state_ptr state = current_state_locked(owner);
    if (!state || state->retired) {
        state.reset(new owner_state(owner));
        owners_[owner] = state;
    }
    return state;
}

callback_manager::owner_state_ptr callback_manager::wait_for_frame_slot_locked(
    std::unique_lock<std::recursive_mutex>& lock, i_run_callback* owner) {
    while (true) {
        while (clearing_) {
            if (owner_active_on_this_thread(owner)) {
                return owner_state_ptr();
            }
            clear_finished_.wait(lock);
        }
        owner_state_ptr state = ensure_state_locked(owner);
        if (!state->frame_unregistering) {
            return state;
        }
        if (owner_calls_on_this_thread(state) != 0) {
            return owner_state_ptr();
        }
        state->registration_changed.wait(lock);
    }
}

callback_manager::owner_state_ptr callback_manager::wait_for_callback_slot_locked(
    std::unique_lock<std::recursive_mutex>& lock, i_run_callback* owner) {
    while (true) {
        while (clearing_) {
            if (owner_active_on_this_thread(owner)) {
                return owner_state_ptr();
            }
            clear_finished_.wait(lock);
        }
        owner_state_ptr state = ensure_state_locked(owner);
        if (!state->callbacks_unregistering) {
            return state;
        }
        if (owner_calls_on_this_thread(state) != 0) {
            return owner_state_ptr();
        }
        state->registration_changed.wait(lock);
    }
}

bool callback_manager::is_current_locked(const owner_state_ptr& state) const {
    if (!state || state->retired) {
        return false;
    }
    std::map<i_run_callback*, owner_state_ptr>::const_iterator found = owners_.find(state->owner);
    return found != owners_.end() && found->second == state;
}

bool callback_manager::callbacks_live_locked(const owner_state_ptr& state,
                                             std::uint64_t generation) const {
    return is_current_locked(state) && state->callbacks_registered &&
           !state->callbacks_unregistering && state->callback_generation == generation;
}

bool callback_manager::frame_live_locked(const owner_state_ptr& state,
                                         std::uint64_t generation) const {
    return is_current_locked(state) && state->frame_registered &&
           !state->frame_unregistering && state->frame_generation == generation;
}

void callback_manager::retire_if_unused_locked(const owner_state_ptr& state) {
    if (!state || state->frame_registered || state->callbacks_registered ||
        state->frame_unregistering || state->callbacks_unregistering) {
        return;
    }
    state->retired = true;
    std::map<i_run_callback*, owner_state_ptr>::iterator found = owners_.find(state->owner);
    if (found != owners_.end() && found->second == state) {
        owners_.erase(found);
    }
}

std::size_t callback_manager::owner_calls_on_this_thread(
    const owner_state_ptr& state) const {
    return state ? count_active_calls(active_owner_calls, this, state.get()) : 0;
}

bool callback_manager::owner_active_on_this_thread(i_run_callback* owner) const {
    for (const active_call* call = active_owner_calls; call != 0; call = call->next) {
        if (call->manager == this && call->owner == owner) {
            return true;
        }
    }
    return false;
}

bool callback_manager::any_owner_active_on_this_thread() const {
    for (const active_call* call = active_owner_calls; call != 0; call = call->next) {
        if (call->manager == this) {
            return true;
        }
    }
    return false;
}

std::size_t callback_manager::notification_calls_on_this_thread(
    const notification_state_ptr& state) const {
    return state ? count_active_calls(active_notification_calls, this, state.get()) : 0;
}

bool callback_manager::any_notification_active_on_this_thread() const {
    for (const active_call* call = active_notification_calls; call != 0; call = call->next) {
        if (call->manager == this) {
            return true;
        }
    }
    return false;
}

void callback_manager::wait_until_idle_locked(
    std::unique_lock<std::recursive_mutex>& lock, const owner_state_ptr& state) {
    if (!state) {
        return;
    }
    const std::size_t local_calls = owner_calls_on_this_thread(state);
    while (state->active_calls > local_calls) {
        state->idle.wait(lock);
    }
}

void callback_manager::wait_until_notification_idle_locked(
    std::unique_lock<std::recursive_mutex>& lock,
    const notification_state_ptr& state) {
    if (!state) {
        return;
    }
    const std::size_t local_calls = notification_calls_on_this_thread(state);
    while (state->active_calls > local_calls) {
        state->idle.wait(lock);
    }
}

void callback_manager::register_frame(i_run_callback* owner) {
    if (owner == 0) {
        return;
    }
    std::unique_lock<std::recursive_mutex> lock(mutex_);
    owner_state_ptr state = wait_for_frame_slot_locked(lock, owner);
    if (!state || state->frame_registered) {
        return;
    }
    state->frame_registered = true;
    frames_to_run_.push_back(frame_registration(state, state->frame_generation));
}

void callback_manager::unregister_frame(i_run_callback* owner) {
    std::unique_lock<std::recursive_mutex> lock(mutex_);
    while (clearing_) {
        if (owner_active_on_this_thread(owner)) {
            return;
        }
        clear_finished_.wait(lock);
    }
    owner_state_ptr state = current_state_locked(owner);
    if (!state) {
        return;
    }
    if (state->frame_unregistering) {
        if (owner_calls_on_this_thread(state) != 0) {
            return;
        }
        while (state->frame_unregistering) {
            state->registration_changed.wait(lock);
        }
        return;
    }
    if (!state->frame_registered) {
        return;
    }

    const std::uint64_t retired_generation = state->frame_generation;
    state->frame_registered = false;
    state->frame_unregistering = true;
    state->frame_generation = next_generation(state->frame_generation);
    frames_to_run_.erase(
        std::remove_if(frames_to_run_.begin(), frames_to_run_.end(),
            [&](const frame_registration& entry) {
                return entry.owner == state && entry.generation == retired_generation;
            }),
        frames_to_run_.end());
    wait_until_idle_locked(lock, state);
    state->frame_unregistering = false;
    retire_if_unused_locked(state);
    state->registration_changed.notify_all();
}

void callback_manager::register_callbacks(i_run_callback* owner) {
    if (owner == 0) {
        return;
    }
    std::unique_lock<std::recursive_mutex> lock(mutex_);
    owner_state_ptr state = wait_for_callback_slot_locked(lock, owner);
    if (state) {
        state->callbacks_registered = true;
    }
}

void callback_manager::remove_results_for_owner_locked(
    std::deque<managed_result>& queue, const owner_state_ptr& state,
    std::vector<managed_result>& discarded, EOS_NotificationId only_id,
    std::uint64_t generation) {
    std::deque<managed_result> keep;
    while (!queue.empty()) {
        managed_result item = std::move(queue.front());
        queue.pop_front();
        const bool id_matches = only_id == EOS_INVALID_NOTIFICATIONID ||
                                item.notification_id == only_id;
        const bool generation_matches = generation == 0 || item.generation == generation;
        if (item.owner == state && id_matches && generation_matches) {
            discarded.push_back(std::move(item));
        } else {
            keep.push_back(std::move(item));
        }
    }
    queue.swap(keep);
}

void callback_manager::reserve_owner_call_locked(const owner_state_ptr& state) {
    if (!state) {
        return;
    }
    mark_active_call(active_owner_calls, this, state.get(), state->owner);
    ++state->active_calls;
}

void callback_manager::reserve_owner_calls_locked(std::vector<managed_result>& results) {
    for (std::size_t i = 0; i < results.size(); ++i) {
        if (results[i].owner && results[i].result) {
            reserve_owner_call_locked(results[i].owner);
        }
    }
}

void callback_manager::finish_owner_call(const owner_state_ptr& state) {
    if (!state) {
        return;
    }
    unmark_active_call(active_owner_calls, this, state.get());
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (state->active_calls != 0) {
        --state->active_calls;
        state->idle.notify_all();
    }
}

void callback_manager::reserve_notification_call_locked(
    const notification_state_ptr& state) {
    if (!state) {
        return;
    }
    mark_active_call(active_notification_calls, this, state.get(),
                     state->owner ? state->owner->owner : 0);
    ++state->active_calls;
}

void callback_manager::finish_notification_call(
    const notification_state_ptr& state) {
    if (!state) {
        return;
    }
    unmark_active_call(active_notification_calls, this, state.get());
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (state->active_calls != 0) {
        --state->active_calls;
        state->idle.notify_all();
    }
}

void callback_manager::free_reserved_results(std::vector<managed_result>& results) {
    for (std::size_t i = 0; i < results.size(); ++i) {
        managed_result& item = results[i];
        if (item.owner && item.result) {
            release_retention(item);
            item.owner->owner->free_callback(*item.result);
            item.result.reset();
            finish_owner_call(item.owner);
        }
    }
    results.clear();
}

void callback_manager::free_rejected_result(
    i_run_callback* owner, std::unique_ptr<frame_result> result) {
    if (owner != 0 && result) {
        owner->free_callback(*result);
    }
}

void callback_manager::release_retention(managed_result& item) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (item.retention == retention_kind::callback) {
        if (retained_callbacks_ != 0) {
            --retained_callbacks_;
        }
    } else if (item.retention == retention_kind::notification) {
        if (retained_notifications_ != 0) {
            --retained_notifications_;
        }
    }
    item.retention = retention_kind::none;
}

void callback_manager::unregister_callbacks(i_run_callback* owner) {
    std::vector<managed_result> discarded;
    owner_state_ptr state;
    std::uint64_t retired_generation = 0;
    {
        std::unique_lock<std::recursive_mutex> lock(mutex_);
        while (clearing_) {
            if (owner_active_on_this_thread(owner)) {
                return;
            }
            clear_finished_.wait(lock);
        }
        state = current_state_locked(owner);
        if (!state) {
            return;
        }
        if (state->callbacks_unregistering) {
            if (owner_calls_on_this_thread(state) != 0) {
                return;
            }
            while (state->callbacks_unregistering) {
                state->registration_changed.wait(lock);
            }
            return;
        }
        if (!state->callbacks_registered) {
            return;
        }

        retired_generation = state->callback_generation;
        state->callbacks_registered = false;
        state->callbacks_unregistering = true;
        state->callback_generation = next_generation(state->callback_generation);

        remove_results_for_owner_locked(
            callbacks_to_run_, state, discarded, EOS_INVALID_NOTIFICATIONID,
            retired_generation);
        remove_results_for_owner_locked(
            callbacks_next_tick_, state, discarded, EOS_INVALID_NOTIFICATIONID,
            retired_generation);
        remove_results_for_owner_locked(
            callbacks_in_flight_, state, discarded, EOS_INVALID_NOTIFICATIONID,
            retired_generation);
        remove_results_for_owner_locked(
            queued_notifications_, state, discarded, EOS_INVALID_NOTIFICATIONID,
            retired_generation);
        remove_results_for_owner_locked(
            notifications_in_flight_, state, discarded, EOS_INVALID_NOTIFICATIONID,
            retired_generation);

        std::map<i_run_callback*, std::map<EOS_NotificationId,
            notification_registration> >::iterator registrations = notifications_.find(owner);
        if (registrations != notifications_.end()) {
            std::map<EOS_NotificationId, notification_registration>::iterator it =
                registrations->second.begin();
            while (it != registrations->second.end()) {
                if (it->second.owner == state && it->second.generation == retired_generation) {
                    it->second.state->live = false;
                    discarded.push_back(managed_result(
                        state, retired_generation, it->first, it->second.state,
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
        }

        wait_until_idle_locked(lock, state);
        reserve_owner_calls_locked(discarded);
    }

    free_reserved_results(discarded);

    {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        state->callbacks_unregistering = false;
        retire_if_unused_locked(state);
        state->registration_changed.notify_all();
    }
}

bool callback_manager::add_callback(i_run_callback* owner,
                                    std::unique_ptr<frame_result> result) {
    if (owner == 0 || !result) {
        return false;
    }
    // Preserve the async correlation established by the exported call across later ticks.
    tracer& trace = global_tracer();
    if (trace.enabled() && result->trace_corr().empty()) {
        result->set_trace(trace.pending_fn(), trace.pending_corr());
    }
    std::vector<managed_result> discarded;
    {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        owner_state_ptr state = current_state_locked(owner);
        if (!clearing_ && state &&
            callbacks_live_locked(state, state->callback_generation) &&
            retained_callbacks_ < callback_retention_limit_) {
            managed_result item(state, state->callback_generation,
                                EOS_INVALID_NOTIFICATIONID,
                                notification_state_ptr(), std::move(result),
                                retention_kind::callback);
            ++retained_callbacks_;
            if (ticking_) {
                callbacks_next_tick_.push_back(std::move(item));
            } else {
                callbacks_to_run_.push_back(std::move(item));
            }
            return true;
        }
        if (state) {
            discarded.push_back(managed_result(
                state, state->callback_generation, EOS_INVALID_NOTIFICATIONID,
                notification_state_ptr(), std::move(result)));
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
        // Do not create an otherwise-empty owner generation for a rejected registration. At
        // capacity an adversary can present arbitrarily many owner addresses, so growing owners_
        // here would merely move the unbounded retention from notifications_ to owners_.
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
        wait_until_notification_idle_locked(lock, removed_state);
        reserve_owner_calls_locked(discarded);
    }
    free_reserved_results(discarded);
    if (!token.empty()) {
        global_tracer().record_notify(event, "remove", token,
                                      std::vector<trace_field>());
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
                // A notification delegate may enqueue ordinary follow-up work, but it cannot
                // recursively extend a notification-before-callback barrier. This makes every
                // Tick finite and preserves callback progress under a delivery budget.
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

void callback_manager::set_max_tick_budget(std::chrono::milliseconds budget) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    max_tick_budget_ = budget;
}

void callback_manager::set_retention_limits(std::size_t callbacks,
                                            std::size_t notifications) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    callback_retention_limit_ = callbacks;
    notification_retention_limit_ = notifications;
}

void callback_manager::set_notification_registration_limit(
    std::size_t registrations) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    notification_registration_limit_ = registrations;
}

std::size_t callback_manager::retained_callback_count() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    return retained_callbacks_;
}

std::size_t callback_manager::retained_notification_count() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    return retained_notifications_;
}

std::size_t callback_manager::live_notification_registration_count() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    return live_notification_registrations_;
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

void callback_manager::clear() {
    std::vector<managed_result> discarded;
    std::vector<owner_state_ptr> states;
    std::vector<notification_state_ptr> notification_states;
    {
        std::unique_lock<std::recursive_mutex> lock(mutex_);
        if (clearing_) {
            if (any_owner_active_on_this_thread()) {
                return;
            }
            while (clearing_) {
                clear_finished_.wait(lock);
            }
            return;
        }
        clearing_ = true;

        std::map<i_run_callback*, owner_state_ptr>::iterator state_it = owners_.begin();
        for (; state_it != owners_.end(); ++state_it) {
            owner_state_ptr state = state_it->second;
            state->frame_registered = false;
            state->callbacks_registered = false;
            state->frame_unregistering = true;
            state->callbacks_unregistering = true;
            state->frame_generation = next_generation(state->frame_generation);
            state->callback_generation = next_generation(state->callback_generation);
            state->retired = true;
            states.push_back(state);
        }
        owners_.clear();
        frames_to_run_.clear();

        while (!callbacks_to_run_.empty()) {
            discarded.push_back(std::move(callbacks_to_run_.front()));
            callbacks_to_run_.pop_front();
        }
        while (!callbacks_next_tick_.empty()) {
            discarded.push_back(std::move(callbacks_next_tick_.front()));
            callbacks_next_tick_.pop_front();
        }
        while (!callbacks_in_flight_.empty()) {
            discarded.push_back(std::move(callbacks_in_flight_.front()));
            callbacks_in_flight_.pop_front();
        }
        while (!queued_notifications_.empty()) {
            discarded.push_back(std::move(queued_notifications_.front()));
            queued_notifications_.pop_front();
        }
        while (!notifications_in_flight_.empty()) {
            discarded.push_back(std::move(notifications_in_flight_.front()));
            notifications_in_flight_.pop_front();
        }

        std::map<i_run_callback*, std::map<EOS_NotificationId,
            notification_registration> >::iterator registrations = notifications_.begin();
        for (; registrations != notifications_.end(); ++registrations) {
            std::map<EOS_NotificationId, notification_registration>::iterator it =
                registrations->second.begin();
            for (; it != registrations->second.end(); ++it) {
                it->second.state->live = false;
                notification_states.push_back(it->second.state);
                discarded.push_back(managed_result(
                    it->second.owner, it->second.generation, it->first,
                    it->second.state, std::move(it->second.result)));
            }
        }
        notifications_.clear();
        live_notification_registrations_ = 0;
        notification_priority_requested_ = false;

        for (std::size_t i = 0; i < states.size(); ++i) {
            wait_until_idle_locked(lock, states[i]);
        }
        for (std::size_t i = 0; i < notification_states.size(); ++i) {
            wait_until_notification_idle_locked(lock, notification_states[i]);
        }
        reserve_owner_calls_locked(discarded);
    }

    free_reserved_results(discarded);

    {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        for (std::size_t i = 0; i < states.size(); ++i) {
            states[i]->frame_unregistering = false;
            states[i]->callbacks_unregistering = false;
            states[i]->registration_changed.notify_all();
        }
        clearing_ = false;
        clear_finished_.notify_all();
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
            if (!defer_for_priority) {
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
                        continue;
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
                        continue;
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
            if (callback_exception) {
                break;
            }
            continue;
        }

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
        if (callback_exception) {
            break;
        }
    }

    std::vector<managed_result> discarded;
    {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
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
