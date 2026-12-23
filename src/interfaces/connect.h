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

// The Connect interface: the roster backbone of the SDK. It owns the local logged-in user and
// the identity everything else keys on, the ProductUserId. Login derives a stable local
// ProductUserId from the configured user and completes asynchronously; the peer roster is built
// from Connect messages arriving over the network. Every other networked interface depends on
// the connect/disconnect fan-out this maintains.
// Spec: EOSSDK_Connect (wiki/developers/internals/connect.qmd), the roster backbone (wiki/developers/internals/architecture.qmd)
class sdk_connect : public i_run_callback, public i_run_network {
public:
    sdk_connect(sdk_settings& settings, callback_manager& callbacks, message_router& network);
    ~sdk_connect();

    sdk_connect(const sdk_connect&) = delete;
    sdk_connect& operator=(const sdk_connect&) = delete;

    // Register with the callback and network layers and start with an empty roster. Paired with
    // emu_deinit, so a platform create/release cycle re-registers cleanly.
    void emu_init();
    void emu_deinit();

    // --- Flat API surface (called by the trampolines in flat/eos_connect_flat.cpp) ---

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

    // The number of remote peers currently in the roster. Peers are learned from inbound Connect
    // messages; this lets callers (and tests) observe the roster the network path builds.
    std::size_t known_peer_count() const;

    // Whether this player is one we have actually met on the mesh. A host uses this to refuse a
    // join from someone it has never seen.
    bool is_known_peer(const std::string& product_user_id) const;

    // The display name a peer announced over the authenticated roster, or empty if unknown. UserInfo
    // resolves a peer's name through this rather than trusting a name in a payload: the roster is
    // keyed on the connection-proven product user id, so the name is the one everyone else sees too.
    std::string peer_display_name(const std::string& product_user_id) const;

    EOS_NotificationId add_notify_login_status_changed(
        void* client_data, EOS_Connect_OnLoginStatusChangedCallback delegate);
    void remove_notify_login_status_changed(EOS_NotificationId id);

    // Emu tokens never expire, so this registers a notification that simply never fires; it
    // exists so a game gets a valid id and can pair a Remove call with it.
    EOS_NotificationId add_notify_auth_expiration(
        void* client_data, EOS_Connect_OnAuthExpirationCallback delegate);
    void remove_notify_auth_expiration(EOS_NotificationId id);

    // Queue a stubbed async completion reporting EOS_NotImplemented, for methods not yet built.
    // `info_size` is the size of the specific EOS_*CallbackInfo the delegate expects; they all
    // begin with { EOS_EResult ResultCode; void* ClientData; }, which is all we fill.
    void queue_stub_result(void* client_data, completion_delegate delegate, std::size_t info_size);

    // --- i_run_callback ---
    bool cb_run_frame() override;
    bool run_callbacks(frame_result& result) override;
    void free_callback(frame_result& result) override;

    // --- i_run_network ---
    bool on_network_message(const net_envelope& message) override;

private:
    // A queued login-status transition, fired to the registered notifications on the next frame
    // so delivery happens during Tick rather than inside the API call.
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
    // Queue a completion whose callback info holds nothing but the result and the client data.
    bool queue_result(EOS_EResult code, void* client_data, completion_delegate delegate,
                      std::size_t info_size);
    void enter_session(EOS_ProductUserId self, bool by_device_id);
    EOS_EResult check_token(const EOS_Connect_VerifyIdTokenOptions* options,
                            id_token_claims& claims) const;
    bool deliver_login_result(EOS_EResult result_code, EOS_ProductUserId user, void* client_data,
                              EOS_Connect_OnLoginCallback delegate);

    sdk_settings& settings_;
    callback_manager& callbacks_;
    message_router& network_;

    // Local logged-in users, self at index 0. Empty means not logged in. Distinct from the peer
    // roster: EOS_Connect_GetLoggedInUsersCount counts local users only.
    std::vector<EOS_ProductUserId> local_users_;
    // Known remote peers: ProductUserId string -> display name, built from inbound Connect
    // messages. This is the roster used to resolve id mappings for peers.
    std::map<std::string, std::string> peers_;
    std::vector<status_transition> pending_status_changes_;
    // The players of each mapping query that waits for its callback.
    std::map<const frame_result*, std::vector<EOS_ProductUserId> > pending_mapping_queries_;
    bool device_id_exists_;
    bool logged_in_by_device_id_;
    bool registered_;
};

// Copy* results outlive the platform that created them and are released through the handle-free C
// entry point. Unknown, null, or already-released pointers are ignored.
void release_connect_external_account_info(EOS_Connect_ExternalAccountInfo* info);
void release_connect_id_token(EOS_Connect_IdToken* token);

// Narrow white-box observability for ownership tests; not part of the exported EOS ABI.
std::size_t connect_external_account_info_count_for_testing();
std::size_t connect_id_token_count_for_testing();

} // namespace eosr

#endif
