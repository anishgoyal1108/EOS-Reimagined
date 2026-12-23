#ifndef EOSR_CORE_CALLBACK_MANAGER_SHARED_H
#define EOSR_CORE_CALLBACK_MANAGER_SHARED_H

#include "eos_common.h"

namespace eosr {

const EOS_NotificationId first_notification_id = 1;
const std::size_t production_callback_retention_limit = 4096;
const std::size_t production_notification_retention_limit = 4096;
const std::size_t production_notification_registration_limit = 4096;

} // namespace eosr

#endif
