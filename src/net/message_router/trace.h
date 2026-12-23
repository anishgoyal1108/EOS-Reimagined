#ifndef EOSR_NET_MESSAGE_ROUTER_TRACE_H
#define EOSR_NET_MESSAGE_ROUTER_TRACE_H

#include <string>
#include <vector>

#include "core/label_registry.h"
#include "core/peer_fp.h"
#include "core/runtime.h"
#include "core/trace_event.h"
#include "core/tracer.h"

namespace eosr {

inline void net_record(const std::string& event, const std::vector<trace_field>& fields,
                       bool failure = false) {
    global_tracer().record_net(event, fields, failure);
}

inline trace_field peer_field(const std::string& peer_id) {
    return make_field(field_id::peer,
                      tv_label(global_tracer().label(label_kind::puid, peer_id)));
}

inline trace_field peer_fp_field(const std::string& peer_id) {
    return make_field(field_id::peer_fp, tv_fingerprint(peer_fingerprint(peer_id)));
}

inline void net_reason(const std::string& event, const std::string& peer_id, const char* reason,
                       bool proved, bool failure = false) {
    const tracer& trace = global_tracer();
    if (!trace.enabled()) {
        return;
    }
    std::vector<trace_field> fields;
    if (!peer_id.empty()) {
        fields.push_back(peer_field(peer_id));
        if (proved) {
            fields.push_back(peer_fp_field(peer_id));
        }
    }
    fields.push_back(make_field(field_id::reason, tv_enum(reason)));
    net_record(event, fields, failure);
}

} // namespace eosr

#endif
