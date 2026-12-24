#ifndef EOSR_INTERFACES_CONNECT_H
#define EOSR_INTERFACES_CONNECT_H

#include <map>
#include <string>
#include <vector>

#include "eos_common.h"
#include "eos_connect_types.h"

#include <cstddef>

#include "common/types.h"
#include "core/frame_result.h"
#include "core/i_run_callback.h"
#include "core/i_run_network.h"

namespace eosr {

class sdk_settings;
class callback_manager;
class message_router;
class frame_result;
struct id_token_claims;
struct net_envelope;

// The local user and the roster of peers, which every other networked interface builds on.
class sdk_connect : public i_run_callback, public i_run_network {
public:
    sdk_connect(sdk_settings& settings, callback_manager& callbacks, message_router& network);
    ~sdk_connect() override;

    sdk_connect(const sdk_connect&) = delete;
    sdk_connect& operator=(const sdk_connect&) = delete;

    // Paired with emu_deinit, so a platform can be created again after a release.
    void emu_init();
    void emu_deinit();

    // Flat API surface

    void login(const EOS_Connect_LoginOptions* options, void* client_data,
               EOS_Connect_OnLoginCallback delegate);
    void logout(const EOS_Connect_LogoutOptions* options, void* client_data,
                EOS_Connect_OnLogoutCallback delegate);

    // The profile key stands for the device, so neither call touches it.
    void create_device_id(const EOS_Connect_CreateDeviceIdOptions* options, void* client_data,
                          EOS_Connect_OnCreateDeviceIdCallback delegate);
    void delete_device_id(const EOS_Connect_DeleteDeviceIdOptions* options, void* client_data,
                          EOS_Connect_OnDeleteDeviceIdCallback delegate);
    void create_user(const EOS_Connect_CreateUserOptions* options, void* client_data,
                     EOS_Connect_OnCreateUserCallback delegate);

    i32 logged_in_users_count() const;
    EOS_ProductUserId logged_in_user_by_index(i32 index) const;
    EOS_ELoginStatus login_status(EOS_ProductUserId local_user_id) const;

    void query_product_user_id_mappings(const EOS_Connect_QueryProductUserIdMappingsOptions* options,
                                        void* client_data,
                                        EOS_Connect_OnQueryProductUserIdMappingsCallback delegate);
    EOS_EResult get_product_user_id_mapping(const EOS_Connect_GetProductUserIdMappingOptions* options,
                                            char* out_buffer, i32* in_out_buffer_length) const;
    void query_external_account_mappings(
        const EOS_Connect_QueryExternalAccountMappingsOptions* options, void* client_data,
        EOS_Connect_OnQueryExternalAccountMappingsCallback delegate);
    EOS_ProductUserId external_account_mapping(
        const EOS_Connect_GetExternalAccountMappingsOptions* options) const;
    u32 product_user_external_account_count(
        const EOS_Connect_GetProductUserExternalAccountCountOptions* options) const;
    EOS_EResult copy_product_user_external_account_by_index(
        const EOS_Connect_CopyProductUserExternalAccountByIndexOptions* options,
        EOS_Connect_ExternalAccountInfo** out) const;
    EOS_EResult copy_product_user_external_account_by_type(
        const EOS_Connect_CopyProductUserExternalAccountByAccountTypeOptions* options,
        EOS_Connect_ExternalAccountInfo** out) const;
    EOS_EResult copy_product_user_external_account_by_id(
        const EOS_Connect_CopyProductUserExternalAccountByAccountIdOptions* options,
        EOS_Connect_ExternalAccountInfo** out) const;
    EOS_EResult copy_product_user_info(
        const EOS_Connect_CopyProductUserInfoOptions* options,
        EOS_Connect_ExternalAccountInfo** out) const;

    EOS_EResult copy_id_token(const EOS_Connect_CopyIdTokenOptions* options,
                              EOS_Connect_IdToken** out) const;
    void verify_id_token(const EOS_Connect_VerifyIdTokenOptions* options, void* client_data,
                         EOS_Connect_OnVerifyIdTokenCallback delegate);

    std::size_t known_peer_count() const;

    // A host refuses a join from a player it has never met.
    bool is_known_peer(const std::string& product_user_id) const;

    // The last known name, or empty. Keyed by the proven id, so the name is the one everyone sees.
    std::string peer_display_name(const std::string& product_user_id) const;

    EOS_NotificationId add_notify_login_status_changed(
        void* client_data, EOS_Connect_OnLoginStatusChangedCallback delegate);
    void remove_notify_login_status_changed(EOS_NotificationId id);

    // Our tokens never expire, so this never fires; the game still gets a valid id to remove.
    EOS_NotificationId add_notify_auth_expiration(
        void* client_data, EOS_Connect_OnAuthExpirationCallback delegate);
    void remove_notify_auth_expiration(EOS_NotificationId id);

    // For methods not built: completes with EOS_NotImplemented. `info_size` is that of the delegate's info.
    void queue_stub_result(void* client_data, completion_delegate delegate, std::size_t info_size);

    // i_run_callback
    bool cb_run_frame() override;
    bool run_callbacks(frame_result& result) override;
    void free_callback(frame_result& result) override;

    // i_run_network
    bool on_network_message(const net_envelope& message) override;

private:
    // Fired on the next frame, so the game hears of it during Tick and not inside its own call.
    struct status_transition {
        EOS_ProductUserId user;
        EOS_ELoginStatus previous;
        EOS_ELoginStatus current;
    };

    bool is_logged_in() const { return !local_users_.empty(); }
    // Tell one peer who we are, so its roster can name us.
    void announce_to(const std::string& peer_id);
    EOS_ProductUserId local_user() const;
    bool external_account_for(EOS_ProductUserId target, std::string& display_name,
                              std::string& account_id) const;
    EOS_EResult copy_external_account(EOS_ProductUserId target,
                                      EOS_Connect_ExternalAccountInfo** out) const;
    EOS_EResult mapping_result(const std::vector<EOS_ProductUserId>& targets) const;
    template<class Info>
    void refresh_result(Info& info, const std::vector<EOS_ProductUserId>& targets) const;
    // The player whose external account has this id, 0 when we know none.
    EOS_ProductUserId player_of_account(const std::string& account_id) const;
    // Queue a completion whose callback info holds nothing but the result and the client data.
    bool queue_result(EOS_EResult code, void* client_data, completion_delegate delegate,
                      std::size_t info_size);
    void record_login(EOS_ProductUserId self, bool by_device_id);
    EOS_EResult check_token(const EOS_Connect_VerifyIdTokenOptions* options,
                            id_token_claims& claims) const;
    bool deliver_login_result(EOS_EResult result_code, EOS_ProductUserId user, void* client_data,
                              EOS_Connect_OnLoginCallback delegate);

    sdk_settings& settings_;
    callback_manager& callbacks_;
    message_router& network_;

    // Our user at index 0; empty when not logged in. Peers are not counted here.
    std::vector<EOS_ProductUserId> local_users_;
    // ProductUserId to display name, for the connected players.
    std::map<std::string, std::string> peers_;
    // The last name of every player met; one who left stays a friend.
    std::map<std::string, std::string> names_;
    std::vector<status_transition> pending_status_changes_;
    // The players of each mapping query that waits for its callback.
    std::map<const frame_result*, std::vector<EOS_ProductUserId> > pending_mapping_queries_;
    bool device_id_exists_;
    bool logged_in_by_device_id_;
    bool registered_;
};

// For the flat release function: the result outlives its platform, and an unknown pointer is ignored.
void release_connect_external_account_info(EOS_Connect_ExternalAccountInfo* info);
void release_connect_id_token(EOS_Connect_IdToken* token);

// Narrow white-box observability for ownership tests; not part of the exported EOS ABI.
std::size_t connect_external_account_info_count_for_testing();
std::size_t connect_id_token_count_for_testing();

} // namespace eosr

#endif
