#include "core/stub_completion.h"

#include <cstring>
#include <memory>

#include "common/eos_names.h"
#include "core/callback_manager.h"
#include "core/i_run_callback.h"
#include "core/platform.h"
#include "core/runtime.h"
#include "core/tracer.h"

namespace eosr {

namespace {

// The prefix every completion's EOS_*CallbackInfo shares.
struct callback_info_head {
    EOS_EResult ResultCode;
    void* ClientData;
};

// One owner for every stubbed completion. It has no state to run and nothing in a payload to free:
// a stub's payload is plain zeroed bytes, never a heap field we duplicated.
class stub_owner : public i_run_callback {
public:
    bool cb_run_frame() override { return false; }
    bool run_callbacks(frame_result&) override { return false; }
    void free_callback(frame_result&) override {}
};

stub_owner& owner() {
    static stub_owner the_owner;
    return the_owner;
}

// Stubs run through the live platform's async engine, so they deliver on its tick like anything else.
// Before EOS_Platform_Create there is nowhere to queue, and a game cannot have a handle to call us
// with anyway.
class leased_engine {
public:
    leased_engine() : lease_(platform_acquire_current()), value_(0) {
        if (lease_ && lease_.get()->is_created()) {
            value_ = &lease_.get()->callbacks();
        }
    }
    callback_manager* operator->() const { return value_; }
    operator callback_manager*() const { return value_; }
private:
    platform_lease lease_;
    callback_manager* value_;
};

leased_engine engine() { return leased_engine(); }

// Queue a payload of info_size bytes: the first filled_size from info, the rest zero.
void queue_completion(completion_delegate delegate, const void* info, std::size_t filled_size,
                      std::size_t info_size) {
    leased_engine callbacks = engine();
    if (callbacks == 0 || delegate == 0) {
        return;
    }
    callbacks->register_callbacks(&owner());
    std::unique_ptr<frame_result> result(new frame_result());
    std::memcpy(result->create_callback(0, info_size, delegate), info, filled_size);
    result->set_done(true);
    callbacks->add_callback(&owner(), std::move(result));
}

} // namespace

void stub_complete(void* client_data, completion_delegate delegate, std::size_t info_size) {
    const callback_info_head head = {EOS_EResult::EOS_NotImplemented, client_data};
    if (info_size >= sizeof(head)) {
        queue_completion(delegate, &head, sizeof(head), info_size);
    }
}

void stub_complete_with(completion_delegate delegate, const void* info, std::size_t info_size) {
    queue_completion(delegate, info, info_size, info_size);
}

EOS_NotificationId stub_add_notification(void* client_data, completion_delegate delegate,
                                         std::size_t info_size, const char* event) {
    leased_engine callbacks = engine();
    if (callbacks == 0 || delegate == 0) {
        return EOS_INVALID_NOTIFICATIONID;
    }
    callbacks->register_callbacks(&owner());
    // The payload is left zeroed. A notification info does *not* share the completion prefix -- it
    // begins with its own fields -- and this one never fires, so writing into it would be guessing at
    // a layout for no reason.
    (void)client_data;
    std::unique_ptr<frame_result> result(new frame_result());
    result->create_callback(0, info_size, delegate);
    return callbacks->add_notification(&owner(), std::move(result), event);
}

void stub_remove_notification(EOS_NotificationId id) {
    leased_engine callbacks = engine();
    if (callbacks != 0) {
        callbacks->remove_notification(&owner(), id);
    }
}

trace_return stub_not_implemented_return() {
    const EOS_EResult result = EOS_EResult::EOS_NotImplemented;
    return return_result(static_cast<i32>(result), result_name(result));
}

trace_return stub_notification_return(EOS_NotificationId id) {
    leased_engine callbacks = engine();
    if (callbacks == 0 || id == EOS_INVALID_NOTIFICATIONID) {
        return return_null_notification_id();
    }
    const std::string token = callbacks->notification_trace_token(id);
    if (token.empty()) {
        return return_null_notification_id();
    }
    tracer& trace = global_tracer();
    if (!trace.enabled()) {
        return return_null_notification_id();
    }
    return return_notification_id(trace.label(label_kind::notif, token));
}

} // namespace eosr
