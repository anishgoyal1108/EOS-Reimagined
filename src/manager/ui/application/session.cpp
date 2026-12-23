#include "manager/ui/application.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Hold_Browser.H>

#include "manager/instance_service.h"
#include "manager/manager_paths.h"
#include "manager/ui/application/shared.h"
#include "manager/zip_writer.h"
#include "platform/manager_application.h"

namespace eosr {
namespace manager {
namespace ui {

namespace {

// Human-readable label for a session member's advertised launch state (ADR 0003 §3).
const char* launch_state_label(launch_state state) {
    switch (state) {
        case launch_state::idle: return "idle";
        case launch_state::installed: return "installed";
        case launch_state::launching: return "launching";
        case launch_state::running: return "running";
        case launch_state::exited: return "exited";
        case launch_state::launch_failed: return "launch failed";
    }
    return "idle";
}

} // namespace

void manager_window::build_session_view(int x, int y, int w, int h) {
    Fl_Group* page = new Fl_Group(x, y, w, h, "Session"); page->color(paper);
    Fl_Box* heading = new Fl_Box(x + 16, y + 16, 680, 22, "Managed session (LAN)");
    heading->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    heading->labelfont(FL_HELVETICA_BOLD); heading->labelsize(15); heading->labelcolor(ink);

    session_roster_ = new Fl_Hold_Browser(x + 16, y + 46, 360, h - 128);
    session_roster_->format_char(0);

    session_info_ = new Fl_Box(x + 398, y + 46, w - 416, 40,
        "Session stopped. Start or Join to advertise on the manager-session port range.");
    session_info_->align(FL_ALIGN_LEFT | FL_ALIGN_TOP | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
    session_info_->labelfont(FL_COURIER); session_info_->labelsize(12); session_info_->labelcolor(ink);

    Fl_Box* legend = new Fl_Box(x + 398, y + 96, w - 416, h - 204,
        "Peers on your subnet who share this session token appear above with their live game "
        "launch state \xE2\x80\x94 idle, installed, launching, running, or launch failed \xE2\x80\x94 "
        "so you can see who got the game running without asking.\n\n"
        "\"Share my log\" packs the SELECTED completed diagnostic run through the deny-by-default "
        "sanitizer, zips the sanitized bundle, and offers it to everyone in the session; a raw run "
        "directory is never sent.\n\n"
        "Logs peers share with you are verified and saved locally under received-logs and are never "
        "opened automatically. The sharing toggle takes effect when the session is (re)started.");
    legend->align(FL_ALIGN_LEFT | FL_ALIGN_TOP | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
    legend->labelcolor(muted); legend->labelsize(12);

    const int by = y + h - 92;
    session_start_button_ = new Fl_Button(x + 16, by, 150, 34, "Start / Join session");
    session_start_button_->callback(session_start_cb, this);
    session_start_button_->color(petrol); session_start_button_->labelcolor(FL_WHITE);
    session_leave_button_ = new Fl_Button(x + 174, by, 90, 34, "Leave");
    session_leave_button_->callback(session_leave_cb, this);
    session_share_button_ = new Fl_Button(x + 272, by, 130, 34, "Share my log");
    session_share_button_->callback(session_share_cb, this);
    Fl_Button* received = new Fl_Button(x + 410, by, 160, 34, "Open received logs");
    received->callback(session_received_cb, this);
    session_sharing_toggle_ = new Fl_Check_Button(x + 586, by + 4, 260, 26,
                                                  "Share my logs with the session");
    session_sharing_toggle_->value(1);
    session_sharing_toggle_->labelcolor(ink);
    session_sharing_toggle_->tooltip(
        "When on, this manager may offer and receive sanitized logs. "
        "Takes effect when the session is (re)started.");
    page->end();
    refresh_session_roster();
}

void manager_window::refresh_session_roster() {
    if (session_roster_ == 0) return;
    session_roster_->clear();
    const bool running = session_.is_running();
    std::size_t peer_count = 0;
    if (running) {
        const std::string self = "You  ·  " +
            std::string(launch_state_label(session_.local_state()));
        session_roster_->add(browser_item_label(self).c_str());
        const std::vector<session_member> roster = session_.roster();
        peer_count = roster.size();
        for (std::size_t i = 0; i < roster.size(); i++) {
            const session_member& member = roster[i];
            std::string name = member.display_name.empty() ?
                (member.member_id.size() > 12 ? member.member_id.substr(0, 12) : member.member_id) :
                member.display_name;
            session_roster_->add(browser_item_label(
                name + "  ·  " + launch_state_label(member.state)).c_str());
        }
    }
    if (session_start_button_ != 0) {
        if (running || selected_game() == 0) session_start_button_->deactivate();
        else session_start_button_->activate();
    }
    if (session_leave_button_ != 0) {
        if (running) session_leave_button_->activate(); else session_leave_button_->deactivate();
    }
    if (session_share_button_ != 0) {
        if (running) session_share_button_->activate(); else session_share_button_->deactivate();
    }
    if (session_info_ != 0) {
        std::string info;
        if (running) {
            const std::string id = session_.local_member_id();
            info = "Session active · id " + (id.size() > 12 ? id.substr(0, 12) : id) +
                   " · sharing " + (session_.is_running() &&
                                    session_sharing_toggle_ != 0 &&
                                    session_sharing_toggle_->value() ? "on" : "off") +
                   " · peers " + std::to_string(peer_count);
        } else {
            info = "Session stopped. Start or Join to advertise on the manager-session port range.";
        }
        session_info_->copy_label(info.c_str());
    }
}

void manager_window::start_session() {
    if (session_.is_running()) return;
    stored_game* game = selected_game();
    if (game == 0) {
        set_status("SESSION · choose a managed game first", true);
        return;
    }
    manager_session_config config;
    config.display_name = "Manager";
    const managed_instance* instance = active_instance(*game);
    if (instance != 0) {
        manager_configuration configuration;
        std::string bytes;
        std::string error;
        bool malformed = false;
        if (load_instance_configuration(*instance, configuration, bytes, malformed, error) &&
            !malformed && !configuration.display_name.empty())
            config.display_name = configuration.display_name;
    }
    config.app_id = game->state.steam_app_id;
    config.session_token.clear(); // empty -> defaults to the app id under test
    config.identity_key_path = join_path(root_, "manager-identity.key");
    config.received_logs_dir = join_path(root_, "received-logs");
    config.log_sharing_enabled = session_sharing_toggle_ != 0 &&
                                 session_sharing_toggle_->value() != 0;
    session_.set_config(config);
    if (!session_.start()) {
        set_status("SESSION FAILED · per-manager identity or socket setup was refused", true);
        refresh_session_roster();
        return;
    }
    Fl::remove_timeout(session_tick_cb, this);
    Fl::add_timeout(0.5, session_tick_cb, this);
    refresh_session_roster();
    set_status("SESSION ACTIVE · advertising on the manager-session port range");
}

void manager_window::leave_session() {
    Fl::remove_timeout(session_tick_cb, this);
    session_.stop();
    refresh_session_roster();
    set_status("SESSION LEFT · manager-session transport stopped");
}

void manager_window::session_tick() {
    session_.tick();
    const std::vector<session_event> events = session_.drain_events();
    for (std::size_t i = 0; i < events.size(); i++) {
        const session_event& event = events[i];
        const std::string peer = event.member.display_name.empty() ?
            std::string("peer") : event.member.display_name;
        if (event.type == session_event_type::log_received)
            set_status("LOG RECEIVED · verified sanitized zip saved to " + event.log_path);
        else if (event.type == session_event_type::log_offer_received)
            set_status("LOG OFFERED · " + peer + " offered \"" + event.log_label + "\"");
        else if (event.type == session_event_type::log_send_complete)
            set_status("LOG SENT · " + peer + " acknowledged the shared log");
        else if (event.type == session_event_type::log_declined)
            set_status("LOG DECLINED · " + peer + " declined the shared log");
        else if (event.type == session_event_type::log_save_failed)
            set_status("LOG NOT SAVED · could not write " + event.log_path, true);
    }
    refresh_session_roster();
    if (session_.is_running()) Fl::repeat_timeout(0.5, session_tick_cb, this);
}

void manager_window::share_my_log() {
    if (!session_.is_running()) {
        set_status("SHARE UNAVAILABLE · start or join a session first", true);
        return;
    }
    if (manager_job_running()) {
        set_status("WAIT · log sharing is locked while a bounded manager job runs");
        return;
    }
    if (selected_run_ >= runs_.size()) {
        set_status("SHARE · choose a diagnostic run first", true);
        return;
    }
    const run_summary run = runs_[selected_run_];
    if (run.status != diagnostic_run_status::completed) {
        set_status("SHARE REFUSED · only a completed diagnostic run can be shared", true);
        return;
    }
    std::string random_error;
    const std::string id = platform::manager_random_id(random_error);
    if (id.empty()) {
        set_status("SHARE FAILED · sanitized destination unavailable: " + random_error, true);
        return;
    }
    // Only the cleaned copy is shared, never the run's own folder.
    support_bundle_request request;
    request.run_directory = run.directory;
    request.bundle_directory = run.directory + "-share-" + id.substr(0, 8);
    request.generated_utc = platform::manager_utc_now();
    const support_bundle_result bundle = create_support_bundle(request, run_files_);
    if (bundle.code != support_bundle_code::created || !bundle.shareable) {
        set_status("SHARE REFUSED · bundle not shareable: " + bundle.detail, true);
        return;
    }
    std::vector<zip_entry> entries;
    if (!gather_zip_entries(run_files_, bundle.directory, 8192, 64u * 1024u * 1024u, 32, entries)) {
        set_status("SHARE FAILED · sanitized bundle could not be gathered into an archive", true);
        return;
    }
    std::vector<u8> zip_bytes;
    if (!build_zip(entries, zip_bytes)) {
        set_status("SHARE FAILED · sanitized archive exceeded bounds", true);
        return;
    }
    const bool offered = session_.share_log(zip_bytes, run.run_id);
    record_operation("session_share_log", run.run_id, offered ? "offered" : "refused", offered);
    if (!offered)
        set_status("SHARE REFUSED · this session runs with log sharing off, or the zip is over 64 MiB",
                   true);
    else
        set_status("SHARING LOG · sanitized zip offered to the session (" +
                   std::to_string(static_cast<unsigned long>(zip_bytes.size())) + " bytes)");
    refresh_session_roster();
}

void manager_window::open_received_logs() {
    const std::string dir = join_path(root_, "received-logs");
    std::string error;
    platform::manager_ensure_private_directory(dir, error);
    const platform::manager_action_result opened = platform::manager_open_location(dir, false);
    set_status(opened.ok ? "OPEN REQUEST ACCEPTED · received logs" :
                           "OPEN FAILED · " + opened.detail, !opened.ok);
}

void manager_window::session_tick_cb(void* self) {
    static_cast<manager_window*>(self)->session_tick();
}

void manager_window::session_start_cb(Fl_Widget*, void* self) {
    static_cast<manager_window*>(self)->start_session();
}
void manager_window::session_leave_cb(Fl_Widget*, void* self) {
    static_cast<manager_window*>(self)->leave_session();
}
void manager_window::session_share_cb(Fl_Widget*, void* self) {
    static_cast<manager_window*>(self)->share_my_log();
}
void manager_window::session_received_cb(Fl_Widget*, void* self) {
    static_cast<manager_window*>(self)->open_received_logs();
}

} // namespace ui
} // namespace manager
} // namespace eosr
