#include "core/platform.h"

#include <chrono>

#include "common/log.h"
#include "platform/paths.h"
#include "platform/socket.h"

namespace eosr {

namespace {

#if defined(EOSR_BUILD_ID)
const char* const emulator_build = EOSR_BUILD_ID;
#else
const char* const emulator_build = "eosr (unknown build)";
#endif

#if defined(EOSR_BUILD_CONFIG)
const char* const build_configuration = EOSR_BUILD_CONFIG;
#else
const char* const build_configuration = "unknown";
#endif

#if defined(EOSR_BUILD_COMPILER)
const char* const build_compiler = EOSR_BUILD_COMPILER;
#else
const char* const build_compiler = "unknown";
#endif

} // namespace

net_config make_net_config(const resolved_config& config) {
    net_config net;
    net.discovery_port_first = config.discovery_ports.first;
    net.discovery_port_last = config.discovery_ports.last;
    for (std::size_t i = 0; i < config.peer_seeds.size(); i++) {
        if (config.peer_seeds[i].port == 0) {
            net.peer_seed_addresses.push_back(config.peer_seeds[i].ip);
        } else {
            net.direct_peers.push_back(config.peer_seeds[i]);
        }
    }
    net.mesh_port = config.mesh_port;
    net.peer_timeout = std::chrono::seconds(config.peer_timeout_seconds);
    net.dial_timeout = std::chrono::seconds(config.dial_timeout_seconds);
    net.handshake_timeout = std::chrono::seconds(config.handshake_timeout_seconds);
    return net;
}

sdk_platform::sdk_platform()
    : connect_(settings_, cb_manager_, network_),
      auth_(settings_, cb_manager_),
      p2p_(settings_, cb_manager_, network_),
      sessions_(settings_, cb_manager_, network_, connect_, ui_events_),
      presence_(settings_, cb_manager_, network_, ui_events_),
      lobby_(settings_, cb_manager_, network_, connect_, ui_events_),
      ui_(settings_, cb_manager_, ui_events_),
      integrated_platform_(cb_manager_),
      friends_(settings_, cb_manager_, network_),
      userinfo_(settings_, cb_manager_, network_, connect_),
      broker_(settings_, network_, connect_, lobby_, sessions_, presence_),
      have_run_config_(false),
      // A game that never says otherwise is in the foreground with a working network.
      application_status_(EOS_EApplicationStatus::EOS_AS_Foreground),
      network_status_(EOS_ENetworkStatus::EOS_NS_Online),
      created_(false),
      tick_depth_(0) {
    for (int i = 0; i < if_count; i++) {
        interfaces_[i].id = static_cast<interface_id>(i);
    }
}

void sdk_platform::set_run_config(const resolved_config& config) {
    run_config_ = config;
    have_run_config_ = true;
}

sdk_platform::~sdk_platform() {
    release();
}

bool sdk_platform::create(const EOS_Platform_Options* options) {
    if (created_) {
        return true;
    }
    if (!platform::net_init()) {
        log_error("platform: socket subsystem failed to initialize");
        return false;
    }
    // Before the options, which fold the title into the profile's id; without one the ephemeral key stands.
    const std::string profile_directory =
        have_run_config_ ? run_config_.data_dir : platform::user_data_directory();
    if (!settings_.load_identity(profile_directory)) {
        log_warn("platform: no profile directory available; this identity lasts only for this run");
    }
    settings_.apply_platform_options(options);
    cb_manager_.set_max_tick_budget(std::chrono::milliseconds(settings_.tick_budget_ms()));

    // After the options, which clear a locale the game did not set; the language is the player's choice.
    if (have_run_config_) {
        if (!run_config_.display_name.empty()) {
            settings_.set_username(run_config_.display_name);
        }
        if (!run_config_.locale.empty() && settings_.override_locale().empty()) {
            settings_.set_override_locale(run_config_.locale);
        }
    }

    // A platform works without a network: no peer appears, and everything local goes on.
    network_.set_identity(settings_.profile(), settings_.product_id(), settings_.sandbox_id(),
                          settings_.deployment_id());
    if (have_run_config_) {
        network_.set_config(make_net_config(run_config_));
    }
    // With enable_lan false there is no peer network at all.
    if (!have_run_config_ || run_config_.enable_lan) {
        if (!network_.start()) {
            log_warn("platform: peer discovery unavailable; running without peers");
        }
    } else {
        log_info("platform: LAN disabled by configuration; running without peers");
    }

    // The handle came with version 12 of the options; an older game's struct ends before it.
    const i32 options_with_integrated_platform = 12;
    if (
        options != 0 &&
        options->ApiVersion >= options_with_integrated_platform &&
        options->IntegratedPlatformOptionsContainerHandle != 0
    ) {
        std::vector<integrated_platform_entry> entries;
        if (copy_container_entries(options->IntegratedPlatformOptionsContainerHandle, entries)) {
            integrated_platform_.configure(entries);
        }
    }

    connect_.emu_init();
    auth_.emu_init();
    p2p_.emu_init();
    sessions_.emu_init();
    presence_.emu_init();
    lobby_.emu_init();
    ui_.emu_init();
    integrated_platform_.emu_init();
    friends_.emu_init();
    userinfo_.emu_init();
    // Not fatal, for instance when every port in the range is taken: the game runs without the companion.
    if (!broker_.start()) {
        log_warn("platform: control channel unavailable; running without the companion surface");
    }
    created_ = true;
    log_info(std::string("EOS-Reimagined startup: build=") + emulator_build +
             " configuration=" + build_configuration + " compiler=" + build_compiler +
             " pid=" + std::to_string(platform::process_id()) +
             " product_id=" + settings_.product_id() +
             " product_user_id=" + settings_.product_user_id() +
             " discovery_port=" + std::to_string(network_.discovery_port()) +
             " tcp_mesh_port=" + std::to_string(network_.mesh_port()));
    return true;
}

void sdk_platform::release() {
    if (!created_) {
        return;
    }
    // The control channel refers to the interfaces, so it goes first; the callback engine is cleared last.
    broker_.stop();
    userinfo_.emu_deinit();
    friends_.emu_deinit();
    integrated_platform_.emu_deinit();
    ui_.emu_deinit();
    lobby_.emu_deinit();
    presence_.emu_deinit();
    sessions_.emu_deinit();
    p2p_.emu_deinit();
    auth_.emu_deinit();
    connect_.emu_deinit();
    // A platform created after this one must not inherit a stale event snapshot.
    ui_events_.clear();
    network_.stop();
    cb_manager_.clear();
    platform::net_shutdown();
    created_ = false;
    log_info("platform released");
}

void sdk_platform::tick() {
    if (!created_ || tick_depth_ != 0) {
        return;
    }
    ++tick_depth_;
    try {
        // Peer traffic first, so a message of this frame can still queue its callback for this tick.
        network_.cb_run_frame();
        // After the network and before the callbacks, so a join accepted now is delivered in this same tick.
        broker_.poll();
        cb_manager_.tick();
        --tick_depth_;
    } catch (...) {
        // A game's delegate may throw through Tick; the next Tick must still run.
        --tick_depth_;
        throw;
    }
}

std::string sdk_platform::finish_abandoned_tick() {
    if (tick_depth_ == 0) {
        return std::string();
    }
    network_.finish_abandoned_frame();
    const std::string handler = cb_manager_.finish_abandoned_tick();
    tick_depth_ = 0;
    return handler;
}

EOS_EResult sdk_platform::set_application_status(EOS_EApplicationStatus status) {
    if (
        status != EOS_EApplicationStatus::EOS_AS_BackgroundConstrained &&
        status != EOS_EApplicationStatus::EOS_AS_BackgroundUnconstrained &&
        status != EOS_EApplicationStatus::EOS_AS_BackgroundSuspended &&
        status != EOS_EApplicationStatus::EOS_AS_Foreground
    ) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    application_status_ = status;
    return EOS_EResult::EOS_Success;
}

EOS_EResult sdk_platform::set_network_status(EOS_ENetworkStatus status) {
    if (
        status != EOS_ENetworkStatus::EOS_NS_Disabled &&
        status != EOS_ENetworkStatus::EOS_NS_Offline &&
        status != EOS_ENetworkStatus::EOS_NS_Online
    ) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    network_status_ = status;
    return EOS_EResult::EOS_Success;
}

void* sdk_platform::interface_handle(interface_id id) {
    if (!created_ || id < 0 || id >= if_count) {
        return 0;
    }
    // Implemented interfaces hand back their real object; the rest return their placeholder.
    if (id == if_connect) {
        return &connect_;
    }
    if (id == if_auth) {
        return &auth_;
    }
    if (id == if_p2p) {
        return &p2p_;
    }
    if (id == if_sessions) {
        return &sessions_;
    }
    if (id == if_presence) {
        return &presence_;
    }
    if (id == if_lobby) {
        return &lobby_;
    }
    if (id == if_ui) {
        return &ui_;
    }
    if (id == if_integratedplatform) {
        return &integrated_platform_;
    }
    if (id == if_friends) {
        return &friends_;
    }
    if (id == if_userinfo) {
        return &userinfo_;
    }
    return &interfaces_[id];
}

} // namespace eosr
