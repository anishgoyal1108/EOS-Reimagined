#include "interfaces/lobby.h"

#include <algorithm>
#include <memory>
#include <utility>

#include "core/callback_manager.h"
#include "core/settings.h"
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

} // namespace eosr
