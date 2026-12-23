#include "manager/ui/application.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Hold_Browser.H>

#include "manager/instance_service.h"
#include "manager/ui/application/shared.h"

namespace eosr {
namespace manager {
namespace ui {

bool manager_window::manager_job_running() {
    {
        std::lock_guard<std::mutex> lock(worker_mutex_);
        if (worker_running_ || worker_job_ != worker_job::none) return true;
    }
    std::lock_guard<std::mutex> run_lock(run_worker_mutex_);
    return run_worker_running_ || run_worker_job_ != run_worker_job::none;
}

bool manager_window::run_job_running() {
    std::lock_guard<std::mutex> lock(run_worker_mutex_);
    return run_worker_running_ || run_worker_job_ != run_worker_job::none;
}

void manager_window::start_steam_discovery() {
    {
        std::lock_guard<std::mutex> lock(worker_mutex_);
        if (worker_running_ || worker_job_ != worker_job::none) {
            set_status("WAIT · a bounded discovery job is already running");
            return;
        }
    }
    if (worker_.joinable()) worker_.join();
    {
        std::lock_guard<std::mutex> lock(worker_mutex_);
        worker_job_ = worker_job::steam_discovery;
        worker_running_ = true;
    }
    set_status("DISCOVERING · native and Flatpak Steam libraries");
    if (wizard_status_ != 0) wizard_status_->copy_label("DISCOVERING · bounded VDF scan");
    worker_ = std::thread([this]() {
        const steam_discovery_result found = discover_steam_games(
            platform::platform_steam_root_candidates(), discovery_files_);
        {
            std::lock_guard<std::mutex> lock(worker_mutex_);
            pending_discovery_ = found;
            worker_running_ = false;
        }
        Fl::awake(worker_awake, this);
    });
}

void manager_window::start_target_scan(const std::string& root) {
    {
        std::lock_guard<std::mutex> lock(worker_mutex_);
        if (worker_running_ || worker_job_ != worker_job::none) {
            set_status("WAIT · discovery is still running");
            return;
        }
    }
    if (worker_.joinable()) worker_.join();
    {
        std::lock_guard<std::mutex> lock(worker_mutex_);
        worker_job_ = worker_job::target_scan;
        worker_running_ = true;
    }
    set_status("INSPECTING · bounded EOS target scan");
    if (wizard_status_ != 0) wizard_status_->copy_label("INSPECTING · PE/ELF classification");
    worker_ = std::thread([this, root]() {
        const target_scan_result found = scan_eos_targets(root, discovery_files_);
        {
            std::lock_guard<std::mutex> lock(worker_mutex_);
            pending_targets_ = found;
            worker_running_ = false;
        }
        Fl::awake(worker_awake, this);
    });
}

void manager_window::start_installation_inspection(const std::string& target_id,
                                                   const installation_probe& probe) {
    if (!installation_inspection_retry_.request(run_job_running())) return;
    {
        std::lock_guard<std::mutex> lock(worker_mutex_);
        if (worker_running_ || worker_job_ != worker_job::none) {
            installation_inspection_retry_.request(true);
            return;
        }
    }
    if (worker_.joinable()) worker_.join();
    {
        std::lock_guard<std::mutex> lock(worker_mutex_);
        worker_job_ = worker_job::installation_inspection;
        worker_running_ = true;
        pending_target_id_ = target_id;
    }
    set_status("INSPECTING · target ownership and hashes on a bounded worker");
    worker_ = std::thread([this, probe]() {
        const installation_health health = inspect_installation(probe, transaction_files_);
        {
            std::lock_guard<std::mutex> lock(worker_mutex_);
            pending_installation_health_ = health;
            worker_running_ = false;
        }
        Fl::awake(worker_awake, this);
    });
}

void manager_window::apply_worker_result() {
    worker_job completed = worker_job::none;
    steam_discovery_result discovery;
    target_scan_result targets;
    installation_health health;
    install_result operation_result;
    std::string target_id;
    std::string operation_action;
    bool launch_after = false;
    bool catalog_valid = false;
    std::string catalog_error;
    game_state switch_previous;
    managed_instance switch_candidate;
    update_request switch_rollback;
    bool switch_descriptor_changed = false;
    {
        std::lock_guard<std::mutex> lock(worker_mutex_);
        if (worker_running_) return;
        completed = worker_job_;
        discovery = pending_discovery_;
        targets = pending_targets_;
        health = pending_installation_health_;
        operation_result = pending_install_result_;
        target_id = pending_target_id_;
        operation_action = pending_operation_action_;
        launch_after = pending_launch_after_install_;
        catalog_valid = pending_catalog_valid_;
        catalog_error = pending_catalog_error_;
        switch_previous = pending_switch_previous_;
        switch_candidate = pending_switch_candidate_;
        switch_rollback = pending_switch_rollback_;
        switch_descriptor_changed = pending_switch_descriptor_changed_;
        pending_launch_after_install_ = false;
        worker_job_ = worker_job::none;
    }
    if (worker_.joinable()) worker_.join();
    if (completed == worker_job::release_verification) {
        catalog_valid_ = catalog_valid;
        catalog_error_ = catalog_error;
        if (catalog_valid_) {
            if (index_.selected_release_id.empty())
                index_.selected_release_id = catalog_.release_id;
            set_status("VERIFIED RELEASE · every packaged SDK hash and binary kind matches");
        } else {
            set_status("RELEASE REFUSED · " + catalog_error_, true);
        }
        refresh_all();
    } else if (completed == worker_job::steam_discovery) {
        discovered_games_ = discovery.games;
        discovered_steam_ = discovery.installations;
        for (std::size_t i = 0; i < discovery.diagnostics.size(); i++)
            health_diagnostics_.push_back(discovery.diagnostics[i].code + ": " +
                                          discovery.diagnostics[i].detail);
        populate_wizard_games();
        set_status("DISCOVERED · " + std::to_string(discovered_games_.size()) +
                   " Steam game installation(s)");
        if (wizard_status_ != 0)
            wizard_status_->copy_label(discovered_games_.empty() ?
                "NO GAMES FOUND · choose a folder manually" : "SAFE STATE · choose a game");
    } else if (completed == worker_job::target_scan) {
        wizard_scan_ = targets;
        populate_wizard_targets();
        set_status("INSPECTED · " + std::to_string(wizard_scan_.targets.size()) +
                   " EOS target(s)");
        if (wizard_status_ != 0) {
            if (wizard_scan_.targets.empty())
                wizard_status_->copy_label("NO EOS TARGET · choose another game folder");
            else if (wizard_targets_->value() > 0)
                wizard_status_->copy_label(
                    "RECOMMENDED TARGET SELECTED · verify the evidence and exact path");
            else
                wizard_status_->copy_label(
                    "AMBIGUOUS TARGETS · none selected automatically; inspect before choosing");
        }
    } else if (completed == worker_job::installation_inspection) {
        installation_health_cache_[target_id] = health;
        set_status("INSPECTED · target ownership and every required hash classified");
        refresh_game_detail();
    } else if (completed == worker_job::installation_transaction) {
        const bool installed = operation_result.code == install_result_code::installed ||
            (operation_result.code == install_result_code::cleanup_incomplete &&
             operation_result.target_is_reimagined);
        record_operation(operation_action, target_id, install_code_name(operation_result.code),
                         installed);
        if (installed && session_.is_running())
            session_.set_local_state(launch_state::installed);
        if (installed) {
            installation_health verified;
            verified.state = installation_state::installed_current;
            installation_health_cache_[target_id] = verified;
        } else {
            installation_health_cache_[target_id] = health;
        }
        if (operation_result.code == install_result_code::installed)
            set_status("INSTALLED · verified artifact and active instance descriptor committed");
        else if (installed)
            set_status("INSTALLED WITH WARNING · " + operation_result.detail, true);
        else
            set_status("REFUSED / RECOVERABLE · " + operation_result.detail, true);
        if (launch_after && installed) launch_after_install();
        else if (launch_after) launch_submission_.reset();
        refresh_all();
    } else if (completed == worker_job::restore_transaction) {
        const bool restored = operation_result.code == install_result_code::restored;
        record_operation("restore", target_id, install_code_name(operation_result.code), restored);
        installation_health_cache_.erase(target_id);
        set_status(restored ? "RESTORED · original EOS library verified" :
            "RESTORE REFUSED · " + operation_result.detail +
            " — close the game or use Steam Verify Installed Files", !restored);
        refresh_all();
    } else if (completed == worker_job::instance_switch_transaction) {
        const bool prepared = operation_result.code == install_result_code::installed ||
            (operation_result.code == install_result_code::cleanup_incomplete &&
             operation_result.target_is_reimagined);
        stored_game* switch_game = 0;
        for (std::size_t i = 0; i < games_.size(); i++)
            if (games_[i].state.id == switch_previous.id) switch_game = &games_[i];
        if (!prepared || switch_game == 0) {
            record_operation("instance_select", switch_candidate.id, "switch_refused", false);
            installation_health_cache_[target_id] = health;
            set_status("INSTANCE SWITCH REFUSED · " +
                       (operation_result.detail.empty() ?
                            "installation health has no safe switch transition" :
                            operation_result.detail), true);
            refresh_all();
        } else {
            switch_game->state = switch_previous;
            for (std::size_t i = 0; i < switch_game->state.instances.size(); i++)
                if (switch_game->state.instances[i].id == switch_candidate.id)
                    switch_game->state.instances[i] = switch_candidate;
            const instance_operation selected =
                select_instance_model(switch_game->state, switch_candidate.id);
            if (selected.code == instance_operation_code::selected && save_game(*switch_game)) {
                record_operation("instance_select", switch_candidate.id, "selected", true);
                installation_health_cache_.erase(target_id);
                set_status("ACTIVE · bootstrap descriptor and instance state agree");
                refresh_all();
            } else {
                switch_game->state = switch_previous;
                record_operation("instance_select", switch_candidate.id,
                                 "state_commit_failed", false);
                if (!switch_descriptor_changed || switch_rollback.data_dir.empty()) {
                    if (switch_descriptor_changed)
                        health_diagnostics_.push_back(
                            "critical: instance state save failed and rollback data is unavailable");
                    set_status("INSTANCE SWITCH NOT SAVED · previous state retained", true);
                    refresh_all();
                } else {
                    {
                        std::lock_guard<std::mutex> lock(worker_mutex_);
                        worker_job_ = worker_job::instance_switch_rollback;
                        worker_running_ = true;
                        pending_target_id_ = target_id;
                    }
                    set_status("ROLLING BACK INSTANCE · restoring previous bootstrap descriptor");
                    worker_ = std::thread([this, switch_rollback]() {
                        const install_result rolled_back =
                            update_installation(switch_rollback, transaction_files_);
                        {
                            std::lock_guard<std::mutex> lock(worker_mutex_);
                            pending_install_result_ = rolled_back;
                            worker_running_ = false;
                        }
                        Fl::awake(worker_awake, this);
                    });
                }
            }
        }
    } else if (completed == worker_job::instance_switch_rollback) {
        const bool rolled_back = operation_result.code == install_result_code::installed ||
            (operation_result.code == install_result_code::cleanup_incomplete &&
             operation_result.target_is_reimagined);
        if (!rolled_back) {
            health_diagnostics_.push_back(
                "critical: instance state save and bootstrap rollback both failed");
            set_status("RECOVERY REQUIRED · bootstrap rollback failed: " +
                       operation_result.detail, true);
        } else {
            set_status("INSTANCE SWITCH NOT SAVED · previous bootstrap descriptor restored", true);
        }
        installation_health_cache_.erase(target_id);
        refresh_all();
    }
    if (installation_inspection_retry_.take()) refresh_game_detail();
    refresh_health();
}

void manager_window::worker_awake(void* self) {
    static_cast<manager_window*>(self)->apply_worker_result();
}

} // namespace ui
} // namespace manager
} // namespace eosr
