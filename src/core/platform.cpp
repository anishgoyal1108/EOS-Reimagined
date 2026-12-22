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
      // A game that never says otherwise is in the foreground with a working network, which is the
      // only state an emulator running beside it could be in.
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
    // Take the persistent profile before the options fold the title into it, so the identity we
    // advertise is the one whose key we can actually prove. Failing that, the ephemeral key the
    // settings started with stands: the mesh still works, the identity just does not outlive the run.
    const std::string profile_directory =
        have_run_config_ ? run_config_.data_dir : platform::user_data_directory();
    if (!settings_.load_identity(profile_directory)) {
        log_warn("platform: no profile directory available; this identity lasts only for this run");
    }
    settings_.apply_platform_options(options);
    cb_manager_.set_max_tick_budget(std::chrono::milliseconds(settings_.tick_budget_ms()));

    // The emulator's own configuration, applied after the game's options: the display name and the
    // language are the player's to choose, and apply_platform_options has just cleared the locale the
    // game did not set. Neither touches identity -- the profile key alone decides who we are.
    if (have_run_config_) {
        if (!run_config_.display_name.empty()) {
            settings_.set_username(run_config_.display_name);
        }
        if (!run_config_.locale.empty() && settings_.override_locale().empty()) {
            settings_.set_override_locale(run_config_.locale);
        }
    }

    // Discovery advertises who we are and which game we are running, so only peers running the
    // same product mesh with us -- and only after each has proved it holds the key its identity is
    // derived from. A platform still works with no network: peers simply never appear, and
    // everything local keeps functioning.
    network_.set_identity(settings_.profile(), settings_.product_id(), settings_.sandbox_id(),
                          settings_.deployment_id());
    if (have_run_config_) {
        network_.set_config(make_net_config(run_config_));
    }
    // enable_lan false is the one way to run with no peer network at all: everything local keeps
    // working and no peer can ever appear, which is exactly what the option promises.
    if (!have_run_config_ || run_config_.enable_lan) {
        if (!network_.start()) {
            log_warn("platform: peer discovery unavailable; running without peers");
        }
    } else {
        log_info("platform: LAN disabled by configuration; running without peers");
    }

    // The game builds an options container before the platform exists and hands it in here; we copy
    // what it registered and it releases the container afterwards, which is why copying is the point.
    //
    // The handle arrived in EOS_Platform_Options at version 12 (v11 ends at RTCOptions), so an older
    // game's struct stops before it and reading it would read the game's own memory.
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
    // Bring up the loopback control channel so a local companion can drive the join path. A failure
    // to bind (every port in the range taken, say) is not fatal: the game runs, just without the
    // companion surface, exactly as it does when the peer network is unavailable.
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
    // Unregister the interfaces before clearing the engine, then discard any queued callbacks
    // and registrations so a platform created after this one never inherits stale async state
    // or fires through a destroyed owner.
    // The control channel refers to the interfaces below, so it goes first.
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
        // Drain inbound peer traffic first so a message that arrived this frame can enqueue its
        // callback, then run housekeeping frames and deliver every matured game callback. The
        // precise frame/network interleave is revisited when the RX path lands.
        network_.cb_run_frame();
        // Poll the control channel here, between the network frame and callback delivery: a peer
        // discovered this frame is joinable, and a join accepted now mints its notification in time for
        // cb_manager_.tick() to land it on this same tick.
        broker_.poll();
        cb_manager_.tick();
        --tick_depth_;
    } catch (...) {
        // A game delegate is external code and may unwind through EOS_Platform_Tick. Keep the
        // recursion guard usable so the next real Tick can deliver work queued by that delegate.
        --tick_depth_;
        throw;
    }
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
