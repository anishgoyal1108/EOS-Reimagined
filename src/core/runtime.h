#ifndef EOSR_CORE_RUNTIME_H
#define EOSR_CORE_RUNTIME_H

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>

#include "core/config.h"

namespace eosr {

class sdk_client;
class sdk_platform;
class tracer;
struct platform_generation;

// Holds the generation's gate until the ABI call returns; an acquisition that races a release fails.
class platform_lease {
public:
    platform_lease();
    platform_lease(const std::shared_ptr<platform_generation>& generation,
                   std::unique_lock<std::recursive_mutex> gate);
    ~platform_lease();
    platform_lease(platform_lease&& other);
    platform_lease& operator=(platform_lease&& other);

    platform_lease(const platform_lease&) = delete;
    platform_lease& operator=(const platform_lease&) = delete;

    sdk_platform* get() const;
    explicit operator bool() const;
    std::uint64_t generation() const;
    const void* handle() const;
    const void* interface_handle(int interface_id) const;

private:
    friend void platform_finish_deferred_destroy(platform_lease& lease);
    friend class platform_tick_scope;

    void give_back();

    std::shared_ptr<platform_generation> generation_;
    std::unique_lock<std::recursive_mutex> gate_;
};

// Opens the gate only around a game's delegate, which may wait for an EOS call on another thread.
class platform_tick_scope {
public:
    explicit platform_tick_scope(platform_lease& lease);
    ~platform_tick_scope();

    platform_tick_scope(const platform_tick_scope&) = delete;
    platform_tick_scope& operator=(const platform_tick_scope&) = delete;

private:
    platform_generation* generation_; // null inside a tick that still runs, where Tick does nothing
};

class platform_external_callback_scope {
public:
    platform_external_callback_scope();
    ~platform_external_callback_scope();

    platform_external_callback_scope(const platform_external_callback_scope&) = delete;
    platform_external_callback_scope& operator=(const platform_external_callback_scope&) = delete;

    bool admitted() const { return admitted_; }

private:
    std::unique_lock<std::recursive_mutex>* gate_;
    platform_generation* generation_;
    const void* tick_frame_;
    std::size_t gates_held_;
    bool admitted_;
    bool unlocked_;
};

// Runs `wait` once this thread holds no gate: at once, or when its ABI call has given the gate back.
void platform_wait_outside_gate(const std::function<void()>& wait);

sdk_client& global_client();

// Apart from the platform generations, so an old handle cannot disturb a new run.
tracer& global_tracer();
void set_global_run_config(const resolved_config& config);
const resolved_config& global_run_config();

// For the core's own tests; the flat C ABI uses the leases below.
sdk_platform* platform_create();
sdk_platform* platform_current();
void platform_destroy();

platform_lease platform_acquire_current();
platform_lease platform_acquire_handle(const void* handle);
platform_lease platform_acquire_interface(const void* handle, int interface_id);

// An ABI call keeps this in scope; the token the game holds is never cast to a pointer.
template<class T>
class interface_lease {
public:
    typedef T* (*resolver_type)(sdk_platform*);

    interface_lease(const void* handle, int interface_id, resolver_type resolver)
        : lease_(platform_acquire_interface(handle, interface_id)), value_(0) {
        if (lease_) {
            value_ = resolver(lease_.get());
        }
    }

    interface_lease(int interface_id, resolver_type resolver)
        : lease_(platform_acquire_current()), value_(0) {
        if (lease_ && lease_.interface_handle(interface_id) != 0) {
            value_ = resolver(lease_.get());
        }
    }

    T* operator->() const { return value_; }
    operator T*() const { return value_; }

private:
    platform_lease lease_;
    T* value_;
};

// From inside a Tick callback the teardown waits until that Tick returns.
void platform_destroy_handle(const void* handle);
void platform_finish_deferred_destroy(platform_lease& lease);

std::size_t platform_quarantine_size();
std::size_t platform_quarantine_capacity();

} // namespace eosr

#endif
