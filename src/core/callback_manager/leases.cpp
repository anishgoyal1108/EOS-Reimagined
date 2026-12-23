#include "core/callback_manager.h"

namespace eosr {

namespace {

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

} // namespace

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

} // namespace eosr
