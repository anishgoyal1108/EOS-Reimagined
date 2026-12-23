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
        // The same revision with other content is a contradiction and never a proof of a handover.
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
    // Checked in full and sent by the authority, so a newer one settles what the overflow left open.
    resolve_deferred_authority_snapshot_overflow(entry, authority, infos.revision);

    // A key is in one of the two stores only, so the public snapshot replaces a private copy.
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
        // The snapshot is newer than every record kept from this source.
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
    // A valid roster without us proves that we are out, and may settle an overflow too.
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
            // A terminal newer than every discarded candidate is proof, even if it came before the handover.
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
            // Which discarded snapshot was right is unknown, so a newer one from the authority is needed.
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
                // A new authority's roster without us proves absence, even if it came before the handover.
                if (!accept_authoritative_absence_snapshot(entry, next, authority)) {
                    continue;
                }
                terminal.lobby_id = next.lobby_id;
                terminal.incarnation = next.incarnation;
                terminal.revision = next.revision;
                terminal.reason = static_cast<i32>(EOS_ELobbyMemberStatus::EOS_LMS_KICKED);
                return true;
            }
            // A record that fails validation is dropped, so it cannot hide a proof from that authority.
            install_authoritative_snapshot(entry, next, authority, false);
            // The snapshot may name another owner, whose record has to win over a later disconnect.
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
        // A record of a future owner may come first; it is kept until the handovers before it are known.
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
            // A replay counts as proof too when it is newer than every candidate seen before.
            resolve_deferred_authority_snapshot_overflow(*entry, message.source_id,
                                                         infos.revision);
        } else {
            // One revision with two contents: the membership stays hidden until a newer record settles it.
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
            // An absence has to pass the same checks for every member that stays.
            if (!accept_authoritative_absence_snapshot(*entry, infos,
                                                       message.source_id)) {
                // Kept, so that another snapshot of this revision cannot settle the matter later.
                retain_deferred_authority_snapshot(*entry, message.source_id, infos);
                return true;
            }
            retain_deferred_authority_snapshot(*entry, message.source_id, infos);
        } else {
            // The marker goes only after the replacement has passed every check.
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
    if (entry->local_state == lobby::joining) {
        // A terminal of a future owner waits until the handovers say whether it had the authority.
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
