#ifndef EOSR_CORE_RUNTIME_H
#define EOSR_CORE_RUNTIME_H

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>

#include "core/config.h"

namespace eosr {

class sdk_client;
class sdk_platform;
class tracer;
struct platform_generation;

// A validated lease on one platform generation. Acquisition pins the generation and holds its
// recursive execution gate until the ABI call returns. A release first retires the generation,
// so acquisitions that were racing it fail their second validation after entering the gate.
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

    std::shared_ptr<platform_generation> generation_;
    std::unique_lock<std::recursive_mutex> gate_;
};

// Tick normally owns the generation execution gate, but game delegates must be allowed to wait
// for another thread making an EOS call. The tick scope publishes its gate to this thread and an
// external-callback scope temporarily releases it around the game delegate only. The platform
// generation remains pinned by the outer lease and Release observes is_ticking(), so destruction
// is still deferred until the outer Tick returns. A foreign-thread Release waits for this scope's
// delegate barrier; a Release from the delegate itself is recognized re-entrantly and never waits.
class platform_tick_scope {
public:
    explicit platform_tick_scope(platform_lease& lease);
    ~platform_tick_scope();

    platform_tick_scope(const platform_tick_scope&) = delete;
    platform_tick_scope& operator=(const platform_tick_scope&) = delete;

private:
    std::unique_lock<std::recursive_mutex>* previous_gate_;
    platform_generation* previous_generation_;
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
    bool admitted_;
    bool unlocked_;
};

sdk_client& global_client();

// Process-wide tracing/configuration state established by EOS_Initialize. These remain separate
// from platform generations so a retired handle cannot perturb the next initialized run.
tracer& global_tracer();
void set_global_run_config(const resolved_config& config);
const resolved_config& global_run_config();

// Legacy raw access is retained for isolated core tests. Flat C ABI functions must use one of
// the lease acquisitions below and keep it in scope for the complete call.
sdk_platform* platform_create();
sdk_platform* platform_current();
void platform_destroy();

platform_lease platform_acquire_current();
platform_lease platform_acquire_handle(const void* handle);
platform_lease platform_acquire_interface(const void* handle, int interface_id);

// A flat-ABI call keeps this object in local scope for its whole duration. The generation lease
// pins the platform and its execution gate while operator-> exposes only the resolved real
// implementation object; public handle tokens are never cast to implementation pointers.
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

// Atomically retire the matching live generation and either tear it down under its execution
// gate or defer teardown when Release was called re-entrantly from a Tick callback.
void platform_destroy_handle(const void* handle);
void platform_finish_deferred_destroy(platform_lease& lease);

std::size_t platform_quarantine_size();
std::size_t platform_quarantine_capacity();

} // namespace eosr

#endif
