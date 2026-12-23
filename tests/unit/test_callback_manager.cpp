#include "doctest.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32) && defined(_MSC_VER)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#include "common/log.h"
#include "core/callback_manager.h"
#include "core/frame_result.h"

using namespace eosr;

namespace {

// Minimal i_run_callback that records how it was driven.
struct recorder : i_run_callback {
    int frames;
    bool ready;
    int freed;

    recorder() : frames(0), ready(false), freed(0) {}

    bool cb_run_frame() { frames++; return false; }
    bool run_callbacks(frame_result&) { return ready; }
    void free_callback(frame_result&) { freed++; }
};

std::vector<int> g_fire_order;

std::vector<std::string> g_warnings;

void EOS_CALL keep_warning(const EOS_LogMessage* message) {
    if (message->Level == EOS_ELogLevel::EOS_LOG_Warning) {
        g_warnings.push_back(message->Message);
    }
}

void on_a(const void*) { g_fire_order.push_back(1); }
void on_b(const void*) { g_fire_order.push_back(2); }
void on_after_priority(const void*) { g_fire_order.push_back(4); }

const callback_type_id type_id = 7;
const callback_type_id owned_type_id = 8;
const callback_type_id bounded_type_id = 9;

std::unique_ptr<frame_result> make_result(completion_delegate func, bool done) {
    std::unique_ptr<frame_result> r(new frame_result());
    r->create_callback(type_id, 8, func);
    r->set_done(done);
    return r;
}

struct frame_queues_callback : recorder {
    callback_manager* manager;
    bool should_queue;

    explicit frame_queues_callback(callback_manager& value)
        : manager(&value), should_queue(true) {}

    bool cb_run_frame() {
        frames++;
        if (should_queue) {
            should_queue = false;
            manager->add_callback(this, make_result(on_a, true));
        }
        return false;
    }
};

callback_manager* g_notification_manager = 0;
recorder* g_notification_owner = 0;
EOS_NotificationId g_notification_id = EOS_INVALID_NOTIFICATIONID;
int g_notification_fires = 0;

callback_manager* g_callback_manager = 0;
recorder* g_callback_owner = 0;

struct callback_probe_exception {};

void on_queue_callback_then_throw(const void*) {
    g_fire_order.push_back(3);
    g_callback_manager->add_callback(g_callback_owner, make_result(on_b, true));
    throw callback_probe_exception();
}

struct throwing_frame_owner : recorder {
    callback_manager* manager;

    explicit throwing_frame_owner(callback_manager& value) : manager(&value) {}

    bool cb_run_frame() {
        ++frames;
        manager->add_callback(this, make_result(on_b, true));
        throw callback_probe_exception();
    }
};

#if defined(_WIN32) && defined(_MSC_VER)
bool g_observed_exact_callback_seh = false;
DWORD g_observed_callback_seh_code = 0;
DWORD g_observed_callback_seh_flags = 0;
DWORD g_observed_callback_seh_parameters = 0;

int capture_callback_seh(EXCEPTION_POINTERS* pointers) {
    const EXCEPTION_RECORD* record = pointers ? pointers->ExceptionRecord : 0;
    g_observed_callback_seh_code = record ? record->ExceptionCode : 0;
    g_observed_callback_seh_flags = record ? record->ExceptionFlags : 0;
    g_observed_callback_seh_parameters = record ? record->NumberParameters : 0;
    g_observed_exact_callback_seh = record != 0 &&
        // MSVC rethrow_exception re-raises a captured SEH record as non-continuable.
        record->ExceptionCode == 0xE0424242u &&
        (record->ExceptionFlags & EXCEPTION_NONCONTINUABLE) != 0 &&
        record->NumberParameters == 0;
    return EXCEPTION_EXECUTE_HANDLER;
}

void on_queue_callback_then_raise_seh(const void*) {
    g_fire_order.push_back(3);
    g_callback_manager->add_callback(g_callback_owner, make_result(on_b, true));
    RaiseException(0xE0424242u, 0, 0, 0);
}

struct frame_queues_callback_then_raises_seh : recorder {
    callback_manager* manager;

    explicit frame_queues_callback_then_raises_seh(callback_manager& value)
        : manager(&value) {}

    bool cb_run_frame() {
        ++frames;
        manager->add_callback(this, make_result(on_b, true));
        RaiseException(0xE0424242u, 0, 0, 0);
        return false;
    }
};

bool tick_observes_structured_exception(callback_manager* manager) {
    g_observed_exact_callback_seh = false;
    g_observed_callback_seh_code = 0;
    g_observed_callback_seh_flags = 0;
    g_observed_callback_seh_parameters = 0;
    __try {
        manager->tick();
    } __except (capture_callback_seh(GetExceptionInformation())) {
        return g_observed_exact_callback_seh;
    }
    return false;
}
#endif

callback_manager* g_priority_manager = 0;
recorder* g_priority_owner = 0;
EOS_NotificationId g_priority_notification_id = EOS_INVALID_NOTIFICATIONID;
int g_priority_self_fires = 0;

void on_queue_prioritized_notification(const void*) {
    g_fire_order.push_back(3);
    std::unique_ptr<frame_result> event =
        g_priority_manager->clone_notification(g_priority_owner,
                                               g_priority_notification_id);
    if (event) {
        g_priority_manager->queue_notification(g_priority_owner,
                                               g_priority_notification_id,
                                               std::move(event), true);
    }
}

void on_requeue_prioritized_notification(const void*) {
    ++g_priority_self_fires;
    std::unique_ptr<frame_result> event =
        g_priority_manager->clone_notification(g_priority_owner,
                                               g_priority_notification_id);
    if (event) {
        g_priority_manager->queue_notification(g_priority_owner,
                                               g_priority_notification_id,
                                               std::move(event), true);
    }
}

void on_self_removing_notification(const void*) {
    g_notification_fires++;
    g_notification_manager->remove_notification(g_notification_owner, g_notification_id);
    g_notification_manager->add_callback(g_notification_owner, make_result(on_b, true));
}

struct owned_callback_info {
    int* allocation;
};

int g_owned_fires = 0;

void on_owned(const void*) {
    g_owned_fires++;
}

struct owning_recorder : i_run_callback {
    owning_recorder() : freed(0) {}

    bool cb_run_frame() { return false; }
    bool run_callbacks(frame_result&) { return true; }
    void free_callback(frame_result& result) {
        owned_callback_info* info = result.get_callback<owned_callback_info>();
        delete info->allocation;
        info->allocation = 0;
        freed++;
    }

    int freed;
};

struct bounded_callback_info {
    int* allocation;
};

std::atomic<int> g_bounded_allocations(0);
std::atomic<int> g_bounded_fires(0);

void on_bounded(const void*) {
    g_bounded_fires.fetch_add(1);
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
}

struct bounded_recorder : i_run_callback {
    bounded_recorder() : ready(false), readiness_checks(0), freed(0) {}

    bool cb_run_frame() { return false; }
    bool run_callbacks(frame_result&) {
        ++readiness_checks;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        return ready;
    }
    void free_callback(frame_result& result) {
        bounded_callback_info* info = result.get_callback<bounded_callback_info>();
        delete info->allocation;
        info->allocation = 0;
        g_bounded_allocations.fetch_sub(1);
        ++freed;
    }

    bool ready;
    int readiness_checks;
    int freed;
};

struct blocking_owner : recorder {
    std::mutex mutex;
    std::condition_variable changed;
    bool frame_entered;
    bool callback_entered;
    bool allow_frame;
    bool allow_callback;

    blocking_owner()
        : frame_entered(false), callback_entered(false), allow_frame(false),
          allow_callback(false) {
    }

    bool cb_run_frame() {
        std::unique_lock<std::mutex> lock(mutex);
        frame_entered = true;
        changed.notify_all();
        while (!allow_frame) {
            changed.wait(lock);
        }
        ++frames;
        return false;
    }

    bool run_callbacks(frame_result&) {
        std::unique_lock<std::mutex> lock(mutex);
        callback_entered = true;
        changed.notify_all();
        while (!allow_callback) {
            changed.wait(lock);
        }
        return true;
    }
};

struct owner_lock_frame : recorder {
    callback_manager* manager;
    std::mutex owner_mutex;
    std::atomic<bool> attempting_owner_lock;

    explicit owner_lock_frame(callback_manager& value)
        : manager(&value), attempting_owner_lock(false) {
    }

    bool cb_run_frame() {
        attempting_owner_lock.store(true);
        std::lock_guard<std::mutex> lock(owner_mutex);
        ++frames;
        return false;
    }
};

callback_manager* g_retiring_manager = 0;
recorder* g_retiring_owner = 0;
int g_retiring_fires = 0;
int g_slow_fires = 0;

struct slow_unready_owner : recorder {
    int readiness_checks;

    slow_unready_owner() : readiness_checks(0) {}

    bool run_callbacks(frame_result&) {
        ++readiness_checks;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        return false;
    }
};

struct slow_frame_owner : recorder {
    bool cb_run_frame() {
        ++frames;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        return false;
    }
};

struct unregister_from_frame_owner : owning_recorder {
    callback_manager* manager;
    std::mutex mutex;
    std::condition_variable changed;
    bool free_entered;
    bool frame_entered;
    bool allow_free;
    bool unregister_returned;

    explicit unregister_from_frame_owner(callback_manager& value)
        : manager(&value), free_entered(false), frame_entered(false), allow_free(false),
          unregister_returned(false) {
    }

    bool cb_run_frame() {
        {
            std::lock_guard<std::mutex> lock(mutex);
            frame_entered = true;
            changed.notify_all();
        }
        manager->unregister_callbacks(this);
        {
            std::lock_guard<std::mutex> lock(mutex);
            unregister_returned = true;
            changed.notify_all();
        }
        return false;
    }

    void free_callback(frame_result& result) {
        {
            std::unique_lock<std::mutex> lock(mutex);
            free_entered = true;
            changed.notify_all();
            while (!allow_free) {
                changed.wait(lock);
            }
        }
        owning_recorder::free_callback(result);
    }
};

struct blocking_notification_state {
    std::mutex mutex;
    std::condition_variable changed;
    bool entered;
    bool allow_return;
    int calls;

    blocking_notification_state() : entered(false), allow_return(false), calls(0) {}
};

blocking_notification_state* g_blocking_notification = 0;

void on_blocking_notification(const void*) {
    std::unique_lock<std::mutex> lock(g_blocking_notification->mutex);
    ++g_blocking_notification->calls;
    g_blocking_notification->entered = true;
    g_blocking_notification->changed.notify_all();
    while (!g_blocking_notification->allow_return) {
        g_blocking_notification->changed.wait(lock);
    }
}

void on_unregistering_owner(const void*) {
    ++g_retiring_fires;
    g_retiring_manager->unregister_callbacks(g_retiring_owner);
    g_retiring_manager->add_callback(g_retiring_owner, make_result(on_b, true));
}

void on_slow(const void*) {
    ++g_slow_fires;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
}

std::unique_ptr<frame_result> make_owned_result() {
    std::unique_ptr<frame_result> result(new frame_result());
    owned_callback_info* info = static_cast<owned_callback_info*>(
        result->create_callback(owned_type_id, sizeof(owned_callback_info), on_owned));
    info->allocation = new int(42);
    result->set_done(true);
    return result;
}

std::unique_ptr<frame_result> make_bounded_result(bool done) {
    std::unique_ptr<frame_result> result(new frame_result());
    bounded_callback_info* info = static_cast<bounded_callback_info*>(
        result->create_callback(bounded_type_id, sizeof(bounded_callback_info), on_bounded));
    info->allocation = new int(42);
    g_bounded_allocations.fetch_add(1);
    result->set_done(done);
    return result;
}

bool wait_for_completion(const std::shared_ptr<std::atomic<bool> >& finished) {
    const std::chrono::steady_clock::time_point deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!finished->load()) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

} // namespace

TEST_CASE("a done callback fires once on the next tick, then is freed") {
    g_fire_order.clear();
    callback_manager mgr;
    recorder rec;
    mgr.register_callbacks(&rec);
    mgr.add_callback(&rec, make_result(on_a, true));

    mgr.tick();
    CHECK(g_fire_order.size() == 1);
    CHECK(rec.freed == 1);

    mgr.tick();
    CHECK(g_fire_order.size() == 1);
}

TEST_CASE("a callback waits until the owner reports it ready") {
    g_fire_order.clear();
    callback_manager mgr;
    recorder rec;
    mgr.register_callbacks(&rec);
    mgr.add_callback(&rec, make_result(on_a, false));

    mgr.tick();
    CHECK(g_fire_order.size() == 0);

    rec.ready = true;
    mgr.tick();
    CHECK(g_fire_order.size() == 1);
}

TEST_CASE("one-shot callbacks fire in FIFO order") {
    g_fire_order.clear();
    callback_manager mgr;
    recorder rec;
    mgr.register_callbacks(&rec);
    mgr.add_callback(&rec, make_result(on_a, true));
    mgr.add_callback(&rec, make_result(on_b, true));

    mgr.tick();
    REQUIRE(g_fire_order.size() == 2);
    CHECK(g_fire_order[0] == 1);
    CHECK(g_fire_order[1] == 2);
}

TEST_CASE("run_frames drives registered frames until unregistered") {
    callback_manager mgr;
    recorder rec;
    mgr.register_frame(&rec);

    mgr.tick();
    mgr.tick();
    CHECK(rec.frames == 2);

    mgr.unregister_frame(&rec);
    mgr.tick();
    CHECK(rec.frames == 2);
}

TEST_CASE("notifications: nonzero id, lookup by type, and removal") {
    callback_manager mgr;
    recorder rec;
    std::unique_ptr<frame_result> note_owner = make_result(on_a, false);
    frame_result* note = note_owner.get();
    const EOS_NotificationId id = mgr.add_notification(&rec, std::move(note_owner));
    CHECK(id != 0);

    std::vector<EOS_NotificationId> got = mgr.notification_ids(&rec, type_id);
    REQUIRE(got.size() == 1);
    CHECK(got[0] == id);
    std::unique_ptr<frame_result> cloned = mgr.clone_notification(&rec, id);
    REQUIRE((cloned.get() != 0));
    CHECK(cloned->type_id() == note->type_id());

    CHECK(mgr.notification_ids(&rec, type_id + 1).size() == 0);

    mgr.remove_notification(&rec, id);
    CHECK(mgr.notification_ids(&rec, type_id).size() == 0);
    CHECK((mgr.clone_notification(&rec, id).get() == 0));
}

TEST_CASE("a callback queued from a frame cannot fire until a later tick") {
    g_fire_order.clear();
    callback_manager mgr;
    frame_queues_callback rec(mgr);
    mgr.register_frame(&rec);
    mgr.register_callbacks(&rec);

    mgr.tick();
    CHECK(g_fire_order.empty());

    mgr.tick();
    REQUIRE(g_fire_order.size() == 1);
    CHECK(g_fire_order[0] == 1);
}

TEST_CASE("a throwing completion cannot poison callbacks queued for the next tick") {
    g_fire_order.clear();
    std::unique_ptr<callback_manager> mgr(new callback_manager());
    std::unique_ptr<recorder> rec(new recorder());
    mgr->register_callbacks(rec.get());
    g_callback_manager = mgr.get();
    g_callback_owner = rec.get();

    REQUIRE(mgr->add_callback(rec.get(), make_result(on_queue_callback_then_throw, true)));
    CHECK_THROWS_AS(mgr->tick(), callback_probe_exception);
    REQUIRE(g_fire_order.size() == 1);
    CHECK(g_fire_order[0] == 3);
    CHECK(rec->freed == 1);
    CHECK(mgr->retained_callback_count() == 1);

    mgr->tick();
    REQUIRE(g_fire_order.size() == 2);
    CHECK(g_fire_order[1] == 2);
    CHECK(rec->freed == 2);
    CHECK(mgr->retained_callback_count() == 0);

    callback_manager* const manager_ptr = mgr.get();
    recorder* const owner_ptr = rec.get();
    std::shared_ptr<std::atomic<bool> > unregistered(new std::atomic<bool>(false));
    std::thread unregister_thread([manager_ptr, owner_ptr, unregistered]() {
        manager_ptr->unregister_callbacks(owner_ptr);
        unregistered->store(true);
    });
    if (!wait_for_completion(unregistered)) {
        unregister_thread.detach();
        mgr.release();
        rec.release();
        FAIL_CHECK("throwing completion leaked its active owner lease");
        return;
    }
    unregister_thread.join();
}

TEST_CASE("a throwing frame owner keeps its queued callback and gives its lease back") {
    g_fire_order.clear();
    std::unique_ptr<callback_manager> mgr(new callback_manager());
    std::unique_ptr<throwing_frame_owner> rec(new throwing_frame_owner(*mgr));
    mgr->register_frame(rec.get());
    mgr->register_callbacks(rec.get());

    CHECK_THROWS_AS(mgr->tick(), callback_probe_exception);
    CHECK(rec->frames == 1);
    CHECK(g_fire_order.empty());
    CHECK(rec->freed == 0);
    CHECK(mgr->retained_callback_count() == 1);

    callback_manager* const manager_ptr = mgr.get();
    recorder* const owner_ptr = rec.get();
    std::shared_ptr<std::atomic<bool> > unregistered(new std::atomic<bool>(false));
    std::thread unregister_thread([manager_ptr, owner_ptr, unregistered]() {
        manager_ptr->unregister_frame(owner_ptr);
        unregistered->store(true);
    });
    if (!wait_for_completion(unregistered)) {
        unregister_thread.detach();
        mgr.release();
        rec.release();
        FAIL_CHECK("throwing frame owner leaked its active owner lease");
        return;
    }
    unregister_thread.join();

    mgr->tick();
    REQUIRE(g_fire_order.size() == 1);
    CHECK(g_fire_order[0] == 2);
    CHECK(rec->freed == 1);
    mgr->unregister_callbacks(rec.get());
}

#if defined(_WIN32) && defined(_MSC_VER)
TEST_CASE("a structured exception cannot poison callbacks queued for the next tick") {
    g_fire_order.clear();
    callback_manager mgr;
    recorder rec;
    mgr.register_callbacks(&rec);
    g_callback_manager = &mgr;
    g_callback_owner = &rec;

    REQUIRE(mgr.add_callback(&rec, make_result(on_queue_callback_then_raise_seh, true)));
    const bool observed_exact = tick_observes_structured_exception(&mgr);
    CAPTURE(g_observed_callback_seh_code);
    CAPTURE(g_observed_callback_seh_flags);
    CAPTURE(g_observed_callback_seh_parameters);
    REQUIRE(observed_exact);
    REQUIRE(g_fire_order.size() == 1);
    CHECK(g_fire_order[0] == 3);
    CHECK(rec.freed == 1);
    CHECK(mgr.retained_callback_count() == 1);

    mgr.tick();
    REQUIRE(g_fire_order.size() == 2);
    CHECK(g_fire_order[1] == 2);
    CHECK(rec.freed == 2);
    CHECK(mgr.retained_callback_count() == 0);
    mgr.unregister_callbacks(&rec);
}

TEST_CASE("a structured exception from a frame owner restores Tick scheduler state") {
    g_fire_order.clear();
    std::unique_ptr<callback_manager> mgr(new callback_manager());
    std::unique_ptr<frame_queues_callback_then_raises_seh> rec(
        new frame_queues_callback_then_raises_seh(*mgr));
    mgr->register_frame(rec.get());
    mgr->register_callbacks(rec.get());

    const bool observed_exact = tick_observes_structured_exception(mgr.get());
    CAPTURE(g_observed_callback_seh_code);
    CAPTURE(g_observed_callback_seh_flags);
    CAPTURE(g_observed_callback_seh_parameters);
    REQUIRE(observed_exact);
    CHECK(rec->frames == 1);
    CHECK(g_fire_order.empty());
    CHECK(rec->freed == 0);
    CHECK(mgr->retained_callback_count() == 1);

    callback_manager* const manager_ptr = mgr.get();
    frame_queues_callback_then_raises_seh* const owner_ptr = rec.get();
    std::shared_ptr<std::atomic<bool> > unregistered(new std::atomic<bool>(false));
    std::thread unregister_thread([manager_ptr, owner_ptr, unregistered]() {
        manager_ptr->unregister_frame(owner_ptr);
        unregistered->store(true);
    });
    if (!wait_for_completion(unregistered)) {
        unregister_thread.detach();
        mgr.release();
        rec.release();
        FAIL_CHECK("throwing frame owner leaked its active owner lease");
        return;
    }
    unregister_thread.join();

    mgr->tick();
    REQUIRE(g_fire_order.size() == 1);
    CHECK(g_fire_order[0] == 2);
    CHECK(rec->freed == 1);
    CHECK(mgr->retained_callback_count() == 0);
    mgr->unregister_callbacks(rec.get());
}
#endif

TEST_CASE("a cloned notification may remove itself and reentrant work waits a tick") {
    g_fire_order.clear();
    g_notification_fires = 0;
    callback_manager mgr;
    recorder rec;
    mgr.register_callbacks(&rec);

    g_notification_manager = &mgr;
    g_notification_owner = &rec;
    std::unique_ptr<frame_result> persistent =
        make_result(on_self_removing_notification, false);
    g_notification_id = mgr.add_notification(&rec, std::move(persistent));

    std::unique_ptr<frame_result> event =
        mgr.clone_notification(&rec, g_notification_id);
    REQUIRE((event.get() != 0));
    mgr.queue_notification(&rec, g_notification_id, std::move(event));

    mgr.tick();
    CHECK(g_notification_fires == 1);
    CHECK(g_fire_order.empty());
    CHECK((mgr.clone_notification(&rec, g_notification_id).get() == 0));

    mgr.tick();
    REQUIRE(g_fire_order.size() == 1);
    CHECK(g_fire_order[0] == 2);
}

TEST_CASE("a prioritized reentrant notification overtakes ready callback work") {
    g_fire_order.clear();
    callback_manager mgr;
    recorder rec;
    mgr.register_callbacks(&rec);

    g_priority_manager = &mgr;
    g_priority_owner = &rec;
    g_priority_notification_id =
        mgr.add_notification(&rec, make_result(on_b, false));
    REQUIRE(g_priority_notification_id != EOS_INVALID_NOTIFICATIONID);

    const EOS_NotificationId unrelated_id =
        mgr.add_notification(&rec, make_result(on_a, false));
    REQUIRE(unrelated_id != EOS_INVALID_NOTIFICATIONID);
    std::unique_ptr<frame_result> unrelated =
        mgr.clone_notification(&rec, unrelated_id);
    REQUIRE((unrelated.get() != 0));
    mgr.queue_notification(&rec, unrelated_id, std::move(unrelated));

    mgr.add_callback(&rec, make_result(on_queue_prioritized_notification, true));
    mgr.add_callback(&rec, make_result(on_after_priority, true));
    mgr.tick();

    REQUIRE(g_fire_order.size() == 4);
    CHECK(g_fire_order[0] == 3);
    CHECK(g_fire_order[1] == 2);
    CHECK(g_fire_order[2] == 4);
    CHECK(g_fire_order[3] == 1);
    mgr.remove_notification(&rec, unrelated_id);
    mgr.remove_notification(&rec, g_priority_notification_id);
}

TEST_CASE("all exact prioritized events precede ready callback work") {
    g_fire_order.clear();
    callback_manager mgr;
    recorder rec;
    mgr.register_callbacks(&rec);

    const EOS_NotificationId id =
        mgr.add_notification(&rec, make_result(on_b, false));
    REQUIRE(id != EOS_INVALID_NOTIFICATIONID);
    std::unique_ptr<frame_result> first = mgr.clone_notification(&rec, id);
    std::unique_ptr<frame_result> second = mgr.clone_notification(&rec, id);
    REQUIRE((first.get() != 0));
    REQUIRE((second.get() != 0));
    mgr.queue_notification(&rec, id, std::move(first), true);
    mgr.queue_notification(&rec, id, std::move(second), true);
    mgr.add_callback(&rec, make_result(on_a, true));
    mgr.tick();

    REQUIRE(g_fire_order.size() == 3);
    CHECK(g_fire_order[0] == 2);
    CHECK(g_fire_order[1] == 2);
    CHECK(g_fire_order[2] == 1);
    mgr.remove_notification(&rec, id);
}

TEST_CASE("a prioritized notification self requeue cannot starve callbacks") {
    g_fire_order.clear();
    g_priority_self_fires = 0;
    callback_manager mgr;
    recorder rec;
    mgr.register_callbacks(&rec);
    mgr.set_max_tick_budget(std::chrono::milliseconds(20));

    g_priority_manager = &mgr;
    g_priority_owner = &rec;
    g_priority_notification_id =
        mgr.add_notification(&rec, make_result(on_requeue_prioritized_notification, false));
    REQUIRE(g_priority_notification_id != EOS_INVALID_NOTIFICATIONID);
    std::unique_ptr<frame_result> first =
        mgr.clone_notification(&rec, g_priority_notification_id);
    REQUIRE((first.get() != 0));
    mgr.queue_notification(&rec, g_priority_notification_id, std::move(first), true);
    mgr.add_callback(&rec, make_result(on_a, true));
    mgr.tick();

    CHECK(g_priority_self_fires == 1);
    REQUIRE(g_fire_order.size() == 1);
    CHECK(g_fire_order[0] == 1);
    CHECK(mgr.retained_notification_count() == 1);
    mgr.remove_notification(&rec, g_priority_notification_id);
    CHECK(mgr.retained_notification_count() == 0);
}

TEST_CASE("an exhausted priority promotion window carries later callbacks") {
    g_fire_order.clear();
    callback_manager mgr;
    recorder rec;
    mgr.register_callbacks(&rec);
    mgr.set_retention_limits(8, 1);

    g_priority_manager = &mgr;
    g_priority_owner = &rec;
    g_priority_notification_id =
        mgr.add_notification(&rec, make_result(on_b, false));
    REQUIRE(g_priority_notification_id != EOS_INVALID_NOTIFICATIONID);
    mgr.add_callback(&rec, make_result(on_queue_prioritized_notification, true));
    mgr.add_callback(&rec, make_result(on_queue_prioritized_notification, true));
    mgr.add_callback(&rec, make_result(on_a, true));

    mgr.tick();
    REQUIRE(g_fire_order.size() == 3);
    CHECK(g_fire_order[0] == 3);
    CHECK(g_fire_order[1] == 2);
    CHECK(g_fire_order[2] == 3);

    mgr.tick();
    REQUIRE(g_fire_order.size() == 5);
    CHECK(g_fire_order[3] == 2);
    CHECK(g_fire_order[4] == 1);
    mgr.remove_notification(&rec, g_priority_notification_id);
}

TEST_CASE("unregister releases all owned payloads without firing callbacks") {
    g_owned_fires = 0;
    callback_manager mgr;
    owning_recorder owner;
    mgr.register_callbacks(&owner);

    mgr.add_callback(&owner, make_owned_result());
    const EOS_NotificationId id = mgr.add_notification(&owner, make_owned_result());
    REQUIRE(id != EOS_INVALID_NOTIFICATIONID);
    mgr.queue_notification(&owner, id, make_owned_result());

    mgr.unregister_callbacks(&owner);
    CHECK(owner.freed == 3);
    CHECK(g_owned_fires == 0);

    mgr.tick();
    CHECK(owner.freed == 3);
    CHECK(g_owned_fires == 0);
}

TEST_CASE("removing a notification releases its queued clones without firing") {
    g_owned_fires = 0;
    callback_manager mgr;
    owning_recorder owner;
    mgr.register_callbacks(&owner);

    const EOS_NotificationId id = mgr.add_notification(&owner, make_owned_result());
    REQUIRE(id != EOS_INVALID_NOTIFICATIONID);
    mgr.queue_notification(&owner, id, make_owned_result());

    mgr.remove_notification(&owner, id);
    CHECK(owner.freed == 2);
    CHECK(g_owned_fires == 0);

    mgr.tick();
    CHECK(owner.freed == 2);
    CHECK(g_owned_fires == 0);
    mgr.unregister_callbacks(&owner);
}

TEST_CASE("clear releases payloads and does not reuse notification ids") {
    g_owned_fires = 0;
    callback_manager mgr;
    owning_recorder owner;
    mgr.register_callbacks(&owner);

    mgr.add_callback(&owner, make_owned_result());
    const EOS_NotificationId old_id = mgr.add_notification(&owner, make_owned_result());
    REQUIRE(old_id != EOS_INVALID_NOTIFICATIONID);
    mgr.queue_notification(&owner, old_id, make_owned_result());
    CHECK(mgr.retained_callback_count() == 1);
    CHECK(mgr.retained_notification_count() == 1);

    mgr.clear();
    CHECK(owner.freed == 3);
    CHECK(g_owned_fires == 0);
    CHECK(mgr.retained_callback_count() == 0);
    CHECK(mgr.retained_notification_count() == 0);

    mgr.register_callbacks(&owner);
    const EOS_NotificationId new_id = mgr.add_notification(&owner, make_owned_result());
    REQUIRE(new_id != EOS_INVALID_NOTIFICATIONID);
    CHECK(new_id != old_id);
    mgr.remove_notification(&owner, new_id);
    CHECK(owner.freed == 4);

    mgr.tick();
    CHECK(g_owned_fires == 0);
    mgr.unregister_callbacks(&owner);
}

TEST_CASE("callback owner calls do not hold the manager container lock") {
    callback_manager mgr;
    owner_lock_frame owner(mgr);
    mgr.register_frame(&owner);
    mgr.register_callbacks(&owner);

    // Tick must not hold the manager's lock while it waits for the owner's, or the two deadlock.
    owner.owner_mutex.lock();
    std::thread tick_thread([&]() { mgr.tick(); });
    while (!owner.attempting_owner_lock.load()) {
        std::this_thread::yield();
    }
    mgr.add_callback(&owner, make_result(on_a, true));
    owner.owner_mutex.unlock();
    tick_thread.join();

    CHECK(owner.frames == 1);
    mgr.tick();
    mgr.unregister_callbacks(&owner);
    mgr.unregister_frame(&owner);
}

TEST_CASE("unregister_frame waits for an active owner frame") {
    callback_manager mgr;
    blocking_owner owner;
    mgr.register_frame(&owner);

    std::thread tick_thread([&]() { mgr.tick(); });
    {
        std::unique_lock<std::mutex> lock(owner.mutex);
        while (!owner.frame_entered) {
            owner.changed.wait(lock);
        }
    }

    std::atomic<bool> unregister_started(false);
    std::atomic<bool> unregister_finished(false);
    std::thread unregister_thread([&]() {
        unregister_started.store(true);
        mgr.unregister_frame(&owner);
        unregister_finished.store(true);
    });
    while (!unregister_started.load()) {
        std::this_thread::yield();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    CHECK_FALSE(unregister_finished.load());

    {
        std::lock_guard<std::mutex> lock(owner.mutex);
        owner.allow_frame = true;
        owner.changed.notify_all();
    }
    tick_thread.join();
    unregister_thread.join();
    CHECK(unregister_finished.load());
}

TEST_CASE("unregister_callbacks waits for readiness and cancels delivery") {
    g_fire_order.clear();
    callback_manager mgr;
    blocking_owner owner;
    mgr.register_callbacks(&owner);
    mgr.add_callback(&owner, make_result(on_a, false));

    std::thread tick_thread([&]() { mgr.tick(); });
    {
        std::unique_lock<std::mutex> lock(owner.mutex);
        while (!owner.callback_entered) {
            owner.changed.wait(lock);
        }
    }

    std::atomic<bool> unregister_finished(false);
    std::thread unregister_thread([&]() {
        mgr.unregister_callbacks(&owner);
        unregister_finished.store(true);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    CHECK_FALSE(unregister_finished.load());

    {
        std::lock_guard<std::mutex> lock(owner.mutex);
        owner.allow_callback = true;
        owner.changed.notify_all();
    }
    tick_thread.join();
    unregister_thread.join();

    CHECK(unregister_finished.load());
    CHECK(g_fire_order.empty());
    CHECK(owner.freed == 1);
}

TEST_CASE("requeued unready callbacks release owner leases before cross-thread unregister") {
    g_fire_order.clear();
    std::unique_ptr<callback_manager> manager(new callback_manager());
    std::unique_ptr<slow_unready_owner> owner(new slow_unready_owner());
    manager->register_callbacks(owner.get());
    REQUIRE(manager->add_callback(owner.get(), make_result(on_a, false)));

    for (int i = 0; i < 3; ++i) {
        manager->tick();
    }
    CHECK(owner->readiness_checks == 3);
    CHECK(owner->freed == 0);
    CHECK(manager->retained_callback_count() == 1);

    callback_manager* manager_ptr = manager.get();
    slow_unready_owner* owner_ptr = owner.get();
    std::shared_ptr<std::atomic<bool> > finished(new std::atomic<bool>(false));
    std::thread unregister_thread([manager_ptr, owner_ptr, finished]() {
        manager_ptr->unregister_callbacks(owner_ptr);
        finished->store(true);
    });
    if (!wait_for_completion(finished)) {
        // A failure must not hang the whole run.
        unregister_thread.detach();
        manager.release();
        owner.release();
        FAIL_CHECK("cross-thread unregister did not quiesce requeued callback leases");
        return;
    }
    unregister_thread.join();

    CHECK(owner->freed == 1);
    CHECK(manager->retained_callback_count() == 0);
    CHECK(g_fire_order.empty());

    // Reusing the same owner address must create a clean generation, with no stale active marker.
    manager->register_callbacks(owner.get());
    REQUIRE(manager->add_callback(owner.get(), make_result(on_a, true)));
    manager->tick();
    REQUIRE(g_fire_order.size() == 1);
    CHECK(g_fire_order[0] == 1);
    CHECK(owner->freed == 2);
    CHECK(manager->retained_callback_count() == 0);
    manager->unregister_callbacks(owner.get());
}

TEST_CASE("requeued unready callbacks release owner leases before cross-thread clear") {
    g_fire_order.clear();
    std::unique_ptr<callback_manager> manager(new callback_manager());
    std::unique_ptr<slow_unready_owner> owner(new slow_unready_owner());
    manager->register_callbacks(owner.get());
    REQUIRE(manager->add_callback(owner.get(), make_result(on_b, false)));

    for (int i = 0; i < 3; ++i) {
        manager->tick();
    }
    CHECK(owner->readiness_checks == 3);
    CHECK(owner->freed == 0);
    CHECK(manager->retained_callback_count() == 1);

    callback_manager* manager_ptr = manager.get();
    std::shared_ptr<std::atomic<bool> > finished(new std::atomic<bool>(false));
    std::thread clear_thread([manager_ptr, finished]() {
        manager_ptr->clear();
        finished->store(true);
    });
    if (!wait_for_completion(finished)) {
        clear_thread.detach();
        manager.release();
        owner.release();
        FAIL_CHECK("cross-thread clear did not quiesce requeued callback leases");
        return;
    }
    clear_thread.join();

    CHECK(owner->freed == 1);
    CHECK(manager->retained_callback_count() == 0);
    CHECK(g_fire_order.empty());

    manager->register_callbacks(owner.get());
    REQUIRE(manager->add_callback(owner.get(), make_result(on_b, true)));
    manager->tick();
    REQUIRE(g_fire_order.size() == 1);
    CHECK(g_fire_order[0] == 2);
    CHECK(owner->freed == 2);
    CHECK(manager->retained_callback_count() == 0);
    manager->unregister_callbacks(owner.get());
}

TEST_CASE("retired callback generations are not resurrected by deferred merge") {
    g_retiring_fires = 0;
    callback_manager mgr;
    recorder owner;
    mgr.register_callbacks(&owner);
    g_retiring_manager = &mgr;
    g_retiring_owner = &owner;
    mgr.add_callback(&owner, make_result(on_unregistering_owner, true));

    mgr.tick();
    CHECK(g_retiring_fires == 1);
    CHECK(owner.freed == 2);
    mgr.tick();
    CHECK(g_retiring_fires == 1);
    CHECK(owner.freed == 2);
}

TEST_CASE("the callback time budget carries remaining work to later ticks") {
    g_slow_fires = 0;
    callback_manager mgr;
    recorder owner;
    mgr.register_callbacks(&owner);
    mgr.set_max_tick_budget(std::chrono::milliseconds(1));
    mgr.add_callback(&owner, make_result(on_slow, true));
    mgr.add_callback(&owner, make_result(on_slow, true));
    mgr.add_callback(&owner, make_result(on_slow, true));

    mgr.tick();
    CHECK(g_slow_fires == 1);
    CHECK(owner.freed == 1);
    mgr.tick();
    CHECK(g_slow_fires == 2);
    CHECK(owner.freed == 2);
    mgr.tick();
    CHECK(g_slow_fires == 3);
    CHECK(owner.freed == 3);
    mgr.unregister_callbacks(&owner);
}

TEST_CASE("a retired callback epoch cannot be revived while its frame stays registered") {
    g_fire_order.clear();
    callback_manager mgr;
    blocking_owner owner;
    owner.allow_frame = true;
    mgr.register_frame(&owner);
    mgr.register_callbacks(&owner);
    mgr.add_callback(&owner, make_result(on_a, false));
    const EOS_NotificationId retirement_marker = mgr.add_notification(
        &owner, make_result(on_b, false));
    REQUIRE(retirement_marker != EOS_INVALID_NOTIFICATIONID);

    std::thread tick_thread([&]() { mgr.tick(); });
    {
        std::unique_lock<std::mutex> lock(owner.mutex);
        while (!owner.callback_entered) {
            owner.changed.wait(lock);
        }
    }

    std::atomic<bool> unregister_finished(false);
    std::atomic<bool> register_finished(false);
    std::thread unregister_thread([&]() {
        mgr.unregister_callbacks(&owner);
        unregister_finished.store(true);
    });
    while (!mgr.notification_ids(&owner, type_id).empty()) {
        std::this_thread::yield();
    }
    std::thread register_thread([&]() {
        mgr.register_callbacks(&owner);
        register_finished.store(true);
    });

    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    CHECK_FALSE(unregister_finished.load());
    CHECK_FALSE(register_finished.load());
    {
        std::lock_guard<std::mutex> lock(owner.mutex);
        owner.allow_callback = true;
        owner.changed.notify_all();
    }

    tick_thread.join();
    unregister_thread.join();
    register_thread.join();
    CHECK(g_fire_order.empty());
    CHECK(owner.freed == 2);

    mgr.add_callback(&owner, make_result(on_b, true));
    mgr.tick();
    REQUIRE(g_fire_order.size() == 1);
    CHECK(g_fire_order[0] == 2);
    CHECK(owner.freed == 3);
    mgr.unregister_callbacks(&owner);
    mgr.unregister_frame(&owner);
}

TEST_CASE("reentrant unregister waits for other threads using the same owner generation") {
    callback_manager mgr;
    unregister_from_frame_owner owner(mgr);
    mgr.register_frame(&owner);
    mgr.register_callbacks(&owner);
    const EOS_NotificationId id = mgr.add_notification(&owner, make_owned_result());
    REQUIRE(id != EOS_INVALID_NOTIFICATIONID);

    std::thread remove_thread([&]() { mgr.remove_notification(&owner, id); });
    {
        std::unique_lock<std::mutex> lock(owner.mutex);
        while (!owner.free_entered) {
            owner.changed.wait(lock);
        }
    }

    std::thread tick_thread([&]() { mgr.tick(); });
    {
        std::unique_lock<std::mutex> lock(owner.mutex);
        while (!owner.frame_entered) {
            owner.changed.wait(lock);
        }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    {
        std::lock_guard<std::mutex> lock(owner.mutex);
        CHECK_FALSE(owner.unregister_returned);
        owner.allow_free = true;
        owner.changed.notify_all();
    }

    remove_thread.join();
    tick_thread.join();
    CHECK(owner.unregister_returned);
    CHECK(owner.freed == 1);
    mgr.unregister_frame(&owner);
}

TEST_CASE("RemoveNotify waits for an already leased handler to return") {
    callback_manager mgr;
    recorder owner;
    mgr.register_callbacks(&owner);
    blocking_notification_state state;
    g_blocking_notification = &state;

    const EOS_NotificationId id = mgr.add_notification(
        &owner, make_result(on_blocking_notification, false));
    REQUIRE(id != EOS_INVALID_NOTIFICATIONID);
    std::unique_ptr<frame_result> event = mgr.clone_notification(&owner, id);
    REQUIRE((event.get() != 0));
    mgr.queue_notification(&owner, id, std::move(event));

    std::thread tick_thread([&]() { mgr.tick(); });
    {
        std::unique_lock<std::mutex> lock(state.mutex);
        while (!state.entered) {
            state.changed.wait(lock);
        }
    }

    std::atomic<bool> remove_finished(false);
    std::thread remove_thread([&]() {
        mgr.remove_notification(&owner, id);
        remove_finished.store(true);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    CHECK_FALSE(remove_finished.load());
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        state.allow_return = true;
        state.changed.notify_all();
    }

    tick_thread.join();
    remove_thread.join();
    CHECK(remove_finished.load());
    CHECK(state.calls == 1);
    CHECK(owner.freed == 2);
    g_blocking_notification = 0;
    mgr.unregister_callbacks(&owner);
}

TEST_CASE("rejected callback and notification events release owned payloads") {
    callback_manager mgr;
    owning_recorder owner;

    mgr.add_callback(&owner, make_owned_result());
    CHECK(owner.freed == 1);

    mgr.register_callbacks(&owner);
    const EOS_NotificationId id = mgr.add_notification(&owner, make_owned_result());
    REQUIRE(id != EOS_INVALID_NOTIFICATIONID);
    std::unique_ptr<frame_result> event = mgr.clone_notification(&owner, id);
    REQUIRE((event.get() != 0));
    owned_callback_info* event_info = event->get_callback<owned_callback_info>();
    event_info->allocation = new int(7);

    mgr.remove_notification(&owner, id);
    CHECK(owner.freed == 2);
    mgr.queue_notification(&owner, id, std::move(event));
    CHECK(owner.freed == 3);
    mgr.unregister_callbacks(&owner);
}

TEST_CASE("an unready budget head rotates behind untouched callback work") {
    g_fire_order.clear();
    callback_manager mgr;
    slow_unready_owner owner;
    mgr.register_callbacks(&owner);
    mgr.set_max_tick_budget(std::chrono::milliseconds(1));
    mgr.add_callback(&owner, make_result(on_a, false));
    mgr.add_callback(&owner, make_result(on_b, true));

    mgr.tick();
    CHECK(g_fire_order.empty());
    CHECK(owner.readiness_checks == 1);
    mgr.tick();
    REQUIRE(g_fire_order.size() == 1);
    CHECK(g_fire_order[0] == 2);
    mgr.unregister_callbacks(&owner);
    CHECK(owner.freed == 2);
}

TEST_CASE("budget scheduling alternates callbacks and notifications") {
    g_fire_order.clear();
    callback_manager mgr;
    slow_unready_owner owner;
    mgr.register_callbacks(&owner);
    mgr.set_max_tick_budget(std::chrono::milliseconds(1));
    mgr.add_callback(&owner, make_result(on_a, false));
    const EOS_NotificationId id = mgr.add_notification(
        &owner, make_result(on_b, false));
    REQUIRE(id != EOS_INVALID_NOTIFICATIONID);
    std::unique_ptr<frame_result> event = mgr.clone_notification(&owner, id);
    REQUIRE((event.get() != 0));
    mgr.queue_notification(&owner, id, std::move(event));

    mgr.tick();
    CHECK(g_fire_order.empty());
    mgr.tick();
    REQUIRE(g_fire_order.size() == 1);
    CHECK(g_fire_order[0] == 2);
    mgr.remove_notification(&owner, id);
    mgr.unregister_callbacks(&owner);
}

TEST_CASE("slow frame housekeeping does not consume the callback delivery budget") {
    g_fire_order.clear();
    callback_manager mgr;
    slow_frame_owner owner;
    mgr.register_frame(&owner);
    mgr.register_callbacks(&owner);
    mgr.set_max_tick_budget(std::chrono::milliseconds(1));
    mgr.add_callback(&owner, make_result(on_a, true));

    mgr.tick();
    REQUIRE(g_fire_order.size() == 1);
    CHECK(g_fire_order[0] == 1);
    CHECK(owner.frames == 1);
    mgr.unregister_callbacks(&owner);
    mgr.unregister_frame(&owner);
}

TEST_CASE("unregister cannot pass a concurrent clear that is still freeing owner payloads") {
    callback_manager mgr;
    unregister_from_frame_owner owner(mgr);
    mgr.register_callbacks(&owner);
    mgr.add_callback(&owner, make_owned_result());

    std::thread clear_thread([&]() { mgr.clear(); });
    {
        std::unique_lock<std::mutex> lock(owner.mutex);
        while (!owner.free_entered) {
            owner.changed.wait(lock);
        }
    }

    std::atomic<bool> unregister_finished(false);
    std::thread unregister_thread([&]() {
        mgr.unregister_callbacks(&owner);
        unregister_finished.store(true);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    CHECK_FALSE(unregister_finished.load());
    {
        std::lock_guard<std::mutex> lock(owner.mutex);
        owner.allow_free = true;
        owner.changed.notify_all();
    }

    clear_thread.join();
    unregister_thread.join();
    CHECK(unregister_finished.load());
    CHECK(owner.freed == 1);
}

TEST_CASE("callback retention rejects newest overflow and preserves deferred work") {
    CHECK(callback_manager::default_callback_retention_limit() == 4096);
    CHECK(callback_manager::default_notification_retention_limit() == 4096);
    CHECK(g_bounded_allocations.load() == 0);
    g_bounded_fires.store(0);

    callback_manager mgr;
    bounded_recorder owner;
    mgr.register_callbacks(&owner);
    mgr.set_retention_limits(2, 2);
    mgr.set_max_tick_budget(std::chrono::milliseconds(1));

    CHECK(mgr.add_callback(&owner, make_bounded_result(false)));
    CHECK(mgr.add_callback(&owner, make_bounded_result(false)));
    CHECK_FALSE(mgr.add_callback(&owner, make_bounded_result(true)));

    CHECK(mgr.retained_callback_count() == 2);
    CHECK(owner.freed == 1);
    CHECK(g_bounded_allocations.load() == 2);

    // The first completion is kept and must be counted only once.
    mgr.tick();
    CHECK(owner.readiness_checks == 1);
    CHECK(mgr.retained_callback_count() == 2);
    CHECK(owner.freed == 1);
    CHECK(g_bounded_fires.load() == 0);

    owner.ready = true;
    mgr.tick();
    CHECK(mgr.retained_callback_count() == 1);
    CHECK(g_bounded_fires.load() == 1);

    // A drained slot accepts new work, while another producer burst is again rejected and cleaned.
    CHECK(mgr.add_callback(&owner, make_bounded_result(true)));
    CHECK_FALSE(mgr.add_callback(&owner, make_bounded_result(true)));
    CHECK(mgr.retained_callback_count() == 2);
    CHECK(owner.freed == 3);

    mgr.tick();
    CHECK(mgr.retained_callback_count() == 1);
    mgr.tick();
    CHECK(mgr.retained_callback_count() == 0);
    CHECK(g_bounded_fires.load() == 3);
    CHECK(owner.freed == 5);
    CHECK(g_bounded_allocations.load() == 0);
    mgr.unregister_callbacks(&owner);
}

TEST_CASE("a completion dropped at the limit leaves a warning") {
    callback_manager mgr;
    recorder owner;
    mgr.register_callbacks(&owner);
    mgr.set_retention_limits(1, 1);
    g_warnings.clear();
    logger::instance().set_level(EOS_ELogCategory::EOS_LC_ALL_CATEGORIES,
                                 EOS_ELogLevel::EOS_LOG_Verbose);
    logger::instance().set_callback(keep_warning);
    CHECK(mgr.add_callback(&owner, make_result(on_a, false)));
    CHECK(g_warnings.empty());
    CHECK_FALSE(mgr.add_callback(&owner, make_result(on_a, false)));
    CHECK(g_warnings.size() == 1);
    mgr.unregister_callbacks(&owner);
    CHECK_FALSE(mgr.add_callback(&owner, make_result(on_a, false)));
    CHECK(g_warnings.size() == 1);
    logger::instance().set_callback(0);
}

TEST_CASE("queued notification retention applies bounded backpressure and recovers") {
    CHECK(g_bounded_allocations.load() == 0);
    g_bounded_fires.store(0);

    callback_manager mgr;
    bounded_recorder owner;
    mgr.register_callbacks(&owner);
    mgr.set_retention_limits(2, 2);
    mgr.set_max_tick_budget(std::chrono::milliseconds(1));

    const EOS_NotificationId id =
        mgr.add_notification(&owner, make_bounded_result(false));
    REQUIRE(id != EOS_INVALID_NOTIFICATIONID);
    for (int i = 0; i < 5; ++i) {
        mgr.queue_notification(&owner, id, make_bounded_result(false));
    }

    CHECK(mgr.retained_notification_count() == 2);
    CHECK(owner.freed == 3);
    CHECK(g_bounded_allocations.load() == 3); // registration plus two accepted events

    // Only one slow event fits in this tick. The carried event remains charged exactly once.
    mgr.tick();
    CHECK(g_bounded_fires.load() == 1);
    CHECK(mgr.retained_notification_count() == 1);
    CHECK(owner.freed == 4);

    // Recovery admits exactly one replacement. A producer that keeps pushing is rejected safely.
    mgr.queue_notification(&owner, id, make_bounded_result(false));
    mgr.queue_notification(&owner, id, make_bounded_result(false));
    CHECK(mgr.retained_notification_count() == 2);
    CHECK(owner.freed == 5);
    CHECK(g_bounded_allocations.load() == 3);

    mgr.remove_notification(&owner, id);
    CHECK(mgr.retained_notification_count() == 0);
    CHECK(owner.freed == 8);
    CHECK(g_bounded_allocations.load() == 0);
    mgr.tick();
    CHECK(g_bounded_fires.load() == 1);
    mgr.unregister_callbacks(&owner);
}

TEST_CASE("live notification registrations are bounded and capacity recovers") {
    CHECK(callback_manager::default_notification_registration_limit() == 4096);

    callback_manager mgr;
    owning_recorder owner;
    mgr.register_callbacks(&owner);
    mgr.set_notification_registration_limit(2);

    const EOS_NotificationId first =
        mgr.add_notification(&owner, make_owned_result());
    const EOS_NotificationId second =
        mgr.add_notification(&owner, make_owned_result());
    REQUIRE(first != EOS_INVALID_NOTIFICATIONID);
    REQUIRE(second != EOS_INVALID_NOTIFICATIONID);
    CHECK(mgr.live_notification_registration_count() == 2);
    CHECK(mgr.retained_notification_count() == 0);

    CHECK(mgr.add_notification(&owner, make_owned_result()) ==
          EOS_INVALID_NOTIFICATIONID);
    CHECK(mgr.live_notification_registration_count() == 2);
    CHECK(owner.freed == 1);

    mgr.remove_notification(&owner, first);
    CHECK(mgr.live_notification_registration_count() == 1);
    const EOS_NotificationId after_remove =
        mgr.add_notification(&owner, make_owned_result());
    REQUIRE(after_remove != EOS_INVALID_NOTIFICATIONID);
    CHECK(mgr.live_notification_registration_count() == 2);

    mgr.remove_all_notifications(&owner);
    CHECK(mgr.live_notification_registration_count() == 0);
    CHECK(owner.freed == 4);

    REQUIRE(mgr.add_notification(&owner, make_owned_result()) !=
            EOS_INVALID_NOTIFICATIONID);
    REQUIRE(mgr.add_notification(&owner, make_owned_result()) !=
            EOS_INVALID_NOTIFICATIONID);
    mgr.unregister_callbacks(&owner);
    CHECK(mgr.live_notification_registration_count() == 0);
    CHECK(owner.freed == 6);

    mgr.register_callbacks(&owner);
    REQUIRE(mgr.add_notification(&owner, make_owned_result()) !=
            EOS_INVALID_NOTIFICATIONID);
    mgr.clear();
    CHECK(mgr.live_notification_registration_count() == 0);
    CHECK(owner.freed == 7);

    mgr.register_callbacks(&owner);
    const EOS_NotificationId after_clear =
        mgr.add_notification(&owner, make_owned_result());
    REQUIRE(after_clear != EOS_INVALID_NOTIFICATIONID);
    CHECK(mgr.live_notification_registration_count() == 1);
    mgr.remove_notification(&owner, after_clear);
    CHECK(mgr.live_notification_registration_count() == 0);
    CHECK(owner.freed == 8);
    mgr.unregister_callbacks(&owner);
}

TEST_CASE("a throwing completion leaves the one behind it for the next tick") {
    g_fire_order.clear();
    callback_manager mgr;
    recorder rec;
    mgr.register_callbacks(&rec);
    g_callback_manager = &mgr;
    g_callback_owner = &rec;
    REQUIRE(mgr.add_callback(&rec, make_result(on_queue_callback_then_throw, true)));
    REQUIRE(mgr.add_callback(&rec, make_result(on_b, true)));
    CHECK_THROWS_AS(mgr.tick(), callback_probe_exception);
    CHECK(g_fire_order.size() == 1);
    mgr.tick();
    CHECK(g_fire_order.size() == 3);
    mgr.unregister_callbacks(&rec);
}

TEST_CASE("a throwing notification leaves the one behind it for the next tick") {
    g_fire_order.clear();
    callback_manager mgr;
    recorder rec;
    mgr.register_callbacks(&rec);
    g_callback_manager = &mgr;
    g_callback_owner = &rec;
    const EOS_NotificationId id = mgr.add_notification(&rec, make_result(on_b, false));
    REQUIRE(id != EOS_INVALID_NOTIFICATIONID);
    REQUIRE(mgr.queue_notification(&rec, id, make_result(on_queue_callback_then_throw, true)));
    REQUIRE(mgr.queue_notification(&rec, id, make_result(on_b, true)));
    CHECK_THROWS_AS(mgr.tick(), callback_probe_exception);
    CHECK(g_fire_order.size() == 1);
    CHECK(rec.freed == 1);
    mgr.tick();
    CHECK(g_fire_order.size() == 3);
    mgr.unregister_callbacks(&rec);
}
