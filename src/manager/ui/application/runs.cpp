#include "manager/ui/application.h"

#include <algorithm>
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

namespace {

const char* run_state_name(diagnostic_run_status state) {
    if (state == diagnostic_run_status::active) return "Active";
    if (state == diagnostic_run_status::completed) return "Completed";
    return "Incomplete";
}

std::string effective_source_label(const run_summary& run, const char* field) {
    const std::map<std::string, std::string>::const_iterator found =
        run.effective_sources.find(field);
    return found == run.effective_sources.end() ? "  [source unavailable]" :
                                                  "  [source: " + found->second + "]";
}

} // namespace

void manager_window::build_runs_view(int x, int y, int w, int h) {
    Fl_Group* page = new Fl_Group(x, y, w, h, "Runs"); page->color(paper);
    runs_browser_ = new Fl_Hold_Browser(x + 16, y + 20, 360, h - 100);
    runs_browser_->format_char(0);
    runs_browser_->callback(runs_select_cb, this);
    run_detail_ = new Fl_Text_Display(x + 398, y + 20, w - 416, h - 126);
    run_detail_->buffer(run_detail_buffer_); run_detail_->textfont(FL_COURIER);
    run_detail_->textsize(12);
    const int by = y + h - 92;
    Fl_Button* refresh = new Fl_Button(x + 16, by, 106, 34, "Refresh");
    refresh->callback(refresh_runs_cb, this);
    Fl_Button* open = new Fl_Button(x + 398, by, 112, 34, "Open folder");
    open->callback(open_run_cb, this);
    Fl_Button* bundle = new Fl_Button(x + 520, by, 174, 34, "Build support bundle");
    bundle->callback(bundle_cb, this); bundle->color(petrol); bundle->labelcolor(FL_WHITE);
    Fl_Button* remove = new Fl_Button(x + 704, by, 104, 34, "Delete…");
    remove->callback(delete_run_cb, this);
    page->end();
}

void manager_window::refresh_runs() {
    {
        std::lock_guard<std::mutex> worker_lock(worker_mutex_);
        if (worker_job_ == worker_job::installation_transaction &&
            pending_launch_after_install_)
            return;
    }
    {
        std::lock_guard<std::mutex> lock(run_worker_mutex_);
        if (run_worker_running_ || run_worker_job_ != run_worker_job::none) {
            run_refresh_requested_ = true;
            return;
        }
    }
    if (run_worker_.joinable()) run_worker_.join();
    std::vector<std::pair<std::string, std::string> > sources;
    for (std::size_t g = 0; g < games_.size(); g++) {
        for (std::size_t i = 0; i < games_[g].state.instances.size(); i++) {
            const managed_instance& instance = games_[g].state.instances[i];
            manager_configuration config;
            std::string bytes; std::string error; bool malformed = false;
            std::string trace_root = join_path(instance.data_dir, "traces");
            if (load_instance_configuration(instance, config, bytes, malformed, error) &&
                !config.trace_dir.empty())
                trace_root = manager_absolute_path(config.trace_dir) ? config.trace_dir :
                    join_path(instance.data_dir, config.trace_dir);
            sources.push_back(std::make_pair(instance.id, trace_root));
        }
    }
    if (sources.empty()) {
        runs_.clear();
        runs_browser_->clear();
        refresh_run_detail();
        return;
    }
    run_summary_cache cache = run_cache_;
    {
        std::lock_guard<std::mutex> lock(run_worker_mutex_);
        run_worker_job_ = run_worker_job::index;
        run_worker_running_ = true;
        run_refresh_requested_ = false;
    }
    set_status("INDEXING RUNS · bounded streaming and hashes on a worker");
    run_worker_ = std::thread([this, sources, cache]() mutable {
        std::vector<run_summary> collected;
        for (std::size_t i = 0; i < sources.size(); i++) {
            const run_index_result indexed =
                index_diagnostic_runs(sources[i].second, run_files_, cache);
            for (std::size_t r = 0; r < indexed.runs.size(); r++) {
                run_summary summary = indexed.runs[r];
                summary.manager_instance_id = sources[i].first;
                collected.push_back(summary);
            }
        }
        {
            std::lock_guard<std::mutex> lock(run_worker_mutex_);
            pending_runs_ = collected;
            pending_run_cache_ = cache;
            run_worker_running_ = false;
        }
        Fl::awake(run_worker_awake, this);
    });
}

void manager_window::apply_run_worker_result() {
    run_worker_job completed = run_worker_job::none;
    std::vector<run_summary> indexed;
    run_summary_cache cache;
    support_bundle_result bundle;
    owned_tree_remove_result removed;
    std::string run_id;
    std::string remove_directory;
    bool refresh_again = false;
    {
        std::lock_guard<std::mutex> lock(run_worker_mutex_);
        if (run_worker_running_) return;
        completed = run_worker_job_;
        indexed = pending_runs_;
        cache = pending_run_cache_;
        bundle = pending_bundle_result_;
        removed = pending_remove_result_;
        run_id = pending_run_id_;
        remove_directory = pending_remove_directory_;
        refresh_again = run_refresh_requested_;
        run_refresh_requested_ = false;
        run_worker_job_ = run_worker_job::none;
    }
    if (run_worker_.joinable()) run_worker_.join();
    if (completed == run_worker_job::index) {
        run_cache_ = cache;
        runs_ = indexed;
        bool active_run_present = false;
        for (std::size_t i = 0; i < runs_.size(); i++) {
            if (active_runs_.count(runs_[i].run_id) != 0) {
                if (runs_[i].status == diagnostic_run_status::completed)
                    active_runs_.erase(runs_[i].run_id);
                else {
                    runs_[i].status = diagnostic_run_status::active;
                    active_run_present = true;
                }
            }
        }
        std::sort(runs_.begin(), runs_.end(), [](const run_summary& a, const run_summary& b) {
            if (a.created_utc != b.created_utc) return a.created_utc > b.created_utc;
            return a.run_id > b.run_id;
        });
        runs_browser_->clear();
        for (std::size_t i = 0; i < runs_.size(); i++) {
            const std::string label = std::string(run_state_name(runs_[i].status)) + "  ·  " +
                                      runs_[i].run_id + "  ·  " + runs_[i].emulator_build;
            runs_browser_->add(browser_item_label(label).c_str());
        }
        if (!runs_.empty()) {
            if (selected_run_ >= runs_.size()) selected_run_ = 0;
            runs_browser_->value(static_cast<int>(selected_run_ + 1));
        }
        if (!pending_observed_run_id_.empty()) {
            for (std::size_t i = 0; i < runs_.size(); i++) {
                if (runs_[i].run_id == pending_observed_run_id_) {
                    selected_run_ = i;
                    runs_browser_->value(static_cast<int>(i + 1));
                    break;
                }
            }
            pending_observed_run_id_.clear();
        }
        refresh_run_detail();
        if (run_index_completion_status(active_run_present) == run_index_status::running)
            set_status("RUNNING · runtime.json proves the selected SDK and instance loaded");
        else
            set_status("RUNS INDEXED · bounded summaries and cache updated");
    } else if (completed == run_worker_job::prelaunch_snapshot) {
        prelaunch_runs_.clear();
        for (std::size_t i = 0; i < indexed.size(); i++)
            prelaunch_runs_.insert(indexed[i].run_id);
        dispatch_steam_launch();
    } else if (completed == run_worker_job::launch_watch) {
        std::string observed;
        for (std::size_t i = 0; i < indexed.size(); i++) {
            if (prelaunch_runs_.count(indexed[i].run_id) == 0 &&
                indexed[i].sdk_initialized) {
                observed = indexed[i].run_id;
                break;
            }
        }
        if (!observed.empty()) {
            active_runs_.insert(observed);
            pending_observed_run_id_ = observed;
            launch_watch_ticks_ = 0;
            launch_submission_.reset();
            watched_trace_root_.clear();
            if (session_.is_running()) session_.set_local_state(launch_state::running);
            refresh_runs();
            set_status("RUNNING · runtime.json proves the selected SDK and instance loaded");
        } else if (launch_watch_ticks_ >= 45) {
            launch_watch_ticks_ = 0;
            launch_submission_.reset();
            watched_trace_root_.clear();
            if (session_.is_running()) session_.set_local_state(launch_state::launch_failed);
            set_status("LAUNCH WARNING · no new runtime.json after 45 seconds — open game and trace "
                       "folders, confirm lifecycle tracing, or use Steam Verify Installed Files",
                       true);
        } else {
            launch_watch_ticks_++;
            Fl::remove_timeout(launch_watch_cb, this);
            Fl::add_timeout(1.0, launch_watch_cb, this);
        }
    } else if (completed == run_worker_job::support_bundle) {
        const bool created = bundle.code == support_bundle_code::created && bundle.shareable;
        record_operation("support_bundle", run_id, created ? "created" : "create_failed", created);
        if (!created) {
            set_status("BUNDLE NOT SHAREABLE · " + bundle.detail, true);
        } else {
            std::ostringstream message;
            message << "Sanitized support bundle created.\n\nIncluded trace files: " <<
                bundle.included_trace_files.size() << "\nExcluded files: " <<
                bundle.excluded_files.size() << "\nTorn final records dropped: " <<
                bundle.torn_tail_records_dropped <<
                "\n\nReview summary.json before sharing.";
            fl_message("%s", message.str().c_str());
            set_status("SHAREABLE AFTER REVIEW · deny-by-default support bundle created");
            const platform::manager_action_result opened =
                platform::manager_open_location(bundle.directory, false);
            if (!opened.ok)
                set_status("BUNDLE CREATED · folder opener failed: " + opened.detail, true);
        }
    } else if (completed == run_worker_job::remove_run) {
        const bool removed_ok = removed.code == owned_tree_remove_code::removed ||
                                removed.code == owned_tree_remove_code::missing;
        record_operation("run_delete", run_id,
                         removed.code == owned_tree_remove_code::removed ? "removed" :
                         (removed.code == owned_tree_remove_code::missing ? "missing" :
                                                                           "cleanup_incomplete"),
                         removed_ok);
        if (removed_ok) {
            set_status("DELETED · diagnostic run removed after complete preflight");
            selected_run_ = 0;
            refresh_runs();
        } else {
            set_status("DELETE REFUSED / INCOMPLETE · " + removed.detail, true);
        }
    } else if (completed == run_worker_job::remove_instance) {
        const bool removed_ok = removed.code == owned_tree_remove_code::removed ||
                                removed.code == owned_tree_remove_code::missing;
        record_operation("instance_delete", run_id,
                         removed.code == owned_tree_remove_code::removed ? "removed" :
                         (removed.code == owned_tree_remove_code::missing ? "missing" :
                                                                           "cleanup_incomplete"),
                         removed_ok);
        if (removed_ok) {
            set_status("DELETED · managed instance and owned directory removed");
        } else {
            health_diagnostics_.push_back(remove_directory + ": " + removed.detail);
            set_status("INSTANCE REMOVED · directory cleanup incomplete; see Health", true);
        }
        selected_instance_ = 0;
        refresh_instances();
        refresh_runs();
        refresh_health();
    }
    if (installation_inspection_retry_.take()) refresh_game_detail();
    if (refresh_again) refresh_runs();
}

void manager_window::run_worker_awake(void* self) {
    static_cast<manager_window*>(self)->apply_run_worker_result();
}

void manager_window::refresh_run_detail() {
    if (selected_run_ >= runs_.size()) {
        run_detail_buffer_->text("No diagnostic runs found. Enable lifecycle tracing and launch "
                                 "through Steam; runtime.json proves the SDK loaded.");
        return;
    }
    const run_summary& run = runs_[selected_run_];
    std::ostringstream text;
    text << run.run_id << "\n\nStatus\n  " << run_state_name(run.status)
         << "\nBuild\n  " << run.emulator_build << "\nCreated\n  " << run.created_utc
         << "\nOS\n  " << run.os_name;
    if (!run.wine_version.empty()) text << " / " << run.wine_version;
    text << "\nTrace level\n  " << run.trace_level
         << "\nSDK initialized\n  " << (run.sdk_initialized ? "yes" : "no")
         << "\nDiscovery port\n  " << run.discovery_port
         << "\n\nMesh lifecycle\n  discover " << run.discover_count << " · handshake "
         << run.handshake_count << " · adopt " << run.adopt_count << " · drop " << run.drop_count
         << "\nP2P\n  open " << run.p2p_open_count << " · close " << run.p2p_close_count
         << " · sent " << run.p2p_bytes_sent << " B · received " << run.p2p_bytes_received << " B";
    if (run.effective_config_present) {
        text << "\n\nEffective configuration (runtime.json)"
             << "\n  display_name (EOSR network): " << run.effective_display_name <<
                effective_source_label(run, "display_name")
             << "\n  instance_label (diagnostic slug): " << run.instance_label <<
                effective_source_label(run, "instance_label")
             << "\n  locale: " << run.effective_locale << effective_source_label(run, "locale")
             << "\n  log_level: " << run.effective_log_level <<
                effective_source_label(run, "log_level")
             << "\n  trace_level: " << run.trace_level <<
                effective_source_label(run, "trace_level")
             << "\n  trace_dir: " << run.effective_trace_dir <<
                effective_source_label(run, "trace_dir")
             << "\n  trace_max_bytes: " << run.effective_trace_max_bytes <<
                effective_source_label(run, "trace_max_bytes")
             << "\n  trace_max_rotated_files: " << run.effective_trace_max_rotated_files <<
                effective_source_label(run, "trace_max_rotated_files")
             << "\n  enable_lan: " << (run.effective_enable_lan ? "true" : "false") <<
                effective_source_label(run, "enable_lan")
             << "\n  discovery_ports: " << run.effective_discovery_first << "–" <<
                run.effective_discovery_last << effective_source_label(run, "discovery_ports")
             << "\n  mesh_port: " << run.effective_mesh_port <<
                effective_source_label(run, "mesh_port")
             << "\n  peer_seed_count: " << run.effective_peer_seed_count <<
                effective_source_label(run, "peer_seeds")
             << "\n  peer_timeout_seconds: " << run.effective_peer_timeout_seconds <<
                effective_source_label(run, "peer_timeout_seconds")
             << "\n  dial_timeout_seconds: " << run.effective_dial_timeout_seconds <<
                effective_source_label(run, "dial_timeout_seconds")
             << "\n  handshake_timeout_seconds: " << run.effective_handshake_timeout_seconds <<
                effective_source_label(run, "handshake_timeout_seconds")
             << "\n  enable_overlay: " << (run.effective_enable_overlay ? "true" : "false") <<
                effective_source_label(run, "enable_overlay")
             << "\n  unlock_dlcs: " << (run.effective_unlock_dlcs ? "true" : "false") <<
                effective_source_label(run, "unlock_dlcs");
        bool found_saved = false;
        manager_configuration configured;
        for (std::size_t g = 0; g < games_.size() && !found_saved; g++) {
            for (std::size_t i = 0; i < games_[g].state.instances.size(); i++) {
                const managed_instance& instance = games_[g].state.instances[i];
                if (instance.id != run.manager_instance_id) continue;
                std::string bytes;
                std::string error;
                bool malformed = false;
                found_saved = load_instance_configuration(instance, configured, bytes, malformed,
                                                           error) && !malformed;
                if (found_saved) break;
            }
        }
        if (found_saved) {
            const display_name_evidence name_evidence = display_name_status(
                configured.display_name, run.effective_display_name, true);
            text << "\n\nSaved configuration (eosr.json)"
                 << "\n  display_name (EOSR network): " << configured.display_name
                 << "\n  instance_label (diagnostic slug): " << configured.instance_label
                 << "\n  locale: " << configured.locale
                 << "\n  log_level: " << configured.log_level
                 << "\n  trace_level: " << configured.trace_level
                 << "\n  trace_dir: " << configured.trace_dir
                 << "\n  trace_max_bytes: " << configured.trace_max_bytes
                 << "\n  trace_max_rotated_files: " << configured.trace_max_rotated_files
                 << "\n  enable_lan: " << (configured.enable_lan ? "true" : "false")
                 << "\n  discovery_ports: " << configured.discovery_first << "–" <<
                    configured.discovery_last
                 << "\n  mesh_port: " << configured.mesh_port
                 << "\n  peer_seed_count: " << configured.peer_seeds.size()
                 << "\n  peer_timeout_seconds: " << configured.peer_timeout_seconds
                 << "\n  dial_timeout_seconds: " << configured.dial_timeout_seconds
                 << "\n  handshake_timeout_seconds: " << configured.handshake_timeout_seconds
                 << "\n  enable_overlay: " << (configured.enable_overlay ? "true" : "false")
                 << "\n  unlock_dlcs: " << (configured.unlock_dlcs ? "true" : "false")
                 << "\n\nName evidence\n  " << name_evidence.next_action;
        }
        text << "\n\nGame / Steam nickname\n  Separate from display_name and never synchronized "
                "by EOS Reimagined.";
    }
    if (!run.operations.empty()) {
        text << "\n\nSession / Lobby outcomes";
        for (std::size_t i = 0; i < run.operations.size(); i++)
            text << "\n  " << run.operations[i].function << ": " << run.operations[i].successes
                 << " success, " << run.operations[i].failures << " failure";
    }
    if (!run.stubbed_functions.empty()) {
        text << "\n\nStubbed functions invoked";
        for (std::size_t i = 0; i < run.stubbed_functions.size(); i++)
            text << "\n  " << run.stubbed_functions[i];
    }
    if (run.torn_tail_records != 0)
        text << "\n\nTorn final records ignored\n  " << run.torn_tail_records;
    if (run.trace_invalid) text << "\n\nTRACE INVALID\n  " << run.diagnostic;
    run_detail_buffer_->text(text.str().c_str());
}

void manager_window::build_support_bundle() {
    if (manager_job_running()) {
        set_status("WAIT · support bundle creation is locked during another manager job");
        return;
    }
    if (selected_run_ >= runs_.size()) return;
    const run_summary run = runs_[selected_run_];
    std::string random_error;
    const std::string id = platform::manager_random_id(random_error);
    if (id.empty()) {
        set_status("BUNDLE FAILED · random destination unavailable", true); return;
    }
    support_bundle_request request;
    request.run_directory = run.directory;
    request.bundle_directory = run.directory + "-support-" + id.substr(0, 8);
    request.generated_utc = platform::manager_utc_now();
    if (run_worker_.joinable()) run_worker_.join();
    {
        std::lock_guard<std::mutex> lock(run_worker_mutex_);
        run_worker_job_ = run_worker_job::support_bundle;
        run_worker_running_ = true;
        pending_run_id_ = run.run_id;
    }
    set_status("BUILDING SUPPORT BUNDLE · bounded sanitize/hash/write worker");
    run_worker_ = std::thread([this, request]() {
        const support_bundle_result bundle = create_support_bundle(request, run_files_);
        {
            std::lock_guard<std::mutex> lock(run_worker_mutex_);
            pending_bundle_result_ = bundle;
            run_worker_running_ = false;
        }
        Fl::awake(run_worker_awake, this);
    });
}

void manager_window::delete_run() {
    if (manager_job_running()) {
        set_status("WAIT · run deletion is locked during another manager job");
        return;
    }
    if (selected_run_ >= runs_.size()) return;
    const run_summary run = runs_[selected_run_];
    if (run.status == diagnostic_run_status::active) {
        set_status("DELETE REFUSED · diagnostic run is active", true); return;
    }
    if (fl_choice("Delete this diagnostic run directory? profile.key is never expected here, and "
                  "any symlink or unknown entry type will stop deletion.",
                  "Cancel", "Delete", 0) != 1) return;
    owned_tree_remove_request request;
    request.parent_directory = parent_path(run.directory);
    request.directory = run.directory;
    if (run_worker_.joinable()) run_worker_.join();
    {
        std::lock_guard<std::mutex> lock(run_worker_mutex_);
        run_worker_job_ = run_worker_job::remove_run;
        run_worker_running_ = true;
        pending_run_id_ = run.run_id;
    }
    set_status("DELETING RUN · complete bounded preflight before any removal");
    run_worker_ = std::thread([this, request]() {
        const owned_tree_remove_result removed = remove_owned_tree(request, run_files_);
        {
            std::lock_guard<std::mutex> lock(run_worker_mutex_);
            pending_remove_result_ = removed;
            run_worker_running_ = false;
        }
        Fl::awake(run_worker_awake, this);
    });
}

void manager_window::open_run_folder() {
    if (selected_run_ >= runs_.size()) return;
    const platform::manager_action_result opened =
        platform::manager_open_location(runs_[selected_run_].directory, false);
    set_status(opened.ok ? "OPEN REQUEST ACCEPTED · diagnostic run" :
                           "OPEN FAILED · " + opened.detail, !opened.ok);
}

void manager_window::runs_select_cb(Fl_Widget*, void* self) {
    manager_window* window = static_cast<manager_window*>(self);
    const int selected = window->runs_browser_->value() - 1;
    if (selected >= 0) window->selected_run_ = static_cast<std::size_t>(selected);
    window->refresh_run_detail();
}

void manager_window::refresh_runs_cb(Fl_Widget*, void* self) {
    static_cast<manager_window*>(self)->refresh_runs();
}
void manager_window::bundle_cb(Fl_Widget*, void* self) {
    static_cast<manager_window*>(self)->build_support_bundle();
}
void manager_window::delete_run_cb(Fl_Widget*, void* self) {
    static_cast<manager_window*>(self)->delete_run();
}
void manager_window::open_run_cb(Fl_Widget*, void* self) {
    static_cast<manager_window*>(self)->open_run_folder();
}

} // namespace ui
} // namespace manager
} // namespace eosr
