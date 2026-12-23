#ifndef EOSR_MANAGER_LAUNCH_SERVICE_H
#define EOSR_MANAGER_LAUNCH_SERVICE_H

#include <set>
#include <string>
#include <vector>

#include "manager/install_transaction.h"
#include "manager/manager_state.h"
#include "manager/run_service.h"
#include "manager/steam_launch.h"
#include "platform/manager_application.h"

namespace eosr {
namespace manager {

// Where the instances of a game live; empty with an error when Flatpak Steam cannot see the place.
std::string instances_root(const std::string& manager_root, const game_state& game,
                           std::string& error);

// What happens to a Proton mapping that the instance already carries.
enum class stored_mapping_policy {
    refuse_changed,
    translate_again
};

enum class runtime_path_code {
    mapped,
    flatpak_unmapped,
    steam_app_missing,
    mapping_changed,
    no_mapping
};

// Fills in the data directory as the game will see it; the instance is untouched on a refusal.
runtime_path_code map_runtime_path(const game_state& game, const managed_target& target,
                                   stored_mapping_policy policy, managed_instance& instance);

// The requests carry no transaction id: run_installation takes it from the caller.
struct install_plan {
    installation_probe probe;
    install_request install;
    update_request update;
};

install_plan plan_installation(const managed_target& target, const managed_instance& instance,
                               const std::string& record_path, const release_artifact& artifact,
                               const std::string& release_id);

enum class install_action {
    none,
    install,
    update,
    recover
};

// `none` is a state with no safe automatic transition.
install_action install_action_for(installation_state state);
const char* install_action_name(install_action action);
install_result run_installation(install_action action, const install_plan& plan,
                                const std::string& transaction_id,
                                transaction_filesystem& filesystem);

std::string instance_trace_root(const managed_instance& instance, run_filesystem& filesystem);

struct prepared_steam_launch {
    prepared_steam_launch() : adapter(steam_launch_adapter::desktop_uri) {}

    steam_launch_adapter adapter;
    std::string app_id;
    steam_launch_request request;
};

bool prepare_steam_launch(const game_state& game, prepared_steam_launch& out, std::string& error);
// The URI request to try once after a Steam client could not be started.
bool fallback_steam_launch(const prepared_steam_launch& prepared, steam_launch_request& out);
platform::manager_action_result submit_steam_launch(const prepared_steam_launch& prepared);

// The first run that is not in `known` and whose SDK initialized, or null.
const run_summary* first_new_run(const std::vector<run_summary>& runs,
                                 const std::set<std::string>& known);

} // namespace manager
} // namespace eosr

#endif
