#include <chrono>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "manager/configuration_model.h"
#include "manager/install_transaction.h"
#include "manager/instance_service.h"
#include "manager/json.h"
#include "manager/manager_info.h"
#include "manager/manager_state.h"
#include "manager/run_service.h"
#include "manager/sha256.h"
#include "manager/state_store.h"
#include "manager/steam_discovery.h"
#include "manager/steam_launch.h"
#include "manager/target_inspection.h"
#include "platform/manager_application.h"
#include "platform/manager_discovery.h"
#include "platform/manager_runs.h"
#include "platform/manager_transactions.h"
#include "platform/proton_paths.h"

namespace {

using namespace eosr;
using namespace eosr::manager;

int usage(const char* detail = 0) {
    if (detail != 0) std::cerr << "error: " << detail << "\n\n";
    std::cerr <<
        "EOS Reimagined Manager headless adapter\n"
        "usage:\n"
        "  eosr-manager-cli version\n"
        "  eosr-manager-cli steam-scan\n"
        "  eosr-manager-cli target-scan <game-root>\n"
        "  eosr-manager-cli artifact-verify <windows|linux> <path> <bytes> <sha256>\n"
        "  eosr-manager-cli status <target> <record> <journal> <windows|linux> "
            "<artifact> <bytes> <sha256> [known-sha256...]\n"
        "  eosr-manager-cli install <tx-id> <release-id> <target> <artifact> "
            "<windows|linux> <bytes> <sha256> <backup> <journal> <descriptor> <record> <data-dir>\n"
        "  eosr-manager-cli update <tx-id> <release-id> <record> <artifact> "
            "<windows|linux> <bytes> <sha256> <data-dir>\n"
        "  eosr-manager-cli recover <journal>\n"
        "  eosr-manager-cli restore <record>\n"
        "  eosr-manager-cli runs <trace-root>\n"
        "  eosr-manager-cli bundle <run-directory> <new-sibling-directory> [generated-utc]\n"
        "  eosr-manager-cli install-and-launch <appid> <artifact-path> [display-name] "
            "[--no-launch] [--trace <off|errors|lifecycle|full>]\n";
    return 64;
}

bool decimal_size(const std::string& text, std::size_t& out) {
    if (text.empty()) return false;
    u64 value = 0;
    for (std::size_t i = 0; i < text.size(); i++) {
        if (text[i] < '0' || text[i] > '9') return false;
        const u64 digit = static_cast<u64>(text[i] - '0');
        if (value > (std::numeric_limits<u64>::max() - digit) / 10) return false;
        value = value * 10 + digit;
    }
    if (value > static_cast<u64>((std::numeric_limits<std::size_t>::max)())) return false;
    out = static_cast<std::size_t>(value);
    return true;
}

bool binary_kind(const std::string& text, eos_binary_kind& out) {
    if (text == "windows") out = eos_binary_kind::windows_x86_64;
    else if (text == "linux") out = eos_binary_kind::linux_x86_64;
    else return false;
    return true;
}

const char* kind_name(eos_binary_kind kind) {
    if (kind == eos_binary_kind::windows_x86_64) return "windows_x86_64";
    if (kind == eos_binary_kind::linux_x86_64) return "linux_x86_64";
    return "unknown";
}

const char* install_code(install_result_code code) {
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

const char* state_name(installation_state state) {
    switch (state) {
        case installation_state::original: return "original";
        case installation_state::installed_current: return "installed_current";
        case installation_state::installed_other_build: return "installed_other_build";
        case installation_state::externally_changed: return "externally_changed";
        case installation_state::recovery_required: return "recovery_required";
        case installation_state::original_unknown: return "original_unknown";
        case installation_state::missing: return "missing";
        case installation_state::ambiguous: return "ambiguous";
        case installation_state::unwritable: return "unwritable";
    }
    return "unknown";
}

const char* artifact_code(artifact_verification_code code) {
    switch (code) {
        case artifact_verification_code::verified: return "verified";
        case artifact_verification_code::invalid_manifest: return "invalid_manifest";
        case artifact_verification_code::missing: return "missing";
        case artifact_verification_code::unreadable: return "unreadable";
        case artifact_verification_code::too_large: return "too_large";
        case artifact_verification_code::size_mismatch: return "size_mismatch";
        case artifact_verification_code::kind_mismatch: return "kind_mismatch";
        case artifact_verification_code::hash_mismatch: return "hash_mismatch";
    }
    return "unknown";
}

const char* run_status(diagnostic_run_status status) {
    if (status == diagnostic_run_status::active) return "active";
    if (status == diagnostic_run_status::completed) return "completed";
    return "incomplete";
}

const char* bundle_code_name(support_bundle_code code) {
    switch (code) {
        case support_bundle_code::created: return "created";
        case support_bundle_code::invalid_request: return "invalid_request";
        case support_bundle_code::run_missing: return "run_missing";
        case support_bundle_code::bundle_exists: return "bundle_exists";
        case support_bundle_code::source_invalid: return "source_invalid";
        case support_bundle_code::create_failed: return "create_failed";
        case support_bundle_code::write_failed: return "write_failed";
        case support_bundle_code::cleanup_incomplete: return "cleanup_incomplete";
    }
    return "unknown";
}

int emit(const json_value& value, int code = 0) {
    std::cout << serialize_json(value) << "\n";
    return code;
}

json_value install_json(const install_result& result) {
    json_value out = json_object();
    out.members["code"] = json_string(install_code(result.code));
    out.members["detail"] = result.detail.empty() ? json_value() : json_string(result.detail);
    out.members["target_is_reimagined"] = json_bool(result.target_is_reimagined);
    return out;
}

release_artifact artifact_from(char** argv, int kind_at, int path_at, int size_at, int hash_at,
                               bool& ok) {
    release_artifact artifact;
    ok = binary_kind(argv[kind_at], artifact.kind) &&
         decimal_size(argv[size_at], artifact.bytes);
    artifact.path = argv[path_at];
    artifact.sha256 = argv[hash_at];
    return artifact;
}

int steam_scan() {
    platform::manager_discovery_filesystem filesystem;
    const steam_discovery_result found =
        discover_steam_games(platform::platform_steam_root_candidates(), filesystem);
    json_value out = json_object();
    json_value games = json_array();
    for (std::size_t i = 0; i < found.games.size(); i++) {
        json_value game = json_object();
        game.members["app_id"] = json_string(found.games[i].app_id);
        game.members["name"] = json_string(found.games[i].name);
        game.members["install_root"] = json_string(found.games[i].install_root);
        game.members["steam_root"] = json_string(found.games[i].steam_root);
        game.members["flatpak"] = json_bool(found.games[i].kind == steam_install_kind::flatpak_linux);
        games.elements.push_back(game);
    }
    out.members["games"] = games;
    json_value diagnostics = json_array();
    for (std::size_t i = 0; i < found.diagnostics.size(); i++) {
        json_value item = json_object();
        item.members["code"] = json_string(found.diagnostics[i].code);
        item.members["path"] = json_string(found.diagnostics[i].path);
        item.members["detail"] = json_string(found.diagnostics[i].detail);
        diagnostics.elements.push_back(item);
    }
    out.members["diagnostics"] = diagnostics;
    return emit(out);
}

int target_scan(const std::string& root) {
    platform::manager_discovery_filesystem filesystem;
    const target_scan_result found = scan_eos_targets(root, filesystem);
    json_value out = json_object();
    json_value targets = json_array();
    for (std::size_t i = 0; i < found.targets.size(); i++) {
        const target_recommendation recommendation =
            recommend_eos_target(found.targets, found.targets[i].kind);
        json_value item = json_object();
        item.members["path"] = json_string(found.targets[i].path);
        item.members["canonical_path"] = json_string(found.targets[i].canonical_path);
        item.members["kind"] = json_string(kind_name(found.targets[i].kind));
        item.members["symlink"] = json_bool(found.targets[i].is_symlink);
        const bool recommended = recommendation.code == target_recommendation_code::unique &&
                                 recommendation.target_index == i;
        item.members["recommended"] = json_bool(recommended);
        item.members["recommendation_evidence"] =
            json_string(recommended ? recommendation.evidence :
                (recommendation.code == target_recommendation_code::unique ?
                    "stronger_compatible_candidate_exists" : recommendation.evidence));
        targets.elements.push_back(item);
    }
    out.members["targets"] = targets;
    json_value diagnostics = json_array();
    for (std::size_t i = 0; i < found.diagnostics.size(); i++) {
        json_value item = json_object();
        item.members["code"] = json_string(found.diagnostics[i].code);
        item.members["path"] = json_string(found.diagnostics[i].path);
        item.members["detail"] = json_string(found.diagnostics[i].detail);
        diagnostics.elements.push_back(item);
    }
    out.members["diagnostics"] = diagnostics;
    return emit(out, found.targets.empty() ? 3 : 0);
}

int runs(const std::string& root) {
    platform::manager_run_filesystem filesystem;
    run_summary_cache cache;
    const run_index_result indexed = index_diagnostic_runs(root, filesystem, cache);
    json_value out = json_object();
    json_value values = json_array();
    for (std::size_t i = 0; i < indexed.runs.size(); i++) {
        const run_summary& source = indexed.runs[i];
        json_value run = json_object();
        run.members["run_id"] = json_string(source.run_id);
        run.members["directory"] = json_string(source.directory);
        run.members["status"] = json_string(run_status(source.status));
        run.members["emulator_build"] = json_string(source.emulator_build);
        run.members["sdk_initialized"] = json_bool(source.sdk_initialized);
        run.members["trace_invalid"] = json_bool(source.trace_invalid);
        run.members["discovery_port"] = json_int(static_cast<i64>(source.discovery_port));
        run.members["discover_count"] = json_int(static_cast<i64>(source.discover_count));
        run.members["handshake_count"] = json_int(static_cast<i64>(source.handshake_count));
        run.members["adopt_count"] = json_int(static_cast<i64>(source.adopt_count));
        run.members["drop_count"] = json_int(static_cast<i64>(source.drop_count));
        run.members["p2p_bytes_sent"] = json_int(static_cast<i64>(source.p2p_bytes_sent));
        run.members["p2p_bytes_received"] = json_int(static_cast<i64>(source.p2p_bytes_received));
        values.elements.push_back(run);
    }
    out.members["runs"] = values;
    out.members["diagnostic_count"] = json_int(static_cast<i64>(indexed.diagnostics.size()));
    return emit(out);
}

// --- install-and-launch: headless mirror of the GUI install_or_update + launch flow ------------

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

std::string base_name(const std::string& path) {
    const std::string::size_type at = path.find_last_of("/\\");
    return at == std::string::npos ? path : path.substr(at + 1);
}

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
    return out.empty() ? std::string("alpha") : out;
}

void emit_line(const json_value& value) { std::cout << serialize_json(value) << std::endl; }

json_value phase_object(const std::string& phase) {
    json_value out = json_object();
    out.members["phase"] = json_string(phase);
    return out;
}

int fail_phase(const std::string& phase, const std::string& error) {
    json_value detail = phase_object(phase);
    detail.members["ok"] = json_bool(false);
    detail.members["error"] = json_string(error);
    emit_line(detail);
    json_value summary = phase_object("summary");
    summary.members["ok"] = json_bool(false);
    summary.members["failed_phase"] = json_string(phase);
    summary.members["error"] = json_string(error);
    emit_line(summary);
    return 2;
}

const char* provision_code_name(instance_provision_code code) {
    switch (code) {
        case instance_provision_code::provisioned: return "provisioned";
        case instance_provision_code::invalid_model: return "invalid_model";
        case instance_provision_code::invalid_configuration: return "invalid_configuration";
        case instance_provision_code::root_missing: return "root_missing";
        case instance_provision_code::path_exists: return "path_exists";
        case instance_provision_code::directory_failed: return "directory_failed";
        case instance_provision_code::configuration_failed: return "configuration_failed";
        case instance_provision_code::cleanup_incomplete: return "cleanup_incomplete";
    }
    return "unknown";
}

managed_target* find_target_by_path(game_state& state, const std::string& path) {
    for (std::size_t i = 0; i < state.targets.size(); i++)
        if (state.targets[i].path == path) return &state.targets[i];
    return 0;
}

managed_instance* active_instance_of(game_state& state) {
    for (std::size_t i = 0; i < state.instances.size(); i++)
        if (state.instances[i].id == state.active_instance_id) return &state.instances[i];
    if (!state.instances.empty()) return &state.instances[state.instances.size() - 1];
    return 0;
}

int install_and_launch(int argc, char** argv) {
    // 0. Parse arguments: <appid> <artifact-path> [display-name] [--no-launch] [--trace <level>]
    std::vector<std::string> positionals;
    bool no_launch = false;
    std::string trace_level = "full";
    for (int i = 2; i < argc; i++) {
        const std::string arg = argv[i];
        if (arg == "--no-launch") {
            no_launch = true;
        } else if (arg == "--trace") {
            if (i + 1 >= argc) return usage("--trace requires a value");
            trace_level = argv[++i];
        } else if (arg.size() >= 2 && arg[0] == '-' && arg[1] == '-') {
            return usage("unknown flag for install-and-launch");
        } else {
            positionals.push_back(arg);
        }
    }
    if (positionals.size() < 2 || positionals.size() > 3)
        return usage("install-and-launch requires <appid> <artifact-path> [display-name]");
    const std::string appid = positionals[0];
    const std::string artifact_path = positionals[1];
    const std::string display_name = positionals.size() == 3 ? positionals[2] : "AlphaTester";
    {
        const char* trace_choices[] = {"off", "errors", "lifecycle", "full"};
        bool ok = false;
        for (std::size_t i = 0; i < 4; i++) if (trace_level == trace_choices[i]) ok = true;
        if (!ok) return usage("--trace must be off, errors, lifecycle, or full");
    }
    if (appid.empty()) return usage("appid must not be empty");

    platform::manager_discovery_filesystem discovery_files;
    platform::manager_transaction_filesystem transaction_files;
    platform::manager_run_filesystem run_files;

    // 1. Storage: ensure the private manager data root and its games/logs children.
    const std::string root = platform::manager_data_root();
    if (root.empty()) return fail_phase("storage", "platform data directory is unavailable");
    {
        std::string error;
        const char* children[] = {"", "games", "logs"};
        for (std::size_t i = 0; i < sizeof(children) / sizeof(children[0]); i++) {
            const std::string path = children[i][0] == '\0' ? root : join_path(root, children[i]);
            if (!platform::manager_ensure_private_directory(path, error))
                return fail_phase("storage", error);
        }
        json_value out = phase_object("storage");
        out.members["ok"] = json_bool(true);
        out.members["root"] = json_string(root);
        emit_line(out);
    }

    // 2. Discover the Steam game and build (or reuse) its managed game_state.
    const std::string game_id = sha256_hex("eosr-cli-game:" + appid).substr(0, 32);
    const std::string game_root = join_path(join_path(root, "games"), game_id);
    const std::string game_json = join_path(game_root, "game.json");
    game_state state;
    std::string existing_sha;
    {
        const steam_discovery_result found =
            discover_steam_games(platform::platform_steam_root_candidates(), discovery_files);
        const steam_game_installation* installation = 0;
        for (std::size_t i = 0; i < found.games.size(); i++)
            if (found.games[i].app_id == appid) { installation = &found.games[i]; break; }

        const game_state_load_result loaded = load_game_state(game_json, transaction_files);
        const bool reused = loaded.code == state_load_code::loaded && loaded.state.id == game_id;
        if (loaded.code != state_load_code::loaded && loaded.code != state_load_code::missing)
            return fail_phase("discover", "existing game.json is unreadable: " + loaded.detail);
        if (reused) {
            state = loaded.state;
            existing_sha = loaded.sha256;
        } else if (installation != 0) {
            state = game_state();
            state.id = game_id;
            state.steam_app_id = installation->app_id;
            state.display_name = installation->name.empty() ?
                base_name(installation->install_root) : installation->name;
            state.install_root = installation->install_root;
            state.steam_root = installation->steam_root;
            state.library_root = installation->library_root;
            state.install_kind = installation->kind;
            state.manual = false;
        } else {
            return fail_phase("discover",
                              "no installed Steam game with app_id " + appid + " was discovered");
        }
        json_value out = phase_object("discover");
        out.members["ok"] = json_bool(true);
        out.members["app_id"] = json_string(appid);
        out.members["id"] = json_string(game_id);
        out.members["reused_state"] = json_bool(reused);
        out.members["discovered"] = json_bool(installation != 0);
        out.members["install_root"] = json_string(state.install_root);
        out.members["library_root"] = json_string(state.library_root);
        out.members["steam_root"] = json_string(state.steam_root);
        out.members["flatpak"] =
            json_bool(state.install_kind == steam_install_kind::flatpak_linux);
        emit_line(out);
    }

    // Ensure the per-game directory chain the transaction records live in.
    {
        std::string error;
        if (!platform::manager_ensure_private_directory(game_root, error) ||
            !platform::manager_ensure_private_directory(join_path(game_root, "targets"), error))
            return fail_phase("discover", "game storage directory is unavailable: " + error);
    }

    // 3. Target: scan and pick the unique recommended windows_x86_64 EOS target.
    managed_target* target = 0;
    {
        const target_scan_result scan = scan_eos_targets(state.install_root, discovery_files);
        const target_recommendation recommendation =
            recommend_eos_target(scan.targets, eos_binary_kind::windows_x86_64);
        if (recommendation.code != target_recommendation_code::unique)
            return fail_phase("target",
                "no unique recommended windows_x86_64 EOS target (" + recommendation.evidence + ")");
        const eos_target& chosen = scan.targets[recommendation.target_index];
        if (chosen.kind != eos_binary_kind::windows_x86_64)
            return fail_phase("target", "recommended target is not windows_x86_64");
        target = find_target_by_path(state, chosen.canonical_path);
        if (target == 0) {
            std::string id_error;
            managed_target added;
            added.id = platform::manager_random_id(id_error);
            if (added.id.empty()) return fail_phase("target", "target id unavailable: " + id_error);
            added.path = chosen.canonical_path;
            added.kind = chosen.kind;
            state.targets.push_back(added);
            target = &state.targets[state.targets.size() - 1];
        }
        state.active_target_id = target->id;
        json_value out = phase_object("target");
        out.members["ok"] = json_bool(true);
        out.members["target_id"] = json_string(target->id);
        out.members["path"] = json_string(target->path);
        out.members["kind"] = json_string(kind_name(target->kind));
        out.members["evidence"] = json_string(recommendation.evidence);
        emit_line(out);
    }

    // 4. Artifact: verify the local DLL and adopt its actual kind/bytes/sha256.
    release_artifact artifact;
    {
        release_artifact probe_artifact;
        probe_artifact.path = artifact_path;
        probe_artifact.kind = eos_binary_kind::windows_x86_64;
        probe_artifact.bytes = 1;
        probe_artifact.sha256 = std::string(64, '0');
        const artifact_verification probed =
            verify_release_artifact(probe_artifact, discovery_files);
        if (probed.code == artifact_verification_code::missing ||
            probed.code == artifact_verification_code::unreadable ||
            probed.code == artifact_verification_code::too_large ||
            probed.code == artifact_verification_code::invalid_manifest)
            return fail_phase("artifact", std::string("artifact could not be read: ") +
                                              artifact_code(probed.code));
        artifact.path = artifact_path;
        artifact.kind = probed.actual_kind;
        artifact.bytes = probed.actual_bytes;
        artifact.sha256 = probed.actual_sha256;
        const artifact_verification verified = verify_release_artifact(artifact, discovery_files);
        if (verified.code != artifact_verification_code::verified)
            return fail_phase("artifact", std::string("artifact verification failed: ") +
                                              artifact_code(verified.code));
        if (artifact.kind != target->kind)
            return fail_phase("artifact", "artifact kind " + std::string(kind_name(artifact.kind)) +
                                              " does not match target kind " +
                                              std::string(kind_name(target->kind)));
        json_value out = phase_object("artifact");
        out.members["ok"] = json_bool(true);
        out.members["path"] = json_string(artifact.path);
        out.members["kind"] = json_string(kind_name(artifact.kind));
        out.members["bytes"] = json_int(static_cast<i64>(artifact.bytes));
        out.members["sha256"] = json_string(artifact.sha256);
        emit_line(out);
    }

    // 5. Instance: reuse the active instance, or provision a fresh one.
    managed_instance* instance = active_instance_of(state);
    {
        const bool reused = instance != 0;
        if (instance == 0) {
            std::string storage_error;
            std::string instances_root;
#ifdef _WIN32
            instances_root = join_path(game_root, "instances");
#else
            if (state.install_kind != steam_install_kind::flatpak_linux) {
                instances_root = join_path(game_root, "instances");
            } else {
                platform::flatpak_steam_path_roots roots;
                platform::proton_path_error path_error = platform::proton_path_error::none;
                if (!platform::flatpak_steam_manager_roots(state.steam_root, roots, path_error))
                    return fail_phase("instance",
                        "Flatpak Steam root cannot be proven for isolated runtime storage");
                instances_root = join_path(
                    join_path(join_path(roots.manager_host_root, "games"), state.id), "instances");
            }
#endif
            if (instances_root.empty())
                return fail_phase("instance", "instance root path is unavailable");
            const std::string storage_manager_root =
                parent_path(parent_path(parent_path(instances_root)));
            if (storage_manager_root.empty() ||
                !platform::manager_ensure_private_directory(storage_manager_root, storage_error) ||
                !platform::manager_ensure_private_directory(instances_root, storage_error))
                return fail_phase("instance", "instance root is unavailable: " + storage_error);

            std::string id_error;
            instance_provision_request request;
            request.model.id = platform::manager_random_id(id_error);
            if (request.model.id.empty())
                return fail_phase("instance", "instance id unavailable: " + id_error);
            request.model.slug = safe_slug(display_name);
            request.model.display_name = display_name;
            request.model.instances_root = instances_root;
            manager_configuration config =
                new_instance_configuration(display_name, request.model.slug, true);
            config.trace_level = trace_level;
            config.log_level = "trace";
            request.configuration = config;
            const instance_provision_result provisioned =
                provision_instance(state, request, run_files, transaction_files);
            if (provisioned.code != instance_provision_code::provisioned)
                return fail_phase("instance", std::string(provision_code_name(provisioned.code)) +
                                                  ": " + provisioned.detail);
            instance = active_instance_of(state);
        }
        if (instance == 0) return fail_phase("instance", "active instance is unavailable");
        json_value out = phase_object("instance");
        out.members["ok"] = json_bool(true);
        out.members["instance_id"] = json_string(instance->id);
        out.members["slug"] = json_string(instance->slug);
        out.members["reused"] = json_bool(reused);
        out.members["data_dir"] = json_string(instance->data_dir);
        out.members["trace_level"] = json_string(trace_level);
        out.members["log_level"] = json_string("trace");
        emit_line(out);
    }
    state.active_instance_id = instance->id;

    // 6. Runtime path: mirror the GUI's configure_runtime_path. On native Windows the target sees the
    // host data dir directly; a non-Windows target on Linux likewise (Flatpak needs only the sandbox
    // namespace hop); a Windows DLL under Proton is translated into the prefix's dosdevices namespace.
    {
#ifdef _WIN32
        instance->target_data_dir = instance->data_dir;
        instance->proton_prefix.clear();
        instance->proton_mapping_name.clear();
        instance->proton_mapped_host_root.clear();
#else
        if (state.install_kind == steam_install_kind::flatpak_linux &&
            target->kind != eos_binary_kind::windows_x86_64) {
            platform::proton_path_error path_error = platform::proton_path_error::none;
            std::string runtime_path;
            if (!platform::flatpak_steam_runtime_path(state.steam_root, instance->data_dir,
                                                      runtime_path, path_error))
                return fail_phase("runtime_path",
                    "Flatpak Steam cannot map this host instance directory into its sandbox");
            instance->target_data_dir = runtime_path;
            instance->proton_prefix.clear();
            instance->proton_mapping_name.clear();
            instance->proton_mapped_host_root.clear();
        } else if (target->kind != eos_binary_kind::windows_x86_64) {
            instance->target_data_dir = instance->data_dir;
            instance->proton_prefix.clear();
            instance->proton_mapping_name.clear();
            instance->proton_mapped_host_root.clear();
        } else {
            if (state.library_root.empty() || state.steam_app_id.empty())
                return fail_phase("runtime_path",
                    "Windows target on Linux needs a discovered Steam app and Proton prefix");
            const std::string prefix =
                join_path(join_path(join_path(state.library_root, "steamapps"), "compatdata"),
                          join_path(state.steam_app_id, "pfx"));
            platform::proton_path_translation translated;
            platform::proton_path_error mapping_error = platform::proton_path_error::none;
            const bool translated_ok = state.install_kind == steam_install_kind::flatpak_linux ?
                platform::translate_flatpak_host_path_for_proton(
                    state.steam_root, prefix, instance->data_dir, translated, mapping_error) :
                platform::translate_host_path_for_proton(
                    prefix, instance->data_dir, translated, mapping_error);
            if (!translated_ok)
                return fail_phase("runtime_path",
                    "no Proton and runtime-namespace mapping safely round-trips to this instance");
            instance->target_data_dir = translated.windows_path;
            instance->proton_prefix = translated.prefix_path;
            instance->proton_mapping_name = translated.mapping_name;
            instance->proton_mapped_host_root = translated.mapped_host_root;
        }
#endif
        std::string random_error;
        const std::string transaction = platform::manager_random_id(random_error);
        if (transaction.empty())
            return fail_phase("runtime_path", "state transaction id unavailable: " + random_error);
        state_save_request save;
        save.path = game_json;
        save.temporary_path = game_json + ".eosr-stage-" + transaction;
        save.expected_sha256 = existing_sha;
        const state_save_result saved = save_game_state(save, state, transaction_files);
        if (saved.code != state_save_code::saved)
            return fail_phase("runtime_path", "game.json was not committed: " + saved.detail);
        existing_sha = saved.saved_sha256;

        json_value out = phase_object("runtime_path");
        out.members["ok"] = json_bool(true);
        out.members["prefix"] = json_string(instance->proton_prefix);
        out.members["mapping_name"] = json_string(instance->proton_mapping_name);
        out.members["data_dir"] = json_string(instance->data_dir);
        out.members["target_data_dir"] = json_string(instance->target_data_dir);
        emit_line(out);
    }

    // 7. Install: inspect the live target and dispatch install/update/recover.
    {
        installation_probe probe;
        probe.target_path = target->path;
        probe.record_path = join_path(join_path(game_root, "targets"), target->id + ".json");
        probe.journal_path = target->path + ".eosr-journal.json";
        probe.selected_artifact = artifact;
        probe.known_reimagined_sha256.push_back(artifact.sha256);
        probe.ambiguous = false;
        const installation_health health = inspect_installation(probe, transaction_files);

        install_result result;
        std::string action;
        if (health.state == installation_state::original) {
            action = "install";
            std::string random_error;
            install_request install;
            install.transaction_id = platform::manager_random_id(random_error);
            install.release_id = "cli-local";
            install.target_path = target->path;
            install.artifact = artifact;
            install.backup_path = target->path + ".eosr-original";
            install.journal_path = probe.journal_path;
            install.descriptor_path =
                join_path(parent_path(target->path), "eosr-bootstrap.json");
            install.record_path = probe.record_path;
            install.data_dir = instance->target_data_dir;
            if (install.transaction_id.empty())
                return fail_phase("install", "transaction id unavailable: " + random_error);
            result = install_release(install, transaction_files);
        } else if (health.state == installation_state::installed_current ||
                   health.state == installation_state::installed_other_build) {
            action = "update";
            std::string random_error;
            update_request update;
            update.transaction_id = platform::manager_random_id(random_error);
            update.release_id = "cli-local";
            update.record_path = probe.record_path;
            update.artifact = artifact;
            update.data_dir = instance->target_data_dir;
            if (update.transaction_id.empty())
                return fail_phase("install", "transaction id unavailable: " + random_error);
            result = update_installation(update, transaction_files);
        } else if (health.state == installation_state::recovery_required) {
            action = "recover";
            result = recover_installation(probe.journal_path, transaction_files);
        } else {
            return fail_phase("install", std::string("no safe transition from installation state ") +
                                             state_name(health.state));
        }
        if (result.code != install_result_code::installed)
            return fail_phase("install", std::string(action) + " failed: " +
                                             install_code(result.code) +
                                             (result.detail.empty() ? "" : " (" + result.detail + ")"));
        json_value out = phase_object("install");
        out.members["ok"] = json_bool(true);
        out.members["action"] = json_string(action);
        out.members["state"] = json_string(state_name(health.state));
        out.members["code"] = json_string(install_code(result.code));
        out.members["target_is_reimagined"] = json_bool(result.target_is_reimagined);
        emit_line(out);
    }

    if (no_launch) {
        json_value summary = phase_object("summary");
        summary.members["ok"] = json_bool(true);
        summary.members["launched"] = json_bool(false);
        summary.members["game_id"] = json_string(state.id);
        summary.members["target_data_dir"] = json_string(instance->target_data_dir);
        emit_line(summary);
        return 0;
    }

    // 8. Launch: snapshot existing runs, submit Steam, and watch for a fresh runtime.json.
    std::string trace_root = join_path(instance->data_dir, "traces");
    {
        manager_configuration configuration;
        std::string bytes;
        std::string parse_error;
        const run_io_result read =
            run_files.read_file(join_path(instance->data_dir, "eosr.json"), 1024 * 1024, bytes);
        if (read == run_io_result::ok &&
            parse_manager_configuration(bytes, configuration, parse_error) &&
            !configuration.trace_dir.empty()) {
            trace_root = manager_absolute_path(configuration.trace_dir) ?
                configuration.trace_dir : join_path(instance->data_dir, configuration.trace_dir);
        }
    }

    std::set<std::string> prelaunch;
    {
        run_summary_cache cache;
        const run_index_result indexed =
            index_diagnostic_runs(trace_root, run_files, cache);
        for (std::size_t i = 0; i < indexed.runs.size(); i++)
            prelaunch.insert(indexed.runs[i].run_id);
    }

    {
        steam_launch_request launch;
        std::string error;
        // Mirror the GUI's dispatch_steam_launch: native Windows uses steam.exe (or the registered
        // steam:// URI handler as a fallback); Linux uses steam.sh / the Flatpak adapter (with an
        // xdg-open URI fallback).
#ifdef _WIN32
        const steam_launch_adapter adapter = state.steam_root.empty() ?
            steam_launch_adapter::windows_uri : steam_launch_adapter::windows_client;
        const std::string executable = state.steam_root.empty() ? std::string() :
            join_path(state.steam_root, "steam.exe");
#else
        const steam_launch_adapter adapter =
            state.install_kind == steam_install_kind::flatpak_linux ?
                steam_launch_adapter::flatpak_linux : steam_launch_adapter::linux_client;
        const std::string executable = adapter == steam_launch_adapter::linux_client ?
            join_path(state.steam_root, "steam.sh") : std::string();
#endif
        if (!build_steam_launch_request(adapter, executable, state.steam_app_id, launch, error))
            return fail_phase("launch", "launch request could not be built: " + error);
        platform::manager_action_result launched = platform::manager_launch_steam(launch);
#ifdef _WIN32
        if (!launched.ok && adapter == steam_launch_adapter::windows_client &&
            build_steam_launch_request(steam_launch_adapter::windows_uri, std::string(),
                                       state.steam_app_id, launch, error))
            launched = platform::manager_launch_steam(launch);
#else
        if (!launched.ok && adapter == steam_launch_adapter::linux_client &&
            build_steam_launch_request(steam_launch_adapter::desktop_uri, std::string(),
                                       state.steam_app_id, launch, error))
            launched = platform::manager_launch_steam(launch);
#endif
        if (!launched.ok)
            return fail_phase("launch", "Steam launch failed: " + launched.detail);
        const char* adapter_name =
            adapter == steam_launch_adapter::flatpak_linux ? "flatpak_linux" :
            adapter == steam_launch_adapter::linux_client ? "linux_client" :
            adapter == steam_launch_adapter::windows_client ? "windows_client" :
            adapter == steam_launch_adapter::windows_uri ? "windows_uri" : "desktop_uri";
        json_value out = phase_object("launch");
        out.members["ok"] = json_bool(true);
        out.members["submitted"] = json_bool(true);
        out.members["adapter"] = json_string(adapter_name);
        out.members["trace_root"] = json_string(trace_root);
        emit_line(out);
    }

    // Poll once per second up to 45 times for a new run whose SDK initialized.
    for (int tick = 1; tick <= 45; tick++) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        run_summary_cache cache;
        const run_index_result indexed = index_diagnostic_runs(trace_root, run_files, cache);
        for (std::size_t i = 0; i < indexed.runs.size(); i++) {
            const run_summary& run = indexed.runs[i];
            if (prelaunch.count(run.run_id) != 0 || !run.sdk_initialized) continue;
            json_value out = phase_object("run_watch");
            out.members["ok"] = json_bool(true);
            out.members["ticks"] = json_int(static_cast<i64>(tick));
            emit_line(out);
            json_value summary = phase_object("summary");
            summary.members["ok"] = json_bool(true);
            summary.members["launched"] = json_bool(true);
            summary.members["game_id"] = json_string(state.id);
            summary.members["target_data_dir"] = json_string(instance->target_data_dir);
            summary.members["run_id"] = json_string(run.run_id);
            summary.members["run_directory"] = json_string(run.directory);
            summary.members["discovery_port"] = json_int(static_cast<i64>(run.discovery_port));
            summary.members["sdk_initialized"] = json_bool(run.sdk_initialized);
            emit_line(summary);
            return 0;
        }
    }
    return fail_phase("run_watch", "no new runtime.json within 45s — inspect diagnostic runs under " +
                                       trace_root);
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) return usage();
    const std::string command = argv[1];
    if (command == "version" && argc == 2) {
        json_value out = json_object();
        out.members["application"] = json_string(application_name());
        out.members["build"] = json_string(build_id());
        return emit(out);
    }
    if (command == "steam-scan" && argc == 2) return steam_scan();
    if (command == "target-scan" && argc == 3) return target_scan(argv[2]);
    if (command == "install-and-launch") return install_and_launch(argc, argv);

    platform::manager_discovery_filesystem discovery_files;
    platform::manager_transaction_filesystem transaction_files;
    if (command == "artifact-verify" && argc == 6) {
        bool valid = false;
        const release_artifact artifact = artifact_from(argv, 2, 3, 4, 5, valid);
        if (!valid) return usage("artifact kind or byte count is invalid");
        const artifact_verification verified = verify_release_artifact(artifact, discovery_files);
        json_value out = json_object();
        out.members["code"] = json_string(artifact_code(verified.code));
        out.members["actual_bytes"] = json_int(static_cast<i64>(verified.actual_bytes));
        out.members["actual_sha256"] = json_string(verified.actual_sha256);
        out.members["actual_kind"] = json_string(kind_name(verified.actual_kind));
        return emit(out, verified.code == artifact_verification_code::verified ? 0 : 2);
    }
    if (command == "status" && argc >= 9) {
        installation_probe probe;
        probe.target_path = argv[2];
        probe.record_path = argv[3];
        probe.journal_path = argv[4];
        bool valid = false;
        probe.selected_artifact = artifact_from(argv, 5, 6, 7, 8, valid);
        if (!valid) return usage("artifact kind or byte count is invalid");
        probe.known_reimagined_sha256.push_back(probe.selected_artifact.sha256);
        for (int i = 9; i < argc; i++) probe.known_reimagined_sha256.push_back(argv[i]);
        probe.ambiguous = false;
        const installation_health health = inspect_installation(probe, transaction_files);
        json_value out = json_object();
        out.members["state"] = json_string(state_name(health.state));
        out.members["live_sha256"] = json_string(health.live_sha256);
        out.members["detail"] = json_string(health.detail);
        return emit(out);
    }
    if (command == "install" && argc == 14) {
        install_request request;
        request.transaction_id = argv[2]; request.release_id = argv[3];
        request.target_path = argv[4];
        bool valid = false;
        request.artifact = artifact_from(argv, 6, 5, 7, 8, valid);
        if (!valid) return usage("artifact kind or byte count is invalid");
        request.backup_path = argv[9]; request.journal_path = argv[10];
        request.descriptor_path = argv[11]; request.record_path = argv[12];
        request.data_dir = argv[13];
        const install_result installed = install_release(request, transaction_files);
        return emit(install_json(installed), installed.code == install_result_code::installed ? 0 : 2);
    }
    if (command == "update" && argc == 10) {
        update_request request;
        request.transaction_id = argv[2]; request.release_id = argv[3];
        request.record_path = argv[4];
        bool valid = false;
        request.artifact = artifact_from(argv, 6, 5, 7, 8, valid);
        if (!valid) return usage("artifact kind or byte count is invalid");
        request.data_dir = argv[9];
        const install_result updated = update_installation(request, transaction_files);
        return emit(install_json(updated), updated.code == install_result_code::installed ? 0 : 2);
    }
    if (command == "recover" && argc == 3) {
        const install_result recovered = recover_installation(argv[2], transaction_files);
        return emit(install_json(recovered), recovered.code == install_result_code::installed ? 0 : 2);
    }
    if (command == "restore" && argc == 3) {
        const install_result restored = restore_installation(argv[2], transaction_files);
        return emit(install_json(restored), restored.code == install_result_code::restored ? 0 : 2);
    }
    if (command == "runs" && argc == 3) return runs(argv[2]);
    if (command == "bundle" && (argc == 4 || argc == 5)) {
        platform::manager_run_filesystem filesystem;
        support_bundle_request request;
        request.run_directory = argv[2]; request.bundle_directory = argv[3];
        request.generated_utc = argc == 5 ? argv[4] : platform::manager_utc_now();
        const support_bundle_result bundled = create_support_bundle(request, filesystem);
        json_value out = json_object();
        out.members["code"] = json_string(bundle_code_name(bundled.code));
        out.members["shareable"] = json_bool(bundled.shareable);
        out.members["directory"] = json_string(bundled.directory);
        out.members["detail"] = json_string(bundled.detail);
        return emit(out, bundled.code == support_bundle_code::created ? 0 : 2);
    }
    return usage("unknown command or wrong argument count");
}
