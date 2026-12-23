#include "interfaces/lobby.h"

#include "core/settings.h"
#include "interfaces/lobby/shared.h"
#include "net/message_router.h"
#include "net/wire.h"

namespace eosr {

namespace {

const std::size_t max_publication_retries_per_frame = 64;

} // namespace

void sdk_lobby::send_to(const std::string& peer, message_type type, const byte_writer& payload) {
    ++outbound_messages_;
    net_envelope envelope;
    envelope.type_tag = static_cast<u16>(type);
    envelope.source_id = settings_.product_user_id();
    envelope.dest_id = peer;
    envelope.game_id = settings_.product_id();
    envelope.payload = payload.data();
    network_.send(envelope);
}

void sdk_lobby::erase_publication(const std::string& peer, const std::string& lobby_id,
                                  u64 incarnation) {
    const publication_key key(peer, lobby_id, incarnation);
    std::map<publication_key, pending_publication>::iterator pending =
        pending_publications_.find(key);
    if (pending == pending_publications_.end()) {
        return;
    }
    const std::size_t bytes = pending->second.payload.size();
    pending_publication_bytes_ =
        pending_publication_bytes_ >= bytes ? pending_publication_bytes_ - bytes : 0;
    std::map<std::string, std::size_t>::iterator peer_bytes =
        publication_bytes_by_peer_.find(peer);
    if (peer_bytes != publication_bytes_by_peer_.end()) {
        if (peer_bytes->second <= bytes) {
            publication_bytes_by_peer_.erase(peer_bytes);
        } else {
            peer_bytes->second -= bytes;
        }
    }
    pending_publications_.erase(pending);
    if (pending_publications_.empty()) {
        publication_retry_cursor_ = publication_key();
        publication_retry_cursor_valid_ = false;
    }
}

void sdk_lobby::purge_publications_for_peer(const std::string& peer) {
    std::vector<publication_key> erase;
    for (std::map<publication_key, pending_publication>::const_iterator pending =
             pending_publications_.begin();
         pending != pending_publications_.end(); ++pending) {
        if (pending->first.peer == peer) {
            erase.push_back(pending->first);
        }
    }
    for (std::size_t i = 0; i < erase.size(); ++i) {
        erase_publication(erase[i].peer, erase[i].lobby_id, erase[i].incarnation);
    }
}

void sdk_lobby::retire_publication_peer(const std::string& peer) {
    if (peer.empty() || peer == settings_.product_user_id()) {
        return;
    }
    purge_publications_for_peer(peer);
    if (retiring_publication_peers_.insert(peer).second) {
        network_.disconnect_peer_for_backpressure(peer);
    }
}

bool sdk_lobby::retain_publication(const std::string& peer, message_type type,
                                   const std::vector<u8>& payload,
                                   const std::string& lobby_id, u64 incarnation,
                                   u64 revision) {
    const publication_key key(peer, lobby_id, incarnation);
    std::map<publication_key, pending_publication>::iterator existing =
        pending_publications_.find(key);
    if (existing != pending_publications_.end()) {
        if (revision < existing->second.revision) {
            return true;
        }
        if (revision == existing->second.revision) {
            const bool old_terminal = existing->second.type == message_type::lobby_destroy;
            const bool new_terminal = type == message_type::lobby_destroy;
            if (old_terminal || !new_terminal ||
                (existing->second.type == type && existing->second.payload == payload)) {
                return true;
            }
        }
    }

    const std::size_t old_bytes =
        existing != pending_publications_.end() ? existing->second.payload.size() : 0;
    const std::size_t peer_bytes = publication_bytes_by_peer_.count(peer) != 0
                                       ? publication_bytes_by_peer_.find(peer)->second
                                       : 0;
    const std::size_t new_peer_bytes = peer_bytes - old_bytes + payload.size();
    const std::size_t new_total_bytes =
        pending_publication_bytes_ - old_bytes + payload.size();
    const std::size_t new_records = pending_publications_.size() +
                                    (existing == pending_publications_.end() ? 1u : 0u);
    if (new_records > max_publication_records_ ||
        new_peer_bytes > max_publication_bytes_per_peer_ ||
        new_total_bytes > max_publication_bytes_total_) {
        retire_publication_peer(peer);
        return false;
    }

    pending_publication retained;
    retained.type = type;
    retained.payload = payload;
    retained.revision = revision;
    retained.next_retry = std::chrono::steady_clock::now() + retry_interval;
    pending_publications_[key] = retained;
    pending_publication_bytes_ = new_total_bytes;
    publication_bytes_by_peer_[peer] = new_peer_bytes;
    return true;
}

bool sdk_lobby::publish_to(const std::string& peer, message_type type,
                           const byte_writer& payload, const std::string& lobby_id,
                           u64 incarnation, u64 revision) {
    if (retiring_publication_peers_.count(peer) != 0) {
        return false;
    }
    const publication_key key(peer, lobby_id, incarnation);
    std::map<publication_key, pending_publication>::const_iterator existing =
        pending_publications_.find(key);
    if (existing != pending_publications_.end()) {
        if (revision < existing->second.revision) {
            return true;
        }
        if (revision == existing->second.revision) {
            const bool old_terminal = existing->second.type == message_type::lobby_destroy;
            const bool new_terminal = type == message_type::lobby_destroy;
            if (old_terminal || !new_terminal ||
                (existing->second.type == type &&
                 existing->second.payload == payload.data())) {
                return true;
            }
        }
    }

    ++outbound_messages_;
    net_envelope envelope;
    envelope.type_tag = static_cast<u16>(type);
    envelope.source_id = settings_.product_user_id();
    envelope.dest_id = peer;
    envelope.game_id = settings_.product_id();
    envelope.payload = payload.data();
    if (network_.send(envelope)) {
        erase_publication(peer, lobby_id, incarnation);
        return true;
    }
    return retain_publication(peer, type, payload.data(), lobby_id, incarnation, revision);
}

void sdk_lobby::retry_publications(std::chrono::steady_clock::time_point now) {
    if (pending_publications_.empty()) {
        publication_retry_cursor_ = publication_key();
        publication_retry_cursor_valid_ = false;
        return;
    }
    std::vector<publication_key> keys;
    keys.reserve(pending_publications_.size());
    std::map<publication_key, pending_publication>::const_iterator start =
        publication_retry_cursor_valid_
            ? pending_publications_.upper_bound(publication_retry_cursor_)
            : pending_publications_.begin();
    for (std::map<publication_key, pending_publication>::const_iterator pending = start;
         pending != pending_publications_.end(); ++pending) {
        keys.push_back(pending->first);
    }
    for (std::map<publication_key, pending_publication>::const_iterator pending =
             pending_publications_.begin();
         pending != start; ++pending) {
        keys.push_back(pending->first);
    }

    std::size_t attempts = 0;
    for (std::size_t i = 0;
         i < keys.size() && attempts < max_publication_retries_per_frame; ++i) {
        publication_retry_cursor_ = keys[i];
        publication_retry_cursor_valid_ = true;
        std::map<publication_key, pending_publication>::iterator pending =
            pending_publications_.find(keys[i]);
        if (pending == pending_publications_.end() || now < pending->second.next_retry) {
            continue;
        }
        if (retiring_publication_peers_.count(keys[i].peer) != 0) {
            erase_publication(keys[i].peer, keys[i].lobby_id, keys[i].incarnation);
            continue;
        }
        net_envelope envelope;
        envelope.type_tag = static_cast<u16>(pending->second.type);
        envelope.source_id = settings_.product_user_id();
        envelope.dest_id = keys[i].peer;
        envelope.game_id = settings_.product_id();
        envelope.payload = pending->second.payload;
        ++outbound_messages_;
        ++attempts;
        if (network_.send(envelope)) {
            erase_publication(keys[i].peer, keys[i].lobby_id, keys[i].incarnation);
        } else {
            pending = pending_publications_.find(keys[i]);
            if (pending != pending_publications_.end()) {
                pending->second.next_retry = now + retry_interval;
            }
        }
    }
}

bool sdk_lobby::can_retain_snapshot_for_members(const lobby_infos& snapshot,
                                                const std::string& except) const {
    byte_writer writer;
    const lobby_infos public_snapshot = public_network_snapshot(snapshot);
    serialize(writer, public_snapshot);
    const std::size_t payload_bytes = writer.data().size();
    std::size_t records = pending_publications_.size();
    std::size_t total_bytes = pending_publication_bytes_;
    std::map<std::string, std::size_t> peer_bytes = publication_bytes_by_peer_;
    for (std::size_t i = 0; i < snapshot.members.size(); ++i) {
        const std::string& peer = snapshot.members[i].user_id;
        if (peer == settings_.product_user_id() || peer == except) {
            continue;
        }
        if (retiring_publication_peers_.count(peer) != 0) {
            return false;
        }
        const publication_key key(peer, snapshot.lobby_id, snapshot.incarnation);
        std::map<publication_key, pending_publication>::const_iterator existing =
            pending_publications_.find(key);
        std::size_t old_bytes = 0;
        bool replace = true;
        if (existing != pending_publications_.end()) {
            old_bytes = existing->second.payload.size();
            if (snapshot.revision < existing->second.revision ||
                (snapshot.revision == existing->second.revision &&
                 existing->second.type == message_type::lobby_destroy)) {
                replace = false;
            }
        } else {
            ++records;
        }
        if (!replace) {
            continue;
        }
        total_bytes = total_bytes - old_bytes + payload_bytes;
        peer_bytes[peer] = peer_bytes[peer] - old_bytes + payload_bytes;
        if (records > max_publication_records_ ||
            peer_bytes[peer] > max_publication_bytes_per_peer_ ||
            total_bytes > max_publication_bytes_total_) {
            return false;
        }
    }
    return true;
}

void sdk_lobby::purge_obsolete_snapshot_publications(const lobby& entry) {
    std::set<std::string> members;
    for (std::size_t i = 0; i < entry.infos.members.size(); ++i) {
        members.insert(entry.infos.members[i].user_id);
    }
    std::vector<publication_key> erase;
    for (std::map<publication_key, pending_publication>::const_iterator pending =
             pending_publications_.begin();
         pending != pending_publications_.end(); ++pending) {
        if (pending->first.lobby_id == entry.infos.lobby_id &&
            pending->first.incarnation == entry.infos.incarnation &&
            pending->second.type == message_type::lobby_infos &&
            members.count(pending->first.peer) == 0) {
            erase.push_back(pending->first);
        }
    }
    for (std::size_t i = 0; i < erase.size(); ++i) {
        erase_publication(erase[i].peer, erase[i].lobby_id, erase[i].incarnation);
    }
}

void sdk_lobby::broadcast_to_members(const lobby& entry, message_type type,
                                     const byte_writer& payload, const std::string& except) {
    for (std::size_t i = 0; i < entry.infos.members.size(); i++) {
        const std::string& member = entry.infos.members[i].user_id;
        if (member == settings_.product_user_id() || member == except) {
            continue;
        }
        publish_to(member, type, payload, entry.infos.lobby_id,
                   entry.infos.incarnation, entry.infos.revision);
    }
}

void sdk_lobby::broadcast_lobby(const lobby& entry) {
    purge_obsolete_snapshot_publications(entry);
    byte_writer writer;
    const lobby_infos snapshot = public_network_snapshot(entry.infos);
    serialize(writer, snapshot);
    broadcast_to_members(entry, message_type::lobby_infos, writer, std::string());
}

} // namespace eosr
