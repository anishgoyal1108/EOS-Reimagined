#include "interfaces/lobby.h"

#include <algorithm>

#include "core/settings.h"
#include "interfaces/lobby/shared.h"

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

} // namespace eosr
