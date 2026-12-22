#include "core/runtime.h"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <limits>
#include <utility>

#include "core/client.h"
#include "core/platform.h"
#include "core/tracer.h"

namespace eosr {

struct platform_generation {
    explicit platform_generation(std::uint64_t value)
        : id(value), platform(new sdk_platform()), retiring(false),
          deferred_teardown(false), callbacks_retired(false), teardown_started(false),
          teardown_complete(false), active_external_callbacks(0) {
        const std::uintptr_t base = static_cast<std::uintptr_t>(value) *
                                    static_cast<std::uintptr_t>(if_count + 1);
        public_handle = reinterpret_cast<const void*>(base + 1u);
        for (int i = 0; i < if_count; ++i) {
            interface_handles[i] = reinterpret_cast<const void*>(base + 2u +
                                                                  static_cast<std::uintptr_t>(i));
        }
    }

    std::uint64_t id;
    std::unique_ptr<sdk_platform> platform;
    std::recursive_mutex execution_gate;
    const void* public_handle;
    const void* interface_handles[if_count];
    std::atomic<bool> retiring;
    std::atomic<bool> deferred_teardown;
    std::atomic<bool> callbacks_retired;
    std::atomic<bool> teardown_started;
    std::atomic<bool> teardown_complete;
    std::mutex external_callback_mutex;
    std::condition_variable external_callbacks_idle;
    std::size_t active_external_callbacks;
};

namespace {

std::mutex platform_mutex;
std::shared_ptr<platform_generation> current_generation;
std::uint64_t next_generation = 1;

thread_local std::unique_lock<std::recursive_mutex>* tick_execution_gate = 0;
thread_local platform_generation* tick_generation = 0;

const std::size_t platform_quarantine_limit = 64;

std::deque<std::shared_ptr<platform_generation> >& quarantined_platforms() {
    static std::deque<std::shared_ptr<platform_generation> > platforms;
    return platforms;
}

platform_lease acquire_generation(const void* handle, int interface_index,
                                  bool validate_interface) {
    std::shared_ptr<platform_generation> generation;
    {
        std::lock_guard<std::mutex> lock(platform_mutex);
        if (!current_generation || current_generation->retiring.load() ||
            current_generation->teardown_complete.load()) {
            return platform_lease();
        }
        generation = current_generation;
    }

    std::unique_lock<std::recursive_mutex> gate(generation->execution_gate);

    {
        std::lock_guard<std::mutex> lock(platform_mutex);
        if (current_generation != generation || generation->retiring.load() ||
            generation->teardown_complete.load()) {
            return platform_lease();
        }
    }

    if (handle != 0) {
        const void* expected = validate_interface
            ? generation->interface_handles[interface_index]
            : generation->public_handle;
        if (handle != expected) {
            return platform_lease();
        }
    }
    return platform_lease(generation, std::move(gate));
}

void finalize_generation(const std::shared_ptr<platform_generation>& generation) {
    if (!generation) {
        return;
    }
    bool expected = false;
    if (!generation->teardown_started.compare_exchange_strong(expected, true)) {
        return;
    }

    generation->deferred_teardown.store(false);
    generation->platform->release();
    generation->teardown_complete.store(true);

    std::shared_ptr<platform_generation> evicted;
    {
        std::lock_guard<std::mutex> lock(platform_mutex);
        if (current_generation == generation) {
            current_generation.reset();
        }
        std::deque<std::shared_ptr<platform_generation> >& platforms = quarantined_platforms();
        platforms.push_back(generation);
        if (platforms.size() > platform_quarantine_limit) {
            evicted = platforms.front();
            platforms.pop_front();
        }
    }
    // Destroying an evicted sdk_platform can run interface destructors. Keep that work outside
    // the runtime registry lock so teardown can never re-enter or invert the registry order.
    evicted.reset();
}

void wait_for_external_callbacks(const std::shared_ptr<platform_generation>& generation) {
    std::unique_lock<std::mutex> callback_lock(generation->external_callback_mutex);
    while (generation->active_external_callbacks != 0) {
        generation->external_callbacks_idle.wait(callback_lock);
    }
}

} // namespace

platform_lease::platform_lease() {
}

platform_lease::platform_lease(
    const std::shared_ptr<platform_generation>& generation,
    std::unique_lock<std::recursive_mutex> gate)
    : generation_(generation), gate_(std::move(gate)) {
}

platform_lease::~platform_lease() {
}

platform_lease::platform_lease(platform_lease&& other)
    : generation_(std::move(other.generation_)), gate_(std::move(other.gate_)) {
}

platform_lease& platform_lease::operator=(platform_lease&& other) {
    if (this != &other) {
        gate_ = std::move(other.gate_);
        generation_ = std::move(other.generation_);
    }
    return *this;
}

sdk_platform* platform_lease::get() const {
    return generation_ ? generation_->platform.get() : 0;
}

platform_lease::operator bool() const {
    return get() != 0 && gate_.owns_lock();
}

std::uint64_t platform_lease::generation() const {
    return generation_ ? generation_->id : 0;
}

const void* platform_lease::handle() const {
    return generation_ ? generation_->public_handle : 0;
}

const void* platform_lease::interface_handle(int interface_id) const {
    if (!generation_ || interface_id < 0 || interface_id >= if_count ||
        !generation_->platform->interface_handle(
            static_cast<eosr::interface_id>(interface_id))) {
        return 0;
    }
    return generation_->interface_handles[interface_id];
}

platform_tick_scope::platform_tick_scope(platform_lease& lease)
    : previous_gate_(tick_execution_gate), previous_generation_(tick_generation) {
    tick_execution_gate = lease.gate_.owns_lock() ? &lease.gate_ : 0;
    tick_generation = lease.gate_.owns_lock() ? lease.generation_.get() : 0;
}

platform_tick_scope::~platform_tick_scope() {
    tick_execution_gate = previous_gate_;
    tick_generation = previous_generation_;
}

platform_external_callback_scope::platform_external_callback_scope()
    : gate_(tick_execution_gate), generation_(tick_generation), admitted_(true),
      unlocked_(false) {
    if (gate_ != 0 && generation_ != 0 && gate_->owns_lock()) {
        {
            std::lock_guard<std::mutex> lock(generation_->external_callback_mutex);
            // Admission and retirement share this mutex. Either this count becomes visible before
            // retirement (so a foreign Release waits), or retirement wins and the delegate is
            // suppressed without ever dropping the execution gate.
            if (generation_->retiring.load()) {
                admitted_ = false;
                return;
            }
            ++generation_->active_external_callbacks;
        }
        gate_->unlock();
        unlocked_ = true;
    }
}

platform_external_callback_scope::~platform_external_callback_scope() {
    if (unlocked_) {
        gate_->lock();
        // Retirement is published before Release waits on the execution gate. Retire the rest of
        // the callback batch even if this scope won the race to reacquire that gate before Release
        // could mark teardown deferred; no later delegate may observe ClientData after Release.
        if (generation_ != 0 && generation_->retiring.load()) {
            bool expected = false;
            if (generation_->callbacks_retired.compare_exchange_strong(expected, true)) {
                generation_->platform->callbacks().clear();
            }
        }
        {
            std::lock_guard<std::mutex> lock(generation_->external_callback_mutex);
            --generation_->active_external_callbacks;
            if (generation_->active_external_callbacks == 0) {
                generation_->external_callbacks_idle.notify_all();
            }
        }
    }
}

sdk_client& global_client() {
    static sdk_client client;
    return client;
}

tracer& global_tracer() {
    static tracer the_tracer;
    return the_tracer;
}

namespace {

resolved_config& run_config_storage() {
    static resolved_config* config = new resolved_config();
    return *config;
}

} // namespace

void set_global_run_config(const resolved_config& config) {
    run_config_storage() = config;
}

const resolved_config& global_run_config() {
    return run_config_storage();
}

sdk_platform* platform_create() {
    std::lock_guard<std::mutex> lock(platform_mutex);
    if (current_generation) {
        return current_generation->retiring.load() ? 0 : current_generation->platform.get();
    }
    const std::uint64_t max_generation = static_cast<std::uint64_t>(
        std::numeric_limits<std::uintptr_t>::max() / static_cast<std::uintptr_t>(if_count + 1) - 1u);
    if (next_generation == 0 || next_generation > max_generation) {
        return 0;
    }
    current_generation.reset(new platform_generation(next_generation++));
    return current_generation->platform.get();
}

sdk_platform* platform_current() {
    std::lock_guard<std::mutex> lock(platform_mutex);
    if (!current_generation || current_generation->retiring.load() ||
        current_generation->teardown_complete.load()) {
        return 0;
    }
    return current_generation->platform.get();
}

platform_lease platform_acquire_current() {
    return acquire_generation(0, 0, false);
}

platform_lease platform_acquire_handle(const void* handle) {
    if (handle == 0) {
        return platform_lease();
    }
    return acquire_generation(handle, 0, false);
}

platform_lease platform_acquire_interface(const void* handle, int interface_index) {
    if (handle == 0 || interface_index < 0 || interface_index >= if_count) {
        return platform_lease();
    }
    return acquire_generation(handle, interface_index, true);
}

void platform_destroy_handle(const void* handle) {
    if (handle == 0) {
        return;
    }
    std::shared_ptr<platform_generation> generation;
    bool owns_retirement = false;
    {
        std::lock_guard<std::mutex> lock(platform_mutex);
        if (!current_generation || handle != current_generation->public_handle) {
            return;
        }
        generation = current_generation;
        {
            std::lock_guard<std::mutex> callback_lock(
                generation->external_callback_mutex);
            bool expected = false;
            owns_retirement = generation->retiring.compare_exchange_strong(expected, true);
        }
    }

    if (!owns_retirement) {
        // A duplicate Release of the still-current token has no teardown authority, but it must
        // not weaken the ClientData lifetime contract of the first caller. Foreign callers join
        // the same delegate barrier; the Tick/delegate thread can never wait on its own scope.
        if (tick_generation != generation.get()) {
            wait_for_external_callbacks(generation);
        }
        return;
    }

    std::unique_lock<std::recursive_mutex> gate(generation->execution_gate);
    if (generation->platform->is_ticking()) {
        generation->deferred_teardown.store(true);
        // Release called from a game callback must make the remainder of this callback batch
        // unobservable immediately: the game is entitled to dispose ClientData before Release
        // returns. Object destruction itself remains deferred until the outer Tick unwinds.
        // Only the Tick thread may synchronously clear here. Another thread can acquire this
        // gate while the game delegate window is open; waiting in clear() from that thread would
        // deadlock the delegate while it tries to reacquire the gate. The external-callback scope
        // performs the same clear immediately after the delegate returns.
        if (tick_generation == generation.get()) {
            bool expected = false;
            if (generation->callbacks_retired.compare_exchange_strong(expected, true)) {
                generation->platform->callbacks().clear();
            }
            return;
        }

        // A foreign Release can acquire the execution gate only while Tick has dropped it around
        // a game delegate. It must not return while that delegate can still read ClientData. Drop
        // the gate so the callback scope can unwind, retire its batch, and publish quiescence.
        // Reentrant same-thread Release took the branch above and never waits on itself.
        gate.unlock();
        wait_for_external_callbacks(generation);
        return;
    }
    finalize_generation(generation);
}

void platform_destroy() {
    const void* handle = 0;
    {
        std::lock_guard<std::mutex> lock(platform_mutex);
        if (current_generation && !current_generation->retiring.load()) {
            handle = current_generation->public_handle;
        }
    }
    platform_destroy_handle(handle);
}

void platform_finish_deferred_destroy(platform_lease& lease) {
    if (!lease.generation_ || !lease.gate_.owns_lock() ||
        !lease.generation_->retiring.load() ||
        !lease.generation_->deferred_teardown.load() ||
        lease.generation_->platform->is_ticking()) {
        return;
    }
    finalize_generation(lease.generation_);
}

std::size_t platform_quarantine_size() {
    std::lock_guard<std::mutex> lock(platform_mutex);
    return quarantined_platforms().size();
}

std::size_t platform_quarantine_capacity() {
    return platform_quarantine_limit;
}

} // namespace eosr
