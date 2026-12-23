#ifndef EOSR_CORE_STUB_COMPLETION_H
#define EOSR_CORE_STUB_COMPLETION_H

#include <cstddef>

#include "eos_common.h"

#include "core/frame_result.h"

namespace eosr {

// A call we have not built still answers through the engine; `info_size` is the size of its callback info.

// Delivered on the next tick, because a game that waits for this callback would wait for ever.
void stub_complete(void* client_data, completion_delegate delegate, std::size_t info_size);

// Queue a completion whose EOS_*CallbackInfo the caller has filled; it is copied.
void stub_complete_with(completion_delegate delegate, const void* info, std::size_t info_size);

// It never fires, but the game gets a real id for its Remove call.
EOS_NotificationId stub_add_notification(void* client_data, completion_delegate delegate,
                                         std::size_t info_size, const char* event);
void stub_remove_notification(EOS_NotificationId id);

trace_return stub_not_implemented_return();
trace_return stub_notification_return(EOS_NotificationId id);

} // namespace eosr

#endif
