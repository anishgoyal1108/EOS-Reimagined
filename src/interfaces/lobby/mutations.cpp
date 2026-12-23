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

void sdk_lobby::send_pending_mutation(pending_mutation& pending) {
    net_envelope envelope;
    envelope.type_tag = static_cast<u16>(pending.request_type);
    envelope.source_id = settings_.product_user_id();
    envelope.dest_id = pending.target_authority;
    envelope.game_id = settings_.product_id();
    envelope.payload = pending.request_payload;
    network_.send(envelope);
    pending.next_retry = std::chrono::steady_clock::now() + retry_interval;
}

void sdk_lobby::begin_remote_leave(lobby& entry, callback_type_id type, std::size_t info_size,
                                   completion_delegate delegate, void* client_data) {
    lobby_member* self = find_member(entry.infos, settings_.product_user_id());
    if (self == 0 || self->revision == 0) {
        deliver_id(type, info_size, delegate, client_data, EOS_EResult::EOS_NotFound,
                   entry.infos.lobby_id);
        return;
    }
    lobby_leave_request request;
    request.request_id = allocate_request_id();
    request.lobby_id = entry.infos.lobby_id;
    request.incarnation = entry.infos.incarnation;
    request.expected_lobby_revision = entry.infos.revision;
    request.expected_member_revision = self->revision;
    byte_writer writer;
    serialize(writer, request);

    std::unique_ptr<frame_result> result(new frame_result());
    void* payload = result->create_callback(type, info_size, delegate);
    common_completion_prefix* prefix = static_cast<common_completion_prefix*>(payload);
    prefix->client_data = client_data;
    char** id_field = reinterpret_cast<char**>(static_cast<char*>(payload) +
                                               sizeof(common_completion_prefix));
    *id_field = const_cast<char*>(duplicate(entry.infos.lobby_id));

    pending_mutation pending;
    pending.kind = pending_mutation::leaving;
    pending.request_id = request.request_id;
    pending.local_membership_epoch = entry.local_membership_epoch;
    pending.lobby_id = request.lobby_id;
    pending.target_authority = entry.infos.owner_id;
    pending.request_type = message_type::lobby_leave;
    pending.request_payload = writer.data();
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

void sdk_lobby::prune_private_member_watermarks() {
    for (std::map<std::string, lobby>::iterator lobby_it = lobbies_.begin();
         lobby_it != lobbies_.end(); ++lobby_it) {
        lobby& entry = lobby_it->second;
        std::map<std::string, u64>::iterator committed =
            entry.private_member_committed_request_ids.begin();
        while (committed != entry.private_member_committed_request_ids.end()) {
            bool older_pending = false;
            for (std::map<frame_result*, pending_mutation>::const_iterator pending =
                     pending_mutations_.begin();
                 pending != pending_mutations_.end(); ++pending) {
                if (pending->first->done() || pending->second.kind != pending_mutation::updating ||
                    pending->second.lobby_id != entry.infos.lobby_id ||
                    pending->second.local_membership_epoch != entry.local_membership_epoch ||
                    pending->second.request_id >= committed->second) {
                    continue;
                }
                if (std::find(pending->second.private_member_deleted.begin(),
                              pending->second.private_member_deleted.end(), committed->first) !=
                    pending->second.private_member_deleted.end()) {
                    older_pending = true;
                    break;
                }
                for (std::size_t i = 0; i < pending->second.private_member_set.size(); ++i) {
                    if (pending->second.private_member_set[i].key == committed->first) {
                        older_pending = true;
                        break;
                    }
                }
                if (older_pending) {
                    break;
                }
            }
            if (older_pending) {
                ++committed;
            } else {
                entry.private_member_committed_request_ids.erase(committed++);
            }
        }
    }
}

void sdk_lobby::complete_pending_mutation(frame_result& result, EOS_EResult code,
                                          const lobby_infos* authoritative,
                                          const std::string& authority) {
    std::map<frame_result*, pending_mutation>::iterator pending =
        pending_mutations_.find(&result);
    if (pending == pending_mutations_.end() || result.done() ||
        pending->second.target_authority != authority) {
        return;
    }
    lobby* entry = find_lobby(pending->second.lobby_id);
    if (entry == 0 || entry->local_membership_epoch != pending->second.local_membership_epoch) {
        // The authenticated response belongs to a membership that has already left or been
        // replaced under the same LobbyId. Complete that old call without applying its snapshot or
        // PRIVATE deltas to the new membership.
        common_completion_prefix* prefix = result.get_callback<common_completion_prefix>();
        prefix->result_code = code;
        result.set_done(true);
        return;
    }
    if (pending->second.kind == pending_mutation::updating) {
        if (code == EOS_EResult::EOS_Success) {
            if (entry == 0 || authoritative == 0 ||
                !validate_network_lobby(*authoritative, false) ||
                authoritative->lobby_id != pending->second.lobby_id ||
                authoritative->incarnation != entry->infos.incarnation ||
                authoritative->owner_id != authority ||
                find_member_const(authoritative->members, settings_.product_user_id()) == 0) {
                return;
            }
            // A retry may recover the cached acceptance after a newer authenticated broadcast has
            // already arrived. That older response still completes the call, but never rolls the
            // installed state back.
            if (entry->infos.owner_id == authority) {
                if (authoritative->revision >= entry->infos.revision &&
                    !install_authoritative_snapshot(*entry, *authoritative, authority, true)) {
                    return;
                }
            } else if (authoritative->revision > entry->infos.revision) {
                // A response from the former authority may finish after a newer signed handoff.
                // It may complete its exact request, but it cannot outrank that authority chain.
                return;
            }
            // Private effects become visible only after a valid response from the authority that
            // received this exact request. A later successful request for the same key dominates
            // an older response that happens to arrive afterward.
            for (std::size_t i = 0;
                 i < pending->second.private_member_deleted.size(); ++i) {
                const std::string& key = pending->second.private_member_deleted[i];
                std::map<std::string, u64>::iterator committed =
                    entry->private_member_committed_request_ids.find(key);
                if (committed == entry->private_member_committed_request_ids.end() ||
                    committed->second <= pending->second.request_id) {
                    remove_attribute(entry->private_member_attributes, key);
                    entry->private_member_committed_request_ids[key] =
                        pending->second.request_id;
                }
            }
            for (std::size_t i = 0; i < pending->second.private_member_set.size(); ++i) {
                const session_attribute& attribute = pending->second.private_member_set[i];
                std::map<std::string, u64>::iterator committed =
                    entry->private_member_committed_request_ids.find(attribute.key);
                if (committed == entry->private_member_committed_request_ids.end() ||
                    committed->second <= pending->second.request_id) {
                    upsert_attribute(entry->private_member_attributes, attribute);
                    entry->private_member_committed_request_ids[attribute.key] =
                        pending->second.request_id;
                }
            }
            // A watermark is needed only while an older response for the same key can still arrive.
            // Retire it as soon as those bounded pending operations are gone; cycling unique PRIVATE
            // keys must not leave a permanent tombstone per historical key.
            std::set<std::string> touched_keys;
            touched_keys.insert(pending->second.private_member_deleted.begin(),
                                pending->second.private_member_deleted.end());
            for (std::size_t i = 0; i < pending->second.private_member_set.size(); ++i) {
                touched_keys.insert(pending->second.private_member_set[i].key);
            }
            for (std::set<std::string>::const_iterator key = touched_keys.begin();
                 key != touched_keys.end(); ++key) {
                std::map<std::string, u64>::iterator committed =
                    entry->private_member_committed_request_ids.find(*key);
                if (committed == entry->private_member_committed_request_ids.end()) {
                    continue;
                }
                bool older_pending = false;
                for (std::map<frame_result*, pending_mutation>::const_iterator other =
                         pending_mutations_.begin();
                     other != pending_mutations_.end(); ++other) {
                    if (other->first == &result || other->first->done() ||
                        other->second.kind != pending_mutation::updating ||
                        other->second.lobby_id != pending->second.lobby_id ||
                        other->second.local_membership_epoch !=
                            pending->second.local_membership_epoch ||
                        other->second.request_id >= committed->second) {
                        continue;
                    }
                    if (std::find(other->second.private_member_deleted.begin(),
                                  other->second.private_member_deleted.end(), *key) !=
                        other->second.private_member_deleted.end()) {
                        older_pending = true;
                        break;
                    }
                    for (std::size_t i = 0; i < other->second.private_member_set.size(); ++i) {
                        if (other->second.private_member_set[i].key == *key) {
                            older_pending = true;
                            break;
                        }
                    }
                    if (older_pending) {
                        break;
                    }
                }
                if (!older_pending) {
                    entry->private_member_committed_request_ids.erase(committed);
                }
            }
        } else if (entry != 0 && authoritative != 0) {
            install_authoritative_snapshot(*entry, *authoritative, authority, true);
        }
    } else if (code == EOS_EResult::EOS_Success) {
        if (entry == 0 ||
            (entry->local_state != lobby::joined && entry->local_state != lobby::quarantined) ||
            entry->infos.owner_id != authority ||
            entry->local_membership_epoch != pending->second.local_membership_epoch) {
            return;
        }
        erase_pending_join_ack(pending->second.lobby_id,
                               entry->local_membership_epoch,
                               entry->infos.incarnation);
        quarantined_join_cleanups_.erase(pending->second.lobby_id);
        lobbies_.erase(pending->second.lobby_id);
    } else if (code == EOS_EResult::EOS_NotFound && authoritative != 0 &&
               (entry->local_state == lobby::joined ||
                entry->local_state == lobby::quarantined) &&
               entry->infos.owner_id == authority &&
               authoritative->lobby_id == pending->second.lobby_id &&
               authoritative->incarnation == entry->infos.incarnation &&
               authoritative->owner_id == authority &&
               accept_authoritative_absence_snapshot(*entry, *authoritative, authority)) {
        // A later Leave after a completely lost successful response receives the current signed
        // roster. Absence from that exact incarnation is authoritative revocation, so retire the
        // local ghost even though EOS reports that the member was already gone.
        erase_pending_join_ack(pending->second.lobby_id,
                               entry->local_membership_epoch,
                               entry->infos.incarnation);
        quarantined_join_cleanups_.erase(pending->second.lobby_id);
        lobbies_.erase(pending->second.lobby_id);
    } else if (entry != 0 && authoritative != 0 &&
               (entry->local_state == lobby::joined ||
                entry->local_state == lobby::quarantined) &&
               entry->local_membership_epoch == pending->second.local_membership_epoch) {
        // A stale Leave is rejected with the current authoritative member revision. Install that
        // correction so a later Leave does not repeat the same stale request forever.
        install_authoritative_snapshot(*entry, *authoritative, authority, true);
    }
    common_completion_prefix* prefix = result.get_callback<common_completion_prefix>();
    prefix->result_code = code;
    result.set_done(true);
}

void sdk_lobby::bound_mutation_cache_for_peer(const std::string& peer) {
    std::size_t peer_entries = 0;
    std::map<join_cache_key, mutation_cache_entry>::const_iterator count =
        mutation_response_cache_.begin();
    for (; count != mutation_response_cache_.end(); ++count) {
        if (count->first.first == peer) {
            ++peer_entries;
        }
    }
    while ((!mutation_response_order_.empty() &&
            mutation_response_cache_.size() >= max_join_cache_entries) ||
           peer_entries >= max_join_cache_entries_per_peer) {
        std::deque<join_cache_key>::iterator victim = mutation_response_order_.begin();
        if (peer_entries >= max_join_cache_entries_per_peer) {
            victim = std::find_if(mutation_response_order_.begin(), mutation_response_order_.end(),
                                  [&peer](const join_cache_key& key) {
                                      return key.first == peer;
                                  });
        }
        if (victim == mutation_response_order_.end()) {
            break;
        }
        if (victim->first == peer) {
            --peer_entries;
        }
        mutation_response_cache_.erase(*victim);
        mutation_response_order_.erase(victim);
    }
}

bool sdk_lobby::on_lobby_leave(const net_envelope& message) {
    byte_reader reader(message.payload.data(), message.payload.size());
    lobby_leave_request request;
    if (!deserialize(reader, request) || !reader.at_end() || request.request_id == 0 ||
        request.incarnation == 0 ||
        request.expected_lobby_revision == 0 || request.expected_member_revision == 0 ||
        request.expected_member_revision > request.expected_lobby_revision ||
        !bounded_nonempty_string(request.lobby_id, max_wire_lobby_id_length)) {
        return true;
    }
    const join_cache_key cache_key(message.source_id, request.request_id);
    std::map<join_cache_key, mutation_cache_entry>::const_iterator cached =
        mutation_response_cache_.find(cache_key);
    if (cached != mutation_response_cache_.end()) {
        net_envelope reply;
        reply.type_tag = static_cast<u16>(message_type::lobby_leave_response);
        reply.source_id = settings_.product_user_id();
        reply.dest_id = message.source_id;
        reply.game_id = settings_.product_id();
        if (cached->second.request_type == message_type::lobby_leave &&
            cached->second.request_payload == message.payload) {
            reply.type_tag = static_cast<u16>(cached->second.response_type);
            reply.payload = cached->second.response_payload;
        } else {
            lobby_mutation_response conflict;
            conflict.request_id = request.request_id;
            conflict.lobby_id = request.lobby_id;
            conflict.player_id = message.source_id;
            conflict.reason = static_cast<i32>(EOS_EResult::EOS_InvalidParameters);
            byte_writer conflict_writer;
            serialize(conflict_writer, conflict);
            reply.payload = conflict_writer.data();
        }
        network_.send(reply);
        return true;
    }

    lobby_mutation_response answer;
    answer.request_id = request.request_id;
    answer.lobby_id = request.lobby_id;
    answer.player_id = message.source_id;
    lobby* entry = find_lobby(request.lobby_id);
    bool removed = false;
    if (!connect_.is_known_peer(message.source_id)) {
        answer.reason = static_cast<i32>(EOS_EResult::EOS_Lobby_NotOwner);
    } else if (entry == 0) {
        answer.reason = static_cast<i32>(EOS_EResult::EOS_NotFound);
    } else if (entry->infos.incarnation != request.incarnation) {
        answer.reason = static_cast<i32>(EOS_EResult::EOS_NotFound);
    } else if (!reserve_request_id(message.source_id, request.request_id)) {
        answer.reason = static_cast<i32>(EOS_EResult::EOS_InvalidParameters);
    } else if (entry->local_state != lobby::hosting) {
        answer.reason = static_cast<i32>(EOS_EResult::EOS_NotFound);
        if (entry->infos.owner_id != settings_.product_user_id() &&
            find_member_const(entry->infos.members, message.source_id) != 0) {
            // PromoteMember leaves the predecessor's exact signed handoff record locally.
            // Echo it on a cleanup retry so a client that lost the one-shot broadcast can
            // validate the authority transition and either commit or retarget safely.
            answer.has_infos = true;
            answer.infos = public_network_snapshot(entry->infos);
        }
    } else if (entry->host_tenure_start_revision == 0 ||
               request.expected_lobby_revision <
                   entry->host_tenure_start_revision) {
        // The request was prepared before this identity's current host tenure. Even if an
        // A->B->A owner cycle preserved the member revision, a delayed cleanup from A's old
        // tenure cannot remove a seat after B already proved and published its admission.
        answer.reason =
            static_cast<i32>(EOS_EResult::EOS_Lobby_MemberUpdateOnly);
        answer.has_infos = true;
        answer.infos = public_network_snapshot(entry->infos);
    } else {
        lobby_member* member = find_member(entry->infos, message.source_id);
        if (member == 0) {
            answer.reason = static_cast<i32>(EOS_EResult::EOS_NotFound);
            answer.has_infos = true;
            answer.infos = public_network_snapshot(entry->infos);
        } else if (member->revision != request.expected_member_revision) {
            answer.reason = static_cast<i32>(EOS_EResult::EOS_Lobby_MemberUpdateOnly);
            answer.has_infos = true;
            answer.infos = public_network_snapshot(entry->infos);
        } else {
            erase_provisional_join(message.source_id, request.lobby_id,
                                   request.incarnation);
            for (std::size_t i = 0; i < entry->infos.members.size(); ++i) {
                if (entry->infos.members[i].user_id == message.source_id) {
                    entry->infos.members.erase(entry->infos.members.begin() + i);
                    break;
                }
            }
            entry->infos.available_slots = open_slots_of(entry->infos);
            ++entry->infos.revision;
            answer.reason = static_cast<i32>(EOS_EResult::EOS_Success);
            removed = true;
        }
    }

    byte_writer answer_writer;
    serialize(answer_writer, answer);
    bound_mutation_cache_for_peer(message.source_id);
    mutation_cache_entry cache_entry;
    cache_entry.request_type = message_type::lobby_leave;
    cache_entry.request_payload = message.payload;
    cache_entry.response_type = message_type::lobby_leave_response;
    cache_entry.response_payload = answer_writer.data();
    mutation_response_cache_[cache_key] = cache_entry;
    mutation_response_order_.push_back(cache_key);
    send_to(message.source_id, message_type::lobby_leave_response, answer_writer);
    if (removed) {
        broadcast_lobby(*entry);
        fire_member_status(callbacks_, this, entry->infos.lobby_id, message.source_id,
                           EOS_ELobbyMemberStatus::EOS_LMS_LEFT);
        fire_lobby_update(callbacks_, this, entry->infos.lobby_id);
    }
    return true;
}

bool sdk_lobby::on_lobby_member_update(const net_envelope& message) {
    byte_reader reader(message.payload.data(), message.payload.size());
    lobby_member_update request;
    if (!deserialize(reader, request) || !reader.at_end() || request.request_id == 0 ||
        request.incarnation == 0 ||
        request.expected_lobby_revision == 0 ||
        request.member.revision > request.expected_lobby_revision ||
        !bounded_nonempty_string(request.lobby_id, max_wire_lobby_id_length) ||
        !valid_wire_member(request.member, true, true)) {
        return true;
    }
    const join_cache_key cache_key(message.source_id, request.request_id);
    std::map<join_cache_key, mutation_cache_entry>::const_iterator cached =
        mutation_response_cache_.find(cache_key);
    if (cached != mutation_response_cache_.end()) {
        net_envelope reply;
        reply.type_tag = static_cast<u16>(message_type::lobby_member_update_response);
        reply.source_id = settings_.product_user_id();
        reply.dest_id = message.source_id;
        reply.game_id = settings_.product_id();
        if (cached->second.request_type == message_type::lobby_member_update &&
            cached->second.request_payload == message.payload) {
            reply.type_tag = static_cast<u16>(cached->second.response_type);
            reply.payload = cached->second.response_payload;
        } else {
            lobby_mutation_response conflict;
            conflict.request_id = request.request_id;
            conflict.lobby_id = request.lobby_id;
            conflict.player_id = message.source_id;
            conflict.reason = static_cast<i32>(EOS_EResult::EOS_InvalidParameters);
            byte_writer conflict_writer;
            serialize(conflict_writer, conflict);
            reply.payload = conflict_writer.data();
        }
        network_.send(reply);
        return true;
    }

    lobby_mutation_response answer;
    answer.request_id = request.request_id;
    answer.lobby_id = request.lobby_id;
    answer.player_id = message.source_id;
    lobby* entry = find_lobby(request.lobby_id);
    bool changed = false;
    if (!connect_.is_known_peer(message.source_id)) {
        answer.reason = static_cast<i32>(EOS_EResult::EOS_Lobby_NotOwner);
    } else if (entry == 0) {
        answer.reason = static_cast<i32>(EOS_EResult::EOS_NotFound);
    } else if (entry->infos.incarnation != request.incarnation) {
        answer.reason = static_cast<i32>(EOS_EResult::EOS_NotFound);
    } else if (!reserve_request_id(message.source_id, request.request_id)) {
        answer.reason = static_cast<i32>(EOS_EResult::EOS_InvalidParameters);
    } else if (entry->local_state != lobby::hosting) {
        answer.reason = static_cast<i32>(EOS_EResult::EOS_NotFound);
    } else {
        lobby_member* member = find_member(entry->infos, message.source_id);
        if (member == 0) {
            answer.reason = static_cast<i32>(EOS_EResult::EOS_NotFound);
        } else if (member->revision != request.member.revision) {
            answer.reason = static_cast<i32>(EOS_EResult::EOS_Lobby_MemberUpdateOnly);
            answer.has_infos = true;
            answer.infos = public_network_snapshot(entry->infos);
        } else {
            confirm_provisional_join(message.source_id, request.lobby_id,
                                     request.incarnation, request.member.revision);
            lobby_member accepted = request.member;
            accepted.user_id = message.source_id;
            if (!same_member_attributes(*member, accepted) ||
                member->platform != accepted.platform) {
                ++entry->infos.revision;
                accepted.revision = entry->infos.revision;
                *member = accepted;
                changed = true;
            }
            answer.reason = static_cast<i32>(EOS_EResult::EOS_Success);
            answer.has_infos = true;
            answer.infos = public_network_snapshot(entry->infos);
        }
    }

    byte_writer answer_writer;
    serialize(answer_writer, answer);
    bound_mutation_cache_for_peer(message.source_id);
    mutation_cache_entry cache_entry;
    cache_entry.request_type = message_type::lobby_member_update;
    cache_entry.request_payload = message.payload;
    cache_entry.response_type = message_type::lobby_member_update_response;
    cache_entry.response_payload = answer_writer.data();
    mutation_response_cache_[cache_key] = cache_entry;
    mutation_response_order_.push_back(cache_key);
    send_to(message.source_id, message_type::lobby_member_update_response, answer_writer);
    if (changed) {
        broadcast_lobby(*entry);
        fire_member_update(callbacks_, this, entry->infos.lobby_id, message.source_id);
        fire_lobby_update(callbacks_, this, entry->infos.lobby_id);
    }
    return true;
}

bool sdk_lobby::on_lobby_mutation_response(const net_envelope& message) {
    byte_reader reader(message.payload.data(), message.payload.size());
    lobby_mutation_response answer;
    if (!deserialize(reader, answer) || !reader.at_end() || answer.request_id == 0 ||
        !valid_join_result(answer.reason) ||
        !bounded_nonempty_string(answer.lobby_id, max_wire_lobby_id_length) ||
        answer.player_id != settings_.product_user_id() ||
        (answer.has_infos && !validate_network_lobby(answer.infos, false))) {
        return true;
    }
    if (message.type_tag == static_cast<u16>(message_type::lobby_leave_response)) {
        for (std::map<frame_result*, pending_join>::iterator join =
                 pending_joins_.begin();
             join != pending_joins_.end(); ++join) {
            pending_join& pending = join->second;
            if (!pending.cleaning_after_ack_timeout || join->first->done() ||
                pending.cleanup_leave.request_id != answer.request_id ||
                pending.cleanup_leave.lobby_id != answer.lobby_id ||
                pending.cleanup_target_authority != message.source_id) {
                continue;
            }
            lobby* entry = find_lobby(answer.lobby_id);
            const bool same_membership =
                entry != 0 &&
                entry->local_membership_epoch == pending.local_membership_epoch &&
                entry->infos.incarnation == pending.cleanup_leave.incarnation;
            const bool predecessor_handoff =
                same_membership && answer.has_infos &&
                answer.infos.lobby_id == pending.cleanup_leave.lobby_id &&
                answer.infos.incarnation == pending.cleanup_leave.incarnation &&
                entry->infos.owner_id == message.source_id &&
                answer.infos.revision > entry->infos.revision &&
                answer.infos.owner_id != message.source_id &&
                find_member_const(answer.infos.members,
                                  settings_.product_user_id()) != 0 &&
                install_authoritative_snapshot(*entry, answer.infos,
                                               message.source_id, true);
            if (predecessor_handoff) {
                // Graceful migration is blocked until the predecessor has committed this exact
                // seat. Its authenticated handoff therefore proves the lost ACK echo even when
                // cleanup already began; an earlier Leave cannot succeed after authority moved.
                lobby_destroy terminal;
                if (drain_deferred_authority_records(*entry, terminal)) {
                    const u64 incarnation = entry->infos.incarnation;
                    complete_hidden_join_terminal(answer.lobby_id,
                                                  entry->local_membership_epoch,
                                                  incarnation);
                    refresh_cached_join_verdicts(*entry, true);
                    erase_pending_join_ack(answer.lobby_id,
                                           entry->local_membership_epoch,
                                           incarnation);
                    quarantined_join_cleanups_.erase(answer.lobby_id);
                    lobbies_.erase(answer.lobby_id);
                    return true;
                }
                reconsider_hidden_join_after_authority_available(*entry);
                if (!join->first->done() && prepare_join_cleanup(pending)) {
                    send_pending_join_cleanup(pending);
                }
                return true;
            }
            if (answer.reason == static_cast<i32>(EOS_EResult::EOS_Success)) {
                // This exact authenticated cleanup request removed the seat. Only now may the
                // timed-out join forget its local copy.
                complete_join_cleanup(*join->first, true);
                return true;
            }
            const bool authoritative_absence =
                same_membership && answer.has_infos &&
                answer.reason == static_cast<i32>(EOS_EResult::EOS_NotFound) &&
                answer.infos.lobby_id == pending.cleanup_leave.lobby_id &&
                answer.infos.incarnation == pending.cleanup_leave.incarnation &&
                answer.infos.owner_id == message.source_id &&
                entry->infos.owner_id == message.source_id &&
                accept_authoritative_absence_snapshot(*entry, answer.infos,
                                                      message.source_id);
            if (authoritative_absence) {
                complete_join_cleanup(*join->first, true);
                return true;
            }
            if (same_membership && answer.has_infos &&
                answer.infos.owner_id == message.source_id &&
                find_member_const(answer.infos.members,
                                  settings_.product_user_id()) != 0 &&
                install_authoritative_snapshot(*entry, answer.infos,
                                               message.source_id, true)) {
                reconsider_hidden_join_after_authority_available(*entry);
                if (!join->first->done() && prepare_join_cleanup(pending)) {
                    // A changed member revision makes the old cached leave permanently stale.
                    // Start a new idempotent leave from the corrected authoritative snapshot.
                    send_pending_join_cleanup(pending);
                }
            }
            return true;
        }
        std::map<std::string, pending_join>::iterator quarantine =
            quarantined_join_cleanups_.find(answer.lobby_id);
        if (quarantine != quarantined_join_cleanups_.end()) {
            pending_join& pending = quarantine->second;
            if (pending.cleanup_leave.request_id == answer.request_id &&
                pending.cleanup_target_authority == message.source_id) {
                lobby* entry = find_lobby(answer.lobby_id);
                const bool same_membership =
                    entry != 0 && entry->local_state == lobby::quarantined &&
                    entry->local_membership_epoch == pending.local_membership_epoch &&
                    entry->infos.incarnation == pending.request.incarnation;
                if (same_membership &&
                    answer.reason == static_cast<i32>(EOS_EResult::EOS_Success)) {
                    lobbies_.erase(answer.lobby_id);
                    quarantined_join_cleanups_.erase(quarantine);
                    return true;
                }
                const bool authoritative_absence =
                    same_membership && answer.has_infos &&
                    answer.reason == static_cast<i32>(EOS_EResult::EOS_NotFound) &&
                    answer.infos.lobby_id == pending.request.lobby_id &&
                    answer.infos.incarnation == pending.request.incarnation &&
                    entry->infos.owner_id == message.source_id &&
                    answer.infos.owner_id == message.source_id &&
                    accept_authoritative_absence_snapshot(*entry, answer.infos,
                                                          message.source_id);
                if (authoritative_absence) {
                    lobbies_.erase(answer.lobby_id);
                    quarantined_join_cleanups_.erase(quarantine);
                    return true;
                }
                if (same_membership && answer.has_infos &&
                    entry->infos.owner_id == message.source_id &&
                    find_member_const(answer.infos.members,
                                      settings_.product_user_id()) != 0 &&
                    install_authoritative_snapshot(*entry, answer.infos,
                                                   message.source_id, true)) {
                    lobby_destroy terminal;
                    if (drain_deferred_authority_records(*entry, terminal)) {
                        const u64 incarnation = entry->infos.incarnation;
                        refresh_cached_join_verdicts(*entry, true);
                        erase_pending_join_ack(answer.lobby_id,
                                               entry->local_membership_epoch,
                                               incarnation);
                        lobbies_.erase(answer.lobby_id);
                        quarantined_join_cleanups_.erase(quarantine);
                        return true;
                    }
                    if (entry->infos.owner_id == settings_.product_user_id()) {
                        // A late self-promotion cannot be surfaced after TimedOut. Execute the
                        // equivalent owner Leave internally so peers receive a signed
                        // migration/closure and the quarantined seat converges.
                        close_hosted_lobby(*entry, true);
                        lobbies_.erase(answer.lobby_id);
                        quarantined_join_cleanups_.erase(quarantine);
                        return true;
                    }
                    if (prepare_join_cleanup(pending)) {
                        pending.deadline =
                            std::chrono::steady_clock::now() + join_cleanup_timeout;
                        send_pending_join_cleanup(pending);
                    }
                }
                return true;
            }
        }
    }
    const pending_mutation::kind_type kind =
        message.type_tag == static_cast<u16>(message_type::lobby_leave_response)
            ? pending_mutation::leaving
            : pending_mutation::updating;
    std::map<frame_result*, pending_mutation>::iterator it = pending_mutations_.begin();
    for (; it != pending_mutations_.end(); ++it) {
        pending_mutation& pending = it->second;
        if (pending.kind != kind || pending.request_id != answer.request_id ||
            pending.lobby_id != answer.lobby_id ||
            pending.target_authority != message.source_id) {
            continue;
        }
        if (kind == pending_mutation::updating &&
            answer.reason == static_cast<i32>(EOS_EResult::EOS_Success) &&
            !answer.has_infos) {
            return true;
        }
        complete_pending_mutation(*it->first, static_cast<EOS_EResult>(answer.reason),
                                  answer.has_infos ? &answer.infos : 0,
                                  message.source_id);
        break;
    }
    return true;
}

} // namespace eosr
