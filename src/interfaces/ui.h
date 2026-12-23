#ifndef EOSR_INTERFACES_UI_H
#define EOSR_INTERFACES_UI_H

#include <vector>

#include "eos_common.h"
#include "eos_ui_types.h"

#include "common/types.h"
#include "core/frame_result.h"
#include "core/i_run_callback.h"

namespace eosr {

class sdk_settings;
class callback_manager;
class ui_event_store;

// There is no overlay: nothing is shown and settings are only read back. Joins come from the companion.
class sdk_ui : public i_run_callback {
public:
    sdk_ui(sdk_settings& settings, callback_manager& callbacks, ui_event_store& ui_events);
    ~sdk_ui() override;

    sdk_ui(const sdk_ui&) = delete;
    sdk_ui& operator=(const sdk_ui&) = delete;

    void emu_init();
    void emu_deinit();

    // Static, because the game may ask before it has a platform.
    static bool key_combination_valid(EOS_UI_EKeyCombination combination);
    static bool button_combination_valid(EOS_UI_EInputStateButtonFlags combination);

    // Flat API surface

    void show_friends(const EOS_UI_ShowFriendsOptions* options, void* client_data,
                      EOS_UI_OnShowFriendsCallback delegate);
    void hide_friends(const EOS_UI_HideFriendsOptions* options, void* client_data,
                      EOS_UI_OnHideFriendsCallback delegate);
    EOS_Bool friends_visible(const EOS_UI_GetFriendsVisibleOptions* options) const;
    EOS_Bool friends_exclusive_input(const EOS_UI_GetFriendsExclusiveInputOptions* options) const;

    void show_block_player(const EOS_UI_ShowBlockPlayerOptions* options, void* client_data,
                           EOS_UI_OnShowBlockPlayerCallback delegate);
    void show_report_player(const EOS_UI_ShowReportPlayerOptions* options, void* client_data,
                            EOS_UI_OnShowReportPlayerCallback delegate);
    void show_native_profile(const EOS_UI_ShowNativeProfileOptions* options, void* client_data,
                             EOS_UI_OnShowNativeProfileCallback delegate);

    EOS_EResult set_toggle_friends_key(const EOS_UI_SetToggleFriendsKeyOptions* options);
    EOS_UI_EKeyCombination toggle_friends_key(const EOS_UI_GetToggleFriendsKeyOptions* options) const;
    EOS_EResult set_toggle_friends_button(const EOS_UI_SetToggleFriendsButtonOptions* options);
    EOS_UI_EInputStateButtonFlags toggle_friends_button(
        const EOS_UI_GetToggleFriendsButtonOptions* options) const;

    EOS_EResult set_display_preference(const EOS_UI_SetDisplayPreferenceOptions* options);
    EOS_UI_ENotificationLocation notification_location() const { return notification_location_; }

    EOS_EResult acknowledge_event_id(const EOS_UI_AcknowledgeEventIdOptions* options);
    EOS_EResult report_input_state(const EOS_UI_ReportInputStateOptions* options);
    EOS_EResult pre_present(const EOS_UI_PrePresentOptions* options);

    EOS_EResult pause_social_overlay(const EOS_UI_PauseSocialOverlayOptions* options);
    EOS_Bool social_overlay_paused(const EOS_UI_IsSocialOverlayPausedOptions* options) const;

    EOS_EResult configure_on_screen_keyboard(const EOS_UI_ConfigureOnScreenKeyboardOptions* options);

    EOS_NotificationId add_notify_display_settings_updated(
        const EOS_UI_AddNotifyDisplaySettingsUpdatedOptions* options, void* client_data,
        EOS_UI_OnDisplaySettingsUpdatedCallback delegate);
    EOS_NotificationId add_notify_memory_monitor(
        const EOS_UI_AddNotifyMemoryMonitorOptions* options, void* client_data,
        EOS_UI_OnMemoryMonitorCallback delegate);
    EOS_NotificationId add_notify_on_screen_keyboard_requested(
        const EOS_UI_AddNotifyOnScreenKeyboardRequestedOptions* options, void* client_data,
        EOS_UI_OnScreenKeyboardRequestedCallback delegate);
    void remove_notify(EOS_NotificationId id);

    // i_run_callback
    bool cb_run_frame() override;
    bool run_callbacks(frame_result& result) override;
    void free_callback(frame_result& result) override;

private:
    // A result code and up to two account ids.
    void deliver(callback_type_id type, std::size_t info_size, completion_delegate delegate,
                 void* client_data, EOS_EResult result_code, EOS_EpicAccountId local_user,
                 EOS_EpicAccountId target_user);

    sdk_settings& settings_;
    callback_manager& callbacks_;
    ui_event_store& ui_events_;

    EOS_UI_ENotificationLocation notification_location_;
    EOS_UI_EKeyCombination toggle_friends_key_;
    EOS_UI_EInputStateButtonFlags toggle_friends_button_;
    EOS_UI_EOnScreenKeyboardBehavior keyboard_behavior_;
    bool keyboard_device_checks_;
    bool social_overlay_paused_;
    bool registered_;

    // The first call promised by the header; it goes away with the notification.
    std::vector<EOS_NotificationId> pending_initial_delivery_;
};

} // namespace eosr

#endif
