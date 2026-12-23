#include "manager/launch_service.h"

#include "manager/configuration_model.h"
#include "manager/manager_paths.h"
#include "platform/proton_paths.h"

namespace eosr {
namespace manager {

namespace {

void set_runtime_path(managed_instance& instance, const std::string& target_data_dir) {
    instance.target_data_dir = target_data_dir;
    instance.proton_prefix.clear();
    instance.proton_mapping_name.clear();
    instance.proton_mapped_host_root.clear();
}

#ifndef _WIN32
bool stored_mapping_valid(const game_state& game, const std::string& prefix,
                          const managed_instance& instance) {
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
    return prefix == instance.proton_prefix && valid;
}
#endif

} // namespace

std::string instances_root(const std::string& manager_root, const game_state& game,
                           std::string& error) {
    error.clear();
#ifndef _WIN32
    if (game.install_kind == steam_install_kind::flatpak_linux) {
        platform::flatpak_steam_path_roots roots;
        platform::proton_path_error path_error = platform::proton_path_error::none;
        if (!platform::flatpak_steam_manager_roots(game.steam_root, roots, path_error)) {
            error = "Flatpak Steam root cannot be proven for isolated runtime storage";
            return std::string();
        }
        return join_path(join_path(join_path(roots.manager_host_root, "games"), game.id),
                         "instances");
    }
#endif
    return join_path(join_path(join_path(manager_root, "games"), game.id), "instances");
}

runtime_path_code map_runtime_path(const game_state& game, const managed_target& target,
                                   stored_mapping_policy policy, managed_instance& instance) {
#ifdef _WIN32
    (void)game;
    (void)target;
    (void)policy;
    set_runtime_path(instance, instance.data_dir);
    return runtime_path_code::mapped;
#else
    const bool flatpak = game.install_kind == steam_install_kind::flatpak_linux;
    if (target.kind != eos_binary_kind::windows_x86_64) {
        std::string runtime_path = instance.data_dir;
        platform::proton_path_error path_error = platform::proton_path_error::none;
        if (flatpak && !platform::flatpak_steam_runtime_path(game.steam_root, instance.data_dir,
                                                             runtime_path, path_error)) {
            return runtime_path_code::flatpak_unmapped;
        }
        set_runtime_path(instance, runtime_path);
        return runtime_path_code::mapped;
    }
    if (game.steam_app_id.empty() || game.library_root.empty()) {
        return runtime_path_code::steam_app_missing;
    }
    const std::string prefix = join_path(join_path(join_path(game.library_root, "steamapps"),
                                                   "compatdata"),
                                         join_path(game.steam_app_id, "pfx"));
    if (policy == stored_mapping_policy::refuse_changed && !instance.proton_prefix.empty()) {
        return stored_mapping_valid(game, prefix, instance) ? runtime_path_code::mapped :
                                                              runtime_path_code::mapping_changed;
    }
    platform::proton_path_translation translated;
    platform::proton_path_error mapping_error = platform::proton_path_error::none;
    const bool translated_ok = flatpak ?
        platform::translate_flatpak_host_path_for_proton(
            game.steam_root, prefix, instance.data_dir, translated, mapping_error) :
        platform::translate_host_path_for_proton(
            prefix, instance.data_dir, translated, mapping_error);
    if (!translated_ok) {
        return runtime_path_code::no_mapping;
    }
    instance.target_data_dir = translated.windows_path;
    instance.proton_prefix = translated.prefix_path;
    instance.proton_mapping_name = translated.mapping_name;
    instance.proton_mapped_host_root = translated.mapped_host_root;
    return runtime_path_code::mapped;
#endif
}

install_plan plan_installation(const managed_target& target, const managed_instance& instance,
                               const std::string& record_path, const release_artifact& artifact,
                               const std::string& release_id) {
    install_plan plan;
    plan.probe.target_path = target.path;
    plan.probe.record_path = record_path;
    plan.probe.journal_path = target.path + ".eosr-journal.json";
    plan.probe.selected_artifact = artifact;
    plan.probe.known_reimagined_sha256.push_back(artifact.sha256);
    plan.probe.ambiguous = false;
    plan.install.release_id = release_id;
    plan.install.target_path = target.path;
    plan.install.artifact = artifact;
    plan.install.backup_path = target.path + ".eosr-original";
    plan.install.journal_path = plan.probe.journal_path;
    plan.install.descriptor_path = join_path(parent_path(target.path), "eosr-bootstrap.json");
    plan.install.record_path = record_path;
    plan.install.data_dir = instance.target_data_dir;
    plan.update.release_id = release_id;
    plan.update.record_path = record_path;
    plan.update.artifact = artifact;
    plan.update.data_dir = instance.target_data_dir;
    return plan;
}

install_action install_action_for(installation_state state) {
    switch (state) {
        case installation_state::original: return install_action::install;
        case installation_state::installed_current:
        case installation_state::installed_other_build: return install_action::update;
        case installation_state::recovery_required: return install_action::recover;
        default: return install_action::none;
    }
}

const char* install_action_name(install_action action) {
    switch (action) {
        case install_action::none: return "none";
        case install_action::install: return "install";
        case install_action::update: return "update";
        case install_action::recover: return "recover";
    }
    return "none";
}

install_result run_installation(install_action action, const install_plan& plan,
                                const std::string& transaction_id,
                                transaction_filesystem& filesystem) {
    if (action == install_action::install) {
        install_request install = plan.install;
        install.transaction_id = transaction_id;
        return install_release(install, filesystem);
    }
    if (action == install_action::update) {
        update_request update = plan.update;
        update.transaction_id = transaction_id;
        return update_installation(update, filesystem);
    }
    if (action == install_action::recover) {
        return recover_installation(plan.probe.journal_path, filesystem);
    }
    return install_result();
}

std::string instance_trace_root(const managed_instance& instance, run_filesystem& filesystem) {
    manager_configuration configuration;
    std::string bytes;
    std::string error;
    if (filesystem.read_file(join_path(instance.data_dir, "eosr.json"), 1024 * 1024, bytes) !=
            run_io_result::ok ||
        !parse_manager_configuration(bytes, configuration, error) ||
        configuration.trace_dir.empty()) {
        return join_path(instance.data_dir, "traces");
    }
    return manager_absolute_path(configuration.trace_dir) ?
        configuration.trace_dir : join_path(instance.data_dir, configuration.trace_dir);
}

bool prepare_steam_launch(const game_state& game, prepared_steam_launch& out, std::string& error) {
    out = prepared_steam_launch();
    out.app_id = game.steam_app_id;
    std::string executable;
#ifdef _WIN32
    out.adapter = game.steam_root.empty() ? steam_launch_adapter::windows_uri :
                                            steam_launch_adapter::windows_client;
    if (out.adapter == steam_launch_adapter::windows_client)
        executable = join_path(game.steam_root, "steam.exe");
#else
    out.adapter = game.install_kind == steam_install_kind::flatpak_linux ?
        steam_launch_adapter::flatpak_linux : steam_launch_adapter::linux_client;
    if (out.adapter == steam_launch_adapter::linux_client)
        executable = join_path(game.steam_root, "steam.sh");
#endif
    return build_steam_launch_request(out.adapter, executable, out.app_id, out.request, error);
}

bool fallback_steam_launch(const prepared_steam_launch& prepared, steam_launch_request& out) {
    std::string error;
    if (prepared.adapter == steam_launch_adapter::linux_client)
        return build_steam_launch_request(steam_launch_adapter::desktop_uri, std::string(),
                                          prepared.app_id, out, error);
    if (prepared.adapter == steam_launch_adapter::windows_client)
        return build_steam_launch_request(steam_launch_adapter::windows_uri, std::string(),
                                          prepared.app_id, out, error);
    return false;
}

platform::manager_action_result submit_steam_launch(const prepared_steam_launch& prepared) {
    const platform::manager_action_result launched =
        platform::manager_launch_steam(prepared.request);
    steam_launch_request fallback;
    if (launched.ok || !fallback_steam_launch(prepared, fallback)) {
        return launched;
    }
    return platform::manager_launch_steam(fallback);
}

const run_summary* first_new_run(const std::vector<run_summary>& runs,
                                 const std::set<std::string>& known) {
    for (std::size_t i = 0; i < runs.size(); i++) {
        if (known.count(runs[i].run_id) == 0 && runs[i].sdk_initialized) {
            return &runs[i];
        }
    }
    return 0;
}

} // namespace manager
} // namespace eosr
