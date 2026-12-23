#include "net/message_router.h"

namespace eosr {

namespace {

struct active_listener_call {
    const message_router* router;
    const void* registration;
    const active_listener_call* outer;
};

// A plain pointer: a thread_local with a destructor keeps the library loaded until its thread ends.
thread_local const active_listener_call* active_listener_calls = 0;

class listener_call_scope {
public:
    listener_call_scope(const message_router* router, const void* registration) {
        call_.router = router;
        call_.registration = registration;
        call_.outer = active_listener_calls;
        active_listener_calls = &call_;
    }

    ~listener_call_scope() {
        active_listener_calls = call_.outer;
    }

private:
    listener_call_scope(const listener_call_scope&);
    listener_call_scope& operator=(const listener_call_scope&);

    active_listener_call call_;
};

} // namespace

void message_router::register_listener(message_type type, i_run_network* listener) {
    if (listener == 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(listeners_mutex_);
    std::vector<listener_registration_ptr>& bucket = listeners_[type];
    for (std::size_t i = 0; i < bucket.size(); i++) {
        if (!bucket[i]->retired && bucket[i]->listener == listener) {
            return;
        }
    }
    bucket.push_back(listener_registration_ptr(new listener_registration(type, listener)));
}

void message_router::unregister_listener(message_type type, i_run_network* listener) {
    std::unique_lock<std::mutex> lock(listeners_mutex_);
    std::map<message_type, std::vector<listener_registration_ptr> >::iterator found =
        listeners_.find(type);
    if (found == listeners_.end()) {
        return;
    }
    std::vector<listener_registration_ptr>& bucket = found->second;
    for (std::size_t i = 0; i < bucket.size(); i++) {
        if (!bucket[i]->retired && bucket[i]->listener == listener) {
            listener_registration_ptr registration = bucket[i];
            registration->retired = true;
            bucket.erase(bucket.begin() + i);
            if (bucket.empty()) {
                listeners_.erase(found);
            }
            const std::size_t calls_here = active_listener_calls_here(registration);
            while (registration->active_calls > calls_here) {
                registration->idle.wait(lock);
            }
            return;
        }
    }
}

std::size_t message_router::active_listener_calls_here(
    const listener_registration_ptr& registration) const {
    std::size_t count = 0;
    for (const active_listener_call* call = active_listener_calls; call != 0; call = call->outer) {
        if (call->router == this && call->registration == registration.get()) {
            ++count;
        }
    }
    return count;
}

void message_router::finish_listener_call(
    const listener_registration_ptr& registration) {
    std::lock_guard<std::mutex> lock(listeners_mutex_);
    if (registration->active_calls != 0) {
        --registration->active_calls;
        // A reentrant unregister waits only for calls on *other* threads, so its target may be the
        // number of callbacks active on this thread rather than zero. Wake on every decrement.
        registration->idle.notify_all();
    }
}

void message_router::retire_all_listeners() {
    std::vector<listener_registration_ptr> registrations;
    std::unique_lock<std::mutex> lock(listeners_mutex_);
    std::map<message_type, std::vector<listener_registration_ptr> >::iterator bucket =
        listeners_.begin();
    for (; bucket != listeners_.end(); ++bucket) {
        for (std::size_t i = 0; i < bucket->second.size(); ++i) {
            bucket->second[i]->retired = true;
            registrations.push_back(bucket->second[i]);
        }
    }
    listeners_.clear();
    for (std::size_t i = 0; i < registrations.size(); ++i) {
        const std::size_t calls_here = active_listener_calls_here(registrations[i]);
        while (registrations[i]->active_calls > calls_here) {
            registrations[i]->idle.wait(lock);
        }
    }
}

void message_router::dispatch_peer_event(message_type type, const std::string& peer_id) {
    net_envelope event;
    event.type_tag = static_cast<u16>(type);
    event.source_id = peer_id;
    event.game_id = game_id_;
    // A peer arrives carrying the epic account id its key derives. An interface that keys on one --
    // Presence does, and so do Friends and UserInfo -- learns it here, from the key we authenticated,
    // rather than from a payload the peer wrote later and could have written anything into.
    const std::string epic_id = peer_epic_id(peer_id);
    event.payload.assign(epic_id.begin(), epic_id.end());
    dispatch(event);
}

void message_router::dispatch(const net_envelope& msg) {
    const u64 dispatch_epoch = run_epoch_;
    const message_type type = static_cast<message_type>(msg.type_tag);
    std::vector<listener_registration_ptr> listeners;
    {
        std::lock_guard<std::mutex> lock(listeners_mutex_);
        std::map<message_type, std::vector<listener_registration_ptr> >::iterator it =
            listeners_.find(type);
        if (it == listeners_.end()) {
            return;
        }
        listeners = it->second;
    }
    // Acquire a quiescence lease immediately before each callback, then call without holding the
    // registration lock. An earlier listener can retire a later one before its lease begins, and
    // unregister on another thread waits until an in-flight lease returns.
    for (std::size_t i = 0; i < listeners.size(); i++) {
        listener_registration_ptr registration = listeners[i];
        {
            std::lock_guard<std::mutex> lock(listeners_mutex_);
            if (registration->retired || registration->listener == 0) {
                continue;
            }
            ++registration->active_calls;
        }
        {
            listener_call_scope scope(this, registration.get());
            try {
                registration->listener->on_network_message(msg);
            } catch (...) {
                finish_listener_call(registration);
                throw;
            }
        }
        finish_listener_call(registration);
        // stop()+start() creates a new transport generation even when `running_` is true again.
        // Do not hand an old-generation envelope to later listeners from this stable snapshot.
        if (run_epoch_ != dispatch_epoch) {
            return;
        }
    }
}

} // namespace eosr
