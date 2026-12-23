#include "core/callback_manager.h"

#include <utility>

#include "core/callback_manager/shared.h"

namespace eosr {

std::size_t callback_manager::default_callback_retention_limit() {
    return production_callback_retention_limit;
}

std::size_t callback_manager::default_notification_retention_limit() {
    return production_notification_retention_limit;
}

std::size_t callback_manager::default_notification_registration_limit() {
    return production_notification_registration_limit;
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

} // namespace eosr
