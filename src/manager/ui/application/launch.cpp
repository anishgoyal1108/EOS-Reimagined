#include "manager/ui/application.h"

#include <FL/Fl.H>

#include "manager/json.h"
#include "manager/launch_service.h"
#include "manager/manager_paths.h"
#include "manager/sha256.h"
#include "manager/ui/application/shared.h"
#include "platform/manager_application.h"

namespace eosr {
namespace manager {
namespace ui {

bool manager_window::begin_launch_watch(const managed_instance& instance) {
    if (run_job_running()) return false;
    if (session_.is_running()) session_.set_local_state(launch_state::launching);
    if (run_worker_.joinable()) run_worker_.join();
    watched_trace_root_ = instance_trace_root(instance, run_files_);
    const std::string trace_root = watched_trace_root_;
    {
        std::lock_guard<std::mutex> lock(run_worker_mutex_);
        run_worker_job_ = run_worker_job::prelaunch_snapshot;
        run_worker_running_ = true;
    }
    set_status("PREPARING LAUNCH · snapshotting existing diagnostic runs on a worker");
    run_worker_ = std::thread([this, trace_root]() {
        run_summary_cache cache;
        const run_index_result indexed =
            index_diagnostic_runs(trace_root, run_files_, cache);
        {
            std::lock_guard<std::mutex> lock(run_worker_mutex_);
            pending_runs_ = indexed.runs;
            pending_run_cache_ = cache;
            run_worker_running_ = false;
        }
        Fl::awake(run_worker_awake, this);
    });
    return true;
}

void manager_window::poll_launch_watch() {
    if (launch_watch_ticks_ <= 0 || watched_trace_root_.empty()) return;
    if (run_job_running()) {
        Fl::repeat_timeout(1.0, launch_watch_cb, this);
        return;
    }
    if (run_worker_.joinable()) run_worker_.join();
    const std::string trace_root = watched_trace_root_;
    {
        std::lock_guard<std::mutex> lock(run_worker_mutex_);
        run_worker_job_ = run_worker_job::launch_watch;
        run_worker_running_ = true;
    }
    run_worker_ = std::thread([this, trace_root]() {
        run_summary_cache cache;
        const run_index_result indexed =
            index_diagnostic_runs(trace_root, run_files_, cache);
        {
            std::lock_guard<std::mutex> lock(run_worker_mutex_);
            pending_runs_ = indexed.runs;
            pending_run_cache_ = cache;
            run_worker_running_ = false;
        }
        Fl::awake(run_worker_awake, this);
    });
}

void manager_window::launch_watch_cb(void* self) {
    static_cast<manager_window*>(self)->poll_launch_watch();
}

void manager_window::launch_game() {
    stored_game* game = selected_game();
    const managed_target* target = game == 0 ? 0 : active_target(*game);
    const managed_instance* instance = game == 0 ? 0 : active_instance(*game);
    if (game == 0 || target == 0 || instance == 0 || game->state.manual ||
        game->state.steam_app_id.empty()) {
        set_status("LAUNCH UNAVAILABLE · standard launch requires a discovered Steam game", true);
        return;
    }
    if (launch_watch_ticks_ > 0 ||
        launch_submission_.phase() != launch_submission_phase::idle) {
        set_status("LAUNCH ALREADY PENDING · wait for run detection or its bounded timeout", true);
        return;
    }
    if (run_job_running()) {
        set_status("LAUNCH WAIT · diagnostic indexing must finish before the prelaunch snapshot");
        return;
    }
    bool in_use = false;
    if (transaction_files_.in_use(target->path, in_use) != transaction_io_result::ok || in_use) {
        set_status("REFUSED · the game is already using this EOS target; overlapping descriptor "
                   "switches are forbidden", true);
        return;
    }
    manager_configuration configuration;
    std::string config_bytes;
    std::string config_error;
    bool malformed = false;
    if (!load_instance_configuration(*instance, configuration, config_bytes, malformed,
                                     config_error) || malformed ||
        sha256_hex(config_bytes) != instance->config_sha256) {
        set_status("LAUNCH REFUSED · eosr.json is missing, malformed, or changed — open Configure",
                   true);
        return;
    }
    if (!launch_submission_.begin()) {
        set_status("LAUNCH ALREADY PENDING · duplicate launch callback refused", true);
        return;
    }
    if (!install_or_update(true)) launch_submission_.reset();
}

void manager_window::launch_after_install() {
    stored_game* game = selected_game();
    const managed_target* target = game == 0 ? 0 : active_target(*game);
    const managed_instance* instance = game == 0 ? 0 : active_instance(*game);
    if (game == 0 || target == 0 || instance == 0 ||
        game->state.id != pending_launch_game_id_ ||
        target->id != pending_launch_target_id_ ||
        instance->id != pending_launch_instance_id_) {
        set_status("LAUNCH PAUSED · selection changed while the verified transaction completed",
                   true);
        launch_submission_.reset();
        return;
    }
    bool in_use = false;
    if (transaction_files_.in_use(target->path, in_use) != transaction_io_result::ok || in_use) {
        set_status("LAUNCH REFUSED · game began using the target before launch dispatch", true);
        launch_submission_.reset();
        return;
    }
    if (!launch_submission_.begin_prelaunch_snapshot()) {
        set_status("LAUNCH PAUSED · launch lifecycle state changed before diagnostics", true);
        launch_submission_.reset();
        return;
    }
    if (!begin_launch_watch(*instance)) {
        set_status("LAUNCH PAUSED · diagnostic indexing is still running; try again", true);
        launch_submission_.reset();
    }
}

void manager_window::dispatch_steam_launch() {
    if (launch_submission_.phase() != launch_submission_phase::prelaunch_snapshot) {
        set_status("DUPLICATE LAUNCH CALLBACK REFUSED · Steam was not submitted again", true);
        return;
    }
    stored_game* game = selected_game();
    const managed_target* target = game == 0 ? 0 : active_target(*game);
    const managed_instance* instance = game == 0 ? 0 : active_instance(*game);
    if (game == 0 || target == 0 || instance == 0 ||
        game->state.id != pending_launch_game_id_ ||
        target->id != pending_launch_target_id_ ||
        instance->id != pending_launch_instance_id_) {
        watched_trace_root_.clear();
        launch_submission_.reset();
        set_status("LAUNCH PAUSED · selection changed during the prelaunch run snapshot", true);
        return;
    }
    bool in_use = false;
    if (transaction_files_.in_use(target->path, in_use) != transaction_io_result::ok || in_use) {
        watched_trace_root_.clear();
        launch_submission_.reset();
        set_status("LAUNCH REFUSED · game began using the target during prelaunch checks", true);
        return;
    }

    prepared_steam_launch launch;
    std::string error;
    if (!prepare_steam_launch(game->state, launch, error)) {
        launch_submission_.reset();
        set_status("LAUNCH REFUSED · " + error, true);
        return;
    }
    if (!launch_submission_.try_submit()) {
        set_status("DUPLICATE LAUNCH CALLBACK REFUSED · Steam was not submitted again", true);
        return;
    }
    const platform::manager_action_result launched = submit_steam_launch(launch);
    if (!launched.ok) {
        Fl::remove_timeout(launch_watch_cb, this);
        launch_watch_ticks_ = 0; watched_trace_root_.clear();
        launch_submission_.reset();
        set_status("LAUNCH FAILED · " + launched.detail + " — start the game from Steam", true);
        return;
    }
    record_operation("launch", game->state.id, launched.code.empty() ? "accepted" : launched.code,
                     true);

    std::string random_error;
    const std::string attempt_id = platform::manager_random_id(random_error);
    if (!attempt_id.empty()) {
        json_value attempt = json_object();
        attempt.members["schema_version"] = json_int(1);
        attempt.members["created_utc"] = json_string(platform::manager_utc_now());
        attempt.members["game_id"] = json_string(game->state.id);
        attempt.members["steam_app_id"] = json_string(game->state.steam_app_id);
        attempt.members["instance_id"] = json_string(instance->id);
        attempt.members["target_id"] = json_string(target->id);
        attempt.members["release_id"] = json_string(catalog_.release_id);
        const std::string path = join_path(join_path(root_, "logs"),
                                           "launch-attempt-" + attempt_id + ".json");
        const std::string bytes = serialize_json(attempt);
        transaction_handle handle = 0;
        bool recorded = transaction_files_.create_new(path, handle) == transaction_io_result::ok;
        std::size_t offset = 0;
        while (recorded && offset < bytes.size()) {
            std::size_t written = 0;
            recorded = transaction_files_.write(
                handle, reinterpret_cast<const unsigned char*>(bytes.data()) + offset,
                bytes.size() - offset, written) == transaction_io_result::ok && written != 0;
            offset += recorded ? written : 0;
        }
        if (recorded) recorded = transaction_files_.flush(handle) == transaction_io_result::ok;
        if (handle != 0 && transaction_files_.close(handle) != transaction_io_result::ok)
            recorded = false;
        if (recorded) recorded = transaction_files_.set_mode(path, 0600) ==
                                 transaction_io_result::ok;
        if (recorded) recorded = transaction_files_.flush_parent(path) ==
                                 transaction_io_result::ok;
        if (!recorded) health_diagnostics_.push_back("launch succeeded but attempt log failed");
    }
    if (!launch_submission_.begin_watch()) {
        launch_submission_.reset();
        set_status("LAUNCHED THROUGH STEAM · internal run-watch guard failed", true);
        return;
    }
    launch_watch_ticks_ = 1;
    Fl::remove_timeout(launch_watch_cb, this);
    Fl::add_timeout(1.0, launch_watch_cb, this);
    set_status("LAUNCHED THROUGH STEAM · waiting up to 45 seconds for runtime.json proof");
}

} // namespace ui
} // namespace manager
} // namespace eosr
