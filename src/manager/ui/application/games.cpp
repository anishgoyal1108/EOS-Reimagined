#include "manager/ui/application.h"

#include <map>
#include <sstream>

#include <FL/Fl.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Hold_Browser.H>
#include <FL/Fl_Text_Buffer.H>
#include <FL/Fl_Text_Display.H>
#include <FL/fl_ask.H>

#include "manager/ui/application/shared.h"
#include "platform/manager_application.h"

namespace eosr {
namespace manager {
namespace ui {

const char* kind_name(eos_binary_kind kind) {
    if (kind == eos_binary_kind::windows_x86_64) return "Windows x64 DLL";
    if (kind == eos_binary_kind::linux_x86_64) return "Linux x86_64 shared object";
    return "Unknown binary";
}

namespace {

const char* install_state_name(installation_state state) {
    switch (state) {
        case installation_state::original: return "Original";
        case installation_state::installed_current: return "Installed (current)";
        case installation_state::installed_other_build: return "Installed (other build)";
        case installation_state::externally_changed: return "Externally changed";
        case installation_state::recovery_required: return "Recovery required";
        case installation_state::original_unknown: return "Original unknown";
        case installation_state::missing: return "Missing";
        case installation_state::ambiguous: return "Ambiguous";
        case installation_state::unwritable: return "Unwritable";
    }
    return "Unknown";
}

} // namespace

void manager_window::build_games_view(int x, int y, int w, int h) {
    Fl_Group* page = new Fl_Group(x, y, w, h, "Games"); page->color(paper);
    games_browser_ = new Fl_Hold_Browser(x + 16, y + 20, 330, h - 100);
    games_browser_->format_char(0);
    games_browser_->callback(games_select_cb, this);
    Fl_Button* discover = new Fl_Button(x + 16, y + h - 66, 156, 34, "Discover Steam");
    discover->callback(discover_cb, this);
    Fl_Button* manual = new Fl_Button(x + 184, y + h - 66, 162, 34, "Add game folder…");
    manual->callback(add_manual_cb, this);
    game_detail_ = new Fl_Text_Display(x + 368, y + 20, w - 386, h - 126);
    game_detail_->buffer(game_detail_buffer_); game_detail_->textfont(FL_COURIER);
    game_detail_->textsize(12); game_detail_->color(fl_rgb_color(247, 249, 245));
    install_button_ = new Fl_Button(x + 368, y + h - 92, 134, 34, "Install / Update");
    install_button_->callback(install_cb, this); install_button_->color(petrol);
    install_button_->labelcolor(FL_WHITE);
    restore_button_ = new Fl_Button(x + 512, y + h - 92, 102, 34, "Restore");
    restore_button_->callback(restore_cb, this);
    launch_button_ = new Fl_Button(x + 624, y + h - 92, 102, 34, "Launch");
    launch_button_->callback(launch_cb, this); launch_button_->color(moss);
    launch_button_->labelcolor(FL_WHITE);
    Fl_Button* configure = new Fl_Button(x + 736, y + h - 92, 112, 34, "Configure");
    configure->callback(configure_cb, this);
    Fl_Button* open = new Fl_Button(x + 858, y + h - 92, 150, 34, "Open game folder");
    open->callback(open_game_cb, this);
    page->end();
}

void manager_window::refresh_games() {
    games_browser_->clear();
    for (std::size_t i = 0; i < games_.size(); i++) {
        std::string label = games_[i].state.display_name;
        if (!games_[i].state.steam_app_id.empty()) label += "  ·  " + games_[i].state.steam_app_id;
        games_browser_->add(browser_item_label(label).c_str());
    }
    if (!games_.empty()) {
        if (selected_game_ >= games_.size()) selected_game_ = 0;
        games_browser_->value(static_cast<int>(selected_game_ + 1));
    }
    refresh_game_detail();
}

void manager_window::refresh_game_detail() {
    stored_game* game = selected_game();
    if (game == 0) {
        game_detail_buffer_->text(
            "FIRST RUN\n\nDiscover Steam libraries (including Flatpak Steam), or add a game "
            "folder manually. No game file changes until the final review.");
        install_button_->deactivate(); restore_button_->deactivate(); launch_button_->deactivate();
        return;
    }
    managed_target* target = active_target(*game);
    std::ostringstream text;
    text << game->state.display_name << "\n\nInstall root\n  " << game->state.install_root << "\n";
    text << "Source\n  " << (game->state.manual ? "Manual folder" :
        (game->state.install_kind == steam_install_kind::flatpak_linux ? "Flatpak Steam" :
                                                                        "Native Steam")) << "\n";
    if (target == 0) {
        text << "\nNo selected EOS target. Re-add or inspect this game manually.\n";
        install_button_->deactivate(); restore_button_->deactivate(); launch_button_->deactivate();
    } else {
        installation_probe probe;
        probe.target_path = target->path;
        probe.record_path = target_record_path(game->state, *target);
        probe.journal_path = target->path + ".eosr-journal.json";
        release_artifact artifact;
        const bool have_artifact = catalog_valid_ && catalog_artifact(catalog_, target->kind, artifact);
        if (have_artifact) probe.selected_artifact = artifact;
        for (std::size_t i = 0; i < catalog_.artifacts.size(); i++)
            if (catalog_.artifacts[i].kind == target->kind)
                probe.known_reimagined_sha256.push_back(catalog_.artifacts[i].sha256);
        probe.ambiguous = false;
        const std::map<std::string, installation_health>::const_iterator cached =
            installation_health_cache_.find(target->id);
        if (cached == installation_health_cache_.end()) {
            text << "\nSelected EOS target\n  " << target->path << "\n  " << kind_name(target->kind)
                 << "\n\nInstallation health\n  Inspecting on a bounded worker…"
                 << "\n\nRelease artifact\n  " <<
                    (have_artifact ? catalog_.release_id : catalog_error_);
            install_button_->deactivate();
            restore_button_->deactivate();
            launch_button_->deactivate();
            game_detail_buffer_->text(text.str().c_str());
            start_installation_inspection(target->id, probe);
            return;
        }
        const installation_health& health = cached->second;
        const game_action_policy actions =
            game_actions(health.state, have_artifact, !game->state.manual);
        text << "\nSelected EOS target\n  " << target->path << "\n  " << kind_name(target->kind)
             << "\n\nInstallation health\n  " << install_state_name(health.state);
        if (!health.detail.empty()) text << "\n  " << health.detail;
        if (!actions.next_action.empty()) text << "\n\nNext action\n  " << actions.next_action;
        text << "\n\nRelease artifact\n  " << (have_artifact ? catalog_.release_id : catalog_error_);
        install_button_->copy_label(actions.install_label.c_str());
        if (actions.install_update_enabled) install_button_->activate();
        else install_button_->deactivate();
        if (actions.restore_enabled) restore_button_->activate();
        else restore_button_->deactivate();
        if (actions.launch_enabled) launch_button_->activate();
        else launch_button_->deactivate();
    }
    game_detail_buffer_->text(text.str().c_str());
}

bool manager_window::install_or_update(bool launch_after) {
    stored_game* game = selected_game();
    managed_target* target = game == 0 ? 0 : active_target(*game);
    managed_instance* instance = game == 0 ? 0 : active_instance(*game);
    if (game == 0 || target == 0 || instance == 0) {
        set_status("Choose a game target and active instance first", true);
        return false;
    }
    release_artifact artifact;
    if (!catalog_valid_ || !catalog_artifact(catalog_, target->kind, artifact)) {
        set_status("ERROR · packaged release artifact is unavailable or unverified", true);
        return false;
    }
    if (manager_job_running()) {
        set_status("WAIT · another bounded manager job is still running");
        return false;
    }
    std::string path_error;
    if (!configure_runtime_path(game->state, *target, *instance, path_error)) {
        set_status("ERROR · " + path_error, true);
        return false;
    }
    if (!save_game(*game)) return false;

    installation_probe probe;
    probe.target_path = target->path;
    probe.record_path = target_record_path(game->state, *target);
    probe.journal_path = target->path + ".eosr-journal.json";
    probe.selected_artifact = artifact;
    probe.known_reimagined_sha256.push_back(artifact.sha256);
    probe.ambiguous = false;
    std::string random_error;
    const std::string transaction = platform::manager_random_id(random_error);
    if (transaction.empty()) {
        set_status("ERROR · transaction id unavailable: " + random_error, true);
        return false;
    }
    install_request install;
    install.transaction_id = transaction;
    install.release_id = catalog_.release_id;
    install.target_path = target->path;
    install.artifact = artifact;
    install.backup_path = target->path + ".eosr-original";
    install.journal_path = probe.journal_path;
    install.descriptor_path = join_path(parent_path(target->path), "eosr-bootstrap.json");
    install.record_path = probe.record_path;
    install.data_dir = instance->target_data_dir;
    update_request update;
    update.transaction_id = transaction;
    update.release_id = catalog_.release_id;
    update.record_path = probe.record_path;
    update.artifact = artifact;
    update.data_dir = instance->target_data_dir;

    if (worker_.joinable()) worker_.join();
    {
        std::lock_guard<std::mutex> lock(worker_mutex_);
        worker_job_ = worker_job::installation_transaction;
        worker_running_ = true;
        pending_target_id_ = target->id;
        pending_launch_after_install_ = launch_after;
        pending_launch_game_id_ = game->state.id;
        pending_launch_target_id_ = target->id;
        pending_launch_instance_id_ = instance->id;
    }
    installation_health_cache_.erase(target->id);
    install_button_->deactivate(); restore_button_->deactivate(); launch_button_->deactivate();
    set_status("TRANSACTION RUNNING · inspection, hashes, journal, and replacement are bounded");
    worker_ = std::thread([this, probe, install, update]() {
        const installation_health health = inspect_installation(probe, transaction_files_);
        install_result result;
        std::string action;
        if (health.state == installation_state::recovery_required) {
            action = "recover";
            result = recover_installation(probe.journal_path, transaction_files_);
        } else if (health.state == installation_state::original) {
            action = "install";
            result = install_release(install, transaction_files_);
        } else if (health.state == installation_state::installed_current ||
                   health.state == installation_state::installed_other_build) {
            action = "update";
            result = update_installation(update, transaction_files_);
        } else {
            action = "install";
            result.code = install_result_code::externally_changed;
            result.detail = health.detail.empty() ?
                "installation state has no safe automatic transition" : health.detail;
            result.target_is_reimagined =
                health.state == installation_state::original_unknown;
        }
        {
            std::lock_guard<std::mutex> lock(worker_mutex_);
            pending_installation_health_ = health;
            pending_install_result_ = result;
            pending_operation_action_ = action;
            worker_running_ = false;
        }
        Fl::awake(worker_awake, this);
    });
    return true;
}

void manager_window::restore_target() {
    stored_game* game = selected_game();
    managed_target* target = game == 0 ? 0 : active_target(*game);
    if (game == 0 || target == 0) {
        set_status("Choose a managed EOS target first", true);
        return;
    }
    if (manager_job_running()) {
        set_status("WAIT · another bounded manager job is still running");
        return;
    }
    if (fl_choice("Restore the hash-verified original EOS library? Changed or unknown files will "
                  "be left untouched.", "Cancel", "Restore", 0) != 1) return;
    const std::string record_path = target_record_path(game->state, *target);
    const std::string target_id = target->id;
    if (worker_.joinable()) worker_.join();
    {
        std::lock_guard<std::mutex> lock(worker_mutex_);
        worker_job_ = worker_job::restore_transaction;
        worker_running_ = true;
        pending_target_id_ = target_id;
        pending_operation_action_ = "restore";
        pending_launch_after_install_ = false;
    }
    installation_health_cache_.erase(target_id);
    install_button_->deactivate(); restore_button_->deactivate(); launch_button_->deactivate();
    set_status("RESTORING · live, backup, journal, and descriptor hashes are being verified");
    worker_ = std::thread([this, record_path]() {
        const install_result restored = restore_installation(record_path, transaction_files_);
        {
            std::lock_guard<std::mutex> lock(worker_mutex_);
            pending_install_result_ = restored;
            worker_running_ = false;
        }
        Fl::awake(worker_awake, this);
    });
}

void manager_window::add_manual_game() {
    show_first_run_wizard(false);
    wizard_choose_manual();
}

void manager_window::open_game_folder() {
    stored_game* game = selected_game();
    if (game == 0) return;
    const platform::manager_action_result opened =
        platform::manager_open_location(game->state.install_root, false);
    set_status(opened.ok ? "OPEN REQUEST ACCEPTED · game folder" :
                           "OPEN FAILED · " + opened.detail, !opened.ok);
}

void manager_window::games_select_cb(Fl_Widget*, void* self) {
    manager_window* window = static_cast<manager_window*>(self);
    const int selected = window->games_browser_->value() - 1;
    if (selected >= 0 && static_cast<std::size_t>(selected) < window->games_.size()) {
        window->selected_game_ = static_cast<std::size_t>(selected);
        window->selected_instance_ = 0;
    }
    window->refresh_game_detail(); window->refresh_instances();
}

void manager_window::discover_cb(Fl_Widget*, void* self) {
    manager_window* window = static_cast<manager_window*>(self);
    if (window->wizard_window_ == 0) window->show_first_run_wizard(true);
    else window->start_steam_discovery();
}

void manager_window::add_manual_cb(Fl_Widget*, void* self) {
    static_cast<manager_window*>(self)->add_manual_game();
}
void manager_window::install_cb(Fl_Widget*, void* self) {
    static_cast<manager_window*>(self)->install_or_update();
}
void manager_window::restore_cb(Fl_Widget*, void* self) {
    static_cast<manager_window*>(self)->restore_target();
}
void manager_window::launch_cb(Fl_Widget*, void* self) {
    static_cast<manager_window*>(self)->launch_game();
}
void manager_window::configure_cb(Fl_Widget*, void* self) {
    static_cast<manager_window*>(self)->configure_instance();
}
void manager_window::open_game_cb(Fl_Widget*, void* self) {
    static_cast<manager_window*>(self)->open_game_folder();
}

} // namespace ui
} // namespace manager
} // namespace eosr
