#include "manager/ui/application.h"

#include <cstring>
#include <sstream>

#include <FL/Fl.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Text_Buffer.H>
#include <FL/Fl_Text_Display.H>

#include "manager/manager_info.h"
#include "manager/manager_paths.h"
#include "manager/ui/application/shared.h"
#include "platform/manager_application.h"

namespace eosr {
namespace manager {
namespace ui {

void manager_window::build_health_view(int x, int y, int w, int h) {
    Fl_Group* page = new Fl_Group(x, y, w, h, "Settings / Health"); page->color(paper);
    health_detail_ = new Fl_Text_Display(x + 16, y + 20, w - 32, h - 112);
    health_detail_->buffer(health_detail_buffer_); health_detail_->textfont(FL_COURIER);
    health_detail_->textsize(12);
    const int by = y + h - 76;
    Fl_Button* refresh = new Fl_Button(x + 16, by, 112, 34, "Recheck");
    refresh->callback(health_refresh_cb, this);
    Fl_Button* copy = new Fl_Button(x + 138, by, 142, 34, "Copy system report");
    copy->callback(health_copy_cb, this);
    Fl_Button* open = new Fl_Button(x + 290, by, 166, 34, "Open manager data");
    open->callback(health_open_cb, this);
    page->end();
}

void manager_window::refresh_health() {
    std::ostringstream text;
    text << application_name() << "\n" << build_id() << "\n\nManager data\n  " <<
        (root_.empty() ? "unavailable" : root_) << "\nExecutable\n  " <<
        platform::manager_executable_path() << "\n\nRelease catalog\n  " <<
        (catalog_valid_ ? catalog_.release_id : catalog_error_);
    if (catalog_valid_) {
        for (std::size_t i = 0; i < catalog_.artifacts.size(); i++)
            text << "\n  verified: " << kind_name(catalog_.artifacts[i].kind) << " · "
                 << catalog_.artifacts[i].sha256;
    }
    text << "\n\nManaged games\n  " << games_.size()
         << "\nDiscovered Steam games (last scan)\n  " << discovered_games_.size();
    if (!discovered_steam_.empty()) {
        text << "\n\nSteam installations and libraries";
        for (std::size_t i = 0; i < discovered_steam_.size(); i++) {
            text << "\n  " << discovered_steam_[i].root;
            for (std::size_t j = 0; j < discovered_steam_[i].libraries.size(); j++)
                text << "\n    library: " << discovered_steam_[i].libraries[j];
        }
    }
    if (!root_.empty()) text << "\n\nManager log directory\n  " << join_path(root_, "logs");
    text << "\n\nSafety policy\n  localconfig.vdf is never edited\n  no undocumented Steam IPC\n"
            "  unknown backups and changed files are never overwritten\n"
            "  support bundles are shareable only after deny-by-default sanitization";
    if (!health_diagnostics_.empty()) {
        text << "\n\nState diagnostics";
        for (std::size_t i = 0; i < health_diagnostics_.size(); i++)
            text << "\n  " << health_diagnostics_[i];
    }
    health_detail_buffer_->text(text.str().c_str());
}

void manager_window::copy_health_report() {
    const char* text = health_detail_buffer_->text();
    if (text == 0) return;
    Fl::copy(text, static_cast<int>(std::strlen(text)), 1);
    set_status("COPIED · system report is on the clipboard");
}

void manager_window::health_refresh_cb(Fl_Widget*, void* self) {
    manager_window* window = static_cast<manager_window*>(self);
    if (window->manager_job_running()) {
        window->set_status("WAIT · the current bounded manager job must finish before recheck");
        return;
    }
    window->load_release_catalog();
    window->refresh_all();
    if (!window->manager_job_running())
        window->set_status("RECHECKED · persisted state, packaged artifacts, and diagnostic runs");
}
void manager_window::health_copy_cb(Fl_Widget*, void* self) {
    static_cast<manager_window*>(self)->copy_health_report();
}
void manager_window::health_open_cb(Fl_Widget*, void* self) {
    manager_window* window = static_cast<manager_window*>(self);
    const platform::manager_action_result opened =
        platform::manager_open_location(window->root_, false);
    window->set_status(opened.ok ? "OPEN REQUEST ACCEPTED · manager data" :
                                  "OPEN FAILED · " + opened.detail, !opened.ok);
}

} // namespace ui
} // namespace manager
} // namespace eosr
