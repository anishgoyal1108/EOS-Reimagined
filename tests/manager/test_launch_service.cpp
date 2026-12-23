#include "doctest.h"

#include <fstream>
#include <set>
#include <string>
#include <vector>

#ifndef _WIN32
#include <unistd.h>

#include "platform/paths.h"
#include "platform/proton_paths.h"
#endif

#include "manager/launch_service.h"
#include "platform/manager_runs.h"

using namespace eosr::manager;

namespace {

run_summary run(const std::string& id, bool initialized) {
    run_summary out;
    out.run_id = id;
    out.sdk_initialized = initialized;
    return out;
}

release_artifact artifact(const std::string& digest) {
    release_artifact out;
    out.path = "/release/EOSSDK-Win64-Shipping.dll";
    out.kind = eos_binary_kind::windows_x86_64;
    out.bytes = 4096;
    out.sha256 = digest;
    return out;
}

} // namespace

TEST_CASE("only a state with a safe transition has an install action") {
    CHECK(install_action_for(installation_state::original) == install_action::install);
    CHECK(install_action_for(installation_state::installed_current) == install_action::update);
    CHECK(install_action_for(installation_state::installed_other_build) == install_action::update);
    CHECK(install_action_for(installation_state::recovery_required) == install_action::recover);
    CHECK(install_action_for(installation_state::externally_changed) == install_action::none);
    CHECK(install_action_for(installation_state::original_unknown) == install_action::none);
    CHECK(install_action_for(installation_state::missing) == install_action::none);
    CHECK(install_action_for(installation_state::ambiguous) == install_action::none);
    CHECK(install_action_for(installation_state::unwritable) == install_action::none);
    CHECK(install_action_name(install_action::install) == std::string("install"));
    CHECK(install_action_name(install_action::update) == std::string("update"));
    CHECK(install_action_name(install_action::recover) == std::string("recover"));
}

TEST_CASE("an install plan keeps every file beside the target and the record where it was given") {
    managed_target target;
    target.path = "/games/one/EOSSDK-Win64-Shipping.dll";
    managed_instance instance;
    instance.data_dir = "/manager/alice/data";
    instance.target_data_dir = "Z:\\manager\\alice\\data";
    const install_plan plan = plan_installation(target, instance, "/manager/targets/one.json",
                                                artifact("abc"), "release-one");
    CHECK(plan.probe.target_path == target.path);
    CHECK(plan.probe.record_path == "/manager/targets/one.json");
    CHECK(plan.probe.journal_path == target.path + ".eosr-journal.json");
    CHECK(plan.probe.selected_artifact.sha256 == "abc");
    CHECK(plan.probe.known_reimagined_sha256 == std::vector<std::string>(1, "abc"));
    CHECK_FALSE(plan.probe.ambiguous);
    CHECK(plan.install.target_path == target.path);
    CHECK(plan.install.release_id == "release-one");
    CHECK(plan.install.backup_path == target.path + ".eosr-original");
    CHECK(plan.install.journal_path == plan.probe.journal_path);
    CHECK(plan.install.descriptor_path == "/games/one/eosr-bootstrap.json");
    CHECK(plan.install.record_path == plan.probe.record_path);
    CHECK(plan.install.data_dir == instance.target_data_dir);
    CHECK(plan.update.release_id == "release-one");
    CHECK(plan.update.record_path == plan.probe.record_path);
    CHECK(plan.update.data_dir == instance.target_data_dir);
}

TEST_CASE("the launch watch takes the first new run whose SDK initialized") {
    std::set<std::string> known;
    known.insert("run-old");
    std::vector<run_summary> runs;
    CHECK_FALSE(first_new_run(runs, known));
    runs.push_back(run("run-old", true));
    runs.push_back(run("run-starting", false));
    CHECK_FALSE(first_new_run(runs, known));
    runs.push_back(run("run-new", true));
    runs.push_back(run("run-later", true));
    REQUIRE(first_new_run(runs, known));
    CHECK(first_new_run(runs, known)->run_id == "run-new");
}

TEST_CASE("only a Steam client that did not start falls back to the registered URI") {
    prepared_steam_launch prepared;
    prepared.app_id = "632360";
    steam_launch_request request;

    prepared.adapter = steam_launch_adapter::linux_client;
    REQUIRE(fallback_steam_launch(prepared, request));
    CHECK(request.executable == "xdg-open");
    CHECK(request.arguments == std::vector<std::string>(1, "steam://run/632360"));

    prepared.adapter = steam_launch_adapter::windows_client;
    REQUIRE(fallback_steam_launch(prepared, request));
    CHECK(request.executable.empty());
    CHECK(request.arguments == std::vector<std::string>(1, "steam://run/632360"));

    prepared.adapter = steam_launch_adapter::flatpak_linux;
    CHECK_FALSE(fallback_steam_launch(prepared, request));
    prepared.adapter = steam_launch_adapter::desktop_uri;
    CHECK_FALSE(fallback_steam_launch(prepared, request));
    prepared.adapter = steam_launch_adapter::windows_uri;
    CHECK_FALSE(fallback_steam_launch(prepared, request));
}

TEST_CASE("a launch without a valid app id is refused before anything is submitted") {
    game_state game;
    game.steam_root = "/steam";
    prepared_steam_launch prepared;
    std::string error;
    CHECK_FALSE(prepare_steam_launch(game, prepared, error));
    CHECK_FALSE(error.empty());
}

#ifdef _WIN32

TEST_CASE("a native Windows game launches through steam.exe or the registered URI") {
    game_state game;
    game.steam_app_id = "632360";
    game.steam_root = "C:\\Steam";
    prepared_steam_launch prepared;
    std::string error;
    REQUIRE(prepare_steam_launch(game, prepared, error));
    CHECK(prepared.adapter == steam_launch_adapter::windows_client);
    CHECK(prepared.request.executable == "C:\\Steam\\steam.exe");
    game.steam_root.clear();
    REQUIRE(prepare_steam_launch(game, prepared, error));
    CHECK(prepared.adapter == steam_launch_adapter::windows_uri);
    CHECK(prepared.request.executable.empty());
}

TEST_CASE("a native Windows instance is seen by the game where it is") {
    managed_instance instance;
    instance.data_dir = "C:\\manager\\alice\\data";
    instance.proton_prefix = "stale";
    CHECK(map_runtime_path(game_state(), managed_target(), stored_mapping_policy::refuse_changed,
                           instance) == runtime_path_code::mapped);
    CHECK(instance.target_data_dir == instance.data_dir);
    CHECK(instance.proton_prefix.empty());
}

#else

namespace {

struct launch_fixture {
    std::string root;
    std::string dosdevices;
    game_state game;
    managed_target target;
    managed_instance instance;

    explicit launch_fixture(const std::string& name) {
        root = std::string(EOSR_MANAGER_TEST_DIR) + "/launch-" + name + "-" +
               std::to_string(static_cast<unsigned long long>(getpid()));
        game.id = "0123456789abcdef0123456789abcdef";
        game.steam_app_id = "632360";
        game.steam_root = root + "/steam";
        game.library_root = root + "/library";
        game.install_kind = steam_install_kind::native_linux;
        target.kind = eos_binary_kind::windows_x86_64;
        instance.data_dir = root + "/mapped/alice/data";
        dosdevices = game.library_root + "/steamapps/compatdata/632360/pfx/dosdevices";
        REQUIRE(eosr::platform::make_directories(dosdevices));
        REQUIRE(eosr::platform::make_directories(instance.data_dir));
        REQUIRE(eosr::platform::make_directories(game.steam_root));
        map(root + "/mapped");
    }

    void map(const std::string& to) {
        const std::string link = dosdevices + "/z:";
        unlink(link.c_str());
        REQUIRE(symlink(to.c_str(), link.c_str()) == 0);
    }

    void write_configuration(const std::string& text) {
        std::ofstream file((instance.data_dir + "/eosr.json").c_str(), std::ios::binary);
        file << text;
    }
};

} // namespace

TEST_CASE("a stored Proton mapping is refused once it changed unless it may be translated again") {
    launch_fixture fx("stored-mapping");
    REQUIRE(map_runtime_path(fx.game, fx.target, stored_mapping_policy::refuse_changed,
                             fx.instance) == runtime_path_code::mapped);
    CHECK(fx.instance.target_data_dir == "Z:\\alice\\data");
    CHECK(fx.instance.proton_mapping_name == "z:");
    CHECK(map_runtime_path(fx.game, fx.target, stored_mapping_policy::refuse_changed,
                           fx.instance) == runtime_path_code::mapped);

    fx.map(fx.root);
    CHECK(map_runtime_path(fx.game, fx.target, stored_mapping_policy::refuse_changed,
                           fx.instance) == runtime_path_code::mapping_changed);
    CHECK(fx.instance.target_data_dir == "Z:\\alice\\data");
    CHECK(map_runtime_path(fx.game, fx.target, stored_mapping_policy::translate_again,
                           fx.instance) == runtime_path_code::mapped);
    CHECK(fx.instance.target_data_dir == "Z:\\mapped\\alice\\data");
}

TEST_CASE("a Windows target needs a Steam app and a prefix that reaches the instance") {
    launch_fixture fx("no-mapping");
    fx.map(fx.root + "/library");
    CHECK(map_runtime_path(fx.game, fx.target, stored_mapping_policy::refuse_changed,
                           fx.instance) == runtime_path_code::no_mapping);
    fx.game.steam_app_id.clear();
    CHECK(map_runtime_path(fx.game, fx.target, stored_mapping_policy::refuse_changed,
                           fx.instance) == runtime_path_code::steam_app_missing);
    CHECK(fx.instance.target_data_dir.empty());
}

TEST_CASE("a Linux target sees the host directory and Flatpak Steam only its own storage") {
    launch_fixture fx("linux-target");
    fx.target.kind = eos_binary_kind::linux_x86_64;
    fx.instance.proton_prefix = "stale";
    CHECK(map_runtime_path(fx.game, fx.target, stored_mapping_policy::refuse_changed,
                           fx.instance) == runtime_path_code::mapped);
    CHECK(fx.instance.target_data_dir == fx.instance.data_dir);
    CHECK(fx.instance.proton_prefix.empty());

    fx.game.install_kind = steam_install_kind::flatpak_linux;
    CHECK(map_runtime_path(fx.game, fx.target, stored_mapping_policy::refuse_changed,
                           fx.instance) == runtime_path_code::flatpak_unmapped);
    std::string error;
    CHECK(instances_root("/manager", fx.game, error).empty());
    CHECK_FALSE(error.empty());
}

TEST_CASE("the trace root follows eosr.json and falls back to the instance's traces") {
    launch_fixture fx("trace-root");
    eosr::platform::manager_run_filesystem files;
    CHECK(instance_trace_root(fx.instance, files) == fx.instance.data_dir + "/traces");
    fx.write_configuration("not json");
    CHECK(instance_trace_root(fx.instance, files) == fx.instance.data_dir + "/traces");
    fx.write_configuration("{\"trace_dir\":\"elsewhere\"}");
    CHECK(instance_trace_root(fx.instance, files) == fx.instance.data_dir + "/elsewhere");
    fx.write_configuration("{\"trace_dir\":\"/var/traces\"}");
    CHECK(instance_trace_root(fx.instance, files) == "/var/traces");
}

#endif
