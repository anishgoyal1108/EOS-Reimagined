#include "manager/ui/application.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Text_Buffer.H>
#include <FL/Fl_Text_Display.H>

#include "manager/manager_info.h"
#include "manager/operation_log.h"
#include "manager/state_store.h"
#include "manager/ui/application/shared.h"
#include "platform/manager_application.h"
#include "platform/proton_paths.h"

namespace eosr {
namespace manager {
namespace ui {

std::string join_path(const std::string& left, const std::string& right) {
    if (left.empty()) return right;
    const bool windows = left.find('\\') != std::string::npos && left.find('/') == std::string::npos;
    const char separator = windows ? '\\' : '/';
    const char last = left[left.size() - 1];
    return last == '/' || last == '\\' ? left + right : left + separator + right;
}

std::string parent_path(const std::string& path) {
    const std::string::size_type at = path.find_last_of("/\\");
    if (at == std::string::npos) return std::string();
    return at == 0 ? path.substr(0, 1) : path.substr(0, at);
}

const char* install_code_name(install_result_code code) {
    switch (code) {
        case install_result_code::installed: return "installed";
        case install_result_code::restored: return "restored";
        case install_result_code::invalid_request: return "invalid_request";
        case install_result_code::target_missing: return "target_missing";
        case install_result_code::target_unsafe: return "target_unsafe";
        case install_result_code::target_unwritable: return "target_unwritable";
        case install_result_code::target_in_use: return "target_in_use";
        case install_result_code::artifact_invalid: return "artifact_invalid";
        case install_result_code::sidecar_exists: return "sidecar_exists";
        case install_result_code::backup_failed: return "backup_failed";
        case install_result_code::journal_failed: return "journal_failed";
        case install_result_code::stage_failed: return "stage_failed";
        case install_result_code::target_changed: return "target_changed";
        case install_result_code::replace_failed: return "replace_failed";
        case install_result_code::descriptor_failed: return "descriptor_failed";
        case install_result_code::record_failed: return "record_failed";
        case install_result_code::state_invalid: return "state_invalid";
        case install_result_code::externally_changed: return "externally_changed";
        case install_result_code::backup_invalid: return "backup_invalid";
        case install_result_code::recovery_required: return "recovery_required";
        case install_result_code::cleanup_incomplete: return "cleanup_incomplete";
    }
    return "unknown";
}

manager_window::manager_window(bool smoke_test)
    : Fl_Double_Window(1080, 720), smoke_test_(smoke_test),
      ready_(false), catalog_valid_(false), run_worker_job_(run_worker_job::none),
      run_worker_running_(false), run_refresh_requested_(false), tabs_(0),
      games_browser_(0), game_detail_(0),
      game_detail_buffer_(new Fl_Text_Buffer()), install_button_(0), restore_button_(0),
      launch_button_(0), instances_browser_(0), instance_detail_(0),
      instance_detail_buffer_(new Fl_Text_Buffer()), runs_browser_(0), run_detail_(0),
      run_detail_buffer_(new Fl_Text_Buffer()), health_detail_(0),
      health_detail_buffer_(new Fl_Text_Buffer()), status_(0), session_roster_(0),
      session_start_button_(0), session_leave_button_(0), session_share_button_(0),
      session_sharing_toggle_(0), session_info_(0), selected_game_(0),
      selected_instance_(0), selected_run_(0), worker_job_(worker_job::none),
      worker_running_(false), pending_catalog_valid_(false),
      pending_launch_after_install_(false), pending_switch_descriptor_changed_(false),
      wizard_window_(0), wizard_(0), wizard_games_(0),
      wizard_targets_(0), wizard_name_(0), wizard_slug_(0), wizard_review_(0),
      wizard_review_buffer_(new Fl_Text_Buffer()), wizard_status_(0), wizard_back_(0),
      wizard_next_(0), wizard_step_(0), wizard_manual_game_(false), launch_watch_ticks_(0) {
    copy_label(application_name().c_str());
    color(canvas);
    build_shell();
    end();
    resizable(tabs_);
    if (smoke_test_) {
        ready_ = true;
        refresh_all();
        return;
    }
    ready_ = initialize_storage();
    if (ready_) {
        load_state();
        load_release_catalog();
        refresh_all();
        if (games_.empty()) Fl::add_timeout(0.15, [](void* value) {
            static_cast<manager_window*>(value)->show_first_run_wizard(false);
        }, this);
    }
}

manager_window::~manager_window() {
    Fl::remove_timeout(launch_watch_cb, this);
    Fl::remove_timeout(session_tick_cb, this);
    session_.stop();
    if (worker_.joinable()) worker_.join();
    if (run_worker_.joinable()) run_worker_.join();
    close_wizard();
    if (game_detail_ != 0) game_detail_->buffer(0);
    if (instance_detail_ != 0) instance_detail_->buffer(0);
    if (run_detail_ != 0) run_detail_->buffer(0);
    if (health_detail_ != 0) health_detail_->buffer(0);
    delete game_detail_buffer_;
    delete instance_detail_buffer_;
    delete run_detail_buffer_;
    delete health_detail_buffer_;
    delete wizard_review_buffer_;
}

void manager_window::build_shell() {
    Fl_Box* rail = new Fl_Box(0, 0, 10, h());
    rail->box(FL_FLAT_BOX); rail->color(orange);
    Fl_Box* title = new Fl_Box(30, 16, 700, 32, "EOS Reimagined Manager");
    title->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    title->labelfont(FL_HELVETICA_BOLD); title->labelsize(24); title->labelcolor(ink);
    Fl_Box* subtitle = new Fl_Box(31, 49, 850, 22,
        "Steam-safe installation · isolated identities · evidence-first diagnostics");
    subtitle->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE); subtitle->labelcolor(muted);
    subtitle->labelsize(13);
    tabs_ = new Fl_Tabs(22, 82, 1040, 584);
    tabs_->color(canvas); tabs_->selection_color(paper);
    build_games_view(22, 106, 1040, 560);
    build_instances_view(22, 106, 1040, 560);
    build_runs_view(22, 106, 1040, 560);
    build_health_view(22, 106, 1040, 560);
    build_session_view(22, 106, 1040, 560);
    tabs_->end();
    status_ = new Fl_Box(30, 677, 1020, 26, "SAFE STATE · no operation in progress");
    status_->box(FL_FLAT_BOX); status_->color(canvas); status_->labelcolor(muted);
    status_->labelfont(FL_COURIER_BOLD); status_->labelsize(11);
    status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
}

bool manager_window::initialize_storage() {
    root_ = platform::manager_data_root();
    if (root_.empty()) {
        set_status("ERROR · platform data directory is unavailable", true);
        return false;
    }
    std::string error;
    const char* children[] = {"", "games", "logs"};
    for (std::size_t i = 0; i < sizeof(children) / sizeof(children[0]); i++) {
        const std::string path = children[i][0] == '\0' ? root_ : join_path(root_, children[i]);
        if (!platform::manager_ensure_private_directory(path, error)) {
            set_status("ERROR · " + error, true);
            return false;
        }
    }
    index_path_ = join_path(root_, "manager.json");
    return true;
}

void manager_window::load_state() {
    games_.clear();
    health_diagnostics_.clear();
    const manager_index_load_result loaded = load_manager_index(index_path_, transaction_files_);
    if (loaded.code == state_load_code::missing) {
        index_ = manager_index(); index_sha256_.clear(); return;
    }
    if (loaded.code != state_load_code::loaded) {
        index_ = manager_index();
        health_diagnostics_.push_back("manager.json: " + loaded.detail);
        set_status("ERROR · manager state is invalid; no file was overwritten", true);
        return;
    }
    index_ = loaded.state; index_sha256_ = loaded.sha256;
    for (std::size_t i = 0; i < index_.games.size(); i++) {
        const game_state_load_result game =
            load_game_state(index_.games[i].state_path, transaction_files_);
        if (game.code != state_load_code::loaded || game.state.id != index_.games[i].id) {
            health_diagnostics_.push_back(index_.games[i].state_path + ": " + game.detail);
            continue;
        }
        stored_game stored;
        stored.state = game.state; stored.state_path = index_.games[i].state_path;
        stored.sha256 = game.sha256; games_.push_back(stored);
    }
}

void manager_window::load_release_catalog() {
    installation_health_cache_.clear();
    catalog_valid_ = false; catalog_error_.clear(); catalog_ = release_catalog();
    const std::string executable = platform::manager_executable_path();
    const std::string package_root = parent_path(executable);
    std::string bytes;
    const run_io_result read = run_files_.read_file(join_path(package_root, "MANIFEST.json"),
                                                    1024 * 1024, bytes);
    if (read != run_io_result::ok ||
        !parse_release_catalog(bytes, package_root, catalog_, catalog_error_)) {
        if (catalog_error_.empty())
            catalog_error_ = "MANIFEST.json is not present (development build or damaged package)";
        return;
    }
    if (manager_job_running()) {
        catalog_error_ = "release verification deferred while another manager job is running";
        return;
    }
    if (worker_.joinable()) worker_.join();
    const release_catalog candidate = catalog_;
    {
        std::lock_guard<std::mutex> lock(worker_mutex_);
        worker_job_ = worker_job::release_verification;
        worker_running_ = true;
    }
    set_status("VERIFYING RELEASE · packaged SDK hashes on a bounded worker");
    worker_ = std::thread([this, candidate]() {
        bool valid = true;
        std::string error;
        for (std::size_t i = 0; i < candidate.artifacts.size(); i++) {
            const artifact_verification verified =
                verify_release_artifact(candidate.artifacts[i], discovery_files_);
            if (verified.code != artifact_verification_code::verified) {
                valid = false;
                error = "packaged SDK artifact failed size/hash/binary verification";
                break;
            }
        }
        {
            std::lock_guard<std::mutex> lock(worker_mutex_);
            pending_catalog_valid_ = valid;
            pending_catalog_error_ = error;
            worker_running_ = false;
        }
        Fl::awake(worker_awake, this);
    });
}

void manager_window::set_status(const std::string& text, bool error) {
    status_->copy_label(text.c_str()); status_->labelcolor(error ? danger : muted); redraw();
}

void manager_window::record_operation(const std::string& action, const std::string& object_id,
                                      const std::string& code, bool success) {
    if (root_.empty()) return;
    std::string random_error;
    const std::string id = platform::manager_random_id(random_error);
    if (id.empty()) {
        health_diagnostics_.push_back("operation log id unavailable");
        return;
    }
    operation_log_entry entry;
    entry.created_utc = platform::manager_utc_now();
    entry.action = action;
    entry.object_id = object_id;
    entry.code = code;
    entry.success = success;
    const operation_log_result written = write_operation_log(
        join_path(join_path(root_, "logs"), "operation-" + id + ".json"), entry,
        transaction_files_);
    if (written.code != operation_log_code::written)
        health_diagnostics_.push_back("operation log: " + written.detail);
}

void manager_window::refresh_all() {
    refresh_games(); refresh_instances(); refresh_runs(); refresh_health();
}

manager_window::stored_game* manager_window::selected_game() {
    return selected_game_ < games_.size() ? &games_[selected_game_] : 0;
}

const manager_window::stored_game* manager_window::selected_game() const {
    return selected_game_ < games_.size() ? &games_[selected_game_] : 0;
}

managed_target* manager_window::active_target(stored_game& game) {
    for (std::size_t i = 0; i < game.state.targets.size(); i++)
        if (game.state.targets[i].id == game.state.active_target_id) return &game.state.targets[i];
    return 0;
}

managed_instance* manager_window::active_instance(stored_game& game) {
    for (std::size_t i = 0; i < game.state.instances.size(); i++)
        if (game.state.instances[i].id == game.state.active_instance_id)
            return &game.state.instances[i];
    return 0;
}

std::string manager_window::game_root(const game_state& game) const {
    return join_path(join_path(root_, "games"), game.id);
}

std::string manager_window::instance_root_for_game(const game_state& game,
                                                   std::string& error) const {
    error.clear();
#ifdef _WIN32
    return join_path(game_root(game), "instances");
#else
    if (game.install_kind != steam_install_kind::flatpak_linux)
        return join_path(game_root(game), "instances");
    platform::flatpak_steam_path_roots roots;
    platform::proton_path_error path_error = platform::proton_path_error::none;
    if (!platform::flatpak_steam_manager_roots(game.steam_root, roots, path_error)) {
        error = "Flatpak Steam root cannot be proven for isolated runtime storage";
        return std::string();
    }
    return join_path(join_path(join_path(roots.manager_host_root, "games"), game.id),
                     "instances");
#endif
}

std::string manager_window::target_record_path(const game_state& game,
                                               const managed_target& target) const {
    return join_path(join_path(game_root(game), "targets"), target.id + ".json");
}

bool manager_window::save_index() {
    manager_index next = index_;
    next.games.clear();
    if (catalog_valid_) next.selected_release_id = catalog_.release_id;
    for (std::size_t i = 0; i < games_.size(); i++) {
        game_reference reference;
        reference.id = games_[i].state.id;
        reference.state_path = games_[i].state_path;
        next.games.push_back(reference);
    }
    std::string random_error;
    const std::string transaction = platform::manager_random_id(random_error);
    if (transaction.empty()) {
        set_status("ERROR · manager state cannot be staged: " + random_error, true);
        return false;
    }
    state_save_request request;
    request.path = index_path_;
    request.temporary_path = index_path_ + ".eosr-stage-" + transaction;
    request.expected_sha256 = index_sha256_;
    const state_save_result saved =
        save_manager_index(request, next, transaction_files_);
    if (saved.code != state_save_code::saved) {
        set_status("ERROR · manager.json was not changed: " + saved.detail, true);
        return false;
    }
    index_ = next;
    index_sha256_ = saved.saved_sha256;
    return true;
}

bool manager_window::save_game(stored_game& game) {
    std::string random_error;
    const std::string transaction = platform::manager_random_id(random_error);
    if (transaction.empty()) {
        set_status("ERROR · game state cannot be staged: " + random_error, true);
        return false;
    }
    state_save_request request;
    request.path = game.state_path;
    request.temporary_path = game.state_path + ".eosr-stage-" + transaction;
    request.expected_sha256 = game.sha256;
    const state_save_result saved =
        save_game_state(request, game.state, transaction_files_);
    if (saved.code != state_save_code::saved) {
        set_status("ERROR · game state was not changed: " + saved.detail, true);
        return false;
    }
    game.sha256 = saved.saved_sha256;
    return true;
}

} // namespace ui
} // namespace manager
} // namespace eosr
