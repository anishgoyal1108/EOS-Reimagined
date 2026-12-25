#ifndef EOSR_MANAGER_UI_APPLICATION_SHARED_H
#define EOSR_MANAGER_UI_APPLICATION_SHARED_H

#include <string>

#include <FL/Fl.H>

#include "manager/configuration_model.h"
#include "manager/install_transaction.h"
#include "manager/target_inspection.h"
#include "ui/palette.h"

namespace eosr {
namespace manager {
namespace ui {

using namespace ::eosr::ui::palette;

const char* kind_name(eos_binary_kind kind);
bool configuration_dialog(manager_configuration& configuration, bool malformed,
                          bool& replace_confirmed);

} // namespace ui
} // namespace manager
} // namespace eosr

#endif
