#ifndef EOSR_CORE_PLATFORM_H
#define EOSR_CORE_PLATFORM_H

#include <string>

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

// In the order EOS_Platform_Create builds them.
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

// A getter must hand out a handle that is not null, and two getters two different ones.
struct stub_interface {
    interface_id id;
};

// The part of the run configuration the peer network needs.
net_config make_net_config(const resolved_config& config);

// EOS_HPlatform is a token that the runtime resolves to one of these, never its address.
class sdk_platform {
public:
    sdk_platform();
    ~sdk_platform();

    sdk_platform(const sdk_platform&) = delete;
    sdk_platform& operator=(const sdk_platform&) = delete;

    // eosr.json and the EOSR_* variables. Set before create(); without it the defaults stay.
    void set_run_config(const resolved_config& config);

    // False only when the socket subsystem cannot be initialized.
    bool create(const EOS_Platform_Options* options);
    void release();
    bool is_created() const { return created_; }
    bool is_ticking() const { return tick_depth_ != 0; }

    // A no-op until the platform is created.
    void tick();
    // Finishes a tick that a function of the game left for good; returns the handler's name, or empty.
    std::string finish_abandoned_tick();

    // Null before creation. The game gets a token for it, not this pointer.
    void* interface_handle(interface_id id);

    // No service hears of these, but a game reads back what it set.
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
    // Lobby, Sessions, UI and the control broker hold references to it, so it is declared before them.
    ui_event_store ui_events_;
    // In this order, because each holds references to the ones before it.
    sdk_connect connect_;
    sdk_auth auth_;
    sdk_p2p p2p_;
    sdk_sessions sessions_;
    sdk_presence presence_;
    sdk_lobby lobby_;
    sdk_ui ui_;
    sdk_integrated_platform integrated_platform_;
    // After connect_ and network_, whose rosters they read.
    sdk_friends friends_;
    sdk_userinfo userinfo_;
    // Last, because it refers to the interfaces above.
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
