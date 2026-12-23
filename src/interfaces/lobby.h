#ifndef EOSR_INTERFACES_LOBBY_H
#define EOSR_INTERFACES_LOBBY_H

#include <chrono>
#include <deque>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "eos_common.h"
#include "eos_lobby_types.h"

#include "common/byte_buffer.h"
#include "common/handle_store.h"
#include "common/types.h"
#include "core/frame_result.h"
#include "core/i_join_route.h"
#include "core/i_run_callback.h"
#include "core/i_run_network.h"
#include "core/join_requests.h"
#include "interfaces/regex_match.h"
#include "net/messages.h"

namespace eosr {

class sdk_settings;
class callback_manager;
class message_router;
class sdk_connect;

// Lobbies: a roster with attributes, run by an owner whose word counts by its proven id. No voice.
class sdk_lobby : public i_run_callback, public i_run_network, public i_join_route {
public:
    sdk_lobby(sdk_settings& settings, callback_manager& callbacks, message_router& network,
              sdk_connect& connect, ui_event_store& ui_events);
    ~sdk_lobby() override;

    sdk_lobby(const sdk_lobby&) = delete;
    sdk_lobby& operator=(const sdk_lobby&) = delete;

    void emu_init();
    void emu_deinit();

    // Lobby
    void create_lobby(const EOS_Lobby_CreateLobbyOptions* options, void* client_data,
                      EOS_Lobby_OnCreateLobbyCallback delegate);
    void destroy_lobby(const EOS_Lobby_DestroyLobbyOptions* options, void* client_data,
                       EOS_Lobby_OnDestroyLobbyCallback delegate);
    void join_lobby(const EOS_Lobby_JoinLobbyOptions* options, void* client_data,
                    EOS_Lobby_OnJoinLobbyCallback delegate);
    void join_lobby_by_id(const EOS_Lobby_JoinLobbyByIdOptions* options, void* client_data,
                          EOS_Lobby_OnJoinLobbyByIdCallback delegate);
    void leave_lobby(const EOS_Lobby_LeaveLobbyOptions* options, void* client_data,
                     EOS_Lobby_OnLeaveLobbyCallback delegate);
    EOS_EResult update_lobby_modification(const EOS_Lobby_UpdateLobbyModificationOptions* options,
                                          EOS_HLobbyModification* out);
    void update_lobby(const EOS_Lobby_UpdateLobbyOptions* options, void* client_data,
                      EOS_Lobby_OnUpdateLobbyCallback delegate);
    void promote_member(const EOS_Lobby_PromoteMemberOptions* options, void* client_data,
                        EOS_Lobby_OnPromoteMemberCallback delegate);
    void kick_member(const EOS_Lobby_KickMemberOptions* options, void* client_data,
                     EOS_Lobby_OnKickMemberCallback delegate);
    EOS_EResult create_lobby_search(const EOS_Lobby_CreateLobbySearchOptions* options,
                                    EOS_HLobbySearch* out);
    EOS_EResult copy_lobby_details_handle(const EOS_Lobby_CopyLobbyDetailsHandleOptions* options,
                                          EOS_HLobbyDetails* out);
    EOS_EResult get_rtc_room_name(const EOS_Lobby_GetRTCRoomNameOptions* options, char* out_buffer,
                                  u32* inout_buffer_length) const;
    EOS_EResult is_rtc_room_connected(const EOS_Lobby_IsRTCRoomConnectedOptions* options,
                                       EOS_Bool* out_is_connected) const;

    EOS_NotificationId add_notify_lobby_update_received(
        const EOS_Lobby_AddNotifyLobbyUpdateReceivedOptions* options, void* client_data,
        EOS_Lobby_OnLobbyUpdateReceivedCallback delegate);
    EOS_NotificationId add_notify_lobby_update_received(
        void* client_data, EOS_Lobby_OnLobbyUpdateReceivedCallback delegate) {
        EOS_Lobby_AddNotifyLobbyUpdateReceivedOptions options = {};
        options.ApiVersion = EOS_LOBBY_ADDNOTIFYLOBBYUPDATERECEIVED_API_LATEST;
        return add_notify_lobby_update_received(&options, client_data, delegate);
    }
    EOS_NotificationId add_notify_lobby_member_update_received(
        const EOS_Lobby_AddNotifyLobbyMemberUpdateReceivedOptions* options, void* client_data,
        EOS_Lobby_OnLobbyMemberUpdateReceivedCallback delegate);
    EOS_NotificationId add_notify_lobby_member_update_received(
        void* client_data, EOS_Lobby_OnLobbyMemberUpdateReceivedCallback delegate) {
        EOS_Lobby_AddNotifyLobbyMemberUpdateReceivedOptions options = {};
        options.ApiVersion = EOS_LOBBY_ADDNOTIFYLOBBYMEMBERUPDATERECEIVED_API_LATEST;
        return add_notify_lobby_member_update_received(&options, client_data, delegate);
    }
    EOS_NotificationId add_notify_lobby_member_status_received(
        const EOS_Lobby_AddNotifyLobbyMemberStatusReceivedOptions* options, void* client_data,
        EOS_Lobby_OnLobbyMemberStatusReceivedCallback delegate);
    EOS_NotificationId add_notify_lobby_member_status_received(
        void* client_data, EOS_Lobby_OnLobbyMemberStatusReceivedCallback delegate) {
        EOS_Lobby_AddNotifyLobbyMemberStatusReceivedOptions options = {};
        options.ApiVersion = EOS_LOBBY_ADDNOTIFYLOBBYMEMBERSTATUSRECEIVED_API_LATEST;
        return add_notify_lobby_member_status_received(&options, client_data, delegate);
    }
    // Fired by the control broker; its own type id lets fire_join_lobby_accepted find it.
    EOS_NotificationId add_notify_join_lobby_accepted(
        const EOS_Lobby_AddNotifyJoinLobbyAcceptedOptions* options, void* client_data,
        EOS_Lobby_OnJoinLobbyAcceptedCallback delegate);
    void remove_notify(EOS_NotificationId id);

    // Gives details from the event's snapshot, as a search would, so the game's own JoinLobby does the join.
    EOS_EResult copy_lobby_details_by_ui_event(
        const EOS_Lobby_CopyLobbyDetailsHandleByUiEventIdOptions* options, EOS_HLobbyDetails* out);
    // Queue one copy of each live join-accepted notification; false when none was queued.
    bool fire_join_lobby_accepted(EOS_ProductUserId local_user, EOS_UI_EventId ui_event);
    // Ask a peer for its lobby and raise the join. The id finds the outcome in requests(); 0 if full.
    u64 begin_join_accept(EOS_ProductUserId target_peer, EOS_ProductUserId local_user,
                          const std::string& lobby_id = std::string()) override;
    u64 begin_room_list(const std::set<std::string>& peers) override;
    join_requests& requests() override { return requests_; }

    // For notifications that never fire here; the game still gets a valid id to remove.
    EOS_NotificationId add_stub_notification(void* client_data, completion_delegate delegate,
                                             std::size_t info_size, const char* event);
    // Report a stubbed async completion (invites, RTC) as EOS_NotImplemented.
    void queue_stub_result(void* client_data, completion_delegate delegate, std::size_t info_size,
                           EOS_EResult code = EOS_EResult::EOS_NotImplemented);

    // LobbyModification sub-handle
    EOS_EResult modification_set_bucket_id(void* handle,
                                           const EOS_LobbyModification_SetBucketIdOptions* options);
    EOS_EResult modification_set_permission_level(
        void* handle, const EOS_LobbyModification_SetPermissionLevelOptions* options);
    EOS_EResult modification_set_max_members(
        void* handle, const EOS_LobbyModification_SetMaxMembersOptions* options);
    EOS_EResult modification_set_invites_allowed(
        void* handle, const EOS_LobbyModification_SetInvitesAllowedOptions* options);
    EOS_EResult modification_set_allowed_platform_ids(
        void* handle, const EOS_LobbyModification_SetAllowedPlatformIdsOptions* options);
    EOS_EResult modification_add_attribute(void* handle,
                                           const EOS_LobbyModification_AddAttributeOptions* options);
    EOS_EResult modification_remove_attribute(
        void* handle, const EOS_LobbyModification_RemoveAttributeOptions* options);
    EOS_EResult modification_add_member_attribute(
        void* handle, const EOS_LobbyModification_AddMemberAttributeOptions* options);
    EOS_EResult modification_remove_member_attribute(
        void* handle, const EOS_LobbyModification_RemoveMemberAttributeOptions* options);
    void modification_release(void* handle);

    // LobbySearch sub-handle
    EOS_EResult search_set_lobby_id(void* handle, const EOS_LobbySearch_SetLobbyIdOptions* options);
    EOS_EResult search_set_target_user(void* handle,
                                       const EOS_LobbySearch_SetTargetUserIdOptions* options);
    EOS_EResult search_set_parameter(void* handle,
                                     const EOS_LobbySearch_SetParameterOptions* options);
    EOS_EResult search_remove_parameter(void* handle,
                                        const EOS_LobbySearch_RemoveParameterOptions* options);
    EOS_EResult search_set_max_results(void* handle,
                                       const EOS_LobbySearch_SetMaxResultsOptions* options);
    void search_find(void* handle, const EOS_LobbySearch_FindOptions* options, void* client_data,
                     EOS_LobbySearch_OnFindCallback delegate);
    u32 search_result_count(
        void* handle, const EOS_LobbySearch_GetSearchResultCountOptions* options) const;
    u32 search_result_count(void* handle) const {
        EOS_LobbySearch_GetSearchResultCountOptions options = {};
        options.ApiVersion = EOS_LOBBYSEARCH_GETSEARCHRESULTCOUNT_API_LATEST;
        return search_result_count(handle, &options);
    }
    EOS_EResult search_copy_result(void* handle,
                                   const EOS_LobbySearch_CopySearchResultByIndexOptions* options,
                                   EOS_HLobbyDetails* out);
    void search_release(void* handle);

    // LobbyDetails sub-handle
    EOS_EResult details_copy_info(void* handle, const EOS_LobbyDetails_CopyInfoOptions* options,
                                  EOS_LobbyDetails_Info** out);
    EOS_EResult details_copy_info(void* handle, EOS_LobbyDetails_Info** out) {
        EOS_LobbyDetails_CopyInfoOptions options = {};
        options.ApiVersion = EOS_LOBBYDETAILS_COPYINFO_API_LATEST;
        return details_copy_info(handle, &options, out);
    }
    EOS_ProductUserId details_get_lobby_owner(void* handle,
                                              const EOS_LobbyDetails_GetLobbyOwnerOptions* options);
    u32 details_attribute_count(
        void* handle, const EOS_LobbyDetails_GetAttributeCountOptions* options) const;
    u32 details_attribute_count(void* handle) const {
        EOS_LobbyDetails_GetAttributeCountOptions options = {};
        options.ApiVersion = EOS_LOBBYDETAILS_GETATTRIBUTECOUNT_API_LATEST;
        return details_attribute_count(handle, &options);
    }
    EOS_EResult details_copy_attribute_by_index(
        void* handle, const EOS_LobbyDetails_CopyAttributeByIndexOptions* options,
        EOS_Lobby_Attribute** out);
    EOS_EResult details_copy_attribute_by_key(
        void* handle, const EOS_LobbyDetails_CopyAttributeByKeyOptions* options,
        EOS_Lobby_Attribute** out);
    u32 details_member_count(void* handle, const EOS_LobbyDetails_GetMemberCountOptions* options) const;
    EOS_ProductUserId details_member_by_index(
        void* handle, const EOS_LobbyDetails_GetMemberByIndexOptions* options) const;
    EOS_EResult details_copy_member_info(void* handle,
                                         const EOS_LobbyDetails_CopyMemberInfoOptions* options,
                                         EOS_LobbyDetails_MemberInfo** out);
    u32 details_member_attribute_count(
        void* handle, const EOS_LobbyDetails_GetMemberAttributeCountOptions* options) const;
    EOS_EResult details_copy_member_attribute_by_index(
        void* handle, const EOS_LobbyDetails_CopyMemberAttributeByIndexOptions* options,
        EOS_Lobby_Attribute** out);
    EOS_EResult details_copy_member_attribute_by_key(
        void* handle, const EOS_LobbyDetails_CopyMemberAttributeByKeyOptions* options,
        EOS_Lobby_Attribute** out);
    void details_release(void* handle);

    // i_run_callback
    bool cb_run_frame() override;
    bool run_callbacks(frame_result& result) override;
    void free_callback(frame_result& result) override;

    // Diagnostics used by the adversarial resource-bound regression.
    std::size_t response_cache_entry_count() const;
    std::size_t pending_operation_count() const;
    std::size_t outbound_message_count() const { return outbound_messages_; }
    std::size_t pending_publication_count_for_test() const {
        return pending_publications_.size();
    }
    std::size_t pending_publication_bytes_for_test() const {
        return pending_publication_bytes_;
    }
    void expire_publication_retries_for_test();
    void set_publication_limits_for_test(std::size_t records, std::size_t per_peer_bytes,
                                         std::size_t total_bytes) {
        max_publication_records_ = records;
        max_publication_bytes_per_peer_ = per_peer_bytes;
        max_publication_bytes_total_ = total_bytes;
    }
    u64 lobby_incarnation_for_test(const std::string& lobby_id) const;
    std::size_t provisional_join_count_for_test() const;
    void expire_provisional_joins_for_test();
    void advance_join_cleanup_for_test();
    void expire_join_cleanup_for_test();
    void set_join_operation_limit_for_test(std::size_t limit) {
        max_join_operations_ = limit;
    }
    void set_quarantine_retry_limit_for_test(std::size_t limit) {
        max_quarantine_retries_per_frame_ = limit;
    }

    // i_run_network
    bool on_network_message(const net_envelope& message) override;

private:
    // A lobby we host or joined. One map for both; which it is shows in `local_state`.
    struct lobby {
        enum local_state_kind { hosting, joining, admitting, joined, quarantined };
        // Safe to send: private attributes are kept apart and never enter it.
        lobby_infos infos;
        std::vector<session_attribute> private_lobby_attributes;
        std::vector<session_attribute> private_member_attributes;
        // The newest successful request for a key wins, in whatever order the answers come.
        std::map<std::string, u64> private_member_committed_request_ids;
        // Records of a future owner that came before the handover, checked from the newest down.
        std::map<std::string, std::map<u64, lobby_infos> > deferred_authority_snapshots;
        // After an overflow the source has to send a record newer than this one.
        std::map<std::string, u64> deferred_authority_snapshot_overflow_revisions;
        std::map<std::string, lobby_destroy> deferred_authority_terminals;
        std::string local_user;
        local_state_kind local_state;
        // The game hears LobbyUpdate only after its join callback has returned.
        bool suppress_notifications_until_join_callback;
        // New on every create and join, so an old callback or handle never touches a later membership.
        u64 local_membership_epoch;
        // A Leave from before the ownership went away and came back must not count again.
        u64 host_tenure_start_revision;
        lobby()
            : local_state(joining), suppress_notifications_until_join_callback(false),
              local_membership_epoch(0), host_tenure_start_revision(0) {}
    };

    struct modification_object {
        std::string lobby_id;
        std::string local_user;
        u64 local_membership_epoch;
        lobby_infos infos;
        // Setters are deltas: UpdateLobby applies only what the caller touched to the current state.
        bool bucket_id_dirty;
        bool permission_level_dirty;
        bool max_members_dirty;
        bool allow_invites_dirty;
        std::vector<session_attribute> lobby_set;
        std::vector<std::string> lobby_deleted;
        // Member-attribute edits staged for the local user, applied on UpdateLobby.
        std::vector<session_attribute> member_set;
        std::vector<std::string> member_deleted;

        modification_object()
            : local_membership_epoch(0), bucket_id_dirty(false),
              permission_level_dirty(false),
              max_members_dirty(false), allow_invites_dirty(false) {}
    };

    struct search_object {
        // For the next Find; a running one has a copy of its own.
        lobby_search query;
        lobby_search active_query;
        byte_writer request_payload;
        std::vector<lobby_infos> results;
        bool searching = false;
        std::set<std::string> awaiting;
        std::chrono::steady_clock::time_point next_retry;
        std::chrono::steady_clock::time_point deadline;
    };

    struct details_object {
        lobby_infos infos;
        std::vector<session_attribute> private_lobby_attributes;
        std::vector<session_attribute> private_member_attributes;
        std::string local_user;
        std::string live_lobby_id; // empty for search results and UI events, which stay snapshots
        bool by_accept; // copied from a UI event, so JoinLobby tells the host the join was accepted

        details_object() : by_accept(false) {}
    };

    struct pending_join;
    struct pending_mutation;

    bool on_peer_connected(const net_envelope& message);
    bool on_peer_disconnected(const net_envelope& message);
    void forget_peer_requests(const std::string& peer);
    // The by-id joins that waited for this peer alone; the caller advances them last.
    std::vector<frame_result*> release_joins_from_peer(const std::string& peer);
    void release_memberships_of_peer(const std::string& peer);
    bool on_lobby_search(const net_envelope& message);
    bool on_lobby_search_response(const net_envelope& message);
    bool on_lobby_join_request(const net_envelope& message);
    bool on_lobby_join_probe_request(const net_envelope& message);
    bool on_lobby_join_probe_response(const net_envelope& message);
    bool on_lobby_join_response(const net_envelope& message);
    bool on_lobby_join_ack(const net_envelope& message);
    bool on_lobby_join_ack_response(const net_envelope& message);
    bool on_lobby_infos(const net_envelope& message);
    bool on_lobby_leave(const net_envelope& message);
    bool on_lobby_member_update(const net_envelope& message);
    bool on_lobby_mutation_response(const net_envelope& message);
    bool answer_join_cleanup(const lobby_mutation_response& answer, const std::string& authority);
    bool answer_quarantined_cleanup(const lobby_mutation_response& answer,
                                    const std::string& authority);
    bool on_lobby_destroy(const net_envelope& message);

    lobby* find_lobby(const std::string& lobby_id);
    const lobby* find_lobby(const std::string& lobby_id) const;
    bool is_game_visible(const lobby& entry) const;
    bool authority_available(const lobby& entry) const;
    lobby_member* find_member(lobby_infos& infos, const std::string& user_id);
    bool is_local_user(EOS_ProductUserId user) const;
    const lobby* details_live_lobby(const details_object& object) const;
    const lobby_infos* details_infos(void* handle) const;
    const std::vector<session_attribute>* details_private_lobby_attributes(void* handle) const;
    const std::vector<session_attribute>* details_private_member_attributes(
        void* handle, const std::string& target) const;

    void send_to(const std::string& peer, message_type type, const byte_writer& payload);
    bool publish_to(const std::string& peer, message_type type, const byte_writer& payload,
                    const std::string& lobby_id, u64 incarnation, u64 revision);
    void broadcast_to_members(const lobby& entry, message_type type, const byte_writer& payload,
                              const std::string& except);
    void broadcast_lobby(const lobby& entry);
    void purge_publications_for_peer(const std::string& peer);
    void purge_obsolete_snapshot_publications(const lobby& entry);
    void retry_publications(std::chrono::steady_clock::time_point now);
    bool retain_publication(const std::string& peer, message_type type,
                            const std::vector<u8>& payload, const std::string& lobby_id,
                            u64 incarnation, u64 revision);
    void erase_publication(const std::string& peer, const std::string& lobby_id,
                           u64 incarnation);
    void retire_publication_peer(const std::string& peer);
    bool can_retain_snapshot_for_members(const lobby_infos& snapshot,
                                         const std::string& except) const;
    std::string heir_of(const lobby& entry) const;
    lobby_infos handed_to(const lobby_infos& infos, const std::string& heir) const;
    // The caller erases our own copy. With `permit_migration` the lobby may go to a survivor instead.
    void close_hosted_lobby(lobby& entry, bool permit_migration);
    void send_accept_search(const std::string& search_id, const std::string& peer);
    bool lobby_matches(const lobby_infos& infos, const lobby_search& query, u64& search_steps) const;
    bool validate_network_lobby(const lobby_infos& infos, bool search_summary) const;
    std::vector<lobby_infos> hosted_search_results(const lobby_search& query, u64& search_steps) const;
    void send_search_to_awaited_peers(const search_object& search);
    u32 open_slots_of(const lobby_infos& infos) const;
    u64 allocate_request_id();
    u64 allocate_membership_epoch();
    void start_join(lobby_infos target, EOS_ProductUserId local_user,
                    std::set<std::string> probe_peers, bool by_accept,
                    std::size_t info_size, void* client_data, completion_delegate delegate);
    void send_pending_join(pending_join& pending);
    void send_pending_join_ack(const std::string& lobby_id);
    void erase_pending_join_ack(const std::string& lobby_id, u64 local_membership_epoch,
                                u64 incarnation);
    void complete_pending_join(frame_result& result, EOS_EResult code,
                               const lobby_infos* authoritative,
                               const std::string& authority);
    void advance_join_probe(frame_result& result, bool timed_out);
    void bound_join_cache_for_peer(const std::string& peer);
    bool request_id_stale(const std::string& peer, u64 request_id) const;
    bool reserve_request_id(const std::string& peer, u64 request_id);
    void refresh_cached_join_verdicts(const lobby& entry, bool terminal);
    bool has_provisional_join(const lobby& entry) const;
    void erase_provisional_join(const std::string& peer, const std::string& lobby_id,
                                u64 incarnation);
    void confirm_provisional_join(const std::string& peer, const std::string& lobby_id,
                                  u64 incarnation, u64 member_revision);
    void reap_provisional_joins(std::chrono::steady_clock::time_point now, bool force);
    void retry_join_acks(std::chrono::steady_clock::time_point now);
    void retry_quarantined_cleanups(std::chrono::steady_clock::time_point now);
    void send_pending_mutation(pending_mutation& pending);
    void begin_remote_leave(lobby& entry, callback_type_id type, std::size_t info_size,
                            completion_delegate delegate, void* client_data);
    void commit_private_member_update(lobby& entry, const pending_mutation& update,
                                      const frame_result& completing);
    void complete_pending_mutation(frame_result& result, EOS_EResult code,
                                   const lobby_infos* authoritative,
                                   const std::string& authority);
    // Whether an update older than `request_id` may still change `key`, `completing` left aside.
    bool older_private_update_pending(const lobby& entry, const std::string& key, u64 request_id,
                                      const frame_result* completing) const;
    void prune_private_member_watermarks();
    void bound_mutation_cache_for_peer(const std::string& peer);
    bool repeat_mutation_answer(const net_envelope& message, message_type request_type,
                                message_type response_type, u64 request_id,
                                const std::string& lobby_id);
    void remember_and_send_answer(const net_envelope& message, message_type request_type,
                                  message_type response_type,
                                  const lobby_mutation_response& answer);
    bool valid_authoritative_snapshot_transition(const lobby& entry,
                                                 const lobby_infos& infos,
                                                 const std::string& authority,
                                                 bool allow_equal,
                                                 bool require_local_member) const;
    bool install_authoritative_snapshot(lobby& entry, const lobby_infos& infos,
                                         const std::string& authority, bool allow_equal);
    void retain_deferred_authority_snapshot(lobby& entry, const std::string& source,
                                            const lobby_infos& infos);
    u64 deferred_authority_snapshot_high_watermark(const lobby& entry,
                                                   const std::string& source) const;
    bool resolve_deferred_authority_snapshot_overflow(lobby& entry,
                                                       const std::string& source,
                                                       u64 authoritative_revision);
    bool accept_direct_authority_snapshot_ordering(lobby& entry,
                                                    const lobby_infos& infos,
                                                    const std::string& authority);
    bool accept_authoritative_absence_snapshot(lobby& entry,
                                                const lobby_infos& infos,
                                                const std::string& authority);
    bool drain_deferred_authority_records(lobby& entry, lobby_destroy& terminal);
    EOS_EResult emit_attribute(const session_attribute& from, EOS_Lobby_Attribute** out);
    bool can_modify_lobby_wide(const modification_object& object) const;

    // The attributes as they would stand once an update applies.
    struct projected_attributes {
        std::vector<session_attribute> public_lobby;
        std::vector<session_attribute> private_lobby;
        std::vector<session_attribute> public_member;
        std::vector<session_attribute> private_member;
    };
    projected_attributes project_update(const lobby& entry,
                                        const modification_object& object) const;
    bool update_fits(const lobby& entry, const modification_object& object,
                     const projected_attributes& projected) const;
    lobby updated_by_owner(const lobby& entry, const modification_object& object,
                           const projected_attributes& projected);
    // Retains the request with its completion and sends it, or sends nothing if the queue is full.
    void admit_mutation(std::unique_ptr<frame_result> result, pending_mutation& pending);
    void request_member_update(const lobby& entry, const lobby_member& self,
                               const modification_object& object,
                               const std::vector<session_attribute>& public_member,
                               completion_delegate delegate, void* client_data);

    // False when the completion was refused; then nothing may change or be sent.
    bool deliver_id(callback_type_id type, std::size_t info_size, completion_delegate delegate,
                    void* client_data, EOS_EResult code, const std::string& lobby_id);
    void deliver_result(callback_type_id type, std::size_t info_size, completion_delegate delegate,
                        void* client_data, EOS_EResult code);

    sdk_settings& settings_;
    callback_manager& callbacks_;
    message_router& network_;
    sdk_connect& connect_;
    ui_event_store& ui_events_;
    join_requests requests_;

    std::map<std::string, lobby> lobbies_;

    handle_store<modification_object> modifications_;
    handle_store<search_object> searches_;
    handle_store<details_object> details_;

    std::map<frame_result*, void*> pending_finds_;
    struct pending_join {
        lobby_join_request request;
        u64 local_membership_epoch;
        std::string target_authority;
        std::set<std::string> awaiting_probe_peers;
        std::map<std::string, u64> eligible_incarnations;
        bool probing_by_id;
        bool awaiting_ack;
        bool acknowledgement_confirmed;
        bool admission_confirmed;
        bool cleaning_after_ack_timeout;
        bool notify_join_lobby_update;
        lobby_leave_request cleanup_leave;
        std::string cleanup_target_authority;
        std::vector<u8> cleanup_request_payload;
        // Hosts that got our cleanup Leave: it could still take the seat after a success was reported.
        std::set<std::string> cleanup_contacted_authorities;
        EOS_EResult best_error;
        std::chrono::steady_clock::time_point next_retry;
        std::chrono::steady_clock::time_point deadline;

        pending_join()
            : local_membership_epoch(0), probing_by_id(false), awaiting_ack(false),
              acknowledgement_confirmed(false), admission_confirmed(false),
              cleaning_after_ack_timeout(false),
              notify_join_lobby_update(false),
              best_error(EOS_EResult::EOS_NotFound) {}
    };
    std::map<frame_result*, pending_join> pending_joins_;
    // Memberships whose fate is unknown after a timeout; the game sees none of them.
    std::map<std::string, pending_join> quarantined_join_cleanups_;
    std::string quarantine_retry_cursor_;

    bool prepare_join_cleanup(pending_join& pending);
    void send_pending_join_cleanup(pending_join& pending);
    void complete_join_cleanup(frame_result& result, bool membership_absence_proven);
    void complete_hidden_join_terminal(const std::string& lobby_id,
                                       u64 local_membership_epoch, u64 incarnation);
    bool complete_hidden_join_if_proven(frame_result& result, pending_join& pending,
                                        lobby& entry);
    void mark_hidden_join_admission_confirmed(const lobby& entry);
    void reconsider_hidden_join_after_authority_available(lobby& entry);

    struct pending_join_ack {
        lobby_join_ack ack;
        std::string target_authority;
        u64 local_membership_epoch;
        std::chrono::steady_clock::time_point next_retry;
        std::chrono::steady_clock::time_point deadline;

        pending_join_ack() : local_membership_epoch(0) {}
    };
    std::map<std::string, pending_join_ack> pending_join_acks_;

    struct pending_mutation {
        enum kind_type { leaving, updating } kind;
        u64 request_id;
        u64 local_membership_epoch;
        std::string lobby_id;
        std::string target_authority;
        message_type request_type;
        std::vector<u8> request_payload;
        // Private-only effects, committed only after authenticated success.
        std::vector<session_attribute> private_member_set;
        std::vector<std::string> private_member_deleted;
        std::chrono::steady_clock::time_point next_retry;
        std::chrono::steady_clock::time_point deadline;

        pending_mutation()
            : kind(leaving), request_id(0), local_membership_epoch(0),
              request_type(message_type::none) {}
    };
    std::map<frame_result*, pending_mutation> pending_mutations_;

    bool search_ready(frame_result& result, void* handle,
                      std::chrono::steady_clock::time_point now);
    bool join_ready(frame_result& result, pending_join& pending,
                    std::chrono::steady_clock::time_point now);
    bool mutation_ready(frame_result& result, pending_mutation& pending,
                        std::chrono::steady_clock::time_point now);

    typedef std::pair<std::string, u64> join_cache_key;
    struct join_cache_entry {
        // The bytes and no hash, so whether two requests are the same rests on no hash function.
        std::vector<u8> request_payload;
        lobby_join_response response;
    };
    std::map<join_cache_key, join_cache_entry> join_response_cache_;
    std::deque<join_cache_key> join_response_order_;
    struct provisional_join {
        std::string lobby_id;
        u64 incarnation;
        u64 member_revision;
        std::chrono::steady_clock::time_point deadline;

        provisional_join() : incarnation(0), member_revision(0) {}
    };
    std::map<join_cache_key, provisional_join> provisional_joins_;
    struct request_replay_window {
        u64 high_watermark;
        std::set<u64> accepted_request_ids;

        request_replay_window() : high_watermark(0) {}
    };
    // Recent request ids of each peer, so an old request is not run again after its cache entry has gone.
    std::map<std::string, request_replay_window> request_replay_windows_;

    struct mutation_cache_entry {
        message_type request_type;
        std::vector<u8> request_payload;
        message_type response_type;
        std::vector<u8> response_payload;

        mutation_cache_entry()
            : request_type(message_type::none), response_type(message_type::none) {}
    };
    std::map<join_cache_key, mutation_cache_entry> mutation_response_cache_;
    std::deque<join_cache_key> mutation_response_order_;
    std::set<std::string> connected_peers_;

    struct publication_key {
        std::string peer;
        std::string lobby_id;
        u64 incarnation;

        publication_key() : incarnation(0) {}
        publication_key(const std::string& peer_value, const std::string& lobby_id_value,
                        u64 incarnation_value)
            : peer(peer_value), lobby_id(lobby_id_value), incarnation(incarnation_value) {}
        bool operator<(const publication_key& other) const {
            if (peer != other.peer) {
                return peer < other.peer;
            }
            if (lobby_id != other.lobby_id) {
                return lobby_id < other.lobby_id;
            }
            return incarnation < other.incarnation;
        }
    };
    struct pending_publication {
        message_type type;
        std::vector<u8> payload;
        u64 revision;
        std::chrono::steady_clock::time_point next_retry;

        pending_publication() : type(message_type::none), revision(0) {}

        bool outranks(message_type new_type, u64 new_revision) const {
            return new_revision < revision ||
                   (new_revision == revision && (type == message_type::lobby_destroy ||
                                                 new_type != message_type::lobby_destroy));
        }
    };
    std::map<publication_key, pending_publication> pending_publications_;
    std::map<std::string, std::size_t> publication_bytes_by_peer_;
    std::set<std::string> retiring_publication_peers_;
    publication_key publication_retry_cursor_;
    bool publication_retry_cursor_valid_;
    std::size_t pending_publication_bytes_;

    u64 next_search_id_;
    u64 search_steps_ = search_steps_per_tick; // for the searches of other machines
    u64 next_request_id_;
    u64 next_membership_epoch_;
    std::size_t outbound_messages_;
    std::size_t max_join_operations_;
    std::size_t max_quarantine_retries_per_frame_;
    std::size_t max_publication_records_;
    std::size_t max_publication_bytes_per_peer_;
    std::size_t max_publication_bytes_total_;
    bool registered_;
};

// The flat RTC functions use this too. A null pointer means the defaults.
bool lobby_local_rtc_options_version_ok(const EOS_Lobby_LocalRTCOptions* options);
void release_lobby_details_info(EOS_LobbyDetails_Info* info);
void release_lobby_details_member_info(EOS_LobbyDetails_MemberInfo* info);
void release_lobby_attribute(EOS_Lobby_Attribute* attribute);

} // namespace eosr

#endif
