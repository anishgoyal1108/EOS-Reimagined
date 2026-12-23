#ifndef EOSR_FLAT_SHARED_H
#define EOSR_FLAT_SHARED_H

#include <cstddef>

#include "common/eos_names.h"
#include "common/types.h"
#include "core/frame_result.h"
#include "core/runtime.h"
#include "core/tracer.h"
#include "interfaces/callback_info.h"

namespace eosr {

template <class options_type>
i32 api_version(const options_type* options) {
    return options != 0 ? options->ApiVersion : 0;
}

template <class options_type>
bool supported_options(const options_type* options, i32 latest) {
    return options != 0 && version_ok(options->ApiVersion, latest);
}

// Takes the export's name, because __func__ in here would be the constructor's.
class sync_call : public trace_scope {
public:
    explicit sync_call(const char* name) : trace_scope(global_tracer(), name, 0, call_mode::sync) {}

    template <class options_type>
    sync_call(const char* name, const options_type* options)
        : trace_scope(global_tracer(), name, api_version(options), call_mode::sync) {}
};

class async_call : public trace_scope {
public:
    template <class options_type>
    async_call(const char* name, const options_type* options)
        : trace_scope(global_tracer(), name, api_version(options), call_mode::async) {}
};

inline EOS_EResult traced_out_result(trace_scope& scope, tracer& trace,
                                     EOS_EResult result, const void* out, field_id field,
                                     label_kind kind) {
    trace_return value =
        return_result(static_cast<i32>(result), result_name(result));
    if (result == EOS_EResult::EOS_Success && out != 0) {
        value.out.push_back(make_field(
            field, tv_label(trace.label_pointer(kind, out))));
    }
    scope.returns(value);
    return result;
}

// `target` is the export's lease on its interface, null when the handle was not valid.
template <class lease_type, class delegate_type>
void stub_async(const lease_type& target, void* client_data, delegate_type delegate,
                std::size_t info_size) {
    if (target != 0) {
        target->queue_stub_result(client_data, reinterpret_cast<completion_delegate>(delegate),
                                  info_size);
    }
}

} // namespace eosr

#endif
