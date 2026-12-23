#ifndef EOSR_MANAGER_UI_APPLICATION_SHARED_H
#define EOSR_MANAGER_UI_APPLICATION_SHARED_H

#include <string>

#include <FL/Fl.H>
#include <FL/fl_draw.H>

#include "manager/configuration_model.h"
#include "manager/install_transaction.h"
#include "manager/target_inspection.h"

namespace eosr {
namespace manager {
namespace ui {

const Fl_Color canvas = fl_rgb_color(238, 242, 239);
const Fl_Color paper = fl_rgb_color(250, 251, 247);
const Fl_Color ink = fl_rgb_color(26, 48, 50);
const Fl_Color muted = fl_rgb_color(83, 101, 99);
const Fl_Color petrol = fl_rgb_color(25, 73, 76);
const Fl_Color orange = fl_rgb_color(211, 103, 54);
const Fl_Color moss = fl_rgb_color(66, 111, 86);
const Fl_Color danger = fl_rgb_color(154, 55, 48);

std::string join_path(const std::string& left, const std::string& right);
std::string parent_path(const std::string& path);
const char* kind_name(eos_binary_kind kind);
const char* install_code_name(install_result_code code);
bool configuration_dialog(manager_configuration& configuration, bool malformed,
                          bool& replace_confirmed);

} // namespace ui
} // namespace manager
} // namespace eosr

#endif
