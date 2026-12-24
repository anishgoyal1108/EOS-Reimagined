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
        // On every decrement: an unregister from inside a callback waits for a count above zero.
        registration->idle.notify_all();
    }
}

void message_router::finish_abandoned_frame() {
    active_listener_calls = 0;
    draining_peers_ = false;
    // The rest of the batch went with the frame, so nothing is left for a disconnect to wait for.
    cached_peer_messages_.clear();
    std::map<std::string, pending_peer_drop>::iterator drop = pending_peer_drops_.begin();
    while (drop != pending_peer_drops_.end()) {
        if (drop->second.retired) {
            pending_peer_drops_.erase(drop++);
        } else {
            ++drop;
        }
    }
    std::lock_guard<std::mutex> lock(listeners_mutex_);
    std::map<message_type, std::vector<listener_registration_ptr> >::iterator bucket =
        listeners_.begin();
    for (; bucket != listeners_.end(); ++bucket) {
        for (std::size_t i = 0; i < bucket->second.size(); ++i) {
            bucket->second[i]->active_calls = 0;
            bucket->second[i]->idle.notify_all();
        }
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
    // Presence, Friends and UserInfo learn the epic account id here, from the key and not from a payload.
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
    // Counted before each call and called without the lock, so an earlier listener may retire a later one.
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
        // The router was stopped, and perhaps started again: this message belongs to the old run.
        if (run_epoch_ != dispatch_epoch) {
            return;
        }
    }
}

} // namespace eosr
