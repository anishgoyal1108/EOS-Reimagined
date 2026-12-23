#ifndef EOSR_FLAT_SHARED_H
#define EOSR_FLAT_SHARED_H

#include "common/types.h"
#include "core/runtime.h"
#include "core/tracer.h"

namespace eosr {

template <class options_type>
i32 api_version(const options_type* options) {
    return options != 0 ? options->ApiVersion : 0;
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

} // namespace eosr

#endif
