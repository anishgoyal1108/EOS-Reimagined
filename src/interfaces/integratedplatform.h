#ifndef EOSR_INTERFACES_INTEGRATEDPLATFORM_H
#define EOSR_INTERFACES_INTEGRATEDPLATFORM_H

#include <string>
#include <vector>

#include "eos_common.h"
#include "eos_integratedplatform_types.h"

#include "common/types.h"
#include "core/frame_result.h"
#include "core/i_run_callback.h"

namespace eosr {

class callback_manager;

// `type` is the SDK's own string; EOS_IPT_Steam is "STEAM".
struct integrated_platform_entry {
    std::string type;
    EOS_EIntegratedPlatformManagementFlags flags;
};

// Made before the platform exists; platform creation copies the entries, so it can be released after.
class integrated_platform_container {
public:
    EOS_EResult add(const EOS_IntegratedPlatformOptionsContainer_AddOptions* options);
    const std::vector<integrated_platform_entry>& entries() const { return entries_; }

private:
    std::vector<integrated_platform_entry> entries_;
};

// A handle is a token and never a pointer, so a stale or foreign one finds nothing. Any thread may call.
EOS_EResult create_integrated_platform_container(
    const EOS_IntegratedPlatform_CreateIntegratedPlatformOptionsContainerOptions* options,
    EOS_HIntegratedPlatformOptionsContainer* out_handle);
// An unknown or released handle is InvalidParameters.
EOS_EResult add_container_entry(
    EOS_HIntegratedPlatformOptionsContainer handle,
    const EOS_IntegratedPlatformOptionsContainer_AddOptions* options);
// Copies under the lock, because another thread may release. True if the handle is live.
bool copy_container_entries(EOS_HIntegratedPlatformOptionsContainer handle,
                            std::vector<integrated_platform_entry>& out);
// Whether a live container exists for `handle`. An existence probe only: no pointer escapes the lock.
bool find_integrated_platform_container(EOS_HIntegratedPlatformOptionsContainer handle);
void release_integrated_platform_container(EOS_HIntegratedPlatformOptionsContainer handle);

// Steam is not loaded, so what would come from it never happens; what the game sets itself works.
class sdk_integrated_platform : public i_run_callback {
public:
    explicit sdk_integrated_platform(callback_manager& callbacks);
    ~sdk_integrated_platform() override;

    sdk_integrated_platform(const sdk_integrated_platform&) = delete;
    sdk_integrated_platform& operator=(const sdk_integrated_platform&) = delete;

    void emu_init();
    void emu_deinit();

    // Tells a game that never asked for a platform (NotConfigured) from one that did.
    void configure(const std::vector<integrated_platform_entry>& entries);

    // Flat API surface

    EOS_EResult set_user_login_status(const EOS_IntegratedPlatform_SetUserLoginStatusOptions* options);
    EOS_EResult finalize_deferred_user_logout(
        const EOS_IntegratedPlatform_FinalizeDeferredUserLogoutOptions* options);

    EOS_NotificationId add_notify_user_login_status_changed(
        const EOS_IntegratedPlatform_AddNotifyUserLoginStatusChangedOptions* options,
        void* client_data, EOS_IntegratedPlatform_OnUserLoginStatusChangedCallback delegate);
    void remove_notify_user_login_status_changed(EOS_NotificationId id);

    EOS_EResult set_user_pre_logout_callback(
        const EOS_IntegratedPlatform_SetUserPreLogoutCallbackOptions* options, void* client_data,
        EOS_IntegratedPlatform_OnUserPreLogoutCallback delegate);
    void clear_user_pre_logout_callback(
        const EOS_IntegratedPlatform_ClearUserPreLogoutCallbackOptions* options);

    // i_run_callback
    bool cb_run_frame() override;
    bool run_callbacks(frame_result& result) override;
    void free_callback(frame_result& result) override;

private:
    // A login-status change we owe the game, delivered on the tick like every other callback.
    struct status_change {
        std::string type;
        std::string platform_user;
        EOS_ELoginStatus previous;
        EOS_ELoginStatus current;
    };

    const integrated_platform_entry* find_entry(const std::string& type) const;

    callback_manager& callbacks_;
    std::vector<integrated_platform_entry> entries_;
    // The login status the game last told us each (platform, user) is in.
    std::vector<status_change> statuses_;
    std::vector<status_change> pending_changes_;
    bool pre_logout_bound_;
    bool registered_;
};

} // namespace eosr

#endif
