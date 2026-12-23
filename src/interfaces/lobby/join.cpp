#include "interfaces/lobby.h"

#include <algorithm>
#include <memory>
#include <utility>

#include "core/callback_manager.h"
#include "core/settings.h"
#include "interfaces/connect.h"
#include "interfaces/lobby/shared.h"
#include "net/message_router.h"
#include "net/wire.h"

namespace eosr {

namespace {

constexpr std::chrono::milliseconds join_timeout(5000);
constexpr std::chrono::milliseconds join_ack_timeout(6000);
// The authority starts its lease when it admits the member, while the client cannot start ACK
// retries until a response arrives (up to join_timeout later). Leave a scheduling margin as well.
constexpr std::chrono::milliseconds provisional_join_timeout(12000);
const u64 max_request_replay_window = 256;

} // namespace

bool valid_join_result(i32 value) {
    const EOS_EResult result = static_cast<EOS_EResult>(value);
    return result == EOS_EResult::EOS_Success || result == EOS_EResult::EOS_NotFound ||
           result == EOS_EResult::EOS_InvalidParameters ||
           result == EOS_EResult::EOS_Lobby_NotAllowed ||
           result == EOS_EResult::EOS_Lobby_TooManyPlayers ||
           result == EOS_EResult::EOS_Lobby_NotOwner ||
           result == EOS_EResult::EOS_Lobby_MemberUpdateOnly ||
           result == EOS_EResult::EOS_AlreadyPending ||
           result == EOS_EResult::EOS_TooManyRequests;
}

namespace {

EOS_EResult preferred_probe_error(EOS_EResult current, EOS_EResult candidate) {
    // Make the final error independent of response arrival order. Policy/capacity errors are more
    // useful than NotFound; malformed/not-owner replies are deliberately least authoritative.
    const EOS_EResult order[] = {
        EOS_EResult::EOS_Lobby_TooManyPlayers,
        EOS_EResult::EOS_Lobby_NotAllowed,
        EOS_EResult::EOS_NotFound,
        EOS_EResult::EOS_Lobby_NotOwner,
        EOS_EResult::EOS_InvalidParameters,
        EOS_EResult::EOS_Lobby_MemberUpdateOnly
    };
    for (std::size_t i = 0; i < sizeof(order) / sizeof(order[0]); ++i) {
        if (current == order[i]) {
            return current;
        }
        if (candidate == order[i]) {
            return candidate;
        }
    }
    return current;
}

// JoinLobby v2 ended at bPresenceEnabled; v3 added LocalRTCOptions. JoinLobbyById was introduced
// with its RTC override already present in v1. These cutoffs are also memory-safety boundaries:
// callers using an older outer layout do not own the pointer-sized field.
const i32 joinlobby_with_local_rtc_options = 3;
const i32 joinlobbybyid_with_local_rtc_options = 1;

} // namespace

void sdk_lobby::send_pending_join(pending_join& pending) {
    byte_writer writer;
    if (pending.probing_by_id) {
        lobby_join_probe_request probe;
        probe.request_id = pending.request.request_id;
        probe.lobby_id = pending.request.lobby_id;
        probe.member = pending.request.member;
        serialize(writer, probe);
        for (const std::string& peer : pending.awaiting_probe_peers) {
            send_to(peer, message_type::lobby_join_probe_request, writer);
        }
    } else if (!pending.target_authority.empty()) {
        serialize(writer, pending.request);
        send_to(pending.target_authority, message_type::lobby_join_request, writer);
    }
    pending.next_retry = std::chrono::steady_clock::now() + retry_interval;
}

void sdk_lobby::send_pending_join_ack(const std::string& lobby_id) {
    std::map<std::string, pending_join_ack>::iterator pending =
        pending_join_acks_.find(lobby_id);
    if (pending == pending_join_acks_.end()) {
        return;
    }
    const lobby* entry = find_lobby(lobby_id);
    if (entry == 0 || entry->local_membership_epoch != pending->second.local_membership_epoch ||
        entry->infos.incarnation != pending->second.ack.incarnation) {
        pending_join_acks_.erase(pending);
        return;
    }
    byte_writer writer;
    serialize(writer, pending->second.ack);
    send_to(pending->second.target_authority, message_type::lobby_join_ack, writer);
    pending->second.next_retry = std::chrono::steady_clock::now() + retry_interval;
}

void sdk_lobby::erase_pending_join_ack(const std::string& lobby_id,
                                       u64 local_membership_epoch, u64 incarnation) {
    std::map<std::string, pending_join_ack>::iterator pending =
        pending_join_acks_.find(lobby_id);
    if (pending != pending_join_acks_.end() &&
        pending->second.local_membership_epoch == local_membership_epoch &&
        pending->second.ack.incarnation == incarnation) {
        pending_join_acks_.erase(pending);
    }
}

bool sdk_lobby::prepare_join_cleanup(pending_join& pending) {
    lobby* entry = find_lobby(pending.request.lobby_id);
    if (entry == 0 || entry->local_membership_epoch != pending.local_membership_epoch ||
        entry->infos.incarnation != pending.request.incarnation ||
        (entry->local_state != lobby::admitting && entry->local_state != lobby::joined &&
         entry->local_state != lobby::quarantined) ||
        entry->infos.owner_id.empty() ||
        entry->infos.owner_id == settings_.product_user_id()) {
        return false;
    }
    const lobby_member* self = find_member(entry->infos, settings_.product_user_id());
    if (self == 0 || self->revision == 0) {
        return false;
    }

    const bool starting_cleanup = !pending.cleaning_after_ack_timeout;
    pending.cleanup_leave.request_id = allocate_request_id();
    pending.cleanup_leave.lobby_id = entry->infos.lobby_id;
    pending.cleanup_leave.incarnation = entry->infos.incarnation;
    pending.cleanup_leave.expected_lobby_revision = entry->infos.revision;
    pending.cleanup_leave.expected_member_revision = self->revision;
    pending.cleanup_target_authority = entry->infos.owner_id;
    byte_writer writer;
    serialize(writer, pending.cleanup_leave);
    pending.cleanup_request_payload = writer.data();
    pending.cleaning_after_ack_timeout = true;
    pending.awaiting_ack = false;
    erase_pending_join_ack(entry->infos.lobby_id, pending.local_membership_epoch,
                           entry->infos.incarnation);
    const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
    pending.next_retry = now;
    if (starting_cleanup) {
        pending.deadline = now + join_cleanup_timeout;
    }
    return true;
}

void sdk_lobby::send_pending_join_cleanup(pending_join& pending) {
    const lobby* entry = find_lobby(pending.request.lobby_id);
    if (entry == 0 || entry->local_membership_epoch != pending.local_membership_epoch ||
        entry->infos.incarnation != pending.request.incarnation ||
        (entry->local_state != lobby::admitting && entry->local_state != lobby::joined &&
         entry->local_state != lobby::quarantined)) {
        return;
    }
    if (entry->infos.owner_id != pending.cleanup_target_authority) {
        if (!prepare_join_cleanup(pending)) {
            return;
        }
    }
    const std::chrono::steady_clock::time_point now =
        std::chrono::steady_clock::now();
    if (connected_peers_.count(pending.cleanup_target_authority) == 0) {
        // A lifecycle disconnect means there is no authenticated route. Preparing the Leave does
        // not make it an in-flight removal hazard; a separately proven admission may still recover
        // immediately if this authority reconnects before any Leave enters its transport.
        pending.next_retry = now + retry_interval;
        return;
    }
    net_envelope envelope;
    envelope.type_tag = static_cast<u16>(message_type::lobby_leave);
    envelope.source_id = settings_.product_user_id();
    envelope.dest_id = pending.cleanup_target_authority;
    envelope.game_id = settings_.product_id();
    envelope.payload = pending.cleanup_request_payload;
    ++outbound_messages_;
    const std::pair<std::set<std::string>::iterator, bool> contacted =
        pending.cleanup_contacted_authorities.insert(pending.cleanup_target_authority);
    if (!network_.send(envelope) && contacted.second) {
        pending.cleanup_contacted_authorities.erase(pending.cleanup_target_authority);
    }
    pending.next_retry = now + retry_interval;
}

void sdk_lobby::complete_join_cleanup(frame_result& result, bool membership_absence_proven) {
    std::map<frame_result*, pending_join>::iterator pending = pending_joins_.find(&result);
    if (pending == pending_joins_.end() || result.done() ||
        !pending->second.cleaning_after_ack_timeout) {
        return;
    }
    lobby* entry = find_lobby(pending->second.request.lobby_id);
    const bool same_membership =
        entry != 0 && entry->local_membership_epoch == pending->second.local_membership_epoch &&
        entry->infos.incarnation == pending->second.request.incarnation;
    if (same_membership) {
        if (membership_absence_proven) {
            lobbies_.erase(pending->second.request.lobby_id);
            quarantined_join_cleanups_.erase(pending->second.request.lobby_id);
        } else {
            // There is no portable predecessor proof after a completely lost handoff. Quarantine
            // the exact membership instead of either retaining the game callback forever or
            // erasing a seat that a successor may still host. The record remains same-ID blocking
            // and game-invisible; bounded low-rate retries continue so a transient partition can
            // still converge without retaining another game callback.
            entry->local_state = lobby::quarantined;
            pending->second.next_retry =
                std::chrono::steady_clock::now() + quarantine_retry_interval;
            quarantined_join_cleanups_[pending->second.request.lobby_id] = pending->second;
        }
    }
    erase_pending_join_ack(pending->second.request.lobby_id,
                           pending->second.local_membership_epoch,
                           pending->second.request.incarnation);
    common_completion_prefix* prefix = result.get_callback<common_completion_prefix>();
    prefix->result_code = EOS_EResult::EOS_TimedOut;
    result.set_done(true);
}

void sdk_lobby::complete_hidden_join_terminal(const std::string& lobby_id,
                                              u64 local_membership_epoch,
                                              u64 incarnation) {
    for (std::map<frame_result*, pending_join>::iterator pending = pending_joins_.begin();
         pending != pending_joins_.end(); ++pending) {
        if (pending->first->done() || pending->second.request.lobby_id != lobby_id ||
            pending->second.local_membership_epoch != local_membership_epoch ||
            pending->second.request.incarnation != incarnation) {
            continue;
        }
        const bool cleanup_started = pending->second.cleaning_after_ack_timeout;
        erase_pending_join_ack(lobby_id, pending->second.local_membership_epoch, incarnation);
        pending->second.awaiting_ack = false;
        pending->second.cleaning_after_ack_timeout = false;
        common_completion_prefix* prefix =
            pending->first->get_callback<common_completion_prefix>();
        // A terminal that overtakes the hidden admission is an ordinary pre-commit NotFound.
        // Once ACK uncertainty has already crossed into cleanup, however, preserve the bounded
        // TimedOut verdict: the terminal is authenticated removal proof, not a retroactive change
        // to the operation phase the caller already waited through.
        prefix->result_code = cleanup_started
                                  ? EOS_EResult::EOS_TimedOut
                                  : EOS_EResult::EOS_NotFound;
        pending->first->set_done(true);
    }
}

bool sdk_lobby::complete_hidden_join_if_proven(frame_result& result,
                                               pending_join& pending,
                                               lobby& entry) {
    if (result.done() || !pending.admission_confirmed ||
        entry.local_state != lobby::admitting ||
        entry.local_membership_epoch != pending.local_membership_epoch ||
        entry.infos.lobby_id != pending.request.lobby_id ||
        entry.infos.incarnation != pending.request.incarnation ||
        find_member_const(entry.infos.members, settings_.product_user_id()) == 0 ||
        !authority_available(entry)) {
        return false;
    }
    if (pending.cleaning_after_ack_timeout &&
        pending.cleanup_contacted_authorities.count(entry.infos.owner_id) != 0) {
        // This current authority may still accept an in-flight cleanup Leave for the exact member.
        // Wait for its authenticated response or for a signed owner transition away from it rather
        // than publishing Success for a seat that can disappear immediately afterward.
        return false;
    }

    erase_pending_join_ack(entry.infos.lobby_id, pending.local_membership_epoch,
                           pending.request.incarnation);
    pending.awaiting_ack = false;
    pending.cleaning_after_ack_timeout = false;
    entry.local_state = entry.infos.owner_id == settings_.product_user_id()
                            ? lobby::hosting
                            : lobby::joined;
    if (entry.local_state == lobby::hosting) {
        entry.host_tenure_start_revision = entry.infos.revision;
    }
    entry.suppress_notifications_until_join_callback = true;
    fire_member_status(callbacks_, this, entry.infos.lobby_id,
                       settings_.product_user_id(),
                       EOS_ELobbyMemberStatus::EOS_LMS_JOINED, true);
    common_completion_prefix* prefix = result.get_callback<common_completion_prefix>();
    prefix->result_code = EOS_EResult::EOS_Success;
    result.set_done(true);
    return true;
}

void sdk_lobby::mark_hidden_join_admission_confirmed(const lobby& entry) {
    for (std::map<frame_result*, pending_join>::iterator join = pending_joins_.begin();
         join != pending_joins_.end(); ++join) {
        pending_join& pending = join->second;
        if (!join->first->done() &&
            pending.request.lobby_id == entry.infos.lobby_id &&
            pending.request.incarnation == entry.infos.incarnation &&
            pending.local_membership_epoch == entry.local_membership_epoch) {
            pending.admission_confirmed = true;
        }
    }
}

void sdk_lobby::reconsider_hidden_join_after_authority_available(lobby& entry) {
    const bool available = authority_available(entry);
    for (std::map<frame_result*, pending_join>::iterator join = pending_joins_.begin();
         join != pending_joins_.end(); ++join) {
        pending_join& pending = join->second;
        if (join->first->done() || pending.request.lobby_id != entry.infos.lobby_id ||
            pending.request.incarnation != entry.infos.incarnation ||
            pending.local_membership_epoch != entry.local_membership_epoch) {
            continue;
        }
        // A validated owner transition containing this exact hidden membership proves that the
        // original authority committed its provisional seat. Keep that fact sticky across later
        // owner cycles, just like the request-bound ACK echo.
        if (entry.infos.owner_id != pending.target_authority) {
            pending.admission_confirmed = true;
        }
        if (!available) {
            continue;
        }
        if (complete_hidden_join_if_proven(*join->first, pending, entry)) {
            break;
        }
        if (pending.cleaning_after_ack_timeout &&
            pending.cleanup_target_authority == entry.infos.owner_id) {
            send_pending_join_cleanup(pending);
        }
    }
}

void sdk_lobby::complete_pending_join(frame_result& result, EOS_EResult code,
                                      const lobby_infos* authoritative,
                                      const std::string& authority) {
    std::map<frame_result*, pending_join>::iterator pending = pending_joins_.find(&result);
    if (pending == pending_joins_.end() || result.done()) {
        return;
    }
    lobby* entry = find_lobby(pending->second.request.lobby_id);
    if (code == EOS_EResult::EOS_Success) {
        if (authoritative == 0 || authority != pending->second.target_authority || entry == 0 ||
            entry->local_membership_epoch != pending->second.local_membership_epoch ||
            entry->local_state != lobby::joining ||
            !validate_network_lobby(*authoritative, false) ||
            authoritative->lobby_id != pending->second.request.lobby_id ||
            authoritative->incarnation != pending->second.request.incarnation ||
            find_member_const(authoritative->members, settings_.product_user_id()) == 0) {
            return;
        }
        if (authoritative->revision < entry->infos.revision) {
            return;
        }
        if (!pending->second.request.by_id &&
            authoritative->revision == entry->infos.revision &&
            !same_wire_lobby_snapshot(entry->infos,
                                      public_search_summary(*authoritative))) {
            // JoinLobby is bound to an authenticated details/search summary. Same-revision changes
            // to any summary-visible field (especially OwnerUserId) are equivocation, not a later
            // admission; accepting one could skip the original authority's request-bound ACK.
            return;
        }
        if (!accept_direct_authority_snapshot_ordering(*entry, *authoritative, authority)) {
            return;
        }
        // Install the authenticated snapshot into a hidden pre-commit state. No synchronous Lobby
        // API or notification may expose it until the request-bound ACK echo or a signed handoff
        // proves that the authority committed this exact membership.
        entry->infos = *authoritative;
        entry->local_state = lobby::admitting;
        if (authoritative->owner_id != authority) {
            mark_hidden_join_admission_confirmed(*entry);
        }
        // Every successfully installed hidden admission publishes exactly one LobbyUpdate after
        // its eventual Join callback, including recovery through overflow, handoff, or reconnect.
        pending->second.notify_join_lobby_update = true;
        lobby_destroy terminal;
        const bool terminated = drain_deferred_authority_records(*entry, terminal);
        if (terminated) {
            lobbies_.erase(pending->second.request.lobby_id);
            common_completion_prefix* prefix = result.get_callback<common_completion_prefix>();
            prefix->result_code = EOS_EResult::EOS_NotFound;
            result.set_done(true);
            return;
        }
        reconsider_hidden_join_after_authority_available(*entry);
        if (result.done()) {
            return;
        }
        if (!authority_available(*entry)) {
            // A retained handoff may select an owner whose disconnect was already delivered. Do
            // not publish an authority-less membership that can never receive a later disconnect;
            // keep the exact admission hidden and enter the proof-seeking cleanup path.
            if (prepare_join_cleanup(pending->second)) {
                send_pending_join_cleanup(pending->second);
            }
            return;
        }
        // The host keeps this seat provisional until it learns that this exact request-bound
        // success was installed. Keep the game callback pending until the host echoes the ACK, so
        // EOS_Success means both endpoints agree that the seat is committed.
        // Every hidden admission suppresses snapshot notifications until its game Join callback.
        // Publish one update afterward even when a newer retained authority snapshot overtook the
        // base response; otherwise that newer state would become visible with no notification.
        if (entry->infos.owner_id == authority) {
            pending_join_ack acknowledgement;
            acknowledgement.ack.request_id = pending->second.request.request_id;
            acknowledgement.ack.lobby_id = pending->second.request.lobby_id;
            acknowledgement.ack.incarnation = pending->second.request.incarnation;
            acknowledgement.target_authority = authority;
            acknowledgement.local_membership_epoch = entry->local_membership_epoch;
            const std::chrono::steady_clock::time_point now =
                std::chrono::steady_clock::now();
            acknowledgement.next_retry = now;
            acknowledgement.deadline = now + join_ack_timeout;
            pending->second.awaiting_ack = true;
            pending->second.deadline = acknowledgement.deadline;
            pending_join_acks_[acknowledgement.ack.lobby_id] = acknowledgement;
            send_pending_join_ack(acknowledgement.ack.lobby_id);
        }
        return;
    } else if (entry != 0 &&
               entry->local_membership_epoch == pending->second.local_membership_epoch &&
               (entry->local_state == lobby::joining ||
                (entry->local_state == lobby::admitting &&
                 entry->infos.incarnation == pending->second.request.incarnation))) {
        // JoinLobbyById learns the real incarnation only after its probe. The hidden joining
        // placeholder still carries its initial value, so an authenticated post-probe failure must
        // retire it by operation epoch rather than by that deliberately provisional incarnation.
        lobbies_.erase(pending->second.request.lobby_id);
    }
    common_completion_prefix* prefix = result.get_callback<common_completion_prefix>();
    prefix->result_code = code;
    result.set_done(true);
}

void sdk_lobby::advance_join_probe(frame_result& result, bool timed_out) {
    std::map<frame_result*, pending_join>::iterator pending = pending_joins_.find(&result);
    if (pending == pending_joins_.end() || !pending->second.probing_by_id || result.done()) {
        return;
    }
    if (pending->second.eligible_incarnations.empty()) {
        const bool missing = !pending->second.awaiting_probe_peers.empty();
        complete_pending_join(result,
                              (timed_out && missing) ? EOS_EResult::EOS_TimedOut
                                                     : pending->second.best_error,
                              0, std::string());
        return;
    }
    // Duplicate explicit lobby IDs resolve to the first eligible peer in lexical order.
    const auto& selected = *pending->second.eligible_incarnations.begin();
    pending->second.target_authority = selected.first;
    pending->second.request.incarnation = selected.second;
    pending->second.probing_by_id = false;
    pending->second.awaiting_probe_peers.clear();
    pending->second.eligible_incarnations.clear();
    const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
    pending->second.deadline = now + join_timeout;
    pending->second.next_retry = now;
    send_pending_join(pending->second);
}

void sdk_lobby::bound_join_cache_for_peer(const std::string& peer) {
    std::size_t peer_entries = 0;
    for (auto it = join_response_cache_.lower_bound(join_cache_key(peer, 0));
         it != join_response_cache_.end() && it->first.first == peer; ++it) {
        ++peer_entries;
    }
    while ((!join_response_order_.empty() &&
            join_response_cache_.size() >= max_join_cache_entries) ||
           peer_entries >= max_join_cache_entries_per_peer) {
        std::deque<join_cache_key>::iterator victim = join_response_order_.begin();
        if (peer_entries >= max_join_cache_entries_per_peer) {
            victim = std::find_if(join_response_order_.begin(), join_response_order_.end(),
                                  [&peer](const join_cache_key& key) {
                                      return key.first == peer;
                                  });
        }
        if (victim == join_response_order_.end()) {
            break;
        }
        if (victim->first == peer) {
            peer_entries--;
        }
        join_response_cache_.erase(*victim);
        join_response_order_.erase(victim);
    }
}

bool sdk_lobby::request_id_stale(const std::string& peer, u64 request_id) const {
    std::map<std::string, request_replay_window>::const_iterator state =
        request_replay_windows_.find(peer);
    if (state == request_replay_windows_.end()) {
        return false;
    }
    if (state->second.accepted_request_ids.count(request_id) != 0) {
        return true;
    }
    return request_id <= state->second.high_watermark &&
           state->second.high_watermark - request_id >= max_request_replay_window;
}

bool sdk_lobby::reserve_request_id(const std::string& peer, u64 request_id) {
    if (request_id_stale(peer, request_id)) {
        return false;
    }
    request_replay_window& state = request_replay_windows_[peer];
    state.high_watermark = std::max(state.high_watermark, request_id);
    state.accepted_request_ids.insert(request_id);
    std::set<u64>::iterator accepted = state.accepted_request_ids.begin();
    while (accepted != state.accepted_request_ids.end() &&
           *accepted <= state.high_watermark &&
           state.high_watermark - *accepted >= max_request_replay_window) {
        state.accepted_request_ids.erase(accepted++);
    }
    return true;
}

void sdk_lobby::refresh_cached_join_verdicts(const lobby& entry, bool terminal) {
    lobby_infos snapshot;
    for (std::map<join_cache_key, join_cache_entry>::iterator cached =
             join_response_cache_.begin();
         cached != join_response_cache_.end(); ++cached) {
        lobby_join_response& response = cached->second.response;
        if (response.reason != static_cast<i32>(EOS_EResult::EOS_Success) ||
            response.lobby_id != entry.infos.lobby_id ||
            response.infos.incarnation != entry.infos.incarnation) {
            continue;
        }
        if (terminal || find_member_const(entry.infos.members, cached->first.first) == 0) {
            response.reason = static_cast<i32>(EOS_EResult::EOS_NotFound);
            response.has_infos = false;
            response.infos = lobby_infos();
        } else {
            if (snapshot.lobby_id.empty()) {
                snapshot = public_network_snapshot(entry.infos);
            }
            response.has_infos = true;
            response.infos = snapshot;
        }
    }
}

bool sdk_lobby::has_provisional_join(const lobby& entry) const {
    for (std::map<join_cache_key, provisional_join>::const_iterator pending =
             provisional_joins_.begin();
         pending != provisional_joins_.end(); ++pending) {
        if (pending->second.lobby_id == entry.infos.lobby_id &&
            pending->second.incarnation == entry.infos.incarnation) {
            return true;
        }
    }
    return false;
}

void sdk_lobby::erase_provisional_join(const std::string& peer, const std::string& lobby_id,
                                       u64 incarnation) {
    std::map<join_cache_key, provisional_join>::iterator pending = provisional_joins_.begin();
    while (pending != provisional_joins_.end()) {
        if (pending->first.first == peer && pending->second.lobby_id == lobby_id &&
            pending->second.incarnation == incarnation) {
            provisional_joins_.erase(pending++);
        } else {
            ++pending;
        }
    }
}

void sdk_lobby::confirm_provisional_join(const std::string& peer,
                                         const std::string& lobby_id, u64 incarnation,
                                         u64 member_revision) {
    std::map<join_cache_key, provisional_join>::iterator pending = provisional_joins_.begin();
    while (pending != provisional_joins_.end()) {
        if (pending->first.first == peer && pending->second.lobby_id == lobby_id &&
            pending->second.incarnation == incarnation &&
            pending->second.member_revision == member_revision) {
            provisional_joins_.erase(pending++);
        } else {
            ++pending;
        }
    }
}

void sdk_lobby::reap_provisional_joins(std::chrono::steady_clock::time_point now, bool force) {
    typedef std::pair<join_cache_key, provisional_join> expired_join;
    std::vector<expired_join> expired;
    std::map<join_cache_key, provisional_join>::iterator pending = provisional_joins_.begin();
    while (pending != provisional_joins_.end()) {
        if (force || now > pending->second.deadline) {
            expired.push_back(*pending);
            provisional_joins_.erase(pending++);
        } else {
            ++pending;
        }
    }

    for (std::size_t i = 0; i < expired.size(); ++i) {
        const std::string& peer = expired[i].first.first;
        const provisional_join& admission = expired[i].second;
        lobby* entry = find_lobby(admission.lobby_id);
        if (entry == 0 || entry->local_state != lobby::hosting ||
            entry->infos.incarnation != admission.incarnation) {
            continue;
        }
        const lobby_member* member = find_member(entry->infos, peer);
        if (member == 0 || member->revision != admission.member_revision) {
            continue;
        }
        for (std::size_t member_index = 0; member_index < entry->infos.members.size();
             ++member_index) {
            if (entry->infos.members[member_index].user_id == peer) {
                entry->infos.members.erase(entry->infos.members.begin() + member_index);
                break;
            }
        }
        entry->infos.available_slots = open_slots_of(entry->infos);
        ++entry->infos.revision;
        refresh_cached_join_verdicts(*entry, false);

        lobby_destroy notice;
        notice.lobby_id = admission.lobby_id;
        notice.incarnation = admission.incarnation;
        notice.revision = entry->infos.revision;
        notice.reason = static_cast<i32>(EOS_ELobbyMemberStatus::EOS_LMS_KICKED);
        byte_writer terminal;
        serialize(terminal, notice);
        publish_to(peer, message_type::lobby_destroy, terminal,
                   notice.lobby_id, notice.incarnation, notice.revision);
        broadcast_lobby(*entry);
        fire_member_status(callbacks_, this, admission.lobby_id, peer,
                           EOS_ELobbyMemberStatus::EOS_LMS_DISCONNECTED);
        // RoR2 subscribes to LobbyUpdateReceived, but not the more specific member-status
        // notification. Mirror authoritative roster mutations through the generic update
        // channel so its retained local details handle is refreshed on a later Tick.
        fire_lobby_update(callbacks_, this, admission.lobby_id);
    }
}

void sdk_lobby::join_lobby(const EOS_Lobby_JoinLobbyOptions* options, void* client_data,
                           EOS_Lobby_OnJoinLobbyCallback delegate) {
    if (delegate == 0) {
        return;
    }
    if (options != 0 &&
        !version_ok(options->ApiVersion, EOS_LOBBY_JOINLOBBY_API_LATEST)) {
        deliver_id(cb_join, sizeof(EOS_Lobby_JoinLobbyCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_IncompatibleVersion, std::string());
        return;
    }
    if (options != 0 && options->ApiVersion >= joinlobby_with_local_rtc_options &&
        !lobby_local_rtc_options_version_ok(options->LocalRTCOptions)) {
        deliver_id(cb_join, sizeof(EOS_Lobby_JoinLobbyCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_IncompatibleVersion, std::string());
        return;
    }
    const details_object* details =
        (options != 0) ? details_.find(options->LobbyDetailsHandle) : 0;
    if (details == 0 || !is_local_user(options->LocalUserId)) {
        deliver_id(cb_join, sizeof(EOS_Lobby_JoinLobbyCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_InvalidParameters, std::string());
        return;
    }
    const lobby_infos& target = *details_infos(options->LobbyDetailsHandle);
    if (find_lobby(target.lobby_id) != 0) {
        deliver_id(cb_join, sizeof(EOS_Lobby_JoinLobbyCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_Lobby_PresenceLobbyExists, target.lobby_id);
        return;
    }
    if (pending_joins_.size() + quarantined_join_cleanups_.size() >= max_join_operations_) {
        deliver_id(cb_join, sizeof(EOS_Lobby_JoinLobbyCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_TooManyRequests, target.lobby_id);
        return;
    }
    if (!connect_.is_known_peer(target.owner_id)) {
        deliver_id(cb_join, sizeof(EOS_Lobby_JoinLobbyCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_Lobby_NotOwner, target.lobby_id);
        return;
    }

    start_join(target, options->LocalUserId, {}, details->by_accept,
               sizeof(EOS_Lobby_JoinLobbyCallbackInfo), client_data,
               reinterpret_cast<completion_delegate>(delegate));
}

void sdk_lobby::join_lobby_by_id(const EOS_Lobby_JoinLobbyByIdOptions* options, void* client_data,
                                 EOS_Lobby_OnJoinLobbyByIdCallback delegate) {
    if (delegate == 0) {
        return;
    }
    if (options != 0 &&
        !version_ok(options->ApiVersion, EOS_LOBBY_JOINLOBBYBYID_API_LATEST)) {
        deliver_id(cb_join, sizeof(EOS_Lobby_JoinLobbyByIdCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_IncompatibleVersion, std::string());
        return;
    }
    if (options != 0 && options->ApiVersion >= joinlobbybyid_with_local_rtc_options &&
        !lobby_local_rtc_options_version_ok(options->LocalRTCOptions)) {
        deliver_id(cb_join, sizeof(EOS_Lobby_JoinLobbyByIdCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_IncompatibleVersion, std::string());
        return;
    }
    if (options == 0 || options->LobbyId == 0 || !is_local_user(options->LocalUserId)) {
        deliver_id(cb_join, sizeof(EOS_Lobby_JoinLobbyByIdCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_InvalidParameters, std::string());
        return;
    }
    const std::string lobby_id = options->LobbyId;
    if (!bounded_nonempty_string(lobby_id, max_wire_lobby_id_length)) {
        deliver_id(cb_join, sizeof(EOS_Lobby_JoinLobbyByIdCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_InvalidParameters, lobby_id);
        return;
    }
    if (find_lobby(lobby_id) != 0) {
        deliver_id(cb_join, sizeof(EOS_Lobby_JoinLobbyByIdCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_Lobby_PresenceLobbyExists, lobby_id);
        return;
    }

    std::set<std::string> peers = connected_peers_;
    peers.erase(settings_.product_user_id());
    if (peers.empty()) {
        deliver_id(cb_join, sizeof(EOS_Lobby_JoinLobbyByIdCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_NotFound, lobby_id);
        return;
    }
    if (pending_joins_.size() + quarantined_join_cleanups_.size() >= max_join_operations_) {
        deliver_id(cb_join, sizeof(EOS_Lobby_JoinLobbyByIdCallbackInfo),
                   reinterpret_cast<completion_delegate>(delegate), client_data,
                   EOS_EResult::EOS_TooManyRequests, lobby_id);
        return;
    }

    lobby_infos target;
    target.lobby_id = lobby_id;
    start_join(std::move(target), options->LocalUserId, std::move(peers), false,
               sizeof(EOS_Lobby_JoinLobbyByIdCallbackInfo), client_data,
               reinterpret_cast<completion_delegate>(delegate));
}

void sdk_lobby::start_join(lobby_infos target, EOS_ProductUserId local_user,
                           std::set<std::string> probe_peers, bool by_accept,
                           std::size_t info_size, void* client_data,
                           completion_delegate delegate) {
    lobby joining;
    joining.local_user = local_user->id_str;
    joining.local_membership_epoch = allocate_membership_epoch();
    joining.infos = std::move(target);

    std::unique_ptr<frame_result> result(new frame_result());
    void* payload = result->create_callback(cb_join, info_size, delegate);
    common_completion_prefix* prefix = static_cast<common_completion_prefix*>(payload);
    prefix->client_data = client_data;
    char** id_field = reinterpret_cast<char**>(static_cast<char*>(payload) +
                                               sizeof(common_completion_prefix));
    *id_field = const_cast<char*>(duplicate(joining.infos.lobby_id));
    pending_join pending;
    pending.request.request_id = allocate_request_id();
    pending.request.lobby_id = joining.infos.lobby_id;
    pending.probing_by_id = !probe_peers.empty();
    pending.request.by_id = pending.probing_by_id;
    pending.request.by_accept = by_accept;
    pending.request.incarnation = pending.probing_by_id ? 0 : joining.infos.incarnation;
    pending.request.member.user_id = joining.local_user;
    pending.local_membership_epoch = joining.local_membership_epoch;
    pending.target_authority = joining.infos.owner_id;
    pending.awaiting_probe_peers = std::move(probe_peers);
    pending.deadline = std::chrono::steady_clock::now() + join_timeout;
    frame_result* const pending_result = result.get();
    pending_joins_.emplace(pending_result, std::move(pending));
    if (!callbacks_.add_callback(this, std::move(result))) {
        return;
    }
    std::map<frame_result*, pending_join>::iterator retained =
        pending_joins_.find(pending_result);
    if (retained == pending_joins_.end()) {
        return;
    }
    lobbies_.emplace(retained->second.request.lobby_id, std::move(joining));
    send_pending_join(retained->second);
}

bool sdk_lobby::on_lobby_join_request(const net_envelope& message) {
    byte_reader reader(message.payload.data(), message.payload.size());
    lobby_join_request request;
    if (!deserialize(reader, request) || !reader.at_end() || request.request_id == 0 ||
        request.incarnation == 0 ||
        !bounded_nonempty_string(request.lobby_id, max_wire_lobby_id_length) ||
        !valid_wire_member(request.member, false, true)) {
        return true;
    }
    const join_cache_key cache_key(message.source_id, request.request_id);
    std::map<join_cache_key, join_cache_entry>::const_iterator cached =
        join_response_cache_.find(cache_key);
    lobby_join_response answer;
    answer.request_id = request.request_id;
    answer.lobby_id = request.lobby_id;
    answer.player_id = message.source_id;
    if (cached != join_response_cache_.end()) {
        if (cached->second.request_payload == message.payload) {
            answer = cached->second.response;
            if (answer.reason == static_cast<i32>(EOS_EResult::EOS_Success)) {
                lobby* current = find_lobby(answer.lobby_id);
                if (current == 0 || current->local_state != lobby::hosting ||
                    current->infos.incarnation != request.incarnation ||
                    find_member(current->infos, message.source_id) == 0) {
                    // A kick, teardown, or same-id recreation supersedes the old admission.
                    // Graceful ownership transfer is blocked while an admission is
                    // provisional, so a former host never needs to relay a lost success.
                    answer.reason = static_cast<i32>(EOS_EResult::EOS_NotFound);
                    answer.has_infos = false;
                    answer.infos = lobby_infos();
                } else if (current->infos.revision > answer.infos.revision) {
                    // Preserve the cached admission verdict but carry the newest snapshot in
                    // the response itself. A separate correction could otherwise arrive first
                    // and be discarded while the receiver is still in its joining state.
                    answer.infos = public_network_snapshot(current->infos);
                }
            }
        } else {
            answer.reason = static_cast<i32>(EOS_EResult::EOS_InvalidParameters);
        }
        byte_writer cached_writer;
        serialize(cached_writer, answer);
        send_to(message.source_id, message_type::lobby_join_response, cached_writer);
        return true;
    }

    // Exact retries are answered from the cache above. Accepted operation IDs remain in a
    // bounded connection-scoped replay window, so an evicted Join/Leave/update cannot execute
    // again. Unseen IDs may arrive modestly out of order across operations and lobbies.
    if (request_id_stale(message.source_id, request.request_id)) {
        answer.reason = static_cast<i32>(EOS_EResult::EOS_InvalidParameters);
        byte_writer replay_writer;
        serialize(replay_writer, answer);
        send_to(message.source_id, message_type::lobby_join_response, replay_writer);
        return true;
    }

    lobby* entry = find_lobby(request.lobby_id);
    bool added = false;
    request.member.user_id = message.source_id;
    const bool known_peer = connect_.is_known_peer(message.source_id);
    if (!known_peer) {
        answer.reason = static_cast<i32>(EOS_EResult::EOS_Lobby_NotOwner);
    } else if (entry == 0 || entry->local_state != lobby::hosting ||
               entry->infos.incarnation != request.incarnation) {
        answer.reason = static_cast<i32>(EOS_EResult::EOS_NotFound);
    } else if (!reserve_request_id(message.source_id, request.request_id)) {
        answer.reason = static_cast<i32>(EOS_EResult::EOS_InvalidParameters);
    } else if (request.by_id &&
               (!entry->infos.allow_join_by_id ||
                entry->infos.permission_level != static_cast<i32>(
                    EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED))) {
        // JoinLobbyById probes currently fan out across authenticated peers. Until an invite or
        // presence proof binds the request to its intended authority, restricted admission must
        // fail closed even when the host opted into the public by-id API.
        answer.reason = static_cast<i32>(EOS_EResult::EOS_Lobby_NotAllowed);
    } else if (find_member(entry->infos, message.source_id) != 0) {
        bool admission_pending = false;
        const join_cache_key first_for_peer(message.source_id, 0);
        for (auto provisional = provisional_joins_.lower_bound(first_for_peer);
             provisional != provisional_joins_.end() &&
             provisional->first.first == message.source_id; ++provisional) {
            if (provisional->second.lobby_id == request.lobby_id &&
                provisional->second.incarnation == request.incarnation) {
                admission_pending = true;
                break;
            }
        }
        // An exact retry was answered from its cache above. A different request cannot claim
        // an unconfirmed seat because its ACK would not prove delivery of the first verdict.
        if (admission_pending) {
            answer.reason = static_cast<i32>(EOS_EResult::EOS_AlreadyPending);
        } else {
            answer.reason = static_cast<i32>(EOS_EResult::EOS_Success);
        }
    } else if (!request.by_id && !open_without_invite(entry->infos, request.by_accept)) {
        answer.reason = static_cast<i32>(EOS_EResult::EOS_Lobby_NotAllowed);
    } else if (entry->infos.members.size() >= entry->infos.max_members) {
        answer.reason = static_cast<i32>(EOS_EResult::EOS_Lobby_TooManyPlayers);
    } else if (provisional_joins_.size() >= max_join_cache_entries) {
        answer.reason = static_cast<i32>(EOS_EResult::EOS_TooManyRequests);
    } else {
        request.member.revision = entry->infos.revision + 1;
        entry->infos.members.push_back(request.member);
        entry->infos.available_slots = open_slots_of(entry->infos);
        ++entry->infos.revision;
        answer.reason = static_cast<i32>(EOS_EResult::EOS_Success);
        added = true;
    }
    if (answer.reason == static_cast<i32>(EOS_EResult::EOS_Success)) {
        answer.has_infos = true;
        answer.infos = public_network_snapshot(entry->infos);
    }

    bound_join_cache_for_peer(message.source_id);
    byte_writer writer;
    serialize(writer, answer);
    byte_writer snapshot;
    if (added) {
        serialize(snapshot, answer.infos);
    }
    join_response_cache_.emplace(cache_key, join_cache_entry{message.payload, std::move(answer)});
    join_response_order_.push_back(cache_key);
    if (added) {
        provisional_join admission;
        admission.lobby_id = request.lobby_id;
        admission.incarnation = request.incarnation;
        admission.member_revision = request.member.revision;
        admission.deadline =
            std::chrono::steady_clock::now() + provisional_join_timeout;
        provisional_joins_[cache_key] = std::move(admission);
    }
    send_to(message.source_id, message_type::lobby_join_response, writer);
    if (added) {
        broadcast_to_members(*entry, message_type::lobby_infos, snapshot, message.source_id);
        fire_member_status(callbacks_, this, entry->infos.lobby_id, message.source_id,
                           EOS_ELobbyMemberStatus::EOS_LMS_JOINED);
        fire_lobby_update(callbacks_, this, entry->infos.lobby_id);
    }
    return true;
}

bool sdk_lobby::on_lobby_join_probe_request(const net_envelope& message) {
    byte_reader reader(message.payload.data(), message.payload.size());
    lobby_join_probe_request probe;
    if (!deserialize(reader, probe) || !reader.at_end() || probe.request_id == 0 ||
        !bounded_nonempty_string(probe.lobby_id, max_wire_lobby_id_length) ||
        !valid_wire_member(probe.member, false, true)) {
        return true;
    }
    lobby_join_probe_response answer;
    answer.request_id = probe.request_id;
    lobby* entry = find_lobby(probe.lobby_id);
    if (!connect_.is_known_peer(message.source_id)) {
        answer.reason = static_cast<i32>(EOS_EResult::EOS_Lobby_NotOwner);
    } else if (entry == 0 || entry->local_state != lobby::hosting) {
        answer.reason = static_cast<i32>(EOS_EResult::EOS_NotFound);
    } else if (!entry->infos.allow_join_by_id ||
               entry->infos.permission_level != static_cast<i32>(
                   EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED)) {
        answer.reason = static_cast<i32>(EOS_EResult::EOS_Lobby_NotAllowed);
    } else if (entry->infos.members.size() >= entry->infos.max_members &&
               find_member(entry->infos, message.source_id) == 0) {
        answer.reason = static_cast<i32>(EOS_EResult::EOS_Lobby_TooManyPlayers);
    } else {
        answer.reason = static_cast<i32>(EOS_EResult::EOS_Success);
        answer.incarnation = entry->infos.incarnation;
    }
    byte_writer writer;
    serialize(writer, answer);
    send_to(message.source_id, message_type::lobby_join_probe_response, writer);
    return true;
}

bool sdk_lobby::on_lobby_join_probe_response(const net_envelope& message) {
    byte_reader reader(message.payload.data(), message.payload.size());
    lobby_join_probe_response answer;
    if (!deserialize(reader, answer) || !reader.at_end() || answer.request_id == 0 ||
        !valid_join_result(answer.reason)) {
        return true;
    }
    std::map<frame_result*, pending_join>::iterator it = pending_joins_.begin();
    for (; it != pending_joins_.end(); ++it) {
        pending_join& pending = it->second;
        if (pending.request.request_id != answer.request_id || !pending.probing_by_id ||
            pending.awaiting_probe_peers.erase(message.source_id) == 0) {
            continue;
        }
        const EOS_EResult reason = static_cast<EOS_EResult>(answer.reason);
        if (reason == EOS_EResult::EOS_Success && answer.incarnation != 0) {
            pending.eligible_incarnations.emplace(message.source_id, answer.incarnation);
        } else if (reason == EOS_EResult::EOS_Success) {
            pending.best_error = preferred_probe_error(
                pending.best_error, EOS_EResult::EOS_InvalidParameters);
        } else {
            pending.best_error = preferred_probe_error(pending.best_error, reason);
        }
        if (pending.awaiting_probe_peers.empty()) {
            advance_join_probe(*it->first, false);
        }
        break;
    }
    return true;
}

bool sdk_lobby::on_lobby_join_response(const net_envelope& message) {
    byte_reader reader(message.payload.data(), message.payload.size());
    lobby_join_response answer;
    if (!deserialize(reader, answer) || !reader.at_end() || answer.request_id == 0 ||
        !valid_join_result(answer.reason) ||
        (answer.reason == static_cast<i32>(EOS_EResult::EOS_Success)) != answer.has_infos) {
        return true;
    }
    if (!bounded_nonempty_string(answer.lobby_id, max_wire_lobby_id_length) ||
        answer.player_id != settings_.product_user_id()) {
        return true;
    }
    std::map<frame_result*, pending_join>::iterator it = pending_joins_.begin();
    for (; it != pending_joins_.end(); ++it) {
        const pending_join& pending = it->second;
        if (pending.request.request_id != answer.request_id || pending.probing_by_id ||
            pending.request.lobby_id != answer.lobby_id ||
            pending.target_authority != message.source_id) {
            continue;
        }
        const EOS_EResult reason = static_cast<EOS_EResult>(answer.reason);
        complete_pending_join(*it->first, reason, answer.has_infos ? &answer.infos : 0,
                              message.source_id);
        break;
    }
    return true;
}

bool sdk_lobby::on_lobby_join_ack(const net_envelope& message) {
    byte_reader reader(message.payload.data(), message.payload.size());
    lobby_join_ack acknowledgement;
    if (!deserialize(reader, acknowledgement) || !reader.at_end() ||
        acknowledgement.request_id == 0 || acknowledgement.incarnation == 0 ||
        !bounded_nonempty_string(acknowledgement.lobby_id,
                                 max_wire_lobby_id_length) ||
        !connect_.is_known_peer(message.source_id)) {
        return true;
    }
    const join_cache_key key(message.source_id, acknowledgement.request_id);
    std::map<join_cache_key, provisional_join>::iterator provisional =
        provisional_joins_.find(key);
    bool accepted = false;
    if (provisional != provisional_joins_.end() &&
        provisional->second.lobby_id == acknowledgement.lobby_id &&
        provisional->second.incarnation == acknowledgement.incarnation) {
        lobby* entry = find_lobby(acknowledgement.lobby_id);
        const lobby_member* member = entry != 0 ? find_member(entry->infos, message.source_id) : 0;
        if (entry != 0 && entry->local_state == lobby::hosting &&
            entry->infos.incarnation == acknowledgement.incarnation && member != 0 &&
            member->revision == provisional->second.member_revision) {
            provisional_joins_.erase(provisional);
            accepted = true;
        }
    } else {
        // ACKs are retried until an echo is received. Once the provisional record is gone, an
        // exact cached success plus the still-present member makes duplicate ACKs idempotent.
        std::map<join_cache_key, join_cache_entry>::const_iterator cached =
            join_response_cache_.find(key);
        lobby* entry = find_lobby(acknowledgement.lobby_id);
        accepted = cached != join_response_cache_.end() &&
                   cached->second.response.reason ==
                       static_cast<i32>(EOS_EResult::EOS_Success) &&
                   cached->second.response.lobby_id == acknowledgement.lobby_id &&
                   cached->second.response.infos.incarnation ==
                       acknowledgement.incarnation &&
                   entry != 0 && entry->infos.incarnation == acknowledgement.incarnation &&
                   find_member(entry->infos, message.source_id) != 0;
    }
    if (accepted) {
        byte_writer response;
        serialize(response, acknowledgement);
        send_to(message.source_id, message_type::lobby_join_ack_response, response);
    }
    return true;
}

bool sdk_lobby::on_lobby_join_ack_response(const net_envelope& message) {
    byte_reader reader(message.payload.data(), message.payload.size());
    lobby_join_ack acknowledgement;
    if (!deserialize(reader, acknowledgement) || !reader.at_end() ||
        acknowledgement.request_id == 0 || acknowledgement.incarnation == 0 ||
        !bounded_nonempty_string(acknowledgement.lobby_id,
                                 max_wire_lobby_id_length)) {
        return true;
    }
    std::map<std::string, pending_join_ack>::iterator pending =
        pending_join_acks_.find(acknowledgement.lobby_id);
    if (pending != pending_join_acks_.end() &&
        pending->second.target_authority == message.source_id &&
        pending->second.ack.request_id == acknowledgement.request_id &&
        pending->second.ack.incarnation == acknowledgement.incarnation) {
        const u64 membership_epoch = pending->second.local_membership_epoch;
        for (std::map<frame_result*, pending_join>::iterator join =
                 pending_joins_.begin();
             join != pending_joins_.end(); ++join) {
            if (!join->second.awaiting_ack || join->first->done() ||
                join->second.request.request_id != acknowledgement.request_id ||
                join->second.request.lobby_id != acknowledgement.lobby_id ||
                join->second.request.incarnation != acknowledgement.incarnation) {
                continue;
            }
            lobby* entry = find_lobby(acknowledgement.lobby_id);
            if (entry == 0 || entry->local_membership_epoch != membership_epoch ||
                entry->infos.incarnation != acknowledgement.incarnation ||
                find_member(entry->infos, settings_.product_user_id()) == 0) {
                break;
            }
            join->second.acknowledgement_confirmed = true;
            join->second.admission_confirmed = true;
            erase_pending_join_ack(acknowledgement.lobby_id, membership_epoch,
                                   acknowledgement.incarnation);
            if (!complete_hidden_join_if_proven(*join->first, join->second,
                                                *entry)) {
                // An ACK echo confirms that the original host committed the seat, but it does
                // not choose between conflicting signed state at the same or a later revision.
                // Keep the admission hidden and seek explicit removal/convergence proof.
                // Retain the confirmed-ACK fact until a dominating direct record arrives or
                // the ordinary ACK deadline moves this admission into cleanup.
                if (join->second.cleaning_after_ack_timeout &&
                    authority_available(*entry)) {
                    send_pending_join_cleanup(join->second);
                }
            }
            break;
        }
    }
    return true;
}

} // namespace eosr
