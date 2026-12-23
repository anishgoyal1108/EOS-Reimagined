#include "interfaces/lobby.h"

#include <algorithm>
#include <cstring>
#include <memory>
#include <utility>

#include "common/ids.h"
#include "core/callback_manager.h"
#include "core/runtime.h"
#include "core/settings.h"
#include "core/tracer.h"
#include "interfaces/lobby/shared.h"
#include "net/message_router.h"
#include "net/wire.h"
#include "platform/rng.h"

namespace eosr {

namespace {

const std::size_t max_quarantine_retries_per_frame = 16;
const std::size_t max_join_operations = 4096;
const std::size_t max_publication_records = 4096;
const std::size_t max_publication_bytes_per_peer = 4u * 1024u * 1024u;
const std::size_t max_publication_bytes_total = 16u * 1024u * 1024u;

std::string generate_lobby_id() {
    static const char digits[] = "0123456789abcdef";
    u8 bytes[16];
    if (!platform::random_bytes(bytes, sizeof(bytes))) {
        return std::string();
    }
    std::string out;
    out.reserve(32);
    for (std::size_t i = 0; i < sizeof(bytes); i++) {
        out += digits[(bytes[i] >> 4) & 0xf];
        out += digits[bytes[i] & 0xf];
    }
    return out;
}

u64 generate_lobby_incarnation() {
    u64 value = 0;
    for (int attempt = 0; attempt < 2 && value == 0; ++attempt) {
        if (!platform::random_bytes(reinterpret_cast<u8*>(&value), sizeof(value))) {
            return 0;
        }
    }
    return value;
}

// The ApiVersion at which each EOS_Lobby_CreateLobbyOptions field arrived. A game built against an
// older SDK passes a *shorter* struct, so reading a field it does not have reads the game's own
// memory -- and BucketId and LobbyId are pointers we would then build a std::string from.
//
// Epic's current headers carry only _API_LATEST, so these come from the struct as it stood in the
// SDKs that shipped each version: 4 fields at v1 and 5 at v2 (the numbered structs, which stop at
// SDK 1.8), 11 at v7, and 13 at v8. That pins every field we read.
//
// Note v6 added *two* fields at once (bEnableRTCRoom and its LocalRTCOptions), which is why the
// count and the version part ways from there -- and why guessing a cutoff from a field's position
// gets LobbyId and bEnableJoinById wrong by one.
const i32 createlobby_with_allow_invites = 3;          // field 6
const i32 createlobby_with_presence = 2;               // field 5
const i32 createlobby_with_bucket_id = 4;              // field 7
const i32 createlobby_with_disable_host_migration = 5; // field 8
const i32 createlobby_with_rtc_room = 6;               // fields 9 and 10
const i32 createlobby_with_lobby_id = 7;               // field 11
const i32 createlobby_with_join_by_id = 8;             // fields 12 and 13

// Who inherits a lobby when its owner leaves: the smallest remaining member id. Every member runs
// the same rule on the same roster, so they all agree on the heir without a round trip. Empty when
// no one is left to take it.
std::string elect_owner(const std::vector<lobby_member>& members, const std::string& leaving) {
    std::string chosen;
    for (std::size_t i = 0; i < members.size(); i++) {
        const std::string& id = members[i].user_id;
        if (id == leaving) {
            continue;
        }
        if (chosen.empty() || id < chosen) {
            chosen = id;
        }
    }
    return chosen;
}

} // namespace

bool lobby_local_rtc_options_version_ok(const EOS_Lobby_LocalRTCOptions* options) {
    return options == 0 ||
           (options->ApiVersion > 0 &&
            options->ApiVersion <= EOS_LOBBY_LOCALRTCOPTIONS_API_LATEST);
}

sdk_lobby::sdk_lobby(sdk_settings& settings, callback_manager& callbacks, message_router& network,
                     sdk_connect& connect, ui_event_store& ui_events)
    : settings_(settings), callbacks_(callbacks), network_(network), connect_(connect),
      ui_events_(ui_events), requests_(ui_events), publication_retry_cursor_valid_(false),
      pending_publication_bytes_(0), next_search_id_(1), next_request_id_(1), next_membership_epoch_(1), outbound_messages_(0),
      max_join_operations_(max_join_operations),
      max_quarantine_retries_per_frame_(max_quarantine_retries_per_frame),
      max_publication_records_(max_publication_records),
      max_publication_bytes_per_peer_(max_publication_bytes_per_peer),
      max_publication_bytes_total_(max_publication_bytes_total), registered_(false) {}

sdk_lobby::~sdk_lobby() {
    emu_deinit();
}

void sdk_lobby::emu_init() {
    if (registered_) {
        return;
    }
    callbacks_.register_frame(this);
    callbacks_.register_callbacks(this);
    network_.register_listener(message_type::lobby_search, this);
    network_.register_listener(message_type::lobby_search_response, this);
    network_.register_listener(message_type::lobby_join_request, this);
    network_.register_listener(message_type::lobby_join_response, this);
    network_.register_listener(message_type::lobby_infos, this);
    network_.register_listener(message_type::lobby_leave, this);
    network_.register_listener(message_type::lobby_leave_response, this);
    network_.register_listener(message_type::lobby_member_update, this);
    network_.register_listener(message_type::lobby_member_update_response, this);
    network_.register_listener(message_type::lobby_destroy, this);
    network_.register_listener(message_type::lobby_join_probe_request, this);
    network_.register_listener(message_type::lobby_join_probe_response, this);
    network_.register_listener(message_type::lobby_join_ack, this);
    network_.register_listener(message_type::lobby_join_ack_response, this);
    network_.register_listener(message_type::peer_disconnected, this);
    network_.register_listener(message_type::peer_connected, this);
    const std::vector<std::string> peers = network_.peer_ids();
    connected_peers_.insert(peers.begin(), peers.end());
    registered_ = true;
}

void sdk_lobby::emu_deinit() {
    if (!registered_) {
        return;
    }
    network_.unregister_listener(message_type::lobby_search, this);
    network_.unregister_listener(message_type::lobby_search_response, this);
    network_.unregister_listener(message_type::lobby_join_request, this);
    network_.unregister_listener(message_type::lobby_join_response, this);
    network_.unregister_listener(message_type::lobby_infos, this);
    network_.unregister_listener(message_type::lobby_leave, this);
    network_.unregister_listener(message_type::lobby_leave_response, this);
    network_.unregister_listener(message_type::lobby_member_update, this);
    network_.unregister_listener(message_type::lobby_member_update_response, this);
    network_.unregister_listener(message_type::lobby_destroy, this);
    network_.unregister_listener(message_type::lobby_join_probe_request, this);
    network_.unregister_listener(message_type::lobby_join_probe_response, this);
    network_.unregister_listener(message_type::lobby_join_ack, this);
    network_.unregister_listener(message_type::lobby_join_ack_response, this);
    network_.unregister_listener(message_type::peer_disconnected, this);
    network_.unregister_listener(message_type::peer_connected, this);
    callbacks_.unregister_callbacks(this);
    callbacks_.unregister_frame(this);

    lobbies_.clear();
    modifications_.clear();
    searches_.clear();
    details_.clear();
    pending_finds_.clear();
    pending_joins_.clear();
    requests_.clear();
    quarantined_join_cleanups_.clear();
    quarantine_retry_cursor_.clear();
    pending_join_acks_.clear();
    pending_mutations_.clear();
    join_response_cache_.clear();
    join_response_order_.clear();
    provisional_joins_.clear();
    request_replay_windows_.clear();
    mutation_response_cache_.clear();
    mutation_response_order_.clear();
    connected_peers_.clear();
    pending_publications_.clear();
    publication_bytes_by_peer_.clear();
    retiring_publication_peers_.clear();
    publication_retry_cursor_ = publication_key();
    publication_retry_cursor_valid_ = false;
    pending_publication_bytes_ = 0;
    registered_ = false;
}

std::size_t sdk_lobby::response_cache_entry_count() const {
    return join_response_cache_.size() + mutation_response_cache_.size();
}

std::size_t sdk_lobby::pending_operation_count() const {
    return pending_finds_.size() + pending_joins_.size() + pending_mutations_.size();
}

u64 sdk_lobby::lobby_incarnation_for_test(const std::string& lobby_id) const {
    const lobby* entry = find_lobby(lobby_id);
    return entry != 0 ? entry->infos.incarnation : 0;
}

std::size_t sdk_lobby::provisional_join_count_for_test() const {
    return provisional_joins_.size();
}

void sdk_lobby::expire_provisional_joins_for_test() {
    reap_provisional_joins(std::chrono::steady_clock::now(), true);
}

void sdk_lobby::advance_join_cleanup_for_test() {
    const std::chrono::steady_clock::time_point past =
        std::chrono::steady_clock::now() - std::chrono::milliseconds(1);
    for (std::map<frame_result*, pending_join>::iterator pending = pending_joins_.begin();
         pending != pending_joins_.end(); ++pending) {
        if (pending->second.cleaning_after_ack_timeout) {
            pending->second.next_retry = past;
        } else if (pending->second.awaiting_ack) {
            pending->second.deadline = past;
        }
    }
    for (std::map<std::string, pending_join_ack>::iterator ack = pending_join_acks_.begin();
         ack != pending_join_acks_.end(); ++ack) {
        ack->second.deadline = past;
    }
}

void sdk_lobby::expire_join_cleanup_for_test() {
    const std::chrono::steady_clock::time_point past =
        std::chrono::steady_clock::now() - std::chrono::milliseconds(1);
    for (std::map<frame_result*, pending_join>::iterator pending = pending_joins_.begin();
         pending != pending_joins_.end(); ++pending) {
        if (pending->second.cleaning_after_ack_timeout) {
            pending->second.deadline = past;
        }
    }
    for (std::map<std::string, pending_join>::iterator pending =
             quarantined_join_cleanups_.begin();
         pending != quarantined_join_cleanups_.end(); ++pending) {
        pending->second.deadline = past;
        pending->second.next_retry = past;
    }
}

void sdk_lobby::expire_publication_retries_for_test() {
    const std::chrono::steady_clock::time_point past =
        std::chrono::steady_clock::now() - std::chrono::milliseconds(1);
    for (std::map<publication_key, pending_publication>::iterator pending =
             pending_publications_.begin();
         pending != pending_publications_.end(); ++pending) {
        pending->second.next_retry = past;
    }
}

void sdk_lobby::close_hosted_lobby(lobby& entry, bool permit_migration) {
    lobby_infos candidate = entry.infos;
    ++candidate.revision;
    std::string heir =
        permit_migration && entry.infos.allow_host_migration
            ? elect_owner(entry.infos.members, settings_.product_user_id())
            : std::string();
    if (!heir.empty()) {
        candidate.owner_id = heir;
        for (std::size_t i = 0; i < candidate.members.size(); i++) {
            if (candidate.members[i].user_id == settings_.product_user_id()) {
                candidate.members.erase(candidate.members.begin() + i);
                break;
            }
        }
        candidate.available_slots = open_slots_of(candidate);
        // Internal cleanup paths have no caller to retry a rejected handoff. If the bounded
        // publication outbox cannot retain every failed recipient, close the lobby instead of
        // creating a successor that might never learn it owns the lobby.
        if (!can_retain_snapshot_for_members(candidate, std::string())) {
            heir.clear();
            candidate = entry.infos;
            ++candidate.revision;
        }
    }
    entry.infos = candidate;
    if (heir.empty()) {
        // No one to hand it to: the lobby closes for everyone.
        lobby_destroy notice;
        notice.lobby_id = entry.infos.lobby_id;
        notice.incarnation = entry.infos.incarnation;
        notice.revision = entry.infos.revision;
        notice.reason = static_cast<i32>(EOS_ELobbyMemberStatus::EOS_LMS_CLOSED);
        refresh_cached_join_verdicts(entry, true);
        std::map<join_cache_key, provisional_join>::iterator provisional =
            provisional_joins_.begin();
        while (provisional != provisional_joins_.end()) {
            if (provisional->second.lobby_id == entry.infos.lobby_id &&
                provisional->second.incarnation == entry.infos.incarnation) {
                provisional_joins_.erase(provisional++);
            } else {
                ++provisional;
            }
        }
        byte_writer writer;
        serialize(writer, notice);
        broadcast_to_members(entry, message_type::lobby_destroy, writer, std::string());
        return;
    }
    // Migrate: name the heir, drop ourselves, and broadcast the new state as the outgoing owner --
    // recipients accept it because we are still the owner they know, and the heir becomes the host.
    refresh_cached_join_verdicts(entry, false);
    broadcast_lobby(entry);
}

bool sdk_lobby::deliver_id(callback_type_id type, std::size_t info_size,
                           completion_delegate delegate, void* client_data, EOS_EResult code,
                           const std::string& lobby_id) {
    if (delegate == 0) {
        return false;
    }
    std::unique_ptr<frame_result> result(new frame_result());
    void* payload = result->create_callback(type, info_size, delegate);
    common_completion_prefix* prefix = static_cast<common_completion_prefix*>(payload);
    prefix->result_code = code;
    prefix->client_data = client_data;
    // Every id-bearing lobby callback puts the LobbyId right after the common prefix.
    char** id_field = reinterpret_cast<char**>(static_cast<char*>(payload) +
                                               sizeof(common_completion_prefix));
    *id_field = const_cast<char*>(duplicate(lobby_id));
    result->set_done(true);
    return callbacks_.add_callback(this, std::move(result));
}

// A completion that carries only the common prefix and no LobbyId -- the LobbySearch Find callback,
// whose struct has no id field. Writing an id past its two fields would overflow it.
void sdk_lobby::deliver_result(callback_type_id type, std::size_t info_size,
                               completion_delegate delegate, void* client_data, EOS_EResult code) {
    if (delegate == 0) {
        return;
    }
    std::unique_ptr<frame_result> result(new frame_result());
    void* payload = result->create_callback(type, info_size, delegate);
    common_completion_prefix* prefix = static_cast<common_completion_prefix*>(payload);
    prefix->result_code = code;
    prefix->client_data = client_data;
    result->set_done(true);
    callbacks_.add_callback(this, std::move(result));
}

// --- Lobby lifecycle ---

void sdk_lobby::create_lobby(const EOS_Lobby_CreateLobbyOptions* options, void* client_data,
                             EOS_Lobby_OnCreateLobbyCallback delegate) {
    if (delegate == 0) {
        return;
    }
    if (options != 0 &&
        !version_ok(options->ApiVersion, EOS_LOBBY_CREATELOBBY_API_LATEST)) {
        deliver_id(cb_create, sizeof(EOS_Lobby_CreateLobbyCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_IncompatibleVersion, std::string());
        return;
    }
    if (options != 0 && options->ApiVersion >= createlobby_with_rtc_room &&
        !lobby_local_rtc_options_version_ok(options->LocalRTCOptions)) {
        deliver_id(cb_create, sizeof(EOS_Lobby_CreateLobbyCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_IncompatibleVersion, std::string());
        return;
    }
    if (options == 0 || !is_local_user(options->LocalUserId) ||
        options->MaxLobbyMembers == 0 ||
        options->MaxLobbyMembers > EOS_LOBBY_MAX_LOBBY_MEMBERS ||
        options->PermissionLevel < EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED ||
        options->PermissionLevel > EOS_ELobbyPermissionLevel::EOS_LPL_INVITEONLY) {
        deliver_id(cb_create, sizeof(EOS_Lobby_CreateLobbyCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_InvalidParameters, std::string());
        return;
    }
    // Every field past the first four is read only once the caller's version says it is there. The
    // fallbacks are what the SDK did before each field existed, so an older game gets the behavior
    // its own SDK would have given it.
    const i32 version = options->ApiVersion;
    const char* requested_id =
        (version >= createlobby_with_lobby_id) ? options->LobbyId : 0;

    std::string lobby_id = (requested_id != 0) ? requested_id : generate_lobby_id();
    if (!bounded_nonempty_string(lobby_id, max_wire_lobby_id_length) ||
        (requested_id != 0 &&
         lobby_id.size() < EOS_LOBBY_MIN_LOBBYIDOVERRIDE_LENGTH)) {
        deliver_id(cb_create, sizeof(EOS_Lobby_CreateLobbyCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   requested_id != 0 ? EOS_EResult::EOS_InvalidParameters
                                     : EOS_EResult::EOS_UnexpectedError,
                   std::string());
        return;
    }
    if (find_lobby(lobby_id) != 0) {
        deliver_id(cb_create, sizeof(EOS_Lobby_CreateLobbyCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_Lobby_PresenceLobbyExists, lobby_id);
        return;
    }

    lobby created;
    created.local_user = options->LocalUserId->id_str;
    created.local_state = lobby::hosting;
    created.local_membership_epoch = allocate_membership_epoch();
    created.infos.lobby_id = lobby_id;
    created.infos.incarnation = generate_lobby_incarnation();
    if (created.infos.incarnation == 0) {
        deliver_id(cb_create, sizeof(EOS_Lobby_CreateLobbyCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_UnexpectedError, std::string());
        return;
    }
    created.infos.revision = 1;
    created.host_tenure_start_revision = created.infos.revision;
    created.infos.owner_id = created.local_user;
    const char* bucket =
        (version >= createlobby_with_bucket_id) ? options->BucketId : 0;
    created.infos.bucket_id = (bucket != 0) ? bucket : std::string();
    if (created.infos.bucket_id.size() > max_wire_bucket_length) {
        deliver_id(cb_create, sizeof(EOS_Lobby_CreateLobbyCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_InvalidParameters, std::string());
        return;
    }
    created.infos.permission_level = static_cast<i32>(options->PermissionLevel);
    created.infos.max_members = options->MaxLobbyMembers;
    // Invites were allowed before a game could say otherwise, and migration was not something a
    // game could turn off, so an older struct means both stay on.
    created.infos.allow_invites = (version < createlobby_with_allow_invites) ||
                                  (options->bAllowInvites == EOS_TRUE);
    created.infos.allow_host_migration =
        (version < createlobby_with_disable_host_migration) ||
        (options->bDisableHostMigration != EOS_TRUE);
    // RTC rooms and join-by-id did not exist at all before their fields did, so an older struct
    // means off.
    created.infos.allow_join_by_id = (version >= createlobby_with_join_by_id) &&
                                     (options->bEnableJoinById == EOS_TRUE);
    created.infos.rtc_enabled = (version >= createlobby_with_rtc_room) &&
                                (options->bEnableRTCRoom == EOS_TRUE);
    created.infos.presence_enabled = (version >= createlobby_with_presence) &&
                                     (options->bPresenceEnabled == EOS_TRUE);
    lobby_member owner;
    owner.user_id = created.local_user;
    owner.revision = created.infos.revision;
    created.infos.members.push_back(owner); // the host is the first member
    created.infos.available_slots = open_slots_of(created.infos);
    if (!deliver_id(cb_create, sizeof(EOS_Lobby_CreateLobbyCallbackInfo),
                    reinterpret_cast<completion_delegate>(delegate), client_data,
                    EOS_EResult::EOS_Success, lobby_id)) {
        return;
    }
    lobbies_[lobby_id] = created;
}

void sdk_lobby::destroy_lobby(const EOS_Lobby_DestroyLobbyOptions* options, void* client_data,
                              EOS_Lobby_OnDestroyLobbyCallback delegate) {
    if (delegate == 0) {
        return;
    }
    if (options != 0 &&
        !version_ok(options->ApiVersion, EOS_LOBBY_DESTROYLOBBY_API_LATEST)) {
        deliver_id(cb_destroy, sizeof(EOS_Lobby_DestroyLobbyCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_IncompatibleVersion, std::string());
        return;
    }
    if (options == 0 || options->LobbyId == 0 || !is_local_user(options->LocalUserId)) {
        deliver_id(cb_destroy, sizeof(EOS_Lobby_DestroyLobbyCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_InvalidParameters, std::string());
        return;
    }
    const std::string lobby_id = options->LobbyId;
    lobby* entry = find_lobby(lobby_id);
    if (entry == 0 || !is_game_visible(*entry)) {
        deliver_id(cb_destroy, sizeof(EOS_Lobby_DestroyLobbyCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_NotFound, lobby_id);
        return;
    }
    // Only the owner may destroy a lobby. A joined member must use LeaveLobby; do not translate a
    // mistaken destroy into a leave because the caller needs the ownership error and its membership
    // must remain intact.
    if (entry->local_state == lobby::hosting) {
        if (!deliver_id(cb_destroy, sizeof(EOS_Lobby_DestroyLobbyCallbackInfo),
                        reinterpret_cast<completion_delegate>(delegate), client_data,
                        EOS_EResult::EOS_Success, lobby_id)) {
            return;
        }
        // Destroy is an explicit terminal operation. Host migration applies only when the owner
        // leaves or disconnects; otherwise DestroyLobby would silently keep the lobby alive.
        close_hosted_lobby(*entry, false);
        lobbies_.erase(lobby_id);
        return;
    }
    deliver_id(cb_destroy, sizeof(EOS_Lobby_DestroyLobbyCallbackInfo),
               reinterpret_cast<completion_delegate>(delegate), client_data,
               EOS_EResult::EOS_Lobby_NotOwner, lobby_id);
}

void sdk_lobby::leave_lobby(const EOS_Lobby_LeaveLobbyOptions* options, void* client_data,
                            EOS_Lobby_OnLeaveLobbyCallback delegate) {
    if (delegate == 0) {
        return;
    }
    if (options != 0 &&
        !version_ok(options->ApiVersion, EOS_LOBBY_LEAVELOBBY_API_LATEST)) {
        deliver_id(cb_leave, sizeof(EOS_Lobby_LeaveLobbyCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_IncompatibleVersion, std::string());
        return;
    }
    if (options == 0 || options->LobbyId == 0 || !is_local_user(options->LocalUserId)) {
        deliver_id(cb_leave, sizeof(EOS_Lobby_LeaveLobbyCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_InvalidParameters, std::string());
        return;
    }
    const std::string lobby_id = options->LobbyId;
    lobby* entry = find_lobby(lobby_id);
    if (entry == 0 || !is_game_visible(*entry)) {
        deliver_id(cb_leave, sizeof(EOS_Lobby_LeaveLobbyCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_NotFound, lobby_id);
        return;
    }
    if (entry->local_state == lobby::hosting) {
        if (has_provisional_join(*entry)) {
            // A graceful handoff cannot transfer the host-local admission token safely. Wait for
            // the request-bound ACK or bounded lease expiry; explicit Destroy remains terminal.
            deliver_id(cb_leave, sizeof(EOS_Lobby_LeaveLobbyCallbackInfo),
                       reinterpret_cast<completion_delegate>(delegate), client_data,
                       EOS_EResult::EOS_AlreadyPending, lobby_id);
            return;
        }
        const std::string heir = entry->infos.allow_host_migration
                                     ? elect_owner(entry->infos.members,
                                                   settings_.product_user_id())
                                     : std::string();
        const bool sole_owner =
            entry->infos.members.size() == 1 &&
            entry->infos.owner_id == settings_.product_user_id() &&
            entry->infos.members[0].user_id == settings_.product_user_id();
        if (!heir.empty()) {
            lobby_infos handoff = entry->infos;
            ++handoff.revision;
            handoff.owner_id = heir;
            for (std::size_t i = 0; i < handoff.members.size(); ++i) {
                if (handoff.members[i].user_id == settings_.product_user_id()) {
                    handoff.members.erase(handoff.members.begin() + i);
                    break;
                }
            }
            handoff.available_slots = open_slots_of(handoff);
            if (!can_retain_snapshot_for_members(handoff, std::string())) {
                deliver_id(cb_leave, sizeof(EOS_Lobby_LeaveLobbyCallbackInfo),
                           reinterpret_cast<completion_delegate>(delegate), client_data,
                           EOS_EResult::EOS_TooManyRequests, lobby_id);
                return;
            }
        }
        if (!deliver_id(cb_leave, sizeof(EOS_Lobby_LeaveLobbyCallbackInfo),
                        reinterpret_cast<completion_delegate>(delegate), client_data,
                        EOS_EResult::EOS_Success, lobby_id)) {
            return;
        }
        const std::string corr = global_tracer().pending_corr();
        close_hosted_lobby(*entry, true);
        const std::size_t erased = lobbies_.erase(lobby_id);
        // A sole owner leaving without an heir is equivalent to terminal removal, but that fact is
        // useful as evidence only after both the network close and authoritative local erase have
        // committed. Bind the redacted signal to the enclosing Leave operation; never emit it for
        // a migration handoff or from an uncorrelated internal call.
        if (sole_owner && heir.empty() && erased == 1 && !corr.empty()) {
            std::vector<trace_field> fields;
            fields.push_back(make_field(
                field_id::lobby, tv_label(global_tracer().label(label_kind::lobby, lobby_id))));
            fields.push_back(make_field(field_id::reason, tv_enum("sole_owner_leave")));
            global_tracer().record_net("lobby_terminal", fields, false, corr);
        }
        return;
    }
    begin_remote_leave(*entry, cb_leave, sizeof(EOS_Lobby_LeaveLobbyCallbackInfo),
                       reinterpret_cast<completion_delegate>(delegate), client_data);
}

EOS_EResult sdk_lobby::update_lobby_modification(
    const EOS_Lobby_UpdateLobbyModificationOptions* options, EOS_HLobbyModification* out) {
    if (out == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    *out = 0;
    if (options == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (!version_ok(options->ApiVersion, EOS_LOBBY_UPDATELOBBYMODIFICATION_API_LATEST)) {
        return EOS_EResult::EOS_IncompatibleVersion;
    }
    if (options->LobbyId == 0 || !is_local_user(options->LocalUserId)) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    lobby* entry = find_lobby(options->LobbyId);
    if (entry == 0 || !is_game_visible(*entry)) {
        return EOS_EResult::EOS_NotFound;
    }
    std::unique_ptr<modification_object> object(new modification_object());
    object->lobby_id = options->LobbyId;
    object->local_user = options->LocalUserId->id_str;
    object->creating = false;
    object->local_membership_epoch = entry->local_membership_epoch;
    object->infos = entry->infos;
    *out = reinterpret_cast<EOS_HLobbyModification>(modifications_.add(std::move(object)));
    return EOS_EResult::EOS_Success;
}

void sdk_lobby::update_lobby(const EOS_Lobby_UpdateLobbyOptions* options, void* client_data,
                             EOS_Lobby_OnUpdateLobbyCallback delegate) {
    if (delegate == 0) {
        return;
    }
    if (options != 0 &&
        !version_ok(options->ApiVersion, EOS_LOBBY_UPDATELOBBY_API_LATEST)) {
        deliver_id(cb_update, sizeof(EOS_Lobby_UpdateLobbyCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_IncompatibleVersion, std::string());
        return;
    }
    modification_object* object =
        (options != 0) ? modifications_.find(options->LobbyModificationHandle) : 0;
    if (object == 0) {
        deliver_id(cb_update, sizeof(EOS_Lobby_UpdateLobbyCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_InvalidParameters, std::string());
        return;
    }
    lobby* entry = find_lobby(object->lobby_id);
    if (entry == 0 || !is_game_visible(*entry)) {
        deliver_id(cb_update, sizeof(EOS_Lobby_UpdateLobbyCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_NotFound, object->lobby_id);
        return;
    }
    if (object->local_membership_epoch == 0 ||
        object->local_membership_epoch != entry->local_membership_epoch) {
        deliver_id(cb_update, sizeof(EOS_Lobby_UpdateLobbyCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_NotFound, object->lobby_id);
        return;
    }
    // Only the host may change lobby-wide settings; anyone may change their own member attributes.
    // A modification handle can outlive the snapshot from which it was created, so ownership and
    // validation are evaluated against current state plus this handle's explicit deltas.
    const bool is_owner = entry->infos.owner_id == settings_.product_user_id();
    const bool has_lobby_wide_delta =
        object->bucket_id_dirty || object->permission_level_dirty ||
        object->max_members_dirty || object->allow_invites_dirty ||
        !object->lobby_set.empty() || !object->lobby_deleted.empty();
    if (object->local_user != settings_.product_user_id()) {
        deliver_id(cb_update, sizeof(EOS_Lobby_UpdateLobbyCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_InvalidParameters, object->lobby_id);
        return;
    }
    if (!is_owner && has_lobby_wide_delta) {
        deliver_id(cb_update, sizeof(EOS_Lobby_UpdateLobbyCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_Lobby_NotOwner, object->lobby_id);
        return;
    }
    for (std::map<frame_result*, pending_mutation>::const_iterator pending =
             pending_mutations_.begin();
         pending != pending_mutations_.end(); ++pending) {
        if (!pending->first->done() && pending->second.kind == pending_mutation::updating &&
            pending->second.lobby_id == entry->infos.lobby_id &&
            pending->second.local_membership_epoch == entry->local_membership_epoch) {
            // Public/private visibility changes are one ordered member record. Serializing local
            // proposals prevents an older PUBLIC write from overtaking a newer PRIVATE move at
            // the authority. Keep the guard after promotion too: an old remote response must not
            // overwrite a newer synchronous owner edit.
            deliver_id(cb_update, sizeof(EOS_Lobby_UpdateLobbyCallbackInfo),
                       reinterpret_cast<completion_delegate>(delegate), client_data,
                       EOS_EResult::EOS_AlreadyPending, object->lobby_id);
            return;
        }
    }

    const u32 effective_max_members =
        object->max_members_dirty ? object->infos.max_members : entry->infos.max_members;
    std::vector<session_attribute> effective_public_lobby_attributes = entry->infos.attributes;
    std::vector<session_attribute> effective_private_lobby_attributes =
        entry->private_lobby_attributes;
    apply_attribute_deltas(effective_public_lobby_attributes,
                           effective_private_lobby_attributes, object->lobby_set,
                           object->lobby_deleted);
    lobby_member* self = find_member(entry->infos, settings_.product_user_id());
    std::vector<session_attribute> effective_public_member_attributes;
    std::vector<session_attribute> effective_private_member_attributes =
        entry->private_member_attributes;
    if (self != 0) {
        effective_public_member_attributes = self->attributes;
        // Private-only updates do not advance the authority's public member revision, so several
        // can legitimately be in flight at once. Reserve their projected keys before admitting a
        // new update; otherwise 65 stale handles could each pass a 64-key check and all commit.
        std::vector<const pending_mutation*> earlier_private_updates;
        for (std::map<frame_result*, pending_mutation>::const_iterator pending =
                 pending_mutations_.begin();
             pending != pending_mutations_.end(); ++pending) {
            if (!pending->first->done() && pending->second.kind == pending_mutation::updating &&
                pending->second.lobby_id == entry->infos.lobby_id &&
                pending->second.local_membership_epoch == entry->local_membership_epoch) {
                earlier_private_updates.push_back(&pending->second);
            }
        }
        std::sort(earlier_private_updates.begin(), earlier_private_updates.end(),
                  [](const pending_mutation* left, const pending_mutation* right) {
                      return left->request_id < right->request_id;
        });
        for (std::size_t i = 0; i < earlier_private_updates.size(); ++i) {
            // Reserve the union of in-flight additions in either visibility store. Do not credit
            // another request's uncommitted deletes: that request can fail or arrive later while
            // this one succeeds independently.
            for (std::size_t s = 0;
                 s < earlier_private_updates[i]->projected_member_set.size(); ++s) {
                const session_attribute& reserved =
                    earlier_private_updates[i]->projected_member_set[s];
                if (is_public_attribute(reserved)) {
                    remove_attribute(effective_private_member_attributes, reserved.key);
                    upsert_attribute(effective_public_member_attributes, reserved);
                } else {
                    remove_attribute(effective_public_member_attributes, reserved.key);
                    upsert_attribute(effective_private_member_attributes, reserved);
                }
            }
        }
        apply_attribute_deltas(effective_public_member_attributes,
                               effective_private_member_attributes, object->member_set,
                               object->member_deleted);
    }
    const std::string& effective_bucket_id =
        object->bucket_id_dirty ? object->infos.bucket_id : entry->infos.bucket_id;
    const i32 effective_permission_level = object->permission_level_dirty
                                               ? object->infos.permission_level
                                               : entry->infos.permission_level;
    if (effective_bucket_id.size() > max_wire_bucket_length ||
        effective_permission_level <
            static_cast<i32>(EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED) ||
        effective_permission_level >
            static_cast<i32>(EOS_ELobbyPermissionLevel::EOS_LPL_INVITEONLY) ||
        effective_max_members == 0 ||
        effective_max_members > EOS_LOBBY_MAX_LOBBY_MEMBERS ||
        effective_max_members < entry->infos.members.size() ||
        combined_attribute_count(effective_public_lobby_attributes,
                                 effective_private_lobby_attributes) >
            EOS_LOBBYMODIFICATION_MAX_ATTRIBUTES ||
        combined_attribute_count(effective_public_member_attributes,
                                 effective_private_member_attributes) >
            EOS_LOBBYMODIFICATION_MAX_ATTRIBUTES ||
        string_value_bytes(effective_public_lobby_attributes) +
                string_value_bytes(effective_private_lobby_attributes) >
            max_lobby_value_bytes ||
        string_value_bytes(effective_public_member_attributes) +
                string_value_bytes(effective_private_member_attributes) >
            max_member_value_bytes) {
        deliver_id(cb_update, sizeof(EOS_Lobby_UpdateLobbyCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_InvalidParameters, object->lobby_id);
        return;
    }

    if (is_owner) {
        // Prepare the next snapshot without exposing it. A full callback queue rejects the whole
        // operation, including its revision change and member/lobby attributes.
        lobby candidate = *entry;
        if (object->bucket_id_dirty) {
            candidate.infos.bucket_id = object->infos.bucket_id;
        }
        if (object->permission_level_dirty) {
            candidate.infos.permission_level = object->infos.permission_level;
        }
        if (object->max_members_dirty) {
            candidate.infos.max_members = object->infos.max_members;
        }
        if (object->allow_invites_dirty) {
            candidate.infos.allow_invites = object->infos.allow_invites;
        }
        candidate.infos.attributes = effective_public_lobby_attributes;
        candidate.private_lobby_attributes = effective_private_lobby_attributes;
        lobby_member* candidate_self =
            find_member(candidate.infos, settings_.product_user_id());
        if (candidate_self != 0) {
            candidate_self->attributes = effective_public_member_attributes;
            candidate.private_member_attributes = effective_private_member_attributes;
        }
        candidate.infos.available_slots = open_slots_of(candidate.infos);
        ++candidate.infos.revision;
        if (candidate_self != 0) {
            candidate_self->revision = candidate.infos.revision;
        }
        if (!deliver_id(cb_update, sizeof(EOS_Lobby_UpdateLobbyCallbackInfo),
                        reinterpret_cast<completion_delegate>(delegate), client_data,
                        EOS_EResult::EOS_Success, candidate.infos.lobby_id)) {
            return;
        }
        *entry = candidate;
        broadcast_lobby(*entry);
        // The authoritative local snapshot changed synchronously once the success completion was
        // admitted. Genuine EOS also queues one local LobbyUpdateReceived for this owner update;
        // RoR2 uses it to re-read the retained details handle on a later Tick.
        fire_lobby_update(callbacks_, this, entry->infos.lobby_id);
    } else if (self == 0 || self->revision == 0) {
        deliver_id(cb_update, sizeof(EOS_Lobby_UpdateLobbyCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_NotFound, entry->infos.lobby_id);
    } else {
        // A member's own change goes to the host, which is the source of truth and rebroadcasts.
        // Keep our installed snapshot unchanged until that authenticated echo arrives. Otherwise
        // the diff sees the optimistic copy as already current and suppresses the member-update
        // notification the caller is waiting for.
        lobby_member_update update;
        update.request_id = allocate_request_id();
        update.lobby_id = entry->infos.lobby_id;
        update.incarnation = entry->infos.incarnation;
        update.expected_lobby_revision = entry->infos.revision;
        update.member = *self;
        // The host receives a complete replacement of this member's public record. Private deltas
        // remain local and are committed only after the authenticated success response below.
        update.member.attributes = public_attributes(effective_public_member_attributes);
        byte_writer writer;
        serialize(writer, update);

        std::unique_ptr<frame_result> result(new frame_result());
        void* payload = result->create_callback(
            cb_update, sizeof(EOS_Lobby_UpdateLobbyCallbackInfo),
            reinterpret_cast<completion_delegate>(delegate));
        common_completion_prefix* prefix = static_cast<common_completion_prefix*>(payload);
        prefix->client_data = client_data;
        char** id_field = reinterpret_cast<char**>(static_cast<char*>(payload) +
                                                   sizeof(common_completion_prefix));
        *id_field = const_cast<char*>(duplicate(entry->infos.lobby_id));

        pending_mutation pending;
        pending.kind = pending_mutation::updating;
        pending.request_id = update.request_id;
        pending.local_membership_epoch = entry->local_membership_epoch;
        pending.lobby_id = update.lobby_id;
        pending.target_authority = entry->infos.owner_id;
        pending.request_type = message_type::lobby_member_update;
        pending.request_payload = writer.data();
        pending.projected_member_set = object->member_set;
        pending.projected_member_deleted = object->member_deleted;
        for (std::size_t i = 0; i < object->member_deleted.size(); ++i) {
            pending.private_member_deleted.push_back(object->member_deleted[i]);
        }
        for (std::size_t i = 0; i < object->member_set.size(); ++i) {
            if (is_public_attribute(object->member_set[i])) {
                pending.private_member_deleted.push_back(object->member_set[i].key);
            } else {
                upsert_attribute(pending.private_member_set, object->member_set[i]);
            }
        }
        const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
        pending.next_retry = now;
        pending.deadline = now + mutation_timeout;
        frame_result* const pending_result = result.get();
        pending_mutations_[pending_result] = pending;
        if (!callbacks_.add_callback(this, std::move(result))) {
            return;
        }
        std::map<frame_result*, pending_mutation>::iterator retained =
            pending_mutations_.find(pending_result);
        if (retained != pending_mutations_.end()) {
            send_pending_mutation(retained->second);
        }
    }
}

void sdk_lobby::promote_member(const EOS_Lobby_PromoteMemberOptions* options, void* client_data,
                               EOS_Lobby_OnPromoteMemberCallback delegate) {
    if (delegate == 0) {
        return;
    }
    if (options != 0 &&
        !version_ok(options->ApiVersion, EOS_LOBBY_PROMOTEMEMBER_API_LATEST)) {
        deliver_id(cb_promote, sizeof(EOS_Lobby_PromoteMemberCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_IncompatibleVersion, std::string());
        return;
    }
    if (options == 0 || options->LobbyId == 0 || !is_local_user(options->LocalUserId) ||
        !id_registry::instance().owns_product_user_id(options->TargetUserId)) {
        deliver_id(cb_promote, sizeof(EOS_Lobby_PromoteMemberCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_InvalidParameters, std::string());
        return;
    }
    const std::string lobby_id = options->LobbyId;
    lobby* entry = find_lobby(lobby_id);
    if (entry == 0 || !is_game_visible(*entry)) {
        deliver_id(cb_promote, sizeof(EOS_Lobby_PromoteMemberCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_NotFound, lobby_id);
        return;
    }
    if (entry->local_state != lobby::hosting) {
        deliver_id(cb_promote, sizeof(EOS_Lobby_PromoteMemberCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_Lobby_NotOwner, lobby_id);
        return;
    }
    const std::string target = options->TargetUserId->id_str;
    if (target == settings_.product_user_id()) {
        // Promoting the current owner cannot change ownership. Treat it as an invalid request
        // instead of converting our local state to joined and leaving the lobby with no host.
        deliver_id(cb_promote, sizeof(EOS_Lobby_PromoteMemberCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_InvalidParameters, lobby_id);
        return;
    }
    if (find_member(entry->infos, target) == 0) {
        deliver_id(cb_promote, sizeof(EOS_Lobby_PromoteMemberCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_NotFound, lobby_id);
        return;
    }
    if (has_provisional_join(*entry)) {
        deliver_id(cb_promote, sizeof(EOS_Lobby_PromoteMemberCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_AlreadyPending, lobby_id);
        return;
    }
    lobby_infos promoted = entry->infos;
    promoted.owner_id = target;
    ++promoted.revision;
    if (!can_retain_snapshot_for_members(promoted, std::string())) {
        deliver_id(cb_promote, sizeof(EOS_Lobby_PromoteMemberCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_TooManyRequests, lobby_id);
        return;
    }
    if (!deliver_id(cb_promote, sizeof(EOS_Lobby_PromoteMemberCallbackInfo),
                    reinterpret_cast<completion_delegate>(delegate), client_data,
                    EOS_EResult::EOS_Success, lobby_id)) {
        return;
    }
    // The former host stays a member; the lobby simply has a new owner, which we no longer are.
    entry->infos.owner_id = target;
    ++entry->infos.revision;
    entry->local_state = lobby::joined;
    refresh_cached_join_verdicts(*entry, false);
    broadcast_lobby(*entry);
    fire_member_status(callbacks_, this, lobby_id, target, EOS_ELobbyMemberStatus::EOS_LMS_PROMOTED);
    fire_lobby_update(callbacks_, this, lobby_id);
}

void sdk_lobby::kick_member(const EOS_Lobby_KickMemberOptions* options, void* client_data,
                            EOS_Lobby_OnKickMemberCallback delegate) {
    if (delegate == 0) {
        return;
    }
    if (options != 0 &&
        !version_ok(options->ApiVersion, EOS_LOBBY_KICKMEMBER_API_LATEST)) {
        deliver_id(cb_kick, sizeof(EOS_Lobby_KickMemberCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_IncompatibleVersion, std::string());
        return;
    }
    if (options == 0 || options->LobbyId == 0 || !is_local_user(options->LocalUserId) ||
        !id_registry::instance().owns_product_user_id(options->TargetUserId)) {
        deliver_id(cb_kick, sizeof(EOS_Lobby_KickMemberCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_InvalidParameters, std::string());
        return;
    }
    const std::string lobby_id = options->LobbyId;
    lobby* entry = find_lobby(lobby_id);
    if (entry == 0 || entry->local_state != lobby::hosting) {
        deliver_id(cb_kick, sizeof(EOS_Lobby_KickMemberCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   (entry == 0 || !is_game_visible(*entry))
                       ? EOS_EResult::EOS_NotFound
                       : EOS_EResult::EOS_Lobby_NotOwner,
                   lobby_id);
        return;
    }
    const std::string target = options->TargetUserId->id_str;
    if (target == entry->infos.owner_id || find_member(entry->infos, target) == 0) {
        deliver_id(cb_kick, sizeof(EOS_Lobby_KickMemberCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_InvalidParameters, lobby_id);
        return;
    }
    if (!deliver_id(cb_kick, sizeof(EOS_Lobby_KickMemberCallbackInfo),
                    reinterpret_cast<completion_delegate>(delegate), client_data,
                    EOS_EResult::EOS_Success, lobby_id)) {
        return;
    }
    for (std::size_t i = 0; i < entry->infos.members.size(); i++) {
        if (entry->infos.members[i].user_id == target) {
            entry->infos.members.erase(entry->infos.members.begin() + i);
            break;
        }
    }
    entry->infos.available_slots = open_slots_of(entry->infos);
    ++entry->infos.revision;
    erase_provisional_join(target, lobby_id, entry->infos.incarnation);
    refresh_cached_join_verdicts(*entry, false);
    // Tell the kicked player it is out, then bring the rest up to date.
    lobby_destroy gone;
    gone.lobby_id = lobby_id;
    gone.incarnation = entry->infos.incarnation;
    gone.revision = entry->infos.revision;
    gone.reason = static_cast<i32>(EOS_ELobbyMemberStatus::EOS_LMS_KICKED);
    byte_writer writer;
    serialize(writer, gone);
    publish_to(target, message_type::lobby_destroy, writer,
               gone.lobby_id, gone.incarnation, gone.revision);
    broadcast_lobby(*entry);
    fire_member_status(callbacks_, this, lobby_id, target, EOS_ELobbyMemberStatus::EOS_LMS_KICKED);
    fire_lobby_update(callbacks_, this, lobby_id);
}

EOS_EResult sdk_lobby::get_rtc_room_name(const EOS_Lobby_GetRTCRoomNameOptions* options,
                                         char* out_buffer, u32* inout_buffer_length) const {
    if (inout_buffer_length == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (options == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (!version_ok(options->ApiVersion, EOS_LOBBY_GETRTCROOMNAME_API_LATEST)) {
        return EOS_EResult::EOS_IncompatibleVersion;
    }
    if (options->LobbyId == 0 || !is_local_user(options->LocalUserId)) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    const lobby* entry = find_lobby(options->LobbyId);
    if (entry == 0 || !is_game_visible(*entry)) {
        return EOS_EResult::EOS_NotFound;
    }
    if (!entry->infos.rtc_enabled) {
        return EOS_EResult::EOS_Disabled;
    }
    // The room name is the lobby id with a fixed prefix; the voice room itself is not carried.
    const std::string name = std::string("rtc:") + entry->infos.lobby_id;
    const u32 needed = static_cast<u32>(name.size()) + 1;
    if (out_buffer == 0 || *inout_buffer_length < needed) {
        *inout_buffer_length = needed;
        return EOS_EResult::EOS_LimitExceeded;
    }
    std::memcpy(out_buffer, name.c_str(), name.size() + 1);
    *inout_buffer_length = needed;
    return EOS_EResult::EOS_Success;
}

EOS_EResult sdk_lobby::is_rtc_room_connected(
    const EOS_Lobby_IsRTCRoomConnectedOptions* options, EOS_Bool* out_is_connected) const {
    if (out_is_connected != 0) {
        *out_is_connected = EOS_FALSE;
    }
    if (options == 0 || out_is_connected == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (!version_ok(options->ApiVersion, EOS_LOBBY_ISRTCROOMCONNECTED_API_LATEST)) {
        return EOS_EResult::EOS_IncompatibleVersion;
    }
    if (options->LobbyId == 0 || !is_local_user(options->LocalUserId)) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    const lobby* entry = find_lobby(options->LobbyId);
    if (entry == 0 || !is_game_visible(*entry)) {
        return EOS_EResult::EOS_NotFound;
    }
    if (!entry->infos.rtc_enabled) {
        return EOS_EResult::EOS_Disabled;
    }
    return EOS_EResult::EOS_Success; // voice rooms are not carried, so the output remains false
}

// --- network ---

bool sdk_lobby::on_network_message(const net_envelope& message) {
    if (message.source_id.empty() || message.source_id == settings_.product_user_id()) {
        return true;
    }

    const message_type type = static_cast<message_type>(message.type_tag);
    if (type != message_type::peer_connected && type != message_type::peer_disconnected &&
        message.game_id != settings_.product_id()) {
        return true;
    }

    struct message_handler {
        message_type type;
        bool (sdk_lobby::*handle)(const net_envelope& message);
    };
    static const message_handler handlers[] = {
        {message_type::peer_connected, &sdk_lobby::on_peer_connected},
        {message_type::peer_disconnected, &sdk_lobby::on_peer_disconnected},
        {message_type::lobby_search, &sdk_lobby::on_lobby_search},
        {message_type::lobby_search_response, &sdk_lobby::on_lobby_search_response},
        {message_type::lobby_join_request, &sdk_lobby::on_lobby_join_request},
        {message_type::lobby_join_probe_request, &sdk_lobby::on_lobby_join_probe_request},
        {message_type::lobby_join_probe_response, &sdk_lobby::on_lobby_join_probe_response},
        {message_type::lobby_join_response, &sdk_lobby::on_lobby_join_response},
        {message_type::lobby_join_ack, &sdk_lobby::on_lobby_join_ack},
        {message_type::lobby_join_ack_response, &sdk_lobby::on_lobby_join_ack_response},
        {message_type::lobby_infos, &sdk_lobby::on_lobby_infos},
        {message_type::lobby_leave, &sdk_lobby::on_lobby_leave},
        {message_type::lobby_member_update, &sdk_lobby::on_lobby_member_update},
        {message_type::lobby_leave_response, &sdk_lobby::on_lobby_mutation_response},
        {message_type::lobby_member_update_response, &sdk_lobby::on_lobby_mutation_response},
        {message_type::lobby_destroy, &sdk_lobby::on_lobby_destroy}
    };
    for (const message_handler& handler : handlers) {
        if (handler.type == type) {
            return (this->*handler.handle)(message);
        }
    }
    return false;
}

bool sdk_lobby::on_peer_connected(const net_envelope& message) {
    // A connection lifecycle boundary starts a new authenticated generation. Never carry an
    // authoritative publication queued for an older socket into it.
    purge_publications_for_peer(message.source_id);
    retiring_publication_peers_.erase(message.source_id);
    connected_peers_.insert(message.source_id);
    std::vector<std::string> ids;
    ids.reserve(lobbies_.size());
    for (std::map<std::string, lobby>::const_iterator scan = lobbies_.begin();
         scan != lobbies_.end(); ++scan) {
        if (scan->second.infos.owner_id == message.source_id) {
            ids.push_back(scan->first);
        }
    }
    for (std::size_t i = 0; i < ids.size(); ++i) {
        lobby* entry = find_lobby(ids[i]);
        if (entry == 0 || entry->infos.owner_id != message.source_id) {
            continue;
        }
        reconsider_hidden_join_after_authority_available(*entry);
        std::map<std::string, pending_join>::iterator quarantine =
            quarantined_join_cleanups_.find(ids[i]);
        if (quarantine != quarantined_join_cleanups_.end() &&
            entry->local_state == lobby::quarantined &&
            entry->local_membership_epoch ==
                quarantine->second.local_membership_epoch &&
            entry->infos.incarnation == quarantine->second.request.incarnation &&
            quarantine->second.cleanup_target_authority == message.source_id) {
            send_pending_join_cleanup(quarantine->second);
        }
    }
    return true;
}

bool sdk_lobby::on_peer_disconnected(const net_envelope& message) {
    purge_publications_for_peer(message.source_id);
    retiring_publication_peers_.erase(message.source_id);
    connected_peers_.erase(message.source_id);
    requests_.peer_gone(message.source_id);

    // A disconnected identity cannot reuse an old request cache entry after reconnecting. This
    // also releases its bounded share immediately rather than waiting for global FIFO eviction.
    std::deque<join_cache_key>::iterator order = join_response_order_.begin();
    while (order != join_response_order_.end()) {
        if (order->first == message.source_id) {
            join_response_cache_.erase(*order);
            order = join_response_order_.erase(order);
        } else {
            ++order;
        }
    }
    std::deque<join_cache_key>::iterator mutation_order =
        mutation_response_order_.begin();
    while (mutation_order != mutation_response_order_.end()) {
        if (mutation_order->first == message.source_id) {
            mutation_response_cache_.erase(*mutation_order);
            mutation_order = mutation_response_order_.erase(mutation_order);
        } else {
            ++mutation_order;
        }
    }
    request_replay_windows_.erase(message.source_id);

    std::map<join_cache_key, provisional_join>::iterator provisional =
        provisional_joins_.begin();
    while (provisional != provisional_joins_.end()) {
        if (provisional->first.first == message.source_id) {
            provisional_joins_.erase(provisional++);
        } else {
            ++provisional;
        }
    }
    std::map<std::string, pending_join_ack>::iterator pending_ack =
        pending_join_acks_.begin();
    while (pending_ack != pending_join_acks_.end()) {
        if (pending_ack->second.target_authority == message.source_id) {
            pending_join_acks_.erase(pending_ack++);
        } else {
            ++pending_ack;
        }
    }

    std::map<frame_result*, void*>::iterator pending_find = pending_finds_.begin();
    for (; pending_find != pending_finds_.end(); ++pending_find) {
        search_object* search = searches_.find(pending_find->second);
        if (search != 0) {
            search->awaiting.erase(message.source_id);
        }
    }

    std::vector<frame_result*> probes_ready;
    std::map<frame_result*, pending_join>::iterator pending_join_it = pending_joins_.begin();
    for (; pending_join_it != pending_joins_.end(); ++pending_join_it) {
        pending_join& pending = pending_join_it->second;
        if (pending.probing_by_id) {
            pending.awaiting_probe_peers.erase(message.source_id);
            pending.eligible_incarnations.erase(message.source_id);
            if (pending.awaiting_probe_peers.empty()) {
                probes_ready.push_back(pending_join_it->first);
            }
        } else if ((pending.cleaning_after_ack_timeout
                        ? pending.cleanup_target_authority
                        : pending.target_authority) == message.source_id &&
                   !pending_join_it->first->done()) {
            if (pending.cleaning_after_ack_timeout) {
                // A predecessor may already have handed the lobby to a successor whose signed
                // handoff was lost on this link. Its disconnect alone therefore proves neither
                // absence nor authority; the bounded cleanup will quarantine if no proof lands.
                continue;
            } else if (pending.awaiting_ack && prepare_join_cleanup(pending)) {
                // The ACK may already have reached this authority and enabled a graceful
                // handoff whose echo/snapshot was lost to us. Convert the hidden admission to
                // the same proof-seeking cleanup path; owner loss alone cannot erase it.
                continue;
            } else {
                // A handoff containing our PUID may describe an older membership and is not
                // proof that this exact join request was admitted. Fail the pending operation;
                // the host's provisional-admission lease retires any unacknowledged seat.
                complete_pending_join(*pending_join_it->first,
                                      EOS_EResult::EOS_TimedOut, 0,
                                      std::string());
            }
        }
    }
    std::map<frame_result*, pending_mutation>::iterator pending_mutation_it =
        pending_mutations_.begin();
    for (; pending_mutation_it != pending_mutations_.end(); ++pending_mutation_it) {
        if (pending_mutation_it->second.target_authority == message.source_id &&
            !pending_mutation_it->first->done()) {
            complete_pending_mutation(*pending_mutation_it->first,
                                      EOS_EResult::EOS_TimedOut, 0,
                                      message.source_id);
        }
    }

    // A peer that leaves takes its membership with it. If it owned a lobby we are in, that
    // lobby is gone; if it was a member of one we host, we drop it and tell the rest. We work
    // from a snapshot of the lobby ids and re-look-up each, because a notification fired here
    // may re-enter and change the lobby map, which would invalidate a live iterator.
    std::vector<std::string> ids;
    ids.reserve(lobbies_.size());
    std::map<std::string, lobby>::const_iterator scan = lobbies_.begin();
    for (; scan != lobbies_.end(); ++scan) {
        ids.push_back(scan->first);
    }
    for (std::size_t k = 0; k < ids.size(); k++) {
        lobby* entry = find_lobby(ids[k]);
        if (entry == 0) {
            continue; // a fired notification already removed it
        }
        if (entry->local_state != lobby::hosting &&
            entry->infos.owner_id == message.source_id) {
            bool cleanup_waits_for_proof = entry->local_state == lobby::admitting ||
                                           entry->local_state == lobby::quarantined;
            for (std::map<frame_result*, pending_join>::const_iterator pending =
                     pending_joins_.begin();
                 !cleanup_waits_for_proof && pending != pending_joins_.end(); ++pending) {
                cleanup_waits_for_proof =
                    !pending->first->done() &&
                    pending->second.cleaning_after_ack_timeout &&
                    pending->second.cleanup_target_authority == message.source_id &&
                    pending->second.request.lobby_id == entry->infos.lobby_id &&
                    pending->second.request.incarnation == entry->infos.incarnation &&
                    pending->second.local_membership_epoch == entry->local_membership_epoch;
            }
            if (cleanup_waits_for_proof) {
                // The disconnected identity may be only the predecessor we still know. Keep
                // the exact hidden membership until portable authority/absence proof arrives.
                continue;
            }
            // Abrupt loss has no signed cutover/ack. Independent survivors may have different
            // rosters and would elect different heirs, creating split-brain authorities and
            // zombie seats. Fail closed; graceful LeaveLobby/PromoteMember still performs the
            // explicit owner-signed migration path.
            erase_pending_join_ack(ids[k], entry->local_membership_epoch,
                                   entry->infos.incarnation);
            lobbies_.erase(ids[k]);
            fire_member_status(callbacks_, this, ids[k], message.source_id,
                               EOS_ELobbyMemberStatus::EOS_LMS_CLOSED);
        } else if (entry->local_state == lobby::hosting &&
                   find_member(entry->infos, message.source_id) != 0) {
            for (std::size_t i = 0; i < entry->infos.members.size(); i++) {
                if (entry->infos.members[i].user_id == message.source_id) {
                    entry->infos.members.erase(entry->infos.members.begin() + i);
                    break;
                }
            }
            entry->infos.available_slots = open_slots_of(entry->infos);
            ++entry->infos.revision;
            broadcast_lobby(*entry);
            fire_member_status(callbacks_, this, ids[k], message.source_id,
                               EOS_ELobbyMemberStatus::EOS_LMS_DISCONNECTED);
            fire_lobby_update(callbacks_, this, ids[k]);
        }
    }
    for (std::size_t i = 0; i < probes_ready.size(); ++i) {
        advance_join_probe(*probes_ready[i], false);
    }
    return true;
}

// --- i_run_callback ---

bool sdk_lobby::cb_run_frame() {
    // Deliver any minted join-accepted events on the tick, matching how the UI interface re-fires a
    // stored notification from its own frame rather than from inside network dispatch.
    requests_.run_frame([this](EOS_ProductUserId local_user, EOS_UI_EventId ui_event) {
        return fire_join_lobby_accepted(local_user, ui_event);
    });
    const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
    retry_publications(now);
    reap_provisional_joins(now, false);

    std::vector<std::string> retry_acks;
    std::map<std::string, pending_join_ack>::iterator acknowledgement =
        pending_join_acks_.begin();
    while (acknowledgement != pending_join_acks_.end()) {
        lobby* entry = find_lobby(acknowledgement->first);
        if (now > acknowledgement->second.deadline || entry == 0 ||
            entry->local_membership_epoch !=
                acknowledgement->second.local_membership_epoch ||
            entry->infos.incarnation != acknowledgement->second.ack.incarnation) {
            pending_join_acks_.erase(acknowledgement++);
        } else {
            if (now >= acknowledgement->second.next_retry) {
                retry_acks.push_back(acknowledgement->first);
            }
            ++acknowledgement;
        }
    }
    for (std::size_t i = 0; i < retry_acks.size(); ++i) {
        send_pending_join_ack(retry_acks[i]);
    }

    std::vector<std::string> quarantined_ids;
    quarantined_ids.reserve(quarantined_join_cleanups_.size());
    std::map<std::string, pending_join>::const_iterator retry_start =
        quarantine_retry_cursor_.empty()
            ? quarantined_join_cleanups_.begin()
            : quarantined_join_cleanups_.upper_bound(quarantine_retry_cursor_);
    for (std::map<std::string, pending_join>::const_iterator pending = retry_start;
         pending != quarantined_join_cleanups_.end(); ++pending) {
        quarantined_ids.push_back(pending->first);
    }
    for (std::map<std::string, pending_join>::const_iterator pending =
             quarantined_join_cleanups_.begin();
         pending != retry_start; ++pending) {
        quarantined_ids.push_back(pending->first);
    }
    std::size_t quarantine_retries = 0;
    for (std::size_t i = 0; i < quarantined_ids.size(); ++i) {
        quarantine_retry_cursor_ = quarantined_ids[i];
        std::map<std::string, pending_join>::iterator pending =
            quarantined_join_cleanups_.find(quarantined_ids[i]);
        if (pending == quarantined_join_cleanups_.end()) {
            continue;
        }
        lobby* entry = find_lobby(pending->first);
        if (entry == 0 || entry->local_state != lobby::quarantined ||
            entry->local_membership_epoch != pending->second.local_membership_epoch ||
            entry->infos.incarnation != pending->second.request.incarnation) {
            quarantined_join_cleanups_.erase(pending);
            continue;
        }
        if (entry->infos.owner_id == settings_.product_user_id()) {
            close_hosted_lobby(*entry, true);
            lobbies_.erase(quarantined_ids[i]);
            quarantined_join_cleanups_.erase(pending);
            continue;
        }
        if (now >= pending->second.next_retry &&
            quarantine_retries < max_quarantine_retries_per_frame_) {
            send_pending_join_cleanup(pending->second);
            pending->second.next_retry = now + quarantine_retry_interval;
            ++quarantine_retries;
            if (quarantine_retries == max_quarantine_retries_per_frame_) {
                break;
            }
        }
    }
    if (quarantined_join_cleanups_.empty()) {
        quarantine_retry_cursor_.clear();
    }
    return true;
}

bool sdk_lobby::run_callbacks(frame_result& result) {
    const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();

    std::map<frame_result*, void*>::iterator find_it = pending_finds_.find(&result);
    if (find_it != pending_finds_.end()) {
        search_object* object = searches_.find(find_it->second);
        if (object == 0) {
            global_tracer().record_search("lobby_cancelled", std::string(), 0);
            // Releasing a search is cancellation. Keep the pending mapping until this Tick frees
            // its retained slot, but replace the game's original delegate with a no-op.
            result.create_callback(cb_find, sizeof(EOS_LobbySearch_FindCallbackInfo), 0);
            result.set_done(true);
            return true;
        }
        if (object->awaiting.empty() || now > object->deadline) {
            const bool timed_out = !object->awaiting.empty();
            object->searching = false;
            object->request_payload = byte_writer();
            global_tracer().record_search(
                timed_out ? "lobby_timeout" : "lobby_complete", std::string(),
                object->results.size(), timed_out);
            return true;
        }
        if (now >= object->next_retry) {
            send_search_to_awaited_peers(*object);
            object->next_retry = now + retry_interval;
        }
        return false;
    }

    std::map<frame_result*, pending_join>::iterator join_it = pending_joins_.find(&result);
    if (join_it != pending_joins_.end()) {
        if (result.done()) {
            return true;
        }
        if (join_it->second.cleaning_after_ack_timeout) {
            lobby* entry = find_lobby(join_it->second.request.lobby_id);
            if (entry == 0 ||
                entry->local_membership_epoch != join_it->second.local_membership_epoch ||
                entry->infos.incarnation != join_it->second.request.incarnation) {
                complete_join_cleanup(result, true);
                return true;
            }
            if (now > join_it->second.deadline) {
                // The retry window is bounded, but absence is not inferred from silence. Move the
                // exact membership into the hidden, same-ID-blocking quarantine so a successor's
                // committed seat remains locally accountable until late proof resolves it.
                complete_join_cleanup(result, false);
                return true;
            }
            if (now >= join_it->second.next_retry) {
                send_pending_join_cleanup(join_it->second);
            }
            return false;
        }
        if (now > join_it->second.deadline) {
            if (join_it->second.probing_by_id) {
                advance_join_probe(result, true);
                return result.done();
            }
            if (join_it->second.awaiting_ack) {
                if (prepare_join_cleanup(join_it->second)) {
                    // The ACK may have committed the seat even though every echo was lost. Switch
                    // to a real retrying Leave transaction; the join callback stays pending until
                    // authenticated convergence rather than reporting a potentially false timeout.
                    send_pending_join_cleanup(join_it->second);
                } else {
                    lobby* current = find_lobby(join_it->second.request.lobby_id);
                    const bool membership_retired =
                        current == 0 ||
                        current->local_membership_epoch !=
                            join_it->second.local_membership_epoch ||
                        current->infos.incarnation != join_it->second.request.incarnation;
                    join_it->second.cleaning_after_ack_timeout = true;
                    join_it->second.awaiting_ack = false;
                    complete_join_cleanup(result, membership_retired);
                    return true;
                }
                return false;
            }
            complete_pending_join(result, EOS_EResult::EOS_TimedOut, 0, std::string());
            return true;
        }
        if (!join_it->second.awaiting_ack && now >= join_it->second.next_retry) {
            send_pending_join(join_it->second);
        }
        return false;
    }
    std::map<frame_result*, pending_mutation>::iterator mutation_it =
        pending_mutations_.find(&result);
    if (mutation_it != pending_mutations_.end()) {
        if (result.done()) {
            return true;
        }
        if (now > mutation_it->second.deadline) {
            complete_pending_mutation(result, EOS_EResult::EOS_TimedOut, 0,
                                      mutation_it->second.target_authority);
            return true;
        }
        if (now >= mutation_it->second.next_retry) {
            send_pending_mutation(mutation_it->second);
        }
        return false;
    }
    return false;
}

void sdk_lobby::free_callback(frame_result& result) {
    bool publish_join_update = false;
    std::string joined_lobby_id;
    std::map<frame_result*, pending_join>::iterator joined = pending_joins_.find(&result);
    if (joined != pending_joins_.end() && result.type_id() == cb_join && result.done()) {
        common_completion_prefix* prefix = result.get_callback<common_completion_prefix>();
        if (prefix->result_code == EOS_EResult::EOS_Success) {
            lobby* entry = find_lobby(joined->second.request.lobby_id);
            if (entry != 0 &&
                entry->local_membership_epoch == joined->second.local_membership_epoch &&
                entry->infos.incarnation == joined->second.request.incarnation &&
                is_game_visible(*entry)) {
                entry->suppress_notifications_until_join_callback = false;
                publish_join_update = joined->second.notify_join_lobby_update;
                joined_lobby_id = joined->second.request.lobby_id;
            }
        }
    }
    pending_finds_.erase(&result);
    pending_joins_.erase(&result);
    pending_mutations_.erase(&result);
    prune_private_member_watermarks();

    const callback_type_id type = result.type_id();
    if (type == cb_create || type == cb_destroy || type == cb_join || type == cb_leave ||
        type == cb_update || type == cb_promote || type == cb_kick) {
        // Every id-bearing lobby callback owns a duplicated LobbyId right after the common prefix.
        char** id_field = reinterpret_cast<char**>(
            reinterpret_cast<char*>(result.get_callback<common_completion_prefix>()) +
            sizeof(common_completion_prefix));
        delete[] *id_field;
        *id_field = 0;
    } else if (type == cb_notify_update) {
        EOS_Lobby_LobbyUpdateReceivedCallbackInfo* info =
            result.get_callback<EOS_Lobby_LobbyUpdateReceivedCallbackInfo>();
        delete[] const_cast<char*>(info->LobbyId);
        info->LobbyId = 0;
    } else if (type == cb_notify_member_update) {
        EOS_Lobby_LobbyMemberUpdateReceivedCallbackInfo* info =
            result.get_callback<EOS_Lobby_LobbyMemberUpdateReceivedCallbackInfo>();
        delete[] const_cast<char*>(info->LobbyId);
        info->LobbyId = 0;
    } else if (type == cb_notify_member_status) {
        EOS_Lobby_LobbyMemberStatusReceivedCallbackInfo* info =
            result.get_callback<EOS_Lobby_LobbyMemberStatusReceivedCallbackInfo>();
        delete[] const_cast<char*>(info->LobbyId);
        info->LobbyId = 0;
    }
    if (publish_join_update) {
        // free_callback runs only after the Join delegate returns, so this event is queued behind
        // the established JOINED -> Join callback prefix even when the ACK arrived before any Tick.
        fire_lobby_update(callbacks_, this, joined_lobby_id);
    }
}

} // namespace eosr
