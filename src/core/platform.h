#ifndef EOSR_CORE_PLATFORM_H
#define EOSR_CORE_PLATFORM_H

#include "eos_types.h"

#include "control/control_broker.h"
#include "core/callback_manager.h"
#include "core/config.h"
#include "core/settings.h"
#include "core/ui_event_store.h"
#include "interfaces/auth.h"
#include "interfaces/connect.h"
#include "interfaces/friends.h"
#include "interfaces/lobby.h"
#include "interfaces/integratedplatform.h"
#include "interfaces/ui.h"
#include "interfaces/p2p.h"
#include "interfaces/presence.h"
#include "interfaces/sessions.h"
#include "interfaces/userinfo.h"
#include "net/message_router.h"

namespace eosr {

// The interfaces the platform exposes, in the order EOS_Platform_Create instantiates them.
// Each EOS_Platform_Get<X>Interface maps to one of these.
enum interface_id {
    if_metrics = 0,
    if_auth,
    if_connect,
    if_ecom,
    if_ui,
    if_friends,
    if_presence,
    if_sessions,
    if_lobby,
    if_userinfo,
    if_p2p,
    if_rtc,
    if_rtc_admin,
    if_playerdatastorage,
    if_titlestorage,
    if_achievements,
    if_stats,
    if_leaderboards,
    if_mods,
    if_anticheatclient,
    if_anticheatserver,
    if_progressionsnapshot,
    if_reports,
    if_sanctions,
    if_kws,
    if_custominvites,
    if_integratedplatform,
    if_count
};

// A placeholder interface object. Every getter must hand the game a non-null handle, so until
// an interface is implemented for real its slot holds one of these. Distinct array elements
// give distinct handle addresses, which is what a game expects from two different getters.
struct stub_interface {
    interface_id id;
};

// One SDK platform implementation. EOS_HPlatform is a monotonic opaque generation token that
// runtime leases resolve to this object; it is never this object's address. It owns the async
// engine, peer network, resolved settings, and every interface implementation. Kept a plain
// class — the flat layer holds the single process instance — so tests can create it in isolation.
// Spec: EOSSDK_Platform (wiki/developers/internals/client.qmd), EOS_Platform_Create/Tick/Release (wiki/developers/internals/architecture.qmd)
// The part of the run configuration the peer network needs.
net_config make_net_config(const resolved_config& config);

class sdk_platform {
public:
    sdk_platform();
    ~sdk_platform();

    sdk_platform(const sdk_platform&) = delete;
    sdk_platform& operator=(const sdk_platform&) = delete;

    // The resolved emulator configuration (eosr.json / EOSR_*), which the game knows nothing about:
    // the display name, language, discovery ports/seeds, and whether to run a peer network at all.
    // The flat layer supplies it before create(); a platform built without one (a unit test) keeps its
    // built-in defaults, so this is additive.
    void set_run_config(const resolved_config& config);

    // Bring the platform up from EOS_Platform_Options. Returns false only if the socket
    // subsystem cannot be initialized; a null options pointer is rejected by the caller.
    bool create(const EOS_Platform_Options* options);
    void release();
    bool is_created() const { return created_; }
    bool is_ticking() const { return tick_depth_ != 0; }

    // Run one frame: drain the network, run per-interface housekeeping, deliver matured
    // game callbacks. A no-op until the platform is created.
    void tick();

    // The stored implementation object for `id`, or null before creation. Runtime uses this to
    // confirm availability while the public ABI receives a distinct generation token.
    void* interface_handle(interface_id id);

    // The application and network state a game tells us it is in. Nothing here reaches a service --
    // there is none -- but a game sets these and reads them back, and one that suspends itself and
    // sees no change has reason to think the SDK is broken. So we remember what it told us.
    EOS_EApplicationStatus application_status() const { return application_status_; }
    EOS_EResult set_application_status(EOS_EApplicationStatus status);
    EOS_ENetworkStatus network_status() const { return network_status_; }
    EOS_EResult set_network_status(EOS_ENetworkStatus status);

    sdk_settings& settings() { return settings_; }
    callback_manager& callbacks() { return cb_manager_; }
    message_router& network() { return network_; }
    sdk_connect& connect() { return connect_; }
    sdk_auth& auth() { return auth_; }
    sdk_p2p& p2p() { return p2p_; }
    sdk_sessions& sessions() { return sessions_; }
    sdk_presence& presence() { return presence_; }
    sdk_lobby& lobby() { return lobby_; }
    sdk_ui& ui() { return ui_; }
    sdk_integrated_platform& integrated_platform() { return integrated_platform_; }
    sdk_friends& friends() { return friends_; }
    sdk_userinfo& userinfo() { return userinfo_; }

private:
    sdk_settings settings_;
    callback_manager cb_manager_;
    message_router network_;
    // The process-unique store of accepted UI join events, shared with Lobby (mints/reads snapshots),
    // UI (consumes on acknowledge), and the control broker. Declared before those so they bind to it.
    ui_event_store ui_events_;
    // Implemented interfaces are real objects; the rest are placeholders until promoted. These
    // are declared after their dependencies so they construct with valid references to them.
    sdk_connect connect_;
    sdk_auth auth_;
    sdk_p2p p2p_;
    sdk_sessions sessions_;
    sdk_presence presence_;
    sdk_lobby lobby_;
    sdk_ui ui_;
    sdk_integrated_platform integrated_platform_;
    // Declared after connect_ and network_: Friends reads the peer roster, and UserInfo resolves a
    // peer's name through Connect's roster.
    sdk_friends friends_;
    sdk_userinfo userinfo_;
    // The SDK side of the local control channel. Declared after every object it references so it
    // constructs with valid references; polled from tick(), started in create(), stopped in release().
    control_broker broker_;
    stub_interface interfaces_[if_count];
    resolved_config run_config_;
    bool have_run_config_;
    EOS_EApplicationStatus application_status_;
    EOS_ENetworkStatus network_status_;
    bool created_;
    unsigned int tick_depth_;
};

} // namespace eosr

#endif
