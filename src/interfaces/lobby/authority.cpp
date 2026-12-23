#include "interfaces/lobby.h"

#include <algorithm>

#include "core/settings.h"
#include "interfaces/lobby/shared.h"
#include "net/wire.h"

namespace eosr {

namespace {

const std::size_t max_deferred_authority_snapshots_per_source = 16;

} // namespace

bool sdk_lobby::valid_authoritative_snapshot_transition(
    const lobby& entry, const lobby_infos& infos, const std::string& authority,
    bool allow_equal, bool require_local_member) const {
    if (!validate_network_lobby(infos, false) || infos.lobby_id != entry.infos.lobby_id ||
        infos.incarnation != entry.infos.incarnation ||
        entry.infos.owner_id != authority ||
        (require_local_member &&
         find_member_const(infos.members, settings_.product_user_id()) == 0) ||
        infos.revision < entry.infos.revision ||
        (!allow_equal && infos.revision == entry.infos.revision)) {
        return false;
    }
    for (std::size_t i = 0; i < infos.members.size(); ++i) {
        const lobby_member* previous =
            find_member_const(entry.infos.members, infos.members[i].user_id);
        if (previous == 0) {
            continue;
        }
        const bool record_changed = previous->platform != infos.members[i].platform ||
                                    !same_member_attributes(*previous, infos.members[i]);
        if (infos.members[i].revision < previous->revision ||
            (record_changed && infos.members[i].revision <= previous->revision)) {
            return false;
        }
    }
    return true;
}

bool sdk_lobby::install_authoritative_snapshot(lobby& entry, const lobby_infos& infos,
                                               const std::string& authority,
                                               bool allow_equal) {
    if (!valid_authoritative_snapshot_transition(entry, infos, authority, allow_equal,
                                                 true)) {
        return false;
    }
    if (infos.revision == entry.infos.revision) {
        // Equal revisions are idempotent replay only. Accepting changed content here would let an
        // authenticated but contradictory response claim that a handoff was installed even though
        // the local snapshot (correctly) remains unchanged.
        if (!same_wire_lobby_snapshot(entry.infos, infos)) {
            return false;
        }
        return accept_direct_authority_snapshot_ordering(entry, infos, authority);
    }
    if (!accept_direct_authority_snapshot_ordering(entry, infos, authority)) {
        return false;
    }

    const lobby_infos previous = entry.infos;
    const lobby::local_state_kind previous_local_state = entry.local_state;
    const bool preserve_hidden_state = previous_local_state == lobby::quarantined ||
                                       previous_local_state == lobby::admitting;
    const bool suppress_notifications =
        preserve_hidden_state || entry.suppress_notifications_until_join_callback;
    entry.infos = infos;
    entry.local_state = preserve_hidden_state
                            ? previous_local_state
                            : ((infos.owner_id == settings_.product_user_id()) ? lobby::hosting
                                                                              : lobby::joined);
    if (!preserve_hidden_state && entry.local_state == lobby::hosting &&
        previous_local_state != lobby::hosting) {
        entry.host_tenure_start_revision = infos.revision;
    }
    if (preserve_hidden_state && infos.owner_id != previous.owner_id) {
        mark_hidden_join_admission_confirmed(entry);
    }
    // This snapshot has passed all semantic and monotonic validation while its sender was the
    // current authority. If it is newer than every discarded future-owner candidate, it is the
    // unambiguous proof required to retire that source's overflow marker.
    resolve_deferred_authority_snapshot_overflow(entry, authority, infos.revision);

    // Visibility transitions can arrive as an authoritative broadcast before the matching
    // mutation response. A key is present in exactly one visibility store, so the public snapshot
    // immediately dominates any retained process-local PRIVATE copy.
    for (std::size_t i = 0; i < entry.infos.attributes.size(); ++i) {
        remove_attribute(entry.private_lobby_attributes, entry.infos.attributes[i].key);
    }
    const lobby_member* local_member = find_member_const(entry.infos.members, entry.local_user);
    if (local_member != 0) {
        for (std::size_t i = 0; i < local_member->attributes.size(); ++i) {
            remove_attribute(entry.private_member_attributes, local_member->attributes[i].key);
        }
    }

    if (!suppress_notifications) {
        for (std::size_t i = 0; i < infos.members.size(); ++i) {
            const lobby_member* was =
                find_member_const(previous.members, infos.members[i].user_id);
            if (was == 0) {
                fire_member_status(callbacks_, this, infos.lobby_id, infos.members[i].user_id,
                                   EOS_ELobbyMemberStatus::EOS_LMS_JOINED);
            } else if (!same_member_attributes(*was, infos.members[i])) {
                fire_member_update(callbacks_, this, infos.lobby_id, infos.members[i].user_id);
            }
        }
        for (std::size_t i = 0; i < previous.members.size(); ++i) {
            if (find_member_const(infos.members, previous.members[i].user_id) == 0) {
                fire_member_status(callbacks_, this, infos.lobby_id,
                                   previous.members[i].user_id,
                                   EOS_ELobbyMemberStatus::EOS_LMS_LEFT);
            }
        }
        if (!infos.owner_id.empty() && infos.owner_id != previous.owner_id) {
            fire_member_status(callbacks_, this, infos.lobby_id, infos.owner_id,
                               EOS_ELobbyMemberStatus::EOS_LMS_PROMOTED);
        }
        fire_lobby_update(callbacks_, this, infos.lobby_id);
    }
    return true;
}

u64 sdk_lobby::deferred_authority_snapshot_high_watermark(
    const lobby& entry, const std::string& source) const {
    u64 high = 0;
    std::map<std::string, std::map<u64, lobby_infos> >::const_iterator retained =
        entry.deferred_authority_snapshots.find(source);
    if (retained != entry.deferred_authority_snapshots.end() &&
        !retained->second.empty()) {
        high = retained->second.rbegin()->first;
    }
    std::map<std::string, u64>::const_iterator overflow =
        entry.deferred_authority_snapshot_overflow_revisions.find(source);
    if (overflow != entry.deferred_authority_snapshot_overflow_revisions.end()) {
        high = std::max(high, overflow->second);
    }
    return high;
}

bool sdk_lobby::resolve_deferred_authority_snapshot_overflow(
    lobby& entry, const std::string& source, u64 authoritative_revision) {
    std::map<std::string, u64>::iterator overflow =
        entry.deferred_authority_snapshot_overflow_revisions.find(source);
    if (overflow == entry.deferred_authority_snapshot_overflow_revisions.end() ||
        authoritative_revision <= deferred_authority_snapshot_high_watermark(entry, source)) {
        return false;
    }
    entry.deferred_authority_snapshots.erase(source);
    entry.deferred_authority_snapshot_overflow_revisions.erase(overflow);
    return true;
}

bool sdk_lobby::accept_direct_authority_snapshot_ordering(
    lobby& entry, const lobby_infos& infos, const std::string& authority) {
    std::map<std::string, std::map<u64, lobby_infos> >::iterator source_candidates =
        entry.deferred_authority_snapshots.find(authority);
    if (source_candidates != entry.deferred_authority_snapshots.end()) {
        std::map<u64, lobby_infos>::const_iterator same_revision =
            source_candidates->second.find(infos.revision);
        if (same_revision != source_candidates->second.end() &&
            !same_wire_lobby_snapshot(same_revision->second, infos)) {
            // Authenticated content disagreement at one revision is ambiguity, not a replay.
            entry.deferred_authority_snapshot_overflow_revisions[authority] =
                std::max(deferred_authority_snapshot_high_watermark(entry, authority),
                         infos.revision);
        }
    }

    const u64 snapshot_high_watermark =
        deferred_authority_snapshot_high_watermark(entry, authority);
    const bool source_overflow =
        entry.deferred_authority_snapshot_overflow_revisions.count(authority) != 0;
    if (source_overflow && infos.revision <= snapshot_high_watermark) {
        return false;
    }

    const bool changes_owner = infos.owner_id != authority;
    std::map<std::string, lobby_destroy>::iterator retained_terminal =
        entry.deferred_authority_terminals.find(authority);
    const bool matching_terminal =
        retained_terminal != entry.deferred_authority_terminals.end() &&
        retained_terminal->second.incarnation == infos.incarnation;
    if (changes_owner &&
        (infos.revision < snapshot_high_watermark ||
         (matching_terminal && retained_terminal->second.revision > infos.revision))) {
        // Switching away from the signing source would strand a newer authenticated record.
        return false;
    }

    resolve_deferred_authority_snapshot_overflow(entry, authority, infos.revision);
    if (changes_owner) {
        // Every retained source record is now dominated (equal-revision snapshots win the drain's
        // established tie policy). Retire them before the source ceases to be current authority.
        entry.deferred_authority_snapshots.erase(authority);
        if (matching_terminal && retained_terminal->second.revision <= infos.revision) {
            entry.deferred_authority_terminals.erase(retained_terminal);
        }
    }
    return true;
}

bool sdk_lobby::accept_authoritative_absence_snapshot(
    lobby& entry, const lobby_infos& infos, const std::string& authority) {
    if (find_member_const(infos.members, settings_.product_user_id()) != 0 ||
        !valid_authoritative_snapshot_transition(entry, infos, authority, false, false)) {
        return false;
    }
    std::map<std::string, u64>::const_iterator overflow =
        entry.deferred_authority_snapshot_overflow_revisions.find(authority);
    if (overflow != entry.deferred_authority_snapshot_overflow_revisions.end() &&
        infos.revision <= deferred_authority_snapshot_high_watermark(entry, authority)) {
        return false;
    }
    // A semantically valid signed roster that omits us is terminal authority proof. When it also
    // dominates every discarded candidate, it resolves the overflow before the caller retires the
    // hidden or visible membership.
    resolve_deferred_authority_snapshot_overflow(entry, authority, infos.revision);
    return true;
}

void sdk_lobby::retain_deferred_authority_snapshot(lobby& entry,
                                                    const std::string& source,
                                                    const lobby_infos& infos) {
    std::map<u64, lobby_infos>& retained =
        entry.deferred_authority_snapshots[source];
    std::map<u64, lobby_infos>::iterator same_revision = retained.find(infos.revision);
    if (same_revision != retained.end()) {
        if (!same_wire_lobby_snapshot(same_revision->second, infos)) {
            entry.deferred_authority_snapshot_overflow_revisions[source] =
                std::max(deferred_authority_snapshot_high_watermark(entry, source),
                         infos.revision);
        }
        return;
    }
    if (retained.size() >= max_deferred_authority_snapshots_per_source) {
        entry.deferred_authority_snapshot_overflow_revisions[source] =
            std::max(deferred_authority_snapshot_high_watermark(entry, source),
                     infos.revision);
        return;
    }
    retained[infos.revision] = infos;
}

bool sdk_lobby::drain_deferred_authority_records(lobby& entry, lobby_destroy& terminal) {
    for (;;) {
        const std::string authority = entry.infos.owner_id;
        std::map<std::string, u64>::iterator overflow =
            entry.deferred_authority_snapshot_overflow_revisions.find(authority);
        if (overflow != entry.deferred_authority_snapshot_overflow_revisions.end()) {
            // Candidate history from this future owner overflowed before its authority was known.
            // A retained terminal beyond every discarded candidate is an unambiguous direct proof
            // once the predecessor chain names this source, even if the terminal arrived first.
            std::map<std::string, lobby_destroy>::iterator retained_terminal =
                entry.deferred_authority_terminals.find(authority);
            if (retained_terminal != entry.deferred_authority_terminals.end() &&
                retained_terminal->second.incarnation == entry.infos.incarnation &&
                retained_terminal->second.revision > entry.infos.revision &&
                retained_terminal->second.revision >
                    deferred_authority_snapshot_high_watermark(entry, authority)) {
                terminal = retained_terminal->second;
                entry.deferred_authority_terminals.erase(retained_terminal);
                entry.deferred_authority_snapshots.erase(authority);
                entry.deferred_authority_snapshot_overflow_revisions.erase(overflow);
                return true;
            }
            // Do not guess which discarded snapshot branch was valid. A later semantically
            // accepted directly-authoritative snapshot (or newer terminal) is required.
            return false;
        }

        std::map<std::string, std::map<u64, lobby_infos> >::iterator source_snapshots =
            entry.deferred_authority_snapshots.find(authority);
        if (source_snapshots != entry.deferred_authority_snapshots.end()) {
            std::map<u64, lobby_infos>::iterator candidate =
                source_snapshots->second.begin();
            while (candidate != source_snapshots->second.end()) {
                if (candidate->second.incarnation != entry.infos.incarnation ||
                    candidate->first <= entry.infos.revision) {
                    source_snapshots->second.erase(candidate++);
                } else {
                    ++candidate;
                }
            }
            if (source_snapshots->second.empty()) {
                entry.deferred_authority_snapshots.erase(source_snapshots);
                source_snapshots = entry.deferred_authority_snapshots.end();
            }
        }
        std::map<std::string, lobby_destroy>::iterator terminal_it =
            entry.deferred_authority_terminals.find(authority);

        const bool snapshot_ready =
            source_snapshots != entry.deferred_authority_snapshots.end();
        std::map<u64, lobby_infos>::iterator snapshot;
        if (snapshot_ready) {
            snapshot = source_snapshots->second.end();
            --snapshot;
        }
        const bool terminal_ready =
            terminal_it != entry.deferred_authority_terminals.end() &&
            terminal_it->second.incarnation == entry.infos.incarnation &&
            terminal_it->second.revision > entry.infos.revision;

        if (!terminal_ready && terminal_it != entry.deferred_authority_terminals.end()) {
            entry.deferred_authority_terminals.erase(terminal_it);
            terminal_it = entry.deferred_authority_terminals.end();
        }
        if (terminal_ready &&
            (!snapshot_ready || terminal_it->second.revision > snapshot->first)) {
            terminal = terminal_it->second;
            entry.deferred_authority_terminals.erase(terminal_it);
            return true;
        }

        if (snapshot_ready) {
            const lobby_infos next = snapshot->second;
            source_snapshots->second.erase(snapshot);
            if (source_snapshots->second.empty()) {
                entry.deferred_authority_snapshots.erase(source_snapshots);
            }
            if (find_member_const(next.members, settings_.product_user_id()) == 0) {
                // A signed roster from the authority that the predecessor chain has now selected
                // is portable absence proof even when it arrived before that handoff. Validate
                // every surviving member transition first; omission of the local member is the
                // only relaxation from an installable snapshot.
                if (!accept_authoritative_absence_snapshot(entry, next, authority)) {
                    continue;
                }
                terminal.lobby_id = next.lobby_id;
                terminal.incarnation = next.incarnation;
                terminal.revision = next.revision;
                terminal.reason = static_cast<i32>(EOS_ELobbyMemberStatus::EOS_LMS_KICKED);
                return true;
            }
            if (!install_authoritative_snapshot(entry, next, authority, false)) {
                // The record was authenticated but failed monotonic/member validation. Drop it
                // rather than let one malformed future-owner record suppress a retained terminal
                // or disconnect proof from that same authority.
                continue;
            }
            // install_authoritative_snapshot may name a new owner. Loop before considering a
            // disconnect so an already-authenticated record from that owner wins over later EOF.
            continue;
        }

        if (entry.infos.owner_id != settings_.product_user_id() &&
            connected_peers_.count(entry.infos.owner_id) == 0) {
            if (entry.local_state == lobby::admitting ||
                entry.local_state == lobby::quarantined) {
                return false;
            }
            terminal.lobby_id = entry.infos.lobby_id;
            terminal.incarnation = entry.infos.incarnation;
            terminal.revision = entry.infos.revision + 1;
            terminal.reason = static_cast<i32>(EOS_ELobbyMemberStatus::EOS_LMS_CLOSED);
            return true;
        }
        return false;
    }
}

bool sdk_lobby::on_lobby_infos(const net_envelope& message) {
    byte_reader reader(message.payload.data(), message.payload.size());
    lobby_infos infos;
    if (!deserialize(reader, infos) || !reader.at_end() ||
        !validate_network_lobby(infos, false)) {
        return true;
    }
    lobby* entry = find_lobby(infos.lobby_id);
    if (entry == 0 || entry->local_state == lobby::hosting) {
        return true;
    }
    if (connected_peers_.count(message.source_id) == 0) {
        return true;
    }
    if (entry->local_state == lobby::joining) {
        // Any authenticated future-owner record may overtake the predecessor handoff. Bind it
        // to this exact pending incarnation, then defer authority validation until the signed
        // chain can be drained after the base join response.
        std::map<frame_result*, pending_join>::iterator pending = pending_joins_.begin();
        for (; pending != pending_joins_.end(); ++pending) {
            if (pending->second.request.lobby_id != infos.lobby_id ||
                pending->second.probing_by_id ||
                pending->second.request.incarnation != infos.incarnation) {
                continue;
            }
            retain_deferred_authority_snapshot(*entry, message.source_id, infos);
            break;
        }
        return true;
    }
    if (infos.incarnation != entry->infos.incarnation) {
        return true;
    }
    if (entry->infos.owner_id == message.source_id &&
        infos.revision == entry->infos.revision) {
        if (same_wire_lobby_snapshot(entry->infos, infos)) {
            // An exact idempotent replay is also a valid direct proof if it happens to be
            // newer than every candidate seen before this source gained authority.
            resolve_deferred_authority_snapshot_overflow(*entry, message.source_id,
                                                         infos.revision);
        } else {
            // Equal-revision authenticated content disagreement is equivocation, not a stale
            // replay. Keep the membership hidden until a later direct record dominates it.
            entry->deferred_authority_snapshot_overflow_revisions[message.source_id] =
                std::max(deferred_authority_snapshot_high_watermark(
                             *entry, message.source_id),
                         infos.revision);
        }
        reconsider_hidden_join_after_authority_available(*entry);
        return true;
    }
    const bool current_authority_overflow =
        entry->infos.owner_id == message.source_id &&
        entry->deferred_authority_snapshot_overflow_revisions.count(
            message.source_id) != 0;
    if (current_authority_overflow &&
        infos.revision > deferred_authority_snapshot_high_watermark(
                             *entry, message.source_id)) {
        const bool local_absent =
            find_member_const(infos.members, settings_.product_user_id()) == 0;
        if (local_absent) {
            // Absence is a terminal transition rather than an install, but it must satisfy
            // the same monotonic checks for every surviving member before it can resolve the
            // discarded candidate history.
            if (!accept_authoritative_absence_snapshot(*entry, infos,
                                                       message.source_id)) {
                // Preserve equivocation evidence: a different snapshot at this same revision
                // must not later clear the ambiguity merely because this first one was
                // semantically invalid.
                retain_deferred_authority_snapshot(*entry, message.source_id, infos);
                return true;
            }
            retain_deferred_authority_snapshot(*entry, message.source_id, infos);
        } else {
            // Keep the overflow marker until the replacement has passed semantic validation.
            // A merely wire-valid record must not reopen the hidden commit path.
            if (!install_authoritative_snapshot(*entry, infos, message.source_id, false)) {
                retain_deferred_authority_snapshot(*entry, message.source_id, infos);
                return true;
            }
        }
    } else {
        retain_deferred_authority_snapshot(*entry, message.source_id, infos);
    }
    lobby_destroy terminal;
    if (drain_deferred_authority_records(*entry, terminal)) {
        const std::string lobby_id = entry->infos.lobby_id;
        const u64 incarnation = entry->infos.incarnation;
        const bool was_hidden = !is_game_visible(*entry);
        if (was_hidden) {
            complete_hidden_join_terminal(lobby_id, entry->local_membership_epoch,
                                          incarnation);
        }
        refresh_cached_join_verdicts(*entry, true);
        erase_pending_join_ack(lobby_id, entry->local_membership_epoch, incarnation);
        quarantined_join_cleanups_.erase(lobby_id);
        lobbies_.erase(lobby_id);
        if (!was_hidden) {
            fire_member_status(callbacks_, this, lobby_id, settings_.product_user_id(),
                               static_cast<EOS_ELobbyMemberStatus>(terminal.reason));
        }
        return true;
    }
    reconsider_hidden_join_after_authority_available(*entry);
    if (!authority_available(*entry)) {
        for (std::map<frame_result*, pending_join>::iterator join =
                 pending_joins_.begin();
             join != pending_joins_.end(); ++join) {
            pending_join& pending = join->second;
            if (join->first->done() ||
                (!pending.awaiting_ack && !pending.cleaning_after_ack_timeout) ||
                pending.request.lobby_id != infos.lobby_id ||
                pending.request.incarnation != infos.incarnation ||
                pending.local_membership_epoch != entry->local_membership_epoch) {
                continue;
            }
            if (pending.awaiting_ack && pending.acknowledgement_confirmed) {
                continue;
            }
            if (prepare_join_cleanup(pending)) {
                send_pending_join_cleanup(pending);
            }
        }
        std::map<std::string, pending_join>::iterator unavailable_quarantine =
            quarantined_join_cleanups_.find(infos.lobby_id);
        if (unavailable_quarantine != quarantined_join_cleanups_.end() &&
            unavailable_quarantine->second.local_membership_epoch ==
                entry->local_membership_epoch &&
            unavailable_quarantine->second.request.incarnation ==
                entry->infos.incarnation &&
            prepare_join_cleanup(unavailable_quarantine->second)) {
            send_pending_join_cleanup(unavailable_quarantine->second);
        }
        return true;
    }
    std::map<std::string, pending_join>::iterator quarantine =
        quarantined_join_cleanups_.find(infos.lobby_id);
    if (quarantine != quarantined_join_cleanups_.end() &&
        entry->local_state == lobby::quarantined &&
        entry->local_membership_epoch == quarantine->second.local_membership_epoch &&
        entry->infos.incarnation == quarantine->second.request.incarnation &&
        entry->infos.owner_id != quarantine->second.cleanup_target_authority) {
        if (entry->infos.owner_id == settings_.product_user_id()) {
            close_hosted_lobby(*entry, true);
            lobbies_.erase(infos.lobby_id);
            quarantined_join_cleanups_.erase(quarantine);
        } else if (prepare_join_cleanup(quarantine->second)) {
            quarantine->second.deadline =
                std::chrono::steady_clock::now() + join_cleanup_timeout;
            send_pending_join_cleanup(quarantine->second);
        }
    }
    return true;
}

bool sdk_lobby::on_lobby_destroy(const net_envelope& message) {
    byte_reader reader(message.payload.data(), message.payload.size());
    lobby_destroy notice;
    if (!deserialize(reader, notice) || !reader.at_end() ||
        !bounded_nonempty_string(notice.lobby_id, max_wire_lobby_id_length) ||
        notice.incarnation == 0 || notice.revision == 0 ||
        (notice.reason != static_cast<i32>(EOS_ELobbyMemberStatus::EOS_LMS_KICKED) &&
         notice.reason != static_cast<i32>(EOS_ELobbyMemberStatus::EOS_LMS_CLOSED))) {
        return true;
    }
    lobby* entry = find_lobby(notice.lobby_id);
    if (entry == 0 || entry->local_state == lobby::hosting ||
        connected_peers_.count(message.source_id) == 0) {
        return true;
    }
    if (entry != 0 && entry->local_state == lobby::joining) {
        // Defer any same-incarnation future-owner terminal until the signed handoff chain says
        // whether this source had authority at that revision.
        std::map<frame_result*, pending_join>::iterator pending = pending_joins_.begin();
        for (; pending != pending_joins_.end(); ++pending) {
            if (!pending->second.probing_by_id &&
                pending->second.request.lobby_id == notice.lobby_id &&
                pending->second.request.incarnation == notice.incarnation) {
                std::map<std::string, lobby_destroy>::iterator retained =
                    entry->deferred_authority_terminals.find(message.source_id);
                if (retained == entry->deferred_authority_terminals.end() ||
                    notice.revision > retained->second.revision) {
                    entry->deferred_authority_terminals[message.source_id] = notice;
                }
                return true;
            }
        }
    }
    if (entry->local_state == lobby::joining ||
        entry->infos.incarnation != notice.incarnation) {
        return true;
    }
    std::map<std::string, lobby_destroy>::iterator retained =
        entry->deferred_authority_terminals.find(message.source_id);
    if (retained == entry->deferred_authority_terminals.end() ||
        notice.revision > retained->second.revision) {
        entry->deferred_authority_terminals[message.source_id] = notice;
    }
    lobby_destroy terminal;
    if (drain_deferred_authority_records(*entry, terminal)) {
        const u64 incarnation = entry->infos.incarnation;
        const bool was_hidden = !is_game_visible(*entry);
        if (was_hidden) {
            complete_hidden_join_terminal(notice.lobby_id,
                                          entry->local_membership_epoch,
                                          incarnation);
        }
        refresh_cached_join_verdicts(*entry, true);
        erase_pending_join_ack(notice.lobby_id, entry->local_membership_epoch,
                               incarnation);
        quarantined_join_cleanups_.erase(notice.lobby_id);
        lobbies_.erase(notice.lobby_id);
        if (!was_hidden) {
            // The reason on the wire tells us whether this was a kick aimed at us or closure.
            fire_member_status(callbacks_, this, notice.lobby_id,
                               settings_.product_user_id(),
                               static_cast<EOS_ELobbyMemberStatus>(terminal.reason));
        }
    }
    return true;
}

} // namespace eosr
