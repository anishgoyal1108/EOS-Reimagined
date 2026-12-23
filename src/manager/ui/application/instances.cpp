#include "manager/ui/application.h"

#include <sstream>

#include <FL/Fl.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Hold_Browser.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Text_Buffer.H>
#include <FL/Fl_Text_Display.H>
#include <FL/fl_ask.H>

#include "manager/instance_service.h"
#include "manager/sha256.h"
#include "manager/ui/application/shared.h"
#include "platform/manager_application.h"
#include "platform/proton_paths.h"

namespace eosr {
namespace manager {
namespace ui {

namespace {

std::string safe_slug(const std::string& display) {
    std::string out;
    bool dash = false;
    for (std::size_t i = 0; i < display.size() && out.size() < 24; i++) {
        char c = display[i];
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
            out.push_back(c);
            dash = false;
        } else if (!out.empty() && !dash) {
            out.push_back('-');
            dash = true;
        }
    }
    while (!out.empty() && out[out.size() - 1] == '-') out.erase(out.size() - 1);
    return out.empty() ? std::string("player") : out;
}

const char* config_code_name(configuration_save_code code) {
    switch (code) {
        case configuration_save_code::saved: return "saved";
        case configuration_save_code::invalid_configuration: return "invalid_configuration";
        case configuration_save_code::invalid_request: return "invalid_request";
        case configuration_save_code::malformed_confirmation_required:
            return "malformed_confirmation_required";
        case configuration_save_code::externally_changed: return "externally_changed";
        case configuration_save_code::backup_exists: return "backup_exists";
        case configuration_save_code::backup_failed: return "backup_failed";
        case configuration_save_code::temporary_exists: return "temporary_exists";
        case configuration_save_code::write_failed: return "write_failed";
        case configuration_save_code::replace_failed: return "replace_failed";
    }
    return "unknown";
}

const char* identity_code_name(identity_export_code code) {
    switch (code) {
        case identity_export_code::exported: return "exported";
        case identity_export_code::invalid_request: return "invalid_request";
        case identity_export_code::source_missing: return "source_missing";
        case identity_export_code::source_unsafe: return "source_unsafe";
        case identity_export_code::destination_exists: return "destination_exists";
        case identity_export_code::copy_failed: return "copy_failed";
        case identity_export_code::source_changed: return "source_changed";
        case identity_export_code::verification_failed: return "verification_failed";
    }
    return "unknown";
}

} // namespace

void manager_window::build_instances_view(int x, int y, int w, int h) {
    Fl_Group* page = new Fl_Group(x, y, w, h, "Instances"); page->color(paper);
    instances_browser_ = new Fl_Hold_Browser(x + 16, y + 20, 330, h - 100);
    instances_browser_->format_char(0);
    instances_browser_->callback(instances_select_cb, this);
    instance_detail_ = new Fl_Text_Display(x + 368, y + 20, w - 386, h - 126);
    instance_detail_->buffer(instance_detail_buffer_); instance_detail_->textfont(FL_COURIER);
    instance_detail_->textsize(12);
    const int by = y + h - 92;
    Fl_Button* create = new Fl_Button(x + 16, by, 106, 34, "New…");
    create->callback(create_instance_cb, this);
    Fl_Button* select = new Fl_Button(x + 132, by, 106, 34, "Use selected");
    select->callback(select_instance_cb, this); select->color(petrol); select->labelcolor(FL_WHITE);
    Fl_Button* rename = new Fl_Button(x + 248, by, 98, 34, "Edit label…");
    rename->callback(rename_instance_cb, this);
    Fl_Button* export_key = new Fl_Button(x + 368, by, 142, 34, "Export identity…");
    export_key->callback(export_identity_cb, this);
    Fl_Button* remove = new Fl_Button(x + 520, by, 112, 34, "Delete…");
    remove->callback(delete_instance_cb, this);
    Fl_Button* open = new Fl_Button(x + 642, by, 142, 34, "Open data folder");
    open->callback(open_instance_cb, this);
    page->end();
}

void manager_window::refresh_instances() {
    instances_browser_->clear();
    stored_game* game = selected_game();
    if (game == 0) {
        instance_detail_buffer_->text("Choose a managed game to create or select an instance.");
        return;
    }
    for (std::size_t i = 0; i < game->state.instances.size(); i++) {
        std::string label = game->state.instances[i].id == game->state.active_instance_id ?
            "● " : "  ";
        label += game->state.instances[i].display_name + "  ·  " + game->state.instances[i].slug;
        instances_browser_->add(browser_item_label(label).c_str());
    }
    if (!game->state.instances.empty()) {
        if (selected_instance_ >= game->state.instances.size()) selected_instance_ = 0;
        instances_browser_->value(static_cast<int>(selected_instance_ + 1));
        const managed_instance& instance = game->state.instances[selected_instance_];
        std::ostringstream text;
        text << "Manager label\n  " << instance.display_name
             << "\n  Cosmetic in this app; Edit label does not change eosr.json."
             << "\n\nEOS Reimagined network name\n  Configure → display_name"
             << "\n  The latest Run's runtime.json is authoritative."
             << "\n\nGame / Steam nickname\n  Separate; this manager never reads or writes it."
             << "\n\nStable manager id\n  " << instance.id
             << "\n\nInstance slug (diagnostic metadata)\n  " << instance.slug
             << "\n\nHost data directory\n  " << instance.data_dir
             << "\n\nTarget-runtime data directory\n  " << instance.target_data_dir
             << "\n\nIdentity\n  profile.key is never copied by presets or support bundles.";
        if (!instance.proton_prefix.empty())
            text << "\n\nVerified Proton mapping\n  " << instance.proton_mapping_name << " → "
                 << instance.proton_mapped_host_root << "\n  prefix: " << instance.proton_prefix;
        instance_detail_buffer_->text(text.str().c_str());
    } else instance_detail_buffer_->text("This game has no managed instance.");
}

bool manager_window::configure_runtime_path(game_state& game, managed_target& target,
                                            managed_instance& instance, std::string& error) {
    error.clear();
#ifdef _WIN32
    (void)game;
    (void)target;
    instance.target_data_dir = instance.data_dir;
    instance.proton_prefix.clear();
    instance.proton_mapping_name.clear();
    instance.proton_mapped_host_root.clear();
    return true;
#else
    if (game.install_kind == steam_install_kind::flatpak_linux &&
        target.kind != eos_binary_kind::windows_x86_64) {
        platform::proton_path_error path_error = platform::proton_path_error::none;
        std::string runtime_path;
        if (!platform::flatpak_steam_runtime_path(game.steam_root, instance.data_dir,
                                                  runtime_path, path_error)) {
            error = "Flatpak Steam cannot map this host instance directory into its sandbox";
            return false;
        }
        instance.target_data_dir = runtime_path;
        instance.proton_prefix.clear();
        instance.proton_mapping_name.clear();
        instance.proton_mapped_host_root.clear();
        return true;
    }
    if (target.kind != eos_binary_kind::windows_x86_64) {
        instance.target_data_dir = instance.data_dir;
        instance.proton_prefix.clear();
        instance.proton_mapping_name.clear();
        instance.proton_mapped_host_root.clear();
        return true;
    }
    if (game.steam_app_id.empty() || game.library_root.empty()) {
        error = "Windows targets on Linux need a discovered Steam app and verified Proton prefix";
        return false;
    }
    const std::string prefix = join_path(join_path(join_path(game.library_root, "steamapps"),
                                                   "compatdata"),
                                         join_path(game.steam_app_id, "pfx"));
    if (!instance.proton_prefix.empty()) {
        platform::proton_path_translation stored;
        stored.prefix_path = instance.proton_prefix;
        stored.host_path = instance.data_dir;
        stored.windows_path = instance.target_data_dir;
        stored.mapped_host_root = instance.proton_mapped_host_root;
        stored.mapping_name = instance.proton_mapping_name;
        stored.drive = stored.windows_path.empty() ? 0 : stored.windows_path[0];
        platform::proton_path_error mapping_error = platform::proton_path_error::none;
        const bool valid = game.install_kind == steam_install_kind::flatpak_linux ?
            platform::validate_flatpak_proton_path_translation(
                game.steam_root, prefix, stored, mapping_error) :
            platform::validate_proton_path_translation(prefix, stored, mapping_error);
        if (prefix != instance.proton_prefix || !valid) {
            error = "Proton drive mapping changed; instance selection is disabled until the "
                    "prefix and runtime namespace mapping are inspected again";
            return false;
        }
        return true;
    }
    platform::proton_path_translation translated;
    platform::proton_path_error mapping_error = platform::proton_path_error::none;
    const bool translated_ok = game.install_kind == steam_install_kind::flatpak_linux ?
        platform::translate_flatpak_host_path_for_proton(
            game.steam_root, prefix, instance.data_dir, translated, mapping_error) :
        platform::translate_host_path_for_proton(
            prefix, instance.data_dir, translated, mapping_error);
    if (!translated_ok) {
        error = "No Proton and runtime-namespace mapping safely round-trips to this managed "
                "instance directory";
        return false;
    }
    instance.target_data_dir = translated.windows_path;
    instance.proton_prefix = translated.prefix_path;
    instance.proton_mapping_name = translated.mapping_name;
    instance.proton_mapped_host_root = translated.mapped_host_root;
    return true;
#endif
}

bool manager_window::load_instance_configuration(const managed_instance& instance,
                                                 manager_configuration& configuration,
                                                 std::string& bytes, bool& malformed,
                                                 std::string& error) {
    malformed = false;
    error.clear();
    const std::string path = join_path(instance.data_dir, "eosr.json");
    const run_io_result read = run_files_.read_file(path, 1024 * 1024, bytes);
    if (read != run_io_result::ok) {
        error = read == run_io_result::missing ? "eosr.json is missing" :
                                                "eosr.json cannot be read safely";
        return false;
    }
    if (!parse_manager_configuration(bytes, configuration, error)) {
        malformed = true;
        configuration = new_instance_configuration(instance.display_name, instance.slug, true);
        return true;
    }
    return true;
}

bool manager_window::edit_configuration(manager_configuration& configuration, bool malformed,
                                        bool& replace_confirmed) {
    replace_confirmed = false;
    return configuration_dialog(configuration, malformed, replace_confirmed);
}

bool manager_window::save_instance_configuration(
    stored_game& game, managed_instance& instance, const manager_configuration& configuration,
    const std::string& expected_sha256, bool malformed, bool replace_confirmed) {
    std::string random_error;
    const std::string transaction = platform::manager_random_id(random_error);
    if (transaction.empty()) {
        set_status("ERROR · configuration cannot be staged: " + random_error, true);
        return false;
    }
    const std::string path = join_path(instance.data_dir, "eosr.json");
    configuration_save_request request;
    request.path = path;
    request.temporary_path = path + ".eosr-stage-" + transaction;
    request.backup_path = path + ".eosr-import-backup";
    request.expected_sha256 = expected_sha256;
    request.owned_backup_sha256 = instance.config_backup_sha256;
    request.existing_was_malformed = malformed;
    request.replace_confirmed = replace_confirmed;
    const configuration_save_result saved =
        save_manager_configuration(request, configuration, transaction_files_);
    if (saved.code != configuration_save_code::saved) {
        record_operation("configure", instance.id, config_code_name(saved.code), false);
        set_status("ERROR · eosr.json was not changed: " + saved.detail, true);
        return false;
    }
    apply_saved_configuration_metadata(instance, saved);
    if (!save_game(game)) {
        record_operation("configure", instance.id, "state_commit_failed", false);
        health_diagnostics_.push_back(
            "eosr.json was saved, but its ownership hash could not be committed to game state");
        refresh_health();
        return false;
    }
    record_operation("configure", instance.id, "saved", true);
    set_status("SAVED · configuration committed atomically");
    return true;
}

void manager_window::configure_instance() {
    if (manager_job_running()) {
        set_status("WAIT · configuration is locked while a bounded manager job runs");
        return;
    }
    stored_game* game = selected_game();
    managed_instance* instance = game == 0 ? 0 : active_instance(*game);
    if (game == 0 || instance == 0) {
        set_status("Choose a managed game and active instance first", true);
        return;
    }
    manager_configuration configuration;
    std::string bytes;
    std::string error;
    bool malformed = false;
    if (!load_instance_configuration(*instance, configuration, bytes, malformed, error)) {
        set_status("ERROR · " + error + " — open the instance folder", true);
        return;
    }
    if (!configuration.import_issues.empty()) {
        fl_message("The existing configuration contains %lu known field(s) with the wrong type. "
                   "Their SDK defaults are shown; unknown valid keys remain preserved.",
                   static_cast<unsigned long>(configuration.import_issues.size()));
    }
    configuration.instance_label = instance->slug;
    bool replace_confirmed = false;
    if (!edit_configuration(configuration, malformed, replace_confirmed)) return;
    configuration.instance_label = instance->slug;
    const std::string expected = sha256_hex(bytes);
    if (save_instance_configuration(*game, *instance, configuration, expected, malformed,
                                    replace_confirmed)) {
        refresh_all();
    }
}

void manager_window::create_instance() {
    if (manager_job_running()) {
        set_status("WAIT · instance changes are locked while a bounded manager job runs");
        return;
    }
    stored_game* game = selected_game();
    if (game == 0) {
        set_status("Choose a managed game first", true);
        return;
    }
    const char* name_value = fl_input(
        "EOS Reimagined network display name (the game/Steam nickname is separate):", "Player");
    if (name_value == 0) return;
    const std::string display_name = name_value;
    const std::string suggested = safe_slug(display_name);
    const char* slug_value = fl_input("Short local instance label (letters, digits, hyphen):",
                                      suggested.c_str());
    if (slug_value == 0) return;
    std::string random_error;
    const std::string id = platform::manager_random_id(random_error);
    if (id.empty()) {
        set_status("ERROR · instance identity unavailable: " + random_error, true);
        return;
    }
    std::string storage_error;
    const std::string instances_root = instance_root_for_game(game->state, storage_error);
    if (instances_root.empty()) {
        set_status("ERROR · " + storage_error, true);
        return;
    }
    std::string directory_error;
    const std::string storage_manager_root =
        parent_path(parent_path(parent_path(instances_root)));
    if (storage_manager_root.empty() ||
        !platform::manager_ensure_private_directory(storage_manager_root, directory_error) ||
        !platform::manager_ensure_private_directory(instances_root, directory_error)) {
        set_status("ERROR · instance root is unavailable: " + directory_error, true);
        return;
    }
    instance_provision_request request;
    request.model.id = id;
    request.model.slug = slug_value;
    request.model.display_name = display_name;
    request.model.instances_root = instances_root;
    request.configuration = new_instance_configuration(display_name, slug_value, true);
    const instance_provision_result provisioned =
        provision_instance(game->state, request, run_files_, transaction_files_);
    if (provisioned.code != instance_provision_code::provisioned) {
        set_status("INSTANCE NOT CREATED · " + provisioned.detail, true);
        return;
    }
    managed_target* target = active_target(*game);
    managed_instance* instance = active_instance(*game);
    std::string mapping_error;
    if (target != 0 && instance != 0 &&
        !configure_runtime_path(game->state, *target, *instance, mapping_error)) {
        health_diagnostics_.push_back(instance->display_name + ": " + mapping_error);
    }
    if (!save_game(*game)) {
        health_diagnostics_.push_back("new instance directory exists but game state was not saved");
        return;
    }
    record_operation("instance_create", id, "created", true);
    selected_instance_ = game->state.instances.size() - 1;
    set_status("CREATED · isolated profile, configuration, and trace directory");
    refresh_all();
}

void manager_window::select_instance() {
    if (manager_job_running()) {
        set_status("WAIT · instance changes are locked while a bounded manager job runs");
        return;
    }
    stored_game* game = selected_game();
    if (game == 0 || selected_instance_ >= game->state.instances.size()) {
        set_status("Choose an instance first", true);
        return;
    }
    managed_target* target = active_target(*game);
    if (target == 0) {
        set_status("The game has no selected EOS target", true);
        return;
    }
    bool in_use = false;
    if (transaction_files_.in_use(target->path, in_use) != transaction_io_result::ok || in_use) {
        set_status("REFUSED · game target is running or its use cannot be ruled out", true);
        return;
    }
    const game_state previous = game->state;
    managed_instance candidate = game->state.instances[selected_instance_];
    std::string mapping_error;
    if (!configure_runtime_path(game->state, *target, candidate, mapping_error)) {
        set_status("INSTANCE DISABLED · " + mapping_error, true);
        return;
    }
    release_artifact artifact;
    const bool have_artifact = catalog_valid_ && catalog_artifact(catalog_, target->kind, artifact);
    installation_probe probe;
    probe.target_path = target->path;
    probe.record_path = target_record_path(game->state, *target);
    probe.journal_path = target->path + ".eosr-journal.json";
    probe.selected_artifact = artifact;
    if (have_artifact) probe.known_reimagined_sha256.push_back(artifact.sha256);
    probe.ambiguous = false;
    std::string random_error;
    update_request update;
    update.transaction_id = platform::manager_random_id(random_error);
    update.release_id = catalog_.release_id;
    update.record_path = probe.record_path;
    update.artifact = artifact;
    update.data_dir = candidate.target_data_dir;
    update_request rollback = update;
    rollback.transaction_id = platform::manager_random_id(random_error);
    for (std::size_t i = 0; i < previous.instances.size(); i++)
        if (previous.instances[i].id == previous.active_instance_id)
            rollback.data_dir = previous.instances[i].target_data_dir;
    if (update.transaction_id.empty() || rollback.transaction_id.empty()) {
        set_status("ERROR · instance switch transaction unavailable: " + random_error, true);
        return;
    }
    if (worker_.joinable()) worker_.join();
    {
        std::lock_guard<std::mutex> lock(worker_mutex_);
        worker_job_ = worker_job::instance_switch_transaction;
        worker_running_ = true;
        pending_target_id_ = target->id;
        pending_switch_previous_ = previous;
        pending_switch_candidate_ = candidate;
        pending_switch_rollback_ = rollback;
        pending_switch_descriptor_changed_ = false;
    }
    set_status("SWITCHING INSTANCE · target hashes and descriptor update run on a worker");
    worker_ = std::thread([this, probe, update, have_artifact]() {
        const installation_health health = inspect_installation(probe, transaction_files_);
        const instance_switch_action action = instance_switch_for(health.state, have_artifact);
        install_result result;
        bool descriptor_changed = false;
        if (action == instance_switch_action::update_owned_descriptor) {
            result = update_installation(update, transaction_files_);
            descriptor_changed = result.code == install_result_code::installed ||
                (result.code == install_result_code::cleanup_incomplete &&
                 result.target_is_reimagined);
        } else if (action == instance_switch_action::commit_state_only) {
            result.code = install_result_code::installed;
        } else {
            result.code = install_result_code::externally_changed;
            result.detail = health.detail.empty() ?
                "installation health must be repaired before switching instances" : health.detail;
        }
        {
            std::lock_guard<std::mutex> lock(worker_mutex_);
            pending_installation_health_ = health;
            pending_install_result_ = result;
            pending_switch_descriptor_changed_ = descriptor_changed;
            worker_running_ = false;
        }
        Fl::awake(worker_awake, this);
    });
}

void manager_window::rename_instance() {
    if (manager_job_running()) {
        set_status("WAIT · instance changes are locked while a bounded manager job runs");
        return;
    }
    stored_game* game = selected_game();
    if (game == 0 || selected_instance_ >= game->state.instances.size()) return;
    const managed_instance& instance = game->state.instances[selected_instance_];
    const char* value = fl_input(
        "New manager label (does not change eosr.json, profile.key, paths, or the game nickname):",
                                 instance.display_name.c_str());
    if (value == 0) return;
    const game_state previous = game->state;
    const instance_operation renamed = rename_instance_model(game->state, instance.id, value);
    if (renamed.code != instance_operation_code::renamed || !save_game(*game)) {
        game->state = previous;
        set_status("RENAME REFUSED · state was not changed", true);
        return;
    }
    record_operation("instance_rename", instance.id, "renamed", true);
    set_status("RENAMED · stable id, slug, and data directory unchanged");
    refresh_all();
}

void manager_window::export_identity() {
    if (manager_job_running()) {
        set_status("WAIT · identity export is locked while a bounded manager job runs");
        return;
    }
    stored_game* game = selected_game();
    if (game == 0 || selected_instance_ >= game->state.instances.size()) return;
    const managed_instance& instance = game->state.instances[selected_instance_];
    Fl_Native_File_Chooser chooser;
    chooser.title("Export private profile identity backup");
    chooser.type(Fl_Native_File_Chooser::BROWSE_SAVE_FILE);
    chooser.options(Fl_Native_File_Chooser::SAVEAS_CONFIRM);
    chooser.preset_file((instance.slug + "-profile.key").c_str());
    if (chooser.show() != 0 || chooser.filename() == 0) return;
    identity_export_request request;
    request.source_path = join_path(instance.data_dir, "profile.key");
    request.destination_path = chooser.filename();
    const identity_export_result exported = export_instance_identity(request, transaction_files_);
    record_operation("identity_export", instance.id, identity_code_name(exported.code),
                     exported.code == identity_export_code::exported);
    if (exported.code == identity_export_code::exported)
        set_status("EXPORTED · private identity copy verified (SHA-256 " + exported.sha256 + ")");
    else
        set_status("EXPORT REFUSED · " + exported.detail, true);
}

void manager_window::delete_instance() {
    if (manager_job_running()) {
        set_status("WAIT · instance changes are locked while a bounded manager job runs");
        return;
    }
    stored_game* game = selected_game();
    if (game == 0 || selected_instance_ >= game->state.instances.size()) return;
    const managed_instance instance = game->state.instances[selected_instance_];
    transaction_file_info profile;
    const bool profile_exists = transaction_files_.inspect(
        join_path(instance.data_dir, "profile.key"), profile) == transaction_io_result::ok;
    identity_disposition disposition = identity_disposition::destroy_confirmed;
    if (profile_exists) {
        const int choice = fl_choice(
            "Deleting this instance can permanently lose its player identity. Retain leaves the "
            "directory untouched; Export verifies a private copy before deletion.",
            "Cancel", "Retain data", "Export + delete");
        if (choice == 0) return;
        if (choice == 1) disposition = identity_disposition::retain_directory;
        if (choice == 2) {
            Fl_Native_File_Chooser chooser;
            chooser.title("Export identity before deleting instance");
            chooser.type(Fl_Native_File_Chooser::BROWSE_SAVE_FILE);
            chooser.options(Fl_Native_File_Chooser::SAVEAS_CONFIRM);
            chooser.preset_file((instance.slug + "-profile.key").c_str());
            if (chooser.show() != 0 || chooser.filename() == 0) return;
            identity_export_request export_request;
            export_request.source_path = join_path(instance.data_dir, "profile.key");
            export_request.destination_path = chooser.filename();
            const identity_export_result exported =
                export_instance_identity(export_request, transaction_files_);
            record_operation("identity_export", instance.id, identity_code_name(exported.code),
                             exported.code == identity_export_code::exported);
            if (exported.code != identity_export_code::exported) {
                set_status("DELETE STOPPED · identity export failed: " + exported.detail, true);
                return;
            }
            disposition = identity_disposition::exported_then_destroy;
        }
    } else if (fl_choice("Delete this managed instance and its owned data directory?",
                         "Cancel", "Delete", 0) != 1) return;

    const game_state previous = game->state;
    instance_delete_request request;
    request.id = instance.id;
    request.confirmed = true;
    request.profile_key_exists = profile_exists;
    request.identity = disposition;
    const instance_operation removed = delete_instance_model(game->state, request);
    if ((removed.code != instance_operation_code::removed &&
         removed.code != instance_operation_code::removed_retained) || !save_game(*game)) {
        game->state = previous;
        set_status("DELETE REFUSED · managed state was not changed", true);
        return;
    }
    const instance_delete_commit_action next = instance_delete_after_commit(
        disposition == identity_disposition::retain_directory);
    selected_instance_ = 0;
    if (next == instance_delete_commit_action::start_cleanup_worker) {
        const std::string instance_directory = parent_path(instance.data_dir);
        owned_tree_remove_request tree;
        tree.parent_directory = parent_path(instance_directory);
        tree.directory = instance_directory;
        if (run_worker_.joinable()) run_worker_.join();
        {
            std::lock_guard<std::mutex> lock(run_worker_mutex_);
            run_worker_job_ = run_worker_job::remove_instance;
            run_worker_running_ = true;
            pending_run_id_ = instance.id;
            pending_remove_directory_ = instance_directory;
        }
        set_status("DELETING INSTANCE · complete bounded preflight before any removal");
        run_worker_ = std::thread([this, tree]() {
            const owned_tree_remove_result deleted = remove_owned_tree(tree, run_files_);
            {
                std::lock_guard<std::mutex> lock(run_worker_mutex_);
                pending_remove_result_ = deleted;
                run_worker_running_ = false;
            }
            Fl::awake(run_worker_awake, this);
        });
        refresh_instances();
        refresh_health();
    } else {
        record_operation("instance_delete", instance.id, "retained", true);
        set_status("REMOVED · identity directory retained by request");
        refresh_all();
    }
}

void manager_window::open_instance_folder() {
    stored_game* game = selected_game();
    if (game == 0 || selected_instance_ >= game->state.instances.size()) return;
    const platform::manager_action_result opened = platform::manager_open_location(
        game->state.instances[selected_instance_].data_dir, false);
    set_status(opened.ok ? "OPEN REQUEST ACCEPTED · instance data" :
                           "OPEN FAILED · " + opened.detail, !opened.ok);
}

void manager_window::instances_select_cb(Fl_Widget*, void* self) {
    manager_window* window = static_cast<manager_window*>(self);
    const int selected = window->instances_browser_->value() - 1;
    if (selected >= 0) window->selected_instance_ = static_cast<std::size_t>(selected);
    window->refresh_instances();
}

void manager_window::create_instance_cb(Fl_Widget*, void* self) {
    static_cast<manager_window*>(self)->create_instance();
}
void manager_window::select_instance_cb(Fl_Widget*, void* self) {
    static_cast<manager_window*>(self)->select_instance();
}
void manager_window::rename_instance_cb(Fl_Widget*, void* self) {
    static_cast<manager_window*>(self)->rename_instance();
}
void manager_window::export_identity_cb(Fl_Widget*, void* self) {
    static_cast<manager_window*>(self)->export_identity();
}
void manager_window::delete_instance_cb(Fl_Widget*, void* self) {
    static_cast<manager_window*>(self)->delete_instance();
}
void manager_window::open_instance_cb(Fl_Widget*, void* self) {
    static_cast<manager_window*>(self)->open_instance_folder();
}

} // namespace ui
} // namespace manager
} // namespace eosr
