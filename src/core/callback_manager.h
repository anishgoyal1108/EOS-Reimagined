#ifndef EOSR_CORE_CALLBACK_MANAGER_H
#define EOSR_CORE_CALLBACK_MANAGER_H

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <exception>
#include <map>
#include <memory>
#include <mutex>
#include <cstdint>
#include <string>
#include <vector>

#include "eos_common.h"
#include "core/frame_result.h"
#include "core/i_run_callback.h"

namespace eosr {

// Drives the async model: per-tick frames, one-shot completion callbacks, and persistent
// notifications. Every call into an interface owner is protected by an owner-generation lease.
// Unregistering an owner retires that generation and waits for calls already in flight, while
// the owner methods themselves always run outside the manager's container lock.
class callback_manager {
public:
    callback_manager();

    // The production caps are deliberately high enough for normal SDK bursts while still
    // preventing a stalled game tick or adversarial producer from retaining memory without bound.
    static std::size_t default_callback_retention_limit();
    static std::size_t default_notification_retention_limit();
    static std::size_t default_notification_registration_limit();

    void register_frame(i_run_callback* owner);
    void unregister_frame(i_run_callback* owner);

    void register_callbacks(i_run_callback* owner);
    // Cancels and releases every one-shot callback, persistent notification, and queued
    // notification event owned by `owner`. Payload cleanup runs, but no game delegate fires.
    void unregister_callbacks(i_run_callback* owner);

    // Returns true only when the callback was retained. A false result has already been released
    // through the owner's free_callback hook, so callers that couple auxiliary pending state to
    // the frame_result can stop the operation without dereferencing that state again.
    bool add_callback(i_run_callback* owner, std::unique_ptr<frame_result> result);

    EOS_NotificationId add_notification(i_run_callback* owner,
                                        std::unique_ptr<frame_result> result,
                                        const char* event = 0);
    void remove_notification(i_run_callback* owner, EOS_NotificationId id);
    void remove_all_notifications(i_run_callback* owner);

    std::vector<EOS_NotificationId> notification_ids(i_run_callback* owner,
                                                      callback_type_id type_id);
    std::unique_ptr<frame_result> clone_notification(i_run_callback* owner,
                                                     EOS_NotificationId id);
    // `prioritize_before_callbacks` is bound atomically to this exact accepted event. Priority is
    // reserved for interface ordering contracts; a notification that requeues itself is
    // automatically downgraded so it cannot starve one-shot callbacks.
    // Returns false when it was dropped: no such registration, or the retention limit.
    bool queue_notification(i_run_callback* owner, EOS_NotificationId id,
                            std::unique_ptr<frame_result> result,
                            bool prioritize_before_callbacks = false);
    // Trace-only lookup: returns the stable opaque token without exposing a registration payload.
    std::string notification_trace_token(EOS_NotificationId id);

    void set_max_tick_budget(std::chrono::milliseconds budget);

    // Internal/test seam for applying tighter backpressure. Lowering a limit never evicts work
    // already accepted; new work is rejected and cleaned up until the retained count recovers.
    void set_retention_limits(std::size_t callbacks, std::size_t notifications);
    void set_notification_registration_limit(std::size_t registrations);
    std::size_t retained_callback_count();
    std::size_t retained_notification_count();
    std::size_t live_notification_registration_count();

    // Drop every registration and queued result. Calls already executing are allowed to finish;
    // no retired generation can be recreated by the end-of-tick deferred merge.
    void clear();

    // Run one frame. Nested calls are a no-op. Interface housekeeping/readiness/free hooks and
    // game delegates all execute without mutex_ held.
    void tick();

private:
    struct callback_info_head {
        EOS_EResult ResultCode;
        void* ClientData;
    };

    void record_callback_for(const frame_result& result);

    struct owner_state {
        explicit owner_state(i_run_callback* value)
            : owner(value), frame_registered(false), callbacks_registered(false),
              frame_unregistering(false), callbacks_unregistering(false), retired(false),
              frame_generation(1), callback_generation(1), active_calls(0) {
        }

        i_run_callback* owner;
        bool frame_registered;
        bool callbacks_registered;
        bool frame_unregistering;
        bool callbacks_unregistering;
        bool retired;
        std::uint64_t frame_generation;
        std::uint64_t callback_generation;
        std::size_t active_calls;
        std::condition_variable_any idle;
        std::condition_variable_any registration_changed;
    };

    typedef std::shared_ptr<owner_state> owner_state_ptr;

    struct notification_state {
        explicit notification_state(const owner_state_ptr& value)
            : owner(value), live(true), active_calls(0) {
        }

        owner_state_ptr owner;
        bool live;
        std::size_t active_calls;
        std::condition_variable_any idle;
    };

    typedef std::shared_ptr<notification_state> notification_state_ptr;

    enum class retention_kind {
        none,
        callback,
        notification
    };

    struct frame_registration {
        frame_registration();
        frame_registration(const owner_state_ptr& owner_value,
                           std::uint64_t generation_value);

        owner_state_ptr owner;
        std::uint64_t generation;
    };

    struct managed_result {
        managed_result();
        managed_result(const owner_state_ptr& owner_value, std::uint64_t generation_value,
                       EOS_NotificationId id_value,
                       const notification_state_ptr& notification_value,
                       std::unique_ptr<frame_result> result_value,
                       retention_kind retention_value = retention_kind::none);
        managed_result(managed_result&& other);
        managed_result& operator=(managed_result&& other);

        managed_result(const managed_result&) = delete;
        managed_result& operator=(const managed_result&) = delete;

        owner_state_ptr owner;
        std::uint64_t generation;
        EOS_NotificationId notification_id;
        notification_state_ptr notification;
        std::unique_ptr<frame_result> result;
        retention_kind retention;
        bool priority_notification;
    };

    struct notification_registration {
        notification_registration();
        notification_registration(const owner_state_ptr& owner_value,
                                  std::uint64_t generation_value,
                                  const notification_state_ptr& state_value,
                                  std::unique_ptr<frame_result> result_value);
        notification_registration(notification_registration&& other);
        notification_registration& operator=(notification_registration&& other);

        notification_registration(const notification_registration&) = delete;
        notification_registration& operator=(const notification_registration&) = delete;

        owner_state_ptr owner;
        std::uint64_t generation;
        notification_state_ptr state;
        std::unique_ptr<frame_result> result;
    };

    owner_state_ptr current_state_locked(i_run_callback* owner) const;
    owner_state_ptr ensure_state_locked(i_run_callback* owner);
    bool is_current_locked(const owner_state_ptr& state) const;
    owner_state_ptr wait_for_frame_slot_locked(
        std::unique_lock<std::recursive_mutex>& lock, i_run_callback* owner);
    owner_state_ptr wait_for_callback_slot_locked(
        std::unique_lock<std::recursive_mutex>& lock, i_run_callback* owner);
    bool callbacks_live_locked(const owner_state_ptr& state,
                               std::uint64_t generation) const;
    bool frame_live_locked(const owner_state_ptr& state,
                           std::uint64_t generation) const;
    void retire_if_unused_locked(const owner_state_ptr& state);
    void wait_until_idle_locked(std::unique_lock<std::recursive_mutex>& lock,
                                const owner_state_ptr& state);

    void remove_results_for_owner_locked(std::deque<managed_result>& queue,
                                         const owner_state_ptr& state,
                                         std::vector<managed_result>& discarded,
                                         EOS_NotificationId only_id = EOS_INVALID_NOTIFICATIONID,
                                         std::uint64_t generation = 0);
    void reserve_owner_call_locked(const owner_state_ptr& state);
    void reserve_owner_calls_locked(std::vector<managed_result>& results);
    void finish_owner_call(const owner_state_ptr& state);
    void reserve_notification_call_locked(const notification_state_ptr& state);
    void finish_notification_call(const notification_state_ptr& state);
    void wait_until_notification_idle_locked(
        std::unique_lock<std::recursive_mutex>& lock,
        const notification_state_ptr& state);
    void free_reserved_results(std::vector<managed_result>& results);
    std::size_t owner_calls_on_this_thread(const owner_state_ptr& state) const;
    bool owner_active_on_this_thread(i_run_callback* owner) const;
    bool any_owner_active_on_this_thread() const;
    std::size_t notification_calls_on_this_thread(
        const notification_state_ptr& state) const;
    bool any_notification_active_on_this_thread() const;
    void free_rejected_result(i_run_callback* owner,
                              std::unique_ptr<frame_result> result);
    void release_retention(managed_result& result);
    std::exception_ptr run_frame_owners(const std::vector<frame_registration>& frames);
    void deliver_queued(std::chrono::milliseconds budget, bool& prefer_notification,
                        std::size_t priority_promotions_remaining,
                        std::exception_ptr& callback_exception);
    void promote_priority_notifications_locked(std::size_t& notifications_remaining,
                                               std::size_t& priority_promotions_remaining,
                                               bool& defer_for_priority);
    // False when the chosen queue is empty and its count was set to zero.
    bool take_next_locked(std::size_t& callbacks_remaining, std::size_t& notifications_remaining,
                          bool& prefer_notification, bool& process_notification,
                          managed_result& item, bool& live);
    void deliver_notification(managed_result& item, const owner_state_ptr& call_owner, bool live,
                              std::exception_ptr& callback_exception);
    void deliver_callback(managed_result& item, const owner_state_ptr& call_owner, bool live,
                          std::exception_ptr& callback_exception);
    void merge_next_tick_locked(std::vector<managed_result>& discarded);
    void requeue_undelivered_locked(std::vector<managed_result>& discarded);

    std::map<i_run_callback*, owner_state_ptr> owners_;
    std::vector<frame_registration> frames_to_run_;
    std::deque<managed_result> callbacks_to_run_;
    std::deque<managed_result> callbacks_next_tick_;
    std::deque<managed_result> callbacks_in_flight_;
    std::map<i_run_callback*, std::map<EOS_NotificationId, notification_registration> >
        notifications_;
    std::deque<managed_result> queued_notifications_;
    std::deque<managed_result> notifications_in_flight_;
    std::chrono::milliseconds max_tick_budget_;
    std::size_t callback_retention_limit_;
    std::size_t notification_retention_limit_;
    std::size_t notification_registration_limit_;
    std::size_t retained_callbacks_;
    std::size_t retained_notifications_;
    std::size_t live_notification_registrations_;
    EOS_NotificationId next_notification_id_;
    bool next_delivery_is_notification_;
    bool notification_priority_requested_;
    bool ticking_;
    bool clearing_;
    std::condition_variable_any clear_finished_;
    std::recursive_mutex mutex_;
};

} // namespace eosr

#endif
