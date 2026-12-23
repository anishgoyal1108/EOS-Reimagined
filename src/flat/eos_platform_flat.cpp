#include <cstring>
#include <string>

#include "eos_sdk.h"

#include "common/eos_names.h"
#include "core/platform.h"
#include "core/client.h"
#include "core/runtime.h"
#include "core/tracer.h"
#include "flat/shared.h"

namespace {

class locked_platform {
public:
    explicit locked_platform(EOS_HPlatform handle)
        : lease_(eosr::platform_acquire_handle(handle)), value_(0) {
        if (lease_ && lease_.get()->is_created()) {
            value_ = lease_.get();
        }
    }

    eosr::sdk_platform* operator->() const { return value_; }
    operator eosr::sdk_platform*() const { return value_; }
    eosr::platform_lease& lease() { return lease_; }
    const void* interface_handle(eosr::interface_id id) const {
        return value_ != 0 ? lease_.interface_handle(static_cast<int>(id)) : 0;
    }

private:
    eosr::platform_lease lease_;
    eosr::sdk_platform* value_;
};

locked_platform checked_platform(EOS_HPlatform handle) {
    return locked_platform(handle);
}

// A small buffer is LimitExceeded with the length needed.
EOS_EResult copy_out(const std::string& text, char* out_buffer, int32_t* in_out_length) {
    if (out_buffer == 0 || in_out_length == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    const int32_t needed = static_cast<int32_t>(text.size()) + 1; // room for the null
    if (*in_out_length < needed) {
        *in_out_length = needed;
        return EOS_EResult::EOS_LimitExceeded;
    }
    std::memcpy(out_buffer, text.c_str(), static_cast<std::size_t>(needed));
    *in_out_length = needed;
    return EOS_EResult::EOS_Success;
}

} // namespace

EOS_DECLARE_FUNC(EOS_HPlatform) EOS_Platform_Create(const EOS_Platform_Options* Options) {
    eosr::sync_call eosr_trace("EOS_Platform_Create", Options);
    if (Options == 0 || !eosr::global_client().is_initialized()) {
        return eosr::traced_handle(eosr_trace, static_cast<EOS_HPlatform>(0),
                                   eosr::label_kind::handle);
    }
    eosr::platform_create();
    eosr::platform_lease lease = eosr::platform_acquire_current();
    eosr::sdk_platform* platform = lease.get();
    if (platform == 0) {
        return eosr::traced_handle(eosr_trace, static_cast<EOS_HPlatform>(0),
                                   eosr::label_kind::handle);
    }
    // What EOS_Initialize resolved: name, language, ports, and whether to run a peer network.
    platform->set_run_config(eosr::global_run_config());
    if (!platform->create(Options)) {
        eosr::platform_destroy_handle(lease.handle());
        return eosr::traced_handle(eosr_trace, static_cast<EOS_HPlatform>(0),
                                   eosr::label_kind::handle);
    }
    // Now that the identity is loaded, the trace can carry its fingerprint.
    eosr::global_tracer().on_profile(platform->settings().product_user_id());
    return eosr::traced_handle(
        eosr_trace, reinterpret_cast<EOS_HPlatform>(const_cast<void*>(lease.handle())),
                               eosr::label_kind::handle);
}

EOS_DECLARE_FUNC(void) EOS_Platform_Release(EOS_HPlatform Handle) {
    eosr::sync_call eosr_trace("EOS_Platform_Release");
    if (Handle != 0) {
        // Retired before the wait, so no new call can hold up the release.
        eosr::platform_destroy_handle(Handle);
    }
}

EOS_DECLARE_FUNC(void) EOS_Platform_Tick(EOS_HPlatform Handle) {
    eosr::sync_call eosr_trace("EOS_Platform_Tick");
    locked_platform platform = checked_platform(Handle);
    if (platform != 0) {
        eosr::platform_tick_scope tick_scope(platform.lease());
        platform->tick();
        // Persist whatever the tick's callbacks recorded; the sink buffers between these boundaries.
        eosr::global_tracer().flush();
        eosr::platform_finish_deferred_destroy(platform.lease());
    }
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_Platform_CheckForLauncherAndRestart(EOS_HPlatform Handle) {
    eosr::sync_call eosr_trace("EOS_Platform_CheckForLauncherAndRestart");
    // The Epic launcher never starts us; EOS_Success would tell the game to quit and start again.
    locked_platform platform = checked_platform(Handle);
    if (platform == 0) {
        return eosr::traced_result(eosr_trace, EOS_EResult::EOS_InvalidParameters);
    }
    return eosr::traced_result(eosr_trace, EOS_EResult::EOS_NoChange);
}

// Null for an invalid platform.
#define EOSR_INTERFACE_GETTER(fn_name, handle_type, iface_id)                         \
    EOS_DECLARE_FUNC(handle_type) fn_name(EOS_HPlatform Handle) {                      \
        eosr::sync_call eosr_trace(#fn_name);                                          \
        locked_platform platform = checked_platform(Handle);                           \
        const void* iface = (platform != 0) ? platform.interface_handle(iface_id) : 0; \
        return eosr::traced_handle(                                                     \
            eosr_trace, reinterpret_cast<handle_type>(const_cast<void*>(iface)),       \
                                   eosr::label_kind::handle);                          \
    }

EOSR_INTERFACE_GETTER(EOS_Platform_GetMetricsInterface, EOS_HMetrics, eosr::if_metrics)
EOSR_INTERFACE_GETTER(EOS_Platform_GetAuthInterface, EOS_HAuth, eosr::if_auth)
EOSR_INTERFACE_GETTER(EOS_Platform_GetConnectInterface, EOS_HConnect, eosr::if_connect)
EOSR_INTERFACE_GETTER(EOS_Platform_GetEcomInterface, EOS_HEcom, eosr::if_ecom)
EOSR_INTERFACE_GETTER(EOS_Platform_GetUIInterface, EOS_HUI, eosr::if_ui)
EOSR_INTERFACE_GETTER(EOS_Platform_GetFriendsInterface, EOS_HFriends, eosr::if_friends)
EOSR_INTERFACE_GETTER(EOS_Platform_GetPresenceInterface, EOS_HPresence, eosr::if_presence)
EOSR_INTERFACE_GETTER(EOS_Platform_GetSessionsInterface, EOS_HSessions, eosr::if_sessions)
EOSR_INTERFACE_GETTER(EOS_Platform_GetLobbyInterface, EOS_HLobby, eosr::if_lobby)
EOSR_INTERFACE_GETTER(EOS_Platform_GetUserInfoInterface, EOS_HUserInfo, eosr::if_userinfo)
EOSR_INTERFACE_GETTER(EOS_Platform_GetP2PInterface, EOS_HP2P, eosr::if_p2p)
EOSR_INTERFACE_GETTER(EOS_Platform_GetRTCInterface, EOS_HRTC, eosr::if_rtc)
EOSR_INTERFACE_GETTER(EOS_Platform_GetRTCAdminInterface, EOS_HRTCAdmin, eosr::if_rtc_admin)
EOSR_INTERFACE_GETTER(EOS_Platform_GetPlayerDataStorageInterface, EOS_HPlayerDataStorage, eosr::if_playerdatastorage)
EOSR_INTERFACE_GETTER(EOS_Platform_GetTitleStorageInterface, EOS_HTitleStorage, eosr::if_titlestorage)
EOSR_INTERFACE_GETTER(EOS_Platform_GetAchievementsInterface, EOS_HAchievements, eosr::if_achievements)
EOSR_INTERFACE_GETTER(EOS_Platform_GetStatsInterface, EOS_HStats, eosr::if_stats)
EOSR_INTERFACE_GETTER(EOS_Platform_GetLeaderboardsInterface, EOS_HLeaderboards, eosr::if_leaderboards)
EOSR_INTERFACE_GETTER(EOS_Platform_GetModsInterface, EOS_HMods, eosr::if_mods)
EOSR_INTERFACE_GETTER(EOS_Platform_GetAntiCheatClientInterface, EOS_HAntiCheatClient, eosr::if_anticheatclient)
EOSR_INTERFACE_GETTER(EOS_Platform_GetAntiCheatServerInterface, EOS_HAntiCheatServer, eosr::if_anticheatserver)
EOSR_INTERFACE_GETTER(EOS_Platform_GetProgressionSnapshotInterface, EOS_HProgressionSnapshot, eosr::if_progressionsnapshot)
EOSR_INTERFACE_GETTER(EOS_Platform_GetReportsInterface, EOS_HReports, eosr::if_reports)
EOSR_INTERFACE_GETTER(EOS_Platform_GetSanctionsInterface, EOS_HSanctions, eosr::if_sanctions)
EOSR_INTERFACE_GETTER(EOS_Platform_GetKWSInterface, EOS_HKWS, eosr::if_kws)
EOSR_INTERFACE_GETTER(EOS_Platform_GetCustomInvitesInterface, EOS_HCustomInvites, eosr::if_custominvites)
EOSR_INTERFACE_GETTER(EOS_Platform_GetIntegratedPlatformInterface, EOS_HIntegratedPlatform, eosr::if_integratedplatform)

#undef EOSR_INTERFACE_GETTER

// There is nothing to throttle, so these are kept only for the game to read back.

EOS_DECLARE_FUNC(EOS_EResult) EOS_Platform_SetApplicationStatus(EOS_HPlatform Handle,
                                                                const EOS_EApplicationStatus NewStatus) {
    eosr::sync_call eosr_trace("EOS_Platform_SetApplicationStatus");
    locked_platform platform = checked_platform(Handle);
    const EOS_EResult result = (platform != 0) ? platform->set_application_status(NewStatus)
                                               : EOS_EResult::EOS_InvalidParameters;
    return eosr::traced_result(eosr_trace, result);
}

EOS_DECLARE_FUNC(EOS_EApplicationStatus) EOS_Platform_GetApplicationStatus(EOS_HPlatform Handle) {
    eosr::sync_call eosr_trace("EOS_Platform_GetApplicationStatus");
    locked_platform platform = checked_platform(Handle);
    const EOS_EApplicationStatus result = (platform != 0)
                                              ? platform->application_status()
                                              : EOS_EApplicationStatus::EOS_AS_Foreground;
    return eosr::traced_enum(eosr_trace, result, eosr::application_status_name(result));
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_Platform_SetNetworkStatus(EOS_HPlatform Handle,
                                                            const EOS_ENetworkStatus NewStatus) {
    eosr::sync_call eosr_trace("EOS_Platform_SetNetworkStatus");
    locked_platform platform = checked_platform(Handle);
    const EOS_EResult result = (platform != 0) ? platform->set_network_status(NewStatus)
                                               : EOS_EResult::EOS_InvalidParameters;
    return eosr::traced_result(eosr_trace, result);
}

EOS_DECLARE_FUNC(EOS_ENetworkStatus) EOS_Platform_GetNetworkStatus(EOS_HPlatform Handle) {
    eosr::sync_call eosr_trace("EOS_Platform_GetNetworkStatus");
    locked_platform platform = checked_platform(Handle);
    const EOS_ENetworkStatus result =
        (platform != 0) ? platform->network_status() : EOS_ENetworkStatus::EOS_NS_Online;
    return eosr::traced_enum(eosr_trace, result, eosr::network_status_name(result));
}

// Kept only for the game to read back.

EOS_DECLARE_FUNC(EOS_EResult) EOS_Platform_SetOverrideCountryCode(EOS_HPlatform Handle,
                                                                  const char* NewCountryCode) {
    eosr::sync_call eosr_trace("EOS_Platform_SetOverrideCountryCode");
    locked_platform platform = checked_platform(Handle);
    if (platform == 0 || NewCountryCode == 0) {
        return eosr::traced_result(eosr_trace, EOS_EResult::EOS_InvalidParameters);
    }
    // The setter calls it an invalid code; LimitExceeded belongs to the getters' buffers.
    if (std::strlen(NewCountryCode) >= EOS_COUNTRYCODE_MAX_LENGTH) {
        return eosr::traced_result(eosr_trace, EOS_EResult::EOS_InvalidParameters);
    }
    platform->settings().set_override_country(NewCountryCode);
    return eosr::traced_result(eosr_trace, EOS_EResult::EOS_Success);
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_Platform_GetOverrideCountryCode(EOS_HPlatform Handle,
                                                                  char* OutBuffer,
                                                                  int32_t* InOutBufferLength) {
    eosr::sync_call eosr_trace("EOS_Platform_GetOverrideCountryCode");
    locked_platform platform = checked_platform(Handle);
    if (platform == 0) {
        return eosr::traced_result(eosr_trace, EOS_EResult::EOS_InvalidParameters);
    }
    return eosr::traced_result(
        eosr_trace, copy_out(platform->settings().override_country(), OutBuffer, InOutBufferLength));
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_Platform_SetOverrideLocaleCode(EOS_HPlatform Handle,
                                                                 const char* NewLocaleCode) {
    eosr::sync_call eosr_trace("EOS_Platform_SetOverrideLocaleCode");
    locked_platform platform = checked_platform(Handle);
    if (platform == 0 || NewLocaleCode == 0) {
        return eosr::traced_result(eosr_trace, EOS_EResult::EOS_InvalidParameters);
    }
    if (std::strlen(NewLocaleCode) >= EOS_LOCALECODE_MAX_LENGTH) {
        return eosr::traced_result(eosr_trace, EOS_EResult::EOS_InvalidParameters);
    }
    platform->settings().set_override_locale(NewLocaleCode);
    return eosr::traced_result(eosr_trace, EOS_EResult::EOS_Success);
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_Platform_GetOverrideLocaleCode(EOS_HPlatform Handle,
                                                                 char* OutBuffer,
                                                                 int32_t* InOutBufferLength) {
    eosr::sync_call eosr_trace("EOS_Platform_GetOverrideLocaleCode");
    locked_platform platform = checked_platform(Handle);
    if (platform == 0) {
        return eosr::traced_result(eosr_trace, EOS_EResult::EOS_InvalidParameters);
    }
    return eosr::traced_result(
        eosr_trace, copy_out(platform->settings().override_locale(), OutBuffer, InOutBufferLength));
}

// No account could tell another code, and the header answers NotFound without an override.
EOS_DECLARE_FUNC(EOS_EResult) EOS_Platform_GetActiveCountryCode(EOS_HPlatform Handle,
                                                                EOS_EpicAccountId /*LocalUserId*/,
                                                                char* OutBuffer,
                                                                int32_t* InOutBufferLength) {
    eosr::sync_call eosr_trace("EOS_Platform_GetActiveCountryCode");
    locked_platform platform = checked_platform(Handle);
    if (platform == 0 || OutBuffer == 0 || InOutBufferLength == 0) {
        return eosr::traced_result(eosr_trace, EOS_EResult::EOS_InvalidParameters);
    }
    const std::string& country = platform->settings().override_country();
    if (country.empty()) {
        return eosr::traced_result(eosr_trace, EOS_EResult::EOS_NotFound);
    }
    return eosr::traced_result(eosr_trace, copy_out(country, OutBuffer, InOutBufferLength));
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_Platform_GetActiveLocaleCode(EOS_HPlatform Handle,
                                                               EOS_EpicAccountId /*LocalUserId*/,
                                                               char* OutBuffer,
                                                               int32_t* InOutBufferLength) {
    eosr::sync_call eosr_trace("EOS_Platform_GetActiveLocaleCode");
    locked_platform platform = checked_platform(Handle);
    if (platform == 0 || OutBuffer == 0 || InOutBufferLength == 0) {
        return eosr::traced_result(eosr_trace, EOS_EResult::EOS_InvalidParameters);
    }
    const std::string& locale = platform->settings().override_locale();
    if (locale.empty()) {
        return eosr::traced_result(eosr_trace, EOS_EResult::EOS_NotFound);
    }
    return eosr::traced_result(eosr_trace, copy_out(locale, OutBuffer, InOutBufferLength));
}

// Met on Windows, or a game may refuse the Epic login; elsewhere the header asks for NotImplemented.
EOS_DECLARE_FUNC(EOS_EResult) EOS_Platform_GetDesktopCrossplayStatus(
    EOS_HPlatform Handle, const EOS_Platform_GetDesktopCrossplayStatusOptions* Options,
    EOS_Platform_DesktopCrossplayStatusInfo* OutDesktopCrossplayStatusInfo) {
    eosr::sync_call eosr_trace("EOS_Platform_GetDesktopCrossplayStatus", Options);
    locked_platform platform = checked_platform(Handle);
    if (platform == 0 || Options == 0 || OutDesktopCrossplayStatusInfo == 0) {
        return eosr::traced_result(eosr_trace, EOS_EResult::EOS_InvalidParameters);
    }
    if (!eosr::supported_options(Options, EOS_PLATFORM_GETDESKTOPCROSSPLAYSTATUS_API_LATEST)) {
        return eosr::traced_result(eosr_trace, EOS_EResult::EOS_IncompatibleVersion);
    }
#if defined(_WIN32)
    OutDesktopCrossplayStatusInfo->Status = EOS_EDesktopCrossplayStatus::EOS_DCS_OK;
    // Means nothing here, but a game may log it, so it must not stay unset.
    OutDesktopCrossplayStatusInfo->ServiceInitResult = -1;
    return eosr::traced_result(eosr_trace, EOS_EResult::EOS_Success);
#else
    return eosr::traced_result(eosr_trace, EOS_EResult::EOS_NotImplemented);
#endif
}
