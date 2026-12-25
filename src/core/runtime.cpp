#include "core/runtime.h"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <limits>
#include <utility>
#include <vector>

#ifdef _MSC_VER
#include <intrin.h>
#endif

#include "common/ids.h"
#include "common/log.h"
#include "core/client.h"
#include "core/platform.h"
#include "core/tracer.h"

// A sanitizer may keep a local off the stack, and an inline function may have a frame of its own.
#ifdef _MSC_VER
#define EOSR_STACK_POSITION() _AddressOfReturnAddress()
#else
#define EOSR_STACK_POSITION() __builtin_frame_address(0)
#endif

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

// Null while a delegate runs, because the gate is open then.
thread_local std::unique_lock<std::recursive_mutex>* tick_execution_gate = 0;
thread_local platform_generation* tick_generation = 0;
// A frame of the tick that is above everything the tick calls now; null once the tick was unwound.
thread_local const void* tick_frame = 0;
// The leases of this thread, which a log callback of the game can nest. Zero while a delegate runs.
thread_local std::size_t gates_held = 0;
// A plain pointer, because a thread_local with a destructor keeps the library loaded.
thread_local std::vector<std::function<void()> >* waits_outside_gate = 0;

const std::size_t platform_quarantine_limit = 64;

std::deque<std::shared_ptr<platform_generation> >& quarantined_platforms() {
    static std::deque<std::shared_ptr<platform_generation> > platforms;
    return platforms;
}

struct exit_release {
    ~exit_release() { current_generation.reset(); }
};

// Statics end in the reverse order, so a platform that was never released goes before what it uses.
void release_before_exit() {
    logger::instance();
    id_registry::instance();
    global_tracer();
    static exit_release guard;
    static_cast<void>(guard);
}

void finalize_generation(const std::shared_ptr<platform_generation>& generation);

// A runtime that throws out of a delegate restores its own frame, so no destructor or catch of ours runs.
void finish_abandoned_tick(const void* here) {
    platform_generation* const generation = tick_generation;
    // The stack grows down, so a call from `here` is inside the tick only if it is below the tick's frame.
    if (generation == 0 || std::less<const void*>()(here, tick_frame)) {
        return;
    }
    const bool gate_held = tick_execution_gate != 0;
    tick_execution_gate = 0;
    tick_generation = 0;
    tick_frame = 0;
    gates_held = 0;

    std::string handler;
    {
        std::lock_guard<std::recursive_mutex> gate(generation->execution_gate);
        if (gate_held) {
            generation->execution_gate.unlock(); // for the lease of the tick, which never will
        }
        handler = generation->platform->finish_abandoned_tick();
        if (generation->deferred_teardown.load()) {
            std::shared_ptr<platform_generation> retired;
            {
                std::lock_guard<std::mutex> lock(platform_mutex);
                retired = current_generation;
            }
            if (retired.get() == generation) {
                finalize_generation(retired);
            }
        }
        std::lock_guard<std::mutex> lock(generation->external_callback_mutex);
        generation->active_external_callbacks = 0;
        generation->external_callbacks_idle.notify_all();
    }
    global_tracer().record_abandoned(handler.empty() ? "log" : handler);
    // Last, because the game's log callback may not return either.
    if (!handler.empty()) {
        log_warn("callbacks: a handler of the game never returned, probably because it threw an "
                 "exception (" + handler + "); its tick was finished without it");
    }
}

platform_lease acquire_generation(const void* handle, int interface_index,
                                  bool validate_interface) {
    std::shared_ptr<platform_generation> generation;
    finish_abandoned_tick(EOSR_STACK_POSITION());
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
    // Outside the registry lock, because destroying a platform runs the destructors of its interfaces.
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
    if (gate_.owns_lock()) {
        ++gates_held;
    }
}

platform_lease::~platform_lease() {
    give_back();
}

void platform_lease::give_back() {
    if (!gate_.owns_lock()) {
        return;
    }
    gate_.unlock();
    // Already zero under a log callback that went on after a tick it had started was left for good.
    if (gates_held != 0) {
        --gates_held;
    }
    if (gates_held != 0 || waits_outside_gate == 0) {
        return;
    }
    const std::unique_ptr<std::vector<std::function<void()> > > waits(waits_outside_gate);
    waits_outside_gate = 0;
    // generation_ is still set, so what they wait on lives.
    for (std::size_t i = 0; i < waits->size(); ++i) {
        (*waits)[i]();
    }
}

platform_lease::platform_lease(platform_lease&& other)
    : generation_(std::move(other.generation_)), gate_(std::move(other.gate_)) {
}

platform_lease& platform_lease::operator=(platform_lease&& other) {
    if (this != &other) {
        give_back();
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

platform_tick_scope::platform_tick_scope(platform_lease& lease) : generation_(0) {
    const void* const here = EOSR_STACK_POSITION();
    finish_abandoned_tick(here);
    if (tick_generation != 0 || !lease || lease.get()->is_ticking()) {
        return;
    }
    generation_ = lease.generation_.get();
    tick_execution_gate = &lease.gate_;
    tick_generation = generation_;
    tick_frame = here;
}

platform_tick_scope::~platform_tick_scope() {
    if (generation_ == 0) {
        return;
    }
    tick_execution_gate = 0;
    tick_frame = 0;
    // Still ticking means an unwinding that passed the catches; the next call finishes the tick.
    if (!generation_->platform->is_ticking()) {
        tick_generation = 0;
    }
}

platform_external_callback_scope::platform_external_callback_scope()
    : gate_(tick_execution_gate), generation_(tick_generation), tick_frame_(tick_frame),
      gates_held_(gates_held), admitted_(true), unlocked_(false) {
    if (gate_ != 0 && generation_ != 0 && gate_->owns_lock()) {
        {
            std::lock_guard<std::mutex> lock(generation_->external_callback_mutex);
            // Retiring takes the same mutex: Release sees the count and waits, or the delegate is not called.
            if (generation_->retiring.load()) {
                admitted_ = false;
                return;
            }
            ++generation_->active_external_callbacks;
        }
        gate_->unlock();
        unlocked_ = true;
        tick_execution_gate = 0;
        tick_frame = EOSR_STACK_POSITION();
        gates_held = 0;
    }
}

platform_external_callback_scope::~platform_external_callback_scope() {
    if (unlocked_) {
        gate_->lock();
        tick_execution_gate = gate_;
        tick_frame = tick_frame_;
        gates_held = gates_held_;
        // Release may still be waiting for the gate, but no later delegate may see its ClientData.
        if (generation_->retiring.load()) {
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

void platform_wait_outside_gate(const std::function<void()>& wait) {
    if (gates_held == 0) {
        wait();
        return;
    }
    if (waits_outside_gate == 0) {
        waits_outside_gate = new std::vector<std::function<void()> >();
    }
    waits_outside_gate->push_back(wait);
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
    finish_abandoned_tick(EOSR_STACK_POSITION());
    std::lock_guard<std::mutex> lock(platform_mutex);
    if (current_generation) {
        return current_generation->retiring.load() ? 0 : current_generation->platform.get();
    }
    const std::uint64_t max_generation = static_cast<std::uint64_t>(
        std::numeric_limits<std::uintptr_t>::max() / static_cast<std::uintptr_t>(if_count + 1) - 1u);
    if (next_generation == 0 || next_generation > max_generation) {
        return 0;
    }
    release_before_exit();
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
    finish_abandoned_tick(EOSR_STACK_POSITION());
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
        // The first Release does the teardown, but a second one must also not return while a delegate runs.
        if (tick_generation != generation.get()) {
            wait_for_external_callbacks(generation);
        }
        return;
    }

    std::unique_lock<std::recursive_mutex> gate(generation->execution_gate);
    if (generation->platform->is_ticking()) {
        generation->deferred_teardown.store(true);
        // The rest of the batch goes now; clear() from another thread would deadlock with the delegate.
        if (tick_generation == generation.get()) {
            bool expected = false;
            if (generation->callbacks_retired.compare_exchange_strong(expected, true)) {
                generation->platform->callbacks().clear();
            }
            return;
        }

        // The delegate may still read its ClientData, and it needs the gate to return.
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
