#ifndef EOSR_INTERFACES_USERINFO_H
#define EOSR_INTERFACES_USERINFO_H

#include <map>
#include <string>

#include "eos_common.h"
#include "eos_userinfo_types.h"

#include "common/types.h"
#include "core/frame_result.h"
#include "core/i_run_callback.h"
#include "core/i_run_network.h"

namespace eosr {

class sdk_settings;
class callback_manager;
class message_router;
class sdk_connect;
struct net_envelope;

// Names of the players we meet, by Epic account id; other platforms' accounts are not known here.
class sdk_userinfo : public i_run_callback, public i_run_network {
public:
    sdk_userinfo(sdk_settings& settings, callback_manager& callbacks, message_router& network,
                 sdk_connect& connect);
    ~sdk_userinfo() override;

    sdk_userinfo(const sdk_userinfo&) = delete;
    sdk_userinfo& operator=(const sdk_userinfo&) = delete;

    void emu_init();
    void emu_deinit();

    // Flat API surface

    void query_user_info(const EOS_UserInfo_QueryUserInfoOptions* options, void* client_data,
                         EOS_UserInfo_OnQueryUserInfoCallback delegate);
    void query_user_info_by_display_name(
        const EOS_UserInfo_QueryUserInfoByDisplayNameOptions* options, void* client_data,
        EOS_UserInfo_OnQueryUserInfoByDisplayNameCallback delegate);
    void query_user_info_by_external_account(
        const EOS_UserInfo_QueryUserInfoByExternalAccountOptions* options, void* client_data,
        EOS_UserInfo_OnQueryUserInfoByExternalAccountCallback delegate);

    EOS_EResult copy_user_info(const EOS_UserInfo_CopyUserInfoOptions* options,
                               EOS_UserInfo** out) const;

    u32 get_external_user_info_count(const EOS_UserInfo_GetExternalUserInfoCountOptions* options) const;
    EOS_EResult copy_external_user_info_by_index(
        const EOS_UserInfo_CopyExternalUserInfoByIndexOptions* options,
        EOS_UserInfo_ExternalUserInfo** out) const;
    EOS_EResult copy_external_user_info_by_account_type(
        const EOS_UserInfo_CopyExternalUserInfoByAccountTypeOptions* options,
        EOS_UserInfo_ExternalUserInfo** out) const;
    EOS_EResult copy_external_user_info_by_account_id(
        const EOS_UserInfo_CopyExternalUserInfoByAccountIdOptions* options,
        EOS_UserInfo_ExternalUserInfo** out) const;

    EOS_EResult copy_best_display_name(const EOS_UserInfo_CopyBestDisplayNameOptions* options,
                                       EOS_UserInfo_BestDisplayName** out) const;
    EOS_EResult copy_best_display_name_with_platform(
        const EOS_UserInfo_CopyBestDisplayNameWithPlatformOptions* options,
        EOS_UserInfo_BestDisplayName** out) const;
    EOS_OnlinePlatformType get_local_platform_type(
        const EOS_UserInfo_GetLocalPlatformTypeOptions* options) const;

    // i_run_callback
    bool cb_run_frame() override;
    bool run_callbacks(frame_result& result) override;
    void free_callback(frame_result& result) override;

    // i_run_network
    bool on_network_message(const net_envelope& message) override;

private:
    // For a peer only display_name is known; the rest is ours, from the settings.
    struct user_record {
        std::string display_name;
        std::string country;
        std::string preferred_language;
        std::string nickname;
    };

    bool is_local_user(EOS_EpicAccountId id) const;
    // Resolve a target Epic account id to its record. Returns false if we hold nothing for it.
    bool resolve(const std::string& epic_id, user_record& out) const;
    // The Epic account id that announced `display_name`, a connected player first, or empty if none has.
    std::string epic_for_display_name(const std::string& display_name) const;
    void deliver_query(void* client_data, completion_delegate delegate, EOS_EResult code,
                       const std::string& local, const std::string& target);

    sdk_settings& settings_;
    callback_manager& callbacks_;
    message_router& network_;
    sdk_connect& connect_;

    // Epic account id to product user id, by which the Connect roster holds the name. One who left stays.
    std::map<std::string, std::string> epic_to_peer_;
    bool registered_;
};

// An unknown or released struct is ignored.
void release_user_info(EOS_UserInfo* info);
void release_external_user_info(EOS_UserInfo_ExternalUserInfo* info);
void release_best_display_name(EOS_UserInfo_BestDisplayName* name);

} // namespace eosr

#endif
