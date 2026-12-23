#ifndef EOSR_INTERFACES_SESSIONS_SHARED_H
#define EOSR_INTERFACES_SESSIONS_SHARED_H

#include <chrono>
#include <string>
#include <vector>

#include "interfaces/callback_info.h"
#include "interfaces/sessions.h"

namespace eosr {

const callback_type_id cb_update = 1;
const callback_type_id cb_destroy = 2;
const callback_type_id cb_join = 3;
const callback_type_id cb_start = 4;
const callback_type_id cb_end = 5;
const callback_type_id cb_register = 6;
const callback_type_id cb_unregister = 7;
const callback_type_id cb_find = 8;
const callback_type_id cb_stub = 9;
const callback_type_id cb_notification = 10;
const callback_type_id cb_notify_join_accepted = 11;

// A search or a join that never hears back cannot hang forever.
constexpr std::chrono::milliseconds search_timeout(5000);
constexpr std::chrono::milliseconds join_timeout(5000);

// The versions that added the fields: an older game passes a shorter struct, and reading on is unsafe.
const i32 sessionsearch_find_with_local_user = 2;   // v1 is ApiVersion and nothing else
const i32 createsessionmod_with_session_id = 3;     // v2 added bPresenceEnabled, v3 added this
const i32 createsessionmod_with_sanctions = 4;      // and v5 added the allowed-platform pair

bool values_fit(const session_infos& infos);
bool read_attribute(const EOS_Sessions_AttributeData* data, session_attribute& out);
bool contains(const std::vector<std::string>& list, const std::string& value);
u32 open_slots_of(const session_infos& infos);
session_infos advertised(const session_infos& infos);

} // namespace eosr

#endif
