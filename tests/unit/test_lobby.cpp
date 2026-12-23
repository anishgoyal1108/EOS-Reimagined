#include "doctest.h"

#include <chrono>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "eos_common.h"
#include "eos_lobby_types.h"

#include "common/byte_buffer.h"
#include "common/ids.h"
#include "common/log.h"
#include "core/callback_manager.h"
#include "core/settings.h"
#include "core/ui_event_store.h"
#include "interfaces/connect.h"
#include "interfaces/lobby.h"
#include "net/message_router.h"
#include "net/messages.h"
#include "net/wire.h"
#include "regex_cases.h"

using namespace eosr;

namespace {

EOS_EResult g_create_result;
std::string g_lobby_id;
void capture_create_result(EOS_EResult result, EOS_LobbyId lobby_id) {
    g_create_result = result;
    g_lobby_id = (lobby_id != 0) ? lobby_id : "";
}
void EOS_CALL on_create(const EOS_Lobby_CreateLobbyCallbackInfo* info) {
    capture_create_result(info->ResultCode, info->LobbyId);
}
void EOS_CALL on_join_result(const EOS_Lobby_JoinLobbyCallbackInfo* info) {
    capture_create_result(info->ResultCode, info->LobbyId);
}
void EOS_CALL on_join_by_id_result(const EOS_Lobby_JoinLobbyByIdCallbackInfo* info) {
    capture_create_result(info->ResultCode, info->LobbyId);
}

struct join_by_id_capture {
    EOS_EResult result = EOS_EResult::EOS_UnexpectedError;
    std::string lobby_id;
    int callback_count = 0;
};

void EOS_CALL on_join_by_id_capture(const EOS_Lobby_JoinLobbyByIdCallbackInfo* info) {
    join_by_id_capture* capture = static_cast<join_by_id_capture*>(info->ClientData);
    REQUIRE(capture != 0);
    capture->result = info->ResultCode;
    capture->lobby_id = info->LobbyId != 0 ? info->LobbyId : "";
    ++capture->callback_count;
}

struct join_lifecycle_capture {
    EOS_EResult join_result = EOS_EResult::EOS_UnexpectedError;
    EOS_EResult destroy_result = EOS_EResult::EOS_UnexpectedError;
    EOS_EResult leave_result = EOS_EResult::EOS_UnexpectedError;
    EOS_EResult promote_result = EOS_EResult::EOS_UnexpectedError;
    EOS_EResult kick_result = EOS_EResult::EOS_UnexpectedError;
    int join_count = 0;
    int destroy_count = 0;
    int leave_count = 0;
    int promote_count = 0;
    int kick_count = 0;
    int member_status_count = 0;
    int lobby_update_count = 0;
    EOS_ELobbyMemberStatus last_member_status = EOS_ELobbyMemberStatus::EOS_LMS_CLOSED;
    std::vector<std::string> visible_event_order;
};

void EOS_CALL on_lifecycle_join(const EOS_Lobby_JoinLobbyByIdCallbackInfo* info) {
    join_lifecycle_capture* capture =
        static_cast<join_lifecycle_capture*>(info->ClientData);
    REQUIRE(capture != 0);
    capture->join_result = info->ResultCode;
    ++capture->join_count;
    capture->visible_event_order.push_back("join");
}

void EOS_CALL on_lifecycle_destroy(const EOS_Lobby_DestroyLobbyCallbackInfo* info) {
    join_lifecycle_capture* capture =
        static_cast<join_lifecycle_capture*>(info->ClientData);
    REQUIRE(capture != 0);
    capture->destroy_result = info->ResultCode;
    ++capture->destroy_count;
}

void EOS_CALL on_lifecycle_leave(const EOS_Lobby_LeaveLobbyCallbackInfo* info) {
    join_lifecycle_capture* capture =
        static_cast<join_lifecycle_capture*>(info->ClientData);
    REQUIRE(capture != 0);
    capture->leave_result = info->ResultCode;
    ++capture->leave_count;
}

void EOS_CALL on_lifecycle_promote(const EOS_Lobby_PromoteMemberCallbackInfo* info) {
    join_lifecycle_capture* capture =
        static_cast<join_lifecycle_capture*>(info->ClientData);
    REQUIRE(capture != 0);
    capture->promote_result = info->ResultCode;
    ++capture->promote_count;
}

void EOS_CALL on_lifecycle_kick(const EOS_Lobby_KickMemberCallbackInfo* info) {
    join_lifecycle_capture* capture =
        static_cast<join_lifecycle_capture*>(info->ClientData);
    REQUIRE(capture != 0);
    capture->kick_result = info->ResultCode;
    ++capture->kick_count;
}

void EOS_CALL on_lifecycle_lobby_update(
    const EOS_Lobby_LobbyUpdateReceivedCallbackInfo* info) {
    join_lifecycle_capture* capture =
        static_cast<join_lifecycle_capture*>(info->ClientData);
    REQUIRE(capture != 0);
    ++capture->lobby_update_count;
    capture->visible_event_order.push_back("lobby_update");
}

void EOS_CALL on_lifecycle_member_status(
    const EOS_Lobby_LobbyMemberStatusReceivedCallbackInfo* info) {
    join_lifecycle_capture* capture =
        static_cast<join_lifecycle_capture*>(info->ClientData);
    REQUIRE(capture != 0);
    ++capture->member_status_count;
    capture->last_member_status = info->CurrentStatus;
    capture->visible_event_order.push_back("member_status");
}

EOS_EResult g_simple_result;
int g_simple_callback_count;
void capture_simple_result(EOS_EResult result) {
    g_simple_result = result;
    ++g_simple_callback_count;
}
void EOS_CALL on_simple(const EOS_Lobby_DestroyLobbyCallbackInfo* info) {
    capture_simple_result(info->ResultCode);
}

void EOS_CALL on_destroy_with_id(const EOS_Lobby_DestroyLobbyCallbackInfo* info) {
    capture_create_result(info->ResultCode, info->LobbyId);
    ++g_simple_callback_count;
}

void EOS_CALL on_update_lobby(const EOS_Lobby_UpdateLobbyCallbackInfo* info) {
    capture_simple_result(info->ResultCode);
}

void EOS_CALL on_update_lobby_with_id(const EOS_Lobby_UpdateLobbyCallbackInfo* info) {
    capture_create_result(info->ResultCode, info->LobbyId);
    ++g_simple_callback_count;
}
void EOS_CALL on_kick(const EOS_Lobby_KickMemberCallbackInfo* info) {
    capture_simple_result(info->ResultCode);
}
void EOS_CALL on_leave(const EOS_Lobby_LeaveLobbyCallbackInfo* info) {
    capture_simple_result(info->ResultCode);
}
void EOS_CALL on_promote(const EOS_Lobby_PromoteMemberCallbackInfo* info) {
    capture_simple_result(info->ResultCode);
}

EOS_EResult g_find_result;
int g_find_callback_count;
void EOS_CALL on_find(const EOS_LobbySearch_FindCallbackInfo* info) {
    g_find_result = info->ResultCode;
    ++g_find_callback_count;
}

int g_join_by_id_callback_count;
void EOS_CALL on_join_by_id(const EOS_Lobby_JoinLobbyByIdCallbackInfo*) {
    ++g_join_by_id_callback_count;
}

int g_member_update_count;
std::string g_member_update_lobby;
EOS_ProductUserId g_member_update_target;
void EOS_CALL on_member_update(const EOS_Lobby_LobbyMemberUpdateReceivedCallbackInfo* info) {
    g_member_update_count++;
    g_member_update_lobby = (info->LobbyId != 0) ? info->LobbyId : "";
    g_member_update_target = info->TargetUserId;
}

int g_lobby_update_count;
std::string g_lobby_update_lobby;
void EOS_CALL on_lobby_update(const EOS_Lobby_LobbyUpdateReceivedCallbackInfo* info) {
    ++g_lobby_update_count;
    g_lobby_update_lobby = (info->LobbyId != 0) ? info->LobbyId : "";
}

int g_member_status_count;
std::string g_member_status_lobby;
EOS_ProductUserId g_member_status_target;
EOS_ELobbyMemberStatus g_member_status;
void EOS_CALL on_member_status(const EOS_Lobby_LobbyMemberStatusReceivedCallbackInfo* info) {
    g_member_status_count++;
    g_member_status_lobby = (info->LobbyId != 0) ? info->LobbyId : "";
    g_member_status_target = info->TargetUserId;
    g_member_status = info->CurrentStatus;
}

struct lobby_fixture {
    sdk_settings settings;
    callback_manager callbacks;
    message_router network;
    sdk_connect connect;
    ui_event_store events;
    sdk_lobby lobby;

    lobby_fixture()
        : connect(settings, callbacks, network),
          lobby(settings, callbacks, network, connect, events) {
        lobby.emu_init();
        g_create_result = EOS_EResult::EOS_UnexpectedError;
        g_simple_result = EOS_EResult::EOS_UnexpectedError;
        g_simple_callback_count = 0;
        g_find_result = EOS_EResult::EOS_UnexpectedError;
        g_find_callback_count = 0;
        g_join_by_id_callback_count = 0;
        g_lobby_id.clear();
        g_member_update_count = 0;
        g_member_update_lobby.clear();
        g_member_update_target = 0;
        g_lobby_update_count = 0;
        g_lobby_update_lobby.clear();
        g_member_status_count = 0;
        g_member_status_lobby.clear();
        g_member_status_target = 0;
        g_member_status = EOS_ELobbyMemberStatus::EOS_LMS_CLOSED;
    }
    ~lobby_fixture() { lobby.emu_deinit(); }

    EOS_ProductUserId me() {
        return id_registry::instance().get_product_user_id(settings.product_user_id());
    }

    std::string host(const char* bucket, u32 max, EOS_ELobbyPermissionLevel perm) {
        EOS_Lobby_CreateLobbyOptions options = {};
        options.ApiVersion = EOS_LOBBY_CREATELOBBY_API_LATEST;
        options.LocalUserId = me();
        options.MaxLobbyMembers = max;
        options.PermissionLevel = perm;
        options.BucketId = bucket;
        options.bAllowInvites = EOS_TRUE;
        lobby.create_lobby(&options, 0, on_create);
        callbacks.tick();
        return g_lobby_id;
    }

    EOS_HLobbyDetails details_for(const std::string& lobby_id) {
        EOS_Lobby_CopyLobbyDetailsHandleOptions copy = {};
        copy.ApiVersion = EOS_LOBBY_COPYLOBBYDETAILSHANDLE_API_LATEST;
        copy.LobbyId = lobby_id.c_str();
        copy.LocalUserId = me();
        EOS_HLobbyDetails details = 0;
        REQUIRE(lobby.copy_lobby_details_handle(&copy, &details) == EOS_EResult::EOS_Success);
        return details;
    }
};

// Holds the router's own bytes, so a test chooses which message arrives, when, and which is lost.
class lobby_fault_transport {
public:
    typedef u64 ticket;

    lobby_fault_transport() = default;
    lobby_fault_transport(const lobby_fault_transport&) = delete;
    lobby_fault_transport& operator=(const lobby_fault_transport&) = delete;

    ~lobby_fault_transport() {
        for (std::size_t i = 0; i < attached_.size(); ++i) {
            attached_[i]->network.set_test_outbound_transport(
                message_router::test_outbound_transport());
        }
    }

    bool attach(lobby_fixture& endpoint) {
        const std::string id = endpoint.settings.product_user_id();
        if (id.empty() || endpoints_.find(id) != endpoints_.end()) {
            return false;
        }
        endpoints_[id] = &endpoint;
        attached_.push_back(&endpoint);
        endpoint.network.set_test_outbound_transport(
            [this, &endpoint](const net_envelope& envelope,
                              const std::vector<u8>& serialized) {
                return capture(endpoint, envelope, serialized);
            });
        return true;
    }

    void reject_next(message_type type, const std::string& authenticated_source_id,
                     const std::string& target_id, std::size_t count = 1) {
        rejection_rule rule;
        rule.type = type;
        rule.authenticated_source_id = authenticated_source_id;
        rule.target_id = target_id;
        rule.remaining = count;
        rejections_.push_back(rule);
    }

    // The router makes these events itself. Connect hears them before Lobby, as in the platform.
    ticket schedule_disconnect(lobby_fixture& target,
                               const std::string& authenticated_source_id,
                               u64 delay_steps = 0) {
        net_envelope envelope;
        envelope.type_tag = static_cast<u16>(message_type::peer_disconnected);
        envelope.source_id = authenticated_source_id;
        envelope.dest_id = target.settings.product_user_id();
        envelope.game_id = target.settings.product_id();
        byte_writer writer;
        serialize(writer, envelope);
        return schedule_serialized(target, authenticated_source_id, writer.data(), delay_steps,
                                   route::connect_then_lobby);
    }

    ticket schedule_connect(lobby_fixture& target,
                            const std::string& authenticated_source_id,
                            u64 delay_steps = 0) {
        net_envelope envelope;
        envelope.type_tag = static_cast<u16>(message_type::peer_connected);
        envelope.source_id = authenticated_source_id;
        envelope.dest_id = target.settings.product_user_id();
        envelope.game_id = target.settings.product_id();
        byte_writer writer;
        serialize(writer, envelope);
        return schedule_serialized(target, authenticated_source_id, writer.data(), delay_steps,
                                   route::connect_then_lobby);
    }

    // Drops all that is still under way between the two, then tells both sides.
    bool disconnect_link(lobby_fixture& first, lobby_fixture& second) {
        const std::string first_id = first.settings.product_user_id();
        const std::string second_id = second.settings.product_user_id();
        if (first_id.empty() || second_id.empty() || first_id == second_id ||
            endpoints_.find(first_id) == endpoints_.end() ||
            endpoints_.find(second_id) == endpoints_.end() ||
            !blocked_links_.insert(link_key(first_id, second_id)).second) {
            return false;
        }

        std::map<ticket, queued_envelope>::iterator queued = queued_.begin();
        while (queued != queued_.end()) {
            if (on_link(queued->second, first_id, second_id)) {
                queued = queued_.erase(queued);
                ++dropped_count_;
            } else {
                ++queued;
            }
        }

        const ticket first_event = schedule_disconnect(first, second_id);
        const ticket second_event = schedule_disconnect(second, first_id);
        if (first_event == 0 || second_event == 0) {
            return false;
        }
        const bool first_delivered = deliver(first_event);
        const bool second_delivered = deliver(second_event);
        return first_delivered && second_delivered;
    }

    bool reconnect_link(lobby_fixture& first, lobby_fixture& second) {
        const std::string first_id = first.settings.product_user_id();
        const std::string second_id = second.settings.product_user_id();
        const link key = link_key(first_id, second_id);
        if (first_id.empty() || second_id.empty() || first_id == second_id ||
            endpoints_.find(first_id) == endpoints_.end() ||
            endpoints_.find(second_id) == endpoints_.end() ||
            blocked_links_.erase(key) != 1) {
            return false;
        }
        const ticket first_event = schedule_connect(first, second_id);
        const ticket second_event = schedule_connect(second, first_id);
        if (first_event == 0 || second_event == 0) {
            return false;
        }
        const bool first_delivered = deliver(first_event);
        const bool second_delivered = deliver(second_event);
        return first_delivered && second_delivered;
    }

    ticket next(message_type type, const std::string& authenticated_source_id,
                const std::string& target_id) const {
        std::map<ticket, queued_envelope>::const_iterator it = queued_.begin();
        for (; it != queued_.end(); ++it) {
            if (it->second.type == type &&
                it->second.authenticated_source_id == authenticated_source_id &&
                it->second.target_id == target_id) {
                return it->first;
            }
        }
        return 0;
    }

    std::vector<ticket> matching(message_type type,
                                 const std::string& authenticated_source_id,
                                 const std::string& target_id) const {
        std::vector<ticket> result;
        std::map<ticket, queued_envelope>::const_iterator it = queued_.begin();
        for (; it != queued_.end(); ++it) {
            if (it->second.type == type &&
                it->second.authenticated_source_id == authenticated_source_id &&
                it->second.target_id == target_id) {
                result.push_back(it->first);
            }
        }
        return result;
    }

    std::vector<u8> serialized(ticket id) const {
        std::map<ticket, queued_envelope>::const_iterator it = queued_.find(id);
        return it != queued_.end() ? it->second.serialized : std::vector<u8>();
    }

    bool delay(ticket id, u64 steps) {
        std::map<ticket, queued_envelope>::iterator it = queued_.find(id);
        if (it == queued_.end()) {
            return false;
        }
        it->second.due_step = current_step_ + steps;
        return true;
    }

    ticket duplicate(ticket original, u64 additional_delay_steps = 0) {
        std::map<ticket, queued_envelope>::const_iterator it = queued_.find(original);
        if (it == queued_.end()) {
            return 0;
        }
        queued_envelope copy = it->second;
        copy.due_step += additional_delay_steps;
        return insert(copy);
    }

    bool drop(ticket id) {
        const std::size_t erased = queued_.erase(id);
        dropped_count_ += erased;
        return erased == 1;
    }

    void advance(u64 steps = 1) { current_step_ += steps; }

    // A ticket that is still delayed stays in the queue.
    bool deliver(ticket id) {
        std::map<ticket, queued_envelope>::iterator it = queued_.find(id);
        if (it == queued_.end() || it->second.due_step > current_step_) {
            return false;
        }

        queued_envelope queued = it->second;
        queued_.erase(it);
        byte_reader reader(queued.serialized.data(), queued.serialized.size());
        net_envelope envelope;
        if (!deserialize(reader, envelope) || !reader.at_end() ||
            envelope.type_tag != static_cast<u16>(queued.type) ||
            envelope.game_id != queued.target->settings.product_id() ||
            (!envelope.dest_id.empty() && envelope.dest_id != queued.target_id)) {
            return false;
        }
        // The Noise-authenticated connection is authoritative, never a source field in the bytes.
        envelope.source_id = queued.authenticated_source_id;
        const bool connect_accepted =
            queued.destination == route::lobby_only ||
            queued.target->connect.on_network_message(envelope);
        const bool lobby_accepted = queued.target->lobby.on_network_message(envelope);
        if (lobby_accepted && connect_accepted) {
            ++delivered_count_;
            return true;
        }
        return false;
    }

    std::size_t pending_count() const { return queued_.size(); }
    std::size_t delivered_count() const { return delivered_count_; }
    std::size_t dropped_count() const { return dropped_count_; }
    std::size_t rejected_count() const { return rejected_count_; }

private:
    enum class route { lobby_only, connect_then_lobby };

    typedef std::pair<std::string, std::string> link;

    struct queued_envelope {
        lobby_fixture* target;
        std::string authenticated_source_id;
        std::string target_id;
        std::vector<u8> serialized;
        message_type type;
        u64 due_step;
        route destination;
    };

    struct rejection_rule {
        message_type type;
        std::string authenticated_source_id;
        std::string target_id;
        std::size_t remaining;
    };

    static link link_key(const std::string& first, const std::string& second) {
        return first < second ? link(first, second) : link(second, first);
    }

    bool blocked(const std::string& first, const std::string& second) const {
        return blocked_links_.find(link_key(first, second)) != blocked_links_.end();
    }

    static bool on_link(const queued_envelope& queued, const std::string& first,
                        const std::string& second) {
        return (queued.authenticated_source_id == first && queued.target_id == second) ||
               (queued.authenticated_source_id == second && queued.target_id == first);
    }

    bool capture(lobby_fixture& source, const net_envelope& envelope,
                 const std::vector<u8>& serialized) {
        const std::string source_id = source.settings.product_user_id();
        if (envelope.game_id != source.settings.product_id()) {
            return false;
        }
        for (std::size_t i = 0; i < rejections_.size(); ++i) {
            rejection_rule& rule = rejections_[i];
            if (rule.remaining != 0 &&
                rule.type == static_cast<message_type>(envelope.type_tag) &&
                rule.authenticated_source_id == source_id &&
                rule.target_id == envelope.dest_id) {
                --rule.remaining;
                ++rejected_count_;
                return false;
            }
        }
        if (!envelope.dest_id.empty()) {
            std::map<std::string, lobby_fixture*>::iterator target =
                endpoints_.find(envelope.dest_id);
            if (target == endpoints_.end() || target->second == &source) {
                return false;
            }
            if (blocked(source_id, target->first)) {
                return false;
            }
            schedule_serialized(*target->second, source_id, serialized, 0, route::lobby_only);
            return true;
        }

        // One ticket for each receiver, so one copy can be lost alone.
        bool captured = false;
        std::map<std::string, lobby_fixture*>::iterator target = endpoints_.begin();
        for (; target != endpoints_.end(); ++target) {
            if (target->second != &source && !blocked(source_id, target->first)) {
                schedule_serialized(*target->second, source_id, serialized, 0,
                                    route::lobby_only);
                captured = true;
            }
        }
        return captured;
    }

    ticket schedule_serialized(lobby_fixture& target,
                               const std::string& authenticated_source_id,
                               const std::vector<u8>& serialized, u64 delay_steps,
                               route destination) {
        byte_reader reader(serialized.data(), serialized.size());
        net_envelope envelope;
        if (!deserialize(reader, envelope) || !reader.at_end()) {
            return 0;
        }
        queued_envelope queued;
        queued.target = &target;
        queued.authenticated_source_id = authenticated_source_id;
        queued.target_id = target.settings.product_user_id();
        queued.serialized = serialized;
        queued.type = static_cast<message_type>(envelope.type_tag);
        queued.due_step = current_step_ + delay_steps;
        queued.destination = destination;
        return insert(queued);
    }

    ticket insert(const queued_envelope& queued) {
        const ticket id = next_ticket_++;
        queued_[id] = queued;
        return id;
    }

    u64 current_step_ = 0;
    ticket next_ticket_ = 1;
    std::size_t delivered_count_ = 0;
    std::size_t dropped_count_ = 0;
    std::size_t rejected_count_ = 0;
    std::map<std::string, lobby_fixture*> endpoints_;
    std::vector<lobby_fixture*> attached_;
    std::set<link> blocked_links_;
    std::map<ticket, queued_envelope> queued_;
    std::vector<rejection_rule> rejections_;
};

void connect_lifecycle(lobby_fixture& fx, const std::string& peer_id) {
    net_envelope connected;
    connected.type_tag = static_cast<u16>(message_type::peer_connected);
    connected.source_id = peer_id;
    REQUIRE(fx.lobby.on_network_message(connected));
}

void make_known_peer(lobby_fixture& fx, const std::string& peer_id) {
    connect_infos peer;
    peer.product_user_id = peer_id;
    peer.display_name = "Peer";
    byte_writer writer;
    serialize(writer, peer);
    net_envelope envelope;
    envelope.type_tag = static_cast<u16>(message_type::connect_response);
    envelope.source_id = peer_id;
    envelope.game_id = fx.settings.product_id();
    envelope.payload = writer.data();
    REQUIRE(fx.connect.on_network_message(envelope));
    REQUIRE(fx.connect.is_known_peer(peer_id));
    connect_lifecycle(fx, peer_id);
}

std::string create_joinable_lobby(lobby_fixture& host, const char* bucket,
                                  const char* lobby_id = 0) {
    EOS_Lobby_CreateLobbyOptions create = {};
    create.ApiVersion = EOS_LOBBY_CREATELOBBY_API_LATEST;
    create.LocalUserId = host.me();
    create.MaxLobbyMembers = 4;
    create.PermissionLevel = EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED;
    create.BucketId = bucket;
    create.bAllowInvites = EOS_TRUE;
    create.bEnableJoinById = EOS_TRUE;
    create.LobbyId = lobby_id;
    host.lobby.create_lobby(&create, 0, on_create);
    host.callbacks.tick();
    REQUIRE(g_create_result == EOS_EResult::EOS_Success);
    REQUIRE_FALSE(g_lobby_id.empty());
    return g_lobby_id;
}

void complete_join_ack(lobby_fixture& host, lobby_fixture& client,
                       lobby_fault_transport& faults) {
    const std::string owner_id = host.settings.product_user_id();
    const std::string client_id = client.settings.product_user_id();
    const lobby_fault_transport::ticket acknowledgement =
        faults.next(message_type::lobby_join_ack, client_id, owner_id);
    REQUIRE(acknowledgement != 0);
    REQUIRE(faults.deliver(acknowledgement));
    const lobby_fault_transport::ticket response =
        faults.next(message_type::lobby_join_ack_response, owner_id, client_id);
    REQUIRE(response != 0);
    REQUIRE(faults.deliver(response));
    REQUIRE(host.lobby.provisional_join_count_for_test() == 0);
}

lobby_fault_transport::ticket begin_join_awaiting_ack(
    lobby_fixture& host, lobby_fixture& client, lobby_fault_transport& faults,
    const std::string& lobby_id, join_by_id_capture& joined) {
    const std::string owner_id = host.settings.product_user_id();
    const std::string client_id = client.settings.product_user_id();
    EOS_Lobby_JoinLobbyByIdOptions join = {};
    join.ApiVersion = EOS_LOBBY_JOINLOBBYBYID_API_LATEST;
    join.LobbyId = lobby_id.c_str();
    join.LocalUserId = client.me();
    client.lobby.join_lobby_by_id(&join, &joined, on_join_by_id_capture);

    const lobby_fault_transport::ticket probe = faults.next(
        message_type::lobby_join_probe_request, client_id, owner_id);
    REQUIRE(probe != 0);
    REQUIRE(faults.deliver(probe));
    const lobby_fault_transport::ticket probe_response = faults.next(
        message_type::lobby_join_probe_response, owner_id, client_id);
    REQUIRE(probe_response != 0);
    REQUIRE(faults.deliver(probe_response));
    const lobby_fault_transport::ticket request = faults.next(
        message_type::lobby_join_request, client_id, owner_id);
    REQUIRE(request != 0);
    REQUIRE(faults.deliver(request));
    const lobby_fault_transport::ticket response = faults.next(
        message_type::lobby_join_response, owner_id, client_id);
    REQUIRE(response != 0);
    REQUIRE(faults.deliver(response));

    const lobby_fault_transport::ticket acknowledgement = faults.next(
        message_type::lobby_join_ack, client_id, owner_id);
    REQUIRE(acknowledgement != 0);
    return acknowledgement;
}

void deliver_ack_and_drop_echo(lobby_fixture& host, lobby_fixture& client,
                               lobby_fault_transport& faults,
                               lobby_fault_transport::ticket acknowledgement) {
    const std::string owner_id = host.settings.product_user_id();
    const std::string client_id = client.settings.product_user_id();
    REQUIRE(faults.deliver(acknowledgement));
    REQUIRE(host.lobby.provisional_join_count_for_test() == 0);
    const lobby_fault_transport::ticket echo = faults.next(
        message_type::lobby_join_ack_response, owner_id, client_id);
    REQUIRE(echo != 0);
    REQUIRE(faults.drop(echo));
}

std::string join_over_fault_transport(lobby_fixture& host, lobby_fixture& client,
                                      lobby_fault_transport& faults, const char* bucket,
                                      bool allow_host_migration = true) {
    const std::string owner_id = host.settings.product_user_id();
    const std::string client_id = client.settings.product_user_id();
    REQUIRE(owner_id != client_id);

    EOS_Lobby_CreateLobbyOptions create = {};
    create.ApiVersion = EOS_LOBBY_CREATELOBBY_API_LATEST;
    create.LocalUserId = host.me();
    create.MaxLobbyMembers = 4;
    create.PermissionLevel = EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED;
    create.BucketId = bucket;
    create.bAllowInvites = EOS_TRUE;
    create.bDisableHostMigration = allow_host_migration ? EOS_FALSE : EOS_TRUE;
    create.bEnableJoinById = EOS_TRUE;
    host.lobby.create_lobby(&create, 0, on_create);
    host.callbacks.tick();
    REQUIRE(g_create_result == EOS_EResult::EOS_Success);
    const std::string lobby_id = g_lobby_id;

    make_known_peer(host, client_id);
    make_known_peer(client, owner_id);
    REQUIRE(faults.attach(host));
    REQUIRE(faults.attach(client));

    join_by_id_capture joined;
    EOS_Lobby_JoinLobbyByIdOptions join = {};
    join.ApiVersion = EOS_LOBBY_JOINLOBBYBYID_API_LATEST;
    join.LobbyId = lobby_id.c_str();
    join.LocalUserId = client.me();
    client.lobby.join_lobby_by_id(&join, &joined, on_join_by_id_capture);
    REQUIRE(client.lobby.pending_operation_count() == 1);

    const lobby_fault_transport::ticket probe_request = faults.next(
        message_type::lobby_join_probe_request, client_id, owner_id);
    REQUIRE(probe_request != 0);
    REQUIRE(faults.deliver(probe_request));
    const lobby_fault_transport::ticket probe_response = faults.next(
        message_type::lobby_join_probe_response, owner_id, client_id);
    REQUIRE(probe_response != 0);
    REQUIRE(faults.deliver(probe_response));
    const lobby_fault_transport::ticket join_request = faults.next(
        message_type::lobby_join_request, client_id, owner_id);
    REQUIRE(join_request != 0);
    REQUIRE(faults.deliver(join_request));
    const lobby_fault_transport::ticket join_response = faults.next(
        message_type::lobby_join_response, owner_id, client_id);
    REQUIRE(join_response != 0);
    REQUIRE(faults.deliver(join_response));
    complete_join_ack(host, client, faults);

    host.callbacks.tick();
    client.callbacks.tick();
    REQUIRE(joined.callback_count == 1);
    REQUIRE(joined.result == EOS_EResult::EOS_Success);
    REQUIRE(joined.lobby_id == lobby_id);
    REQUIRE(client.lobby.pending_operation_count() == 0);
    REQUIRE(faults.pending_count() == 0);
    return lobby_id;
}

lobby_infos decode_lobby_infos_ticket(const lobby_fault_transport& faults,
                                      lobby_fault_transport::ticket ticket) {
    const std::vector<u8> serialized = faults.serialized(ticket);
    REQUIRE_FALSE(serialized.empty());
    byte_reader envelope_reader(serialized.data(), serialized.size());
    net_envelope envelope;
    REQUIRE(deserialize(envelope_reader, envelope));
    REQUIRE(envelope_reader.at_end());
    REQUIRE(envelope.type_tag == static_cast<u16>(message_type::lobby_infos));
    byte_reader payload_reader(envelope.payload.data(), envelope.payload.size());
    lobby_infos infos;
    REQUIRE(deserialize(payload_reader, infos));
    REQUIRE(payload_reader.at_end());
    return infos;
}

lobby_destroy decode_lobby_destroy_ticket(const lobby_fault_transport& faults,
                                           lobby_fault_transport::ticket ticket) {
    const std::vector<u8> serialized = faults.serialized(ticket);
    REQUIRE_FALSE(serialized.empty());
    byte_reader envelope_reader(serialized.data(), serialized.size());
    net_envelope envelope;
    REQUIRE(deserialize(envelope_reader, envelope));
    REQUIRE(envelope_reader.at_end());
    REQUIRE(envelope.type_tag == static_cast<u16>(message_type::lobby_destroy));
    byte_reader payload_reader(envelope.payload.data(), envelope.payload.size());
    lobby_destroy notice;
    REQUIRE(deserialize(payload_reader, notice));
    REQUIRE(payload_reader.at_end());
    return notice;
}

lobby_join_response decode_lobby_join_response_ticket(
    const lobby_fault_transport& faults, lobby_fault_transport::ticket ticket) {
    const std::vector<u8> serialized = faults.serialized(ticket);
    REQUIRE_FALSE(serialized.empty());
    byte_reader envelope_reader(serialized.data(), serialized.size());
    net_envelope envelope;
    REQUIRE(deserialize(envelope_reader, envelope));
    REQUIRE(envelope_reader.at_end());
    REQUIRE(envelope.type_tag == static_cast<u16>(message_type::lobby_join_response));
    byte_reader payload_reader(envelope.payload.data(), envelope.payload.size());
    lobby_join_response response;
    REQUIRE(deserialize(payload_reader, response));
    REQUIRE(payload_reader.at_end());
    return response;
}

lobby_leave_request decode_lobby_leave_ticket(
    const lobby_fault_transport& faults, lobby_fault_transport::ticket ticket) {
    const std::vector<u8> serialized = faults.serialized(ticket);
    REQUIRE_FALSE(serialized.empty());
    byte_reader envelope_reader(serialized.data(), serialized.size());
    net_envelope envelope;
    REQUIRE(deserialize(envelope_reader, envelope));
    REQUIRE(envelope_reader.at_end());
    REQUIRE(envelope.type_tag == static_cast<u16>(message_type::lobby_leave));
    byte_reader payload_reader(envelope.payload.data(), envelope.payload.size());
    lobby_leave_request request;
    REQUIRE(deserialize(payload_reader, request));
    REQUIRE(payload_reader.at_end());
    return request;
}

lobby_mutation_response decode_lobby_mutation_response_ticket(
    const lobby_fault_transport& faults, lobby_fault_transport::ticket ticket,
    message_type expected_type = message_type::lobby_leave_response) {
    const std::vector<u8> serialized = faults.serialized(ticket);
    REQUIRE_FALSE(serialized.empty());
    byte_reader envelope_reader(serialized.data(), serialized.size());
    net_envelope envelope;
    REQUIRE(deserialize(envelope_reader, envelope));
    REQUIRE(envelope_reader.at_end());
    REQUIRE(envelope.type_tag == static_cast<u16>(expected_type));
    byte_reader payload_reader(envelope.payload.data(), envelope.payload.size());
    lobby_mutation_response response;
    REQUIRE(deserialize(payload_reader, response));
    REQUIRE(payload_reader.at_end());
    return response;
}

EOS_Lobby_AttributeData string_attr(const char* key, const char* value) {
    EOS_Lobby_AttributeData data = {};
    data.ApiVersion = EOS_LOBBY_ATTRIBUTEDATA_API_LATEST;
    data.Key = key;
    data.ValueType = EOS_EAttributeType::EOS_AT_STRING;
    data.Value.AsUtf8 = value;
    return data;
}

EOS_Lobby_AttributeData int64_attr(const char* key, i64 value) {
    EOS_Lobby_AttributeData data = {};
    data.ApiVersion = EOS_LOBBY_ATTRIBUTEDATA_API_LATEST;
    data.Key = key;
    data.ValueType = EOS_EAttributeType::EOS_AT_INT64;
    data.Value.AsInt64 = value;
    return data;
}

lobby_infos seed_joined_lobby(lobby_fixture& fx, const std::string& lobby_id,
                               const std::string& owner_id,
                               bool allow_host_migration = true, u64 incarnation = 1,
                               u64 request_id = 1) {
    connect_lifecycle(fx, owner_id);
    EOS_Lobby_JoinLobbyByIdOptions join = {};
    join.ApiVersion = EOS_LOBBY_JOINLOBBYBYID_API_LATEST;
    join.LobbyId = lobby_id.c_str();
    join.LocalUserId = fx.me();
    fx.lobby.join_lobby_by_id(&join, 0, on_join_by_id_result);

    lobby_join_probe_response probe;
    probe.request_id = request_id;
    probe.incarnation = incarnation;
    probe.reason = static_cast<i32>(EOS_EResult::EOS_Success);
    byte_writer probe_writer;
    serialize(probe_writer, probe);
    net_envelope probe_envelope;
    probe_envelope.type_tag = static_cast<u16>(message_type::lobby_join_probe_response);
    probe_envelope.source_id = owner_id;
    probe_envelope.game_id = fx.settings.product_id();
    probe_envelope.payload = probe_writer.data();
    fx.lobby.on_network_message(probe_envelope);

    lobby_infos infos;
    infos.lobby_id = lobby_id;
    infos.incarnation = incarnation;
    infos.revision = 2;
    infos.owner_id = owner_id;
    infos.permission_level =
        static_cast<i32>(EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED);
    infos.max_members = 4;
    infos.allow_host_migration = allow_host_migration;
    lobby_member owner;
    owner.user_id = owner_id;
    owner.revision = 1;
    lobby_member self;
    self.user_id = fx.settings.product_user_id();
    self.revision = 2;
    infos.members.push_back(owner);
    infos.members.push_back(self);
    infos.available_slots = 2;

    lobby_join_response verdict;
    verdict.request_id = request_id;
    verdict.lobby_id = lobby_id;
    verdict.player_id = fx.settings.product_user_id();
    verdict.reason = static_cast<i32>(EOS_EResult::EOS_Success);
    verdict.has_infos = true;
    verdict.infos = infos;
    byte_writer verdict_writer;
    serialize(verdict_writer, verdict);
    net_envelope verdict_envelope;
    verdict_envelope.type_tag = static_cast<u16>(message_type::lobby_join_response);
    verdict_envelope.source_id = owner_id;
    verdict_envelope.game_id = fx.settings.product_id();
    verdict_envelope.payload = verdict_writer.data();
    fx.lobby.on_network_message(verdict_envelope);
    lobby_join_ack acknowledgement;
    acknowledgement.request_id = request_id;
    acknowledgement.lobby_id = lobby_id;
    acknowledgement.incarnation = incarnation;
    byte_writer acknowledgement_writer;
    serialize(acknowledgement_writer, acknowledgement);
    net_envelope acknowledgement_envelope;
    acknowledgement_envelope.type_tag =
        static_cast<u16>(message_type::lobby_join_ack_response);
    acknowledgement_envelope.source_id = owner_id;
    acknowledgement_envelope.game_id = fx.settings.product_id();
    acknowledgement_envelope.payload = acknowledgement_writer.data();
    fx.lobby.on_network_message(acknowledgement_envelope);
    fx.callbacks.tick();
    return infos;
}

void inject_lobby_infos(lobby_fixture& fx, const lobby_infos& infos,
                        const std::string& source_id) {
    lobby_infos newer = infos;
    ++newer.revision;
    for (std::size_t i = 0; i < newer.members.size(); ++i) {
        newer.members[i].revision = newer.revision;
    }
    byte_writer writer;
    serialize(writer, newer);
    net_envelope envelope;
    envelope.type_tag = static_cast<u16>(message_type::lobby_infos);
    envelope.source_id = source_id;
    envelope.game_id = fx.settings.product_id();
    envelope.payload = writer.data();
    fx.lobby.on_network_message(envelope);
}

template<class Message>
void inject_message(lobby_fixture& fx, message_type type, const std::string& source_id,
                    const Message& message, bool trailing_byte = false) {
    byte_writer writer;
    serialize(writer, message);
    std::vector<u8> payload = writer.data();
    if (trailing_byte) {
        payload.push_back(0xff);
    }
    net_envelope envelope;
    envelope.type_tag = static_cast<u16>(type);
    envelope.source_id = source_id;
    envelope.game_id = fx.settings.product_id();
    envelope.payload = payload;
    REQUIRE(fx.lobby.on_network_message(envelope));
}

lobby_infos joined_snapshot(const std::string& lobby_id, const std::string& owner_id,
                            const std::string& member_id, u64 revision = 2) {
    lobby_infos infos;
    infos.lobby_id = lobby_id;
    infos.revision = revision;
    infos.owner_id = owner_id;
    infos.permission_level =
        static_cast<i32>(EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED);
    infos.max_members = 4;
    infos.available_slots = 2;
    lobby_member owner;
    owner.user_id = owner_id;
    owner.revision = 1;
    lobby_member member;
    member.user_id = member_id;
    member.revision = revision;
    infos.members.push_back(owner);
    infos.members.push_back(member);
    return infos;
}

lobby_infos successor_handoff_snapshot(const std::string& lobby_id, u64 incarnation,
                                        const std::string& predecessor_id,
                                        const std::string& successor_id,
                                        const std::string& member_id) {
    lobby_infos infos = joined_snapshot(lobby_id, predecessor_id, member_id, 3);
    infos.incarnation = incarnation;
    infos.owner_id = successor_id;
    lobby_member successor;
    successor.user_id = successor_id;
    successor.revision = 3;
    infos.members.push_back(successor);
    infos.available_slots = 1;
    return infos;
}

lobby_infos successor_absence_snapshot(const lobby_infos& handoff) {
    lobby_infos infos = handoff;
    infos.revision = handoff.revision + 1;
    REQUIRE(infos.members.size() == 3);
    infos.members.erase(infos.members.begin() + 1);
    infos.available_slots = 2;
    return infos;
}

} // namespace

TEST_CASE("creating a lobby gives it an id and seats the owner") {
    lobby_fixture fx;
    const std::string id = fx.host("Region:Coop", 4, EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED);
    CHECK(g_create_result == EOS_EResult::EOS_Success);
    CHECK(id.size() == 32);

    EOS_HLobbyDetails details = fx.details_for(id);
    EOS_LobbyDetails_GetMemberCountOptions count = {};
    count.ApiVersion = EOS_LOBBYDETAILS_GETMEMBERCOUNT_API_LATEST;
    CHECK(fx.lobby.details_member_count(details, &count) == 1);

    EOS_LobbyDetails_GetLobbyOwnerOptions owner = {};
    owner.ApiVersion = EOS_LOBBYDETAILS_GETLOBBYOWNER_API_LATEST;
    CHECK(fx.lobby.details_get_lobby_owner(details, &owner) == fx.me());

    EOS_LobbyDetails_Info* info = 0;
    REQUIRE(fx.lobby.details_copy_info(details, &info) == EOS_EResult::EOS_Success);
    REQUIRE((info != 0));
    CHECK(std::string(info->BucketId) == "Region:Coop");
    CHECK(info->MaxMembers == 4);
    CHECK(info->AvailableSlots == 3); // the owner holds one seat
    release_lobby_details_info(info);
    fx.lobby.details_release(details);
}

TEST_CASE("modifying a lobby keeps what it was not asked to change") {
    lobby_fixture fx;
    const std::string id = fx.host("Region:Coop", 4, EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED);

    EOS_Lobby_UpdateLobbyModificationOptions open = {};
    open.ApiVersion = EOS_LOBBY_UPDATELOBBYMODIFICATION_API_LATEST;
    open.LobbyId = id.c_str();
    open.LocalUserId = fx.me();
    EOS_HLobbyModification modification = 0;
    REQUIRE(fx.lobby.update_lobby_modification(&open, &modification) == EOS_EResult::EOS_Success);

    EOS_LobbyModification_SetMaxMembersOptions members = {};
    members.ApiVersion = EOS_LOBBYMODIFICATION_SETMAXMEMBERS_API_LATEST;
    members.MaxMembers = 8;
    CHECK(fx.lobby.modification_set_max_members(modification, &members) == EOS_EResult::EOS_Success);

    EOS_Lobby_UpdateLobbyOptions update = {};
    update.ApiVersion = EOS_LOBBY_UPDATELOBBY_API_LATEST;
    update.LobbyModificationHandle = modification;
    fx.lobby.update_lobby(&update, 0, on_update_lobby);
    fx.callbacks.tick();
    CHECK(g_simple_result == EOS_EResult::EOS_Success);
    fx.lobby.modification_release(modification);

    EOS_HLobbyDetails details = fx.details_for(id);
    EOS_LobbyDetails_Info* info = 0;
    REQUIRE(fx.lobby.details_copy_info(details, &info) == EOS_EResult::EOS_Success);
    CHECK(info->MaxMembers == 8);
    CHECK(std::string(info->BucketId) == "Region:Coop"); // untouched
    release_lobby_details_info(info);
    fx.lobby.details_release(details);
}

// Risk of Rain 2 keeps this handle and reads its own change back through it.
TEST_CASE("an owned lobby details handle reflects committed local member attributes") {
    lobby_fixture fx;
    const std::string id =
        fx.host("Region:Coop", 4, EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED);
    EOS_HLobbyDetails details = fx.details_for(id);

    EOS_Lobby_UpdateLobbyModificationOptions open = {};
    open.ApiVersion = EOS_LOBBY_UPDATELOBBYMODIFICATION_API_LATEST;
    open.LobbyId = id.c_str();
    open.LocalUserId = fx.me();
    EOS_HLobbyModification modification = 0;
    REQUIRE(fx.lobby.update_lobby_modification(&open, &modification) ==
            EOS_EResult::EOS_Success);

    EOS_Lobby_AttributeData platform = string_attr("platform-id", "local-player");
    EOS_LobbyModification_AddMemberAttributeOptions add = {};
    add.ApiVersion = EOS_LOBBYMODIFICATION_ADDMEMBERATTRIBUTE_API_LATEST;
    add.Attribute = &platform;
    add.Visibility = EOS_ELobbyAttributeVisibility::EOS_LAT_PUBLIC;
    REQUIRE(fx.lobby.modification_add_member_attribute(modification, &add) ==
            EOS_EResult::EOS_Success);

    EOS_Lobby_UpdateLobbyOptions update = {};
    update.ApiVersion = EOS_LOBBY_UPDATELOBBY_API_LATEST;
    update.LobbyModificationHandle = modification;
    fx.lobby.update_lobby(&update, 0,
                          reinterpret_cast<EOS_Lobby_OnUpdateLobbyCallback>(on_simple));
    fx.callbacks.tick();
    REQUIRE(g_simple_result == EOS_EResult::EOS_Success);

    EOS_LobbyDetails_CopyMemberAttributeByKeyOptions copy = {};
    copy.ApiVersion = EOS_LOBBYDETAILS_COPYMEMBERATTRIBUTEBYKEY_API_LATEST;
    copy.TargetUserId = fx.me();
    copy.AttrKey = "platform-id";
    EOS_Lobby_Attribute* copied = 0;
    REQUIRE(fx.lobby.details_copy_member_attribute_by_key(details, &copy, &copied) ==
            EOS_EResult::EOS_Success);
    REQUIRE(copied != 0);
    CHECK(std::string(copied->Data->Value.AsUtf8) == "local-player");

    release_lobby_attribute(copied);
    fx.lobby.modification_release(modification);
    fx.lobby.details_release(details);
}

TEST_CASE("a search finds a hosted lobby by its bucket and attribute") {
    lobby_fixture fx;
    const std::string id = fx.host("Coop", 4, EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED);

    EOS_Lobby_UpdateLobbyModificationOptions open = {};
    open.ApiVersion = EOS_LOBBY_UPDATELOBBYMODIFICATION_API_LATEST;
    open.LobbyId = id.c_str();
    open.LocalUserId = fx.me();
    EOS_HLobbyModification modification = 0;
    REQUIRE(fx.lobby.update_lobby_modification(&open, &modification) == EOS_EResult::EOS_Success);
    EOS_Lobby_AttributeData map = string_attr("map", "crab-island");
    EOS_LobbyModification_AddAttributeOptions add = {};
    add.ApiVersion = EOS_LOBBYMODIFICATION_ADDATTRIBUTE_API_LATEST;
    add.Attribute = &map;
    add.Visibility = EOS_ELobbyAttributeVisibility::EOS_LAT_PUBLIC;
    CHECK(fx.lobby.modification_add_attribute(modification, &add) == EOS_EResult::EOS_Success);
    EOS_Lobby_UpdateLobbyOptions update = {};
    update.ApiVersion = EOS_LOBBY_UPDATELOBBY_API_LATEST;
    update.LobbyModificationHandle = modification;
    fx.lobby.update_lobby(&update, 0, on_update_lobby);
    fx.callbacks.tick();
    fx.lobby.modification_release(modification);

    EOS_Lobby_CreateLobbySearchOptions search_options = {};
    search_options.ApiVersion = EOS_LOBBY_CREATELOBBYSEARCH_API_LATEST;
    search_options.MaxResults = 10;
    EOS_HLobbySearch search = 0;
    REQUIRE(fx.lobby.create_lobby_search(&search_options, &search) == EOS_EResult::EOS_Success);
    EOS_Lobby_AttributeData wanted = string_attr("map", "crab-island");
    EOS_LobbySearch_SetParameterOptions parameter = {};
    parameter.ApiVersion = EOS_LOBBYSEARCH_SETPARAMETER_API_LATEST;
    parameter.Parameter = &wanted;
    parameter.ComparisonOp = EOS_EComparisonOp::EOS_CO_EQUAL;
    CHECK(fx.lobby.search_set_parameter(search, &parameter) == EOS_EResult::EOS_Success);

    EOS_LobbySearch_FindOptions find = {};
    find.ApiVersion = EOS_LOBBYSEARCH_FIND_API_LATEST;
    find.LocalUserId = fx.me();
    fx.lobby.search_find(search, &find, 0, on_find);
    fx.callbacks.tick();
    CHECK(g_find_result == EOS_EResult::EOS_Success);
    CHECK(fx.lobby.search_result_count(search) == 1);
    fx.lobby.search_release(search);
}

TEST_CASE("an invite-only lobby is not offered to an open search") {
    lobby_fixture fx;
    fx.host("Coop", 4, EOS_ELobbyPermissionLevel::EOS_LPL_INVITEONLY);

    EOS_Lobby_CreateLobbySearchOptions search_options = {};
    search_options.ApiVersion = EOS_LOBBY_CREATELOBBYSEARCH_API_LATEST;
    search_options.MaxResults = 10;
    EOS_HLobbySearch search = 0;
    REQUIRE(fx.lobby.create_lobby_search(&search_options, &search) == EOS_EResult::EOS_Success);
    EOS_Lobby_AttributeData bucket = string_attr(EOS_LOBBY_SEARCH_BUCKET_ID, "Coop");
    EOS_LobbySearch_SetParameterOptions parameter = {};
    parameter.ApiVersion = EOS_LOBBYSEARCH_SETPARAMETER_API_LATEST;
    parameter.Parameter = &bucket;
    parameter.ComparisonOp = EOS_EComparisonOp::EOS_CO_EQUAL;
    fx.lobby.search_set_parameter(search, &parameter);

    EOS_LobbySearch_FindOptions find = {};
    find.ApiVersion = EOS_LOBBYSEARCH_FIND_API_LATEST;
    find.LocalUserId = fx.me();
    fx.lobby.search_find(search, &find, 0, on_find);
    fx.callbacks.tick();
    CHECK(g_find_result == EOS_EResult::EOS_Success);
    CHECK(fx.lobby.search_result_count(search) == 0); // invite-only, so not advertised
    fx.lobby.search_release(search);
}

TEST_CASE("only the owner may kick or promote") {
    lobby_fixture fx;
    const std::string id = fx.host("Coop", 4, EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED);

    // We host it, but there is nobody else to act on, so an unknown target is refused.
    EOS_ProductUserId ghost = id_registry::instance().get_product_user_id(std::string(32, 'a'));
    EOS_Lobby_KickMemberOptions kick = {};
    kick.ApiVersion = EOS_LOBBY_KICKMEMBER_API_LATEST;
    kick.LobbyId = id.c_str();
    kick.LocalUserId = fx.me();
    kick.TargetUserId = ghost;
    fx.lobby.kick_member(&kick, 0, on_kick);
    fx.callbacks.tick();
    CHECK(g_simple_result == EOS_EResult::EOS_InvalidParameters); // not a member

    // Kicking on a lobby we do not host is refused as not-owner.
    lobby_fixture other;
    const std::string joined_id(32, 'b');
    // Inject a lobby we merely belong to (owner is someone else) by receiving its infos.
    lobby_infos infos;
    infos.lobby_id = joined_id;
    infos.owner_id = std::string(32, 'c');
    infos.max_members = 4;
    lobby_member owner_member;
    owner_member.user_id = infos.owner_id;
    lobby_member self_member;
    self_member.user_id = other.settings.product_user_id();
    infos.members.push_back(owner_member);
    infos.members.push_back(self_member);
    // A lobby that is not ours to kick from answers NotFound.
    kick.LobbyId = joined_id.c_str();
    kick.LocalUserId = other.me();
    other.lobby.kick_member(&kick, 0, on_kick);
    other.callbacks.tick();
    CHECK(g_simple_result == EOS_EResult::EOS_NotFound);
}

TEST_CASE("a forged join verdict from a non-owner is ignored") {
    lobby_fixture fx;
    const std::string id = fx.host("Coop", 4, EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED);

    // A stranger claims our join to some lobby failed; we host this one, so it is not ours to lose.
    lobby_join_response answer;
    answer.lobby_id = id;
    answer.player_id = fx.settings.product_user_id();
    answer.reason = static_cast<i32>(EOS_EResult::EOS_Lobby_TooManyPlayers);
    byte_writer writer;
    serialize(writer, answer);
    net_envelope envelope;
    envelope.type_tag = static_cast<u16>(message_type::lobby_join_response);
    envelope.source_id = std::string(32, 'f'); // not the owner (which is us)
    envelope.game_id = fx.settings.product_id();
    envelope.payload = writer.data();
    fx.lobby.on_network_message(envelope);

    // The lobby we host is still here and intact.
    EOS_HLobbyDetails details = fx.details_for(id);
    EOS_LobbyDetails_GetMemberCountOptions count = {};
    count.ApiVersion = EOS_LOBBYDETAILS_GETMEMBERCOUNT_API_LATEST;
    CHECK(fx.lobby.details_member_count(details, &count) == 1);
    fx.lobby.details_release(details);
}

TEST_CASE("a released lobby sub-handle stops working and can be released again safely") {
    lobby_fixture fx;
    const std::string id = fx.host("Coop", 4, EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED);
    EOS_HLobbyDetails details = fx.details_for(id);

    EOS_LobbyDetails_GetMemberCountOptions count = {};
    count.ApiVersion = EOS_LOBBYDETAILS_GETMEMBERCOUNT_API_LATEST;
    CHECK(fx.lobby.details_member_count(details, &count) == 1);

    fx.lobby.details_release(details);
    CHECK(fx.lobby.details_member_count(details, &count) == 0); // gone
    fx.lobby.details_release(details);                          // double release: no-op
    fx.lobby.details_release(reinterpret_cast<void*>(0xdeadbeef));
    fx.lobby.details_release(0);
}

// The Find callback has no LobbyId, so writing one went past its end.
TEST_CASE("a search with nothing to look for fails cleanly") {
    lobby_fixture fx;
    EOS_Lobby_CreateLobbySearchOptions search_options = {};
    search_options.ApiVersion = EOS_LOBBY_CREATELOBBYSEARCH_API_LATEST;
    search_options.MaxResults = 10;
    EOS_HLobbySearch search = 0;
    REQUIRE(fx.lobby.create_lobby_search(&search_options, &search) == EOS_EResult::EOS_Success);

    EOS_LobbySearch_FindOptions find = {};
    find.ApiVersion = EOS_LOBBYSEARCH_FIND_API_LATEST;
    find.LocalUserId = fx.me();
    g_find_result = EOS_EResult::EOS_Success;
    fx.lobby.search_find(search, &find, 0, on_find); // no id, user, or parameter set
    fx.callbacks.tick();
    CHECK(g_find_result == EOS_EResult::EOS_InvalidParameters);
    fx.lobby.search_release(search);
}

TEST_CASE("a non-owner cannot seize a lobby we are in") {
    lobby_fixture fx;
    const std::string lobby_id(32, 'e');
    const std::string real_owner(32, '1');
    const std::string attacker(32, '2');

    lobby_infos infos = seed_joined_lobby(fx, lobby_id, real_owner);

    // Now the attacker sends a lobby_infos claiming to own the lobby, with a roster of just itself.
    lobby_infos forged = infos;
    ++forged.revision;
    forged.owner_id = attacker;
    lobby_member only_attacker;
    only_attacker.user_id = attacker;
    forged.members[0] = only_attacker;
    byte_writer fw;
    serialize(fw, forged);
    net_envelope fenv;
    fenv.type_tag = static_cast<u16>(message_type::lobby_infos);
    fenv.source_id = attacker;
    fenv.game_id = fx.settings.product_id();
    fenv.payload = fw.data();
    fx.lobby.on_network_message(fenv);

    // Our view is still the real owner's: two members, owned by the real owner.
    EOS_HLobbyDetails details = fx.details_for(lobby_id);
    EOS_LobbyDetails_GetMemberCountOptions count = {};
    count.ApiVersion = EOS_LOBBYDETAILS_GETMEMBERCOUNT_API_LATEST;
    CHECK(fx.lobby.details_member_count(details, &count) == 2);
    EOS_LobbyDetails_GetLobbyOwnerOptions owner = {};
    owner.ApiVersion = EOS_LOBBYDETAILS_GETLOBBYOWNER_API_LATEST;
    CHECK(fx.lobby.details_get_lobby_owner(details, &owner) ==
          id_registry::instance().get_product_user_id(real_owner));
    fx.lobby.details_release(details);
}

TEST_CASE("an abrupt owner disconnect closes a migration-enabled lobby safely") {
    lobby_fixture fx;
    const std::string lobby_id(32, '7');
    const std::string owner_id(32, '8');
    seed_joined_lobby(fx, lobby_id, owner_id);

    net_envelope disconnected;
    disconnected.type_tag = static_cast<u16>(message_type::peer_disconnected);
    disconnected.source_id = owner_id;
    fx.lobby.on_network_message(disconnected);

    EOS_Lobby_CopyLobbyDetailsHandleOptions copy = {};
    copy.ApiVersion = EOS_LOBBY_COPYLOBBYDETAILSHANDLE_API_LATEST;
    copy.LobbyId = lobby_id.c_str();
    copy.LocalUserId = fx.me();
    EOS_HLobbyDetails details = 0;
    const EOS_EResult result = fx.lobby.copy_lobby_details_handle(&copy, &details);
    CHECK(result == EOS_EResult::EOS_NotFound);
    CHECK(details == 0);
}

TEST_CASE("a replicated member attribute change fires the member-update notification") {
    lobby_fixture fx;
    const std::string lobby_id(32, '9');
    const std::string owner_id(32, 'a');
    lobby_infos infos = seed_joined_lobby(fx, lobby_id, owner_id);

    const EOS_NotificationId note =
        fx.lobby.add_notify_lobby_member_update_received(0, on_member_update);
    REQUIRE(note != EOS_INVALID_NOTIFICATIONID);

    session_attribute changed;
    changed.key = "ready";
    changed.value_type = static_cast<i32>(EOS_EAttributeType::EOS_AT_BOOLEAN);
    changed.as_bool = true;
    infos.members[0].attributes.push_back(changed);
    inject_lobby_infos(fx, infos, owner_id);
    fx.callbacks.tick();

    CHECK(g_member_update_count == 1);
    CHECK(g_member_update_lobby == lobby_id);
    CHECK(g_member_update_target == id_registry::instance().get_product_user_id(owner_id));
    fx.lobby.remove_notify(note);
}

TEST_CASE("CreateLobby rejects an explicit LobbyId shorter than the EOS contract minimum") {
    lobby_fixture fx;
    EOS_Lobby_CreateLobbyOptions create = {};
    create.ApiVersion = EOS_LOBBY_CREATELOBBY_API_LATEST;
    create.LocalUserId = fx.me();
    create.MaxLobbyMembers = 4;
    create.PermissionLevel = EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED;
    create.BucketId = "short-id";
    create.LobbyId = "abc";
    g_create_result = EOS_EResult::EOS_UnexpectedError;
    g_lobby_id.clear();
    fx.lobby.create_lobby(&create, 0, on_create);
    CHECK(g_create_result == EOS_EResult::EOS_UnexpectedError);
    fx.callbacks.tick();
    CHECK(g_create_result == EOS_EResult::EOS_InvalidParameters);
    CHECK(g_lobby_id.empty());
}

TEST_CASE("captured RoR2 CreateLobby v9 permission starts presence-only and becomes public") {
    lobby_fixture fx;
    EOS_Lobby_CreateLobbyOptions options = {};
    options.ApiVersion = 9; // RoR2 1.4.0 / managed EOS SDK 1.16.1
    options.LocalUserId = fx.me();
    options.MaxLobbyMembers = 4;
    // Risk of Rain 2 creates every lobby so and makes it public later.
    options.PermissionLevel = EOS_ELobbyPermissionLevel::EOS_LPL_JOINVIAPRESENCE;
    options.bPresenceEnabled = EOS_TRUE;
    options.bAllowInvites = EOS_TRUE;
    // Risk of Rain 2's bucket.
    options.BucketId = "gbx_internal";

    fx.lobby.create_lobby(&options, 0, on_create);
    CHECK(g_create_result == EOS_EResult::EOS_UnexpectedError);
    CHECK(g_lobby_id.empty());
    fx.callbacks.tick();
    REQUIRE(g_create_result == EOS_EResult::EOS_Success);
    REQUIRE_FALSE(g_lobby_id.empty());

    EOS_HLobbyDetails details = fx.details_for(g_lobby_id);
    EOS_LobbyDetails_Info* info = 0;
    REQUIRE(fx.lobby.details_copy_info(details, &info) == EOS_EResult::EOS_Success);
    REQUIRE(info != 0);
    CHECK(std::string(info->BucketId) == "gbx_internal");
    CHECK(info->PermissionLevel == EOS_ELobbyPermissionLevel::EOS_LPL_JOINVIAPRESENCE);
    CHECK(info->bAllowInvites == EOS_TRUE);
    CHECK(info->bAllowHostMigration == EOS_TRUE);
    CHECK(info->bAllowJoinById == EOS_FALSE);
    CHECK(info->bPresenceEnabled == EOS_TRUE);
    release_lobby_details_info(info);
    fx.lobby.details_release(details);

    EOS_Lobby_CreateLobbySearchOptions create_search = {};
    create_search.ApiVersion = EOS_LOBBY_CREATELOBBYSEARCH_API_LATEST;
    create_search.MaxResults = 50;
    EOS_HLobbySearch search = 0;
    REQUIRE(fx.lobby.create_lobby_search(&create_search, &search) == EOS_EResult::EOS_Success);
    EOS_Lobby_AttributeData bucket = string_attr(EOS_LOBBY_SEARCH_BUCKET_ID, "gbx_internal");
    EOS_LobbySearch_SetParameterOptions parameter = {};
    parameter.ApiVersion = EOS_LOBBYSEARCH_SETPARAMETER_API_LATEST;
    parameter.Parameter = &bucket;
    parameter.ComparisonOp = EOS_EComparisonOp::EOS_CO_EQUAL;
    REQUIRE(fx.lobby.search_set_parameter(search, &parameter) == EOS_EResult::EOS_Success);
    EOS_LobbySearch_FindOptions find = {};
    find.ApiVersion = EOS_LOBBYSEARCH_FIND_API_LATEST;
    find.LocalUserId = fx.me();
    fx.lobby.search_find(search, &find, 0, on_find);
    CHECK(g_find_result == EOS_EResult::EOS_UnexpectedError);
    fx.callbacks.tick();
    CHECK(g_find_result == EOS_EResult::EOS_Success);
    CHECK(fx.lobby.search_result_count(search) == 0);

    EOS_Lobby_UpdateLobbyModificationOptions open = {};
    open.ApiVersion = EOS_LOBBY_UPDATELOBBYMODIFICATION_API_LATEST;
    open.LobbyId = g_lobby_id.c_str();
    open.LocalUserId = fx.me();
    EOS_HLobbyModification modification = 0;
    REQUIRE(fx.lobby.update_lobby_modification(&open, &modification) == EOS_EResult::EOS_Success);
    EOS_LobbyModification_SetPermissionLevelOptions permission = {};
    permission.ApiVersion = EOS_LOBBYMODIFICATION_SETPERMISSIONLEVEL_API_LATEST;
    permission.PermissionLevel = EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED;
    REQUIRE(fx.lobby.modification_set_permission_level(modification, &permission) ==
            EOS_EResult::EOS_Success);
    EOS_Lobby_UpdateLobbyOptions update = {};
    update.ApiVersion = EOS_LOBBY_UPDATELOBBY_API_LATEST;
    update.LobbyModificationHandle = modification;
    fx.lobby.update_lobby(&update, 0, on_update_lobby);
    fx.callbacks.tick();
    CHECK(g_simple_result == EOS_EResult::EOS_Success);
    fx.lobby.modification_release(modification);

    g_find_result = EOS_EResult::EOS_UnexpectedError;
    fx.lobby.search_find(search, &find, 0, on_find);
    CHECK(g_find_result == EOS_EResult::EOS_UnexpectedError);
    fx.callbacks.tick();
    CHECK(g_find_result == EOS_EResult::EOS_Success);
    CHECK(fx.lobby.search_result_count(search) == 1);
    EOS_LobbySearch_CopySearchResultByIndexOptions copy_result = {};
    copy_result.ApiVersion = EOS_LOBBYSEARCH_COPYSEARCHRESULTBYINDEX_API_LATEST;
    EOS_HLobbyDetails found = 0;
    REQUIRE(fx.lobby.search_copy_result(search, &copy_result, &found) == EOS_EResult::EOS_Success);
    EOS_LobbyDetails_Info* found_info = 0;
    REQUIRE(fx.lobby.details_copy_info(found, &found_info) == EOS_EResult::EOS_Success);
    CHECK(found_info->bPresenceEnabled == EOS_TRUE);
    release_lobby_details_info(found_info);
    fx.lobby.details_release(found);
    fx.lobby.search_release(search);
}

TEST_CASE("a joined member waits for the owner's attribute echo before changing local state") {
    lobby_fixture fx;
    const std::string lobby_id(32, 'e');
    const std::string owner_id(32, 'f');
    lobby_infos infos = seed_joined_lobby(fx, lobby_id, owner_id);

    const EOS_NotificationId note =
        fx.lobby.add_notify_lobby_member_update_received(0, on_member_update);
    REQUIRE(note != EOS_INVALID_NOTIFICATIONID);

    EOS_Lobby_UpdateLobbyModificationOptions open = {};
    open.ApiVersion = EOS_LOBBY_UPDATELOBBYMODIFICATION_API_LATEST;
    open.LobbyId = lobby_id.c_str();
    open.LocalUserId = fx.me();
    EOS_HLobbyModification modification = 0;
    REQUIRE(fx.lobby.update_lobby_modification(&open, &modification) == EOS_EResult::EOS_Success);

    EOS_LobbyModification_SetBucketIdOptions bucket = {};
    bucket.ApiVersion = EOS_LOBBYMODIFICATION_SETBUCKETID_API_LATEST;
    bucket.BucketId = "not-the-owner";
    CHECK(fx.lobby.modification_set_bucket_id(modification, &bucket) ==
          EOS_EResult::EOS_Lobby_NotOwner);

    EOS_LobbyModification_SetPermissionLevelOptions permission = {};
    permission.ApiVersion = EOS_LOBBYMODIFICATION_SETPERMISSIONLEVEL_API_LATEST;
    permission.PermissionLevel = EOS_ELobbyPermissionLevel::EOS_LPL_INVITEONLY;
    CHECK(fx.lobby.modification_set_permission_level(modification, &permission) ==
          EOS_EResult::EOS_Lobby_NotOwner);

    EOS_LobbyModification_SetMaxMembersOptions maximum = {};
    maximum.ApiVersion = EOS_LOBBYMODIFICATION_SETMAXMEMBERS_API_LATEST;
    maximum.MaxMembers = 8;
    CHECK(fx.lobby.modification_set_max_members(modification, &maximum) ==
          EOS_EResult::EOS_Lobby_NotOwner);

    EOS_LobbyModification_SetInvitesAllowedOptions invites = {};
    invites.ApiVersion = EOS_LOBBYMODIFICATION_SETINVITESALLOWED_API_LATEST;
    invites.bInvitesAllowed = EOS_FALSE;
    CHECK(fx.lobby.modification_set_invites_allowed(modification, &invites) ==
          EOS_EResult::EOS_Lobby_NotOwner);

    EOS_LobbyModification_SetAllowedPlatformIdsOptions platforms = {};
    platforms.ApiVersion = EOS_LOBBYMODIFICATION_SETALLOWEDPLATFORMIDS_API_LATEST;
    CHECK(fx.lobby.modification_set_allowed_platform_ids(modification, &platforms) ==
          EOS_EResult::EOS_Lobby_NotOwner);

    EOS_Lobby_AttributeData lobby_data = string_attr("owner-only", "no");
    EOS_LobbyModification_AddAttributeOptions add_lobby = {};
    add_lobby.ApiVersion = EOS_LOBBYMODIFICATION_ADDATTRIBUTE_API_LATEST;
    add_lobby.Attribute = &lobby_data;
    add_lobby.Visibility = EOS_ELobbyAttributeVisibility::EOS_LAT_PUBLIC;
    CHECK(fx.lobby.modification_add_attribute(modification, &add_lobby) ==
          EOS_EResult::EOS_Lobby_NotOwner);

    EOS_LobbyModification_RemoveAttributeOptions remove_lobby = {};
    remove_lobby.ApiVersion = EOS_LOBBYMODIFICATION_REMOVEATTRIBUTE_API_LATEST;
    remove_lobby.Key = "owner-only";
    CHECK(fx.lobby.modification_remove_attribute(modification, &remove_lobby) ==
          EOS_EResult::EOS_Lobby_NotOwner);

    EOS_LobbyModification_RemoveMemberAttributeOptions remove_member = {};
    remove_member.ApiVersion = EOS_LOBBYMODIFICATION_REMOVEMEMBERATTRIBUTE_API_LATEST;
    remove_member.Key = "obsolete";
    CHECK(fx.lobby.modification_remove_member_attribute(modification, &remove_member) ==
          EOS_EResult::EOS_Success);

    EOS_Lobby_AttributeData data = string_attr("ready", "yes");
    EOS_LobbyModification_AddMemberAttributeOptions add = {};
    add.ApiVersion = EOS_LOBBYMODIFICATION_ADDMEMBERATTRIBUTE_API_LATEST;
    add.Attribute = &data;
    add.Visibility = EOS_ELobbyAttributeVisibility::EOS_LAT_PUBLIC;
    REQUIRE(fx.lobby.modification_add_member_attribute(modification, &add) ==
            EOS_EResult::EOS_Success);

    EOS_Lobby_UpdateLobbyOptions update = {};
    update.ApiVersion = EOS_LOBBY_UPDATELOBBY_API_LATEST;
    update.LobbyModificationHandle = modification;
    fx.lobby.update_lobby(&update, 0, on_update_lobby);

    // Until the owner answers, nothing may change here.
    EOS_HLobbyDetails before = fx.details_for(lobby_id);
    EOS_LobbyDetails_GetMemberAttributeCountOptions count = {};
    count.ApiVersion = EOS_LOBBYDETAILS_GETMEMBERATTRIBUTECOUNT_API_LATEST;
    count.TargetUserId = fx.me();
    CHECK(fx.lobby.details_member_attribute_count(before, &count) == 0);
    fx.lobby.details_release(before);
    CHECK(g_member_update_count == 0);

    session_attribute changed;
    changed.key = "ready";
    changed.value_type = static_cast<i32>(EOS_EAttributeType::EOS_AT_STRING);
    changed.as_string = "yes";
    infos.members[1].attributes.push_back(changed);
    ++infos.revision;
    infos.members[1].revision = infos.revision;
    lobby_mutation_response accepted;
    accepted.request_id = 2;
    accepted.lobby_id = lobby_id;
    accepted.player_id = fx.settings.product_user_id();
    accepted.reason = static_cast<i32>(EOS_EResult::EOS_Success);
    accepted.has_infos = true;
    accepted.infos = infos;
    inject_message(fx, message_type::lobby_member_update_response, owner_id, accepted);
    fx.callbacks.tick();

    CHECK(g_simple_result == EOS_EResult::EOS_Success);
    CHECK(g_member_update_count == 1);
    CHECK(g_member_update_lobby == lobby_id);
    CHECK(g_member_update_target == fx.me());

    EOS_HLobbyDetails after = fx.details_for(lobby_id);
    CHECK(fx.lobby.details_member_attribute_count(after, &count) == 1);
    fx.lobby.details_release(after);
    fx.lobby.modification_release(modification);
    fx.lobby.remove_notify(note);
}

TEST_CASE("a member's update waits for the owner's answer and does not time out at once") {
    lobby_fixture fx;
    const std::string lobby_id(32, 'a');
    seed_joined_lobby(fx, lobby_id, std::string(32, 'b'));
    EOS_Lobby_UpdateLobbyModificationOptions open = {};
    open.ApiVersion = EOS_LOBBY_UPDATELOBBYMODIFICATION_API_LATEST;
    open.LobbyId = lobby_id.c_str();
    open.LocalUserId = fx.me();
    EOS_HLobbyModification modification = 0;
    REQUIRE(fx.lobby.update_lobby_modification(&open, &modification) == EOS_EResult::EOS_Success);
    EOS_Lobby_AttributeData data = string_attr("ready", "yes");
    EOS_LobbyModification_AddMemberAttributeOptions add = {};
    add.ApiVersion = EOS_LOBBYMODIFICATION_ADDMEMBERATTRIBUTE_API_LATEST;
    add.Attribute = &data;
    add.Visibility = EOS_ELobbyAttributeVisibility::EOS_LAT_PUBLIC;
    REQUIRE(fx.lobby.modification_add_member_attribute(modification, &add) ==
            EOS_EResult::EOS_Success);
    EOS_Lobby_UpdateLobbyOptions update = {};
    update.ApiVersion = EOS_LOBBY_UPDATELOBBY_API_LATEST;
    update.LobbyModificationHandle = modification;
    fx.lobby.update_lobby(&update, 0, on_update_lobby);
    REQUIRE(fx.lobby.pending_operation_count() == 1);
    fx.callbacks.tick();
    fx.callbacks.tick();
    CHECK(fx.lobby.pending_operation_count() == 1);
    fx.lobby.modification_release(modification);
}

TEST_CASE("a joined non-owner cannot destroy the lobby") {
    lobby_fixture fx;
    const std::string lobby_id(32, 'd');
    const std::string owner_id(32, 'c');
    seed_joined_lobby(fx, lobby_id, owner_id);

    const std::size_t outbound_before = fx.lobby.outbound_message_count();
    g_create_result = EOS_EResult::EOS_UnexpectedError;
    g_lobby_id.clear();
    g_simple_callback_count = 0;
    EOS_Lobby_DestroyLobbyOptions destroy = {};
    destroy.ApiVersion = EOS_LOBBY_DESTROYLOBBY_API_LATEST;
    destroy.LocalUserId = fx.me();
    destroy.LobbyId = lobby_id.c_str();
    fx.lobby.destroy_lobby(&destroy, 0, on_destroy_with_id);

    CHECK(g_simple_callback_count == 0);
    fx.callbacks.tick();
    CHECK(g_simple_callback_count == 1);
    CHECK(g_create_result == EOS_EResult::EOS_Lobby_NotOwner);
    CHECK(g_lobby_id == lobby_id);
    CHECK(fx.lobby.outbound_message_count() == outbound_before);
    CHECK(fx.lobby.pending_operation_count() == 0);

    EOS_HLobbyDetails details = fx.details_for(lobby_id);
    EOS_LobbyDetails_GetMemberCountOptions count = {};
    count.ApiVersion = EOS_LOBBYDETAILS_GETMEMBERCOUNT_API_LATEST;
    CHECK(fx.lobby.details_member_count(details, &count) == 2);
    fx.lobby.details_release(details);
}

TEST_CASE("UpdateLobby rebases a stale member delta onto newer serialized lobby state") {
    lobby_fixture host;
    lobby_fixture client;
    lobby_fault_transport faults;
    const std::string owner_id = host.settings.product_user_id();
    const std::string client_id = client.settings.product_user_id();
    const std::string lobby_id = join_over_fault_transport(
        host, client, faults, "stale-member-delta", true);

    // Staged before the host's change, so the handle's lobby fields are stale.
    EOS_Lobby_UpdateLobbyModificationOptions open = {};
    open.ApiVersion = EOS_LOBBY_UPDATELOBBYMODIFICATION_API_LATEST;
    open.LocalUserId = client.me();
    open.LobbyId = lobby_id.c_str();
    EOS_HLobbyModification stale_member_change = 0;
    REQUIRE(client.lobby.update_lobby_modification(&open, &stale_member_change) ==
            EOS_EResult::EOS_Success);
    EOS_Lobby_AttributeData ready = string_attr("ready", "yes");
    EOS_LobbyModification_AddMemberAttributeOptions add_member = {};
    add_member.ApiVersion = EOS_LOBBYMODIFICATION_ADDMEMBERATTRIBUTE_API_LATEST;
    add_member.Attribute = &ready;
    add_member.Visibility = EOS_ELobbyAttributeVisibility::EOS_LAT_PUBLIC;
    REQUIRE(client.lobby.modification_add_member_attribute(stale_member_change, &add_member) ==
            EOS_EResult::EOS_Success);

    open.LocalUserId = host.me();
    EOS_HLobbyModification bucket_change = 0;
    REQUIRE(host.lobby.update_lobby_modification(&open, &bucket_change) ==
            EOS_EResult::EOS_Success);
    EOS_LobbyModification_SetBucketIdOptions bucket = {};
    bucket.ApiVersion = EOS_LOBBYMODIFICATION_SETBUCKETID_API_LATEST;
    bucket.BucketId = "new-authoritative-bucket";
    REQUIRE(host.lobby.modification_set_bucket_id(bucket_change, &bucket) ==
            EOS_EResult::EOS_Success);

    g_simple_result = EOS_EResult::EOS_UnexpectedError;
    g_simple_callback_count = 0;
    EOS_Lobby_UpdateLobbyOptions update = {};
    update.ApiVersion = EOS_LOBBY_UPDATELOBBY_API_LATEST;
    update.LobbyModificationHandle = bucket_change;
    host.lobby.update_lobby(&update, 0, on_update_lobby);
    CHECK(g_simple_callback_count == 0);
    const lobby_fault_transport::ticket newer_snapshot = faults.next(
        message_type::lobby_infos, owner_id, client_id);
    REQUIRE(newer_snapshot != 0);
    host.callbacks.tick();
    REQUIRE(g_simple_callback_count == 1);
    REQUIRE(g_simple_result == EOS_EResult::EOS_Success);
    host.lobby.modification_release(bucket_change);
    REQUIRE(faults.deliver(newer_snapshot));
    client.callbacks.tick();

    // Only the member's change may go out.
    g_simple_result = EOS_EResult::EOS_UnexpectedError;
    g_simple_callback_count = 0;
    update.LobbyModificationHandle = stale_member_change;
    client.lobby.update_lobby(&update, 0, on_update_lobby);
    CHECK(g_simple_callback_count == 0);
    REQUIRE(client.lobby.pending_operation_count() == 1);
    const lobby_fault_transport::ticket member_request = faults.next(
        message_type::lobby_member_update, client_id, owner_id);
    REQUIRE(member_request != 0);
    REQUIRE(faults.deliver(member_request));

    const lobby_fault_transport::ticket member_response = faults.next(
        message_type::lobby_member_update_response, owner_id, client_id);
    const lobby_fault_transport::ticket authoritative_echo = faults.next(
        message_type::lobby_infos, owner_id, client_id);
    REQUIRE(member_response != 0);
    REQUIRE(authoritative_echo != 0);
    REQUIRE(faults.deliver(member_response));
    CHECK(g_simple_callback_count == 0);
    client.callbacks.tick();
    REQUIRE(g_simple_callback_count == 1);
    REQUIRE(g_simple_result == EOS_EResult::EOS_Success);
    REQUIRE(faults.deliver(authoritative_echo));
    host.callbacks.tick();
    client.callbacks.tick();

    EOS_HLobbyDetails details = client.details_for(lobby_id);
    EOS_LobbyDetails_Info* info = 0;
    REQUIRE(client.lobby.details_copy_info(details, &info) == EOS_EResult::EOS_Success);
    REQUIRE(info != 0);
    CHECK(std::string(info->BucketId) == "new-authoritative-bucket");
    release_lobby_details_info(info);

    EOS_LobbyDetails_CopyMemberAttributeByKeyOptions copy = {};
    copy.ApiVersion = EOS_LOBBYDETAILS_COPYMEMBERATTRIBUTEBYKEY_API_LATEST;
    copy.TargetUserId = client.me();
    copy.AttrKey = "ready";
    EOS_Lobby_Attribute* copied = 0;
    REQUIRE(client.lobby.details_copy_member_attribute_by_key(details, &copy, &copied) ==
            EOS_EResult::EOS_Success);
    REQUIRE(copied != 0);
    CHECK(copied->Visibility == EOS_ELobbyAttributeVisibility::EOS_LAT_PUBLIC);
    CHECK(copied->Data->ValueType == EOS_EAttributeType::EOS_AT_STRING);
    CHECK(std::string(copied->Data->Value.AsUtf8) == "yes");
    release_lobby_attribute(copied);
    client.lobby.details_release(details);
    client.lobby.modification_release(stale_member_change);

    CHECK(host.lobby.pending_operation_count() == 0);
    CHECK(client.lobby.pending_operation_count() == 0);
    CHECK(faults.pending_count() == 0);
}

TEST_CASE("a host notifies when it accepts a member attribute update") {
    lobby_fixture fx;
    const std::string lobby_id = fx.host("attrs", 4,
        EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED);
    const std::string peer_id(32, '6');

    make_known_peer(fx, peer_id);

    lobby_join_request join;
    join.request_id = 77;
    join.lobby_id = lobby_id;
    join.incarnation = fx.lobby.lobby_incarnation_for_test(lobby_id);
    join.member.user_id = peer_id;
    byte_writer join_writer;
    serialize(join_writer, join);
    net_envelope join_envelope;
    join_envelope.type_tag = static_cast<u16>(message_type::lobby_join_request);
    join_envelope.source_id = peer_id;
    join_envelope.game_id = fx.settings.product_id();
    join_envelope.payload = join_writer.data();
    REQUIRE(fx.lobby.on_network_message(join_envelope));

    const EOS_NotificationId note =
        fx.lobby.add_notify_lobby_member_update_received(0, on_member_update);
    REQUIRE(note != EOS_INVALID_NOTIFICATIONID);

    lobby_member_update change;
    change.request_id = 78;
    change.lobby_id = lobby_id;
    change.incarnation = join.incarnation;
    change.expected_lobby_revision = 2;
    change.member.user_id = std::string(32, '0'); // ignored in favour of the authenticated source
    change.member.revision = 2;
    session_attribute attribute;
    attribute.key = "ready";
    attribute.value_type = static_cast<i32>(EOS_EAttributeType::EOS_AT_BOOLEAN);
    attribute.as_bool = true;
    change.member.attributes.push_back(attribute);
    byte_writer change_writer;
    serialize(change_writer, change);
    net_envelope change_envelope;
    change_envelope.type_tag = static_cast<u16>(message_type::lobby_member_update);
    change_envelope.source_id = peer_id;
    change_envelope.game_id = fx.settings.product_id();
    change_envelope.payload = change_writer.data();
    REQUIRE(fx.lobby.on_network_message(change_envelope));
    fx.callbacks.tick();

    CHECK(g_member_update_count == 1);
    CHECK(g_member_update_lobby == lobby_id);
    CHECK(g_member_update_target == id_registry::instance().get_product_user_id(peer_id));

    // An exact retry reuses the cached verdict and cannot advance the state or notify twice.
    REQUIRE(fx.lobby.on_network_message(change_envelope));
    fx.callbacks.tick();
    CHECK(g_member_update_count == 1);

    // Built on the first change, so a late copy of that one is stale.
    lobby_member_update second = change;
    second.request_id = 79;
    second.expected_lobby_revision = 3;
    second.member.revision = 3;
    second.member.attributes[0].as_bool = false;
    lobby_member_update delayed = change;
    delayed.request_id = 80;

    // Consumer-level regression: accept U2 and its exact retry before the older U1-shaped request.
    inject_message(fx, message_type::lobby_member_update, peer_id, second);
    inject_message(fx, message_type::lobby_member_update, peer_id, second);
    fx.callbacks.tick();
    CHECK(g_member_update_count == 2);

    inject_message(fx, message_type::lobby_member_update, peer_id, delayed);
    fx.callbacks.tick();
    CHECK(g_member_update_count == 2);

    EOS_HLobbyDetails details = fx.details_for(lobby_id);
    EOS_LobbyDetails_CopyMemberAttributeByKeyOptions copy = {};
    copy.ApiVersion = EOS_LOBBYDETAILS_COPYMEMBERATTRIBUTEBYKEY_API_LATEST;
    copy.TargetUserId = id_registry::instance().get_product_user_id(peer_id);
    copy.AttrKey = "ready";
    EOS_Lobby_Attribute* copied = 0;
    REQUIRE(fx.lobby.details_copy_member_attribute_by_key(details, &copy, &copied) ==
            EOS_EResult::EOS_Success);
    CHECK(copied->Data->Value.AsBool == EOS_FALSE);
    release_lobby_attribute(copied);
    fx.lobby.details_release(details);
    fx.lobby.remove_notify(note);
}

TEST_CASE("a host notifies of a member attribute update only when a value differs") {
    lobby_fixture fx;
    const std::string lobby_id = fx.host("attr-values", 4,
        EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED);
    const std::string peer_id(32, '7');
    make_known_peer(fx, peer_id);
    lobby_join_request join;
    join.request_id = 91;
    join.lobby_id = lobby_id;
    join.incarnation = fx.lobby.lobby_incarnation_for_test(lobby_id);
    join.member.user_id = peer_id;
    inject_message(fx, message_type::lobby_join_request, peer_id, join);
    const EOS_NotificationId note =
        fx.lobby.add_notify_lobby_member_update_received(0, on_member_update);
    REQUIRE(note != EOS_INVALID_NOTIFICATIONID);

    lobby_member_update change;
    change.request_id = 92;
    change.lobby_id = lobby_id;
    change.incarnation = join.incarnation;
    change.expected_lobby_revision = 2;
    change.member.user_id = peer_id;
    change.member.revision = 2;
    change.member.attributes.resize(3);
    session_attribute& count = change.member.attributes[0];
    session_attribute& ratio = change.member.attributes[1];
    session_attribute& name = change.member.attributes[2];
    count.key = "count";
    count.value_type = static_cast<i32>(EOS_EAttributeType::EOS_AT_INT64);
    count.as_int64 = 1;
    ratio.key = "ratio";
    ratio.value_type = static_cast<i32>(EOS_EAttributeType::EOS_AT_DOUBLE);
    ratio.as_double = 0.5;
    name.key = "name";
    name.value_type = static_cast<i32>(EOS_EAttributeType::EOS_AT_STRING);
    name.as_string = "one";

    const auto sent = [&](bool differs) {
        g_member_update_count = 0;
        inject_message(fx, message_type::lobby_member_update, peer_id, change);
        fx.callbacks.tick();
        ++change.request_id;
        if (differs) {
            ++change.expected_lobby_revision;
            ++change.member.revision;
        }
        return g_member_update_count;
    };
    CHECK(sent(true) == 1);
    CHECK(sent(false) == 0);
    count.as_int64 = 2;
    CHECK(sent(true) == 1);
    ratio.as_double = 0.25;
    CHECK(sent(true) == 1);
    name.as_string = "two";
    CHECK(sent(true) == 1);
    CHECK(sent(false) == 0);
    fx.lobby.remove_notify(note);
}

TEST_CASE("a host's new limits and invite setting show in its lobby") {
    lobby_fixture fx;
    const std::string lobby_id = fx.host("settings", 4,
        EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED);
    EOS_Lobby_UpdateLobbyModificationOptions open = {};
    open.ApiVersion = EOS_LOBBY_UPDATELOBBYMODIFICATION_API_LATEST;
    open.LobbyId = lobby_id.c_str();
    open.LocalUserId = fx.me();
    EOS_HLobbyModification modification = 0;
    REQUIRE(fx.lobby.update_lobby_modification(&open, &modification) == EOS_EResult::EOS_Success);
    EOS_LobbyModification_SetMaxMembersOptions maximum = {};
    maximum.ApiVersion = EOS_LOBBYMODIFICATION_SETMAXMEMBERS_API_LATEST;
    maximum.MaxMembers = 8;
    REQUIRE(fx.lobby.modification_set_max_members(modification, &maximum) ==
            EOS_EResult::EOS_Success);
    EOS_LobbyModification_SetInvitesAllowedOptions invites = {};
    invites.ApiVersion = EOS_LOBBYMODIFICATION_SETINVITESALLOWED_API_LATEST;
    invites.bInvitesAllowed = EOS_FALSE;
    REQUIRE(fx.lobby.modification_set_invites_allowed(modification, &invites) ==
            EOS_EResult::EOS_Success);
    EOS_Lobby_UpdateLobbyOptions update = {};
    update.ApiVersion = EOS_LOBBY_UPDATELOBBY_API_LATEST;
    update.LobbyModificationHandle = modification;
    fx.lobby.update_lobby(&update, 0, on_update_lobby);
    fx.callbacks.tick();
    REQUIRE(g_simple_result == EOS_EResult::EOS_Success);
    fx.lobby.modification_release(modification);

    EOS_HLobbyDetails details = fx.details_for(lobby_id);
    EOS_LobbyDetails_Info* info = 0;
    REQUIRE(fx.lobby.details_copy_info(details, &info) == EOS_EResult::EOS_Success);
    CHECK(info->MaxMembers == 8);
    CHECK(info->AvailableSlots == 7);
    CHECK(info->bAllowInvites == EOS_FALSE);
    release_lobby_details_info(info);
    fx.lobby.details_release(details);
}

TEST_CASE("a host cannot shrink its lobby below the members who joined meanwhile") {
    lobby_fixture fx;
    const std::string lobby_id = fx.host("shrink", 4,
        EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED);
    EOS_Lobby_UpdateLobbyModificationOptions open = {};
    open.ApiVersion = EOS_LOBBY_UPDATELOBBYMODIFICATION_API_LATEST;
    open.LobbyId = lobby_id.c_str();
    open.LocalUserId = fx.me();
    EOS_HLobbyModification modification = 0;
    REQUIRE(fx.lobby.update_lobby_modification(&open, &modification) == EOS_EResult::EOS_Success);
    EOS_LobbyModification_SetMaxMembersOptions maximum = {};
    maximum.ApiVersion = EOS_LOBBYMODIFICATION_SETMAXMEMBERS_API_LATEST;
    maximum.MaxMembers = 1;
    REQUIRE(fx.lobby.modification_set_max_members(modification, &maximum) ==
            EOS_EResult::EOS_Success);

    const std::string peer_id(32, '8');
    make_known_peer(fx, peer_id);
    lobby_join_request join;
    join.request_id = 5;
    join.lobby_id = lobby_id;
    join.incarnation = fx.lobby.lobby_incarnation_for_test(lobby_id);
    join.member.user_id = peer_id;
    inject_message(fx, message_type::lobby_join_request, peer_id, join);

    EOS_Lobby_UpdateLobbyOptions update = {};
    update.ApiVersion = EOS_LOBBY_UPDATELOBBY_API_LATEST;
    update.LobbyModificationHandle = modification;
    fx.lobby.update_lobby(&update, 0, on_update_lobby);
    fx.callbacks.tick();
    CHECK(g_simple_result == EOS_EResult::EOS_InvalidParameters);
    fx.lobby.modification_release(modification);
}

TEST_CASE("a peer that reconnects may use its request numbers again") {
    lobby_fixture fx;
    const std::string lobby_id = fx.host("reconnect", 4,
        EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED);
    const std::string peer_id(32, '9');
    const EOS_NotificationId note =
        fx.lobby.add_notify_lobby_member_status_received(0, on_member_status);
    REQUIRE(note != EOS_INVALID_NOTIFICATIONID);
    lobby_join_request join;
    join.request_id = 5;
    join.lobby_id = lobby_id;
    join.incarnation = fx.lobby.lobby_incarnation_for_test(lobby_id);
    join.member.user_id = peer_id;
    make_known_peer(fx, peer_id);
    inject_message(fx, message_type::lobby_join_request, peer_id, join);
    fx.callbacks.tick();
    REQUIRE(g_member_status == EOS_ELobbyMemberStatus::EOS_LMS_JOINED);

    lobby_fault_transport faults;
    REQUIRE(faults.deliver(faults.schedule_disconnect(fx, peer_id)));
    fx.callbacks.tick();
    REQUIRE(g_member_status == EOS_ELobbyMemberStatus::EOS_LMS_DISCONNECTED);
    make_known_peer(fx, peer_id);
    inject_message(fx, message_type::lobby_join_request, peer_id, join);
    fx.callbacks.tick();
    CHECK(g_member_status == EOS_ELobbyMemberStatus::EOS_LMS_JOINED);
    fx.lobby.remove_notify(note);
}

TEST_CASE("leave retries are idempotent and an old leave cannot remove a rejoin") {
    lobby_fixture fx;
    const std::string lobby_id = fx.host(
        "leave", 4, EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED);
    const std::string peer_id(32, '4');
    make_known_peer(fx, peer_id);

    const EOS_NotificationId status_note =
        fx.lobby.add_notify_lobby_member_status_received(0, on_member_status);
    const EOS_NotificationId update_note =
        fx.lobby.add_notify_lobby_update_received(0, on_lobby_update);
    REQUIRE(status_note != EOS_INVALID_NOTIFICATIONID);
    REQUIRE(update_note != EOS_INVALID_NOTIFICATIONID);

    lobby_join_request join;
    join.request_id = 90;
    join.lobby_id = lobby_id;
    join.incarnation = fx.lobby.lobby_incarnation_for_test(lobby_id);
    join.member.user_id = peer_id;
    inject_message(fx, message_type::lobby_join_request, peer_id, join);
    CHECK(g_member_status_count == 0);
    CHECK(g_lobby_update_count == 0);
    fx.callbacks.tick();
    CHECK(g_member_status_count == 1);
    CHECK(g_member_status == EOS_ELobbyMemberStatus::EOS_LMS_JOINED);
    CHECK(g_lobby_update_count == 1);
    CHECK(g_lobby_update_lobby == lobby_id);
    g_member_status_count = 0;
    g_lobby_update_count = 0;

    lobby_leave_request leave;
    leave.request_id = 91;
    leave.lobby_id = lobby_id;
    leave.incarnation = join.incarnation;
    leave.expected_lobby_revision = 2;
    leave.expected_member_revision = 2;
    inject_message(fx, message_type::lobby_leave, peer_id, leave);
    inject_message(fx, message_type::lobby_leave, peer_id, leave);
    fx.callbacks.tick();
    CHECK(g_member_status_count == 1);
    CHECK(g_member_status == EOS_ELobbyMemberStatus::EOS_LMS_LEFT);
    CHECK(g_lobby_update_count == 1);
    CHECK(g_lobby_update_lobby == lobby_id);

    join.request_id = 92;
    inject_message(fx, message_type::lobby_join_request, peer_id, join);
    fx.callbacks.tick();
    CHECK(g_lobby_update_count == 2);
    g_member_status_count = 0;
    g_lobby_update_count = 0;

    lobby_leave_request delayed = leave;
    delayed.request_id = 93;
    inject_message(fx, message_type::lobby_leave, peer_id, delayed);
    fx.callbacks.tick();
    CHECK(g_member_status_count == 0);
    CHECK(g_lobby_update_count == 0);

    EOS_HLobbyDetails details = fx.details_for(lobby_id);
    EOS_LobbyDetails_GetMemberCountOptions count = {};
    count.ApiVersion = EOS_LOBBYDETAILS_GETMEMBERCOUNT_API_LATEST;
    CHECK(fx.lobby.details_member_count(details, &count) == 2);
    fx.lobby.details_release(details);
    fx.lobby.remove_notify(status_note);
    fx.lobby.remove_notify(update_note);
}

TEST_CASE("a RoR2 LobbyUpdate-only host observes authoritative roster changes") {
    lobby_fixture host;
    const std::string lobby_id = host.host(
        "ror2-lobby-update-only", 4,
        EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED);
    REQUIRE(g_create_result == EOS_EResult::EOS_Success);
    const std::string peer_id(32, 'e');
    make_known_peer(host, peer_id);

    const EOS_NotificationId update_note =
        host.lobby.add_notify_lobby_update_received(0, on_lobby_update);
    REQUIRE(update_note != EOS_INVALID_NOTIFICATIONID);
    g_lobby_update_count = 0;
    g_lobby_update_lobby.clear();

    lobby_join_request join;
    join.request_id = 700;
    join.lobby_id = lobby_id;
    join.incarnation = host.lobby.lobby_incarnation_for_test(lobby_id);
    join.member.user_id = peer_id;
    inject_message(host, message_type::lobby_join_request, peer_id, join);
    CHECK(g_lobby_update_count == 0);
    host.callbacks.tick();
    REQUIRE(g_lobby_update_count == 1);
    CHECK(g_lobby_update_lobby == lobby_id);

    EOS_LobbyDetails_GetMemberCountOptions count = {};
    count.ApiVersion = EOS_LOBBYDETAILS_GETMEMBERCOUNT_API_LATEST;
    EOS_HLobbyDetails details = host.details_for(lobby_id);
    REQUIRE(host.lobby.details_member_count(details, &count) == 2);
    EOS_LobbyDetails_GetMemberByIndexOptions member = {};
    member.ApiVersion = EOS_LOBBYDETAILS_GETMEMBERBYINDEX_API_LATEST;
    member.MemberIndex = 0;
    CHECK(host.lobby.details_member_by_index(details, &member) == host.me());
    member.MemberIndex = 1;
    CHECK(host.lobby.details_member_by_index(details, &member) ==
          id_registry::instance().get_product_user_id(peer_id));
    host.lobby.details_release(details);

    inject_message(host, message_type::lobby_join_request, peer_id, join);
    host.callbacks.tick();
    CHECK(g_lobby_update_count == 1);

    lobby_leave_request leave;
    leave.request_id = 701;
    leave.lobby_id = lobby_id;
    leave.incarnation = join.incarnation;
    leave.expected_lobby_revision = 2;
    leave.expected_member_revision = 2;
    inject_message(host, message_type::lobby_leave, peer_id, leave);
    CHECK(g_lobby_update_count == 1);
    host.callbacks.tick();
    REQUIRE(g_lobby_update_count == 2);
    CHECK(g_lobby_update_lobby == lobby_id);

    details = host.details_for(lobby_id);
    REQUIRE(host.lobby.details_member_count(details, &count) == 1);
    member.MemberIndex = 0;
    CHECK(host.lobby.details_member_by_index(details, &member) == host.me());
    host.lobby.details_release(details);

    inject_message(host, message_type::lobby_leave, peer_id, leave);
    host.callbacks.tick();
    CHECK(g_lobby_update_count == 2);
    host.lobby.remove_notify(update_note);
}

TEST_CASE("an evicted mutation response does not make its request executable again") {
    lobby_fixture host;
    lobby_fixture client;
    lobby_fault_transport faults;
    const std::string owner_id = host.settings.product_user_id();
    const std::string client_id = client.settings.product_user_id();
    const std::string lobby_id =
        join_over_fault_transport(host, client, faults, "mutation-replay", true);

    lobby_leave_request old_leave;
    old_leave.request_id = 1000;
    old_leave.lobby_id = lobby_id;
    old_leave.incarnation = host.lobby.lobby_incarnation_for_test(lobby_id);
    old_leave.expected_lobby_revision = 2;
    old_leave.expected_member_revision = 2;
    inject_message(host, message_type::lobby_leave, client_id, old_leave);
    lobby_fault_transport::ticket response = faults.next(
        message_type::lobby_leave_response, owner_id, client_id);
    REQUIRE(response != 0);
    CHECK(decode_lobby_mutation_response_ticket(faults, response).reason ==
          static_cast<i32>(EOS_EResult::EOS_Success));
    REQUIRE(faults.drop(response));

    // The exact answer is pushed out of its cache; the replay window still knows the id.
    lobby_leave_request churn = old_leave;
    for (u64 request_id = 1001; request_id <= 1040; ++request_id) {
        churn.request_id = request_id;
        inject_message(host, message_type::lobby_leave, client_id, churn);
        response = faults.next(message_type::lobby_leave_response, owner_id, client_id);
        REQUIRE(response != 0);
        REQUIRE(faults.drop(response));
    }

    inject_message(host, message_type::lobby_leave, client_id, old_leave);
    response = faults.next(message_type::lobby_leave_response, owner_id, client_id);
    REQUIRE(response != 0);
    CHECK(decode_lobby_mutation_response_ticket(faults, response).reason ==
          static_cast<i32>(EOS_EResult::EOS_InvalidParameters));
}

TEST_CASE("a joined leave completes only after the authenticated authority acknowledges it") {
    lobby_fixture fx;
    const std::string lobby_id(32, '5');
    const std::string owner_id(32, '6');
    seed_joined_lobby(fx, lobby_id, owner_id);

    EOS_Lobby_LeaveLobbyOptions leave = {};
    leave.ApiVersion = EOS_LOBBY_LEAVELOBBY_API_LATEST;
    leave.LobbyId = lobby_id.c_str();
    leave.LocalUserId = fx.me();
    fx.lobby.leave_lobby(&leave, 0, on_leave);
    CHECK(g_simple_result == EOS_EResult::EOS_UnexpectedError);

    EOS_HLobbyDetails before = fx.details_for(lobby_id);
    fx.lobby.details_release(before);

    lobby_mutation_response response;
    response.request_id = 2;
    response.lobby_id = lobby_id;
    response.player_id = fx.settings.product_user_id();
    response.reason = static_cast<i32>(EOS_EResult::EOS_Success);
    inject_message(fx, message_type::lobby_leave_response, owner_id, response);
    fx.callbacks.tick();
    CHECK(g_simple_result == EOS_EResult::EOS_Success);

    EOS_Lobby_CopyLobbyDetailsHandleOptions copy = {};
    copy.ApiVersion = EOS_LOBBY_COPYLOBBYDETAILSHANDLE_API_LATEST;
    copy.LobbyId = lobby_id.c_str();
    copy.LocalUserId = fx.me();
    EOS_HLobbyDetails after = 0;
    CHECK(fx.lobby.copy_lobby_details_handle(&copy, &after) == EOS_EResult::EOS_NotFound);
}

TEST_CASE("a sole hosted member LeaveLobby erases the lobby before its callback") {
    lobby_fixture fx;
    const std::string lobby_id = fx.host(
        "sole-owner-leave", 4,
        EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED);

    EOS_HLobbyDetails before = fx.details_for(lobby_id);
    EOS_LobbyDetails_GetMemberCountOptions count = {};
    count.ApiVersion = EOS_LOBBYDETAILS_GETMEMBERCOUNT_API_LATEST;
    CHECK(fx.lobby.details_member_count(before, &count) == 1);
    EOS_LobbyDetails_GetLobbyOwnerOptions owner = {};
    owner.ApiVersion = EOS_LOBBYDETAILS_GETLOBBYOWNER_API_LATEST;
    CHECK(fx.lobby.details_get_lobby_owner(before, &owner) == fx.me());
    fx.lobby.details_release(before);

    EOS_Lobby_LeaveLobbyOptions leave = {};
    leave.ApiVersion = EOS_LOBBY_LEAVELOBBY_API_LATEST;
    leave.LobbyId = lobby_id.c_str();
    leave.LocalUserId = fx.me();
    fx.lobby.leave_lobby(&leave, 0, on_leave);

    CHECK(g_simple_callback_count == 0);
    CHECK(g_simple_result == EOS_EResult::EOS_UnexpectedError);
    EOS_Lobby_CopyLobbyDetailsHandleOptions copy = {};
    copy.ApiVersion = EOS_LOBBY_COPYLOBBYDETAILSHANDLE_API_LATEST;
    copy.LobbyId = lobby_id.c_str();
    copy.LocalUserId = fx.me();
    EOS_HLobbyDetails after = reinterpret_cast<EOS_HLobbyDetails>(1);
    CHECK(fx.lobby.copy_lobby_details_handle(&copy, &after) == EOS_EResult::EOS_NotFound);
    CHECK(after == 0);

    fx.callbacks.tick();
    REQUIRE(g_simple_callback_count == 1);
    CHECK(g_simple_result == EOS_EResult::EOS_Success);
}

TEST_CASE("a replicated roster addition fires the member-status notification") {
    lobby_fixture fx;
    const std::string lobby_id(32, 'b');
    const std::string owner_id(32, 'c');
    const std::string newcomer_id(32, 'd');
    lobby_infos infos = seed_joined_lobby(fx, lobby_id, owner_id);

    const EOS_NotificationId note =
        fx.lobby.add_notify_lobby_member_status_received(0, on_member_status);
    REQUIRE(note != EOS_INVALID_NOTIFICATIONID);

    lobby_member newcomer;
    newcomer.user_id = newcomer_id;
    newcomer.revision = infos.revision + 1;
    infos.members.push_back(newcomer);
    infos.available_slots = 1;
    inject_lobby_infos(fx, infos, owner_id);
    fx.callbacks.tick();

    CHECK(g_member_status_count == 1);
    CHECK(g_member_status_lobby == lobby_id);
    CHECK(g_member_status_target == id_registry::instance().get_product_user_id(newcomer_id));
    CHECK(g_member_status == EOS_ELobbyMemberStatus::EOS_LMS_JOINED);
    fx.lobby.remove_notify(note);
}

TEST_CASE("a member removed by a kick receives KICKED rather than CLOSED") {
    lobby_fixture fx;
    const std::string lobby_id(32, '3');
    const std::string owner_id(32, '5');
    const lobby_infos infos = seed_joined_lobby(fx, lobby_id, owner_id);
    const EOS_NotificationId note =
        fx.lobby.add_notify_lobby_member_status_received(0, on_member_status);
    REQUIRE(note != EOS_INVALID_NOTIFICATIONID);

    lobby_destroy kicked;
    kicked.lobby_id = lobby_id;
    kicked.revision = infos.revision + 1;
    byte_writer writer;
    serialize(writer, kicked);
    net_envelope envelope;
    envelope.type_tag = static_cast<u16>(message_type::lobby_destroy);
    envelope.source_id = owner_id;
    envelope.game_id = fx.settings.product_id();
    envelope.payload = writer.data();
    fx.lobby.on_network_message(envelope);
    fx.callbacks.tick();

    REQUIRE(g_member_status_count == 1);
    CHECK(g_member_status_target == fx.me());
    CHECK(g_member_status == EOS_ELobbyMemberStatus::EOS_LMS_KICKED);
    fx.lobby.remove_notify(note);
}

TEST_CASE("lobby search rejects an excessive result limit and incompatible option version") {
    lobby_fixture fx;
    EOS_Lobby_CreateLobbySearchOptions create = {};
    create.ApiVersion = EOS_LOBBY_CREATELOBBYSEARCH_API_LATEST;
    create.MaxResults = 10;
    EOS_HLobbySearch search = 0;
    REQUIRE(fx.lobby.create_lobby_search(&create, &search) == EOS_EResult::EOS_Success);

    EOS_LobbySearch_SetMaxResultsOptions limit = {};
    limit.ApiVersion = EOS_LOBBYSEARCH_SETMAXRESULTS_API_LATEST;
    limit.MaxResults = EOS_LOBBY_MAX_SEARCH_RESULTS + 1;
    CHECK(fx.lobby.search_set_max_results(search, &limit) == EOS_EResult::EOS_InvalidParameters);

    limit.ApiVersion = EOS_LOBBYSEARCH_SETMAXRESULTS_API_LATEST + 1;
    limit.MaxResults = 1;
    CHECK(fx.lobby.search_set_max_results(search, &limit) ==
          EOS_EResult::EOS_IncompatibleVersion);
    fx.lobby.search_release(search);
}

TEST_CASE("lobby search find rejects mutually exclusive criteria used together") {
    lobby_fixture fx;
    const std::string lobby_id =
        fx.host("Coop", 4, EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED);

    EOS_Lobby_CreateLobbySearchOptions create = {};
    create.ApiVersion = EOS_LOBBY_CREATELOBBYSEARCH_API_LATEST;
    create.MaxResults = 10;
    EOS_HLobbySearch search = 0;
    REQUIRE(fx.lobby.create_lobby_search(&create, &search) == EOS_EResult::EOS_Success);

    EOS_LobbySearch_SetLobbyIdOptions by_id = {};
    by_id.ApiVersion = EOS_LOBBYSEARCH_SETLOBBYID_API_LATEST;
    by_id.LobbyId = lobby_id.c_str();
    REQUIRE(fx.lobby.search_set_lobby_id(search, &by_id) == EOS_EResult::EOS_Success);
    EOS_LobbySearch_SetTargetUserIdOptions by_user = {};
    by_user.ApiVersion = EOS_LOBBYSEARCH_SETTARGETUSERID_API_LATEST;
    by_user.TargetUserId = fx.me();
    REQUIRE(fx.lobby.search_set_target_user(search, &by_user) == EOS_EResult::EOS_Success);

    EOS_LobbySearch_FindOptions find = {};
    find.ApiVersion = EOS_LOBBYSEARCH_FIND_API_LATEST;
    find.LocalUserId = fx.me();
    fx.lobby.search_find(search, &find, 0, on_find);
    fx.callbacks.tick();
    CHECK(g_find_result == EOS_EResult::EOS_InvalidParameters);
    fx.lobby.search_release(search);
}

TEST_CASE("a lobby does not enable join-by-id when creation left it disabled") {
    lobby_fixture fx;
    const std::string lobby_id =
        fx.host("Coop", 4, EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED);
    EOS_HLobbyDetails details = fx.details_for(lobby_id);
    EOS_LobbyDetails_Info* info = 0;
    REQUIRE(fx.lobby.details_copy_info(details, &info) == EOS_EResult::EOS_Success);
    REQUIRE((info != 0));
    CHECK(info->bAllowJoinById == EOS_FALSE);
    release_lobby_details_info(info);
    fx.lobby.details_release(details);
}

// The struct has grown from four fields to seventeen, two of them pointers.
TEST_CASE("an older CreateLobby struct is not read past its end") {
    lobby_fixture fx;

    EOS_Lobby_CreateLobbyOptions options = {};
    options.LocalUserId = fx.me();
    options.MaxLobbyMembers = 4;
    options.PermissionLevel = EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED;
    // None of these is part of a version-1 or -2 struct. Each is set so that reading it would show.
    options.BucketId = "NotOursToRead";
    options.LobbyId = "pinned-lobby-id-not-ours-to-read";
    options.bEnableJoinById = EOS_TRUE;
    options.bEnableRTCRoom = EOS_TRUE;
    options.bAllowInvites = EOS_FALSE;

    SUBCASE("version 1") {
        options.ApiVersion = 1;
        g_lobby_id.clear();
        fx.lobby.create_lobby(&options, 0, on_create);
        fx.callbacks.tick();
        REQUIRE(g_create_result == EOS_EResult::EOS_Success);
        // The lobby id was generated, not taken from a field the caller does not have.
        CHECK(g_lobby_id != "pinned-lobby-id-not-ours-to-read");
        CHECK_FALSE(g_lobby_id.empty());

        EOS_HLobbyDetails details = fx.details_for(g_lobby_id);
        REQUIRE(details != 0);
        EOS_LobbyDetails_Info* info = 0;
        REQUIRE(fx.lobby.details_copy_info(details, &info) == EOS_EResult::EOS_Success);
        REQUIRE(info != 0);
        // Invites were always on before the field; RTC and join-by-id did not exist.
        CHECK(info->bAllowInvites == EOS_TRUE);
        CHECK(info->bRTCRoomEnabled == EOS_FALSE);
        CHECK(info->bAllowJoinById == EOS_FALSE);
        CHECK(std::string(info->BucketId) != "NotOursToRead");
        release_lobby_details_info(info);
        fx.lobby.details_release(details);
    }

    SUBCASE("the latest version does read them all") {
        options.ApiVersion = EOS_LOBBY_CREATELOBBY_API_LATEST;
        g_lobby_id.clear();
        fx.lobby.create_lobby(&options, 0, on_create);
        fx.callbacks.tick();
        REQUIRE(g_create_result == EOS_EResult::EOS_Success);
        CHECK(g_lobby_id == "pinned-lobby-id-not-ours-to-read");
    }
}

TEST_CASE("CreateLobby honors fields proved present by the version-7 and version-8 headers") {
    lobby_fixture fx;
    EOS_Lobby_CreateLobbyOptions options = {};
    options.LocalUserId = fx.me();
    options.MaxLobbyMembers = 4;
    options.PermissionLevel = EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED;
    options.bAllowInvites = EOS_TRUE;
    options.LobbyId = "version-seven-lobby";

    SUBCASE("version 7 honors its lobby id") {
        options.ApiVersion = 7;
        g_lobby_id.clear();
        fx.lobby.create_lobby(&options, 0, on_create);
        fx.callbacks.tick();
        REQUIRE(g_create_result == EOS_EResult::EOS_Success);
        CHECK(g_lobby_id == "version-seven-lobby");
    }

    SUBCASE("version 8 honors its join-by-id flag") {
        options.ApiVersion = 8;
        options.bEnableJoinById = EOS_TRUE;
        g_lobby_id.clear();
        fx.lobby.create_lobby(&options, 0, on_create);
        fx.callbacks.tick();
        REQUIRE(g_create_result == EOS_EResult::EOS_Success);

        EOS_HLobbyDetails details = fx.details_for(g_lobby_id);
        REQUIRE(details != 0);
        EOS_LobbyDetails_Info* info = 0;
        REQUIRE(fx.lobby.details_copy_info(details, &info) == EOS_EResult::EOS_Success);
        REQUIRE(info != 0);
        CHECK(info->bAllowJoinById == EOS_TRUE);
        release_lobby_details_info(info);
        fx.lobby.details_release(details);
    }
}

TEST_CASE("Lobby operations reject a ProductUserId that is not the configured local user") {
    lobby_fixture fx;
    EOS_ProductUserId impostor =
        id_registry::instance().get_product_user_id(std::string(32, 'f'));

    EOS_Lobby_CreateLobbyOptions create = {};
    create.ApiVersion = EOS_LOBBY_CREATELOBBY_API_LATEST;
    create.LocalUserId = impostor;
    create.MaxLobbyMembers = 4;
    create.PermissionLevel = EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED;
    fx.lobby.create_lobby(&create, 0, on_create);
    fx.callbacks.tick();
    CHECK(g_create_result == EOS_EResult::EOS_InvalidParameters);

    const std::string lobby_id = fx.host(
        "identity", 4, EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED);
    EOS_Lobby_DestroyLobbyOptions destroy = {};
    destroy.ApiVersion = EOS_LOBBY_DESTROYLOBBY_API_LATEST;
    destroy.LobbyId = lobby_id.c_str();
    destroy.LocalUserId = impostor;
    fx.lobby.destroy_lobby(&destroy, 0, on_simple);
    fx.callbacks.tick();
    CHECK(g_simple_result == EOS_EResult::EOS_InvalidParameters);

    EOS_Lobby_LeaveLobbyOptions leave = {};
    leave.ApiVersion = EOS_LOBBY_LEAVELOBBY_API_LATEST;
    leave.LobbyId = lobby_id.c_str();
    leave.LocalUserId = impostor;
    fx.lobby.leave_lobby(&leave, 0, on_leave);
    fx.callbacks.tick();
    CHECK(g_simple_result == EOS_EResult::EOS_InvalidParameters);

    EOS_Lobby_UpdateLobbyModificationOptions open = {};
    open.ApiVersion = EOS_LOBBY_UPDATELOBBYMODIFICATION_API_LATEST;
    open.LobbyId = lobby_id.c_str();
    open.LocalUserId = impostor;
    EOS_HLobbyModification modification = 0;
    CHECK(fx.lobby.update_lobby_modification(&open, &modification) ==
          EOS_EResult::EOS_InvalidParameters);

    EOS_ProductUserId target =
        id_registry::instance().get_product_user_id(std::string(32, 'e'));
    EOS_Lobby_PromoteMemberOptions promote = {};
    promote.ApiVersion = EOS_LOBBY_PROMOTEMEMBER_API_LATEST;
    promote.LobbyId = lobby_id.c_str();
    promote.LocalUserId = impostor;
    promote.TargetUserId = target;
    fx.lobby.promote_member(&promote, 0, on_promote);
    fx.callbacks.tick();
    CHECK(g_simple_result == EOS_EResult::EOS_InvalidParameters);

    EOS_Lobby_CopyLobbyDetailsHandleOptions copy = {};
    copy.ApiVersion = EOS_LOBBY_COPYLOBBYDETAILSHANDLE_API_LATEST;
    copy.LobbyId = lobby_id.c_str();
    copy.LocalUserId = impostor;
    EOS_HLobbyDetails details = 0;
    CHECK(fx.lobby.copy_lobby_details_handle(&copy, &details) ==
          EOS_EResult::EOS_InvalidParameters);

    EOS_Lobby_CreateLobbySearchOptions create_search = {};
    create_search.ApiVersion = EOS_LOBBY_CREATELOBBYSEARCH_API_LATEST;
    create_search.MaxResults = 1;
    EOS_HLobbySearch search = 0;
    REQUIRE(fx.lobby.create_lobby_search(&create_search, &search) == EOS_EResult::EOS_Success);
    EOS_LobbySearch_SetLobbyIdOptions set_id = {};
    set_id.ApiVersion = EOS_LOBBYSEARCH_SETLOBBYID_API_LATEST;
    set_id.LobbyId = lobby_id.c_str();
    REQUIRE(fx.lobby.search_set_lobby_id(search, &set_id) == EOS_EResult::EOS_Success);
    EOS_LobbySearch_FindOptions find = {};
    find.ApiVersion = EOS_LOBBYSEARCH_FIND_API_LATEST;
    find.LocalUserId = impostor;
    fx.lobby.search_find(search, &find, 0, on_find);
    fx.callbacks.tick();
    CHECK(g_find_result == EOS_EResult::EOS_InvalidParameters);
    fx.lobby.search_release(search);

    EOS_Lobby_JoinLobbyByIdOptions join = {};
    join.ApiVersion = EOS_LOBBY_JOINLOBBYBYID_API_LATEST;
    join.LobbyId = "remote-lobby";
    join.LocalUserId = impostor;
    fx.lobby.join_lobby_by_id(&join, 0, on_join_by_id_result);
    fx.callbacks.tick();
    CHECK(g_create_result == EOS_EResult::EOS_InvalidParameters);

    // The failed operations did not destroy the legitimate local user's lobby.
    EOS_HLobbyDetails intact = fx.details_for(lobby_id);
    fx.lobby.details_release(intact);
}

TEST_CASE("Lobby public mutation and search caps are enforced with key deduplication") {
    lobby_fixture fx;
    EOS_Lobby_CreateLobbySearchOptions create_search = {};
    create_search.ApiVersion = EOS_LOBBY_CREATELOBBYSEARCH_API_LATEST;
    create_search.MaxResults = 0;
    EOS_HLobbySearch search = 0;
    CHECK(fx.lobby.create_lobby_search(&create_search, &search) ==
          EOS_EResult::EOS_InvalidParameters);
    create_search.MaxResults = EOS_LOBBY_MAX_SEARCH_RESULTS + 1;
    CHECK(fx.lobby.create_lobby_search(&create_search, &search) ==
          EOS_EResult::EOS_InvalidParameters);
    create_search.MaxResults = EOS_LOBBY_MAX_SEARCH_RESULTS;
    REQUIRE(fx.lobby.create_lobby_search(&create_search, &search) == EOS_EResult::EOS_Success);

    EOS_LobbySearch_SetParameterOptions set = {};
    set.ApiVersion = EOS_LOBBYSEARCH_SETPARAMETER_API_LATEST;
    set.ComparisonOp = EOS_EComparisonOp::EOS_CO_EQUAL;
    for (u32 i = 0; i < EOS_LOBBYMODIFICATION_MAX_ATTRIBUTES; ++i) {
        const std::string key = std::string("k") + std::to_string(i);
        EOS_Lobby_AttributeData data = int64_attr(key.c_str(), i);
        set.Parameter = &data;
        REQUIRE(fx.lobby.search_set_parameter(search, &set) == EOS_EResult::EOS_Success);
    }
    EOS_Lobby_AttributeData replacement = int64_attr("k0", 99);
    set.Parameter = &replacement;
    set.ComparisonOp = EOS_EComparisonOp::EOS_CO_NOTEQUAL;
    CHECK(fx.lobby.search_set_parameter(search, &set) == EOS_EResult::EOS_Success);
    EOS_Lobby_AttributeData overflow = int64_attr("overflow", 1);
    set.Parameter = &overflow;
    CHECK(fx.lobby.search_set_parameter(search, &set) == EOS_EResult::EOS_LimitExceeded);
    fx.lobby.search_release(search);

    const std::string lobby_id = fx.host(
        "caps", 4, EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED);
    EOS_Lobby_UpdateLobbyModificationOptions open = {};
    open.ApiVersion = EOS_LOBBY_UPDATELOBBYMODIFICATION_API_LATEST;
    open.LobbyId = lobby_id.c_str();
    open.LocalUserId = fx.me();
    EOS_HLobbyModification modification = 0;
    REQUIRE(fx.lobby.update_lobby_modification(&open, &modification) == EOS_EResult::EOS_Success);

    EOS_LobbyModification_SetMaxMembersOptions max_members = {};
    max_members.ApiVersion = EOS_LOBBYMODIFICATION_SETMAXMEMBERS_API_LATEST;
    max_members.MaxMembers = EOS_LOBBY_MAX_LOBBY_MEMBERS + 1;
    CHECK(fx.lobby.modification_set_max_members(modification, &max_members) ==
          EOS_EResult::EOS_InvalidParameters);

    EOS_LobbyModification_AddMemberAttributeOptions add = {};
    add.ApiVersion = EOS_LOBBYMODIFICATION_ADDMEMBERATTRIBUTE_API_LATEST;
    add.Visibility = EOS_ELobbyAttributeVisibility::EOS_LAT_PUBLIC;
    for (u32 i = 0; i < EOS_LOBBYMODIFICATION_MAX_ATTRIBUTES; ++i) {
        const std::string key = std::string("m") + std::to_string(i);
        EOS_Lobby_AttributeData data = int64_attr(key.c_str(), i);
        add.Attribute = &data;
        REQUIRE(fx.lobby.modification_add_member_attribute(modification, &add) ==
                EOS_EResult::EOS_Success);
    }
    EOS_Lobby_AttributeData extra = int64_attr("member-overflow", 1);
    add.Attribute = &extra;
    CHECK(fx.lobby.modification_add_member_attribute(modification, &add) ==
          EOS_EResult::EOS_LimitExceeded);
    fx.lobby.modification_release(modification);
}

TEST_CASE("join admission is source-bound idempotent strict and cache-bounded") {
    lobby_fixture fx;
    const std::string lobby_id =
        fx.host("gbx_internal", 4, EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED);
    const std::string peer_id(32, '6');
    make_known_peer(fx, peer_id);

    const EOS_NotificationId note =
        fx.lobby.add_notify_lobby_member_status_received(0, on_member_status);
    REQUIRE(note != EOS_INVALID_NOTIFICATIONID);

    lobby_join_request request;
    request.request_id = 77;
    request.lobby_id = lobby_id;
    request.incarnation = fx.lobby.lobby_incarnation_for_test(lobby_id);
    request.member.user_id = std::string(32, 'f'); // authenticated source wins

    // A valid prefix plus junk is not a valid operation and consumes no seat/cache entry.
    inject_message(fx, message_type::lobby_join_request, peer_id, request, true);
    EOS_HLobbyDetails before = fx.details_for(lobby_id);
    EOS_LobbyDetails_GetMemberCountOptions count = {};
    count.ApiVersion = EOS_LOBBYDETAILS_GETMEMBERCOUNT_API_LATEST;
    CHECK(fx.lobby.details_member_count(before, &count) == 1);
    fx.lobby.details_release(before);
    CHECK(fx.lobby.response_cache_entry_count() == 0);

    inject_message(fx, message_type::lobby_join_request, peer_id, request);
    inject_message(fx, message_type::lobby_join_request, peer_id, request); // response retry
    fx.callbacks.tick();
    CHECK(g_member_status_count == 1);
    CHECK(g_member_status_target == id_registry::instance().get_product_user_id(peer_id));

    EOS_HLobbyDetails joined = fx.details_for(lobby_id);
    REQUIRE(fx.lobby.details_member_count(joined, &count) == 2);
    EOS_LobbyDetails_GetMemberByIndexOptions member = {};
    member.ApiVersion = EOS_LOBBYDETAILS_GETMEMBERBYINDEX_API_LATEST;
    member.MemberIndex = 1;
    CHECK(fx.lobby.details_member_by_index(joined, &member) ==
          id_registry::instance().get_product_user_id(peer_id));
    fx.lobby.details_release(joined);
    CHECK(fx.lobby.response_cache_entry_count() == 1);

    // Reusing the key with different authenticated bytes is rejected and cannot alter the member.
    session_attribute forged;
    forged.key = "role";
    forged.value_type = static_cast<i32>(EOS_EAttributeType::EOS_AT_STRING);
    forged.advertisement =
        static_cast<i32>(EOS_ELobbyAttributeVisibility::EOS_LAT_PUBLIC);
    forged.as_string = "forged";
    request.member.attributes.push_back(forged);
    inject_message(fx, message_type::lobby_join_request, peer_id, request);
    CHECK(fx.lobby.response_cache_entry_count() == 1);

    for (u64 id = 100; id < 200; ++id) {
        request.request_id = id;
        inject_message(fx, message_type::lobby_join_request, peer_id, request);
    }
    CHECK(fx.lobby.response_cache_entry_count() <= 32);
    fx.callbacks.tick();
    CHECK(g_member_status_count == 1); // no retry/flood duplicate JOINED event

    fx.lobby.remove_notify(note);
    net_envelope disconnected;
    disconnected.type_tag = static_cast<u16>(message_type::peer_disconnected);
    disconnected.source_id = peer_id;
    REQUIRE(fx.lobby.on_network_message(disconnected));
    CHECK(fx.lobby.response_cache_entry_count() == 0);
}

TEST_CASE("the 4097th Lobby callback is dropped without retaining a pending join") {
    lobby_fixture fx;
    const std::size_t limit = callback_manager::default_callback_retention_limit();
    REQUIRE(limit == 4096);

    // Completed calls that no tick has delivered yet fill the queue.
    for (std::size_t i = 0; i < limit; ++i) {
        fx.lobby.join_lobby_by_id(0, 0, on_join_by_id);
    }
    REQUIRE(fx.callbacks.retained_callback_count() == limit);
    REQUIRE(fx.lobby.pending_operation_count() == 0);

    const std::string peer_id(32, '7');
    connect_lifecycle(fx, peer_id);
    const std::string lobby_id = "cap-rejected-join";
    EOS_Lobby_JoinLobbyByIdOptions join = {};
    join.ApiVersion = EOS_LOBBY_JOINLOBBYBYID_API_LATEST;
    join.LobbyId = lobby_id.c_str();
    join.LocalUserId = fx.me();
    fx.lobby.join_lobby_by_id(&join, 0, on_join_by_id); // callback number 4097

    CHECK(fx.callbacks.retained_callback_count() == limit);
    CHECK(fx.lobby.pending_operation_count() == 0);
    EOS_Lobby_CopyLobbyDetailsHandleOptions copy = {};
    copy.ApiVersion = EOS_LOBBY_COPYLOBBYDETAILSHANDLE_API_LATEST;
    copy.LobbyId = lobby_id.c_str();
    copy.LocalUserId = fx.me();
    EOS_HLobbyDetails details = 0;
    CHECK(fx.lobby.copy_lobby_details_handle(&copy, &details) == EOS_EResult::EOS_NotFound);
    CHECK(details == 0);
    CHECK(g_join_by_id_callback_count == 0);

    fx.callbacks.tick();
    CHECK(g_join_by_id_callback_count == static_cast<int>(limit));
    CHECK(fx.callbacks.retained_callback_count() == 0);
    fx.lobby.join_lobby_by_id(&join, 0, on_join_by_id);
    CHECK(fx.callbacks.retained_callback_count() == 1);
    CHECK(fx.lobby.pending_operation_count() == 1);
    CHECK(fx.lobby.copy_lobby_details_handle(&copy, &details) == EOS_EResult::EOS_NotFound);
    CHECK(details == 0);
}

TEST_CASE("the join-operation cap rejects a second unique lobby without reserving it") {
    lobby_fixture client;
    const std::string peer_id(32, '8');
    connect_lifecycle(client, peer_id);
    client.lobby.set_join_operation_limit_for_test(1);

    join_by_id_capture first;
    EOS_Lobby_JoinLobbyByIdOptions join = {};
    join.ApiVersion = EOS_LOBBY_JOINLOBBYBYID_API_LATEST;
    join.LobbyId = "join-cap-first";
    join.LocalUserId = client.me();
    client.lobby.join_lobby_by_id(&join, &first, on_join_by_id_capture);
    REQUIRE(client.lobby.pending_operation_count() == 1);
    CHECK(first.callback_count == 0);

    join_by_id_capture rejected;
    join.LobbyId = "join-cap-second";
    client.lobby.join_lobby_by_id(&join, &rejected, on_join_by_id_capture);
    CHECK(rejected.callback_count == 0); // admission failure is still asynchronous
    CHECK(client.lobby.pending_operation_count() == 1);
    client.callbacks.tick();

    CHECK(first.callback_count == 0);
    REQUIRE(rejected.callback_count == 1);
    CHECK(rejected.result == EOS_EResult::EOS_TooManyRequests);
    CHECK(client.lobby.pending_operation_count() == 1);

    // The refused attempt left nothing behind that could block this one.
    client.lobby.set_join_operation_limit_for_test(2);
    join_by_id_capture retried;
    client.lobby.join_lobby_by_id(&join, &retried, on_join_by_id_capture);
    CHECK(retried.callback_count == 0);
    CHECK(client.lobby.pending_operation_count() == 2);
}

TEST_CASE("the real Lobby callback cap rejects state and network transitions atomically") {
    lobby_fixture fx;
    const std::string lobby_id =
        fx.host("cap-stable", 4, EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED);
    const std::string peer_id(32, 'a');
    make_known_peer(fx, peer_id);

    lobby_join_request join_request;
    join_request.request_id = 41;
    join_request.lobby_id = lobby_id;
    join_request.incarnation = fx.lobby.lobby_incarnation_for_test(lobby_id);
    join_request.member.user_id = peer_id;
    inject_message(fx, message_type::lobby_join_request, peer_id, join_request);

    // Reset, so a callback from a refused call would show.
    g_create_result = EOS_EResult::EOS_UnexpectedError;
    g_lobby_id.clear();
    g_simple_result = EOS_EResult::EOS_UnexpectedError;
    g_simple_callback_count = 0;

    EOS_Lobby_UpdateLobbyModificationOptions open = {};
    open.ApiVersion = EOS_LOBBY_UPDATELOBBYMODIFICATION_API_LATEST;
    open.LobbyId = lobby_id.c_str();
    open.LocalUserId = fx.me();
    EOS_HLobbyModification modification = 0;
    REQUIRE(fx.lobby.update_lobby_modification(&open, &modification) == EOS_EResult::EOS_Success);
    EOS_LobbyModification_SetBucketIdOptions bucket = {};
    bucket.ApiVersion = EOS_LOBBYMODIFICATION_SETBUCKETID_API_LATEST;
    bucket.BucketId = "cap-changed";
    REQUIRE(fx.lobby.modification_set_bucket_id(modification, &bucket) == EOS_EResult::EOS_Success);

    const std::size_t limit = callback_manager::default_callback_retention_limit();
    REQUIRE(limit == 4096);
    for (std::size_t i = 0; i < limit; ++i) {
        fx.lobby.join_lobby_by_id(0, 0, on_join_by_id);
    }
    REQUIRE(fx.callbacks.retained_callback_count() == limit);
    const std::size_t outbound_before = fx.lobby.outbound_message_count();
    const std::size_t queued_before = fx.network.pending_output_bytes();

    EOS_Lobby_CreateLobbyOptions create = {};
    create.ApiVersion = EOS_LOBBY_CREATELOBBY_API_LATEST;
    create.LocalUserId = fx.me();
    create.MaxLobbyMembers = 4;
    create.PermissionLevel = EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED;
    create.LobbyId = "cap-rejected-create";
    fx.lobby.create_lobby(&create, 0, on_create);

    EOS_Lobby_UpdateLobbyOptions update = {};
    update.ApiVersion = EOS_LOBBY_UPDATELOBBY_API_LATEST;
    update.LobbyModificationHandle = modification;
    fx.lobby.update_lobby(&update, 0, on_update_lobby);

    EOS_ProductUserId peer = id_registry::instance().get_product_user_id(peer_id);
    EOS_Lobby_KickMemberOptions kick = {};
    kick.ApiVersion = EOS_LOBBY_KICKMEMBER_API_LATEST;
    kick.LobbyId = lobby_id.c_str();
    kick.LocalUserId = fx.me();
    kick.TargetUserId = peer;
    fx.lobby.kick_member(&kick, 0, on_kick);

    EOS_Lobby_PromoteMemberOptions promote = {};
    promote.ApiVersion = EOS_LOBBY_PROMOTEMEMBER_API_LATEST;
    promote.LobbyId = lobby_id.c_str();
    promote.LocalUserId = fx.me();
    promote.TargetUserId = peer;
    fx.lobby.promote_member(&promote, 0, on_promote);

    EOS_Lobby_DestroyLobbyOptions destroy = {};
    destroy.ApiVersion = EOS_LOBBY_DESTROYLOBBY_API_LATEST;
    destroy.LobbyId = lobby_id.c_str();
    destroy.LocalUserId = fx.me();
    fx.lobby.destroy_lobby(&destroy, 0, on_simple);

    EOS_Lobby_LeaveLobbyOptions leave = {};
    leave.ApiVersion = EOS_LOBBY_LEAVELOBBY_API_LATEST;
    leave.LobbyId = lobby_id.c_str();
    leave.LocalUserId = fx.me();
    fx.lobby.leave_lobby(&leave, 0, on_leave);

    CHECK(fx.callbacks.retained_callback_count() == limit);
    CHECK(g_create_result == EOS_EResult::EOS_UnexpectedError);
    CHECK(g_lobby_id.empty());
    CHECK(g_simple_result == EOS_EResult::EOS_UnexpectedError);
    CHECK(g_simple_callback_count == 0);
    CHECK(fx.lobby.outbound_message_count() == outbound_before);
    CHECK(fx.network.pending_output_bytes() == queued_before);

    EOS_Lobby_CopyLobbyDetailsHandleOptions missing_copy = {};
    missing_copy.ApiVersion = EOS_LOBBY_COPYLOBBYDETAILSHANDLE_API_LATEST;
    missing_copy.LobbyId = create.LobbyId;
    missing_copy.LocalUserId = fx.me();
    EOS_HLobbyDetails missing = 0;
    CHECK(fx.lobby.copy_lobby_details_handle(&missing_copy, &missing) == EOS_EResult::EOS_NotFound);

    EOS_HLobbyDetails details = fx.details_for(lobby_id);
    EOS_LobbyDetails_GetMemberCountOptions count = {};
    count.ApiVersion = EOS_LOBBYDETAILS_GETMEMBERCOUNT_API_LATEST;
    CHECK(fx.lobby.details_member_count(details, &count) == 2);
    EOS_LobbyDetails_GetLobbyOwnerOptions owner = {};
    owner.ApiVersion = EOS_LOBBYDETAILS_GETLOBBYOWNER_API_LATEST;
    CHECK(fx.lobby.details_get_lobby_owner(details, &owner) == fx.me());
    EOS_LobbyDetails_Info* info = 0;
    REQUIRE(fx.lobby.details_copy_info(details, &info) == EOS_EResult::EOS_Success);
    REQUIRE(info != 0);
    CHECK(std::string(info->BucketId) == "cap-stable");
    release_lobby_details_info(info);
    fx.lobby.details_release(details);

    fx.callbacks.tick();
    REQUIRE(fx.callbacks.retained_callback_count() == 0);
    CHECK(g_join_by_id_callback_count == static_cast<int>(limit));
    CHECK(g_simple_callback_count == 0);
    fx.lobby.update_lobby(&update, 0, on_update_lobby);
    CHECK(fx.callbacks.retained_callback_count() == 1);
    CHECK(g_simple_result == EOS_EResult::EOS_UnexpectedError);
    CHECK(g_simple_callback_count == 0);
    CHECK(fx.lobby.outbound_message_count() > outbound_before);
    fx.callbacks.tick();
    CHECK(g_simple_result == EOS_EResult::EOS_Success);
    CHECK(g_simple_callback_count == 1);
    details = fx.details_for(lobby_id);
    info = 0;
    REQUIRE(fx.lobby.details_copy_info(details, &info) == EOS_EResult::EOS_Success);
    REQUIRE(info != 0);
    CHECK(std::string(info->BucketId) == "cap-changed");
    release_lobby_details_info(info);
    fx.lobby.details_release(details);
    fx.lobby.modification_release(modification);
}

TEST_CASE("a callback-cap rejection preserves completed Lobby search results and sends nothing") {
    lobby_fixture fx;
    const std::string known_id =
        fx.host("cap-known", 4, EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED);
    EOS_Lobby_CreateLobbySearchOptions create = {};
    create.ApiVersion = EOS_LOBBY_CREATELOBBYSEARCH_API_LATEST;
    create.MaxResults = 50;
    EOS_HLobbySearch search = 0;
    REQUIRE(fx.lobby.create_lobby_search(&create, &search) == EOS_EResult::EOS_Success);

    EOS_LobbySearch_SetLobbyIdOptions by_id = {};
    by_id.ApiVersion = EOS_LOBBYSEARCH_SETLOBBYID_API_LATEST;
    by_id.LobbyId = known_id.c_str();
    REQUIRE(fx.lobby.search_set_lobby_id(search, &by_id) == EOS_EResult::EOS_Success);

    EOS_LobbySearch_FindOptions find = {};
    find.ApiVersion = EOS_LOBBYSEARCH_FIND_API_LATEST;
    find.LocalUserId = fx.me();
    fx.lobby.search_find(search, &find, 0, on_find);
    fx.callbacks.tick();
    REQUIRE(g_find_result == EOS_EResult::EOS_Success);
    REQUIRE(fx.lobby.search_result_count(search) == 1);

    // Until this Find is accepted, the last results stay readable.
    by_id.LobbyId = "cap-search-missing";
    REQUIRE(fx.lobby.search_set_lobby_id(search, &by_id) == EOS_EResult::EOS_Success);
    g_find_result = EOS_EResult::EOS_UnexpectedError;
    g_find_callback_count = 0;

    const std::size_t limit = callback_manager::default_callback_retention_limit();
    for (std::size_t i = 0; i < limit; ++i) {
        fx.lobby.join_lobby_by_id(0, 0, on_join_by_id);
    }
    REQUIRE(fx.callbacks.retained_callback_count() == limit);

    const std::size_t outbound_before = fx.lobby.outbound_message_count();
    fx.lobby.search_find(search, &find, 0, on_find); // rejected newest
    CHECK(fx.callbacks.retained_callback_count() == limit);
    CHECK(fx.lobby.pending_operation_count() == 0);
    CHECK(fx.lobby.search_result_count(search) == 1);
    CHECK(g_find_result == EOS_EResult::EOS_UnexpectedError);
    CHECK(g_find_callback_count == 0);
    CHECK(fx.lobby.outbound_message_count() == outbound_before);

    EOS_LobbySearch_CopySearchResultByIndexOptions copy = {};
    copy.ApiVersion = EOS_LOBBYSEARCH_COPYSEARCHRESULTBYINDEX_API_LATEST;
    EOS_HLobbyDetails old_result = 0;
    REQUIRE(fx.lobby.search_copy_result(search, &copy, &old_result) == EOS_EResult::EOS_Success);
    EOS_LobbyDetails_Info* old_info = 0;
    REQUIRE(fx.lobby.details_copy_info(old_result, &old_info) == EOS_EResult::EOS_Success);
    REQUIRE(old_info != 0);
    CHECK(std::string(old_info->LobbyId) == known_id);
    release_lobby_details_info(old_info);
    fx.lobby.details_release(old_result);

    fx.callbacks.tick();
    REQUIRE(fx.callbacks.retained_callback_count() == 0);

    // If `searching` had stayed set, this would answer EOS_AlreadyPending.
    fx.lobby.search_find(search, &find, 0, on_find);
    CHECK(fx.callbacks.retained_callback_count() == 1);
    CHECK(fx.lobby.pending_operation_count() == 1);
    fx.callbacks.tick();
    CHECK(g_find_result == EOS_EResult::EOS_Success);
    CHECK(g_find_callback_count == 1);
    CHECK(fx.lobby.pending_operation_count() == 0);
    CHECK(fx.lobby.search_result_count(search) == 0);
    fx.lobby.search_release(search);
}

TEST_CASE("releasing an in-flight Lobby search cancels and frees it on the next Tick") {
    lobby_fixture fx;
    const std::size_t cycles = 64;

    for (std::size_t i = 0; i < cycles; ++i) {
        CAPTURE(i);
        EOS_Lobby_CreateLobbySearchOptions create = {};
        create.ApiVersion = EOS_LOBBY_CREATELOBBYSEARCH_API_LATEST;
        create.MaxResults = 50;
        EOS_HLobbySearch search = 0;
        REQUIRE(fx.lobby.create_lobby_search(&create, &search) == EOS_EResult::EOS_Success);

        EOS_LobbySearch_SetLobbyIdOptions by_id = {};
        by_id.ApiVersion = EOS_LOBBYSEARCH_SETLOBBYID_API_LATEST;
        by_id.LobbyId = "cancel-before-tick";
        REQUIRE(fx.lobby.search_set_lobby_id(search, &by_id) == EOS_EResult::EOS_Success);

        EOS_LobbySearch_FindOptions find = {};
        find.ApiVersion = EOS_LOBBYSEARCH_FIND_API_LATEST;
        find.LocalUserId = fx.me();
        g_find_result = EOS_EResult::EOS_UnexpectedError;
        g_find_callback_count = 0;
        fx.lobby.search_find(search, &find, 0, on_find);
        REQUIRE(fx.callbacks.retained_callback_count() == 1);
        REQUIRE(fx.lobby.pending_operation_count() == 1);

        fx.lobby.search_release(search);
        CHECK(fx.callbacks.retained_callback_count() == 1);
        CHECK(fx.lobby.pending_operation_count() == 1);

        fx.callbacks.tick();
        CHECK(g_find_result == EOS_EResult::EOS_UnexpectedError);
        CHECK(g_find_callback_count == 0);
        CHECK(fx.callbacks.retained_callback_count() == 0);
        CHECK(fx.lobby.pending_operation_count() == 0);
    }
}

TEST_CASE("an evicted accepted join cannot re-add a member after leave") {
    lobby_fixture fx;
    const std::string lobby_id =
        fx.host("anti-replay", 4, EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED);
    const std::string peer_id(32, '8');
    make_known_peer(fx, peer_id);

    const EOS_NotificationId note =
        fx.lobby.add_notify_lobby_member_status_received(0, on_member_status);
    REQUIRE(note != EOS_INVALID_NOTIFICATIONID);

    lobby_join_request accepted;
    accepted.request_id = 10;
    accepted.lobby_id = lobby_id;
    accepted.incarnation = fx.lobby.lobby_incarnation_for_test(lobby_id);
    accepted.member.user_id = peer_id;
    inject_message(fx, message_type::lobby_join_request, peer_id, accepted);
    fx.callbacks.tick();
    REQUIRE(g_member_status_count == 1);
    REQUIRE(g_member_status == EOS_ELobbyMemberStatus::EOS_LMS_JOINED);

    lobby_leave_request leave;
    leave.request_id = 11;
    leave.lobby_id = lobby_id;
    leave.incarnation = accepted.incarnation;
    leave.expected_lobby_revision = 2;
    leave.expected_member_revision = 2;
    inject_message(fx, message_type::lobby_leave, peer_id, leave);
    fx.callbacks.tick();
    REQUIRE(g_member_status_count == 2);
    REQUIRE(g_member_status == EOS_ELobbyMemberStatus::EOS_LMS_LEFT);
    g_member_status_count = 0;

    // Pushes the first answer out of its cache; its id stays below the replay window's floor.
    lobby_join_request churn = accepted;
    for (u64 id = 100; id < 140; ++id) {
        churn.request_id = id;
        churn.lobby_id = std::string("absent-") + std::to_string(id);
        inject_message(fx, message_type::lobby_join_request, peer_id, churn);
    }
    CHECK(fx.lobby.response_cache_entry_count() == 33); // 32 joins plus the leave verdict

    inject_message(fx, message_type::lobby_join_request, peer_id, accepted);
    fx.callbacks.tick();
    CHECK(g_member_status_count == 0);

    EOS_HLobbyDetails details = fx.details_for(lobby_id);
    EOS_LobbyDetails_GetMemberCountOptions count = {};
    count.ApiVersion = EOS_LOBBYDETAILS_GETMEMBERCOUNT_API_LATEST;
    CHECK(fx.lobby.details_member_count(details, &count) == 1);
    fx.lobby.details_release(details);

    accepted.request_id = 200;
    inject_message(fx, message_type::lobby_join_request, peer_id, accepted);
    fx.callbacks.tick();
    CHECK(g_member_status_count == 1);
    CHECK(g_member_status == EOS_ELobbyMemberStatus::EOS_LMS_JOINED);
    details = fx.details_for(lobby_id);
    CHECK(fx.lobby.details_member_count(details, &count) == 2);
    fx.lobby.details_release(details);

    lobby_leave_request newer_leave;
    newer_leave.request_id = 201;
    newer_leave.lobby_id = lobby_id;
    newer_leave.incarnation = accepted.incarnation;
    newer_leave.expected_lobby_revision = 4;
    newer_leave.expected_member_revision = 4;
    inject_message(fx, message_type::lobby_leave, peer_id, newer_leave);
    fx.callbacks.tick();
    REQUIRE(g_member_status_count == 2);
    REQUIRE(g_member_status == EOS_ELobbyMemberStatus::EOS_LMS_LEFT);
    g_member_status_count = 0;

    // A new connection may count its requests from the start again.
    net_envelope disconnected;
    disconnected.type_tag = static_cast<u16>(message_type::peer_disconnected);
    disconnected.source_id = peer_id;
    REQUIRE(fx.lobby.on_network_message(disconnected));
    REQUIRE(fx.connect.on_network_message(disconnected));
    CHECK_FALSE(fx.connect.is_known_peer(peer_id));
    make_known_peer(fx, peer_id);

    accepted.request_id = 1;
    inject_message(fx, message_type::lobby_join_request, peer_id, accepted);
    fx.callbacks.tick();
    CHECK(g_member_status_count == 1);
    CHECK(g_member_status == EOS_ELobbyMemberStatus::EOS_LMS_JOINED);
    details = fx.details_for(lobby_id);
    CHECK(fx.lobby.details_member_count(details, &count) == 2);
    fx.lobby.details_release(details);
    fx.lobby.remove_notify(note);
}

TEST_CASE("JoinLobbyById probes duplicate ids then commits only to the deterministic authority") {
    lobby_fixture fx;
    const std::string lobby_id = "duplicate-explicit-id";
    const std::string disconnected(32, '9');
    const std::string first(32, 'a');
    const std::string second(32, 'b');
    connect_lifecycle(fx, disconnected);
    connect_lifecycle(fx, first);
    connect_lifecycle(fx, second);

    EOS_Lobby_JoinLobbyByIdOptions join = {};
    join.ApiVersion = EOS_LOBBY_JOINLOBBYBYID_API_LATEST;
    join.LobbyId = lobby_id.c_str();
    join.LocalUserId = fx.me();
    fx.lobby.join_lobby_by_id(&join, 0, on_join_by_id_result);

    lobby_join_probe_response eligible;
    eligible.request_id = 1;
    eligible.reason = static_cast<i32>(EOS_EResult::EOS_Success);
    inject_message(fx, message_type::lobby_join_probe_response, disconnected, eligible);
    lobby_fault_transport faults;
    REQUIRE(faults.deliver(faults.schedule_disconnect(fx, disconnected)));
    inject_message(fx, message_type::lobby_join_probe_response, second, eligible);
    inject_message(fx, message_type::lobby_join_probe_response, first, eligible);

    lobby_join_response losing;
    losing.request_id = 1;
    losing.lobby_id = lobby_id;
    losing.player_id = fx.settings.product_user_id();
    losing.reason = static_cast<i32>(EOS_EResult::EOS_Success);
    losing.has_infos = true;
    losing.infos = joined_snapshot(lobby_id, second, fx.settings.product_user_id());
    inject_message(fx, message_type::lobby_join_response, second, losing);
    fx.callbacks.tick();
    CHECK(g_create_result == EOS_EResult::EOS_UnexpectedError); // non-selected collision ignored

    lobby_join_response winning = losing;
    winning.infos = joined_snapshot(lobby_id, first, fx.settings.product_user_id());
    inject_message(fx, message_type::lobby_join_response, first, winning);
    lobby_join_ack acknowledgement;
    acknowledgement.request_id = 1;
    acknowledgement.lobby_id = lobby_id;
    acknowledgement.incarnation = winning.infos.incarnation;
    inject_message(fx, message_type::lobby_join_ack_response, first, acknowledgement);

    // The accepted full snapshot is installed before the completion can run.
    EOS_HLobbyDetails details = fx.details_for(lobby_id);
    EOS_LobbyDetails_GetMemberCountOptions count = {};
    count.ApiVersion = EOS_LOBBYDETAILS_GETMEMBERCOUNT_API_LATEST;
    CHECK(fx.lobby.details_member_count(details, &count) == 2);
    EOS_LobbyDetails_GetLobbyOwnerOptions owner = {};
    owner.ApiVersion = EOS_LOBBYDETAILS_GETLOBBYOWNER_API_LATEST;
    CHECK(fx.lobby.details_get_lobby_owner(details, &owner) ==
          id_registry::instance().get_product_user_id(first));
    fx.lobby.details_release(details);

    fx.callbacks.tick();
    CHECK(g_create_result == EOS_EResult::EOS_Success);
    CHECK(g_lobby_id == lobby_id);
}

TEST_CASE("public search accepts count-only summaries and deduplicates retries") {
    lobby_fixture fx;
    const std::string peer_id(32, 'c');
    const std::string other_owner(32, 'd');
    connect_lifecycle(fx, peer_id);
    connect_lifecycle(fx, other_owner);

    EOS_Lobby_CreateLobbySearchOptions create = {};
    create.ApiVersion = EOS_LOBBY_CREATELOBBYSEARCH_API_LATEST;
    create.MaxResults = 50;
    EOS_HLobbySearch search = 0;
    REQUIRE(fx.lobby.create_lobby_search(&create, &search) == EOS_EResult::EOS_Success);
    EOS_Lobby_AttributeData bucket = string_attr(EOS_LOBBY_SEARCH_BUCKET_ID, "gbx_internal");
    EOS_LobbySearch_SetParameterOptions parameter = {};
    parameter.ApiVersion = EOS_LOBBYSEARCH_SETPARAMETER_API_LATEST;
    parameter.Parameter = &bucket;
    parameter.ComparisonOp = EOS_EComparisonOp::EOS_CO_EQUAL;
    REQUIRE(fx.lobby.search_set_parameter(search, &parameter) == EOS_EResult::EOS_Success);
    EOS_LobbySearch_FindOptions find = {};
    find.ApiVersion = EOS_LOBBYSEARCH_FIND_API_LATEST;
    find.LocalUserId = fx.me();
    fx.lobby.search_find(search, &find, 0, on_find);

    lobby_infos summary;
    summary.lobby_id = "public-summary";
    summary.revision = 3;
    summary.owner_id = peer_id;
    summary.bucket_id = "gbx_internal";
    summary.permission_level =
        static_cast<i32>(EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED);
    summary.max_members = 4;
    summary.available_slots = 2; // count is conveyed without disclosing the roster

    lobby_search_response leaked;
    leaked.search_id = "1";
    session_attribute private_value;
    private_value.key = "secret";
    private_value.value_type = static_cast<i32>(EOS_EAttributeType::EOS_AT_STRING);
    private_value.advertisement =
        static_cast<i32>(EOS_ELobbyAttributeVisibility::EOS_LAT_PRIVATE);
    private_value.as_string = "not-for-search";
    summary.attributes.push_back(private_value);
    leaked.lobbies.push_back(summary);
    inject_message(fx, message_type::lobby_search_response, peer_id, leaked);

    summary.attributes.clear();
    lobby_search_response valid;
    valid.search_id = "1";
    valid.lobbies.push_back(summary);
    valid.lobbies.push_back(summary); // a retry/duplicate cannot consume a second result slot
    inject_message(fx, message_type::lobby_search_response, peer_id, valid);
    summary.owner_id = other_owner;
    valid.lobbies.assign(1, summary);
    inject_message(fx, message_type::lobby_search_response, other_owner, valid);
    fx.callbacks.tick();
    CHECK(g_find_result == EOS_EResult::EOS_Success);
    REQUIRE(fx.lobby.search_result_count(search) == 2);

    EOS_LobbySearch_CopySearchResultByIndexOptions copy = {};
    copy.ApiVersion = EOS_LOBBYSEARCH_COPYSEARCHRESULTBYINDEX_API_LATEST;
    copy.LobbyIndex = 0;
    EOS_HLobbyDetails details = 0;
    REQUIRE(fx.lobby.search_copy_result(search, &copy, &details) == EOS_EResult::EOS_Success);
    EOS_LobbyDetails_GetMemberCountOptions member_count = {};
    member_count.ApiVersion = EOS_LOBBYDETAILS_GETMEMBERCOUNT_API_LATEST;
    CHECK(fx.lobby.details_member_count(details, &member_count) == 0);
    CHECK(fx.lobby.details_attribute_count(details) == 0);
    EOS_LobbyDetails_Info* info = 0;
    REQUIRE(fx.lobby.details_copy_info(details, &info) == EOS_EResult::EOS_Success);
    CHECK(info->AvailableSlots == 2);
    CHECK(info->MaxMembers == 4);
    CHECK(info->LobbyOwnerUserId == id_registry::instance().get_product_user_id(peer_id));
    release_lobby_details_info(info);
    fx.lobby.details_release(details);
    copy.LobbyIndex = 1;
    REQUIRE(fx.lobby.search_copy_result(search, &copy, &details) == EOS_EResult::EOS_Success);
    REQUIRE(fx.lobby.details_copy_info(details, &info) == EOS_EResult::EOS_Success);
    CHECK(info->LobbyOwnerUserId == id_registry::instance().get_product_user_id(other_owner));
    release_lobby_details_info(info);
    fx.lobby.details_release(details);
    fx.lobby.search_release(search);
}

TEST_CASE("MINCURRENTMEMBERS revalidates a count-only summary from occupancy") {
    lobby_fixture fx;
    const std::string peer_id(32, '8');
    connect_lifecycle(fx, peer_id);

    EOS_Lobby_CreateLobbySearchOptions create = {};
    create.ApiVersion = EOS_LOBBY_CREATELOBBYSEARCH_API_LATEST;
    create.MaxResults = 10;
    EOS_HLobbySearch search = 0;
    REQUIRE(fx.lobby.create_lobby_search(&create, &search) == EOS_EResult::EOS_Success);
    EOS_Lobby_AttributeData minimum = int64_attr(EOS_LOBBY_SEARCH_MINCURRENTMEMBERS, 2);
    EOS_LobbySearch_SetParameterOptions parameter = {};
    parameter.ApiVersion = EOS_LOBBYSEARCH_SETPARAMETER_API_LATEST;
    parameter.Parameter = &minimum;
    parameter.ComparisonOp = EOS_EComparisonOp::EOS_CO_EQUAL;
    REQUIRE(fx.lobby.search_set_parameter(search, &parameter) == EOS_EResult::EOS_Success);
    EOS_LobbySearch_FindOptions find = {};
    find.ApiVersion = EOS_LOBBYSEARCH_FIND_API_LATEST;
    find.LocalUserId = fx.me();
    fx.lobby.search_find(search, &find, 0, on_find);

    lobby_infos summary;
    summary.lobby_id = "two-occupied-slots";
    summary.revision = 1;
    summary.owner_id = peer_id;
    summary.permission_level =
        static_cast<i32>(EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED);
    summary.max_members = 4;
    summary.available_slots = 2;
    lobby_search_response response;
    response.search_id = "1";
    response.lobbies.push_back(summary);
    inject_message(fx, message_type::lobby_search_response, peer_id, response);
    fx.callbacks.tick();

    CHECK(g_find_result == EOS_EResult::EOS_Success);
    REQUIRE(fx.lobby.search_result_count(search) == 1);
    EOS_LobbySearch_CopySearchResultByIndexOptions copy = {};
    copy.ApiVersion = EOS_LOBBYSEARCH_COPYSEARCHRESULTBYINDEX_API_LATEST;
    EOS_HLobbyDetails details = 0;
    REQUIRE(fx.lobby.search_copy_result(search, &copy, &details) == EOS_EResult::EOS_Success);
    EOS_LobbyDetails_GetMemberCountOptions count = {};
    count.ApiVersion = EOS_LOBBYDETAILS_GETMEMBERCOUNT_API_LATEST;
    CHECK(fx.lobby.details_member_count(details, &count) == 0); // roster remains private
    fx.lobby.details_release(details);
    fx.lobby.search_release(search);
}

TEST_CASE("MINSLOTSAVAILABLE revalidates a count-only summary from available slots") {
    lobby_fixture fx;
    const std::string peer_id(32, '9');
    connect_lifecycle(fx, peer_id);

    EOS_Lobby_CreateLobbySearchOptions create = {};
    create.ApiVersion = EOS_LOBBY_CREATELOBBYSEARCH_API_LATEST;
    create.MaxResults = 10;
    EOS_HLobbySearch search = 0;
    REQUIRE(fx.lobby.create_lobby_search(&create, &search) == EOS_EResult::EOS_Success);
    EOS_Lobby_AttributeData minimum = int64_attr(EOS_LOBBY_SEARCH_MINSLOTSAVAILABLE, 3);
    EOS_LobbySearch_SetParameterOptions parameter = {};
    parameter.ApiVersion = EOS_LOBBYSEARCH_SETPARAMETER_API_LATEST;
    parameter.Parameter = &minimum;
    parameter.ComparisonOp = EOS_EComparisonOp::EOS_CO_EQUAL;
    REQUIRE(fx.lobby.search_set_parameter(search, &parameter) == EOS_EResult::EOS_Success);
    EOS_LobbySearch_FindOptions find = {};
    find.ApiVersion = EOS_LOBBYSEARCH_FIND_API_LATEST;
    find.LocalUserId = fx.me();
    fx.lobby.search_find(search, &find, 0, on_find);

    lobby_infos summary;
    summary.lobby_id = "only-two-open-slots";
    summary.revision = 1;
    summary.owner_id = peer_id;
    summary.permission_level =
        static_cast<i32>(EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED);
    summary.max_members = 4;
    summary.available_slots = 2;
    lobby_search_response nonmatch;
    nonmatch.search_id = "1";
    nonmatch.lobbies.push_back(summary);
    inject_message(fx, message_type::lobby_search_response, peer_id, nonmatch);

    // The nonmatching answer remains retriable; a subsequent valid empty answer completes it.
    lobby_search_response empty;
    empty.search_id = "1";
    inject_message(fx, message_type::lobby_search_response, peer_id, empty);
    fx.callbacks.tick();

    CHECK(g_find_result == EOS_EResult::EOS_Success);
    CHECK(fx.lobby.search_result_count(search) == 0);
    fx.lobby.search_release(search);
}

TEST_CASE("authoritative Lobby snapshots reject stale revisions and trailing bytes") {
    lobby_fixture fx;
    const std::string lobby_id(32, 'd');
    const std::string owner_id(32, 'e');
    const lobby_infos baseline = seed_joined_lobby(fx, lobby_id, owner_id);

    lobby_infos accepted = baseline;
    accepted.revision = baseline.revision + 1;
    session_attribute map;
    map.key = "map";
    map.value_type = static_cast<i32>(EOS_EAttributeType::EOS_AT_STRING);
    map.advertisement = static_cast<i32>(EOS_ELobbyAttributeVisibility::EOS_LAT_PUBLIC);
    map.as_string = "sulfur-pools";
    accepted.attributes.push_back(map);
    inject_message(fx, message_type::lobby_infos, owner_id, accepted);

    lobby_infos stale = baseline;
    map.as_string = "stale-map";
    stale.attributes.push_back(map);
    inject_message(fx, message_type::lobby_infos, owner_id, stale);

    lobby_infos malformed = accepted;
    ++malformed.revision;
    malformed.attributes[0].as_string = "trailing-junk";
    inject_message(fx, message_type::lobby_infos, owner_id, malformed, true);

    EOS_HLobbyDetails details = fx.details_for(lobby_id);
    EOS_LobbyDetails_CopyAttributeByKeyOptions copy = {};
    copy.ApiVersion = EOS_LOBBYDETAILS_COPYATTRIBUTEBYKEY_API_LATEST;
    copy.AttrKey = "map";
    EOS_Lobby_Attribute* attribute = 0;
    REQUIRE(fx.lobby.details_copy_attribute_by_key(details, &copy, &attribute) ==
            EOS_EResult::EOS_Success);
    REQUIRE(attribute != 0);
    CHECK(std::string(attribute->Data->Value.AsUtf8) == "sulfur-pools");
    release_lobby_attribute(attribute);
    fx.lobby.details_release(details);
}

TEST_CASE("the fault transport captures and reorders real serialized Lobby searches") {
    lobby_fixture host;
    const std::string lobby_id = host.host(
        "fault-transport-search", 4,
        EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED);
    REQUIRE(g_create_result == EOS_EResult::EOS_Success);
    const std::string owner_id = host.settings.product_user_id();

    lobby_fixture client;
    const std::string client_id = client.settings.product_user_id();
    REQUIRE(client_id != owner_id);
    make_known_peer(client, owner_id);
    make_known_peer(host, client_id);

    lobby_fault_transport faults;
    REQUIRE(faults.attach(host));
    REQUIRE(faults.attach(client));

    EOS_HLobbySearch searches[2] = {0, 0};
    for (std::size_t i = 0; i < 2; ++i) {
        EOS_Lobby_CreateLobbySearchOptions create = {};
        create.ApiVersion = EOS_LOBBY_CREATELOBBYSEARCH_API_LATEST;
        create.MaxResults = 10;
        REQUIRE(client.lobby.create_lobby_search(&create, &searches[i]) ==
                EOS_EResult::EOS_Success);
        EOS_LobbySearch_SetLobbyIdOptions by_id = {};
        by_id.ApiVersion = EOS_LOBBYSEARCH_SETLOBBYID_API_LATEST;
        by_id.LobbyId = lobby_id.c_str();
        REQUIRE(client.lobby.search_set_lobby_id(searches[i], &by_id) ==
                EOS_EResult::EOS_Success);
        EOS_LobbySearch_FindOptions find = {};
        find.ApiVersion = EOS_LOBBYSEARCH_FIND_API_LATEST;
        find.LocalUserId = client.me();
        client.lobby.search_find(searches[i], &find, 0, on_find);
    }
    CHECK(g_find_callback_count == 0);

    const std::vector<lobby_fault_transport::ticket> requests = faults.matching(
        message_type::lobby_search, client_id, owner_id);
    REQUIRE(requests.size() == 2);
    REQUIRE_FALSE(faults.serialized(requests[0]).empty());
    REQUIRE_FALSE(faults.serialized(requests[1]).empty());
    CHECK(faults.serialized(requests[0]) != faults.serialized(requests[1]));

    // In the opposite order.
    REQUIRE(faults.deliver(requests[1]));
    REQUIRE(faults.deliver(requests[0]));
    const std::vector<lobby_fault_transport::ticket> responses = faults.matching(
        message_type::lobby_search_response, owner_id, client_id);
    REQUIRE(responses.size() == 2);
    REQUIRE(faults.deliver(responses[1]));
    REQUIRE(faults.deliver(responses[0]));
    client.callbacks.tick();

    CHECK(g_find_callback_count == 2);
    CHECK(g_find_result == EOS_EResult::EOS_Success);
    CHECK(client.lobby.search_result_count(searches[0]) == 1);
    CHECK(client.lobby.search_result_count(searches[1]) == 1);
    client.lobby.search_release(searches[0]);
    client.lobby.search_release(searches[1]);
    CHECK(faults.pending_count() == 0);
}

TEST_CASE("an in-flight Lobby search owns immutable query and result-cap snapshots") {
    lobby_fixture first_host;
    const std::string first_lobby = first_host.host(
        "snapshot-original", 4,
        EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED);
    REQUIRE(g_create_result == EOS_EResult::EOS_Success);
    lobby_fixture second_host;
    const std::string second_lobby = second_host.host(
        "snapshot-original", 4,
        EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED);
    REQUIRE(g_create_result == EOS_EResult::EOS_Success);
    REQUIRE(first_lobby != second_lobby);

    lobby_fixture client;
    const std::string client_id = client.settings.product_user_id();
    const std::string first_owner = first_host.settings.product_user_id();
    const std::string second_owner = second_host.settings.product_user_id();
    REQUIRE(first_owner != second_owner);
    REQUIRE(client_id != first_owner);
    REQUIRE(client_id != second_owner);
    make_known_peer(client, first_owner);
    make_known_peer(client, second_owner);
    make_known_peer(first_host, client_id);
    make_known_peer(second_host, client_id);

    lobby_fault_transport faults;
    REQUIRE(faults.attach(first_host));
    REQUIRE(faults.attach(second_host));
    REQUIRE(faults.attach(client));

    EOS_Lobby_CreateLobbySearchOptions create = {};
    create.ApiVersion = EOS_LOBBY_CREATELOBBYSEARCH_API_LATEST;
    create.MaxResults = 1;
    EOS_HLobbySearch search = 0;
    REQUIRE(client.lobby.create_lobby_search(&create, &search) ==
            EOS_EResult::EOS_Success);
    EOS_Lobby_AttributeData original =
        string_attr(EOS_LOBBY_SEARCH_BUCKET_ID, "snapshot-original");
    EOS_LobbySearch_SetParameterOptions parameter = {};
    parameter.ApiVersion = EOS_LOBBYSEARCH_SETPARAMETER_API_LATEST;
    parameter.Parameter = &original;
    parameter.ComparisonOp = EOS_EComparisonOp::EOS_CO_EQUAL;
    REQUIRE(client.lobby.search_set_parameter(search, &parameter) ==
            EOS_EResult::EOS_Success);

    EOS_LobbySearch_FindOptions find = {};
    find.ApiVersion = EOS_LOBBYSEARCH_FIND_API_LATEST;
    find.LocalUserId = client.me();
    g_find_callback_count = 0;
    g_find_result = EOS_EResult::EOS_UnexpectedError;
    client.lobby.search_find(search, &find, 0, on_find);

    const lobby_fault_transport::ticket first_request = faults.next(
        message_type::lobby_search, client_id, first_owner);
    const lobby_fault_transport::ticket second_request = faults.next(
        message_type::lobby_search, client_id, second_owner);
    REQUIRE(first_request != 0);
    REQUIRE(second_request != 0);
    const std::vector<u8> first_request_bytes = faults.serialized(first_request);
    const std::vector<u8> second_request_bytes = faults.serialized(second_request);
    REQUIRE_FALSE(first_request_bytes.empty());
    REQUIRE_FALSE(second_request_bytes.empty());
    REQUIRE(faults.drop(first_request));
    REQUIRE(faults.drop(second_request));

    // These are for the next Find and must not change the running one.
    EOS_Lobby_AttributeData next =
        string_attr(EOS_LOBBY_SEARCH_BUCKET_ID, "snapshot-next");
    parameter.Parameter = &next;
    REQUIRE(client.lobby.search_set_parameter(search, &parameter) ==
            EOS_EResult::EOS_Success);
    EOS_LobbySearch_SetMaxResultsOptions max_results = {};
    max_results.ApiVersion = EOS_LOBBYSEARCH_SETMAXRESULTS_API_LATEST;
    max_results.MaxResults = 2;
    REQUIRE(client.lobby.search_set_max_results(search, &max_results) ==
            EOS_EResult::EOS_Success);

    std::this_thread::sleep_for(std::chrono::milliseconds(275));
    client.callbacks.tick();
    const lobby_fault_transport::ticket first_retry = faults.next(
        message_type::lobby_search, client_id, first_owner);
    const lobby_fault_transport::ticket second_retry = faults.next(
        message_type::lobby_search, client_id, second_owner);
    REQUIRE(first_retry != 0);
    REQUIRE(second_retry != 0);
    CHECK(faults.serialized(first_retry) == first_request_bytes);
    CHECK(faults.serialized(second_retry) == second_request_bytes);
    REQUIRE(faults.deliver(first_retry));
    REQUIRE(faults.deliver(second_retry));

    const lobby_fault_transport::ticket first_response = faults.next(
        message_type::lobby_search_response, first_owner, client_id);
    const lobby_fault_transport::ticket second_response = faults.next(
        message_type::lobby_search_response, second_owner, client_id);
    REQUIRE(first_response != 0);
    REQUIRE(second_response != 0);
    REQUIRE(faults.deliver(first_response));
    REQUIRE(faults.deliver(second_response));
    client.callbacks.tick();
    CHECK(g_find_callback_count == 1);
    CHECK(g_find_result == EOS_EResult::EOS_Success);
    CHECK(client.lobby.search_result_count(search) == 1);

    // The staged bucket and cap now become the next admitted request.
    client.lobby.search_find(search, &find, 0, on_find);
    lobby_fault_transport::ticket request = faults.next(
        message_type::lobby_search, client_id, first_owner);
    REQUIRE(request != 0);
    REQUIRE(faults.deliver(request));
    request = faults.next(message_type::lobby_search, client_id, second_owner);
    REQUIRE(request != 0);
    REQUIRE(faults.deliver(request));
    lobby_fault_transport::ticket response = faults.next(
        message_type::lobby_search_response, first_owner, client_id);
    REQUIRE(response != 0);
    REQUIRE(faults.deliver(response));
    response = faults.next(
        message_type::lobby_search_response, second_owner, client_id);
    REQUIRE(response != 0);
    REQUIRE(faults.deliver(response));
    client.callbacks.tick();
    CHECK(g_find_callback_count == 2);
    CHECK(g_find_result == EOS_EResult::EOS_Success);
    CHECK(client.lobby.search_result_count(search) == 0);
    CHECK(faults.pending_count() == 0);
    client.lobby.search_release(search);
}

TEST_CASE("a disconnect retires a pending JoinLobbyById probe") {
    lobby_fixture fx;
    const std::string peer_id(32, '7');
    const std::string lobby_id = "vanished-lobby";
    connect_lifecycle(fx, peer_id);

    EOS_Lobby_JoinLobbyByIdOptions join = {};
    join.ApiVersion = EOS_LOBBY_JOINLOBBYBYID_API_LATEST;
    join.LobbyId = lobby_id.c_str();
    join.LocalUserId = fx.me();
    fx.lobby.join_lobby_by_id(&join, 0, on_join_by_id_result);

    lobby_fault_transport faults;
    const lobby_fault_transport::ticket disconnected =
        faults.schedule_disconnect(fx, peer_id, 1);
    CHECK_FALSE(faults.deliver(disconnected));
    CHECK(fx.lobby.pending_operation_count() == 1);
    faults.advance();
    REQUIRE(faults.deliver(disconnected));
    CHECK(faults.delivered_count() == 1);
    fx.callbacks.tick();
    CHECK(g_create_result == EOS_EResult::EOS_NotFound);

    EOS_Lobby_CopyLobbyDetailsHandleOptions copy = {};
    copy.ApiVersion = EOS_LOBBY_COPYLOBBYDETAILSHANDLE_API_LATEST;
    copy.LobbyId = lobby_id.c_str();
    copy.LocalUserId = fx.me();
    EOS_HLobbyDetails details = 0;
    CHECK(fx.lobby.copy_lobby_details_handle(&copy, &details) == EOS_EResult::EOS_NotFound);
}

TEST_CASE("the owner's disconnect ends a join that has no answer yet") {
    lobby_fixture host;
    lobby_fixture client;
    lobby_fault_transport faults;
    const std::string owner_id = host.settings.product_user_id();
    const std::string client_id = client.settings.product_user_id();
    const std::string lobby_id = create_joinable_lobby(host, "join-owner-gone");
    make_known_peer(host, client_id);
    make_known_peer(client, owner_id);
    REQUIRE(faults.attach(host));
    REQUIRE(faults.attach(client));
    EOS_Lobby_JoinLobbyByIdOptions join = {};
    join.ApiVersion = EOS_LOBBY_JOINLOBBYBYID_API_LATEST;
    join.LobbyId = lobby_id.c_str();
    join.LocalUserId = client.me();
    g_create_result = EOS_EResult::EOS_UnexpectedError;
    client.lobby.join_lobby_by_id(&join, 0, on_join_by_id_result);
    REQUIRE(faults.deliver(
        faults.next(message_type::lobby_join_probe_request, client_id, owner_id)));
    REQUIRE(faults.deliver(
        faults.next(message_type::lobby_join_probe_response, owner_id, client_id)));
    REQUIRE(faults.next(message_type::lobby_join_request, client_id, owner_id) != 0);
    REQUIRE(faults.deliver(faults.schedule_disconnect(client, owner_id)));
    client.callbacks.tick();
    CHECK(g_create_result == EOS_EResult::EOS_TimedOut);
    CHECK(client.lobby.pending_operation_count() == 0);
}

TEST_CASE("a search and a join and a member's update without an answer end after their time") {
    lobby_fixture host;
    lobby_fixture joiner;
    lobby_fixture member;
    lobby_fixture searcher;
    lobby_fixture silent;
    lobby_fault_transport faults;
    const std::string owner_id = host.settings.product_user_id();
    const std::string joiner_id = joiner.settings.product_user_id();
    const std::string lobby_id = create_joinable_lobby(host, "no-answer");
    make_known_peer(host, joiner_id);
    make_known_peer(joiner, owner_id);
    REQUIRE(faults.attach(host));
    REQUIRE(faults.attach(joiner));
    REQUIRE(faults.attach(member));
    REQUIRE(faults.attach(silent));
    EOS_Lobby_JoinLobbyByIdOptions join = {};
    join.ApiVersion = EOS_LOBBY_JOINLOBBYBYID_API_LATEST;
    join.LobbyId = lobby_id.c_str();
    join.LocalUserId = joiner.me();
    joiner.lobby.join_lobby_by_id(&join, 0, on_join_by_id_result);
    REQUIRE(faults.deliver(
        faults.next(message_type::lobby_join_probe_request, joiner_id, owner_id)));
    REQUIRE(faults.deliver(
        faults.next(message_type::lobby_join_probe_response, owner_id, joiner_id)));

    const std::string silent_id = silent.settings.product_user_id();
    make_known_peer(searcher, silent_id);
    EOS_Lobby_CreateLobbySearchOptions create = {};
    create.ApiVersion = EOS_LOBBY_CREATELOBBYSEARCH_API_LATEST;
    create.MaxResults = 1;
    EOS_HLobbySearch search = 0;
    REQUIRE(searcher.lobby.create_lobby_search(&create, &search) == EOS_EResult::EOS_Success);
    EOS_LobbySearch_SetLobbyIdOptions exact = {};
    exact.ApiVersion = EOS_LOBBYSEARCH_SETLOBBYID_API_LATEST;
    exact.LobbyId = lobby_id.c_str();
    REQUIRE(searcher.lobby.search_set_lobby_id(search, &exact) == EOS_EResult::EOS_Success);
    EOS_LobbySearch_FindOptions find = {};
    find.ApiVersion = EOS_LOBBYSEARCH_FIND_API_LATEST;
    find.LocalUserId = searcher.me();
    searcher.lobby.search_find(search, &find, 0, on_find);

    const std::string member_lobby(32, 'a');
    seed_joined_lobby(member, member_lobby, silent_id);
    EOS_Lobby_UpdateLobbyModificationOptions open = {};
    open.ApiVersion = EOS_LOBBY_UPDATELOBBYMODIFICATION_API_LATEST;
    open.LobbyId = member_lobby.c_str();
    open.LocalUserId = member.me();
    EOS_HLobbyModification modification = 0;
    REQUIRE(member.lobby.update_lobby_modification(&open, &modification) ==
            EOS_EResult::EOS_Success);
    EOS_Lobby_UpdateLobbyOptions update = {};
    update.ApiVersion = EOS_LOBBY_UPDATELOBBY_API_LATEST;
    update.LobbyModificationHandle = modification;
    member.lobby.update_lobby(&update, 0, on_update_lobby);

    g_create_result = EOS_EResult::EOS_UnexpectedError;
    g_simple_result = EOS_EResult::EOS_UnexpectedError;
    g_find_callback_count = 0;
    const std::string member_id = member.settings.product_user_id();
    const message_type sent = message_type::lobby_member_update;
    REQUIRE(faults.matching(sent, member_id, silent_id).size() == 1);
    std::this_thread::sleep_for(std::chrono::milliseconds(275));
    joiner.callbacks.tick();
    searcher.callbacks.tick();
    member.callbacks.tick();
    CHECK(faults.matching(sent, member_id, silent_id).size() == 2);
    CHECK(g_create_result == EOS_EResult::EOS_UnexpectedError);
    CHECK(g_simple_result == EOS_EResult::EOS_UnexpectedError);
    CHECK(g_find_callback_count == 0);

    std::this_thread::sleep_for(std::chrono::milliseconds(4900));
    joiner.callbacks.tick();
    searcher.callbacks.tick();
    member.callbacks.tick();
    CHECK(g_create_result == EOS_EResult::EOS_TimedOut);
    CHECK(g_simple_result == EOS_EResult::EOS_TimedOut);
    CHECK(g_find_callback_count == 1);
    searcher.lobby.search_release(search);
    member.lobby.modification_release(modification);
}

TEST_CASE("a lost join response retries the same pending join and then completes") {
    lobby_fixture host;
    EOS_Lobby_CreateLobbyOptions create = {};
    create.ApiVersion = EOS_LOBBY_CREATELOBBY_API_LATEST;
    create.LocalUserId = host.me();
    create.MaxLobbyMembers = 4;
    create.PermissionLevel = EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED;
    create.BucketId = "lost-join-response";
    create.bAllowInvites = EOS_TRUE;
    create.bEnableJoinById = EOS_TRUE;
    host.lobby.create_lobby(&create, 0, on_create);
    host.callbacks.tick();
    const std::string lobby_id = g_lobby_id;
    REQUIRE(g_create_result == EOS_EResult::EOS_Success);
    const std::string owner_id = host.settings.product_user_id();

    lobby_fixture client;
    const std::string client_id = client.settings.product_user_id();
    REQUIRE(client_id != owner_id);
    make_known_peer(client, owner_id);
    make_known_peer(host, client_id);

    lobby_fault_transport faults;
    REQUIRE(faults.attach(host));
    REQUIRE(faults.attach(client));

    g_member_status_count = 0;
    const EOS_NotificationId note =
        host.lobby.add_notify_lobby_member_status_received(0, on_member_status);
    REQUIRE(note != EOS_INVALID_NOTIFICATIONID);

    EOS_Lobby_JoinLobbyByIdOptions join = {};
    join.ApiVersion = EOS_LOBBY_JOINLOBBYBYID_API_LATEST;
    join.LobbyId = lobby_id.c_str();
    join.LocalUserId = client.me();
    client.lobby.join_lobby_by_id(&join, 0, on_join_by_id_result);
    REQUIRE(client.lobby.pending_operation_count() == 1);

    const lobby_fault_transport::ticket probe_request = faults.next(
        message_type::lobby_join_probe_request, client_id, owner_id);
    REQUIRE(probe_request != 0);
    REQUIRE(faults.deliver(probe_request));
    const lobby_fault_transport::ticket probe_response = faults.next(
        message_type::lobby_join_probe_response, owner_id, client_id);
    REQUIRE(probe_response != 0);
    REQUIRE(faults.deliver(probe_response));

    const lobby_fault_transport::ticket first_request = faults.next(
        message_type::lobby_join_request, client_id, owner_id);
    REQUIRE(first_request != 0);
    const std::vector<u8> first_request_bytes = faults.serialized(first_request);
    REQUIRE_FALSE(first_request_bytes.empty());
    REQUIRE(faults.deliver(first_request));

    // The retry after 250 ms must be the same bytes.
    const lobby_fault_transport::ticket lost_response = faults.next(
        message_type::lobby_join_response, owner_id, client_id);
    REQUIRE(lost_response != 0);
    const std::vector<u8> lost_response_bytes = faults.serialized(lost_response);
    REQUIRE_FALSE(lost_response_bytes.empty());
    REQUIRE(faults.drop(lost_response));
    CHECK(faults.dropped_count() == 1);
    std::this_thread::sleep_for(std::chrono::milliseconds(275));
    client.callbacks.tick();
    CHECK(g_create_result == EOS_EResult::EOS_UnexpectedError);
    CHECK(client.lobby.pending_operation_count() == 1);

    const lobby_fault_transport::ticket retry_request = faults.next(
        message_type::lobby_join_request, client_id, owner_id);
    REQUIRE(retry_request != 0);
    CHECK(faults.serialized(retry_request) == first_request_bytes);
    REQUIRE(faults.deliver(retry_request));
    const lobby_fault_transport::ticket retry_response = faults.next(
        message_type::lobby_join_response, owner_id, client_id);
    REQUIRE(retry_response != 0);
    CHECK(faults.serialized(retry_response) == lost_response_bytes);
    REQUIRE(faults.deliver(retry_response));
    CHECK(g_create_result == EOS_EResult::EOS_UnexpectedError);
    complete_join_ack(host, client, faults);
    client.callbacks.tick();

    CHECK(g_create_result == EOS_EResult::EOS_Success);
    CHECK(g_lobby_id == lobby_id);
    CHECK(client.lobby.pending_operation_count() == 0);
    host.callbacks.tick();
    CHECK(g_member_status_count == 1);
    CHECK(g_member_status_lobby == lobby_id);
    CHECK(g_member_status_target == client.me());
    CHECK(g_member_status == EOS_ELobbyMemberStatus::EOS_LMS_JOINED);

    EOS_HLobbyDetails host_details = host.details_for(lobby_id);
    EOS_LobbyDetails_GetMemberCountOptions host_count = {};
    host_count.ApiVersion = EOS_LOBBYDETAILS_GETMEMBERCOUNT_API_LATEST;
    REQUIRE(host.lobby.details_member_count(host_details, &host_count) == 2);
    EOS_LobbyDetails_GetMemberByIndexOptions host_member = {};
    host_member.ApiVersion = EOS_LOBBYDETAILS_GETMEMBERBYINDEX_API_LATEST;
    host_member.MemberIndex = 0;
    CHECK(host.lobby.details_member_by_index(host_details, &host_member) == host.me());
    host_member.MemberIndex = 1;
    CHECK(host.lobby.details_member_by_index(host_details, &host_member) == client.me());
    host.lobby.details_release(host_details);

    EOS_HLobbyDetails details = client.details_for(lobby_id);
    EOS_LobbyDetails_GetMemberCountOptions count = {};
    count.ApiVersion = EOS_LOBBYDETAILS_GETMEMBERCOUNT_API_LATEST;
    CHECK(client.lobby.details_member_count(details, &count) == 2);
    client.lobby.details_release(details);
    host.lobby.remove_notify(note);
}

TEST_CASE("a host disappearing during an in-flight search leaves stale details unjoinable") {
    lobby_fixture fx;
    const std::string owner_id(32, '2');
    const std::string lobby_id = "stale-search-result";
    make_known_peer(fx, owner_id);

    EOS_Lobby_CreateLobbySearchOptions create = {};
    create.ApiVersion = EOS_LOBBY_CREATELOBBYSEARCH_API_LATEST;
    create.MaxResults = 10;
    EOS_HLobbySearch search = 0;
    REQUIRE(fx.lobby.create_lobby_search(&create, &search) == EOS_EResult::EOS_Success);
    EOS_LobbySearch_SetLobbyIdOptions by_id = {};
    by_id.ApiVersion = EOS_LOBBYSEARCH_SETLOBBYID_API_LATEST;
    by_id.LobbyId = lobby_id.c_str();
    REQUIRE(fx.lobby.search_set_lobby_id(search, &by_id) == EOS_EResult::EOS_Success);
    EOS_LobbySearch_FindOptions find = {};
    find.ApiVersion = EOS_LOBBYSEARCH_FIND_API_LATEST;
    find.LocalUserId = fx.me();
    fx.lobby.search_find(search, &find, 0, on_find);

    lobby_infos summary;
    summary.lobby_id = lobby_id;
    summary.revision = 1;
    summary.owner_id = owner_id;
    summary.permission_level =
        static_cast<i32>(EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED);
    summary.max_members = 4;
    summary.available_slots = 3;
    lobby_search_response response;
    response.search_id = "1";
    response.lobbies.push_back(summary);
    inject_message(fx, message_type::lobby_search_response, owner_id, response);

    // The host leaves before Find completes; the result can be read but not joined.
    net_envelope disconnected;
    disconnected.type_tag = static_cast<u16>(message_type::peer_disconnected);
    disconnected.source_id = owner_id;
    REQUIRE(fx.lobby.on_network_message(disconnected));
    REQUIRE(fx.connect.on_network_message(disconnected));
    fx.callbacks.tick();
    REQUIRE(g_find_result == EOS_EResult::EOS_Success);
    REQUIRE(fx.lobby.search_result_count(search) == 1);

    EOS_LobbySearch_CopySearchResultByIndexOptions copy = {};
    copy.ApiVersion = EOS_LOBBYSEARCH_COPYSEARCHRESULTBYINDEX_API_LATEST;
    EOS_HLobbyDetails stale = 0;
    REQUIRE(fx.lobby.search_copy_result(search, &copy, &stale) == EOS_EResult::EOS_Success);
    EOS_Lobby_JoinLobbyOptions join = {};
    join.ApiVersion = EOS_LOBBY_JOINLOBBY_API_LATEST;
    join.LobbyDetailsHandle = stale;
    join.LocalUserId = fx.me();
    fx.lobby.join_lobby(&join, 0, on_join_result);
    CHECK(g_create_result == EOS_EResult::EOS_UnexpectedError);
    fx.callbacks.tick();
    CHECK(g_create_result == EOS_EResult::EOS_Lobby_NotOwner);
    CHECK(g_lobby_id == lobby_id);
    CHECK(fx.lobby.pending_operation_count() == 0);

    fx.lobby.details_release(stale);
    fx.lobby.search_release(search);
}

TEST_CASE("a host destroyed during an in-flight search stays connected and rejects the stale join") {
    lobby_fixture host;
    const std::string lobby_id = host.host(
        "destroy-during-search", 4,
        EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED);
    REQUIRE(g_create_result == EOS_EResult::EOS_Success);
    const std::string owner_id = host.settings.product_user_id();

    lobby_fixture client;
    const std::string client_id = client.settings.product_user_id();
    REQUIRE(client_id != owner_id);
    make_known_peer(client, owner_id);
    make_known_peer(host, client_id);

    lobby_fault_transport faults;
    REQUIRE(faults.attach(host));
    REQUIRE(faults.attach(client));

    EOS_Lobby_CreateLobbySearchOptions create = {};
    create.ApiVersion = EOS_LOBBY_CREATELOBBYSEARCH_API_LATEST;
    create.MaxResults = 10;
    EOS_HLobbySearch search = 0;
    REQUIRE(client.lobby.create_lobby_search(&create, &search) == EOS_EResult::EOS_Success);
    EOS_LobbySearch_SetLobbyIdOptions by_id = {};
    by_id.ApiVersion = EOS_LOBBYSEARCH_SETLOBBYID_API_LATEST;
    by_id.LobbyId = lobby_id.c_str();
    REQUIRE(client.lobby.search_set_lobby_id(search, &by_id) == EOS_EResult::EOS_Success);
    EOS_LobbySearch_FindOptions find = {};
    find.ApiVersion = EOS_LOBBYSEARCH_FIND_API_LATEST;
    find.LocalUserId = client.me();
    client.lobby.search_find(search, &find, 0, on_find);
    CHECK(g_find_callback_count == 0);

    // The answer is already under way when the owner destroys the lobby.
    const lobby_fault_transport::ticket search_request = faults.next(
        message_type::lobby_search, client_id, owner_id);
    REQUIRE(search_request != 0);
    REQUIRE(faults.deliver(search_request));
    const lobby_fault_transport::ticket held_search_response = faults.next(
        message_type::lobby_search_response, owner_id, client_id);
    REQUIRE(held_search_response != 0);
    REQUIRE(faults.delay(held_search_response, 1));
    CHECK_FALSE(faults.deliver(held_search_response));
    CHECK(g_find_callback_count == 0);

    g_simple_result = EOS_EResult::EOS_UnexpectedError;
    g_simple_callback_count = 0;
    EOS_Lobby_DestroyLobbyOptions destroy = {};
    destroy.ApiVersion = EOS_LOBBY_DESTROYLOBBY_API_LATEST;
    destroy.LocalUserId = host.me();
    destroy.LobbyId = lobby_id.c_str();
    host.lobby.destroy_lobby(&destroy, 0, on_simple);
    CHECK(g_simple_callback_count == 0);
    host.callbacks.tick();
    REQUIRE(g_simple_callback_count == 1);
    REQUIRE(g_simple_result == EOS_EResult::EOS_Success);

    faults.advance();
    REQUIRE(faults.deliver(held_search_response));
    client.callbacks.tick();
    REQUIRE(g_find_callback_count == 1);
    REQUIRE(g_find_result == EOS_EResult::EOS_Success);
    REQUIRE(client.lobby.search_result_count(search) == 1);

    EOS_LobbySearch_CopySearchResultByIndexOptions copy = {};
    copy.ApiVersion = EOS_LOBBYSEARCH_COPYSEARCHRESULTBYINDEX_API_LATEST;
    EOS_HLobbyDetails stale = 0;
    REQUIRE(client.lobby.search_copy_result(search, &copy, &stale) ==
            EOS_EResult::EOS_Success);
    EOS_Lobby_JoinLobbyOptions join = {};
    join.ApiVersion = EOS_LOBBY_JOINLOBBY_API_LATEST;
    join.LobbyDetailsHandle = stale;
    join.LocalUserId = client.me();
    g_create_result = EOS_EResult::EOS_UnexpectedError;
    g_lobby_id.clear();
    client.lobby.join_lobby(&join, 0, on_join_result);
    CHECK(g_create_result == EOS_EResult::EOS_UnexpectedError);

    const lobby_fault_transport::ticket stale_join_request = faults.next(
        message_type::lobby_join_request, client_id, owner_id);
    REQUIRE(stale_join_request != 0);
    const lobby_fault_transport::ticket duplicate_join_request =
        faults.duplicate(stale_join_request);
    REQUIRE(duplicate_join_request != 0);
    REQUIRE(faults.deliver(stale_join_request));
    REQUIRE(faults.deliver(duplicate_join_request));
    CHECK(host.lobby.response_cache_entry_count() == 1);

    const lobby_fault_transport::ticket rejected_join_response = faults.next(
        message_type::lobby_join_response, owner_id, client_id);
    REQUIRE(rejected_join_response != 0);
    REQUIRE(faults.deliver(rejected_join_response));
    const lobby_fault_transport::ticket duplicate_rejection = faults.next(
        message_type::lobby_join_response, owner_id, client_id);
    REQUIRE(duplicate_rejection != 0);
    REQUIRE(faults.deliver(duplicate_rejection));
    CHECK(g_create_result == EOS_EResult::EOS_UnexpectedError);
    client.callbacks.tick();
    CHECK(g_create_result == EOS_EResult::EOS_NotFound);
    CHECK(g_lobby_id == lobby_id);
    CHECK(client.lobby.pending_operation_count() == 0);

    EOS_Lobby_CopyLobbyDetailsHandleOptions verify_missing = {};
    verify_missing.ApiVersion = EOS_LOBBY_COPYLOBBYDETAILSHANDLE_API_LATEST;
    verify_missing.LobbyId = lobby_id.c_str();
    verify_missing.LocalUserId = client.me();
    EOS_HLobbyDetails missing = reinterpret_cast<EOS_HLobbyDetails>(1);
    CHECK(client.lobby.copy_lobby_details_handle(&verify_missing, &missing) ==
          EOS_EResult::EOS_NotFound);
    CHECK(missing == 0);
    CHECK(faults.delivered_count() == 6);
    CHECK(faults.pending_count() == 0);

    client.lobby.details_release(stale);
    client.lobby.search_release(search);
}

TEST_CASE("an equal-revision details response cannot switch the searched authority") {
    lobby_fixture host;
    lobby_fixture successor;
    lobby_fixture client;
    lobby_fault_transport faults;
    const std::string owner_id = host.settings.product_user_id();
    const std::string successor_id = successor.settings.product_user_id();
    const std::string client_id = client.settings.product_user_id();
    const std::string lobby_id =
        create_joinable_lobby(host, "equal-revision-details-owner");
    make_known_peer(host, client_id);
    make_known_peer(client, owner_id);
    REQUIRE(faults.attach(host));
    REQUIRE(faults.attach(client));

    EOS_Lobby_CreateLobbySearchOptions create = {};
    create.ApiVersion = EOS_LOBBY_CREATELOBBYSEARCH_API_LATEST;
    create.MaxResults = 1;
    EOS_HLobbySearch search = 0;
    REQUIRE(client.lobby.create_lobby_search(&create, &search) ==
            EOS_EResult::EOS_Success);
    EOS_LobbySearch_SetLobbyIdOptions exact = {};
    exact.ApiVersion = EOS_LOBBYSEARCH_SETLOBBYID_API_LATEST;
    exact.LobbyId = lobby_id.c_str();
    REQUIRE(client.lobby.search_set_lobby_id(search, &exact) ==
            EOS_EResult::EOS_Success);
    EOS_LobbySearch_FindOptions find = {};
    find.ApiVersion = EOS_LOBBYSEARCH_FIND_API_LATEST;
    find.LocalUserId = client.me();
    client.lobby.search_find(search, &find, 0, on_find);
    const lobby_fault_transport::ticket search_request = faults.next(
        message_type::lobby_search, client_id, owner_id);
    REQUIRE(search_request != 0);
    REQUIRE(faults.deliver(search_request));
    const lobby_fault_transport::ticket search_response = faults.next(
        message_type::lobby_search_response, owner_id, client_id);
    REQUIRE(search_response != 0);
    REQUIRE(faults.deliver(search_response));
    client.callbacks.tick();
    REQUIRE(g_find_result == EOS_EResult::EOS_Success);
    REQUIRE(client.lobby.search_result_count(search) == 1);

    EOS_LobbySearch_CopySearchResultByIndexOptions copy = {};
    copy.ApiVersion = EOS_LOBBYSEARCH_COPYSEARCHRESULTBYINDEX_API_LATEST;
    EOS_HLobbyDetails details = 0;
    REQUIRE(client.lobby.search_copy_result(search, &copy, &details) ==
            EOS_EResult::EOS_Success);
    make_known_peer(client, successor_id);
    EOS_Lobby_JoinLobbyOptions join = {};
    join.ApiVersion = EOS_LOBBY_JOINLOBBY_API_LATEST;
    join.LobbyDetailsHandle = details;
    join.LocalUserId = client.me();
    g_create_result = EOS_EResult::EOS_UnexpectedError;
    g_lobby_id.clear();
    client.lobby.join_lobby(&join, 0, on_join_result);
    const lobby_fault_transport::ticket join_request = faults.next(
        message_type::lobby_join_request, client_id, owner_id);
    REQUIRE(join_request != 0);
    REQUIRE(faults.deliver(join_request));
    const lobby_fault_transport::ticket real_response = faults.next(
        message_type::lobby_join_response, owner_id, client_id);
    REQUIRE(real_response != 0);

    lobby_join_response forged =
        decode_lobby_join_response_ticket(faults, real_response);
    REQUIRE(forged.reason == static_cast<i32>(EOS_EResult::EOS_Success));
    REQUIRE(forged.has_infos);
    REQUIRE(forged.infos.revision > 1);
    --forged.infos.revision;
    forged.infos.owner_id = successor_id;
    for (std::size_t i = 0; i < forged.infos.members.size(); ++i) {
        forged.infos.members[i].revision =
            std::min(forged.infos.members[i].revision, forged.infos.revision);
    }
    lobby_member successor_member;
    successor_member.user_id = successor_id;
    successor_member.revision = forged.infos.revision;
    forged.infos.members.push_back(successor_member);
    forged.infos.available_slots =
        forged.infos.max_members - static_cast<u32>(forged.infos.members.size());
    inject_message(client, message_type::lobby_join_response, owner_id, forged);
    client.callbacks.tick();
    CHECK(g_create_result == EOS_EResult::EOS_UnexpectedError);
    CHECK(client.lobby.pending_operation_count() == 1);

    REQUIRE(faults.deliver(real_response));
    complete_join_ack(host, client, faults);
    client.callbacks.tick();
    CHECK(g_create_result == EOS_EResult::EOS_Success);
    CHECK(g_lobby_id == lobby_id);

    client.lobby.details_release(details);
    client.lobby.search_release(search);
}

TEST_CASE("a joined client disconnect removes it and reports DISCONNECTED") {
    lobby_fixture host;
    lobby_fixture client;
    lobby_fault_transport faults;
    const std::string owner_id = host.settings.product_user_id();
    const std::string client_id = client.settings.product_user_id();
    const EOS_NotificationId note =
        host.lobby.add_notify_lobby_member_status_received(0, on_member_status);
    REQUIRE(note != EOS_INVALID_NOTIFICATIONID);

    const std::string lobby_id = join_over_fault_transport(
        host, client, faults, "disconnect-member", true);
    REQUIRE(g_member_status_count == 1);
    REQUIRE(g_member_status == EOS_ELobbyMemberStatus::EOS_LMS_JOINED);
    g_member_status_count = 0;

    lobby_search held;
    held.search_id = "held-before-disconnect";
    byte_writer held_writer;
    serialize(held_writer, held);
    net_envelope held_envelope;
    held_envelope.type_tag = static_cast<u16>(message_type::lobby_search);
    held_envelope.source_id = owner_id;
    held_envelope.dest_id = client_id;
    held_envelope.game_id = host.settings.product_id();
    held_envelope.payload = held_writer.data();
    REQUIRE(host.network.send(held_envelope));
    const lobby_fault_transport::ticket held_ticket = faults.next(
        message_type::lobby_search, owner_id, client_id);
    REQUIRE(held_ticket != 0);
    const std::size_t dropped_before = faults.dropped_count();

    REQUIRE(faults.disconnect_link(host, client));
    CHECK(faults.dropped_count() == dropped_before + 1);
    CHECK_FALSE(faults.deliver(held_ticket));
    host.callbacks.tick();
    client.callbacks.tick();

    CHECK(g_member_status_count == 1);
    CHECK(g_member_status_lobby == lobby_id);
    CHECK(g_member_status_target == client.me());
    CHECK(g_member_status == EOS_ELobbyMemberStatus::EOS_LMS_DISCONNECTED);
    EOS_HLobbyDetails details = host.details_for(lobby_id);
    EOS_LobbyDetails_GetMemberCountOptions count = {};
    count.ApiVersion = EOS_LOBBYDETAILS_GETMEMBERCOUNT_API_LATEST;
    CHECK(host.lobby.details_member_count(details, &count) == 1);
    host.lobby.details_release(details);

    // The link cut is persistent in both directions, not only a one-shot lifecycle injection.
    CHECK_FALSE(host.network.send(held_envelope));
    held_envelope.source_id = client_id;
    held_envelope.dest_id = owner_id;
    CHECK_FALSE(client.network.send(held_envelope));
    CHECK(faults.pending_count() == 0);
    host.lobby.remove_notify(note);
}

TEST_CASE("a migration-disabled host disconnect closes and erases the lobby") {
    lobby_fixture host;
    lobby_fixture client;
    lobby_fault_transport faults;
    const std::string owner_id = host.settings.product_user_id();
    const std::string client_id = client.settings.product_user_id();
    const EOS_NotificationId note =
        client.lobby.add_notify_lobby_member_status_received(0, on_member_status);
    REQUIRE(note != EOS_INVALID_NOTIFICATIONID);

    const std::string lobby_id = join_over_fault_transport(
        host, client, faults, "migration-disabled-disconnect", false);
    g_member_status_count = 0;
    REQUIRE(faults.disconnect_link(host, client));
    host.callbacks.tick();
    client.callbacks.tick();

    CHECK(g_member_status_count == 1);
    CHECK(g_member_status_lobby == lobby_id);
    CHECK(g_member_status_target == id_registry::instance().get_product_user_id(owner_id));
    CHECK(g_member_status == EOS_ELobbyMemberStatus::EOS_LMS_CLOSED);
    EOS_Lobby_CopyLobbyDetailsHandleOptions copy = {};
    copy.ApiVersion = EOS_LOBBY_COPYLOBBYDETAILSHANDLE_API_LATEST;
    copy.LobbyId = lobby_id.c_str();
    copy.LocalUserId = client.me();
    EOS_HLobbyDetails details = 0;
    CHECK(client.lobby.copy_lobby_details_handle(&copy, &details) == EOS_EResult::EOS_NotFound);
    CHECK(details == 0);

    lobby_search after_disconnect;
    after_disconnect.search_id = "cannot-cross-dead-link";
    byte_writer writer;
    serialize(writer, after_disconnect);
    net_envelope envelope;
    envelope.type_tag = static_cast<u16>(message_type::lobby_search);
    envelope.source_id = owner_id;
    envelope.dest_id = client_id;
    envelope.game_id = host.settings.product_id();
    envelope.payload = writer.data();
    CHECK_FALSE(host.network.send(envelope));
    envelope.source_id = client_id;
    envelope.dest_id = owner_id;
    CHECK_FALSE(client.network.send(envelope));
    CHECK(faults.pending_count() == 0);
    client.lobby.remove_notify(note);
}

TEST_CASE("last-slot competing joins admit one member and surface lobby full") {
    lobby_fixture host;
    lobby_fixture winner;
    lobby_fixture loser;

    const std::string owner_id = host.settings.product_user_id();
    const std::string winner_id = winner.settings.product_user_id();
    const std::string loser_id = loser.settings.product_user_id();
    REQUIRE(owner_id != winner_id);
    REQUIRE(owner_id != loser_id);
    REQUIRE(winner_id != loser_id);

    EOS_Lobby_CreateLobbyOptions create = {};
    create.ApiVersion = EOS_LOBBY_CREATELOBBY_API_LATEST;
    create.LocalUserId = host.me();
    create.MaxLobbyMembers = 2;
    create.PermissionLevel = EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED;
    create.BucketId = "last-slot";
    create.bAllowInvites = EOS_TRUE;
    create.bEnableJoinById = EOS_TRUE;
    host.lobby.create_lobby(&create, 0, on_create);
    host.callbacks.tick();
    REQUIRE(g_create_result == EOS_EResult::EOS_Success);
    const std::string lobby_id = g_lobby_id;

    make_known_peer(host, winner_id);
    make_known_peer(host, loser_id);
    make_known_peer(winner, owner_id);
    make_known_peer(loser, owner_id);

    lobby_fault_transport faults;
    REQUIRE(faults.attach(host));
    REQUIRE(faults.attach(winner));
    REQUIRE(faults.attach(loser));

    g_member_status_count = 0;
    const EOS_NotificationId note =
        host.lobby.add_notify_lobby_member_status_received(0, on_member_status);
    REQUIRE(note != EOS_INVALID_NOTIFICATIONID);

    join_by_id_capture winner_result;
    join_by_id_capture loser_result;
    EOS_Lobby_JoinLobbyByIdOptions winner_join = {};
    winner_join.ApiVersion = EOS_LOBBY_JOINLOBBYBYID_API_LATEST;
    winner_join.LobbyId = lobby_id.c_str();
    winner_join.LocalUserId = winner.me();
    winner.lobby.join_lobby_by_id(&winner_join, &winner_result, on_join_by_id_capture);
    EOS_Lobby_JoinLobbyByIdOptions loser_join = winner_join;
    loser_join.LocalUserId = loser.me();
    loser.lobby.join_lobby_by_id(&loser_join, &loser_result, on_join_by_id_capture);
    REQUIRE(winner.lobby.pending_operation_count() == 1);
    REQUIRE(loser.lobby.pending_operation_count() == 1);

    const lobby_fault_transport::ticket winner_probe_request = faults.next(
        message_type::lobby_join_probe_request, winner_id, owner_id);
    const lobby_fault_transport::ticket loser_probe_request = faults.next(
        message_type::lobby_join_probe_request, loser_id, owner_id);
    REQUIRE(winner_probe_request != 0);
    REQUIRE(loser_probe_request != 0);

    // Both probes observe the one remaining slot before either client commits its join.
    REQUIRE(faults.deliver(winner_probe_request));
    REQUIRE(faults.deliver(loser_probe_request));
    const lobby_fault_transport::ticket winner_probe_response = faults.next(
        message_type::lobby_join_probe_response, owner_id, winner_id);
    const lobby_fault_transport::ticket loser_probe_response = faults.next(
        message_type::lobby_join_probe_response, owner_id, loser_id);
    REQUIRE(winner_probe_response != 0);
    REQUIRE(loser_probe_response != 0);
    REQUIRE(faults.deliver(winner_probe_response));
    REQUIRE(faults.deliver(loser_probe_response));

    const lobby_fault_transport::ticket winner_join_request = faults.next(
        message_type::lobby_join_request, winner_id, owner_id);
    const lobby_fault_transport::ticket loser_join_request = faults.next(
        message_type::lobby_join_request, loser_id, owner_id);
    REQUIRE(winner_join_request != 0);
    REQUIRE(loser_join_request != 0);

    REQUIRE(faults.deliver(winner_join_request));
    REQUIRE(faults.deliver(loser_join_request));
    const lobby_fault_transport::ticket winner_join_response = faults.next(
        message_type::lobby_join_response, owner_id, winner_id);
    const lobby_fault_transport::ticket loser_join_response = faults.next(
        message_type::lobby_join_response, owner_id, loser_id);
    REQUIRE(winner_join_response != 0);
    REQUIRE(loser_join_response != 0);
    REQUIRE(faults.deliver(loser_join_response));
    REQUIRE(faults.deliver(winner_join_response));
    complete_join_ack(host, winner, faults);

    winner.callbacks.tick();
    loser.callbacks.tick();
    host.callbacks.tick();

    CHECK(winner_result.callback_count == 1);
    CHECK(winner_result.result == EOS_EResult::EOS_Success);
    CHECK(winner_result.lobby_id == lobby_id);
    CHECK(loser_result.callback_count == 1);
    CHECK(loser_result.result == EOS_EResult::EOS_Lobby_TooManyPlayers);
    CHECK(loser_result.lobby_id == lobby_id);
    CHECK(g_member_status_count == 1);
    CHECK(g_member_status_target == winner.me());
    CHECK(g_member_status == EOS_ELobbyMemberStatus::EOS_LMS_JOINED);

    EOS_HLobbyDetails details = host.details_for(lobby_id);
    EOS_LobbyDetails_GetMemberCountOptions count = {};
    count.ApiVersion = EOS_LOBBYDETAILS_GETMEMBERCOUNT_API_LATEST;
    REQUIRE(host.lobby.details_member_count(details, &count) == 2);
    EOS_LobbyDetails_GetMemberByIndexOptions member = {};
    member.ApiVersion = EOS_LOBBYDETAILS_GETMEMBERBYINDEX_API_LATEST;
    member.MemberIndex = 0;
    CHECK(host.lobby.details_member_by_index(details, &member) == host.me());
    member.MemberIndex = 1;
    CHECK(host.lobby.details_member_by_index(details, &member) == winner.me());
    host.lobby.details_release(details);
    host.lobby.remove_notify(note);

    CHECK(host.lobby.pending_operation_count() == 0);
    CHECK(winner.lobby.pending_operation_count() == 0);
    CHECK(loser.lobby.pending_operation_count() == 0);

    // The placeholder has to go, or the next attempt would answer AlreadyPending.
    join_by_id_capture retry_result;
    loser.lobby.join_lobby_by_id(&loser_join, &retry_result, on_join_by_id_capture);
    CHECK(retry_result.callback_count == 0);
    REQUIRE(loser.lobby.pending_operation_count() == 1);
    const lobby_fault_transport::ticket retry_probe_request = faults.next(
        message_type::lobby_join_probe_request, loser_id, owner_id);
    REQUIRE(retry_probe_request != 0);
    REQUIRE(faults.deliver(retry_probe_request));
    const lobby_fault_transport::ticket retry_probe_response = faults.next(
        message_type::lobby_join_probe_response, owner_id, loser_id);
    REQUIRE(retry_probe_response != 0);
    REQUIRE(faults.deliver(retry_probe_response));
    loser.callbacks.tick();
    CHECK(retry_result.callback_count == 1);
    CHECK(retry_result.result == EOS_EResult::EOS_Lobby_TooManyPlayers);
    CHECK(retry_result.lobby_id == lobby_id);
    CHECK(loser.lobby.pending_operation_count() == 0);
    CHECK(faults.pending_count() == 0);
}

namespace {

EOS_HLobbyModification open_host_modification(lobby_fixture& fx, const std::string& lobby_id) {
    EOS_Lobby_UpdateLobbyModificationOptions open = {};
    open.ApiVersion = EOS_LOBBY_UPDATELOBBYMODIFICATION_API_LATEST;
    open.LobbyId = lobby_id.c_str();
    open.LocalUserId = fx.me();
    EOS_HLobbyModification modification = 0;
    REQUIRE(fx.lobby.update_lobby_modification(&open, &modification) ==
            EOS_EResult::EOS_Success);
    return modification;
}

void commit_host_modification(lobby_fixture& fx, EOS_HLobbyModification modification,
                              bool release_before_tick = false) {
    g_simple_result = EOS_EResult::EOS_UnexpectedError;
    g_simple_callback_count = 0;
    EOS_Lobby_UpdateLobbyOptions update = {};
    update.ApiVersion = EOS_LOBBY_UPDATELOBBY_API_LATEST;
    update.LobbyModificationHandle = modification;
    fx.lobby.update_lobby(&update, 0, on_update_lobby);
    CHECK(g_simple_callback_count == 0);
    if (release_before_tick) {
        fx.lobby.modification_release(modification);
        fx.lobby.modification_release(modification); // stale generation: harmless no-op
    }
    fx.callbacks.tick();
    REQUIRE(g_simple_callback_count == 1);
    REQUIRE(g_simple_result == EOS_EResult::EOS_Success);
    if (!release_before_tick) {
        fx.lobby.modification_release(modification);
    }
}

u32 find_attribute_count(lobby_fixture& fx, const EOS_Lobby_AttributeData& wanted,
                         EOS_EComparisonOp comparison) {
    EOS_Lobby_CreateLobbySearchOptions create = {};
    create.ApiVersion = EOS_LOBBY_CREATELOBBYSEARCH_API_LATEST;
    create.MaxResults = 10;
    EOS_HLobbySearch search = 0;
    REQUIRE(fx.lobby.create_lobby_search(&create, &search) == EOS_EResult::EOS_Success);

    EOS_LobbySearch_SetParameterOptions parameter = {};
    parameter.ApiVersion = EOS_LOBBYSEARCH_SETPARAMETER_API_LATEST;
    parameter.Parameter = &wanted;
    parameter.ComparisonOp = comparison;
    REQUIRE(fx.lobby.search_set_parameter(search, &parameter) == EOS_EResult::EOS_Success);

    g_find_result = EOS_EResult::EOS_UnexpectedError;
    g_find_callback_count = 0;
    EOS_LobbySearch_FindOptions find = {};
    find.ApiVersion = EOS_LOBBYSEARCH_FIND_API_LATEST;
    find.LocalUserId = fx.me();
    fx.lobby.search_find(search, &find, 0, on_find);
    CHECK(g_find_callback_count == 0);
    fx.callbacks.tick();
    REQUIRE(g_find_callback_count == 1);
    REQUIRE(g_find_result == EOS_EResult::EOS_Success);
    const u32 count = fx.lobby.search_result_count(search);
    fx.lobby.search_release(search);
    return count;
}

u32 find_score(lobby_fixture& fx, i64 wanted, EOS_EComparisonOp comparison) {
    return find_attribute_count(fx, int64_attr("score", wanted), comparison);
}

EOS_Lobby_AttributeData double_attr(const char* key, f64 value) {
    EOS_Lobby_AttributeData data = {};
    data.ApiVersion = EOS_LOBBY_ATTRIBUTEDATA_API_LATEST;
    data.Key = key;
    data.ValueType = EOS_EAttributeType::EOS_AT_DOUBLE;
    data.Value.AsDouble = value;
    return data;
}

EOS_Lobby_AttributeData bool_attr(const char* key, bool value) {
    EOS_Lobby_AttributeData data = {};
    data.ApiVersion = EOS_LOBBY_ATTRIBUTEDATA_API_LATEST;
    data.Key = key;
    data.ValueType = EOS_EAttributeType::EOS_AT_BOOLEAN;
    data.Value.AsBool = value ? EOS_TRUE : EOS_FALSE;
    return data;
}

std::string host_with(lobby_fixture& fx, const std::vector<EOS_Lobby_AttributeData>& attributes) {
    const std::string lobby_id =
        fx.host("Coop", 4, EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED);
    EOS_HLobbyModification modification = open_host_modification(fx, lobby_id);
    for (const EOS_Lobby_AttributeData& attribute : attributes) {
        EOS_LobbyModification_AddAttributeOptions add = {};
        add.ApiVersion = EOS_LOBBYMODIFICATION_ADDATTRIBUTE_API_LATEST;
        add.Attribute = &attribute;
        add.Visibility = EOS_ELobbyAttributeVisibility::EOS_LAT_PUBLIC;
        REQUIRE(fx.lobby.modification_add_attribute(modification, &add) ==
                EOS_EResult::EOS_Success);
    }
    commit_host_modification(fx, modification);
    return lobby_id;
}

EOS_EResult set_operator(lobby_fixture& fx, const EOS_Lobby_AttributeData& wanted,
                         EOS_EComparisonOp comparison) {
    EOS_Lobby_CreateLobbySearchOptions create = {};
    create.ApiVersion = EOS_LOBBY_CREATELOBBYSEARCH_API_LATEST;
    create.MaxResults = 10;
    EOS_HLobbySearch search = 0;
    REQUIRE(fx.lobby.create_lobby_search(&create, &search) == EOS_EResult::EOS_Success);
    EOS_LobbySearch_SetParameterOptions parameter = {};
    parameter.ApiVersion = EOS_LOBBYSEARCH_SETPARAMETER_API_LATEST;
    parameter.Parameter = &wanted;
    parameter.ComparisonOp = comparison;
    const EOS_EResult result = fx.lobby.search_set_parameter(search, &parameter);
    fx.lobby.search_release(search);
    return result;
}

EOS_HLobbySearch start_distance_search(lobby_fixture& fx,
                                       const std::vector<EOS_Lobby_AttributeData>& wanted,
                                       u32 maximum) {
    EOS_Lobby_CreateLobbySearchOptions create = {};
    create.ApiVersion = EOS_LOBBY_CREATELOBBYSEARCH_API_LATEST;
    create.MaxResults = maximum;
    EOS_HLobbySearch search = 0;
    REQUIRE(fx.lobby.create_lobby_search(&create, &search) == EOS_EResult::EOS_Success);
    for (const EOS_Lobby_AttributeData& attribute : wanted) {
        EOS_LobbySearch_SetParameterOptions parameter = {};
        parameter.ApiVersion = EOS_LOBBYSEARCH_SETPARAMETER_API_LATEST;
        parameter.Parameter = &attribute;
        parameter.ComparisonOp = EOS_EComparisonOp::EOS_CO_DISTANCE;
        REQUIRE(fx.lobby.search_set_parameter(search, &parameter) == EOS_EResult::EOS_Success);
    }
    EOS_LobbySearch_FindOptions find = {};
    find.ApiVersion = EOS_LOBBYSEARCH_FIND_API_LATEST;
    find.LocalUserId = fx.me();
    fx.lobby.search_find(search, &find, 0, on_find);
    return search;
}

std::vector<std::string> finish_search(lobby_fixture& fx, EOS_HLobbySearch search) {
    fx.callbacks.tick();
    std::vector<std::string> ids;
    EOS_LobbySearch_GetSearchResultCountOptions count = {};
    count.ApiVersion = EOS_LOBBYSEARCH_GETSEARCHRESULTCOUNT_API_LATEST;
    for (u32 i = 0; i < fx.lobby.search_result_count(search, &count); ++i) {
        EOS_LobbySearch_CopySearchResultByIndexOptions pick = {};
        pick.ApiVersion = EOS_LOBBYSEARCH_COPYSEARCHRESULTBYINDEX_API_LATEST;
        pick.LobbyIndex = i;
        EOS_HLobbyDetails details = 0;
        REQUIRE(fx.lobby.search_copy_result(search, &pick, &details) == EOS_EResult::EOS_Success);
        EOS_LobbyDetails_Info* info = 0;
        REQUIRE(fx.lobby.details_copy_info(details, &info) == EOS_EResult::EOS_Success);
        ids.push_back(info->LobbyId);
        release_lobby_details_info(info);
        fx.lobby.details_release(details);
    }
    fx.lobby.search_release(search);
    return ids;
}

lobby_infos public_score_summary(const std::string& lobby_id, const std::string& owner_id,
                                 i64 score) {
    lobby_infos infos;
    infos.lobby_id = lobby_id;
    infos.revision = 1;
    infos.owner_id = owner_id;
    infos.bucket_id = "acceptance";
    infos.permission_level =
        static_cast<i32>(EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED);
    infos.max_members = 4;
    infos.available_slots = 3;
    session_attribute attribute;
    attribute.key = "score";
    attribute.value_type = static_cast<i32>(EOS_EAttributeType::EOS_AT_INT64);
    attribute.advertisement =
        static_cast<i32>(EOS_ELobbyAttributeVisibility::EOS_LAT_PUBLIC);
    attribute.as_int64 = score;
    infos.attributes.push_back(attribute);
    return infos;
}

} // namespace

namespace {

void add_host_lobby_attribute(lobby_fixture& fx, const std::string& lobby_id,
                              EOS_ELobbyAttributeVisibility visibility) {
    EOS_HLobbyModification modification = open_host_modification(fx, lobby_id);
    EOS_Lobby_AttributeData value = string_attr("stage", "two");
    EOS_LobbyModification_AddAttributeOptions add = {};
    add.ApiVersion = EOS_LOBBYMODIFICATION_ADDATTRIBUTE_API_LATEST;
    add.Attribute = &value;
    add.Visibility = visibility;
    REQUIRE(fx.lobby.modification_add_attribute(modification, &add) == EOS_EResult::EOS_Success);
    commit_host_modification(fx, modification);
}

} // namespace

TEST_CASE("a kept details handle follows a joined lobby's members and attributes") {
    lobby_fixture fx;
    const std::string lobby_id(32, 'b');
    const std::string owner_id(32, 'c');
    const std::string newcomer_id(32, 'd');
    lobby_infos infos = seed_joined_lobby(fx, lobby_id, owner_id);
    EOS_HLobbyDetails details = fx.details_for(lobby_id);
    EOS_LobbyDetails_GetMemberCountOptions members = {};
    members.ApiVersion = EOS_LOBBYDETAILS_GETMEMBERCOUNT_API_LATEST;
    REQUIRE(fx.lobby.details_member_count(details, &members) == 2);
    REQUIRE(fx.lobby.details_attribute_count(details) == 0);

    session_attribute ready;
    ready.key = "ready";
    ready.value_type = static_cast<i32>(EOS_EAttributeType::EOS_AT_BOOLEAN);
    ready.as_bool = true;
    infos.members[0].attributes.push_back(ready);
    session_attribute stage;
    stage.key = "stage";
    stage.value_type = static_cast<i32>(EOS_EAttributeType::EOS_AT_INT64);
    stage.as_int64 = 2;
    infos.attributes.push_back(stage);
    lobby_member newcomer;
    newcomer.user_id = newcomer_id;
    infos.members.push_back(newcomer);
    infos.available_slots = 1;
    inject_lobby_infos(fx, infos, owner_id);
    fx.callbacks.tick();

    REQUIRE(fx.lobby.details_member_count(details, &members) == 3);
    EOS_LobbyDetails_GetMemberByIndexOptions by_index = {};
    by_index.ApiVersion = EOS_LOBBYDETAILS_GETMEMBERBYINDEX_API_LATEST;
    by_index.MemberIndex = 2;
    CHECK(fx.lobby.details_member_by_index(details, &by_index) ==
          id_registry::instance().get_product_user_id(newcomer_id));

    EOS_LobbyDetails_CopyMemberInfoOptions member_info = {};
    member_info.ApiVersion = EOS_LOBBYDETAILS_COPYMEMBERINFO_API_LATEST;
    member_info.TargetUserId = id_registry::instance().get_product_user_id(newcomer_id);
    EOS_LobbyDetails_MemberInfo* member = 0;
    CHECK(fx.lobby.details_copy_member_info(details, &member_info, &member) ==
          EOS_EResult::EOS_Success);
    release_lobby_details_member_info(member);

    EOS_LobbyDetails_GetMemberAttributeCountOptions member_attributes = {};
    member_attributes.ApiVersion = EOS_LOBBYDETAILS_GETMEMBERATTRIBUTECOUNT_API_LATEST;
    member_attributes.TargetUserId = id_registry::instance().get_product_user_id(owner_id);
    CHECK(fx.lobby.details_member_attribute_count(details, &member_attributes) == 1);

    EOS_LobbyDetails_CopyAttributeByKeyOptions by_key = {};
    by_key.ApiVersion = EOS_LOBBYDETAILS_COPYATTRIBUTEBYKEY_API_LATEST;
    by_key.AttrKey = "stage";
    EOS_Lobby_Attribute* copied = 0;
    CHECK(fx.lobby.details_attribute_count(details) == 1);
    REQUIRE(fx.lobby.details_copy_attribute_by_key(details, &by_key, &copied) ==
            EOS_EResult::EOS_Success);
    CHECK(copied->Data->Value.AsInt64 == 2);
    release_lobby_attribute(copied);

    EOS_LobbyDetails_Info* info = 0;
    REQUIRE(fx.lobby.details_copy_info(details, &info) == EOS_EResult::EOS_Success);
    CHECK(info->AvailableSlots == 1);
    release_lobby_details_info(info);
    fx.lobby.details_release(details);
}

TEST_CASE("a kept details handle follows a promoted owner") {
    lobby_fixture host;
    lobby_fixture client;
    lobby_fault_transport faults;
    const std::string lobby_id =
        join_over_fault_transport(host, client, faults, "kept-details-owner");
    EOS_HLobbyDetails on_host = host.details_for(lobby_id);
    EOS_HLobbyDetails on_client = client.details_for(lobby_id);
    EOS_LobbyDetails_GetLobbyOwnerOptions owner = {};
    owner.ApiVersion = EOS_LOBBYDETAILS_GETLOBBYOWNER_API_LATEST;
    REQUIRE(host.lobby.details_get_lobby_owner(on_host, &owner) == host.me());
    REQUIRE(client.lobby.details_get_lobby_owner(on_client, &owner) == host.me());

    EOS_Lobby_PromoteMemberOptions promote = {};
    promote.ApiVersion = EOS_LOBBY_PROMOTEMEMBER_API_LATEST;
    promote.LobbyId = lobby_id.c_str();
    promote.LocalUserId = host.me();
    promote.TargetUserId = client.me();
    host.lobby.promote_member(&promote, 0, on_promote);
    const lobby_fault_transport::ticket handoff =
        faults.next(message_type::lobby_infos, host.settings.product_user_id(),
                    client.settings.product_user_id());
    REQUIRE(handoff != 0);
    REQUIRE(faults.deliver(handoff));
    host.callbacks.tick();
    client.callbacks.tick();

    CHECK(host.lobby.details_get_lobby_owner(on_host, &owner) == client.me());
    CHECK(client.lobby.details_get_lobby_owner(on_client, &owner) == client.me());
    host.lobby.details_release(on_host);
    client.lobby.details_release(on_client);
}

TEST_CASE("a kept details handle falls back to its copy once the lobby is destroyed") {
    lobby_fixture fx;
    const std::string lobby_id = create_joinable_lobby(fx, "kept-details-destroyed");
    EOS_HLobbyDetails details = fx.details_for(lobby_id);
    add_host_lobby_attribute(fx, lobby_id, EOS_ELobbyAttributeVisibility::EOS_LAT_PUBLIC);
    CHECK(fx.lobby.details_attribute_count(details) == 1);
    add_host_lobby_attribute(fx, lobby_id, EOS_ELobbyAttributeVisibility::EOS_LAT_PRIVATE);
    CHECK(fx.lobby.details_attribute_count(details) == 1);

    EOS_LobbyDetails_CopyAttributeByIndexOptions first = {};
    first.ApiVersion = EOS_LOBBYDETAILS_COPYATTRIBUTEBYINDEX_API_LATEST;
    EOS_Lobby_Attribute* copied = 0;
    REQUIRE(fx.lobby.details_copy_attribute_by_index(details, &first, &copied) ==
            EOS_EResult::EOS_Success);
    CHECK(copied->Visibility == EOS_ELobbyAttributeVisibility::EOS_LAT_PRIVATE);
    release_lobby_attribute(copied);

    EOS_Lobby_DestroyLobbyOptions destroy = {};
    destroy.ApiVersion = EOS_LOBBY_DESTROYLOBBY_API_LATEST;
    destroy.LobbyId = lobby_id.c_str();
    destroy.LocalUserId = fx.me();
    fx.lobby.destroy_lobby(&destroy, 0, on_simple);
    fx.callbacks.tick();
    REQUIRE(g_simple_result == EOS_EResult::EOS_Success);

    CHECK(fx.lobby.details_attribute_count(details) == 0);
    EOS_LobbyDetails_Info* info = 0;
    REQUIRE(fx.lobby.details_copy_info(details, &info) == EOS_EResult::EOS_Success);
    CHECK(std::string(info->LobbyId) == lobby_id);
    release_lobby_details_info(info);
    fx.lobby.details_release(details);
}

TEST_CASE("a kept details handle follows the local player's private attributes") {
    lobby_fixture fx;
    const std::string lobby_id = create_joinable_lobby(fx, "kept-details-private-member");
    EOS_HLobbyDetails details = fx.details_for(lobby_id);
    EOS_HLobbyModification modification = open_host_modification(fx, lobby_id);
    EOS_Lobby_AttributeData value = string_attr("token", "secret");
    EOS_LobbyModification_AddMemberAttributeOptions add = {};
    add.ApiVersion = EOS_LOBBYMODIFICATION_ADDMEMBERATTRIBUTE_API_LATEST;
    add.Attribute = &value;
    add.Visibility = EOS_ELobbyAttributeVisibility::EOS_LAT_PRIVATE;
    REQUIRE(fx.lobby.modification_add_member_attribute(modification, &add) ==
            EOS_EResult::EOS_Success);
    commit_host_modification(fx, modification);

    EOS_LobbyDetails_CopyMemberAttributeByKeyOptions copy = {};
    copy.ApiVersion = EOS_LOBBYDETAILS_COPYMEMBERATTRIBUTEBYKEY_API_LATEST;
    copy.TargetUserId = fx.me();
    copy.AttrKey = "token";
    EOS_Lobby_Attribute* copied = 0;
    REQUIRE(fx.lobby.details_copy_member_attribute_by_key(details, &copy, &copied) ==
            EOS_EResult::EOS_Success);
    CHECK(copied->Visibility == EOS_ELobbyAttributeVisibility::EOS_LAT_PRIVATE);
    release_lobby_attribute(copied);
    fx.lobby.details_release(details);
}

TEST_CASE("a kept details handle shows a rejoined lobby only once the join is complete") {
    lobby_fixture host;
    lobby_fixture client;
    lobby_fault_transport faults;
    const std::string owner_id = host.settings.product_user_id();
    const std::string client_id = client.settings.product_user_id();
    const std::string lobby_id =
        join_over_fault_transport(host, client, faults, "kept-details-rejoin");
    EOS_HLobbyDetails details = client.details_for(lobby_id);

    EOS_Lobby_LeaveLobbyOptions leave = {};
    leave.ApiVersion = EOS_LOBBY_LEAVELOBBY_API_LATEST;
    leave.LobbyId = lobby_id.c_str();
    leave.LocalUserId = client.me();
    client.lobby.leave_lobby(&leave, 0, on_leave);
    const lobby_fault_transport::ticket request =
        faults.next(message_type::lobby_leave, client_id, owner_id);
    REQUIRE(request != 0);
    REQUIRE(faults.deliver(request));
    const lobby_fault_transport::ticket response =
        faults.next(message_type::lobby_leave_response, owner_id, client_id);
    REQUIRE(response != 0);
    REQUIRE(faults.deliver(response));
    client.callbacks.tick();

    add_host_lobby_attribute(host, lobby_id, EOS_ELobbyAttributeVisibility::EOS_LAT_PUBLIC);
    join_by_id_capture joined;
    REQUIRE(begin_join_awaiting_ack(host, client, faults, lobby_id, joined) != 0);
    CHECK(client.lobby.details_attribute_count(details) == 0);
    complete_join_ack(host, client, faults);
    client.callbacks.tick();
    REQUIRE(joined.result == EOS_EResult::EOS_Success);
    CHECK(client.lobby.details_attribute_count(details) == 1);
    client.lobby.details_release(details);
}

TEST_CASE("an existing local details handle sees a committed owner member update") {
    lobby_fixture fx;
    const std::string lobby_id = fx.host(
        "live-local-details", 4, EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED);
    REQUIRE(g_create_result == EOS_EResult::EOS_Success);
    EOS_Lobby_AddNotifyLobbyUpdateReceivedOptions notify_options = {};
    notify_options.ApiVersion = EOS_LOBBY_ADDNOTIFYLOBBYUPDATERECEIVED_API_LATEST;
    const EOS_NotificationId note = fx.lobby.add_notify_lobby_update_received(
        &notify_options, 0, on_lobby_update);
    REQUIRE(note != EOS_INVALID_NOTIFICATIONID);
    g_lobby_update_count = 0;
    g_lobby_update_lobby.clear();

    // Risk of Rain 2 reads through this handle before the completion comes.
    EOS_HLobbyDetails details = fx.details_for(lobby_id);
    EOS_LobbyDetails_CopyMemberAttributeByKeyOptions copy = {};
    copy.ApiVersion = EOS_LOBBYDETAILS_COPYMEMBERATTRIBUTEBYKEY_API_LATEST;
    copy.TargetUserId = fx.me();
    copy.AttrKey = "player_count";
    EOS_Lobby_Attribute* copied = reinterpret_cast<EOS_Lobby_Attribute*>(1);
    CHECK(fx.lobby.details_copy_member_attribute_by_key(details, &copy, &copied) ==
          EOS_EResult::EOS_NotFound);
    CHECK(copied == 0);

    // A search result stays a snapshot even in the host's own process.
    EOS_Lobby_CreateLobbySearchOptions create_search = {};
    create_search.ApiVersion = EOS_LOBBY_CREATELOBBYSEARCH_API_LATEST;
    create_search.MaxResults = 1;
    EOS_HLobbySearch search = 0;
    REQUIRE(fx.lobby.create_lobby_search(&create_search, &search) == EOS_EResult::EOS_Success);
    EOS_LobbySearch_SetLobbyIdOptions exact = {};
    exact.ApiVersion = EOS_LOBBYSEARCH_SETLOBBYID_API_LATEST;
    exact.LobbyId = lobby_id.c_str();
    REQUIRE(fx.lobby.search_set_lobby_id(search, &exact) == EOS_EResult::EOS_Success);
    EOS_LobbySearch_FindOptions find = {};
    find.ApiVersion = EOS_LOBBYSEARCH_FIND_API_LATEST;
    find.LocalUserId = fx.me();
    g_find_result = EOS_EResult::EOS_UnexpectedError;
    g_find_callback_count = 0;
    fx.lobby.search_find(search, &find, 0, on_find);
    fx.callbacks.tick();
    REQUIRE(g_find_callback_count == 1);
    REQUIRE(g_find_result == EOS_EResult::EOS_Success);
    REQUIRE(fx.lobby.search_result_count(search) == 1);
    EOS_LobbySearch_CopySearchResultByIndexOptions copy_result = {};
    copy_result.ApiVersion = EOS_LOBBYSEARCH_COPYSEARCHRESULTBYINDEX_API_LATEST;
    EOS_HLobbyDetails search_details = 0;
    REQUIRE(fx.lobby.search_copy_result(search, &copy_result, &search_details) ==
            EOS_EResult::EOS_Success);

    EOS_HLobbyModification modification = open_host_modification(fx, lobby_id);
    EOS_LobbyModification_RemoveMemberAttributeOptions remove = {};
    remove.ApiVersion = EOS_LOBBYMODIFICATION_REMOVEMEMBERATTRIBUTE_API_LATEST;
    remove.Key = "player_count";
    REQUIRE(fx.lobby.modification_remove_member_attribute(modification, &remove) ==
            EOS_EResult::EOS_Success);
    EOS_Lobby_AttributeData value = string_attr("player_count", "1");
    EOS_LobbyModification_AddMemberAttributeOptions add = {};
    add.ApiVersion = EOS_LOBBYMODIFICATION_ADDMEMBERATTRIBUTE_API_LATEST;
    add.Attribute = &value;
    add.Visibility = EOS_ELobbyAttributeVisibility::EOS_LAT_PUBLIC;
    REQUIRE(fx.lobby.modification_add_member_attribute(modification, &add) ==
            EOS_EResult::EOS_Success);

    g_simple_result = EOS_EResult::EOS_UnexpectedError;
    g_simple_callback_count = 0;
    EOS_Lobby_UpdateLobbyOptions update = {};
    update.ApiVersion = EOS_LOBBY_UPDATELOBBY_API_LATEST;
    update.LobbyModificationHandle = modification;
    fx.lobby.update_lobby(&update, 0, on_update_lobby);
    fx.lobby.modification_release(modification);
    CHECK(g_simple_callback_count == 0);
    CHECK(g_lobby_update_count == 0);

    EOS_LobbyDetails_GetMemberAttributeCountOptions count = {};
    count.ApiVersion = EOS_LOBBYDETAILS_GETMEMBERATTRIBUTECOUNT_API_LATEST;
    count.TargetUserId = fx.me();
    CHECK(fx.lobby.details_member_attribute_count(details, &count) == 1);
    copied = 0;
    REQUIRE(fx.lobby.details_copy_member_attribute_by_key(details, &copy, &copied) ==
            EOS_EResult::EOS_Success);
    REQUIRE(copied != 0);
    CHECK(copied->Visibility == EOS_ELobbyAttributeVisibility::EOS_LAT_PUBLIC);
    CHECK(std::string(copied->Data->Value.AsUtf8) == "1");
    release_lobby_attribute(copied);

    EOS_LobbyDetails_CopyMemberAttributeByIndexOptions by_index = {};
    by_index.ApiVersion = EOS_LOBBYDETAILS_COPYMEMBERATTRIBUTEBYINDEX_API_LATEST;
    by_index.TargetUserId = fx.me();
    by_index.AttrIndex = 0;
    copied = 0;
    REQUIRE(fx.lobby.details_copy_member_attribute_by_index(details, &by_index, &copied) ==
            EOS_EResult::EOS_Success);
    REQUIRE(copied != 0);
    CHECK(std::string(copied->Data->Key) == "player_count");
    release_lobby_attribute(copied);

    copied = reinterpret_cast<EOS_Lobby_Attribute*>(1);
    CHECK(fx.lobby.details_copy_member_attribute_by_key(search_details, &copy, &copied) ==
          EOS_EResult::EOS_NotFound);
    CHECK(copied == 0);

    fx.callbacks.tick();
    REQUIRE(g_simple_callback_count == 1);
    CHECK(g_simple_result == EOS_EResult::EOS_Success);
    REQUIRE(g_lobby_update_count == 1);
    CHECK(g_lobby_update_lobby == lobby_id);

    // A rejected update still gets its asynchronous completion, but never reports a state change.
    EOS_HLobbyModification rejected = open_host_modification(fx, lobby_id);
    fx.lobby.modification_release(rejected);
    update.LobbyModificationHandle = rejected;
    g_simple_result = EOS_EResult::EOS_UnexpectedError;
    g_simple_callback_count = 0;
    fx.lobby.update_lobby(&update, 0, on_update_lobby);
    CHECK(g_simple_callback_count == 0);
    CHECK(g_lobby_update_count == 1);
    fx.callbacks.tick();
    REQUIRE(g_simple_callback_count == 1);
    CHECK(g_simple_result == EOS_EResult::EOS_InvalidParameters);
    CHECK(g_lobby_update_count == 1);

    fx.lobby.details_release(search_details);
    fx.lobby.search_release(search);
    fx.lobby.details_release(details);
    fx.lobby.remove_notify(note);
}

TEST_CASE("a kept details handle follows a lobby recreated under its id") {
    lobby_fixture fx;
    const std::string lobby_id = "same-id-live-details";
    create_joinable_lobby(fx, "live-details-first", lobby_id.c_str());
    EOS_HLobbyDetails kept = fx.details_for(lobby_id);

    EOS_LobbyModification_AddMemberAttributeOptions add = {};
    add.ApiVersion = EOS_LOBBYMODIFICATION_ADDMEMBERATTRIBUTE_API_LATEST;
    add.Visibility = EOS_ELobbyAttributeVisibility::EOS_LAT_PUBLIC;
    EOS_Lobby_AttributeData old_value = string_attr("player_count", "old-membership");
    add.Attribute = &old_value;
    EOS_HLobbyModification modification = open_host_modification(fx, lobby_id);
    REQUIRE(fx.lobby.modification_add_member_attribute(modification, &add) ==
            EOS_EResult::EOS_Success);
    commit_host_modification(fx, modification);

    EOS_LobbyDetails_CopyMemberAttributeByKeyOptions copy = {};
    copy.ApiVersion = EOS_LOBBYDETAILS_COPYMEMBERATTRIBUTEBYKEY_API_LATEST;
    copy.TargetUserId = fx.me();
    copy.AttrKey = "player_count";
    EOS_Lobby_Attribute* copied = 0;
    REQUIRE(fx.lobby.details_copy_member_attribute_by_key(kept, &copy, &copied) ==
            EOS_EResult::EOS_Success);
    CHECK(std::string(copied->Data->Value.AsUtf8) == "old-membership");
    release_lobby_attribute(copied);

    EOS_Lobby_DestroyLobbyOptions destroy = {};
    destroy.ApiVersion = EOS_LOBBY_DESTROYLOBBY_API_LATEST;
    destroy.LobbyId = lobby_id.c_str();
    destroy.LocalUserId = fx.me();
    g_simple_callback_count = 0;
    fx.lobby.destroy_lobby(&destroy, 0, on_simple);
    fx.callbacks.tick();
    REQUIRE(g_simple_callback_count == 1);
    REQUIRE(g_simple_result == EOS_EResult::EOS_Success);
    create_joinable_lobby(fx, "live-details-second", lobby_id.c_str());

    EOS_Lobby_AttributeData new_value = string_attr("player_count", "new-membership");
    add.Attribute = &new_value;
    modification = open_host_modification(fx, lobby_id);
    REQUIRE(fx.lobby.modification_add_member_attribute(modification, &add) ==
            EOS_EResult::EOS_Success);
    commit_host_modification(fx, modification);

    copied = 0;
    REQUIRE(fx.lobby.details_copy_member_attribute_by_key(kept, &copy, &copied) ==
            EOS_EResult::EOS_Success);
    CHECK(std::string(copied->Data->Value.AsUtf8) == "new-membership");
    release_lobby_attribute(copied);

    EOS_HLobbyDetails fresh = fx.details_for(lobby_id);
    copied = 0;
    REQUIRE(fx.lobby.details_copy_member_attribute_by_key(fresh, &copy, &copied) ==
            EOS_EResult::EOS_Success);
    CHECK(std::string(copied->Data->Value.AsUtf8) == "new-membership");
    release_lobby_attribute(copied);
    fx.lobby.details_release(fresh);
    fx.lobby.details_release(kept);
}

TEST_CASE("authoritative Lobby publication retries coalesce to the newest snapshot") {
    lobby_fixture host;
    lobby_fixture client;
    lobby_fault_transport faults;
    const std::string lobby_id =
        join_over_fault_transport(host, client, faults, "publication-coalesce");
    const std::string owner_id = host.settings.product_user_id();
    const std::string client_id = client.settings.product_user_id();
    faults.reject_next(message_type::lobby_infos, owner_id, client_id, 2);

    EOS_HLobbyModification first = open_host_modification(host, lobby_id);
    EOS_LobbyModification_SetBucketIdOptions bucket = {};
    bucket.ApiVersion = EOS_LOBBYMODIFICATION_SETBUCKETID_API_LATEST;
    bucket.BucketId = "publication-old";
    REQUIRE(host.lobby.modification_set_bucket_id(first, &bucket) ==
            EOS_EResult::EOS_Success);
    commit_host_modification(host, first);
    REQUIRE(host.lobby.pending_publication_count_for_test() == 1);
    const std::size_t first_bytes = host.lobby.pending_publication_bytes_for_test();
    REQUIRE(first_bytes != 0);

    EOS_HLobbyModification second = open_host_modification(host, lobby_id);
    bucket.BucketId = "publication-new";
    REQUIRE(host.lobby.modification_set_bucket_id(second, &bucket) ==
            EOS_EResult::EOS_Success);
    commit_host_modification(host, second);
    CHECK(faults.rejected_count() == 2);
    CHECK(host.lobby.pending_publication_count_for_test() == 1);
    CHECK(host.lobby.pending_publication_bytes_for_test() != 0);

    host.lobby.expire_publication_retries_for_test();
    host.callbacks.tick();
    CHECK(host.lobby.pending_publication_count_for_test() == 0);
    CHECK(host.lobby.pending_publication_bytes_for_test() == 0);
    const lobby_fault_transport::ticket retry = faults.next(
        message_type::lobby_infos, owner_id, client_id);
    REQUIRE(retry != 0);
    const lobby_infos newest = decode_lobby_infos_ticket(faults, retry);
    CHECK(newest.lobby_id == lobby_id);
    CHECK(newest.bucket_id == "publication-new");
    REQUIRE(faults.deliver(retry));

    EOS_HLobbyDetails details = client.details_for(lobby_id);
    EOS_LobbyDetails_Info* info = 0;
    REQUIRE(client.lobby.details_copy_info(details, &info) == EOS_EResult::EOS_Success);
    REQUIRE(info != 0);
    CHECK(std::string(info->BucketId) == "publication-new");
    release_lobby_details_info(info);
    client.lobby.details_release(details);
    CHECK(faults.pending_count() == 0);
}

TEST_CASE("a rejected Destroy publication survives host erasure and supersedes a snapshot") {
    lobby_fixture host;
    lobby_fixture client;
    lobby_fault_transport faults;
    const std::string lobby_id =
        join_over_fault_transport(host, client, faults, "publication-destroy");
    const std::string owner_id = host.settings.product_user_id();
    const std::string client_id = client.settings.product_user_id();

    faults.reject_next(message_type::lobby_infos, owner_id, client_id);
    EOS_HLobbyModification modification = open_host_modification(host, lobby_id);
    EOS_LobbyModification_SetBucketIdOptions bucket = {};
    bucket.ApiVersion = EOS_LOBBYMODIFICATION_SETBUCKETID_API_LATEST;
    bucket.BucketId = "publication-before-destroy";
    REQUIRE(host.lobby.modification_set_bucket_id(modification, &bucket) ==
            EOS_EResult::EOS_Success);
    commit_host_modification(host, modification);
    REQUIRE(host.lobby.pending_publication_count_for_test() == 1);

    faults.reject_next(message_type::lobby_destroy, owner_id, client_id);
    EOS_Lobby_DestroyLobbyOptions destroy = {};
    destroy.ApiVersion = EOS_LOBBY_DESTROYLOBBY_API_LATEST;
    destroy.LobbyId = lobby_id.c_str();
    destroy.LocalUserId = host.me();
    g_simple_result = EOS_EResult::EOS_UnexpectedError;
    g_simple_callback_count = 0;
    host.lobby.destroy_lobby(&destroy, 0, on_simple);
    host.callbacks.tick();
    REQUIRE(g_simple_callback_count == 1);
    REQUIRE(g_simple_result == EOS_EResult::EOS_Success);
    REQUIRE(host.lobby.pending_publication_count_for_test() == 1);

    host.lobby.expire_publication_retries_for_test();
    host.callbacks.tick();
    const lobby_fault_transport::ticket terminal = faults.next(
        message_type::lobby_destroy, owner_id, client_id);
    REQUIRE(terminal != 0);
    const lobby_destroy notice = decode_lobby_destroy_ticket(faults, terminal);
    CHECK(notice.lobby_id == lobby_id);
    CHECK(notice.reason == static_cast<i32>(EOS_ELobbyMemberStatus::EOS_LMS_CLOSED));
    CHECK(host.lobby.pending_publication_count_for_test() == 0);
    REQUIRE(faults.deliver(terminal));

    EOS_Lobby_CopyLobbyDetailsHandleOptions copy = {};
    copy.ApiVersion = EOS_LOBBY_COPYLOBBYDETAILSHANDLE_API_LATEST;
    copy.LobbyId = lobby_id.c_str();
    copy.LocalUserId = client.me();
    EOS_HLobbyDetails details = reinterpret_cast<EOS_HLobbyDetails>(1);
    CHECK(client.lobby.copy_lobby_details_handle(&copy, &details) ==
          EOS_EResult::EOS_NotFound);
    CHECK(details == 0);
    CHECK(faults.pending_count() == 0);
}

TEST_CASE("a rejected Kick terminal is retried to the removed member") {
    lobby_fixture host;
    lobby_fixture client;
    lobby_fault_transport faults;
    const std::string lobby_id =
        join_over_fault_transport(host, client, faults, "publication-kick");
    const std::string owner_id = host.settings.product_user_id();
    const std::string client_id = client.settings.product_user_id();
    faults.reject_next(message_type::lobby_destroy, owner_id, client_id);

    EOS_Lobby_KickMemberOptions kick = {};
    kick.ApiVersion = EOS_LOBBY_KICKMEMBER_API_LATEST;
    kick.LobbyId = lobby_id.c_str();
    kick.LocalUserId = host.me();
    kick.TargetUserId = client.me();
    g_simple_result = EOS_EResult::EOS_UnexpectedError;
    g_simple_callback_count = 0;
    host.lobby.kick_member(&kick, 0, on_kick);
    host.callbacks.tick();
    REQUIRE(g_simple_callback_count == 1);
    REQUIRE(g_simple_result == EOS_EResult::EOS_Success);
    REQUIRE(host.lobby.pending_publication_count_for_test() == 1);

    host.lobby.expire_publication_retries_for_test();
    host.callbacks.tick();
    const lobby_fault_transport::ticket terminal = faults.next(
        message_type::lobby_destroy, owner_id, client_id);
    REQUIRE(terminal != 0);
    const lobby_destroy notice = decode_lobby_destroy_ticket(faults, terminal);
    CHECK(notice.reason == static_cast<i32>(EOS_ELobbyMemberStatus::EOS_LMS_KICKED));
    REQUIRE(faults.deliver(terminal));
    CHECK(host.lobby.pending_publication_count_for_test() == 0);

    EOS_Lobby_CopyLobbyDetailsHandleOptions copy = {};
    copy.ApiVersion = EOS_LOBBY_COPYLOBBYDETAILSHANDLE_API_LATEST;
    copy.LobbyId = lobby_id.c_str();
    copy.LocalUserId = client.me();
    EOS_HLobbyDetails details = reinterpret_cast<EOS_HLobbyDetails>(1);
    CHECK(client.lobby.copy_lobby_details_handle(&copy, &details) ==
          EOS_EResult::EOS_NotFound);
    CHECK(details == 0);
}

TEST_CASE("a rejected host-leave handoff survives old-owner erasure") {
    lobby_fixture host;
    lobby_fixture client;
    lobby_fault_transport faults;
    const std::string lobby_id =
        join_over_fault_transport(host, client, faults, "publication-handoff", true);
    const std::string owner_id = host.settings.product_user_id();
    const std::string client_id = client.settings.product_user_id();
    faults.reject_next(message_type::lobby_infos, owner_id, client_id);

    EOS_Lobby_LeaveLobbyOptions leave = {};
    leave.ApiVersion = EOS_LOBBY_LEAVELOBBY_API_LATEST;
    leave.LobbyId = lobby_id.c_str();
    leave.LocalUserId = host.me();
    g_simple_result = EOS_EResult::EOS_UnexpectedError;
    g_simple_callback_count = 0;
    host.lobby.leave_lobby(&leave, 0, on_leave);
    host.callbacks.tick();
    REQUIRE(g_simple_callback_count == 1);
    REQUIRE(g_simple_result == EOS_EResult::EOS_Success);
    REQUIRE(host.lobby.pending_publication_count_for_test() == 1);

    host.lobby.expire_publication_retries_for_test();
    host.callbacks.tick();
    const lobby_fault_transport::ticket handoff = faults.next(
        message_type::lobby_infos, owner_id, client_id);
    REQUIRE(handoff != 0);
    const lobby_infos snapshot = decode_lobby_infos_ticket(faults, handoff);
    CHECK(snapshot.owner_id == client_id);
    REQUIRE(snapshot.members.size() == 1);
    CHECK(snapshot.members[0].user_id == client_id);
    REQUIRE(faults.deliver(handoff));
    CHECK(host.lobby.pending_publication_count_for_test() == 0);

    EOS_HLobbyDetails details = client.details_for(lobby_id);
    EOS_LobbyDetails_GetLobbyOwnerOptions owner = {};
    owner.ApiVersion = EOS_LOBBYDETAILS_GETLOBBYOWNER_API_LATEST;
    CHECK(client.lobby.details_get_lobby_owner(details, &owner) == client.me());
    client.lobby.details_release(details);
}

TEST_CASE("peer disconnect purges rejected publications before a reconnect generation") {
    lobby_fixture host;
    lobby_fixture client;
    lobby_fault_transport faults;
    const std::string lobby_id =
        join_over_fault_transport(host, client, faults, "publication-generation");
    const std::string owner_id = host.settings.product_user_id();
    const std::string client_id = client.settings.product_user_id();
    faults.reject_next(message_type::lobby_infos, owner_id, client_id);

    EOS_HLobbyModification modification = open_host_modification(host, lobby_id);
    EOS_LobbyModification_SetBucketIdOptions bucket = {};
    bucket.ApiVersion = EOS_LOBBYMODIFICATION_SETBUCKETID_API_LATEST;
    bucket.BucketId = "must-not-cross-reconnect";
    REQUIRE(host.lobby.modification_set_bucket_id(modification, &bucket) ==
            EOS_EResult::EOS_Success);
    commit_host_modification(host, modification);
    REQUIRE(host.lobby.pending_publication_count_for_test() == 1);
    REQUIRE(faults.disconnect_link(host, client));
    CHECK(host.lobby.pending_publication_count_for_test() == 0);
    CHECK(host.lobby.pending_publication_bytes_for_test() == 0);
    REQUIRE(faults.reconnect_link(host, client));
    host.lobby.expire_publication_retries_for_test();
    host.callbacks.tick();
    CHECK(faults.next(message_type::lobby_infos, owner_id, client_id) == 0);
}

TEST_CASE("promotion refuses a handoff that cannot fit the publication hard bounds") {
    lobby_fixture host;
    lobby_fixture client;
    lobby_fault_transport faults;
    const std::string lobby_id =
        join_over_fault_transport(host, client, faults, "publication-cap");
    host.lobby.set_publication_limits_for_test(0, 0, 0);

    EOS_Lobby_PromoteMemberOptions promote = {};
    promote.ApiVersion = EOS_LOBBY_PROMOTEMEMBER_API_LATEST;
    promote.LobbyId = lobby_id.c_str();
    promote.LocalUserId = host.me();
    promote.TargetUserId = client.me();
    g_simple_result = EOS_EResult::EOS_UnexpectedError;
    g_simple_callback_count = 0;
    host.lobby.promote_member(&promote, 0, on_promote);
    host.callbacks.tick();
    CHECK(g_simple_callback_count == 1);
    CHECK(g_simple_result == EOS_EResult::EOS_TooManyRequests);
    CHECK(host.lobby.pending_publication_count_for_test() == 0);

    EOS_HLobbyDetails details = host.details_for(lobby_id);
    EOS_LobbyDetails_GetLobbyOwnerOptions owner = {};
    owner.ApiVersion = EOS_LOBBYDETAILS_GETLOBBYOWNER_API_LATEST;
    CHECK(host.lobby.details_get_lobby_owner(details, &owner) == host.me());
    host.lobby.details_release(details);
}

TEST_CASE("serialized Lobby updates delivered newest-first never regress state or revision") {
    lobby_fixture host;
    lobby_fixture client;
    lobby_fault_transport faults;
    const std::string owner_id = host.settings.product_user_id();
    const std::string client_id = client.settings.product_user_id();
    const std::string lobby_id = join_over_fault_transport(
        host, client, faults, "serialized-stale-update", true);
    const EOS_NotificationId note =
        client.lobby.add_notify_lobby_update_received(0, on_lobby_update);
    REQUIRE(note != EOS_INVALID_NOTIFICATIONID);
    g_lobby_update_count = 0;
    g_lobby_update_lobby.clear();

    EOS_LobbyModification_AddAttributeOptions add = {};
    add.ApiVersion = EOS_LOBBYMODIFICATION_ADDATTRIBUTE_API_LATEST;
    add.Visibility = EOS_ELobbyAttributeVisibility::EOS_LAT_PUBLIC;
    EOS_HLobbyModification modification = open_host_modification(host, lobby_id);
    EOS_Lobby_AttributeData first_value = string_attr("map", "first-state");
    add.Attribute = &first_value;
    REQUIRE(host.lobby.modification_add_attribute(modification, &add) ==
            EOS_EResult::EOS_Success);
    commit_host_modification(host, modification);

    modification = open_host_modification(host, lobby_id);
    EOS_Lobby_AttributeData second_value = string_attr("map", "second-state");
    add.Attribute = &second_value;
    REQUIRE(host.lobby.modification_add_attribute(modification, &add) ==
            EOS_EResult::EOS_Success);
    commit_host_modification(host, modification);

    const std::vector<lobby_fault_transport::ticket> updates = faults.matching(
        message_type::lobby_infos, owner_id, client_id);
    REQUIRE(updates.size() == 2);
    const lobby_infos older = decode_lobby_infos_ticket(faults, updates[0]);
    const lobby_infos newer = decode_lobby_infos_ticket(faults, updates[1]);
    REQUIRE(newer.revision == older.revision + 1);
    const lobby_fault_transport::ticket duplicate_newer = faults.duplicate(updates[1]);
    REQUIRE(duplicate_newer != 0);

    REQUIRE(faults.deliver(updates[1]));
    client.callbacks.tick();
    REQUIRE(g_lobby_update_count == 1);
    REQUIRE(g_lobby_update_lobby == lobby_id);

    // A step back in the revision would show as a second notification here.
    REQUIRE(faults.deliver(updates[0]));
    client.callbacks.tick();
    CHECK(g_lobby_update_count == 1);
    REQUIRE(faults.deliver(duplicate_newer));
    client.callbacks.tick();
    CHECK(g_lobby_update_count == 1);

    EOS_HLobbyDetails details = client.details_for(lobby_id);
    EOS_LobbyDetails_CopyAttributeByKeyOptions copy = {};
    copy.ApiVersion = EOS_LOBBYDETAILS_COPYATTRIBUTEBYKEY_API_LATEST;
    copy.AttrKey = "map";
    EOS_Lobby_Attribute* attribute = 0;
    REQUIRE(client.lobby.details_copy_attribute_by_key(details, &copy, &attribute) ==
            EOS_EResult::EOS_Success);
    REQUIRE(attribute != 0);
    CHECK(std::string(attribute->Data->Value.AsUtf8) == "second-state");
    release_lobby_attribute(attribute);
    client.lobby.details_release(details);
    client.lobby.remove_notify(note);
    CHECK(faults.pending_count() == 0);
}

TEST_CASE("a serialized Lobby envelope with an unknown attribute type is rejected atomically") {
    lobby_fixture host;
    lobby_fixture client;
    lobby_fault_transport faults;
    const std::string owner_id = host.settings.product_user_id();
    const std::string client_id = client.settings.product_user_id();
    const std::string lobby_id = join_over_fault_transport(
        host, client, faults, "serialized-unknown-attribute", true);
    const EOS_NotificationId note =
        client.lobby.add_notify_lobby_update_received(0, on_lobby_update);
    REQUIRE(note != EOS_INVALID_NOTIFICATIONID);
    g_lobby_update_count = 0;

    EOS_HLobbyModification modification = open_host_modification(host, lobby_id);
    EOS_Lobby_AttributeData valid_value = string_attr("map", "valid-after-malformed");
    EOS_LobbyModification_AddAttributeOptions add = {};
    add.ApiVersion = EOS_LOBBYMODIFICATION_ADDATTRIBUTE_API_LATEST;
    add.Attribute = &valid_value;
    add.Visibility = EOS_ELobbyAttributeVisibility::EOS_LAT_PUBLIC;
    REQUIRE(host.lobby.modification_add_attribute(modification, &add) ==
            EOS_EResult::EOS_Success);
    commit_host_modification(host, modification);

    const lobby_fault_transport::ticket valid_ticket = faults.next(
        message_type::lobby_infos, owner_id, client_id);
    REQUIRE(valid_ticket != 0);
    lobby_infos malformed = decode_lobby_infos_ticket(faults, valid_ticket);
    REQUIRE(malformed.attributes.size() == 1);
    malformed.attributes[0].value_type = 99;
    malformed.attributes[0].as_string = "must-not-be-guessed";
    byte_writer malformed_payload;
    serialize(malformed_payload, malformed);
    net_envelope malformed_envelope;
    malformed_envelope.type_tag = static_cast<u16>(message_type::lobby_infos);
    malformed_envelope.source_id = owner_id;
    malformed_envelope.dest_id = client_id;
    malformed_envelope.game_id = host.settings.product_id();
    malformed_envelope.payload = malformed_payload.data();
    REQUIRE(host.network.send(malformed_envelope));

    const std::vector<lobby_fault_transport::ticket> updates = faults.matching(
        message_type::lobby_infos, owner_id, client_id);
    REQUIRE(updates.size() == 2);
    REQUIRE(updates[0] == valid_ticket);
    const lobby_fault_transport::ticket malformed_ticket = updates[1];
    REQUIRE(faults.deliver(malformed_ticket));
    client.callbacks.tick();
    CHECK(g_lobby_update_count == 0);

    EOS_HLobbyDetails details = client.details_for(lobby_id);
    CHECK(client.lobby.details_attribute_count(details) == 0);
    EOS_LobbyDetails_GetMemberCountOptions count = {};
    count.ApiVersion = EOS_LOBBYDETAILS_GETMEMBERCOUNT_API_LATEST;
    CHECK(client.lobby.details_member_count(details, &count) == 2);
    client.lobby.details_release(details);

    REQUIRE(faults.deliver(valid_ticket));
    client.callbacks.tick();
    CHECK(g_lobby_update_count == 1);
    CHECK(g_lobby_update_lobby == lobby_id);
    details = client.details_for(lobby_id);
    EOS_LobbyDetails_CopyAttributeByKeyOptions copy = {};
    copy.ApiVersion = EOS_LOBBYDETAILS_COPYATTRIBUTEBYKEY_API_LATEST;
    copy.AttrKey = "map";
    EOS_Lobby_Attribute* attribute = 0;
    REQUIRE(client.lobby.details_copy_attribute_by_key(details, &copy, &attribute) ==
            EOS_EResult::EOS_Success);
    REQUIRE(attribute != 0);
    CHECK(std::string(attribute->Data->Value.AsUtf8) == "valid-after-malformed");
    release_lobby_attribute(attribute);
    client.lobby.details_release(details);
    client.lobby.remove_notify(note);
    CHECK(faults.pending_count() == 0);
}

TEST_CASE("generated Lobby ids are valid and unique across consecutive creations") {
    lobby_fixture fx;
    const std::string first = fx.host(
        "id-one", 4, EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED);
    REQUIRE(g_create_result == EOS_EResult::EOS_Success);
    const std::string second = fx.host(
        "id-two", 4, EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED);
    REQUIRE(g_create_result == EOS_EResult::EOS_Success);

    REQUIRE(first.size() == 32);
    REQUIRE(second.size() == 32);
    CHECK(first != second);
    const std::string lowercase_hex = "0123456789abcdef";
    for (std::size_t i = 0; i < first.size(); ++i) {
        CHECK(lowercase_hex.find(first[i]) != std::string::npos);
        CHECK(lowercase_hex.find(second[i]) != std::string::npos);
    }
}

TEST_CASE("Lobby attributes copy caller memory then replace and remove by key") {
    lobby_fixture fx;
    const std::string lobby_id = fx.host(
        "attribute-lifetime", 4, EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED);

    EOS_HLobbyModification modification = open_host_modification(fx, lobby_id);
    std::string caller_key = "map_key";
    std::string caller_value = "first_value";
    EOS_Lobby_AttributeData original = string_attr(caller_key.c_str(), caller_value.c_str());
    EOS_LobbyModification_AddAttributeOptions add = {};
    add.ApiVersion = EOS_LOBBYMODIFICATION_ADDATTRIBUTE_API_LATEST;
    add.Attribute = &original;
    add.Visibility = EOS_ELobbyAttributeVisibility::EOS_LAT_PUBLIC;
    REQUIRE(fx.lobby.modification_add_attribute(modification, &add) == EOS_EResult::EOS_Success);

    // The modification must have copies of its own.
    caller_key[0] = 'x';
    caller_value[0] = 'X';
    commit_host_modification(fx, modification, true);

    EOS_HLobbyDetails details = fx.details_for(lobby_id);
    REQUIRE(fx.lobby.details_attribute_count(details) == 1);
    EOS_LobbyDetails_CopyAttributeByKeyOptions copy = {};
    copy.ApiVersion = EOS_LOBBYDETAILS_COPYATTRIBUTEBYKEY_API_LATEST;
    copy.AttrKey = "map_key";
    EOS_Lobby_Attribute* copied = 0;
    REQUIRE(fx.lobby.details_copy_attribute_by_key(details, &copy, &copied) ==
            EOS_EResult::EOS_Success);
    REQUIRE(copied != 0);
    fx.lobby.details_release(details);
    CHECK(std::string(copied->Data->Key) == "map_key");
    CHECK(std::string(copied->Data->Value.AsUtf8) == "first_value");
    release_lobby_attribute(copied); // copied strings outlive the details handle

    modification = open_host_modification(fx, lobby_id);
    EOS_Lobby_AttributeData replacement = string_attr("map_key", "second_value");
    add.Attribute = &replacement;
    REQUIRE(fx.lobby.modification_add_attribute(modification, &add) == EOS_EResult::EOS_Success);
    commit_host_modification(fx, modification);

    details = fx.details_for(lobby_id);
    CHECK(fx.lobby.details_attribute_count(details) == 1); // replacement, not a duplicate
    copied = 0;
    REQUIRE(fx.lobby.details_copy_attribute_by_key(details, &copy, &copied) ==
            EOS_EResult::EOS_Success);
    CHECK(std::string(copied->Data->Value.AsUtf8) == "second_value");
    release_lobby_attribute(copied);
    fx.lobby.details_release(details);

    modification = open_host_modification(fx, lobby_id);
    EOS_LobbyModification_RemoveAttributeOptions remove = {};
    remove.ApiVersion = EOS_LOBBYMODIFICATION_REMOVEATTRIBUTE_API_LATEST;
    remove.Key = "map_key";
    REQUIRE(fx.lobby.modification_remove_attribute(modification, &remove) ==
            EOS_EResult::EOS_Success);
    commit_host_modification(fx, modification);

    details = fx.details_for(lobby_id);
    CHECK(fx.lobby.details_attribute_count(details) == 0);
    copied = reinterpret_cast<EOS_Lobby_Attribute*>(1);
    CHECK(fx.lobby.details_copy_attribute_by_key(details, &copy, &copied) ==
          EOS_EResult::EOS_NotFound);
    CHECK(copied == 0);
    fx.lobby.details_release(details);
}

TEST_CASE("numeric Lobby search comparisons implement the ordered operator matrix") {
    lobby_fixture fx;
    const std::string lobby_id = fx.host(
        "numeric-search", 4, EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED);
    EOS_HLobbyModification modification = open_host_modification(fx, lobby_id);
    EOS_Lobby_AttributeData score = int64_attr("score", 10);
    EOS_LobbyModification_AddAttributeOptions add = {};
    add.ApiVersion = EOS_LOBBYMODIFICATION_ADDATTRIBUTE_API_LATEST;
    add.Attribute = &score;
    add.Visibility = EOS_ELobbyAttributeVisibility::EOS_LAT_PUBLIC;
    REQUIRE(fx.lobby.modification_add_attribute(modification, &add) == EOS_EResult::EOS_Success);
    commit_host_modification(fx, modification);

    CHECK(find_score(fx, 10, EOS_EComparisonOp::EOS_CO_EQUAL) == 1);
    CHECK(find_score(fx, 11, EOS_EComparisonOp::EOS_CO_EQUAL) == 0);
    CHECK(find_score(fx, 11, EOS_EComparisonOp::EOS_CO_NOTEQUAL) == 1);
    CHECK(find_score(fx, 10, EOS_EComparisonOp::EOS_CO_NOTEQUAL) == 0);
    CHECK(find_score(fx, 9, EOS_EComparisonOp::EOS_CO_GREATERTHAN) == 1);
    CHECK(find_score(fx, 10, EOS_EComparisonOp::EOS_CO_GREATERTHAN) == 0);
    CHECK(find_score(fx, 9, EOS_EComparisonOp::EOS_CO_GREATERTHANOREQUAL) == 1);
    CHECK(find_score(fx, 10, EOS_EComparisonOp::EOS_CO_GREATERTHANOREQUAL) == 1);
    CHECK(find_score(fx, 11, EOS_EComparisonOp::EOS_CO_GREATERTHANOREQUAL) == 0);
    CHECK(find_score(fx, 11, EOS_EComparisonOp::EOS_CO_LESSTHAN) == 1);
    CHECK(find_score(fx, 10, EOS_EComparisonOp::EOS_CO_LESSTHAN) == 0);
    CHECK(find_score(fx, 11, EOS_EComparisonOp::EOS_CO_LESSTHANOREQUAL) == 1);
    CHECK(find_score(fx, 10, EOS_EComparisonOp::EOS_CO_LESSTHANOREQUAL) == 1);
    CHECK(find_score(fx, 9, EOS_EComparisonOp::EOS_CO_LESSTHANOREQUAL) == 0);
}

TEST_CASE("a lobby search takes no operator that nobody knows") {
    lobby_fixture fx;
    EOS_Lobby_AttributeData score = int64_attr("score", 10);
    for (int op : {-1, 14}) {
        CHECK(set_operator(fx, score, static_cast<EOS_EComparisonOp>(op)) ==
              EOS_EResult::EOS_InvalidParameters);
    }
}

TEST_CASE("a lobby search by distance lists the nearest first and leaves none out") {
    lobby_fixture fx;
    const std::string far_above = host_with(fx, {int64_attr("skill", 90)});
    const std::string below = host_with(fx, {int64_attr("skill", 7)});
    const std::string equal = host_with(fx, {int64_attr("skill", 10)});
    const std::string above = host_with(fx, {int64_attr("skill", 14)});
    host_with(fx, {string_attr("skill", "10")});
    host_with(fx, {});

    const std::vector<EOS_Lobby_AttributeData> wanted = {int64_attr("skill", 10)};
    CHECK(finish_search(fx, start_distance_search(fx, wanted, 10)) ==
          std::vector<std::string>{equal, below, above, far_above});
    CHECK(finish_search(fx, start_distance_search(fx, wanted, 2)) ==
          std::vector<std::string>{equal, below});
    CHECK(find_attribute_count(fx, string_attr("skill", "10"),
                               EOS_EComparisonOp::EOS_CO_DISTANCE) == 0);
}

TEST_CASE("a second distance of a lobby search breaks a tie of the first") {
    lobby_fixture fx;
    const std::string slow = host_with(fx, {int64_attr("skill", 5), int64_attr("ping", 80)});
    const std::string fast = host_with(fx, {int64_attr("skill", 5), int64_attr("ping", 20)});
    const std::string better = host_with(fx, {int64_attr("skill", 6), int64_attr("ping", 300)});
    CHECK(finish_search(fx, start_distance_search(
                                fx, {int64_attr("skill", 6), int64_attr("ping", 0)}, 10)) ==
          std::vector<std::string>{better, fast, slow});
}

TEST_CASE("a lobby distance holds at the ends of the range and without a number") {
    lobby_fixture fx;
    const std::string lowest =
        host_with(fx, {int64_attr("score", std::numeric_limits<i64>::min())});
    const std::string zero = host_with(fx, {int64_attr("score", 0)});
    CHECK(finish_search(fx, start_distance_search(
                                fx, {int64_attr("score", std::numeric_limits<i64>::max())}, 10)) ==
          std::vector<std::string>{zero, lowest});

    const std::string nothing =
        host_with(fx, {double_attr("rank", std::numeric_limits<f64>::quiet_NaN())});
    const std::string high = host_with(fx, {double_attr("rank", 8.5)});
    const std::string low = host_with(fx, {double_attr("rank", 1.25)});
    CHECK(finish_search(fx, start_distance_search(fx, {double_attr("rank", 1.0)}, 10)) ==
          std::vector<std::string>{low, high, nothing});

    host_with(fx, {double_attr("reach", 2.0)});
    const std::string endless =
        host_with(fx, {double_attr("reach", std::numeric_limits<f64>::infinity())});
    CHECK(finish_search(fx, start_distance_search(
                                fx, {double_attr("reach", std::numeric_limits<f64>::infinity())},
                                1)) == std::vector<std::string>{endless});

    host_with(fx, {bool_attr("open", true)});
    CHECK(find_attribute_count(fx, bool_attr("open", true),
                               EOS_EComparisonOp::EOS_CO_DISTANCE) == 0);
}

TEST_CASE("a lobby search by distance on a special key") {
    lobby_fixture fx;
    host_with(fx, {});
    CHECK(find_attribute_count(fx, int64_attr(EOS_LOBBY_SEARCH_MINSLOTSAVAILABLE, 99),
                               EOS_EComparisonOp::EOS_CO_DISTANCE) == 1);
    CHECK(find_attribute_count(fx, int64_attr(EOS_LOBBY_SEARCH_MINCURRENTMEMBERS, 99),
                               EOS_EComparisonOp::EOS_CO_DISTANCE) == 1);
    CHECK(find_attribute_count(fx, string_attr(EOS_LOBBY_SEARCH_BUCKET_ID, "Coop"),
                               EOS_EComparisonOp::EOS_CO_DISTANCE) == 0);
}

TEST_CASE("a lobby search by distance orders the answers of several hosts") {
    lobby_fixture fx;
    const std::string first_host(32, '8');
    const std::string second_host(32, '9');
    connect_lifecycle(fx, first_host);
    connect_lifecycle(fx, second_host);
    const EOS_HLobbySearch search = start_distance_search(fx, {int64_attr("score", 10)}, 3);

    lobby_search_response first;
    first.search_id = "1";
    first.lobbies.push_back(public_score_summary("tie-first", first_host, 13));
    first.lobbies.push_back(public_score_summary("far", first_host, 40));
    first.lobbies.push_back(public_score_summary("farther", first_host, 60));
    inject_message(fx, message_type::lobby_search_response, first_host, first);
    lobby_search_response second;
    second.search_id = "1";
    second.lobbies.push_back(public_score_summary("near", second_host, 11));
    second.lobbies.push_back(public_score_summary("tie-second", second_host, 7));
    inject_message(fx, message_type::lobby_search_response, second_host, second);
    CHECK(finish_search(fx, search) ==
          std::vector<std::string>{"near", "tie-first", "tie-second"});
}

TEST_CASE("a lobby search for any of a list") {
    lobby_fixture fx;
    host_with(fx, {string_attr("mode", "coop"), int64_attr("level", 5), bool_attr("open", true)});
    CHECK(find_attribute_count(fx, string_attr("mode", "versus;coop;duel"),
                               EOS_EComparisonOp::EOS_CO_ANYOF) == 1);
    CHECK(find_attribute_count(fx, string_attr("mode", "coop"),
                               EOS_EComparisonOp::EOS_CO_ANYOF) == 1);
    CHECK(find_attribute_count(fx, string_attr("mode", "coop;"),
                               EOS_EComparisonOp::EOS_CO_ANYOF) == 1);
    CHECK(find_attribute_count(fx, string_attr("mode", "versus;duel"),
                               EOS_EComparisonOp::EOS_CO_ANYOF) == 0);
    CHECK(find_attribute_count(fx, string_attr("mode", "co;op"),
                               EOS_EComparisonOp::EOS_CO_ANYOF) == 0);
    CHECK(find_attribute_count(fx, string_attr("mode", "coops; coop"),
                               EOS_EComparisonOp::EOS_CO_ANYOF) == 0);
    CHECK(find_attribute_count(fx, string_attr("mode", "Coop"),
                               EOS_EComparisonOp::EOS_CO_ANYOF) == 0);
    CHECK(find_attribute_count(fx, string_attr("mode", ""),
                               EOS_EComparisonOp::EOS_CO_ANYOF) == 0);
    CHECK(find_attribute_count(fx, string_attr("absent", "coop"),
                               EOS_EComparisonOp::EOS_CO_ANYOF) == 0);
    CHECK(find_attribute_count(fx, string_attr(EOS_LOBBY_SEARCH_BUCKET_ID, "Versus;Coop"),
                               EOS_EComparisonOp::EOS_CO_ANYOF) == 1);
    CHECK(find_attribute_count(fx, string_attr(EOS_LOBBY_SEARCH_BUCKET_ID, "Versus"),
                               EOS_EComparisonOp::EOS_CO_ANYOF) == 0);
    CHECK(find_attribute_count(fx, int64_attr("level", 5), EOS_EComparisonOp::EOS_CO_ANYOF) == 0);
    CHECK(find_attribute_count(fx, bool_attr("open", true), EOS_EComparisonOp::EOS_CO_ANYOF) == 0);
    CHECK(find_attribute_count(fx, int64_attr(EOS_LOBBY_SEARCH_MINSLOTSAVAILABLE, 1),
                               EOS_EComparisonOp::EOS_CO_ANYOF) == 0);
}

TEST_CASE("a lobby search for none of a list") {
    lobby_fixture fx;
    host_with(fx, {string_attr("mode", "coop"), int64_attr("level", 5), bool_attr("open", true)});
    CHECK(find_attribute_count(fx, string_attr("mode", "versus;coop;duel"),
                               EOS_EComparisonOp::EOS_CO_NOTANYOF) == 0);
    CHECK(find_attribute_count(fx, string_attr("mode", "coop"),
                               EOS_EComparisonOp::EOS_CO_NOTANYOF) == 0);
    CHECK(find_attribute_count(fx, string_attr("mode", "coop;"),
                               EOS_EComparisonOp::EOS_CO_NOTANYOF) == 0);
    CHECK(find_attribute_count(fx, string_attr("mode", "versus;duel"),
                               EOS_EComparisonOp::EOS_CO_NOTANYOF) == 1);
    CHECK(find_attribute_count(fx, string_attr("mode", "co;op"),
                               EOS_EComparisonOp::EOS_CO_NOTANYOF) == 1);
    CHECK(find_attribute_count(fx, string_attr("mode", "coops; coop"),
                               EOS_EComparisonOp::EOS_CO_NOTANYOF) == 1);
    CHECK(find_attribute_count(fx, string_attr("mode", "Coop"),
                               EOS_EComparisonOp::EOS_CO_NOTANYOF) == 1);
    CHECK(find_attribute_count(fx, string_attr("mode", ""),
                               EOS_EComparisonOp::EOS_CO_NOTANYOF) == 1);
    CHECK(find_attribute_count(fx, string_attr("absent", "coop"),
                               EOS_EComparisonOp::EOS_CO_NOTANYOF) == 0);
    CHECK(find_attribute_count(fx, string_attr(EOS_LOBBY_SEARCH_BUCKET_ID, "Versus;Coop"),
                               EOS_EComparisonOp::EOS_CO_NOTANYOF) == 0);
    CHECK(find_attribute_count(fx, string_attr(EOS_LOBBY_SEARCH_BUCKET_ID, "Versus"),
                               EOS_EComparisonOp::EOS_CO_NOTANYOF) == 1);
    CHECK(find_attribute_count(fx, int64_attr("level", 5), EOS_EComparisonOp::EOS_CO_NOTANYOF) == 0);
    CHECK(find_attribute_count(fx, bool_attr("open", true), EOS_EComparisonOp::EOS_CO_NOTANYOF) == 0);
    CHECK(find_attribute_count(fx, int64_attr(EOS_LOBBY_SEARCH_MINSLOTSAVAILABLE, 1),
                               EOS_EComparisonOp::EOS_CO_NOTANYOF) == 0);
}

TEST_CASE("a lobby search takes no collection operator from the game or a peer") {
    lobby_fixture host;
    lobby_fixture client;
    lobby_fault_transport faults;
    const std::string host_id = host.settings.product_user_id();
    const std::string client_id = client.settings.product_user_id();
    join_over_fault_transport(host, client, faults, "collection", true);
    lobby_search query;
    query.max_results = 10;
    query.parameters.resize(1);
    query.parameters[0].attribute.key = "mode";
    query.parameters[0].attribute.value_type = attribute_string;
    query.parameters[0].attribute.as_string = "coop";
    const auto answers = [&](EOS_EComparisonOp op) {
        query.search_id = std::to_string(static_cast<int>(op));
        query.parameters[0].comparison_op = static_cast<i32>(op);
        inject_message(host, message_type::lobby_search, client_id, query);
        const lobby_fault_transport::ticket answer =
            faults.next(message_type::lobby_search_response, host_id, client_id);
        return answer != 0 && faults.drop(answer);
    };
    CHECK(answers(EOS_EComparisonOp::EOS_CO_NOTANYOF));
    for (EOS_EComparisonOp op :
         {EOS_EComparisonOp::EOS_CO_ONEOF, EOS_EComparisonOp::EOS_CO_NOTONEOF}) {
        CHECK(set_operator(client, string_attr("mode", "coop"), op) ==
              EOS_EResult::EOS_InvalidParameters);
        CHECK_FALSE(answers(op));
    }
}

TEST_CASE("a lobby search for a part of a text") {
    lobby_fixture fx;
    host_with(fx, {string_attr("mode", "coop-hard"), int64_attr("level", 5), bool_attr("open", true)});
    CHECK(find_attribute_count(fx, string_attr("mode", "hard"),
                               EOS_EComparisonOp::EOS_CO_CONTAINS) == 1);
    CHECK(find_attribute_count(fx, string_attr("mode", "coop-hard"),
                               EOS_EComparisonOp::EOS_CO_CONTAINS) == 1);
    CHECK(find_attribute_count(fx, string_attr("mode", ""),
                               EOS_EComparisonOp::EOS_CO_CONTAINS) == 1);
    CHECK(find_attribute_count(fx, string_attr("mode", "Hard"),
                               EOS_EComparisonOp::EOS_CO_CONTAINS) == 0);
    CHECK(find_attribute_count(fx, string_attr("mode", "coop-harder"),
                               EOS_EComparisonOp::EOS_CO_CONTAINS) == 0);
    CHECK(find_attribute_count(fx, string_attr("absent", "hard"),
                               EOS_EComparisonOp::EOS_CO_CONTAINS) == 0);
    CHECK(find_attribute_count(fx, string_attr(EOS_LOBBY_SEARCH_BUCKET_ID, "oo"),
                               EOS_EComparisonOp::EOS_CO_CONTAINS) == 1);
    CHECK(find_attribute_count(fx, string_attr(EOS_LOBBY_SEARCH_BUCKET_ID, "Coop!"),
                               EOS_EComparisonOp::EOS_CO_CONTAINS) == 0);
    CHECK(find_attribute_count(fx, int64_attr("level", 5), EOS_EComparisonOp::EOS_CO_CONTAINS) == 0);
    CHECK(find_attribute_count(fx, bool_attr("open", true), EOS_EComparisonOp::EOS_CO_CONTAINS) == 0);
    CHECK(find_attribute_count(fx, int64_attr(EOS_LOBBY_SEARCH_MINSLOTSAVAILABLE, 1),
                               EOS_EComparisonOp::EOS_CO_CONTAINS) == 0);
}

TEST_CASE("a lobby search for a pattern") {
    lobby_fixture fx;
    host_with(fx, {string_attr("mode", "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaa!"), int64_attr("level", 5), bool_attr("open", true)});
    CHECK(find_attribute_count(fx, string_attr("mode", "(a+)+$"),
                               EOS_EComparisonOp::EOS_CO_REGEXMATCH) == 0);
    CHECK(find_attribute_count(fx, string_attr("mode", "(((a?){99}){99}){99}"),
                               EOS_EComparisonOp::EOS_CO_REGEXMATCH) == 0);
    CHECK(find_attribute_count(fx, string_attr("mode", "("),
                               EOS_EComparisonOp::EOS_CO_REGEXMATCH) == 0);
    CHECK(find_attribute_count(fx, string_attr("mode", "a"),
                               EOS_EComparisonOp::EOS_CO_REGEXMATCH) == 1);
    CHECK(find_attribute_count(fx, string_attr("mode", "^a{30}!$"),
                               EOS_EComparisonOp::EOS_CO_REGEXMATCH) == 1);
    CHECK(find_attribute_count(fx, string_attr("absent", "a*"),
                               EOS_EComparisonOp::EOS_CO_REGEXMATCH) == 0);
    CHECK(find_attribute_count(fx, string_attr(EOS_LOBBY_SEARCH_BUCKET_ID, "^Co{2}p$"),
                               EOS_EComparisonOp::EOS_CO_REGEXMATCH) == 1);
    CHECK(find_attribute_count(fx, string_attr(EOS_LOBBY_SEARCH_BUCKET_ID, "^Co{3}p$"),
                               EOS_EComparisonOp::EOS_CO_REGEXMATCH) == 0);
    CHECK(find_attribute_count(fx, int64_attr("level", 5), EOS_EComparisonOp::EOS_CO_REGEXMATCH) == 0);
    CHECK(find_attribute_count(fx, bool_attr("open", true), EOS_EComparisonOp::EOS_CO_REGEXMATCH) == 0);
    CHECK(find_attribute_count(fx, int64_attr(EOS_LOBBY_SEARCH_MINSLOTSAVAILABLE, 1),
                               EOS_EComparisonOp::EOS_CO_REGEXMATCH) == 0);
}

namespace {

lobby_search pattern_query(const std::string& key, const std::string& pattern) {
    lobby_search query;
    query.search_id = "from-a-peer";
    query.max_results = 10;
    query.parameters.resize(1);
    query.parameters[0].attribute.key = key;
    query.parameters[0].attribute.value_type = attribute_string;
    query.parameters[0].attribute.as_string = pattern;
    query.parameters[0].comparison_op = static_cast<i32>(EOS_EComparisonOp::EOS_CO_REGEXMATCH);
    return query;
}

// The rows that the host sends to a peer that asks.
std::size_t answered_rows(lobby_fixture& fx, const lobby_search& query) {
    std::size_t rows = 0;
    bool answered = false;
    fx.network.set_test_outbound_transport([&](const net_envelope& envelope, const std::vector<u8>&) {
        byte_reader reader(envelope.payload.data(), envelope.payload.size());
        lobby_search_response answer;
        answered = envelope.type_tag == static_cast<u16>(message_type::lobby_search_response) &&
                   deserialize(reader, answer);
        rows = answer.lobbies.size();
        return true;
    });
    byte_writer writer;
    serialize(writer, query);
    net_envelope envelope;
    envelope.type_tag = static_cast<u16>(message_type::lobby_search);
    envelope.source_id = std::string(32, 'a');
    envelope.game_id = fx.settings.product_id();
    envelope.payload = writer.data();
    fx.lobby.on_network_message(envelope);
    fx.network.set_test_outbound_transport(message_router::test_outbound_transport());
    REQUIRE(answered);
    return rows;
}

} // namespace

TEST_CASE("a lobby search takes every construct of a pattern on the host") {
    const std::vector<test::regex_case>& cases = test::regex_cases();
    const std::size_t per_lobby = 50;
    for (std::size_t from = 0; from < cases.size(); from += per_lobby) {
        lobby_fixture fx;
        std::vector<std::string> keys;
        for (std::size_t i = 0; i < per_lobby; ++i) {
            keys.push_back("text" + std::to_string(i));
        }
        std::vector<EOS_Lobby_AttributeData> texts;
        for (std::size_t i = from; i < cases.size() && i < from + per_lobby; ++i) {
            texts.push_back(string_attr(keys[i - from].c_str(), cases[i].text));
        }
        host_with(fx, texts);
        for (std::size_t i = 0; i < texts.size(); ++i) {
            const test::regex_case& one = cases[from + i];
            CAPTURE(one.pattern);
            CAPTURE(one.text);
            const std::size_t expected = one.matches ? 1 : 0;
            CHECK(find_attribute_count(fx, string_attr(keys[i].c_str(), one.pattern),
                                       EOS_EComparisonOp::EOS_CO_REGEXMATCH) == expected);
            CHECK(answered_rows(fx, pattern_query(keys[i], one.pattern)) == expected);
        }
    }
}

TEST_CASE("a lobby search by a pattern that is not supported finds nothing") {
    lobby_fixture fx;
    host_with(fx, {string_attr("mode", "a")});
    CHECK(answered_rows(fx, pattern_query("mode", "a")) == 1);
    std::vector<std::string> patterns = test::refused_patterns();
    patterns.push_back(std::string(513, 'a'));
    patterns.push_back("a{1001}");
    patterns.push_back("(((a?){99}){99}){99}");
    for (const std::string& pattern : patterns) {
        CAPTURE(pattern);
        CHECK(find_attribute_count(fx, string_attr("mode", pattern.c_str()),
                                   EOS_EComparisonOp::EOS_CO_REGEXMATCH) == 0);
        CHECK(answered_rows(fx, pattern_query("mode", pattern)) == 0);
    }
}

TEST_CASE("the lobby searches of other machines cannot hold a tick with patterns") {
    lobby_fixture fx;
    const std::string letters = std::string(8191, 'a') + "!";
    host_with(fx, {string_attr("mode", letters.c_str())});
    REQUIRE(answered_rows(fx, pattern_query("mode", "^a")) == 1);
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < 1000; ++i) {
        CHECK(answered_rows(fx, pattern_query("mode", "(a?){300}a{300}$")) == 0);
    }
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(2));
    CHECK(answered_rows(fx, pattern_query("mode", "^a")) == 0);
    // The game's own search has steps of its own, and the next tick brings new ones for the others.
    CHECK(find_attribute_count(fx, string_attr("mode", "^a"), EOS_EComparisonOp::EOS_CO_REGEXMATCH) == 1);
    CHECK(answered_rows(fx, pattern_query("mode", "^a")) == 1);
}

namespace {

// Every comparison here matches and takes about 8,700 steps, so a tick has them for 114.
void check_steps_of_other_machines(lobby_fixture& fx, EOS_EComparisonOp op, const std::string& mine,
                                   const std::string& theirs) {
    CAPTURE(static_cast<i32>(op));
    host_with(fx, {string_attr("mode", mine.c_str())});
    lobby_search query = pattern_query("mode", theirs);
    query.parameters[0].comparison_op = static_cast<i32>(op);
    fx.callbacks.tick();
    for (int i = 0; i < 114; ++i) {
        CHECK(answered_rows(fx, query) == 1);
    }
    CHECK(answered_rows(fx, query) == 0);
    CHECK(answered_rows(fx, pattern_query("mode", "")) == 0);
    lobby_search same = pattern_query("mode", mine);
    same.parameters[0].comparison_op = static_cast<i32>(EOS_EComparisonOp::EOS_CO_EQUAL);
    CHECK(answered_rows(fx, same) == 1);
    // The game's own search has steps of its own, and the next tick brings new ones for the others.
    CHECK(find_attribute_count(fx, string_attr("mode", theirs.c_str()), op) == 1);
    CHECK(answered_rows(fx, query) == 1);
}

} // namespace

TEST_CASE("the lobby searches of other machines share the steps of a tick for a part of a text") {
    lobby_fixture fx;
    check_steps_of_other_machines(fx, EOS_EComparisonOp::EOS_CO_CONTAINS, std::string(8191, 'a') + "!", "a!");
}

TEST_CASE("the lobby searches of other machines share the steps of a tick for a list") {
    const std::string list = std::string(8191, ';') + "x";
    const struct {
        EOS_EComparisonOp op;
        std::string mine;
        std::string theirs;
    } cases[] = {
        {EOS_EComparisonOp::EOS_CO_ANYOF, "x", list},
        {EOS_EComparisonOp::EOS_CO_NOTANYOF, "y", list},
    };
    for (const auto& one : cases) {
        lobby_fixture fx;
        check_steps_of_other_machines(fx, one.op, one.mine, one.theirs);
    }
}

TEST_CASE("a lobby search has the steps of a tick for each answer") {
    const std::string list = std::string(8191, ';') + "x";
    const struct {
        EOS_EComparisonOp op;
        std::string mine;
        std::string theirs;
    } cases[] = {
        {EOS_EComparisonOp::EOS_CO_ANYOF, "x", list},
        {EOS_EComparisonOp::EOS_CO_NOTANYOF, "y", list},
        {EOS_EComparisonOp::EOS_CO_CONTAINS, std::string(8191, 'a') + "!", "a!"},
    };
    const std::string peer(32, '8');
    for (const auto& one : cases) {
        CAPTURE(static_cast<i32>(one.op));
        lobby_fixture fx;
        connect_lifecycle(fx, peer);
        lobby_search_response answer;
        for (int i = 0; i < 115; ++i) {
            answer.lobbies.push_back(public_score_summary("theirs" + std::to_string(i), peer, 1));
            session_attribute& attribute = answer.lobbies.back().attributes[0];
            attribute.key = "mode";
            attribute.value_type = attribute_string;
            attribute.as_string = one.mine;
        }
        u32 searches = 0;
        // A host with as many steps answers no more than 114 of them, so 115 are not an honest answer.
        for (const std::size_t rows : {115, 114, 114}) {
            answer.lobbies.resize(rows);
            answer.search_id = std::to_string(++searches);
            EOS_Lobby_CreateLobbySearchOptions create = {};
            create.ApiVersion = EOS_LOBBY_CREATELOBBYSEARCH_API_LATEST;
            create.MaxResults = 200;
            EOS_HLobbySearch search = 0;
            REQUIRE(fx.lobby.create_lobby_search(&create, &search) == EOS_EResult::EOS_Success);
            const EOS_Lobby_AttributeData wanted = string_attr("mode", one.theirs.c_str());
            EOS_LobbySearch_SetParameterOptions parameter = {};
            parameter.ApiVersion = EOS_LOBBYSEARCH_SETPARAMETER_API_LATEST;
            parameter.Parameter = &wanted;
            parameter.ComparisonOp = one.op;
            REQUIRE(fx.lobby.search_set_parameter(search, &parameter) == EOS_EResult::EOS_Success);
            EOS_LobbySearch_FindOptions find = {};
            find.ApiVersion = EOS_LOBBYSEARCH_FIND_API_LATEST;
            find.LocalUserId = fx.me();
            fx.lobby.search_find(search, &find, 0, on_find);
            inject_message(fx, message_type::lobby_search_response, peer, answer);
            lobby_search_response empty;
            empty.search_id = answer.search_id;
            inject_message(fx, message_type::lobby_search_response, peer, empty);
            CHECK(finish_search(fx, search).size() == (rows == 115 ? 0 : rows));
        }
    }
}

TEST_CASE("two lobby searches answered in one tick have their own steps") {
    const std::string peer(32, '8');
    lobby_fixture fx;
    connect_lifecycle(fx, peer);
    EOS_HLobbySearch searches[2] = {};
    for (EOS_HLobbySearch& search : searches) {
        EOS_Lobby_CreateLobbySearchOptions create = {};
        create.ApiVersion = EOS_LOBBY_CREATELOBBYSEARCH_API_LATEST;
        create.MaxResults = 200;
        REQUIRE(fx.lobby.create_lobby_search(&create, &search) == EOS_EResult::EOS_Success);
        const EOS_Lobby_AttributeData wanted = string_attr("mode", "a!");
        EOS_LobbySearch_SetParameterOptions parameter = {};
        parameter.ApiVersion = EOS_LOBBYSEARCH_SETPARAMETER_API_LATEST;
        parameter.Parameter = &wanted;
        parameter.ComparisonOp = EOS_EComparisonOp::EOS_CO_CONTAINS;
        REQUIRE(fx.lobby.search_set_parameter(search, &parameter) == EOS_EResult::EOS_Success);
        EOS_LobbySearch_FindOptions find = {};
        find.ApiVersion = EOS_LOBBYSEARCH_FIND_API_LATEST;
        find.LocalUserId = fx.me();
        fx.lobby.search_find(search, &find, 0, on_find);
    }
    for (int i = 1; i <= 2; ++i) {
        lobby_search_response answer;
        answer.search_id = std::to_string(i);
        for (int row = 0; row < 114; ++row) {
            answer.lobbies.push_back(public_score_summary("theirs" + std::to_string(row), peer, 1));
            session_attribute& attribute = answer.lobbies.back().attributes[0];
            attribute.key = "mode";
            attribute.value_type = attribute_string;
            attribute.as_string = std::string(8191, 'a') + "!";
        }
        inject_message(fx, message_type::lobby_search_response, peer, answer);
    }
    CHECK(finish_search(fx, searches[0]).size() == 114);
    CHECK(finish_search(fx, searches[1]).size() == 114);
}

TEST_CASE("a lobby search tests an answer by every construct of its pattern") {
    lobby_fixture fx;
    const std::string peer(32, '8');
    connect_lifecycle(fx, peer);
    u32 searches = 0;
    for (const test::regex_case& one : test::regex_cases()) {
        CAPTURE(one.pattern);
        CAPTURE(one.text);
        EOS_Lobby_CreateLobbySearchOptions create = {};
        create.ApiVersion = EOS_LOBBY_CREATELOBBYSEARCH_API_LATEST;
        create.MaxResults = 10;
        EOS_HLobbySearch search = 0;
        REQUIRE(fx.lobby.create_lobby_search(&create, &search) == EOS_EResult::EOS_Success);
        const EOS_Lobby_AttributeData wanted = string_attr("mode", one.pattern);
        EOS_LobbySearch_SetParameterOptions parameter = {};
        parameter.ApiVersion = EOS_LOBBYSEARCH_SETPARAMETER_API_LATEST;
        parameter.Parameter = &wanted;
        parameter.ComparisonOp = EOS_EComparisonOp::EOS_CO_REGEXMATCH;
        REQUIRE(fx.lobby.search_set_parameter(search, &parameter) == EOS_EResult::EOS_Success);
        EOS_LobbySearch_FindOptions find = {};
        find.ApiVersion = EOS_LOBBYSEARCH_FIND_API_LATEST;
        find.LocalUserId = fx.me();
        fx.lobby.search_find(search, &find, 0, on_find);

        lobby_search_response answer;
        answer.search_id = std::to_string(++searches);
        answer.lobbies.push_back(public_score_summary("theirs", peer, 1));
        session_attribute& attribute = answer.lobbies[0].attributes[0];
        attribute.key = "mode";
        attribute.value_type = attribute_string;
        attribute.as_string = one.text;
        inject_message(fx, message_type::lobby_search_response, peer, answer);
        // An answer that does not match is not taken, so the search still waits for this one.
        answer.lobbies.clear();
        inject_message(fx, message_type::lobby_search_response, peer, answer);
        CHECK(finish_search(fx, search).size() == (one.matches ? 1u : 0u));
    }
}

namespace {

std::vector<std::string> g_warnings;

void EOS_CALL keep_warning(const EOS_LogMessage* message) {
    g_warnings.push_back(message->Message);
}

} // namespace

TEST_CASE("a lobby search warns the game once of a pattern that is not supported") {
    lobby_fixture fx;
    host_with(fx, {string_attr("mode", "a")});
    g_warnings.clear();
    logger::instance().set_callback(keep_warning);
    CHECK(answered_rows(fx, pattern_query("mode", "(a)\\1")) == 0);
    CHECK(answered_rows(fx, pattern_query("mode", "a{1001}")) == 0);
    CHECK(find_attribute_count(fx, string_attr("mode", "a"), EOS_EComparisonOp::EOS_CO_REGEXMATCH) == 1);
    CHECK(find_attribute_count(fx, string_attr("mode", "(a"), EOS_EComparisonOp::EOS_CO_CONTAINS) == 0);
    CHECK(find_attribute_count(fx, int64_attr("mode", 1), EOS_EComparisonOp::EOS_CO_REGEXMATCH) == 0);
    CHECK(g_warnings.empty());
    CHECK(find_attribute_count(fx, string_attr("mode", "secret(a"),
                               EOS_EComparisonOp::EOS_CO_REGEXMATCH) == 0);
    REQUIRE(g_warnings.size() == 1);
    CHECK(g_warnings[0] == "search: a pattern matches nothing, because a group is not closed");
    EOS_Lobby_CreateLobbySearchOptions create = {};
    create.ApiVersion = EOS_LOBBY_CREATELOBBYSEARCH_API_LATEST;
    create.MaxResults = 10;
    EOS_HLobbySearch search = 0;
    REQUIRE(fx.lobby.create_lobby_search(&create, &search) == EOS_EResult::EOS_Success);
    const auto set = [&](const char* pattern) {
        const auto data = string_attr("mode", pattern);
        EOS_LobbySearch_SetParameterOptions parameter = {};
        parameter.ApiVersion = EOS_LOBBYSEARCH_SETPARAMETER_API_LATEST;
        parameter.Parameter = &data;
        parameter.ComparisonOp = EOS_EComparisonOp::EOS_CO_REGEXMATCH;
        return fx.lobby.search_set_parameter(search, &parameter);
    };
    CHECK(set("a{1001}") == EOS_EResult::EOS_Success);
    CHECK(set("*") == EOS_EResult::EOS_Success);
    CHECK(set("a") == EOS_EResult::EOS_Success);
    fx.lobby.search_release(search);
    CHECK(g_warnings.size() == 3);
    logger::instance().set_callback(0);
}

TEST_CASE("a lobby search for a size") {
    lobby_fixture fx;
    host_with(fx, {string_attr("mode", "coop"), int64_attr("level", 5), bool_attr("open", true)});
    CHECK(find_attribute_count(fx, string_attr("mode", "duel"),
                               EOS_EComparisonOp::EOS_CO_SIZE) == 1);
    CHECK(find_attribute_count(fx, string_attr("mode", "coop"),
                               EOS_EComparisonOp::EOS_CO_SIZE) == 1);
    CHECK(find_attribute_count(fx, string_attr("mode", "coops"),
                               EOS_EComparisonOp::EOS_CO_SIZE) == 0);
    CHECK(find_attribute_count(fx, string_attr("mode", "4"),
                               EOS_EComparisonOp::EOS_CO_SIZE) == 0);
    CHECK(find_attribute_count(fx, string_attr("mode", ""),
                               EOS_EComparisonOp::EOS_CO_SIZE) == 0);
    CHECK(find_attribute_count(fx, string_attr("absent", "coop"),
                               EOS_EComparisonOp::EOS_CO_SIZE) == 0);
    CHECK(find_attribute_count(fx, string_attr(EOS_LOBBY_SEARCH_BUCKET_ID, "Duel"),
                               EOS_EComparisonOp::EOS_CO_SIZE) == 1);
    CHECK(find_attribute_count(fx, string_attr(EOS_LOBBY_SEARCH_BUCKET_ID, "Versus"),
                               EOS_EComparisonOp::EOS_CO_SIZE) == 0);
    CHECK(find_attribute_count(fx, int64_attr("level", 5), EOS_EComparisonOp::EOS_CO_SIZE) == 0);
    CHECK(find_attribute_count(fx, bool_attr("open", true), EOS_EComparisonOp::EOS_CO_SIZE) == 0);
    CHECK(find_attribute_count(fx, int64_attr(EOS_LOBBY_SEARCH_MINSLOTSAVAILABLE, 1),
                               EOS_EComparisonOp::EOS_CO_SIZE) == 0);
}

TEST_CASE("multiple search filters reject partial matches and cap deduplicated results") {
    lobby_fixture fx;
    const std::string peer_id(32, '9');
    connect_lifecycle(fx, peer_id);

    EOS_Lobby_CreateLobbySearchOptions create = {};
    create.ApiVersion = EOS_LOBBY_CREATELOBBYSEARCH_API_LATEST;
    create.MaxResults = 2;
    EOS_HLobbySearch search = 0;
    REQUIRE(fx.lobby.create_lobby_search(&create, &search) == EOS_EResult::EOS_Success);

    EOS_LobbySearch_SetParameterOptions parameter = {};
    parameter.ApiVersion = EOS_LOBBYSEARCH_SETPARAMETER_API_LATEST;
    parameter.ComparisonOp = EOS_EComparisonOp::EOS_CO_EQUAL;
    EOS_Lobby_AttributeData bucket = string_attr(EOS_LOBBY_SEARCH_BUCKET_ID, "acceptance");
    parameter.Parameter = &bucket;
    REQUIRE(fx.lobby.search_set_parameter(search, &parameter) == EOS_EResult::EOS_Success);
    EOS_Lobby_AttributeData minimum = int64_attr("score", 5);
    parameter.Parameter = &minimum;
    parameter.ComparisonOp = EOS_EComparisonOp::EOS_CO_GREATERTHANOREQUAL;
    REQUIRE(fx.lobby.search_set_parameter(search, &parameter) == EOS_EResult::EOS_Success);

    g_find_result = EOS_EResult::EOS_UnexpectedError;
    g_find_callback_count = 0;
    EOS_LobbySearch_FindOptions find = {};
    find.ApiVersion = EOS_LOBBYSEARCH_FIND_API_LATEST;
    find.LocalUserId = fx.me();
    fx.lobby.search_find(search, &find, 0, on_find);

    // The bucket matches and the number does not.
    lobby_search_response partial;
    partial.search_id = "1";
    partial.lobbies.push_back(public_score_summary(std::string(32, '1'), peer_id, 4));
    inject_message(fx, message_type::lobby_search_response, peer_id, partial);
    fx.callbacks.tick();
    CHECK(g_find_callback_count == 0);
    CHECK(fx.lobby.search_result_count(search) == 0);

    lobby_search_response valid;
    valid.search_id = "1";
    const lobby_infos first = public_score_summary(std::string(32, '2'), peer_id, 5);
    valid.lobbies.push_back(first);
    lobby_infos updated = first;
    ++updated.revision;
    updated.available_slots = 2;
    valid.lobbies.push_back(updated);
    valid.lobbies.push_back(first);
    valid.lobbies.push_back(public_score_summary(std::string(32, '3'), peer_id, 6));
    ++updated.revision;
    updated.available_slots = 1;
    valid.lobbies.push_back(updated); // updates after the cap are ignored
    valid.lobbies.push_back(public_score_summary(std::string(32, '4'), peer_id, 7));
    inject_message(fx, message_type::lobby_search_response, peer_id, valid);
    fx.callbacks.tick();
    REQUIRE(g_find_callback_count == 1);
    REQUIRE(g_find_result == EOS_EResult::EOS_Success);
    REQUIRE(fx.lobby.search_result_count(search) == 2);

    EOS_LobbySearch_CopySearchResultByIndexOptions copy = {};
    copy.ApiVersion = EOS_LOBBYSEARCH_COPYSEARCHRESULTBYINDEX_API_LATEST;
    copy.LobbyIndex = 0;
    EOS_HLobbyDetails first_details = 0;
    REQUIRE(fx.lobby.search_copy_result(search, &copy, &first_details) == EOS_EResult::EOS_Success);
    copy.LobbyIndex = 1;
    EOS_HLobbyDetails second_details = 0;
    REQUIRE(fx.lobby.search_copy_result(search, &copy, &second_details) == EOS_EResult::EOS_Success);

    // Copied details are independent handles and remain valid after their search is released.
    fx.lobby.search_release(search);
    EOS_LobbyDetails_Info* first_info = 0;
    EOS_LobbyDetails_Info* second_info = 0;
    REQUIRE(fx.lobby.details_copy_info(first_details, &first_info) == EOS_EResult::EOS_Success);
    REQUIRE(fx.lobby.details_copy_info(second_details, &second_info) == EOS_EResult::EOS_Success);
    CHECK(std::string(first_info->LobbyId) != std::string(second_info->LobbyId));
    CHECK(std::string(first_info->LobbyId) == std::string(32, '2'));
    CHECK(first_info->AvailableSlots == 2);
    CHECK(std::string(second_info->LobbyId) == std::string(32, '3'));
    release_lobby_details_info(first_info);
    release_lobby_details_info(second_info);
    fx.lobby.details_release(first_details);
    fx.lobby.details_release(second_details);
}

TEST_CASE("explicit DestroyLobby closes a populated migration-enabled lobby over serialized transport") {
    lobby_fixture host;
    lobby_fixture client;
    lobby_fault_transport faults;
    const std::string owner_id = host.settings.product_user_id();
    const std::string client_id = client.settings.product_user_id();
    const EOS_NotificationId note =
        client.lobby.add_notify_lobby_member_status_received(0, on_member_status);
    REQUIRE(note != EOS_INVALID_NOTIFICATIONID);

    const std::string lobby_id = join_over_fault_transport(
        host, client, faults, "explicit-destroy-with-migration", true);
    g_member_status_count = 0;
    g_simple_result = EOS_EResult::EOS_UnexpectedError;
    g_simple_callback_count = 0;

    EOS_Lobby_DestroyLobbyOptions destroy = {};
    destroy.ApiVersion = EOS_LOBBY_DESTROYLOBBY_API_LATEST;
    destroy.LobbyId = lobby_id.c_str();
    destroy.LocalUserId = host.me();
    host.lobby.destroy_lobby(&destroy, 0, on_simple);
    CHECK(g_simple_callback_count == 0);

    const lobby_fault_transport::ticket closed = faults.next(
        message_type::lobby_destroy, owner_id, client_id);
    REQUIRE(closed != 0);
    CHECK(faults.next(message_type::lobby_infos, owner_id, client_id) == 0);

    host.callbacks.tick();
    REQUIRE(g_simple_callback_count == 1);
    REQUIRE(g_simple_result == EOS_EResult::EOS_Success);
    REQUIRE(faults.deliver(closed));
    client.callbacks.tick();

    CHECK(g_member_status_count == 1);
    CHECK(g_member_status_lobby == lobby_id);
    CHECK(g_member_status_target == client.me());
    CHECK(g_member_status == EOS_ELobbyMemberStatus::EOS_LMS_CLOSED);

    EOS_Lobby_CopyLobbyDetailsHandleOptions copy = {};
    copy.ApiVersion = EOS_LOBBY_COPYLOBBYDETAILSHANDLE_API_LATEST;
    copy.LobbyId = lobby_id.c_str();
    copy.LocalUserId = client.me();
    EOS_HLobbyDetails details = reinterpret_cast<EOS_HLobbyDetails>(1);
    CHECK(client.lobby.copy_lobby_details_handle(&copy, &details) == EOS_EResult::EOS_NotFound);
    CHECK(details == 0);
    copy.LocalUserId = host.me();
    details = reinterpret_cast<EOS_HLobbyDetails>(1);
    CHECK(host.lobby.copy_lobby_details_handle(&copy, &details) == EOS_EResult::EOS_NotFound);
    CHECK(details == 0);
    CHECK(faults.pending_count() == 0);
    client.lobby.remove_notify(note);
}

TEST_CASE("invite-only authority rejects an ordinary serialized join without authorization") {
    lobby_fixture host;
    lobby_fixture client;
    const std::string owner_id = host.settings.product_user_id();
    const std::string client_id = client.settings.product_user_id();

    EOS_Lobby_CreateLobbyOptions create = {};
    create.ApiVersion = EOS_LOBBY_CREATELOBBY_API_LATEST;
    create.LocalUserId = host.me();
    create.MaxLobbyMembers = 4;
    create.PermissionLevel = EOS_ELobbyPermissionLevel::EOS_LPL_INVITEONLY;
    create.BucketId = "invite-admission";
    create.bAllowInvites = EOS_TRUE;
    create.bEnableJoinById = EOS_TRUE;
    host.lobby.create_lobby(&create, 0, on_create);
    host.callbacks.tick();
    REQUIRE(g_create_result == EOS_EResult::EOS_Success);
    const std::string lobby_id = g_lobby_id;

    make_known_peer(host, client_id);
    make_known_peer(client, owner_id);
    lobby_fault_transport faults;
    REQUIRE(faults.attach(host));
    REQUIRE(faults.attach(client));

    // Send a real router-serialized JoinLobby-shaped request with no invite or presence proof.
    lobby_join_request request;
    request.request_id = 700;
    request.lobby_id = lobby_id;
    request.incarnation = host.lobby.lobby_incarnation_for_test(lobby_id);
    request.by_id = false;
    request.member.user_id = client_id;
    byte_writer request_writer;
    serialize(request_writer, request);
    net_envelope request_envelope;
    request_envelope.type_tag = static_cast<u16>(message_type::lobby_join_request);
    request_envelope.source_id = client_id;
    request_envelope.dest_id = owner_id;
    request_envelope.game_id = client.settings.product_id();
    request_envelope.payload = request_writer.data();
    REQUIRE(client.network.send(request_envelope));

    const lobby_fault_transport::ticket request_ticket = faults.next(
        message_type::lobby_join_request, client_id, owner_id);
    REQUIRE(request_ticket != 0);
    REQUIRE(faults.deliver(request_ticket));
    const lobby_fault_transport::ticket response_ticket = faults.next(
        message_type::lobby_join_response, owner_id, client_id);
    REQUIRE(response_ticket != 0);
    const lobby_join_response response =
        decode_lobby_join_response_ticket(faults, response_ticket);
    CHECK(response.request_id == request.request_id);
    CHECK(response.reason == static_cast<i32>(EOS_EResult::EOS_Lobby_NotAllowed));
    CHECK_FALSE(response.has_infos);
    REQUIRE(faults.deliver(response_ticket));

    EOS_HLobbyDetails details = host.details_for(lobby_id);
    EOS_LobbyDetails_GetMemberCountOptions count = {};
    count.ApiVersion = EOS_LOBBYDETAILS_GETMEMBERCOUNT_API_LATEST;
    CHECK(host.lobby.details_member_count(details, &count) == 1);
    host.lobby.details_release(details);

    CHECK(faults.pending_count() == 0);
}

TEST_CASE("restricted JoinLobbyById fails closed without an invite authorization proof") {
    lobby_fixture host;
    EOS_Lobby_CreateLobbyOptions create = {};
    create.ApiVersion = EOS_LOBBY_CREATELOBBY_API_LATEST;
    create.LocalUserId = host.me();
    create.MaxLobbyMembers = 4;
    create.PermissionLevel = EOS_ELobbyPermissionLevel::EOS_LPL_INVITEONLY;
    create.BucketId = "native-invite";
    create.bAllowInvites = EOS_TRUE;
    create.bEnableJoinById = EOS_TRUE;
    host.lobby.create_lobby(&create, 0, on_create);
    host.callbacks.tick();
    REQUIRE(g_create_result == EOS_EResult::EOS_Success);
    const std::string lobby_id = g_lobby_id;
    const std::string owner_id = host.settings.product_user_id();

    lobby_fixture client;
    const std::string client_id = client.settings.product_user_id();
    make_known_peer(host, client_id);
    make_known_peer(client, owner_id);
    lobby_fault_transport faults;
    REQUIRE(faults.attach(host));
    REQUIRE(faults.attach(client));

    join_by_id_capture joined;
    EOS_Lobby_JoinLobbyByIdOptions join = {};
    join.ApiVersion = EOS_LOBBY_JOINLOBBYBYID_API_LATEST;
    join.LobbyId = lobby_id.c_str();
    join.LocalUserId = client.me();
    client.lobby.join_lobby_by_id(&join, &joined, on_join_by_id_capture);
    CHECK(joined.callback_count == 0);

    lobby_fault_transport::ticket ticket = faults.next(
        message_type::lobby_join_probe_request, client_id, owner_id);
    REQUIRE(ticket != 0);
    REQUIRE(faults.deliver(ticket));
    ticket = faults.next(message_type::lobby_join_probe_response, owner_id, client_id);
    REQUIRE(ticket != 0);
    REQUIRE(faults.deliver(ticket));
    CHECK(joined.callback_count == 0);
    client.callbacks.tick();

    CHECK(joined.callback_count == 1);
    CHECK(joined.result == EOS_EResult::EOS_Lobby_NotAllowed);
    CHECK(joined.lobby_id == lobby_id);
    EOS_HLobbyDetails details = host.details_for(lobby_id);
    EOS_LobbyDetails_GetMemberCountOptions count = {};
    count.ApiVersion = EOS_LOBBYDETAILS_GETMEMBERCOUNT_API_LATEST;
    CHECK(host.lobby.details_member_count(details, &count) == 1);
    host.lobby.details_release(details);
    CHECK(client.lobby.pending_operation_count() == 0);
    CHECK(faults.pending_count() == 0);
}

TEST_CASE("exact-id search does not disclose restricted lobbies without authorization") {
    const EOS_ELobbyPermissionLevel permissions[] = {
        EOS_ELobbyPermissionLevel::EOS_LPL_INVITEONLY,
        EOS_ELobbyPermissionLevel::EOS_LPL_JOINVIAPRESENCE};
    for (std::size_t p = 0; p < 2; ++p) {
        lobby_fixture host;
        const std::string lobby_id = host.host(
            p == 0 ? "restricted-invite" : "restricted-presence", 4, permissions[p]);
        REQUIRE(g_create_result == EOS_EResult::EOS_Success);
        const std::string owner_id = host.settings.product_user_id();

        lobby_fixture client;
        const std::string client_id = client.settings.product_user_id();
        make_known_peer(host, client_id);
        make_known_peer(client, owner_id);
        lobby_fault_transport faults;
        REQUIRE(faults.attach(host));
        REQUIRE(faults.attach(client));

        EOS_Lobby_CreateLobbySearchOptions create_search = {};
        create_search.ApiVersion = EOS_LOBBY_CREATELOBBYSEARCH_API_LATEST;
        create_search.MaxResults = 1;
        EOS_HLobbySearch search = 0;
        REQUIRE(client.lobby.create_lobby_search(&create_search, &search) ==
                EOS_EResult::EOS_Success);
        EOS_LobbySearch_SetLobbyIdOptions exact = {};
        exact.ApiVersion = EOS_LOBBYSEARCH_SETLOBBYID_API_LATEST;
        exact.LobbyId = lobby_id.c_str();
        REQUIRE(client.lobby.search_set_lobby_id(search, &exact) == EOS_EResult::EOS_Success);
        EOS_LobbySearch_FindOptions find = {};
        find.ApiVersion = EOS_LOBBYSEARCH_FIND_API_LATEST;
        find.LocalUserId = client.me();
        g_find_callback_count = 0;
        client.lobby.search_find(search, &find, 0, on_find);
        lobby_fault_transport::ticket ticket = faults.next(
            message_type::lobby_search, client_id, owner_id);
        REQUIRE(ticket != 0);
        REQUIRE(faults.deliver(ticket));
        ticket = faults.next(message_type::lobby_search_response, owner_id, client_id);
        REQUIRE(ticket != 0);
        REQUIRE(faults.deliver(ticket));
        client.callbacks.tick();
        REQUIRE(g_find_callback_count == 1);
        REQUIRE(g_find_result == EOS_EResult::EOS_Success);
        REQUIRE(client.lobby.search_result_count(search) == 0);

        EOS_HLobbyDetails host_details = host.details_for(lobby_id);
        EOS_LobbyDetails_GetMemberCountOptions count = {};
        count.ApiVersion = EOS_LOBBYDETAILS_GETMEMBERCOUNT_API_LATEST;
        CHECK(host.lobby.details_member_count(host_details, &count) == 1);
        host.lobby.details_release(host_details);
        CHECK(client.lobby.pending_operation_count() == 0);
        CHECK(faults.pending_count() == 0);
        client.lobby.search_release(search);
    }
}

TEST_CASE("target-user search cannot disclose a restricted JoinLobbyById bearer") {
    const EOS_ELobbyPermissionLevel permissions[] = {
        EOS_ELobbyPermissionLevel::EOS_LPL_INVITEONLY,
        EOS_ELobbyPermissionLevel::EOS_LPL_JOINVIAPRESENCE};
    for (std::size_t p = 0; p < 2; ++p) {
        lobby_fixture host;
        EOS_Lobby_CreateLobbyOptions create = {};
        create.ApiVersion = EOS_LOBBY_CREATELOBBY_API_LATEST;
        create.LocalUserId = host.me();
        create.MaxLobbyMembers = 4;
        create.PermissionLevel = permissions[p];
        create.BucketId = p == 0 ? "hidden-invite" : "hidden-presence";
        create.bEnableJoinById = EOS_TRUE;
        host.lobby.create_lobby(&create, 0, on_create);
        host.callbacks.tick();
        REQUIRE(g_create_result == EOS_EResult::EOS_Success);
        const std::string owner_id = host.settings.product_user_id();

        lobby_fixture client;
        const std::string client_id = client.settings.product_user_id();
        make_known_peer(host, client_id);
        make_known_peer(client, owner_id);
        lobby_fault_transport faults;
        REQUIRE(faults.attach(host));
        REQUIRE(faults.attach(client));

        EOS_Lobby_CreateLobbySearchOptions create_search = {};
        create_search.ApiVersion = EOS_LOBBY_CREATELOBBYSEARCH_API_LATEST;
        create_search.MaxResults = 10;
        EOS_HLobbySearch search = 0;
        REQUIRE(client.lobby.create_lobby_search(&create_search, &search) ==
                EOS_EResult::EOS_Success);
        EOS_LobbySearch_SetTargetUserIdOptions target = {};
        target.ApiVersion = EOS_LOBBYSEARCH_SETTARGETUSERID_API_LATEST;
        target.TargetUserId = host.me();
        REQUIRE(client.lobby.search_set_target_user(search, &target) == EOS_EResult::EOS_Success);
        EOS_LobbySearch_FindOptions find = {};
        find.ApiVersion = EOS_LOBBYSEARCH_FIND_API_LATEST;
        find.LocalUserId = client.me();
        g_find_callback_count = 0;
        client.lobby.search_find(search, &find, 0, on_find);
        lobby_fault_transport::ticket ticket = faults.next(
            message_type::lobby_search, client_id, owner_id);
        REQUIRE(ticket != 0);
        REQUIRE(faults.deliver(ticket));
        ticket = faults.next(message_type::lobby_search_response, owner_id, client_id);
        REQUIRE(ticket != 0);
        REQUIRE(faults.deliver(ticket));
        client.callbacks.tick();

        CHECK(g_find_callback_count == 1);
        CHECK(g_find_result == EOS_EResult::EOS_Success);
        CHECK(client.lobby.search_result_count(search) == 0);
        CHECK(faults.pending_count() == 0);
        client.lobby.search_release(search);
    }
}

struct accepted_join_capture {
    EOS_UI_EventId event = 0;
    int callback_count = 0;
};

void EOS_CALL on_join_accepted_capture(const EOS_Lobby_JoinLobbyAcceptedCallbackInfo* info) {
    accepted_join_capture* capture = static_cast<accepted_join_capture*>(info->ClientData);
    REQUIRE(capture != 0);
    capture->event = info->UiEventId;
    ++capture->callback_count;
}

void EOS_CALL on_join_capture(const EOS_Lobby_JoinLobbyCallbackInfo* info) {
    join_by_id_capture* capture = static_cast<join_by_id_capture*>(info->ClientData);
    REQUIRE(capture != 0);
    capture->result = info->ResultCode;
    capture->lobby_id = info->LobbyId != 0 ? info->LobbyId : "";
    ++capture->callback_count;
}

void connect_over_fault_transport(lobby_fixture& host, lobby_fixture& client,
                                  lobby_fault_transport& faults) {
    make_known_peer(host, client.settings.product_user_id());
    make_known_peer(client, host.settings.product_user_id());
    REQUIRE(faults.attach(host));
    REQUIRE(faults.attach(client));
}

void set_permission_level(lobby_fixture& host, const std::string& lobby_id,
                          EOS_ELobbyPermissionLevel level) {
    EOS_Lobby_UpdateLobbyModificationOptions open = {};
    open.ApiVersion = EOS_LOBBY_UPDATELOBBYMODIFICATION_API_LATEST;
    open.LobbyId = lobby_id.c_str();
    open.LocalUserId = host.me();
    EOS_HLobbyModification modification = 0;
    REQUIRE(host.lobby.update_lobby_modification(&open, &modification) ==
            EOS_EResult::EOS_Success);
    EOS_LobbyModification_SetPermissionLevelOptions permission = {};
    permission.ApiVersion = EOS_LOBBYMODIFICATION_SETPERMISSIONLEVEL_API_LATEST;
    permission.PermissionLevel = level;
    REQUIRE(host.lobby.modification_set_permission_level(modification, &permission) ==
            EOS_EResult::EOS_Success);
    EOS_Lobby_UpdateLobbyOptions update = {};
    update.ApiVersion = EOS_LOBBY_UPDATELOBBY_API_LATEST;
    update.LobbyModificationHandle = modification;
    host.lobby.update_lobby(&update, 0, on_update_lobby);
    host.callbacks.tick();
    REQUIRE(g_simple_result == EOS_EResult::EOS_Success);
    host.lobby.modification_release(modification);
}

// Accept a join to the host outside the game and return what the game is told about it.
accepted_join_capture accept_join(lobby_fixture& host, lobby_fixture& client,
                                  lobby_fault_transport& faults) {
    const std::string owner_id = host.settings.product_user_id();
    const std::string client_id = client.settings.product_user_id();
    accepted_join_capture accepted;
    EOS_Lobby_AddNotifyJoinLobbyAcceptedOptions notify = {};
    notify.ApiVersion = EOS_LOBBY_ADDNOTIFYJOINLOBBYACCEPTED_API_LATEST;
    const EOS_NotificationId note = client.lobby.add_notify_join_lobby_accepted(
        &notify, &accepted, on_join_accepted_capture);
    REQUIRE(note != EOS_INVALID_NOTIFICATIONID);

    client.lobby.begin_join_accept(host.me(), client.me());
    lobby_fault_transport::ticket ticket = faults.next(
        message_type::lobby_search, client_id, owner_id);
    REQUIRE(ticket != 0);
    REQUIRE(faults.deliver(ticket));
    ticket = faults.next(message_type::lobby_search_response, owner_id, client_id);
    REQUIRE(ticket != 0);
    REQUIRE(faults.deliver(ticket));
    client.callbacks.tick();
    client.lobby.remove_notify(note);
    return accepted;
}

// Join through a details handle and return the host's verdict, before any acknowledgement.
lobby_join_response join_through_details(lobby_fixture& host, lobby_fixture& client,
                                         lobby_fault_transport& faults,
                                         EOS_HLobbyDetails details,
                                         join_by_id_capture& joined) {
    const std::string owner_id = host.settings.product_user_id();
    const std::string client_id = client.settings.product_user_id();
    EOS_Lobby_JoinLobbyOptions join = {};
    join.ApiVersion = EOS_LOBBY_JOINLOBBY_API_LATEST;
    join.LobbyDetailsHandle = details;
    join.LocalUserId = client.me();
    client.lobby.join_lobby(&join, &joined, on_join_capture);
    client.lobby.details_release(details);

    lobby_fault_transport::ticket ticket = faults.next(
        message_type::lobby_join_request, client_id, owner_id);
    REQUIRE(ticket != 0);
    REQUIRE(faults.deliver(ticket));
    ticket = faults.next(message_type::lobby_join_response, owner_id, client_id);
    REQUIRE(ticket != 0);
    const lobby_join_response verdict = decode_lobby_join_response_ticket(faults, ticket);
    REQUIRE(faults.deliver(ticket));
    return verdict;
}

EOS_HLobbyDetails details_for_event(lobby_fixture& client, EOS_UI_EventId event) {
    EOS_Lobby_CopyLobbyDetailsHandleByUiEventIdOptions copy = {};
    copy.ApiVersion = EOS_LOBBY_COPYLOBBYDETAILSHANDLEBYUIEVENTID_API_LATEST;
    copy.UiEventId = event;
    EOS_HLobbyDetails details = 0;
    REQUIRE(client.lobby.copy_lobby_details_by_ui_event(&copy, &details) ==
            EOS_EResult::EOS_Success);
    return details;
}

TEST_CASE("an accepted join finds a join-via-presence lobby without its roster") {
    lobby_fixture host;
    lobby_fixture client;
    const std::string lobby_id = host.host(
        "accept-presence", 4, EOS_ELobbyPermissionLevel::EOS_LPL_JOINVIAPRESENCE);
    REQUIRE(g_create_result == EOS_EResult::EOS_Success);
    lobby_fault_transport faults;
    connect_over_fault_transport(host, client, faults);

    const accepted_join_capture accepted = accept_join(host, client, faults);
    CHECK(accepted.callback_count == 1);
    const ui_event_store::entry* event = client.events.find(
        accepted.event, ui_event_store::route_lobby);
    REQUIRE(event != 0);
    CHECK(event->infos.lobby_id == lobby_id);
    CHECK(event->infos.owner_id == host.settings.product_user_id());
    CHECK(event->infos.available_slots == 3);
    CHECK(event->infos.members.empty());
    CHECK(faults.pending_count() == 0);
}

TEST_CASE("an accepted join is admitted to a join-via-presence lobby") {
    lobby_fixture host;
    lobby_fixture client;
    // Public until the accept is answered, so the join request alone decides this case.
    const std::string lobby_id = host.host(
        "accept-admission", 4, EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED);
    lobby_fault_transport faults;
    connect_over_fault_transport(host, client, faults);
    const accepted_join_capture accepted = accept_join(host, client, faults);
    REQUIRE(accepted.callback_count == 1);
    set_permission_level(host, lobby_id, EOS_ELobbyPermissionLevel::EOS_LPL_JOINVIAPRESENCE);

    join_by_id_capture joined;
    const lobby_join_response verdict = join_through_details(
        host, client, faults, details_for_event(client, accepted.event), joined);
    REQUIRE(verdict.reason == static_cast<i32>(EOS_EResult::EOS_Success));
    complete_join_ack(host, client, faults);
    client.callbacks.tick();
    CHECK(joined.callback_count == 1);
    CHECK(joined.result == EOS_EResult::EOS_Success);
    CHECK(joined.lobby_id == lobby_id);

    EOS_HLobbyDetails details = client.details_for(lobby_id);
    EOS_LobbyDetails_GetMemberCountOptions count = {};
    count.ApiVersion = EOS_LOBBYDETAILS_GETMEMBERCOUNT_API_LATEST;
    CHECK(client.lobby.details_member_count(details, &count) == 2);
    client.lobby.details_release(details);
    CHECK(faults.pending_count() == 0);
}

TEST_CASE("a details handle from an accepted join stays the copy it was") {
    lobby_fixture host;
    lobby_fixture client;
    const std::string lobby_id = host.host(
        "accept-copy", 4, EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED);
    lobby_fault_transport faults;
    connect_over_fault_transport(host, client, faults);
    const accepted_join_capture accepted = accept_join(host, client, faults);
    REQUIRE(accepted.callback_count == 1);
    EOS_HLobbyDetails kept = details_for_event(client, accepted.event);

    join_by_id_capture joined;
    join_through_details(host, client, faults, details_for_event(client, accepted.event), joined);
    complete_join_ack(host, client, faults);
    client.callbacks.tick();
    REQUIRE(joined.result == EOS_EResult::EOS_Success);

    EOS_LobbyDetails_GetMemberCountOptions count = {};
    count.ApiVersion = EOS_LOBBYDETAILS_GETMEMBERCOUNT_API_LATEST;
    CHECK(client.lobby.details_member_count(kept, &count) == 0);
    client.lobby.details_release(kept);
    EOS_HLobbyDetails live = client.details_for(lobby_id);
    CHECK(client.lobby.details_member_count(live, &count) == 2);
    client.lobby.details_release(live);
}

TEST_CASE("an accepted join neither finds nor enters an invite-only lobby") {
    lobby_fixture host;
    lobby_fixture client;
    const std::string lobby_id = host.host(
        "accept-invite", 4, EOS_ELobbyPermissionLevel::EOS_LPL_INVITEONLY);
    lobby_fault_transport faults;
    connect_over_fault_transport(host, client, faults);
    CHECK(accept_join(host, client, faults).callback_count == 0);
    CHECK(client.events.live_count() == 0);

    set_permission_level(host, lobby_id, EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED);
    const accepted_join_capture accepted = accept_join(host, client, faults);
    REQUIRE(accepted.callback_count == 1);
    set_permission_level(host, lobby_id, EOS_ELobbyPermissionLevel::EOS_LPL_INVITEONLY);

    join_by_id_capture joined;
    const lobby_join_response verdict = join_through_details(
        host, client, faults, details_for_event(client, accepted.event), joined);
    CHECK(verdict.reason == static_cast<i32>(EOS_EResult::EOS_Lobby_NotAllowed));
    CHECK_FALSE(verdict.has_infos);
    client.callbacks.tick();
    CHECK(joined.callback_count == 1);
    CHECK(joined.result == EOS_EResult::EOS_Lobby_NotAllowed);
    CHECK(faults.pending_count() == 0);
}

TEST_CASE("an accept claim opens neither a search by id nor a join by id") {
    lobby_fixture host;
    lobby_fixture client;
    const std::string lobby_id = create_joinable_lobby(host, "accept-by-id");
    set_permission_level(host, lobby_id, EOS_ELobbyPermissionLevel::EOS_LPL_JOINVIAPRESENCE);
    lobby_fault_transport faults;
    connect_over_fault_transport(host, client, faults);
    const std::string owner_id = host.settings.product_user_id();
    const std::string client_id = client.settings.product_user_id();

    lobby_search query;
    query.search_id = "by-id";
    query.lobby_id = lobby_id;
    query.by_accept = true;
    query.max_results = 1;
    inject_message(host, message_type::lobby_search, client_id, query);
    CHECK(faults.next(message_type::lobby_search_response, owner_id, client_id) == 0);

    lobby_join_request request;
    request.request_id = 700;
    request.lobby_id = lobby_id;
    request.incarnation = host.lobby.lobby_incarnation_for_test(lobby_id);
    request.by_id = true;
    request.by_accept = true;
    request.member.user_id = client_id;
    inject_message(host, message_type::lobby_join_request, client_id, request);
    const lobby_fault_transport::ticket ticket = faults.next(
        message_type::lobby_join_response, owner_id, client_id);
    REQUIRE(ticket != 0);
    const lobby_join_response verdict = decode_lobby_join_response_ticket(faults, ticket);
    CHECK(verdict.reason == static_cast<i32>(EOS_EResult::EOS_Lobby_NotAllowed));
    CHECK_FALSE(verdict.has_infos);
}

TEST_CASE("a searched details handle does not enter a join-via-presence lobby") {
    lobby_fixture host;
    lobby_fixture client;
    const std::string lobby_id = host.host(
        "search-presence", 4, EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED);
    lobby_fault_transport faults;
    connect_over_fault_transport(host, client, faults);
    const std::string owner_id = host.settings.product_user_id();
    const std::string client_id = client.settings.product_user_id();

    EOS_Lobby_CreateLobbySearchOptions create_search = {};
    create_search.ApiVersion = EOS_LOBBY_CREATELOBBYSEARCH_API_LATEST;
    create_search.MaxResults = 1;
    EOS_HLobbySearch search = 0;
    REQUIRE(client.lobby.create_lobby_search(&create_search, &search) ==
            EOS_EResult::EOS_Success);
    EOS_LobbySearch_SetTargetUserIdOptions target = {};
    target.ApiVersion = EOS_LOBBYSEARCH_SETTARGETUSERID_API_LATEST;
    target.TargetUserId = host.me();
    REQUIRE(client.lobby.search_set_target_user(search, &target) == EOS_EResult::EOS_Success);
    EOS_LobbySearch_FindOptions find = {};
    find.ApiVersion = EOS_LOBBYSEARCH_FIND_API_LATEST;
    find.LocalUserId = client.me();
    client.lobby.search_find(search, &find, 0, on_find);
    lobby_fault_transport::ticket ticket = faults.next(
        message_type::lobby_search, client_id, owner_id);
    REQUIRE(ticket != 0);
    REQUIRE(faults.deliver(ticket));
    ticket = faults.next(message_type::lobby_search_response, owner_id, client_id);
    REQUIRE(ticket != 0);
    REQUIRE(faults.deliver(ticket));
    client.callbacks.tick();
    REQUIRE(client.lobby.search_result_count(search) == 1);
    EOS_LobbySearch_CopySearchResultByIndexOptions copy = {};
    copy.ApiVersion = EOS_LOBBYSEARCH_COPYSEARCHRESULTBYINDEX_API_LATEST;
    EOS_HLobbyDetails details = 0;
    REQUIRE(client.lobby.search_copy_result(search, &copy, &details) ==
            EOS_EResult::EOS_Success);
    client.lobby.search_release(search);
    set_permission_level(host, lobby_id, EOS_ELobbyPermissionLevel::EOS_LPL_JOINVIAPRESENCE);

    join_by_id_capture joined;
    const lobby_join_response verdict =
        join_through_details(host, client, faults, details, joined);
    CHECK(verdict.reason == static_cast<i32>(EOS_EResult::EOS_Lobby_NotAllowed));
    CHECK_FALSE(verdict.has_infos);
    client.callbacks.tick();
    CHECK(joined.result == EOS_EResult::EOS_Lobby_NotAllowed);
    CHECK(faults.pending_count() == 0);
}

TEST_CASE("target-user search asks authorities and finds a public lobby for an ordinary member") {
    lobby_fixture host;
    lobby_fixture member;
    lobby_fixture searcher;
    lobby_fault_transport faults;
    const std::string lobby_id =
        join_over_fault_transport(host, member, faults, "public-member-search");
    const std::string owner_id = host.settings.product_user_id();
    const std::string member_id = member.settings.product_user_id();

    const std::string searcher_id = searcher.settings.product_user_id();
    make_known_peer(searcher, owner_id);
    make_known_peer(searcher, member_id);
    make_known_peer(host, searcher_id);
    make_known_peer(member, searcher_id);
    REQUIRE(faults.attach(searcher));

    EOS_Lobby_CreateLobbySearchOptions create_search = {};
    create_search.ApiVersion = EOS_LOBBY_CREATELOBBYSEARCH_API_LATEST;
    create_search.MaxResults = 10;
    EOS_HLobbySearch search = 0;
    REQUIRE(searcher.lobby.create_lobby_search(&create_search, &search) ==
            EOS_EResult::EOS_Success);
    EOS_LobbySearch_SetTargetUserIdOptions target = {};
    target.ApiVersion = EOS_LOBBYSEARCH_SETTARGETUSERID_API_LATEST;
    target.TargetUserId = member.me();
    REQUIRE(searcher.lobby.search_set_target_user(search, &target) == EOS_EResult::EOS_Success);
    EOS_LobbySearch_FindOptions find = {};
    find.ApiVersion = EOS_LOBBYSEARCH_FIND_API_LATEST;
    find.LocalUserId = searcher.me();
    g_find_callback_count = 0;
    searcher.lobby.search_find(search, &find, 0, on_find);

    lobby_fault_transport::ticket host_query = faults.next(
        message_type::lobby_search, searcher_id, owner_id);
    lobby_fault_transport::ticket member_query = faults.next(
        message_type::lobby_search, searcher_id, member_id);
    REQUIRE(host_query != 0);
    REQUIRE(member_query != 0);
    REQUIRE(faults.deliver(host_query));
    REQUIRE(faults.deliver(member_query));
    lobby_fault_transport::ticket host_answer = faults.next(
        message_type::lobby_search_response, owner_id, searcher_id);
    lobby_fault_transport::ticket member_answer = faults.next(
        message_type::lobby_search_response, member_id, searcher_id);
    REQUIRE(host_answer != 0);
    REQUIRE(member_answer != 0);
    REQUIRE(faults.deliver(member_answer));
    CHECK(g_find_callback_count == 0);
    REQUIRE(faults.deliver(host_answer));
    searcher.callbacks.tick();

    CHECK(g_find_callback_count == 1);
    CHECK(g_find_result == EOS_EResult::EOS_Success);
    REQUIRE(searcher.lobby.search_result_count(search) == 1);
    EOS_LobbySearch_CopySearchResultByIndexOptions copy = {};
    copy.ApiVersion = EOS_LOBBYSEARCH_COPYSEARCHRESULTBYINDEX_API_LATEST;
    EOS_HLobbyDetails result = 0;
    REQUIRE(searcher.lobby.search_copy_result(search, &copy, &result) ==
            EOS_EResult::EOS_Success);
    EOS_LobbyDetails_Info* info = 0;
    REQUIRE(searcher.lobby.details_copy_info(result, &info) == EOS_EResult::EOS_Success);
    REQUIRE(info != 0);
    CHECK(std::string(info->LobbyId) == lobby_id);
    CHECK(info->LobbyOwnerUserId == host.me());
    release_lobby_details_info(info);
    searcher.lobby.details_release(result);
    searcher.lobby.search_release(search);
    CHECK(faults.pending_count() == 0);
}

TEST_CASE("overlapping owner modification handles merge disjoint setters") {
    lobby_fixture fx;
    const std::string lobby_id = fx.host(
        "overlapping-original", 4, EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED);
    EOS_HLobbyModification bucket_change = open_host_modification(fx, lobby_id);
    EOS_HLobbyModification capacity_change = open_host_modification(fx, lobby_id);

    EOS_LobbyModification_SetBucketIdOptions bucket = {};
    bucket.ApiVersion = EOS_LOBBYMODIFICATION_SETBUCKETID_API_LATEST;
    bucket.BucketId = "overlapping-updated";
    REQUIRE(fx.lobby.modification_set_bucket_id(bucket_change, &bucket) ==
            EOS_EResult::EOS_Success);
    EOS_LobbyModification_SetMaxMembersOptions capacity = {};
    capacity.ApiVersion = EOS_LOBBYMODIFICATION_SETMAXMEMBERS_API_LATEST;
    capacity.MaxMembers = 8;
    REQUIRE(fx.lobby.modification_set_max_members(capacity_change, &capacity) ==
            EOS_EResult::EOS_Success);

    commit_host_modification(fx, bucket_change);
    commit_host_modification(fx, capacity_change);

    EOS_HLobbyDetails details = fx.details_for(lobby_id);
    EOS_LobbyDetails_Info* info = 0;
    REQUIRE(fx.lobby.details_copy_info(details, &info) == EOS_EResult::EOS_Success);
    REQUIRE(info != 0);
    CHECK(std::string(info->BucketId) == "overlapping-updated");
    CHECK(info->MaxMembers == 8);
    release_lobby_details_info(info);
    fx.lobby.details_release(details);
}

TEST_CASE("self-promotion never demotes the local host lifecycle") {
    lobby_fixture fx;
    const std::string lobby_id = fx.host(
        "self-promotion", 4, EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED);
    g_simple_result = EOS_EResult::EOS_UnexpectedError;
    g_simple_callback_count = 0;

    EOS_Lobby_PromoteMemberOptions promote = {};
    promote.ApiVersion = EOS_LOBBY_PROMOTEMEMBER_API_LATEST;
    promote.LobbyId = lobby_id.c_str();
    promote.LocalUserId = fx.me();
    promote.TargetUserId = fx.me();
    fx.lobby.promote_member(&promote, 0, on_promote);
    CHECK(g_simple_callback_count == 0);
    fx.callbacks.tick();
    REQUIRE(g_simple_callback_count == 1);
    CHECK((g_simple_result == EOS_EResult::EOS_Success ||
           g_simple_result == EOS_EResult::EOS_InvalidParameters));

    EOS_HLobbyDetails details = fx.details_for(lobby_id);
    EOS_LobbyDetails_GetLobbyOwnerOptions owner = {};
    owner.ApiVersion = EOS_LOBBYDETAILS_GETLOBBYOWNER_API_LATEST;
    CHECK(fx.lobby.details_get_lobby_owner(details, &owner) == fx.me());
    fx.lobby.details_release(details);

    // Whatever it answers, the caller must still be the host.
    g_simple_result = EOS_EResult::EOS_UnexpectedError;
    g_simple_callback_count = 0;
    EOS_Lobby_DestroyLobbyOptions destroy = {};
    destroy.ApiVersion = EOS_LOBBY_DESTROYLOBBY_API_LATEST;
    destroy.LobbyId = lobby_id.c_str();
    destroy.LocalUserId = fx.me();
    fx.lobby.destroy_lobby(&destroy, 0, on_simple);
    fx.callbacks.tick();
    CHECK(g_simple_callback_count == 1);
    CHECK(g_simple_result == EOS_EResult::EOS_Success);
}

TEST_CASE("same-key lobby and owner-member attributes survive independent removal") {
    lobby_fixture fx;
    const std::string lobby_id = fx.host(
        "same-key-attributes", 4, EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED);
    EOS_LobbyModification_AddAttributeOptions add_lobby = {};
    add_lobby.ApiVersion = EOS_LOBBYMODIFICATION_ADDATTRIBUTE_API_LATEST;
    add_lobby.Visibility = EOS_ELobbyAttributeVisibility::EOS_LAT_PUBLIC;
    EOS_LobbyModification_AddMemberAttributeOptions add_member = {};
    add_member.ApiVersion = EOS_LOBBYMODIFICATION_ADDMEMBERATTRIBUTE_API_LATEST;
    add_member.Visibility = EOS_ELobbyAttributeVisibility::EOS_LAT_PUBLIC;
    EOS_Lobby_AttributeData lobby_value = string_attr("shared", "lobby-value");
    EOS_Lobby_AttributeData member_value = string_attr("shared", "member-value");
    add_lobby.Attribute = &lobby_value;
    add_member.Attribute = &member_value;

    EOS_HLobbyModification modification = open_host_modification(fx, lobby_id);
    REQUIRE(fx.lobby.modification_add_attribute(modification, &add_lobby) ==
            EOS_EResult::EOS_Success);
    REQUIRE(fx.lobby.modification_add_member_attribute(modification, &add_member) ==
            EOS_EResult::EOS_Success);
    commit_host_modification(fx, modification);

    EOS_LobbyDetails_CopyAttributeByKeyOptions copy_lobby = {};
    copy_lobby.ApiVersion = EOS_LOBBYDETAILS_COPYATTRIBUTEBYKEY_API_LATEST;
    copy_lobby.AttrKey = "shared";
    EOS_LobbyDetails_CopyMemberAttributeByKeyOptions copy_member = {};
    copy_member.ApiVersion = EOS_LOBBYDETAILS_COPYMEMBERATTRIBUTEBYKEY_API_LATEST;
    copy_member.TargetUserId = fx.me();
    copy_member.AttrKey = "shared";

    EOS_HLobbyDetails details = fx.details_for(lobby_id);
    EOS_Lobby_Attribute* copied_lobby = 0;
    EOS_Lobby_Attribute* copied_member = 0;
    REQUIRE(fx.lobby.details_copy_attribute_by_key(details, &copy_lobby, &copied_lobby) ==
            EOS_EResult::EOS_Success);
    REQUIRE(fx.lobby.details_copy_member_attribute_by_key(details, &copy_member,
                                                          &copied_member) ==
            EOS_EResult::EOS_Success);
    CHECK(std::string(copied_lobby->Data->Value.AsUtf8) == "lobby-value");
    CHECK(std::string(copied_member->Data->Value.AsUtf8) == "member-value");
    release_lobby_attribute(copied_lobby);
    release_lobby_attribute(copied_member);
    fx.lobby.details_release(details);

    modification = open_host_modification(fx, lobby_id);
    EOS_LobbyModification_RemoveAttributeOptions remove_lobby = {};
    remove_lobby.ApiVersion = EOS_LOBBYMODIFICATION_REMOVEATTRIBUTE_API_LATEST;
    remove_lobby.Key = "shared";
    REQUIRE(fx.lobby.modification_remove_attribute(modification, &remove_lobby) ==
            EOS_EResult::EOS_Success);
    commit_host_modification(fx, modification);

    details = fx.details_for(lobby_id);
    copied_lobby = reinterpret_cast<EOS_Lobby_Attribute*>(1);
    copied_member = 0;
    CHECK(fx.lobby.details_copy_attribute_by_key(details, &copy_lobby, &copied_lobby) ==
          EOS_EResult::EOS_NotFound);
    CHECK(copied_lobby == 0);
    REQUIRE(fx.lobby.details_copy_member_attribute_by_key(details, &copy_member,
                                                          &copied_member) ==
            EOS_EResult::EOS_Success);
    CHECK(std::string(copied_member->Data->Value.AsUtf8) == "member-value");
    release_lobby_attribute(copied_member);
    fx.lobby.details_release(details);

    modification = open_host_modification(fx, lobby_id);
    REQUIRE(fx.lobby.modification_add_attribute(modification, &add_lobby) ==
            EOS_EResult::EOS_Success);
    commit_host_modification(fx, modification);
    modification = open_host_modification(fx, lobby_id);
    EOS_LobbyModification_RemoveMemberAttributeOptions remove_member = {};
    remove_member.ApiVersion = EOS_LOBBYMODIFICATION_REMOVEMEMBERATTRIBUTE_API_LATEST;
    remove_member.Key = "shared";
    REQUIRE(fx.lobby.modification_remove_member_attribute(modification, &remove_member) ==
            EOS_EResult::EOS_Success);
    commit_host_modification(fx, modification);

    details = fx.details_for(lobby_id);
    copied_lobby = 0;
    copied_member = reinterpret_cast<EOS_Lobby_Attribute*>(1);
    REQUIRE(fx.lobby.details_copy_attribute_by_key(details, &copy_lobby, &copied_lobby) ==
            EOS_EResult::EOS_Success);
    CHECK(std::string(copied_lobby->Data->Value.AsUtf8) == "lobby-value");
    CHECK(fx.lobby.details_copy_member_attribute_by_key(details, &copy_member,
                                                        &copied_member) ==
          EOS_EResult::EOS_NotFound);
    CHECK(copied_member == 0);
    release_lobby_attribute(copied_lobby);
    fx.lobby.details_release(details);
}

TEST_CASE("private host lobby attributes stay local across exact search and serialized join") {
    lobby_fixture host;
    EOS_Lobby_CreateLobbyOptions host_options = {};
    host_options.ApiVersion = EOS_LOBBY_CREATELOBBY_API_LATEST;
    host_options.LocalUserId = host.me();
    host_options.MaxLobbyMembers = 4;
    host_options.PermissionLevel = EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED;
    host_options.BucketId = "private-lobby-overlay";
    host_options.bAllowInvites = EOS_FALSE;
    host_options.bPresenceEnabled = EOS_TRUE;
    host_options.bEnableRTCRoom = EOS_TRUE;
    host_options.bEnableJoinById = EOS_TRUE;
    host.lobby.create_lobby(&host_options, 0, on_create);
    host.callbacks.tick();
    REQUIRE(g_create_result == EOS_EResult::EOS_Success);
    const std::string lobby_id = g_lobby_id;

    const char* private_key = "host-private-key";
    const char* private_value = "host-only-private-lobby-7bb95b";
    EOS_HLobbyModification modification = open_host_modification(host, lobby_id);
    EOS_Lobby_AttributeData private_data = string_attr(private_key, private_value);
    EOS_LobbyModification_AddAttributeOptions add = {};
    add.ApiVersion = EOS_LOBBYMODIFICATION_ADDATTRIBUTE_API_LATEST;
    add.Attribute = &private_data;
    add.Visibility = EOS_ELobbyAttributeVisibility::EOS_LAT_PRIVATE;
    REQUIRE(host.lobby.modification_add_attribute(modification, &add) ==
            EOS_EResult::EOS_Success);
    commit_host_modification(host, modification);

    EOS_LobbyDetails_CopyAttributeByKeyOptions copy_private = {};
    copy_private.ApiVersion = EOS_LOBBYDETAILS_COPYATTRIBUTEBYKEY_API_LATEST;
    copy_private.AttrKey = private_key;
    EOS_HLobbyDetails host_details = host.details_for(lobby_id);
    REQUIRE(host.lobby.details_attribute_count(host_details) == 1);
    EOS_Lobby_Attribute* copied = 0;
    REQUIRE(host.lobby.details_copy_attribute_by_key(host_details, &copy_private, &copied) ==
            EOS_EResult::EOS_Success);
    REQUIRE(copied != 0);
    CHECK(copied->Visibility == EOS_ELobbyAttributeVisibility::EOS_LAT_PRIVATE);
    CHECK(std::string(copied->Data->Value.AsUtf8) == private_value);
    release_lobby_attribute(copied);
    host.lobby.details_release(host_details);

    lobby_fixture client;
    const std::string owner_id = host.settings.product_user_id();
    const std::string client_id = client.settings.product_user_id();
    REQUIRE(owner_id != client_id);
    make_known_peer(host, client_id);
    make_known_peer(client, owner_id);
    lobby_fault_transport faults;
    REQUIRE(faults.attach(host));
    REQUIRE(faults.attach(client));

    EOS_Lobby_CreateLobbySearchOptions create_search = {};
    create_search.ApiVersion = EOS_LOBBY_CREATELOBBYSEARCH_API_LATEST;
    create_search.MaxResults = 10;
    EOS_HLobbySearch search = 0;
    REQUIRE(client.lobby.create_lobby_search(&create_search, &search) ==
            EOS_EResult::EOS_Success);
    EOS_LobbySearch_SetLobbyIdOptions exact = {};
    exact.ApiVersion = EOS_LOBBYSEARCH_SETLOBBYID_API_LATEST;
    exact.LobbyId = lobby_id.c_str();
    REQUIRE(client.lobby.search_set_lobby_id(search, &exact) == EOS_EResult::EOS_Success);
    EOS_LobbySearch_FindOptions find = {};
    find.ApiVersion = EOS_LOBBYSEARCH_FIND_API_LATEST;
    find.LocalUserId = client.me();
    g_find_callback_count = 0;
    g_find_result = EOS_EResult::EOS_UnexpectedError;
    client.lobby.search_find(search, &find, 0, on_find);

    const lobby_fault_transport::ticket search_request = faults.next(
        message_type::lobby_search, client_id, owner_id);
    REQUIRE(search_request != 0);
    REQUIRE(faults.deliver(search_request));
    const lobby_fault_transport::ticket search_response = faults.next(
        message_type::lobby_search_response, owner_id, client_id);
    REQUIRE(search_response != 0);
    const std::vector<u8> search_bytes = faults.serialized(search_response);
    REQUIRE_FALSE(search_bytes.empty());
    const std::string search_wire(search_bytes.begin(), search_bytes.end());
    CHECK(search_wire.find(private_value) == std::string::npos);
    CHECK(search_wire.find(private_key) == std::string::npos);
    REQUIRE(faults.deliver(search_response));
    client.callbacks.tick();
    REQUIRE(g_find_callback_count == 1);
    REQUIRE(g_find_result == EOS_EResult::EOS_Success);
    REQUIRE(client.lobby.search_result_count(search) == 1);

    EOS_LobbySearch_CopySearchResultByIndexOptions copy_result = {};
    copy_result.ApiVersion = EOS_LOBBYSEARCH_COPYSEARCHRESULTBYINDEX_API_LATEST;
    EOS_HLobbyDetails search_details = 0;
    REQUIRE(client.lobby.search_copy_result(search, &copy_result, &search_details) ==
            EOS_EResult::EOS_Success);
    CHECK(client.lobby.details_attribute_count(search_details) == 0);
    EOS_LobbyDetails_Info* advertised = 0;
    REQUIRE(client.lobby.details_copy_info(search_details, &advertised) == EOS_EResult::EOS_Success);
    CHECK(advertised->bAllowInvites == EOS_FALSE);
    CHECK(advertised->bAllowHostMigration == EOS_TRUE);
    CHECK(advertised->bPresenceEnabled == EOS_TRUE);
    CHECK(advertised->bRTCRoomEnabled == EOS_TRUE);
    CHECK(advertised->bAllowJoinById == EOS_TRUE);
    release_lobby_details_info(advertised);
    copied = reinterpret_cast<EOS_Lobby_Attribute*>(1);
    CHECK(client.lobby.details_copy_attribute_by_key(search_details, &copy_private, &copied) ==
          EOS_EResult::EOS_NotFound);
    CHECK(copied == 0);

    EOS_Lobby_JoinLobbyOptions join = {};
    join.ApiVersion = EOS_LOBBY_JOINLOBBY_API_LATEST;
    join.LobbyDetailsHandle = search_details;
    join.LocalUserId = client.me();
    g_create_result = EOS_EResult::EOS_UnexpectedError;
    g_lobby_id.clear();
    client.lobby.join_lobby(&join, 0, on_join_result);
    const lobby_fault_transport::ticket join_request = faults.next(
        message_type::lobby_join_request, client_id, owner_id);
    REQUIRE(join_request != 0);
    REQUIRE(faults.deliver(join_request));
    const lobby_fault_transport::ticket join_response = faults.next(
        message_type::lobby_join_response, owner_id, client_id);
    REQUIRE(join_response != 0);
    const lobby_join_response joined_snapshot =
        decode_lobby_join_response_ticket(faults, join_response);
    REQUIRE(joined_snapshot.reason == static_cast<i32>(EOS_EResult::EOS_Success));
    REQUIRE(joined_snapshot.has_infos);
    CHECK(joined_snapshot.infos.attributes.empty());
    const std::vector<u8> join_bytes = faults.serialized(join_response);
    REQUIRE_FALSE(join_bytes.empty());
    const std::string join_wire(join_bytes.begin(), join_bytes.end());
    CHECK(join_wire.find(private_value) == std::string::npos);
    CHECK(join_wire.find(private_key) == std::string::npos);
    REQUIRE(faults.deliver(join_response));
    complete_join_ack(host, client, faults);
    client.callbacks.tick();
    REQUIRE(g_create_result == EOS_EResult::EOS_Success);
    REQUIRE(g_lobby_id == lobby_id);

    EOS_HLobbyDetails client_details = client.details_for(lobby_id);
    CHECK(client.lobby.details_attribute_count(client_details) == 0);
    copied = reinterpret_cast<EOS_Lobby_Attribute*>(1);
    CHECK(client.lobby.details_copy_attribute_by_key(client_details, &copy_private, &copied) ==
          EOS_EResult::EOS_NotFound);
    CHECK(copied == 0);
    client.lobby.details_release(client_details);

    // Joining a peer must not destroy the owner's local overlay either.
    host_details = host.details_for(lobby_id);
    copied = 0;
    REQUIRE(host.lobby.details_copy_attribute_by_key(host_details, &copy_private, &copied) ==
            EOS_EResult::EOS_Success);
    CHECK(std::string(copied->Data->Value.AsUtf8) == private_value);
    release_lobby_attribute(copied);
    host.lobby.details_release(host_details);

    client.lobby.details_release(search_details);
    client.lobby.search_release(search);
    CHECK(faults.pending_count() == 0);
}

TEST_CASE("an old same-id search result cannot borrow a recreated lobby private overlay") {
    lobby_fixture host;
    const std::string lobby_id = "old-search-private-overlay";
    create_joinable_lobby(host, "old-search-incarnation", lobby_id.c_str());
    const u64 old_incarnation = host.lobby.lobby_incarnation_for_test(lobby_id);

    EOS_Lobby_CreateLobbySearchOptions create_search = {};
    create_search.ApiVersion = EOS_LOBBY_CREATELOBBYSEARCH_API_LATEST;
    create_search.MaxResults = 1;
    EOS_HLobbySearch search = 0;
    REQUIRE(host.lobby.create_lobby_search(&create_search, &search) ==
            EOS_EResult::EOS_Success);
    EOS_LobbySearch_SetLobbyIdOptions exact = {};
    exact.ApiVersion = EOS_LOBBYSEARCH_SETLOBBYID_API_LATEST;
    exact.LobbyId = lobby_id.c_str();
    REQUIRE(host.lobby.search_set_lobby_id(search, &exact) == EOS_EResult::EOS_Success);
    EOS_LobbySearch_FindOptions find = {};
    find.ApiVersion = EOS_LOBBYSEARCH_FIND_API_LATEST;
    find.LocalUserId = host.me();
    g_find_callback_count = 0;
    host.lobby.search_find(search, &find, 0, on_find);
    host.callbacks.tick();
    REQUIRE(g_find_callback_count == 1);
    REQUIRE(g_find_result == EOS_EResult::EOS_Success);
    REQUIRE(host.lobby.search_result_count(search) == 1);

    EOS_Lobby_DestroyLobbyOptions destroy = {};
    destroy.ApiVersion = EOS_LOBBY_DESTROYLOBBY_API_LATEST;
    destroy.LobbyId = lobby_id.c_str();
    destroy.LocalUserId = host.me();
    host.lobby.destroy_lobby(&destroy, 0, on_simple);
    host.callbacks.tick();
    REQUIRE(g_simple_result == EOS_EResult::EOS_Success);
    create_joinable_lobby(host, "new-search-incarnation", lobby_id.c_str());
    REQUIRE(host.lobby.lobby_incarnation_for_test(lobby_id) != old_incarnation);

    const char* private_key = "new-incarnation-only";
    const char* private_value = "must-not-overlay-old-search";
    EOS_HLobbyModification modification = open_host_modification(host, lobby_id);
    EOS_Lobby_AttributeData private_data = string_attr(private_key, private_value);
    EOS_LobbyModification_AddAttributeOptions add = {};
    add.ApiVersion = EOS_LOBBYMODIFICATION_ADDATTRIBUTE_API_LATEST;
    add.Attribute = &private_data;
    add.Visibility = EOS_ELobbyAttributeVisibility::EOS_LAT_PRIVATE;
    REQUIRE(host.lobby.modification_add_attribute(modification, &add) ==
            EOS_EResult::EOS_Success);
    commit_host_modification(host, modification);

    EOS_LobbySearch_CopySearchResultByIndexOptions copy = {};
    copy.ApiVersion = EOS_LOBBYSEARCH_COPYSEARCHRESULTBYINDEX_API_LATEST;
    EOS_HLobbyDetails old_result = 0;
    REQUIRE(host.lobby.search_copy_result(search, &copy, &old_result) ==
            EOS_EResult::EOS_Success);
    CHECK(host.lobby.details_attribute_count(old_result) == 0);
    EOS_LobbyDetails_CopyAttributeByKeyOptions copy_private = {};
    copy_private.ApiVersion = EOS_LOBBYDETAILS_COPYATTRIBUTEBYKEY_API_LATEST;
    copy_private.AttrKey = private_key;
    EOS_Lobby_Attribute* copied = reinterpret_cast<EOS_Lobby_Attribute*>(1);
    CHECK(host.lobby.details_copy_attribute_by_key(old_result, &copy_private, &copied) ==
          EOS_EResult::EOS_NotFound);
    CHECK(copied == 0);

    host.lobby.details_release(old_result);
    host.lobby.search_release(search);
}

TEST_CASE("mixed member updates serialize only public data and commit private data on success") {
    lobby_fixture host;
    lobby_fixture client;
    lobby_fault_transport faults;
    const std::string owner_id = host.settings.product_user_id();
    const std::string client_id = client.settings.product_user_id();
    const std::string lobby_id = join_over_fault_transport(
        host, client, faults, "private-member-overlay", true);

    const char* public_key = "member-public-state";
    const char* public_value = "wire-public-ready-5c";
    const char* private_key = "member-private-token";
    const char* private_value = "wire-private-secret-f9";
    EOS_HLobbyModification modification = open_host_modification(client, lobby_id);
    EOS_LobbyModification_AddMemberAttributeOptions add_member = {};
    add_member.ApiVersion = EOS_LOBBYMODIFICATION_ADDMEMBERATTRIBUTE_API_LATEST;
    EOS_Lobby_AttributeData public_data = string_attr(public_key, public_value);
    add_member.Attribute = &public_data;
    add_member.Visibility = EOS_ELobbyAttributeVisibility::EOS_LAT_PUBLIC;
    REQUIRE(client.lobby.modification_add_member_attribute(modification, &add_member) ==
            EOS_EResult::EOS_Success);
    EOS_Lobby_AttributeData private_data = string_attr(private_key, private_value);
    add_member.Attribute = &private_data;
    add_member.Visibility = EOS_ELobbyAttributeVisibility::EOS_LAT_PRIVATE;
    REQUIRE(client.lobby.modification_add_member_attribute(modification, &add_member) ==
            EOS_EResult::EOS_Success);

    g_simple_result = EOS_EResult::EOS_UnexpectedError;
    g_simple_callback_count = 0;
    EOS_Lobby_UpdateLobbyOptions update = {};
    update.ApiVersion = EOS_LOBBY_UPDATELOBBY_API_LATEST;
    update.LobbyModificationHandle = modification;
    client.lobby.update_lobby(&update, 0, on_update_lobby);
    client.lobby.modification_release(modification);
    CHECK(g_simple_callback_count == 0);

    const lobby_fault_transport::ticket request = faults.next(
        message_type::lobby_member_update, client_id, owner_id);
    REQUIRE(request != 0);
    const std::vector<u8> request_bytes = faults.serialized(request);
    REQUIRE_FALSE(request_bytes.empty());
    const std::string request_wire(request_bytes.begin(), request_bytes.end());
    CHECK(request_wire.find(public_key) != std::string::npos);
    CHECK(request_wire.find(public_value) != std::string::npos);
    CHECK(request_wire.find(private_key) == std::string::npos);
    CHECK(request_wire.find(private_value) == std::string::npos);

    // Neither local value commits optimistically before the authority accepts the public record.
    EOS_LobbyDetails_CopyMemberAttributeByKeyOptions copy = {};
    copy.ApiVersion = EOS_LOBBYDETAILS_COPYMEMBERATTRIBUTEBYKEY_API_LATEST;
    copy.TargetUserId = client.me();
    EOS_HLobbyDetails details = client.details_for(lobby_id);
    EOS_Lobby_Attribute* copied = reinterpret_cast<EOS_Lobby_Attribute*>(1);
    copy.AttrKey = public_key;
    CHECK(client.lobby.details_copy_member_attribute_by_key(details, &copy, &copied) ==
          EOS_EResult::EOS_NotFound);
    CHECK(copied == 0);
    copied = reinterpret_cast<EOS_Lobby_Attribute*>(1);
    copy.AttrKey = private_key;
    CHECK(client.lobby.details_copy_member_attribute_by_key(details, &copy, &copied) ==
          EOS_EResult::EOS_NotFound);
    CHECK(copied == 0);
    client.lobby.details_release(details);

    REQUIRE(faults.deliver(request));
    const lobby_fault_transport::ticket response = faults.next(
        message_type::lobby_member_update_response, owner_id, client_id);
    const lobby_fault_transport::ticket broadcast = faults.next(
        message_type::lobby_infos, owner_id, client_id);
    REQUIRE(response != 0);
    REQUIRE(broadcast != 0);

    details = host.details_for(lobby_id);
    EOS_LobbyDetails_GetMemberAttributeCountOptions count = {};
    count.ApiVersion = EOS_LOBBYDETAILS_GETMEMBERATTRIBUTECOUNT_API_LATEST;
    count.TargetUserId = client.me();
    CHECK(host.lobby.details_member_attribute_count(details, &count) == 1);
    copied = 0;
    copy.AttrKey = public_key;
    REQUIRE(host.lobby.details_copy_member_attribute_by_key(details, &copy, &copied) ==
            EOS_EResult::EOS_Success);
    CHECK(copied->Visibility == EOS_ELobbyAttributeVisibility::EOS_LAT_PUBLIC);
    CHECK(std::string(copied->Data->Value.AsUtf8) == public_value);
    release_lobby_attribute(copied);
    copied = reinterpret_cast<EOS_Lobby_Attribute*>(1);
    copy.AttrKey = private_key;
    CHECK(host.lobby.details_copy_member_attribute_by_key(details, &copy, &copied) ==
          EOS_EResult::EOS_NotFound);
    CHECK(copied == 0);
    host.lobby.details_release(details);

    REQUIRE(faults.deliver(response));
    REQUIRE(faults.deliver(broadcast));
    client.callbacks.tick();
    REQUIRE(g_simple_callback_count == 1);
    REQUIRE(g_simple_result == EOS_EResult::EOS_Success);

    details = client.details_for(lobby_id);
    count.TargetUserId = client.me();
    CHECK(client.lobby.details_member_attribute_count(details, &count) == 2);
    copied = 0;
    copy.AttrKey = public_key;
    REQUIRE(client.lobby.details_copy_member_attribute_by_key(details, &copy, &copied) ==
            EOS_EResult::EOS_Success);
    CHECK(copied->Visibility == EOS_ELobbyAttributeVisibility::EOS_LAT_PUBLIC);
    CHECK(std::string(copied->Data->Value.AsUtf8) == public_value);
    release_lobby_attribute(copied);
    copied = 0;
    copy.AttrKey = private_key;
    REQUIRE(client.lobby.details_copy_member_attribute_by_key(details, &copy, &copied) ==
            EOS_EResult::EOS_Success);
    CHECK(copied->Visibility == EOS_ELobbyAttributeVisibility::EOS_LAT_PRIVATE);
    CHECK(std::string(copied->Data->Value.AsUtf8) == private_value);
    release_lobby_attribute(copied);
    count.TargetUserId = host.me();
    CHECK(client.lobby.details_member_attribute_count(details, &count) == 0);
    copy.TargetUserId = host.me();
    CHECK(client.lobby.details_copy_member_attribute_by_key(details, &copy, &copied) ==
          EOS_EResult::EOS_NotFound);
    count.TargetUserId = client.me();
    copy.TargetUserId = client.me();
    client.lobby.details_release(details);
    REQUIRE(faults.pending_count() == 0);

    const char* transitioned_value = "became-private-0de1";
    modification = open_host_modification(client, lobby_id);
    EOS_Lobby_AttributeData transitioned = string_attr(public_key, transitioned_value);
    add_member.Attribute = &transitioned;
    add_member.Visibility = EOS_ELobbyAttributeVisibility::EOS_LAT_PRIVATE;
    REQUIRE(client.lobby.modification_add_member_attribute(modification, &add_member) ==
            EOS_EResult::EOS_Success);
    g_simple_result = EOS_EResult::EOS_UnexpectedError;
    g_simple_callback_count = 0;
    update.LobbyModificationHandle = modification;
    client.lobby.update_lobby(&update, 0, on_update_lobby);
    client.lobby.modification_release(modification);

    const lobby_fault_transport::ticket transition_request = faults.next(
        message_type::lobby_member_update, client_id, owner_id);
    REQUIRE(transition_request != 0);
    const std::vector<u8> transition_bytes = faults.serialized(transition_request);
    REQUIRE_FALSE(transition_bytes.empty());
    const std::string transition_wire(transition_bytes.begin(), transition_bytes.end());
    CHECK(transition_wire.find(transitioned_value) == std::string::npos);
    CHECK(transition_wire.find(private_value) == std::string::npos);
    REQUIRE(faults.deliver(transition_request));
    const lobby_fault_transport::ticket transition_response = faults.next(
        message_type::lobby_member_update_response, owner_id, client_id);
    const lobby_fault_transport::ticket transition_broadcast = faults.next(
        message_type::lobby_infos, owner_id, client_id);
    REQUIRE(transition_response != 0);
    REQUIRE(transition_broadcast != 0);
    REQUIRE(faults.deliver(transition_response));
    REQUIRE(faults.deliver(transition_broadcast));
    client.callbacks.tick();
    REQUIRE(g_simple_callback_count == 1);
    REQUIRE(g_simple_result == EOS_EResult::EOS_Success);

    details = host.details_for(lobby_id);
    CHECK(host.lobby.details_member_attribute_count(details, &count) == 0);
    copied = reinterpret_cast<EOS_Lobby_Attribute*>(1);
    copy.AttrKey = public_key;
    CHECK(host.lobby.details_copy_member_attribute_by_key(details, &copy, &copied) ==
          EOS_EResult::EOS_NotFound);
    CHECK(copied == 0);
    host.lobby.details_release(details);

    details = client.details_for(lobby_id);
    CHECK(client.lobby.details_member_attribute_count(details, &count) == 2);
    copied = 0;
    copy.AttrKey = public_key;
    REQUIRE(client.lobby.details_copy_member_attribute_by_key(details, &copy, &copied) ==
            EOS_EResult::EOS_Success);
    CHECK(copied->Visibility == EOS_ELobbyAttributeVisibility::EOS_LAT_PRIVATE);
    CHECK(std::string(copied->Data->Value.AsUtf8) == transitioned_value);
    release_lobby_attribute(copied);
    copied = 0;
    copy.AttrKey = private_key;
    REQUIRE(client.lobby.details_copy_member_attribute_by_key(details, &copy, &copied) ==
            EOS_EResult::EOS_Success);
    CHECK(std::string(copied->Data->Value.AsUtf8) == private_value);
    release_lobby_attribute(copied);
    client.lobby.details_release(details);
    CHECK(faults.pending_count() == 0);
}

TEST_CASE("an unacknowledged accepted join expires without leaving a host ghost") {
    lobby_fixture host;
    lobby_fixture client;
    lobby_fault_transport faults;
    const std::string owner_id = host.settings.product_user_id();
    const std::string client_id = client.settings.product_user_id();
    const std::string lobby_id = create_joinable_lobby(host, "provisional-expiry");
    make_known_peer(host, client_id);
    make_known_peer(client, owner_id);
    REQUIRE(faults.attach(host));
    REQUIRE(faults.attach(client));

    join_by_id_capture joined;
    EOS_Lobby_JoinLobbyByIdOptions join = {};
    join.ApiVersion = EOS_LOBBY_JOINLOBBYBYID_API_LATEST;
    join.LobbyId = lobby_id.c_str();
    join.LocalUserId = client.me();
    client.lobby.join_lobby_by_id(&join, &joined, on_join_by_id_capture);

    const lobby_fault_transport::ticket probe = faults.next(
        message_type::lobby_join_probe_request, client_id, owner_id);
    REQUIRE(probe != 0);
    REQUIRE(faults.deliver(probe));
    const lobby_fault_transport::ticket probe_response = faults.next(
        message_type::lobby_join_probe_response, owner_id, client_id);
    REQUIRE(probe_response != 0);
    REQUIRE(faults.deliver(probe_response));

    const lobby_fault_transport::ticket request = faults.next(
        message_type::lobby_join_request, client_id, owner_id);
    REQUIRE(request != 0);
    const lobby_fault_transport::ticket retry = faults.duplicate(request);
    REQUIRE(retry != 0);
    REQUIRE(faults.deliver(request));
    const lobby_fault_transport::ticket lost_response = faults.next(
        message_type::lobby_join_response, owner_id, client_id);
    REQUIRE(lost_response != 0);
    REQUIRE(faults.drop(lost_response));
    REQUIRE(host.lobby.provisional_join_count_for_test() == 1);

    EOS_HLobbyDetails details = host.details_for(lobby_id);
    EOS_LobbyDetails_GetMemberCountOptions count = {};
    count.ApiVersion = EOS_LOBBYDETAILS_GETMEMBERCOUNT_API_LATEST;
    REQUIRE(host.lobby.details_member_count(details, &count) == 2);
    host.lobby.details_release(details);

    host.lobby.expire_provisional_joins_for_test();
    REQUIRE(host.lobby.provisional_join_count_for_test() == 0);
    const lobby_fault_transport::ticket revocation = faults.next(
        message_type::lobby_destroy, owner_id, client_id);
    REQUIRE(revocation != 0);
    REQUIRE(faults.deliver(revocation));

    // The host has taken the seat back already.
    REQUIRE(faults.deliver(retry));
    const lobby_fault_transport::ticket rejected = faults.next(
        message_type::lobby_join_response, owner_id, client_id);
    REQUIRE(rejected != 0);
    const lobby_join_response verdict = decode_lobby_join_response_ticket(faults, rejected);
    CHECK(verdict.reason == static_cast<i32>(EOS_EResult::EOS_NotFound));
    CHECK_FALSE(verdict.has_infos);
    REQUIRE(faults.deliver(rejected));
    client.callbacks.tick();
    REQUIRE(joined.callback_count == 1);
    CHECK(joined.result == EOS_EResult::EOS_NotFound);

    details = host.details_for(lobby_id);
    CHECK(host.lobby.details_member_count(details, &count) == 1);
    host.lobby.details_release(details);
    CHECK(faults.pending_count() == 0);
}

TEST_CASE("join ACK is idempotent and gates graceful authority handoff") {
    lobby_fixture host;
    lobby_fixture client;
    lobby_fault_transport faults;
    const std::string owner_id = host.settings.product_user_id();
    const std::string client_id = client.settings.product_user_id();
    const std::string lobby_id = create_joinable_lobby(host, "ack-handoff");
    make_known_peer(host, client_id);
    make_known_peer(client, owner_id);
    REQUIRE(faults.attach(host));
    REQUIRE(faults.attach(client));

    join_by_id_capture joined;
    EOS_Lobby_JoinLobbyByIdOptions join = {};
    join.ApiVersion = EOS_LOBBY_JOINLOBBYBYID_API_LATEST;
    join.LobbyId = lobby_id.c_str();
    join.LocalUserId = client.me();
    client.lobby.join_lobby_by_id(&join, &joined, on_join_by_id_capture);
    const lobby_fault_transport::ticket probe = faults.next(
        message_type::lobby_join_probe_request, client_id, owner_id);
    REQUIRE(probe != 0);
    REQUIRE(faults.deliver(probe));
    const lobby_fault_transport::ticket probe_response = faults.next(
        message_type::lobby_join_probe_response, owner_id, client_id);
    REQUIRE(probe_response != 0);
    REQUIRE(faults.deliver(probe_response));
    const lobby_fault_transport::ticket request = faults.next(
        message_type::lobby_join_request, client_id, owner_id);
    REQUIRE(request != 0);
    REQUIRE(faults.deliver(request));
    const lobby_fault_transport::ticket response = faults.next(
        message_type::lobby_join_response, owner_id, client_id);
    REQUIRE(response != 0);
    REQUIRE(faults.deliver(response));
    REQUIRE(host.lobby.provisional_join_count_for_test() == 1);

    EOS_Lobby_PromoteMemberOptions promote = {};
    promote.ApiVersion = EOS_LOBBY_PROMOTEMEMBER_API_LATEST;
    promote.LobbyId = lobby_id.c_str();
    promote.LocalUserId = host.me();
    promote.TargetUserId = client.me();
    g_simple_callback_count = 0;
    g_simple_result = EOS_EResult::EOS_UnexpectedError;
    host.lobby.promote_member(&promote, 0, on_promote);
    host.callbacks.tick();
    REQUIRE(g_simple_callback_count == 1);
    CHECK(g_simple_result == EOS_EResult::EOS_AlreadyPending);

    EOS_Lobby_LeaveLobbyOptions leave = {};
    leave.ApiVersion = EOS_LOBBY_LEAVELOBBY_API_LATEST;
    leave.LobbyId = lobby_id.c_str();
    leave.LocalUserId = host.me();
    g_simple_callback_count = 0;
    g_simple_result = EOS_EResult::EOS_UnexpectedError;
    host.lobby.leave_lobby(&leave, 0, on_leave);
    host.callbacks.tick();
    REQUIRE(g_simple_callback_count == 1);
    CHECK(g_simple_result == EOS_EResult::EOS_AlreadyPending);

    const lobby_fault_transport::ticket ack = faults.next(
        message_type::lobby_join_ack, client_id, owner_id);
    REQUIRE(ack != 0);
    const lobby_fault_transport::ticket duplicate_ack = faults.duplicate(ack);
    REQUIRE(duplicate_ack != 0);
    REQUIRE(faults.deliver(ack));
    REQUIRE(host.lobby.provisional_join_count_for_test() == 0);
    REQUIRE(faults.deliver(duplicate_ack));
    std::vector<lobby_fault_transport::ticket> ack_responses = faults.matching(
        message_type::lobby_join_ack_response, owner_id, client_id);
    REQUIRE(ack_responses.size() == 2);
    REQUIRE(faults.drop(ack_responses[0]));
    REQUIRE(faults.drop(ack_responses[1]));

    g_simple_callback_count = 0;
    g_simple_result = EOS_EResult::EOS_UnexpectedError;
    host.lobby.promote_member(&promote, 0, on_promote);
    host.callbacks.tick();
    REQUIRE(g_simple_callback_count == 1);
    CHECK(g_simple_result == EOS_EResult::EOS_Success);
    const lobby_fault_transport::ticket handoff = faults.next(
        message_type::lobby_infos, owner_id, client_id);
    REQUIRE(handoff != 0);
    REQUIRE(faults.deliver(handoff));
    client.callbacks.tick();
    REQUIRE(joined.callback_count == 1);
    CHECK(joined.result == EOS_EResult::EOS_Success);
    CHECK(faults.pending_count() == 0);
}

TEST_CASE("a join stays absent until its ACK echo publishes it exactly once") {
    lobby_fixture host;
    lobby_fixture client;
    lobby_fault_transport faults;
    join_lifecycle_capture capture;
    const std::string owner_id = host.settings.product_user_id();
    const std::string client_id = client.settings.product_user_id();
    const std::string lobby_id = create_joinable_lobby(host, "hidden-until-ack");
    make_known_peer(host, client_id);
    make_known_peer(client, owner_id);
    REQUIRE(faults.attach(host));
    REQUIRE(faults.attach(client));

    EOS_Lobby_AddNotifyLobbyMemberStatusReceivedOptions status_options = {};
    status_options.ApiVersion =
        EOS_LOBBY_ADDNOTIFYLOBBYMEMBERSTATUSRECEIVED_API_LATEST;
    const EOS_NotificationId status_note =
        client.lobby.add_notify_lobby_member_status_received(
            &status_options, &capture, on_lifecycle_member_status);
    REQUIRE(status_note != EOS_INVALID_NOTIFICATIONID);
    const EOS_NotificationId second_status_note =
        client.lobby.add_notify_lobby_member_status_received(
            &status_options, &capture, on_lifecycle_member_status);
    REQUIRE(second_status_note != EOS_INVALID_NOTIFICATIONID);
    EOS_Lobby_AddNotifyLobbyUpdateReceivedOptions update_options = {};
    update_options.ApiVersion = EOS_LOBBY_ADDNOTIFYLOBBYUPDATERECEIVED_API_LATEST;
    const EOS_NotificationId update_note =
        client.lobby.add_notify_lobby_update_received(
            &update_options, &capture, on_lifecycle_lobby_update);
    REQUIRE(update_note != EOS_INVALID_NOTIFICATIONID);

    EOS_Lobby_JoinLobbyByIdOptions join = {};
    join.ApiVersion = EOS_LOBBY_JOINLOBBYBYID_API_LATEST;
    join.LobbyId = lobby_id.c_str();
    join.LocalUserId = client.me();
    client.lobby.join_lobby_by_id(&join, &capture, on_lifecycle_join);

    EOS_Lobby_CopyLobbyDetailsHandleOptions copy = {};
    copy.ApiVersion = EOS_LOBBY_COPYLOBBYDETAILSHANDLE_API_LATEST;
    copy.LobbyId = lobby_id.c_str();
    copy.LocalUserId = client.me();
    EOS_HLobbyDetails details = reinterpret_cast<EOS_HLobbyDetails>(1);
    CHECK(client.lobby.copy_lobby_details_handle(&copy, &details) ==
          EOS_EResult::EOS_NotFound);
    CHECK(details == 0); // even the optimistic pre-verdict joining record is hidden

    const lobby_fault_transport::ticket probe = faults.next(
        message_type::lobby_join_probe_request, client_id, owner_id);
    REQUIRE(probe != 0);
    REQUIRE(faults.deliver(probe));
    const lobby_fault_transport::ticket probe_response = faults.next(
        message_type::lobby_join_probe_response, owner_id, client_id);
    REQUIRE(probe_response != 0);
    REQUIRE(faults.deliver(probe_response));
    const lobby_fault_transport::ticket request = faults.next(
        message_type::lobby_join_request, client_id, owner_id);
    REQUIRE(request != 0);
    REQUIRE(faults.deliver(request));
    const lobby_fault_transport::ticket response = faults.next(
        message_type::lobby_join_response, owner_id, client_id);
    REQUIRE(response != 0);
    REQUIRE(faults.deliver(response));
    const lobby_fault_transport::ticket acknowledgement = faults.next(
        message_type::lobby_join_ack, client_id, owner_id);
    REQUIRE(acknowledgement != 0);

    details = reinterpret_cast<EOS_HLobbyDetails>(1);
    CHECK(client.lobby.copy_lobby_details_handle(&copy, &details) ==
          EOS_EResult::EOS_NotFound);
    CHECK(details == 0);
    EOS_Lobby_UpdateLobbyModificationOptions open = {};
    open.ApiVersion = EOS_LOBBY_UPDATELOBBYMODIFICATION_API_LATEST;
    open.LobbyId = lobby_id.c_str();
    open.LocalUserId = client.me();
    EOS_HLobbyModification modification =
        reinterpret_cast<EOS_HLobbyModification>(1);
    CHECK(client.lobby.update_lobby_modification(&open, &modification) ==
          EOS_EResult::EOS_NotFound);
    CHECK(modification == 0);

    EOS_Lobby_DestroyLobbyOptions destroy = {};
    destroy.ApiVersion = EOS_LOBBY_DESTROYLOBBY_API_LATEST;
    destroy.LobbyId = lobby_id.c_str();
    destroy.LocalUserId = client.me();
    client.lobby.destroy_lobby(&destroy, &capture, on_lifecycle_destroy);
    EOS_Lobby_LeaveLobbyOptions leave = {};
    leave.ApiVersion = EOS_LOBBY_LEAVELOBBY_API_LATEST;
    leave.LobbyId = lobby_id.c_str();
    leave.LocalUserId = client.me();
    client.lobby.leave_lobby(&leave, &capture, on_lifecycle_leave);
    EOS_Lobby_PromoteMemberOptions promote = {};
    promote.ApiVersion = EOS_LOBBY_PROMOTEMEMBER_API_LATEST;
    promote.LobbyId = lobby_id.c_str();
    promote.LocalUserId = client.me();
    promote.TargetUserId = host.me();
    client.lobby.promote_member(&promote, &capture, on_lifecycle_promote);
    EOS_Lobby_KickMemberOptions kick = {};
    kick.ApiVersion = EOS_LOBBY_KICKMEMBER_API_LATEST;
    kick.LobbyId = lobby_id.c_str();
    kick.LocalUserId = client.me();
    kick.TargetUserId = host.me();
    client.lobby.kick_member(&kick, &capture, on_lifecycle_kick);
    client.callbacks.tick();

    CHECK(capture.join_count == 0);
    CHECK(capture.member_status_count == 0);
    CHECK(capture.lobby_update_count == 0);
    CHECK(capture.visible_event_order.empty());
    REQUIRE(capture.destroy_count == 1);
    REQUIRE(capture.leave_count == 1);
    REQUIRE(capture.promote_count == 1);
    REQUIRE(capture.kick_count == 1);
    CHECK(capture.destroy_result == EOS_EResult::EOS_NotFound);
    CHECK(capture.leave_result == EOS_EResult::EOS_NotFound);
    CHECK(capture.promote_result == EOS_EResult::EOS_NotFound);
    CHECK(capture.kick_result == EOS_EResult::EOS_NotFound);

    REQUIRE(faults.deliver(acknowledgement));
    const lobby_fault_transport::ticket echo = faults.next(
        message_type::lobby_join_ack_response, owner_id, client_id);
    REQUIRE(echo != 0);
    const lobby_fault_transport::ticket duplicate_echo = faults.duplicate(echo);
    REQUIRE(duplicate_echo != 0);
    REQUIRE(faults.deliver(echo));

    details = 0;
    REQUIRE(client.lobby.copy_lobby_details_handle(&copy, &details) ==
            EOS_EResult::EOS_Success);
    REQUIRE(details != 0);
    client.lobby.details_release(details);
    REQUIRE(faults.deliver(duplicate_echo));
    client.callbacks.tick();

    REQUIRE(capture.member_status_count == 2);
    CHECK(capture.last_member_status == EOS_ELobbyMemberStatus::EOS_LMS_JOINED);
    REQUIRE(capture.join_count == 1);
    CHECK(capture.join_result == EOS_EResult::EOS_Success);
    CHECK(capture.lobby_update_count == 0);
    REQUIRE(capture.visible_event_order.size() == 3);
    CHECK(capture.visible_event_order[0] == "member_status");
    CHECK(capture.visible_event_order[1] == "member_status");
    CHECK(capture.visible_event_order[2] == "join");

    client.callbacks.tick();
    REQUIRE(capture.lobby_update_count == 1);
    REQUIRE(capture.visible_event_order.size() == 4);
    CHECK(capture.visible_event_order[0] == "member_status");
    CHECK(capture.visible_event_order[1] == "member_status");
    CHECK(capture.visible_event_order[2] == "join");
    CHECK(capture.visible_event_order[3] == "lobby_update");

    client.lobby.remove_notify(status_note);
    client.lobby.remove_notify(second_status_note);
    client.lobby.remove_notify(update_note);
}

TEST_CASE("an ACK echo before any client Tick preserves the join visibility barrier") {
    lobby_fixture host;
    lobby_fixture client;
    lobby_fault_transport faults;
    join_lifecycle_capture capture;
    const std::string owner_id = host.settings.product_user_id();
    const std::string client_id = client.settings.product_user_id();
    const std::string lobby_id = create_joinable_lobby(host, "ack-before-client-tick");
    make_known_peer(host, client_id);
    make_known_peer(client, owner_id);
    REQUIRE(faults.attach(host));
    REQUIRE(faults.attach(client));

    EOS_Lobby_AddNotifyLobbyMemberStatusReceivedOptions status_options = {};
    status_options.ApiVersion =
        EOS_LOBBY_ADDNOTIFYLOBBYMEMBERSTATUSRECEIVED_API_LATEST;
    const EOS_NotificationId status_note =
        client.lobby.add_notify_lobby_member_status_received(
            &status_options, &capture, on_lifecycle_member_status);
    REQUIRE(status_note != EOS_INVALID_NOTIFICATIONID);
    EOS_Lobby_AddNotifyLobbyUpdateReceivedOptions update_options = {};
    update_options.ApiVersion = EOS_LOBBY_ADDNOTIFYLOBBYUPDATERECEIVED_API_LATEST;
    const EOS_NotificationId update_note =
        client.lobby.add_notify_lobby_update_received(
            &update_options, &capture, on_lifecycle_lobby_update);
    REQUIRE(update_note != EOS_INVALID_NOTIFICATIONID);

    EOS_Lobby_JoinLobbyByIdOptions join = {};
    join.ApiVersion = EOS_LOBBY_JOINLOBBYBYID_API_LATEST;
    join.LobbyId = lobby_id.c_str();
    join.LocalUserId = client.me();
    client.lobby.join_lobby_by_id(&join, &capture, on_lifecycle_join);
    lobby_fault_transport::ticket ticket = faults.next(
        message_type::lobby_join_probe_request, client_id, owner_id);
    REQUIRE(ticket != 0);
    REQUIRE(faults.deliver(ticket));
    ticket = faults.next(message_type::lobby_join_probe_response, owner_id, client_id);
    REQUIRE(ticket != 0);
    REQUIRE(faults.deliver(ticket));
    ticket = faults.next(message_type::lobby_join_request, client_id, owner_id);
    REQUIRE(ticket != 0);
    REQUIRE(faults.deliver(ticket));
    ticket = faults.next(message_type::lobby_join_response, owner_id, client_id);
    REQUIRE(ticket != 0);
    REQUIRE(faults.deliver(ticket));
    ticket = faults.next(message_type::lobby_join_ack, client_id, owner_id);
    REQUIRE(ticket != 0);
    REQUIRE(faults.deliver(ticket));
    ticket = faults.next(message_type::lobby_join_ack_response, owner_id, client_id);
    REQUIRE(ticket != 0);
    REQUIRE(faults.deliver(ticket));

    CHECK(capture.visible_event_order.empty());
    CHECK(capture.member_status_count == 0);
    CHECK(capture.join_count == 0);
    CHECK(capture.lobby_update_count == 0);
    client.callbacks.tick();
    REQUIRE(capture.visible_event_order.size() == 2);
    CHECK(capture.visible_event_order[0] == "member_status");
    CHECK(capture.visible_event_order[1] == "join");
    CHECK(capture.last_member_status == EOS_ELobbyMemberStatus::EOS_LMS_JOINED);
    CHECK(capture.join_result == EOS_EResult::EOS_Success);
    CHECK(capture.lobby_update_count == 0);

    client.callbacks.tick();
    REQUIRE(capture.visible_event_order.size() == 3);
    CHECK(capture.visible_event_order[2] == "lobby_update");
    CHECK(capture.member_status_count == 1);
    CHECK(capture.join_count == 1);
    CHECK(capture.lobby_update_count == 1);

    client.lobby.remove_notify(status_note);
    client.lobby.remove_notify(update_note);
}

TEST_CASE("an ACK echo cannot publish through equal-revision authority equivocation") {
    lobby_fixture host;
    lobby_fixture client;
    lobby_fault_transport faults;
    const std::string owner_id = host.settings.product_user_id();
    const std::string client_id = client.settings.product_user_id();
    const std::string lobby_id = create_joinable_lobby(host, "ack-equal-equivocation");
    const u64 incarnation = host.lobby.lobby_incarnation_for_test(lobby_id);
    make_known_peer(host, client_id);
    make_known_peer(client, owner_id);
    REQUIRE(faults.attach(host));
    REQUIRE(faults.attach(client));

    EOS_Lobby_AddNotifyLobbyMemberStatusReceivedOptions status_options = {};
    status_options.ApiVersion =
        EOS_LOBBY_ADDNOTIFYLOBBYMEMBERSTATUSRECEIVED_API_LATEST;
    const EOS_NotificationId status_note =
        client.lobby.add_notify_lobby_member_status_received(
            &status_options, 0, on_member_status);
    REQUIRE(status_note != EOS_INVALID_NOTIFICATIONID);
    EOS_Lobby_AddNotifyLobbyUpdateReceivedOptions update_options = {};
    update_options.ApiVersion = EOS_LOBBY_ADDNOTIFYLOBBYUPDATERECEIVED_API_LATEST;
    const EOS_NotificationId update_note =
        client.lobby.add_notify_lobby_update_received(
            &update_options, 0, on_lobby_update);
    REQUIRE(update_note != EOS_INVALID_NOTIFICATIONID);

    join_by_id_capture joined;
    const lobby_fault_transport::ticket acknowledgement =
        begin_join_awaiting_ack(host, client, faults, lobby_id, joined);

    lobby_infos conflicting = joined_snapshot(lobby_id, owner_id, client_id, 2);
    conflicting.incarnation = incarnation;
    conflicting.members.erase(conflicting.members.begin() + 1);
    conflicting.available_slots = 3;
    inject_message(client, message_type::lobby_infos, owner_id, conflicting);

    REQUIRE(faults.deliver(acknowledgement));
    const lobby_fault_transport::ticket echo = faults.next(
        message_type::lobby_join_ack_response, owner_id, client_id);
    REQUIRE(echo != 0);
    REQUIRE(faults.deliver(echo));
    client.callbacks.tick();

    CHECK(joined.callback_count == 0);
    CHECK(g_member_status_count == 0);
    CHECK(g_lobby_update_count == 0);
    CHECK(faults.next(message_type::lobby_leave, client_id, owner_id) == 0);

    lobby_infos recovery = joined_snapshot(lobby_id, owner_id, client_id, 3);
    recovery.incarnation = incarnation;
    inject_message(client, message_type::lobby_infos, owner_id, recovery);
    client.callbacks.tick();

    REQUIRE(joined.callback_count == 1);
    CHECK(joined.result == EOS_EResult::EOS_Success);
    CHECK(g_member_status_count == 1);
    CHECK(g_member_status == EOS_ELobbyMemberStatus::EOS_LMS_JOINED);
    CHECK(g_lobby_update_count == 0);
    client.callbacks.tick();
    CHECK(g_lobby_update_count == 1);

    client.lobby.remove_notify(status_note);
    client.lobby.remove_notify(update_note);
}

TEST_CASE("a base join response beyond target-authority overflow restores progress") {
    lobby_fixture host;
    lobby_fixture client;
    lobby_fault_transport faults;
    const std::string owner_id = host.settings.product_user_id();
    const std::string client_id = client.settings.product_user_id();
    const std::string lobby_id = create_joinable_lobby(host, "base-response-overflow");
    make_known_peer(host, client_id);
    make_known_peer(client, owner_id);
    REQUIRE(faults.attach(host));
    REQUIRE(faults.attach(client));

    EOS_Lobby_AddNotifyLobbyMemberStatusReceivedOptions status_options = {};
    status_options.ApiVersion =
        EOS_LOBBY_ADDNOTIFYLOBBYMEMBERSTATUSRECEIVED_API_LATEST;
    const EOS_NotificationId status_note =
        client.lobby.add_notify_lobby_member_status_received(
            &status_options, 0, on_member_status);
    REQUIRE(status_note != EOS_INVALID_NOTIFICATIONID);

    join_by_id_capture joined;
    EOS_Lobby_JoinLobbyByIdOptions join = {};
    join.ApiVersion = EOS_LOBBY_JOINLOBBYBYID_API_LATEST;
    join.LobbyId = lobby_id.c_str();
    join.LocalUserId = client.me();
    client.lobby.join_lobby_by_id(&join, &joined, on_join_by_id_capture);

    lobby_fault_transport::ticket ticket = faults.next(
        message_type::lobby_join_probe_request, client_id, owner_id);
    REQUIRE(ticket != 0);
    REQUIRE(faults.deliver(ticket));
    ticket = faults.next(message_type::lobby_join_probe_response, owner_id, client_id);
    REQUIRE(ticket != 0);
    REQUIRE(faults.deliver(ticket));
    ticket = faults.next(message_type::lobby_join_request, client_id, owner_id);
    REQUIRE(ticket != 0);
    REQUIRE(faults.deliver(ticket));
    ticket = faults.next(message_type::lobby_join_response, owner_id, client_id);
    REQUIRE(ticket != 0);
    lobby_join_response response = decode_lobby_join_response_ticket(faults, ticket);
    REQUIRE(faults.drop(ticket));

    for (u64 revision = 3; revision <= 19; ++revision) {
        lobby_infos candidate = response.infos;
        candidate.revision = revision;
        inject_message(client, message_type::lobby_infos, owner_id, candidate);
    }
    response.infos.revision = 20;
    inject_message(client, message_type::lobby_join_response, owner_id, response);

    ticket = faults.next(message_type::lobby_join_ack, client_id, owner_id);
    REQUIRE(ticket != 0);
    REQUIRE(faults.deliver(ticket));
    ticket = faults.next(message_type::lobby_join_ack_response, owner_id, client_id);
    REQUIRE(ticket != 0);
    REQUIRE(faults.deliver(ticket));
    client.callbacks.tick();

    REQUIRE(joined.callback_count == 1);
    CHECK(joined.result == EOS_EResult::EOS_Success);
    CHECK(g_member_status_count == 1);
    CHECK(g_member_status == EOS_ELobbyMemberStatus::EOS_LMS_JOINED);
    client.lobby.remove_notify(status_note);
}

TEST_CASE("an owner-changing base response cannot strand newer signer records") {
    lobby_fixture host;
    lobby_fixture successor;
    lobby_fixture client;
    lobby_fault_transport faults;
    const std::string owner_id = host.settings.product_user_id();
    const std::string successor_id = successor.settings.product_user_id();
    const std::string client_id = client.settings.product_user_id();
    const std::string lobby_id = create_joinable_lobby(host, "base-response-handoff-order");
    make_known_peer(host, client_id);
    make_known_peer(client, owner_id);
    REQUIRE(faults.attach(host));
    REQUIRE(faults.attach(client));

    EOS_Lobby_AddNotifyLobbyMemberStatusReceivedOptions status_options = {};
    status_options.ApiVersion =
        EOS_LOBBY_ADDNOTIFYLOBBYMEMBERSTATUSRECEIVED_API_LATEST;
    const EOS_NotificationId status_note =
        client.lobby.add_notify_lobby_member_status_received(
            &status_options, 0, on_member_status);
    REQUIRE(status_note != EOS_INVALID_NOTIFICATIONID);

    join_by_id_capture joined;
    EOS_Lobby_JoinLobbyByIdOptions join = {};
    join.ApiVersion = EOS_LOBBY_JOINLOBBYBYID_API_LATEST;
    join.LobbyId = lobby_id.c_str();
    join.LocalUserId = client.me();
    client.lobby.join_lobby_by_id(&join, &joined, on_join_by_id_capture);

    lobby_fault_transport::ticket ticket = faults.next(
        message_type::lobby_join_probe_request, client_id, owner_id);
    REQUIRE(ticket != 0);
    REQUIRE(faults.deliver(ticket));
    ticket = faults.next(message_type::lobby_join_probe_response, owner_id, client_id);
    REQUIRE(ticket != 0);
    REQUIRE(faults.deliver(ticket));
    ticket = faults.next(message_type::lobby_join_request, client_id, owner_id);
    REQUIRE(ticket != 0);
    REQUIRE(faults.deliver(ticket));
    ticket = faults.next(message_type::lobby_join_response, owner_id, client_id);
    REQUIRE(ticket != 0);
    lobby_join_response response = decode_lobby_join_response_ticket(faults, ticket);
    REQUIRE(faults.drop(ticket));
    make_known_peer(client, successor_id);

    response.infos.owner_id = successor_id;
    response.infos.revision = 3;
    lobby_member successor_member;
    successor_member.user_id = successor_id;
    successor_member.revision = 3;
    response.infos.members.push_back(successor_member);
    response.infos.available_slots = 1;

    SUBCASE("newer snapshot") {
        lobby_infos newer = response.infos;
        newer.revision = 4;
        inject_message(client, message_type::lobby_infos, owner_id, newer);
    }
    SUBCASE("newer terminal") {
        lobby_destroy newer;
        newer.lobby_id = lobby_id;
        newer.incarnation = response.infos.incarnation;
        newer.revision = 4;
        newer.reason = static_cast<i32>(EOS_ELobbyMemberStatus::EOS_LMS_CLOSED);
        inject_message(client, message_type::lobby_destroy, owner_id, newer);
    }

    inject_message(client, message_type::lobby_join_response, owner_id, response);
    client.callbacks.tick();
    CHECK(joined.callback_count == 0);
    CHECK(g_member_status_count == 0);
    CHECK(faults.next(message_type::lobby_join_ack, client_id, owner_id) == 0);

    response.infos.revision = 5;
    inject_message(client, message_type::lobby_join_response, owner_id, response);
    client.callbacks.tick();

    REQUIRE(joined.callback_count == 1);
    CHECK(joined.result == EOS_EResult::EOS_Success);
    CHECK(g_member_status_count == 1);
    CHECK(g_member_status == EOS_ELobbyMemberStatus::EOS_LMS_JOINED);
    client.lobby.remove_notify(status_note);
}

TEST_CASE("an authority terminal during admitting fails the join without a visible status") {
    lobby_fixture host;
    lobby_fixture client;
    lobby_fault_transport faults;
    const std::string owner_id = host.settings.product_user_id();
    const std::string client_id = client.settings.product_user_id();
    const std::string lobby_id = create_joinable_lobby(host, "terminal-before-ack");
    const u64 incarnation = host.lobby.lobby_incarnation_for_test(lobby_id);
    make_known_peer(host, client_id);
    make_known_peer(client, owner_id);
    REQUIRE(faults.attach(host));
    REQUIRE(faults.attach(client));

    EOS_Lobby_AddNotifyLobbyMemberStatusReceivedOptions status_options = {};
    status_options.ApiVersion =
        EOS_LOBBY_ADDNOTIFYLOBBYMEMBERSTATUSRECEIVED_API_LATEST;
    const EOS_NotificationId status_note =
        client.lobby.add_notify_lobby_member_status_received(
            &status_options, 0, on_member_status);
    REQUIRE(status_note != EOS_INVALID_NOTIFICATIONID);
    EOS_Lobby_AddNotifyLobbyUpdateReceivedOptions update_options = {};
    update_options.ApiVersion = EOS_LOBBY_ADDNOTIFYLOBBYUPDATERECEIVED_API_LATEST;
    const EOS_NotificationId update_note =
        client.lobby.add_notify_lobby_update_received(
            &update_options, 0, on_lobby_update);
    REQUIRE(update_note != EOS_INVALID_NOTIFICATIONID);

    join_by_id_capture joined;
    REQUIRE(begin_join_awaiting_ack(host, client, faults, lobby_id, joined) != 0);
    lobby_destroy terminal;
    terminal.lobby_id = lobby_id;
    terminal.incarnation = incarnation;
    terminal.revision = 3;
    SUBCASE("CLOSED") {
        terminal.reason =
            static_cast<i32>(EOS_ELobbyMemberStatus::EOS_LMS_CLOSED);
    }
    SUBCASE("KICKED") {
        terminal.reason =
            static_cast<i32>(EOS_ELobbyMemberStatus::EOS_LMS_KICKED);
    }
    inject_message(client, message_type::lobby_destroy, owner_id, terminal);
    client.callbacks.tick();

    REQUIRE(joined.callback_count == 1);
    CHECK(joined.result == EOS_EResult::EOS_NotFound);
    CHECK(g_member_status_count == 0);
    CHECK(g_lobby_update_count == 0);
    EOS_Lobby_CopyLobbyDetailsHandleOptions copy = {};
    copy.ApiVersion = EOS_LOBBY_COPYLOBBYDETAILSHANDLE_API_LATEST;
    copy.LobbyId = lobby_id.c_str();
    copy.LocalUserId = client.me();
    EOS_HLobbyDetails details = reinterpret_cast<EOS_HLobbyDetails>(1);
    CHECK(client.lobby.copy_lobby_details_handle(&copy, &details) ==
          EOS_EResult::EOS_NotFound);
    CHECK(details == 0);

    client.lobby.remove_notify(status_note);
    client.lobby.remove_notify(update_note);
}

TEST_CASE("a retained successor absence defeats a later predecessor handoff") {
    lobby_fixture predecessor;
    lobby_fixture successor;
    lobby_fixture client;
    lobby_fault_transport faults;
    const std::string predecessor_id = predecessor.settings.product_user_id();
    const std::string successor_id = successor.settings.product_user_id();
    const std::string client_id = client.settings.product_user_id();
    const std::string lobby_id =
        create_joinable_lobby(predecessor, "future-successor-absence");
    const u64 incarnation = predecessor.lobby.lobby_incarnation_for_test(lobby_id);
    make_known_peer(predecessor, client_id);
    make_known_peer(client, predecessor_id);
    REQUIRE(faults.attach(predecessor));
    REQUIRE(faults.attach(client));

    EOS_Lobby_AddNotifyLobbyMemberStatusReceivedOptions status_options = {};
    status_options.ApiVersion =
        EOS_LOBBY_ADDNOTIFYLOBBYMEMBERSTATUSRECEIVED_API_LATEST;
    const EOS_NotificationId status_note =
        client.lobby.add_notify_lobby_member_status_received(
            &status_options, 0, on_member_status);
    REQUIRE(status_note != EOS_INVALID_NOTIFICATIONID);

    join_by_id_capture joined;
    const lobby_fault_transport::ticket acknowledgement =
        begin_join_awaiting_ack(predecessor, client, faults, lobby_id, joined);
    deliver_ack_and_drop_echo(predecessor, client, faults, acknowledgement);
    make_known_peer(client, successor_id);

    EOS_EResult expected = EOS_EResult::EOS_NotFound;
    SUBCASE("while awaiting the ACK echo") {}
    SUBCASE("after ACK cleanup has started") {
        expected = EOS_EResult::EOS_TimedOut;
        client.lobby.advance_join_cleanup_for_test();
        client.callbacks.tick();
        const lobby_fault_transport::ticket cleanup = faults.next(
            message_type::lobby_leave, client_id, predecessor_id);
        REQUIRE(cleanup != 0);
        REQUIRE(faults.drop(cleanup));
        CHECK(joined.callback_count == 0);
    }

    const lobby_infos handoff = successor_handoff_snapshot(
        lobby_id, incarnation, predecessor_id, successor_id, client_id);
    const lobby_infos absent = successor_absence_snapshot(handoff);
    inject_message(client, message_type::lobby_infos, successor_id, absent);
    CHECK(joined.callback_count == 0);
    CHECK(g_member_status_count == 0);
    inject_message(client, message_type::lobby_infos, predecessor_id, handoff);
    client.callbacks.tick();

    REQUIRE(joined.callback_count == 1);
    CHECK(joined.result == expected);
    CHECK(g_member_status_count == 0);
    CHECK(client.lobby.lobby_incarnation_for_test(lobby_id) == 0);
    client.lobby.remove_notify(status_note);
}

TEST_CASE("a malformed higher future-owner snapshot cannot suppress retained absence") {
    lobby_fixture predecessor;
    lobby_fixture successor;
    lobby_fixture client;
    lobby_fault_transport faults;
    const std::string predecessor_id = predecessor.settings.product_user_id();
    const std::string successor_id = successor.settings.product_user_id();
    const std::string client_id = client.settings.product_user_id();
    const std::string lobby_id =
        create_joinable_lobby(predecessor, "future-successor-absence-fallback");
    const u64 incarnation = predecessor.lobby.lobby_incarnation_for_test(lobby_id);
    make_known_peer(predecessor, client_id);
    make_known_peer(client, predecessor_id);
    REQUIRE(faults.attach(predecessor));
    REQUIRE(faults.attach(client));

    EOS_Lobby_AddNotifyLobbyMemberStatusReceivedOptions status_options = {};
    status_options.ApiVersion =
        EOS_LOBBY_ADDNOTIFYLOBBYMEMBERSTATUSRECEIVED_API_LATEST;
    const EOS_NotificationId status_note =
        client.lobby.add_notify_lobby_member_status_received(
            &status_options, 0, on_member_status);
    REQUIRE(status_note != EOS_INVALID_NOTIFICATIONID);

    join_by_id_capture joined;
    const lobby_fault_transport::ticket acknowledgement =
        begin_join_awaiting_ack(predecessor, client, faults, lobby_id, joined);
    deliver_ack_and_drop_echo(predecessor, client, faults, acknowledgement);
    make_known_peer(client, successor_id);

    const lobby_infos handoff = successor_handoff_snapshot(
        lobby_id, incarnation, predecessor_id, successor_id, client_id);
    const lobby_infos absent = successor_absence_snapshot(handoff);
    lobby_infos malformed = handoff;
    malformed.revision = absent.revision + 1;
    REQUIRE(malformed.members.size() == 3);
    // The member's revision goes back, so this record must not replace the valid one.
    malformed.members[1].revision = 2;

    inject_message(client, message_type::lobby_infos, successor_id, absent);
    inject_message(client, message_type::lobby_infos, successor_id, malformed);
    CHECK(joined.callback_count == 0);
    CHECK(g_member_status_count == 0);
    inject_message(client, message_type::lobby_infos, predecessor_id, handoff);
    client.callbacks.tick();

    REQUIRE(joined.callback_count == 1);
    CHECK(joined.result == EOS_EResult::EOS_NotFound);
    CHECK(g_member_status_count == 0);
    CHECK(client.lobby.lobby_incarnation_for_test(lobby_id) == 0);
    client.lobby.remove_notify(status_note);
}

TEST_CASE("an invalid direct successor snapshot cannot clear overflow or same-revision ambiguity") {
    lobby_fixture predecessor;
    lobby_fixture successor;
    lobby_fixture client;
    lobby_fault_transport faults;
    const std::string predecessor_id = predecessor.settings.product_user_id();
    const std::string successor_id = successor.settings.product_user_id();
    const std::string client_id = client.settings.product_user_id();
    const std::string lobby_id =
        create_joinable_lobby(predecessor, "future-successor-overflow-invalid");
    const u64 incarnation = predecessor.lobby.lobby_incarnation_for_test(lobby_id);
    make_known_peer(predecessor, client_id);
    make_known_peer(client, predecessor_id);
    REQUIRE(faults.attach(predecessor));
    REQUIRE(faults.attach(client));

    EOS_Lobby_AddNotifyLobbyMemberStatusReceivedOptions status_options = {};
    status_options.ApiVersion =
        EOS_LOBBY_ADDNOTIFYLOBBYMEMBERSTATUSRECEIVED_API_LATEST;
    const EOS_NotificationId status_note =
        client.lobby.add_notify_lobby_member_status_received(
            &status_options, 0, on_member_status);
    REQUIRE(status_note != EOS_INVALID_NOTIFICATIONID);

    join_by_id_capture joined;
    const lobby_fault_transport::ticket acknowledgement =
        begin_join_awaiting_ack(predecessor, client, faults, lobby_id, joined);
    deliver_ack_and_drop_echo(predecessor, client, faults, acknowledgement);
    make_known_peer(client, successor_id);

    const lobby_infos handoff = successor_handoff_snapshot(
        lobby_id, incarnation, predecessor_id, successor_id, client_id);
    for (u64 revision = 4; revision <= 20; ++revision) {
        lobby_infos candidate = handoff;
        candidate.revision = revision;
        inject_message(client, message_type::lobby_infos, successor_id, candidate);
    }
    inject_message(client, message_type::lobby_infos, predecessor_id, handoff);

    lobby_infos malformed = handoff;
    malformed.revision = 21;
    REQUIRE(malformed.members.size() == 3);
    malformed.members[1].revision = 2;
    inject_message(client, message_type::lobby_infos, successor_id, malformed);
    client.callbacks.tick();
    CHECK(joined.callback_count == 0);
    CHECK(g_member_status_count == 0);

    // Another content at the same revision settles nothing.
    lobby_infos same_revision = handoff;
    same_revision.revision = 21;
    inject_message(client, message_type::lobby_infos, successor_id, same_revision);
    client.callbacks.tick();
    CHECK(joined.callback_count == 0);
    CHECK(g_member_status_count == 0);

    EOS_Lobby_CopyLobbyDetailsHandleOptions copy = {};
    copy.ApiVersion = EOS_LOBBY_COPYLOBBYDETAILSHANDLE_API_LATEST;
    copy.LobbyId = lobby_id.c_str();
    copy.LocalUserId = client.me();
    EOS_HLobbyDetails hidden = reinterpret_cast<EOS_HLobbyDetails>(1);
    CHECK(client.lobby.copy_lobby_details_handle(&copy, &hidden) ==
          EOS_EResult::EOS_NotFound);
    CHECK(hidden == 0);

    lobby_infos recovery = handoff;
    recovery.revision = 22;
    inject_message(client, message_type::lobby_infos, successor_id, recovery);
    client.callbacks.tick();

    REQUIRE(joined.callback_count == 1);
    CHECK(joined.result == EOS_EResult::EOS_Success);
    CHECK(g_member_status_count == 1);
    CHECK(g_member_status == EOS_ELobbyMemberStatus::EOS_LMS_JOINED);
    client.lobby.remove_notify(status_note);
}

TEST_CASE("a retained terminal beyond successor overflow wins when its handoff arrives") {
    lobby_fixture predecessor;
    lobby_fixture successor;
    lobby_fixture client;
    lobby_fault_transport faults;
    const std::string predecessor_id = predecessor.settings.product_user_id();
    const std::string successor_id = successor.settings.product_user_id();
    const std::string client_id = client.settings.product_user_id();
    const std::string lobby_id =
        create_joinable_lobby(predecessor, "future-successor-overflow-terminal");
    const u64 incarnation = predecessor.lobby.lobby_incarnation_for_test(lobby_id);
    make_known_peer(predecessor, client_id);
    make_known_peer(client, predecessor_id);
    REQUIRE(faults.attach(predecessor));
    REQUIRE(faults.attach(client));

    EOS_Lobby_AddNotifyLobbyMemberStatusReceivedOptions status_options = {};
    status_options.ApiVersion =
        EOS_LOBBY_ADDNOTIFYLOBBYMEMBERSTATUSRECEIVED_API_LATEST;
    const EOS_NotificationId status_note =
        client.lobby.add_notify_lobby_member_status_received(
            &status_options, 0, on_member_status);
    REQUIRE(status_note != EOS_INVALID_NOTIFICATIONID);

    join_by_id_capture joined;
    const lobby_fault_transport::ticket acknowledgement =
        begin_join_awaiting_ack(predecessor, client, faults, lobby_id, joined);
    deliver_ack_and_drop_echo(predecessor, client, faults, acknowledgement);
    make_known_peer(client, successor_id);

    const lobby_infos handoff = successor_handoff_snapshot(
        lobby_id, incarnation, predecessor_id, successor_id, client_id);
    for (u64 revision = 4; revision <= 20; ++revision) {
        lobby_infos candidate = handoff;
        candidate.revision = revision;
        inject_message(client, message_type::lobby_infos, successor_id, candidate);
    }
    lobby_destroy terminal;
    terminal.lobby_id = lobby_id;
    terminal.incarnation = incarnation;
    terminal.revision = 21;
    terminal.reason = static_cast<i32>(EOS_ELobbyMemberStatus::EOS_LMS_CLOSED);
    inject_message(client, message_type::lobby_destroy, successor_id, terminal);
    inject_message(client, message_type::lobby_infos, predecessor_id, handoff);
    client.callbacks.tick();

    REQUIRE(joined.callback_count == 1);
    CHECK(joined.result == EOS_EResult::EOS_NotFound);
    CHECK(g_member_status_count == 0);
    CHECK(client.lobby.lobby_incarnation_for_test(lobby_id) == 0);
    client.lobby.remove_notify(status_note);
}

TEST_CASE("a successor absence roster must preserve every surviving member revision") {
    lobby_fixture predecessor;
    lobby_fixture successor;
    lobby_fixture client;
    lobby_fault_transport faults;
    const std::string predecessor_id = predecessor.settings.product_user_id();
    const std::string successor_id = successor.settings.product_user_id();
    const std::string client_id = client.settings.product_user_id();
    const std::string lobby_id =
        create_joinable_lobby(predecessor, "future-successor-invalid-absence");
    const u64 incarnation = predecessor.lobby.lobby_incarnation_for_test(lobby_id);
    make_known_peer(predecessor, client_id);
    make_known_peer(client, predecessor_id);
    REQUIRE(faults.attach(predecessor));
    REQUIRE(faults.attach(client));

    EOS_Lobby_AddNotifyLobbyMemberStatusReceivedOptions status_options = {};
    status_options.ApiVersion =
        EOS_LOBBY_ADDNOTIFYLOBBYMEMBERSTATUSRECEIVED_API_LATEST;
    const EOS_NotificationId status_note =
        client.lobby.add_notify_lobby_member_status_received(
            &status_options, 0, on_member_status);
    REQUIRE(status_note != EOS_INVALID_NOTIFICATIONID);

    join_by_id_capture joined;
    const lobby_fault_transport::ticket acknowledgement =
        begin_join_awaiting_ack(predecessor, client, faults, lobby_id, joined);
    deliver_ack_and_drop_echo(predecessor, client, faults, acknowledgement);
    make_known_peer(client, successor_id);

    const lobby_infos handoff = successor_handoff_snapshot(
        lobby_id, incarnation, predecessor_id, successor_id, client_id);
    lobby_infos malformed_absence = successor_absence_snapshot(handoff);
    REQUIRE(malformed_absence.members.size() == 2);
    malformed_absence.members[1].revision = 2;
    inject_message(client, message_type::lobby_infos, successor_id, malformed_absence);
    inject_message(client, message_type::lobby_infos, predecessor_id, handoff);
    client.callbacks.tick();

    REQUIRE(joined.callback_count == 1);
    CHECK(joined.result == EOS_EResult::EOS_Success);
    CHECK(g_member_status_count == 1);
    CHECK(g_member_status == EOS_ELobbyMemberStatus::EOS_LMS_JOINED);
    CHECK(client.lobby.lobby_incarnation_for_test(lobby_id) == incarnation);
    client.lobby.remove_notify(status_note);
}

TEST_CASE("a malformed future-owner snapshot cannot suppress its retained terminal") {
    lobby_fixture predecessor;
    lobby_fixture successor;
    lobby_fixture client;
    lobby_fault_transport faults;
    const std::string predecessor_id = predecessor.settings.product_user_id();
    const std::string successor_id = successor.settings.product_user_id();
    const std::string client_id = client.settings.product_user_id();
    const std::string lobby_id =
        create_joinable_lobby(predecessor, "future-successor-invalid-snapshot");
    const u64 incarnation = predecessor.lobby.lobby_incarnation_for_test(lobby_id);
    make_known_peer(predecessor, client_id);
    make_known_peer(client, predecessor_id);
    REQUIRE(faults.attach(predecessor));
    REQUIRE(faults.attach(client));

    EOS_Lobby_AddNotifyLobbyMemberStatusReceivedOptions status_options = {};
    status_options.ApiVersion =
        EOS_LOBBY_ADDNOTIFYLOBBYMEMBERSTATUSRECEIVED_API_LATEST;
    const EOS_NotificationId status_note =
        client.lobby.add_notify_lobby_member_status_received(
            &status_options, 0, on_member_status);
    REQUIRE(status_note != EOS_INVALID_NOTIFICATIONID);

    join_by_id_capture joined;
    const lobby_fault_transport::ticket acknowledgement =
        begin_join_awaiting_ack(predecessor, client, faults, lobby_id, joined);
    deliver_ack_and_drop_echo(predecessor, client, faults, acknowledgement);
    make_known_peer(client, successor_id);

    const lobby_infos handoff = successor_handoff_snapshot(
        lobby_id, incarnation, predecessor_id, successor_id, client_id);
    lobby_infos malformed = handoff;
    malformed.revision = 5;
    REQUIRE(malformed.members.size() == 3);
    // The member's revision goes back, so this record must be dropped.
    malformed.members[1].revision = 2;
    lobby_destroy terminal;
    terminal.lobby_id = lobby_id;
    terminal.incarnation = incarnation;
    terminal.revision = 4;
    terminal.reason = static_cast<i32>(EOS_ELobbyMemberStatus::EOS_LMS_CLOSED);

    // Refusing the malformed snapshot must not lose the valid terminal.
    inject_message(client, message_type::lobby_infos, successor_id, malformed);
    inject_message(client, message_type::lobby_destroy, successor_id, terminal);
    CHECK(joined.callback_count == 0);
    inject_message(client, message_type::lobby_infos, predecessor_id, handoff);
    client.callbacks.tick();

    REQUIRE(joined.callback_count == 1);
    CHECK(joined.result == EOS_EResult::EOS_NotFound);
    CHECK(g_member_status_count == 0);
    CHECK(client.lobby.lobby_incarnation_for_test(lobby_id) == 0);
    client.lobby.remove_notify(status_note);
}

TEST_CASE("a retained successor terminal survives disconnect until its handoff arrives") {
    lobby_fixture predecessor;
    lobby_fixture successor;
    lobby_fixture client;
    lobby_fault_transport faults;
    const std::string predecessor_id = predecessor.settings.product_user_id();
    const std::string successor_id = successor.settings.product_user_id();
    const std::string client_id = client.settings.product_user_id();
    const std::string lobby_id =
        create_joinable_lobby(predecessor, "future-successor-terminal");
    const u64 incarnation = predecessor.lobby.lobby_incarnation_for_test(lobby_id);
    make_known_peer(predecessor, client_id);
    make_known_peer(client, predecessor_id);
    REQUIRE(faults.attach(predecessor));
    REQUIRE(faults.attach(successor));
    REQUIRE(faults.attach(client));

    EOS_Lobby_AddNotifyLobbyMemberStatusReceivedOptions status_options = {};
    status_options.ApiVersion =
        EOS_LOBBY_ADDNOTIFYLOBBYMEMBERSTATUSRECEIVED_API_LATEST;
    const EOS_NotificationId status_note =
        client.lobby.add_notify_lobby_member_status_received(
            &status_options, 0, on_member_status);
    REQUIRE(status_note != EOS_INVALID_NOTIFICATIONID);

    join_by_id_capture joined;
    const lobby_fault_transport::ticket acknowledgement =
        begin_join_awaiting_ack(predecessor, client, faults, lobby_id, joined);
    deliver_ack_and_drop_echo(predecessor, client, faults, acknowledgement);
    make_known_peer(client, successor_id);
    make_known_peer(successor, client_id);

    lobby_destroy terminal;
    terminal.lobby_id = lobby_id;
    terminal.incarnation = incarnation;
    terminal.revision = 4;
    terminal.reason = static_cast<i32>(EOS_ELobbyMemberStatus::EOS_LMS_CLOSED);
    inject_message(client, message_type::lobby_destroy, successor_id, terminal);
    CHECK(joined.callback_count == 0);
    REQUIRE(faults.disconnect_link(client, successor));

    const lobby_infos handoff = successor_handoff_snapshot(
        lobby_id, incarnation, predecessor_id, successor_id, client_id);
    inject_message(client, message_type::lobby_infos, predecessor_id, handoff);
    client.callbacks.tick();

    REQUIRE(joined.callback_count == 1);
    CHECK(joined.result == EOS_EResult::EOS_NotFound);
    CHECK(g_member_status_count == 0);
    CHECK(client.lobby.lobby_incarnation_for_test(lobby_id) == 0);
    client.lobby.remove_notify(status_note);
}

TEST_CASE("a handoff to an already disconnected successor never publishes the join") {
    lobby_fixture predecessor;
    lobby_fixture successor;
    lobby_fixture client;
    lobby_fault_transport faults;
    const std::string predecessor_id = predecessor.settings.product_user_id();
    const std::string successor_id = successor.settings.product_user_id();
    const std::string client_id = client.settings.product_user_id();
    const std::string lobby_id =
        create_joinable_lobby(predecessor, "handoff-disconnected-successor");
    make_known_peer(predecessor, successor_id);
    make_known_peer(successor, predecessor_id);
    make_known_peer(predecessor, client_id);
    make_known_peer(client, predecessor_id);
    REQUIRE(faults.attach(predecessor));
    REQUIRE(faults.attach(successor));
    REQUIRE(faults.attach(client));

    join_by_id_capture successor_join;
    REQUIRE(begin_join_awaiting_ack(predecessor, successor, faults, lobby_id,
                                    successor_join) != 0);
    complete_join_ack(predecessor, successor, faults);
    successor.callbacks.tick();
    REQUIRE(successor_join.callback_count == 1);
    REQUIRE(successor_join.result == EOS_EResult::EOS_Success);

    EOS_Lobby_AddNotifyLobbyMemberStatusReceivedOptions status_options = {};
    status_options.ApiVersion =
        EOS_LOBBY_ADDNOTIFYLOBBYMEMBERSTATUSRECEIVED_API_LATEST;
    const EOS_NotificationId status_note =
        client.lobby.add_notify_lobby_member_status_received(
            &status_options, 0, on_member_status);
    REQUIRE(status_note != EOS_INVALID_NOTIFICATIONID);
    g_member_status_count = 0;

    join_by_id_capture joined;
    const lobby_fault_transport::ticket acknowledgement =
        begin_join_awaiting_ack(predecessor, client, faults, lobby_id, joined);
    deliver_ack_and_drop_echo(predecessor, client, faults, acknowledgement);
    make_known_peer(client, successor_id);
    make_known_peer(successor, client_id);
    REQUIRE(faults.disconnect_link(client, successor));

    EOS_Lobby_PromoteMemberOptions promote = {};
    promote.ApiVersion = EOS_LOBBY_PROMOTEMEMBER_API_LATEST;
    promote.LobbyId = lobby_id.c_str();
    promote.LocalUserId = predecessor.me();
    promote.TargetUserId = successor.me();
    predecessor.lobby.promote_member(&promote, 0, on_promote);
    const std::vector<lobby_fault_transport::ticket> successor_snapshots = faults.matching(
        message_type::lobby_infos, predecessor_id, successor_id);
    const std::vector<lobby_fault_transport::ticket> client_snapshots = faults.matching(
        message_type::lobby_infos, predecessor_id, client_id);
    REQUIRE_FALSE(successor_snapshots.empty());
    REQUIRE_FALSE(client_snapshots.empty());
    const lobby_fault_transport::ticket successor_handoff = successor_snapshots.back();
    const lobby_fault_transport::ticket client_handoff = client_snapshots.back();
    REQUIRE(decode_lobby_infos_ticket(faults, successor_handoff).owner_id == successor_id);
    REQUIRE(decode_lobby_infos_ticket(faults, client_handoff).owner_id == successor_id);
    REQUIRE(faults.deliver(successor_handoff));
    REQUIRE(faults.deliver(client_handoff));

    CHECK(joined.callback_count == 0);
    CHECK(g_member_status_count == 0);
    client.lobby.expire_join_cleanup_for_test();
    client.callbacks.tick();
    REQUIRE(joined.callback_count == 1);
    CHECK(joined.result == EOS_EResult::EOS_TimedOut);
    CHECK(g_member_status_count == 0);

    EOS_Lobby_CopyLobbyDetailsHandleOptions copy = {};
    copy.ApiVersion = EOS_LOBBY_COPYLOBBYDETAILSHANDLE_API_LATEST;
    copy.LobbyId = lobby_id.c_str();
    copy.LocalUserId = client.me();
    EOS_HLobbyDetails hidden = reinterpret_cast<EOS_HLobbyDetails>(1);
    CHECK(client.lobby.copy_lobby_details_handle(&copy, &hidden) ==
          EOS_EResult::EOS_NotFound);
    CHECK(hidden == 0);

    join_by_id_capture blocked;
    EOS_Lobby_JoinLobbyByIdOptions rejoin = {};
    rejoin.ApiVersion = EOS_LOBBY_JOINLOBBYBYID_API_LATEST;
    rejoin.LobbyId = lobby_id.c_str();
    rejoin.LocalUserId = client.me();
    client.lobby.join_lobby_by_id(&rejoin, &blocked, on_join_by_id_capture);
    client.callbacks.tick();
    REQUIRE(blocked.callback_count == 1);
    CHECK(blocked.result == EOS_EResult::EOS_Lobby_PresenceLobbyExists);
    client.lobby.remove_notify(status_note);
}

TEST_CASE("an unsent cleanup recovers when the signed successor reconnects") {
    lobby_fixture predecessor;
    lobby_fixture successor;
    lobby_fixture client;
    lobby_fault_transport faults;
    const std::string predecessor_id = predecessor.settings.product_user_id();
    const std::string successor_id = successor.settings.product_user_id();
    const std::string client_id = client.settings.product_user_id();
    const std::string lobby_id =
        create_joinable_lobby(predecessor, "handoff-successor-reconnect");
    make_known_peer(predecessor, successor_id);
    make_known_peer(successor, predecessor_id);
    make_known_peer(predecessor, client_id);
    make_known_peer(client, predecessor_id);
    REQUIRE(faults.attach(predecessor));
    REQUIRE(faults.attach(successor));
    REQUIRE(faults.attach(client));

    join_by_id_capture successor_join;
    REQUIRE(begin_join_awaiting_ack(predecessor, successor, faults, lobby_id,
                                    successor_join) != 0);
    complete_join_ack(predecessor, successor, faults);
    successor.callbacks.tick();
    REQUIRE(successor_join.callback_count == 1);
    REQUIRE(successor_join.result == EOS_EResult::EOS_Success);

    EOS_Lobby_AddNotifyLobbyMemberStatusReceivedOptions status_options = {};
    status_options.ApiVersion =
        EOS_LOBBY_ADDNOTIFYLOBBYMEMBERSTATUSRECEIVED_API_LATEST;
    const EOS_NotificationId status_note =
        client.lobby.add_notify_lobby_member_status_received(
            &status_options, 0, on_member_status);
    REQUIRE(status_note != EOS_INVALID_NOTIFICATIONID);
    g_member_status_count = 0;

    join_by_id_capture joined;
    const lobby_fault_transport::ticket acknowledgement =
        begin_join_awaiting_ack(predecessor, client, faults, lobby_id, joined);
    deliver_ack_and_drop_echo(predecessor, client, faults, acknowledgement);
    make_known_peer(client, successor_id);
    make_known_peer(successor, client_id);
    REQUIRE(faults.disconnect_link(client, successor));

    EOS_Lobby_PromoteMemberOptions promote = {};
    promote.ApiVersion = EOS_LOBBY_PROMOTEMEMBER_API_LATEST;
    promote.LobbyId = lobby_id.c_str();
    promote.LocalUserId = predecessor.me();
    promote.TargetUserId = successor.me();
    predecessor.lobby.promote_member(&promote, 0, on_promote);
    const std::vector<lobby_fault_transport::ticket> successor_snapshots = faults.matching(
        message_type::lobby_infos, predecessor_id, successor_id);
    const std::vector<lobby_fault_transport::ticket> client_snapshots = faults.matching(
        message_type::lobby_infos, predecessor_id, client_id);
    REQUIRE_FALSE(successor_snapshots.empty());
    REQUIRE_FALSE(client_snapshots.empty());
    const lobby_fault_transport::ticket successor_handoff = successor_snapshots.back();
    const lobby_fault_transport::ticket client_handoff = client_snapshots.back();
    REQUIRE(decode_lobby_infos_ticket(faults, successor_handoff).owner_id == successor_id);
    REQUIRE(decode_lobby_infos_ticket(faults, client_handoff).owner_id == successor_id);
    REQUIRE(faults.deliver(successor_handoff));
    REQUIRE(faults.deliver(client_handoff));

    CHECK(joined.callback_count == 0);
    CHECK(g_member_status_count == 0);
    CHECK(faults.next(message_type::lobby_leave, client_id, successor_id) == 0);
    REQUIRE(faults.reconnect_link(client, successor));
    client.callbacks.tick();

    REQUIRE(joined.callback_count == 1);
    CHECK(joined.result == EOS_EResult::EOS_Success);
    CHECK(g_member_status_count == 1);
    CHECK(g_member_status == EOS_ELobbyMemberStatus::EOS_LMS_JOINED);
    CHECK(faults.next(message_type::lobby_leave, client_id, successor_id) == 0);

    EOS_HLobbyDetails details = client.details_for(lobby_id);
    EOS_LobbyDetails_GetLobbyOwnerOptions owner = {};
    owner.ApiVersion = EOS_LOBBYDETAILS_GETLOBBYOWNER_API_LATEST;
    CHECK(client.lobby.details_get_lobby_owner(details, &owner) == successor.me());
    EOS_LobbyDetails_GetMemberCountOptions count = {};
    count.ApiVersion = EOS_LOBBYDETAILS_GETMEMBERCOUNT_API_LATEST;
    CHECK(client.lobby.details_member_count(details, &count) == 3);
    client.lobby.details_release(details);
    client.lobby.remove_notify(status_note);
}

TEST_CASE("a cleanup Leave from an old host tenure cannot remove a later visible seat") {
    lobby_fixture predecessor;
    lobby_fixture successor;
    lobby_fixture client;
    lobby_fault_transport faults;
    const std::string predecessor_id = predecessor.settings.product_user_id();
    const std::string successor_id = successor.settings.product_user_id();
    const std::string client_id = client.settings.product_user_id();
    const std::string lobby_id =
        create_joinable_lobby(predecessor, "cleanup-old-host-tenure");
    make_known_peer(predecessor, successor_id);
    make_known_peer(successor, predecessor_id);
    make_known_peer(predecessor, client_id);
    make_known_peer(client, predecessor_id);
    REQUIRE(faults.attach(predecessor));
    REQUIRE(faults.attach(successor));
    REQUIRE(faults.attach(client));

    join_by_id_capture successor_join;
    REQUIRE(begin_join_awaiting_ack(predecessor, successor, faults, lobby_id,
                                    successor_join) != 0);
    complete_join_ack(predecessor, successor, faults);
    successor.callbacks.tick();
    REQUIRE(successor_join.callback_count == 1);

    join_by_id_capture joined;
    const lobby_fault_transport::ticket acknowledgement =
        begin_join_awaiting_ack(predecessor, client, faults, lobby_id, joined);
    deliver_ack_and_drop_echo(predecessor, client, faults, acknowledgement);
    make_known_peer(client, successor_id);
    make_known_peer(successor, client_id);

    client.lobby.advance_join_cleanup_for_test();
    client.callbacks.tick();
    const lobby_fault_transport::ticket delayed_cleanup = faults.next(
        message_type::lobby_leave, client_id, predecessor_id);
    REQUIRE(delayed_cleanup != 0);
    CHECK(joined.callback_count == 0);

    EOS_Lobby_PromoteMemberOptions promote = {};
    promote.ApiVersion = EOS_LOBBY_PROMOTEMEMBER_API_LATEST;
    promote.LobbyId = lobby_id.c_str();
    promote.LocalUserId = predecessor.me();
    promote.TargetUserId = successor.me();
    predecessor.lobby.promote_member(&promote, 0, on_promote);
    std::vector<lobby_fault_transport::ticket> to_successor = faults.matching(
        message_type::lobby_infos, predecessor_id, successor_id);
    std::vector<lobby_fault_transport::ticket> to_client = faults.matching(
        message_type::lobby_infos, predecessor_id, client_id);
    REQUIRE_FALSE(to_successor.empty());
    REQUIRE_FALSE(to_client.empty());
    const lobby_fault_transport::ticket first_handoff = to_successor.back();
    const lobby_fault_transport::ticket client_first_handoff = to_client.back();
    REQUIRE(decode_lobby_infos_ticket(faults, first_handoff).owner_id == successor_id);
    REQUIRE(decode_lobby_infos_ticket(faults, client_first_handoff).owner_id ==
            successor_id);
    REQUIRE(faults.deliver(first_handoff));
    REQUIRE(faults.deliver(client_first_handoff));
    client.callbacks.tick();
    REQUIRE(joined.callback_count == 1);
    REQUIRE(joined.result == EOS_EResult::EOS_Success);

    // The Leave from the host's earlier time arrives only now.
    promote.LocalUserId = successor.me();
    promote.TargetUserId = predecessor.me();
    successor.lobby.promote_member(&promote, 0, on_promote);
    std::vector<lobby_fault_transport::ticket> back_to_predecessor = faults.matching(
        message_type::lobby_infos, successor_id, predecessor_id);
    std::vector<lobby_fault_transport::ticket> back_to_client = faults.matching(
        message_type::lobby_infos, successor_id, client_id);
    REQUIRE_FALSE(back_to_predecessor.empty());
    REQUIRE_FALSE(back_to_client.empty());
    const lobby_fault_transport::ticket second_handoff = back_to_predecessor.back();
    const lobby_fault_transport::ticket client_second_handoff = back_to_client.back();
    REQUIRE(decode_lobby_infos_ticket(faults, second_handoff).owner_id == predecessor_id);
    REQUIRE(decode_lobby_infos_ticket(faults, client_second_handoff).owner_id ==
            predecessor_id);
    REQUIRE(faults.deliver(second_handoff));
    REQUIRE(faults.deliver(client_second_handoff));

    REQUIRE(faults.deliver(delayed_cleanup));
    EOS_HLobbyDetails details = predecessor.details_for(lobby_id);
    EOS_LobbyDetails_GetMemberCountOptions count = {};
    count.ApiVersion = EOS_LOBBYDETAILS_GETMEMBERCOUNT_API_LATEST;
    CHECK(predecessor.lobby.details_member_count(details, &count) == 3);
    EOS_LobbyDetails_GetLobbyOwnerOptions owner = {};
    owner.ApiVersion = EOS_LOBBYDETAILS_GETLOBBYOWNER_API_LATEST;
    CHECK(predecessor.lobby.details_get_lobby_owner(details, &owner) == predecessor.me());
    predecessor.lobby.details_release(details);
}

TEST_CASE("a successor snapshot cannot publish while its cleanup Leave is in flight") {
    lobby_fixture predecessor;
    lobby_fixture successor;
    lobby_fixture client;
    lobby_fault_transport faults;
    const std::string predecessor_id = predecessor.settings.product_user_id();
    const std::string successor_id = successor.settings.product_user_id();
    const std::string client_id = client.settings.product_user_id();
    const std::string lobby_id =
        create_joinable_lobby(predecessor, "successor-cleanup-in-flight");
    make_known_peer(predecessor, successor_id);
    make_known_peer(successor, predecessor_id);
    make_known_peer(predecessor, client_id);
    make_known_peer(client, predecessor_id);
    REQUIRE(faults.attach(predecessor));
    REQUIRE(faults.attach(successor));
    REQUIRE(faults.attach(client));

    join_by_id_capture successor_join;
    REQUIRE(begin_join_awaiting_ack(predecessor, successor, faults, lobby_id,
                                    successor_join) != 0);
    complete_join_ack(predecessor, successor, faults);
    successor.callbacks.tick();
    REQUIRE(successor_join.callback_count == 1);

    EOS_Lobby_AddNotifyLobbyMemberStatusReceivedOptions status_options = {};
    status_options.ApiVersion =
        EOS_LOBBY_ADDNOTIFYLOBBYMEMBERSTATUSRECEIVED_API_LATEST;
    const EOS_NotificationId status_note =
        client.lobby.add_notify_lobby_member_status_received(
            &status_options, 0, on_member_status);
    REQUIRE(status_note != EOS_INVALID_NOTIFICATIONID);
    g_member_status_count = 0;

    join_by_id_capture joined;
    const lobby_fault_transport::ticket acknowledgement =
        begin_join_awaiting_ack(predecessor, client, faults, lobby_id, joined);
    deliver_ack_and_drop_echo(predecessor, client, faults, acknowledgement);
    make_known_peer(client, successor_id);
    make_known_peer(successor, client_id);

    EOS_Lobby_PromoteMemberOptions promote = {};
    promote.ApiVersion = EOS_LOBBY_PROMOTEMEMBER_API_LATEST;
    promote.LobbyId = lobby_id.c_str();
    promote.LocalUserId = predecessor.me();
    promote.TargetUserId = successor.me();
    predecessor.lobby.promote_member(&promote, 0, on_promote);
    const std::vector<lobby_fault_transport::ticket> successor_snapshots = faults.matching(
        message_type::lobby_infos, predecessor_id, successor_id);
    const std::vector<lobby_fault_transport::ticket> client_snapshots = faults.matching(
        message_type::lobby_infos, predecessor_id, client_id);
    REQUIRE_FALSE(successor_snapshots.empty());
    REQUIRE_FALSE(client_snapshots.empty());
    const lobby_fault_transport::ticket successor_handoff = successor_snapshots.back();
    const lobby_fault_transport::ticket client_handoff = client_snapshots.back();
    REQUIRE(decode_lobby_infos_ticket(faults, successor_handoff).owner_id == successor_id);
    REQUIRE(decode_lobby_infos_ticket(faults, client_handoff).owner_id == successor_id);
    REQUIRE(faults.deliver(successor_handoff));

    // 17 revisions overflow the 16 that are kept.
    for (int i = 0; i < 17; ++i) {
        EOS_HLobbyModification modification =
            open_host_modification(successor, lobby_id);
        const std::string bucket = "b" + std::to_string(i);
        EOS_LobbyModification_SetBucketIdOptions set_bucket = {};
        set_bucket.ApiVersion = EOS_LOBBYMODIFICATION_SETBUCKETID_API_LATEST;
        set_bucket.BucketId = bucket.c_str();
        REQUIRE(successor.lobby.modification_set_bucket_id(modification, &set_bucket) ==
                EOS_EResult::EOS_Success);
        commit_host_modification(successor, modification);
        const lobby_fault_transport::ticket candidate = faults.next(
            message_type::lobby_infos, successor_id, client_id);
        REQUIRE(candidate != 0);
        REQUIRE(faults.deliver(candidate));
        const lobby_fault_transport::ticket predecessor_copy = faults.next(
            message_type::lobby_infos, successor_id, predecessor_id);
        if (predecessor_copy != 0) {
            REQUIRE(faults.drop(predecessor_copy));
        }
    }

    REQUIRE(faults.deliver(client_handoff));
    const lobby_fault_transport::ticket cleanup = faults.next(
        message_type::lobby_leave, client_id, successor_id);
    REQUIRE(cleanup != 0);
    CHECK(joined.callback_count == 0);
    CHECK(g_member_status_count == 0);

    EOS_HLobbyModification recovery_modification =
        open_host_modification(successor, lobby_id);
    EOS_LobbyModification_SetBucketIdOptions recovery_bucket = {};
    recovery_bucket.ApiVersion = EOS_LOBBYMODIFICATION_SETBUCKETID_API_LATEST;
    recovery_bucket.BucketId = "recovery";
    REQUIRE(successor.lobby.modification_set_bucket_id(
                recovery_modification, &recovery_bucket) == EOS_EResult::EOS_Success);
    commit_host_modification(successor, recovery_modification);
    const lobby_fault_transport::ticket recovery = faults.next(
        message_type::lobby_infos, successor_id, client_id);
    REQUIRE(recovery != 0);
    REQUIRE(faults.deliver(recovery));
    client.callbacks.tick();
    CHECK(joined.callback_count == 0);
    CHECK(g_member_status_count == 0);

    REQUIRE(faults.deliver(cleanup));
    const lobby_fault_transport::ticket cleanup_response = faults.next(
        message_type::lobby_leave_response, successor_id, client_id);
    REQUIRE(cleanup_response != 0);
    REQUIRE(faults.deliver(cleanup_response));
    client.callbacks.tick();

    REQUIRE(joined.callback_count == 1);
    CHECK(joined.result == EOS_EResult::EOS_TimedOut);
    CHECK(g_member_status_count == 0);
    EOS_HLobbyDetails successor_details = successor.details_for(lobby_id);
    EOS_LobbyDetails_GetMemberCountOptions count = {};
    count.ApiVersion = EOS_LOBBYDETAILS_GETMEMBERCOUNT_API_LATEST;
    CHECK(successor.lobby.details_member_count(successor_details, &count) == 2);
    successor.lobby.details_release(successor_details);
    client.lobby.remove_notify(status_note);
}

TEST_CASE("a cleanup response handoff drains a retained successor terminal before success") {
    lobby_fixture predecessor;
    lobby_fixture successor;
    lobby_fixture client;
    lobby_fault_transport faults;
    const std::string predecessor_id = predecessor.settings.product_user_id();
    const std::string successor_id = successor.settings.product_user_id();
    const std::string client_id = client.settings.product_user_id();
    const std::string lobby_id =
        create_joinable_lobby(predecessor, "cleanup-response-terminal");
    const u64 incarnation = predecessor.lobby.lobby_incarnation_for_test(lobby_id);
    make_known_peer(predecessor, successor_id);
    make_known_peer(successor, predecessor_id);
    make_known_peer(predecessor, client_id);
    make_known_peer(client, predecessor_id);
    REQUIRE(faults.attach(predecessor));
    REQUIRE(faults.attach(successor));
    REQUIRE(faults.attach(client));

    join_by_id_capture successor_join;
    REQUIRE(begin_join_awaiting_ack(predecessor, successor, faults, lobby_id,
                                    successor_join) != 0);
    complete_join_ack(predecessor, successor, faults);
    successor.callbacks.tick();
    REQUIRE(successor_join.callback_count == 1);

    EOS_Lobby_AddNotifyLobbyMemberStatusReceivedOptions status_options = {};
    status_options.ApiVersion =
        EOS_LOBBY_ADDNOTIFYLOBBYMEMBERSTATUSRECEIVED_API_LATEST;
    const EOS_NotificationId status_note =
        client.lobby.add_notify_lobby_member_status_received(
            &status_options, 0, on_member_status);
    REQUIRE(status_note != EOS_INVALID_NOTIFICATIONID);
    g_member_status_count = 0;

    join_by_id_capture joined;
    const lobby_fault_transport::ticket acknowledgement =
        begin_join_awaiting_ack(predecessor, client, faults, lobby_id, joined);
    deliver_ack_and_drop_echo(predecessor, client, faults, acknowledgement);
    make_known_peer(client, successor_id);
    client.lobby.advance_join_cleanup_for_test();
    client.callbacks.tick();
    const lobby_fault_transport::ticket cleanup = faults.next(
        message_type::lobby_leave, client_id, predecessor_id);
    REQUIRE(cleanup != 0);
    const lobby_leave_request cleanup_request = decode_lobby_leave_ticket(faults, cleanup);
    REQUIRE(cleanup_request.lobby_id == lobby_id);

    lobby_destroy terminal;
    terminal.lobby_id = lobby_id;
    terminal.incarnation = incarnation;
    terminal.revision = 5;
    terminal.reason = static_cast<i32>(EOS_ELobbyMemberStatus::EOS_LMS_CLOSED);
    inject_message(client, message_type::lobby_destroy, successor_id, terminal);

    EOS_Lobby_PromoteMemberOptions promote = {};
    promote.ApiVersion = EOS_LOBBY_PROMOTEMEMBER_API_LATEST;
    promote.LobbyId = lobby_id.c_str();
    promote.LocalUserId = predecessor.me();
    promote.TargetUserId = successor.me();
    predecessor.lobby.promote_member(&promote, 0, on_promote);
    const lobby_fault_transport::ticket direct_handoff = faults.next(
        message_type::lobby_infos, predecessor_id, client_id);
    REQUIRE(direct_handoff != 0);
    REQUIRE(faults.drop(direct_handoff));

    REQUIRE(faults.deliver(cleanup));
    const lobby_fault_transport::ticket response = faults.next(
        message_type::lobby_leave_response, predecessor_id, client_id);
    REQUIRE(response != 0);
    REQUIRE(faults.deliver(response));
    client.callbacks.tick();

    REQUIRE(joined.callback_count == 1);
    CHECK(joined.result == EOS_EResult::EOS_TimedOut);
    CHECK(g_member_status_count == 0);
    CHECK(client.lobby.lobby_incarnation_for_test(lobby_id) == 0);
    client.lobby.remove_notify(status_note);
}

TEST_CASE("an equal-revision changed-owner cleanup response cannot publish a handoff") {
    lobby_fixture predecessor;
    lobby_fixture successor;
    lobby_fixture client;
    lobby_fault_transport faults;
    const std::string predecessor_id = predecessor.settings.product_user_id();
    const std::string successor_id = successor.settings.product_user_id();
    const std::string client_id = client.settings.product_user_id();
    const std::string lobby_id =
        create_joinable_lobby(predecessor, "equal-revision-cleanup-handoff");
    const u64 incarnation = predecessor.lobby.lobby_incarnation_for_test(lobby_id);
    make_known_peer(predecessor, client_id);
    make_known_peer(client, predecessor_id);
    REQUIRE(faults.attach(predecessor));
    REQUIRE(faults.attach(successor));
    REQUIRE(faults.attach(client));

    EOS_Lobby_AddNotifyLobbyMemberStatusReceivedOptions status_options = {};
    status_options.ApiVersion =
        EOS_LOBBY_ADDNOTIFYLOBBYMEMBERSTATUSRECEIVED_API_LATEST;
    const EOS_NotificationId status_note =
        client.lobby.add_notify_lobby_member_status_received(
            &status_options, 0, on_member_status);
    REQUIRE(status_note != EOS_INVALID_NOTIFICATIONID);

    join_by_id_capture joined;
    const lobby_fault_transport::ticket acknowledgement =
        begin_join_awaiting_ack(predecessor, client, faults, lobby_id, joined);
    deliver_ack_and_drop_echo(predecessor, client, faults, acknowledgement);
    make_known_peer(client, successor_id);
    client.lobby.advance_join_cleanup_for_test();
    client.callbacks.tick();
    const lobby_fault_transport::ticket cleanup = faults.next(
        message_type::lobby_leave, client_id, predecessor_id);
    REQUIRE(cleanup != 0);
    const lobby_leave_request cleanup_request = decode_lobby_leave_ticket(faults, cleanup);
    REQUIRE(faults.drop(cleanup));

    lobby_infos equal_revision = joined_snapshot(
        lobby_id, predecessor_id, client_id, cleanup_request.expected_lobby_revision);
    equal_revision.incarnation = incarnation;
    equal_revision.owner_id = successor_id;
    lobby_member successor_member;
    successor_member.user_id = successor_id;
    successor_member.revision = equal_revision.revision;
    equal_revision.members.push_back(successor_member);
    equal_revision.available_slots = 1;

    lobby_mutation_response forged;
    forged.request_id = cleanup_request.request_id;
    forged.lobby_id = lobby_id;
    forged.player_id = client_id;
    forged.reason = static_cast<i32>(EOS_EResult::EOS_NotFound);
    forged.has_infos = true;
    forged.infos = equal_revision;
    inject_message(client, message_type::lobby_leave_response,
                   predecessor_id, forged);
    CHECK(joined.callback_count == 0);
    CHECK(g_member_status_count == 0);

    client.lobby.advance_join_cleanup_for_test();
    client.callbacks.tick();
    CHECK(joined.callback_count == 0);
    CHECK(g_member_status_count == 0);
    const lobby_fault_transport::ticket predecessor_retry = faults.next(
        message_type::lobby_leave, client_id, predecessor_id);
    REQUIRE(predecessor_retry != 0);
    CHECK(faults.next(message_type::lobby_leave, client_id, successor_id) == 0);
    REQUIRE(faults.drop(predecessor_retry));
    client.lobby.remove_notify(status_note);
}

TEST_CASE("lost join ACK echoes retry cleanup Leave until the host proves removal") {
    lobby_fixture host;
    lobby_fixture client;
    lobby_fault_transport faults;
    const std::string owner_id = host.settings.product_user_id();
    const std::string client_id = client.settings.product_user_id();
    const std::string lobby_id = create_joinable_lobby(host, "ack-cleanup-retry");
    make_known_peer(host, client_id);
    make_known_peer(client, owner_id);
    REQUIRE(faults.attach(host));
    REQUIRE(faults.attach(client));

    join_by_id_capture joined;
    EOS_Lobby_JoinLobbyByIdOptions join = {};
    join.ApiVersion = EOS_LOBBY_JOINLOBBYBYID_API_LATEST;
    join.LobbyId = lobby_id.c_str();
    join.LocalUserId = client.me();
    client.lobby.join_lobby_by_id(&join, &joined, on_join_by_id_capture);

    const lobby_fault_transport::ticket probe = faults.next(
        message_type::lobby_join_probe_request, client_id, owner_id);
    REQUIRE(probe != 0);
    REQUIRE(faults.deliver(probe));
    const lobby_fault_transport::ticket probe_response = faults.next(
        message_type::lobby_join_probe_response, owner_id, client_id);
    REQUIRE(probe_response != 0);
    REQUIRE(faults.deliver(probe_response));
    const lobby_fault_transport::ticket request = faults.next(
        message_type::lobby_join_request, client_id, owner_id);
    REQUIRE(request != 0);
    REQUIRE(faults.deliver(request));
    const lobby_fault_transport::ticket response = faults.next(
        message_type::lobby_join_response, owner_id, client_id);
    REQUIRE(response != 0);
    REQUIRE(faults.deliver(response));

    const lobby_fault_transport::ticket acknowledgement = faults.next(
        message_type::lobby_join_ack, client_id, owner_id);
    REQUIRE(acknowledgement != 0);
    REQUIRE(faults.deliver(acknowledgement));
    REQUIRE(host.lobby.provisional_join_count_for_test() == 0);
    const lobby_fault_transport::ticket lost_echo = faults.next(
        message_type::lobby_join_ack_response, owner_id, client_id);
    REQUIRE(lost_echo != 0);
    REQUIRE(faults.drop(lost_echo));

    // The deadline without a wait; the client must begin a Leave and not just forget.
    client.lobby.advance_join_cleanup_for_test();
    client.callbacks.tick();
    CHECK(joined.callback_count == 0);
    REQUIRE(client.lobby.pending_operation_count() == 1);
    const lobby_fault_transport::ticket first_leave = faults.next(
        message_type::lobby_leave, client_id, owner_id);
    REQUIRE(first_leave != 0);
    const std::vector<u8> first_leave_bytes = faults.serialized(first_leave);
    REQUIRE_FALSE(first_leave_bytes.empty());
    REQUIRE(faults.drop(first_leave));

    client.lobby.advance_join_cleanup_for_test();
    client.callbacks.tick();
    CHECK(joined.callback_count == 0);
    const lobby_fault_transport::ticket retried_leave = faults.next(
        message_type::lobby_leave, client_id, owner_id);
    REQUIRE(retried_leave != 0);
    CHECK(faults.serialized(retried_leave) == first_leave_bytes);
    REQUIRE(faults.deliver(retried_leave));
    const lobby_fault_transport::ticket cleanup_response = faults.next(
        message_type::lobby_leave_response, owner_id, client_id);
    REQUIRE(cleanup_response != 0);
    REQUIRE(faults.deliver(cleanup_response));

    client.callbacks.tick();
    REQUIRE(joined.callback_count == 1);
    CHECK(joined.result == EOS_EResult::EOS_TimedOut);
    CHECK(client.lobby.pending_operation_count() == 0);
    CHECK(client.lobby.lobby_incarnation_for_test(lobby_id) == 0);

    EOS_HLobbyDetails details = host.details_for(lobby_id);
    EOS_LobbyDetails_GetMemberCountOptions count = {};
    count.ApiVersion = EOS_LOBBYDETAILS_GETMEMBERCOUNT_API_LATEST;
    CHECK(host.lobby.details_member_count(details, &count) == 1);
    host.lobby.details_release(details);
    CHECK(faults.pending_count() == 0);
}

TEST_CASE("a predecessor handoff received during ACK cleanup proves the committed join") {
    lobby_fixture host;
    lobby_fixture successor;
    lobby_fixture client;
    lobby_fault_transport faults;
    const std::string owner_id = host.settings.product_user_id();
    const std::string successor_id = successor.settings.product_user_id();
    const std::string client_id = client.settings.product_user_id();
    const std::string lobby_id = create_joinable_lobby(host, "cleanup-handoff");
    make_known_peer(host, successor_id);
    make_known_peer(successor, owner_id);
    make_known_peer(host, client_id);
    make_known_peer(client, owner_id);
    REQUIRE(faults.attach(host));
    REQUIRE(faults.attach(successor));
    REQUIRE(faults.attach(client));

    join_by_id_capture successor_join;
    REQUIRE(begin_join_awaiting_ack(host, successor, faults, lobby_id,
                                    successor_join) != 0);
    complete_join_ack(host, successor, faults);
    successor.callbacks.tick();
    REQUIRE(successor_join.callback_count == 1);
    REQUIRE(successor_join.result == EOS_EResult::EOS_Success);

    join_by_id_capture joined;
    const lobby_fault_transport::ticket acknowledgement =
        begin_join_awaiting_ack(host, client, faults, lobby_id, joined);
    deliver_ack_and_drop_echo(host, client, faults, acknowledgement);
    make_known_peer(client, successor_id);
    make_known_peer(successor, client_id);

    client.lobby.advance_join_cleanup_for_test();
    client.callbacks.tick();
    REQUIRE(joined.callback_count == 0);
    const lobby_fault_transport::ticket abandoned_leave = faults.next(
        message_type::lobby_leave, client_id, owner_id);
    REQUIRE(abandoned_leave != 0);

    EOS_Lobby_PromoteMemberOptions promote = {};
    promote.ApiVersion = EOS_LOBBY_PROMOTEMEMBER_API_LATEST;
    promote.LobbyId = lobby_id.c_str();
    promote.LocalUserId = host.me();
    promote.TargetUserId = successor.me();
    host.lobby.promote_member(&promote, 0, on_promote);
    const lobby_fault_transport::ticket successor_handoff = faults.next(
        message_type::lobby_infos, owner_id, successor_id);
    const lobby_fault_transport::ticket client_handoff = faults.next(
        message_type::lobby_infos, owner_id, client_id);
    REQUIRE(successor_handoff != 0);
    REQUIRE(client_handoff != 0);
    REQUIRE(faults.deliver(successor_handoff));
    REQUIRE(faults.deliver(client_handoff));
    REQUIRE(faults.drop(abandoned_leave));

    client.callbacks.tick();
    REQUIRE(joined.callback_count == 1);
    CHECK(joined.result == EOS_EResult::EOS_Success);
    CHECK(client.lobby.pending_operation_count() == 0);
    EOS_HLobbyDetails details = client.details_for(lobby_id);
    EOS_LobbyDetails_GetLobbyOwnerOptions owner = {};
    owner.ApiVersion = EOS_LOBBYDETAILS_GETLOBBYOWNER_API_LATEST;
    CHECK(client.lobby.details_get_lobby_owner(details, &owner) == successor.me());
    client.lobby.details_release(details);
}

TEST_CASE("a self-promotion handoff received during ACK cleanup completes as host") {
    lobby_fixture host;
    lobby_fixture client;
    lobby_fault_transport faults;
    const std::string owner_id = host.settings.product_user_id();
    const std::string client_id = client.settings.product_user_id();
    const std::string lobby_id = create_joinable_lobby(host, "cleanup-self-promotion");
    make_known_peer(host, client_id);
    make_known_peer(client, owner_id);
    REQUIRE(faults.attach(host));
    REQUIRE(faults.attach(client));

    join_by_id_capture joined;
    const lobby_fault_transport::ticket acknowledgement =
        begin_join_awaiting_ack(host, client, faults, lobby_id, joined);
    deliver_ack_and_drop_echo(host, client, faults, acknowledgement);
    client.lobby.advance_join_cleanup_for_test();
    client.callbacks.tick();
    const lobby_fault_transport::ticket abandoned_leave = faults.next(
        message_type::lobby_leave, client_id, owner_id);
    REQUIRE(abandoned_leave != 0);

    EOS_Lobby_PromoteMemberOptions promote = {};
    promote.ApiVersion = EOS_LOBBY_PROMOTEMEMBER_API_LATEST;
    promote.LobbyId = lobby_id.c_str();
    promote.LocalUserId = host.me();
    promote.TargetUserId = client.me();
    host.lobby.promote_member(&promote, 0, on_promote);
    const lobby_fault_transport::ticket handoff = faults.next(
        message_type::lobby_infos, owner_id, client_id);
    REQUIRE(handoff != 0);
    REQUIRE(faults.deliver(handoff));
    REQUIRE(faults.drop(abandoned_leave));

    client.callbacks.tick();
    REQUIRE(joined.callback_count == 1);
    CHECK(joined.result == EOS_EResult::EOS_Success);
    EOS_HLobbyDetails details = client.details_for(lobby_id);
    EOS_LobbyDetails_GetLobbyOwnerOptions owner = {};
    owner.ApiVersion = EOS_LOBBYDETAILS_GETLOBBYOWNER_API_LATEST;
    CHECK(client.lobby.details_get_lobby_owner(details, &owner) == client.me());
    client.lobby.details_release(details);
}

TEST_CASE("an owner disconnect while awaiting ACK quarantines a lost successor handoff") {
    lobby_fixture host;
    lobby_fixture successor;
    lobby_fixture client;
    lobby_fault_transport faults;
    const std::string owner_id = host.settings.product_user_id();
    const std::string successor_id = successor.settings.product_user_id();
    const std::string client_id = client.settings.product_user_id();
    const std::string lobby_id = create_joinable_lobby(host, "cleanup-disconnect");
    make_known_peer(host, successor_id);
    make_known_peer(successor, owner_id);
    make_known_peer(host, client_id);
    make_known_peer(client, owner_id);
    REQUIRE(faults.attach(host));
    REQUIRE(faults.attach(successor));
    REQUIRE(faults.attach(client));

    join_by_id_capture successor_join;
    REQUIRE(begin_join_awaiting_ack(host, successor, faults, lobby_id,
                                    successor_join) != 0);
    complete_join_ack(host, successor, faults);
    successor.callbacks.tick();

    join_by_id_capture joined;
    const lobby_fault_transport::ticket acknowledgement =
        begin_join_awaiting_ack(host, client, faults, lobby_id, joined);
    deliver_ack_and_drop_echo(host, client, faults, acknowledgement);
    make_known_peer(client, successor_id);
    make_known_peer(successor, client_id);

    EOS_Lobby_PromoteMemberOptions promote = {};
    promote.ApiVersion = EOS_LOBBY_PROMOTEMEMBER_API_LATEST;
    promote.LobbyId = lobby_id.c_str();
    promote.LocalUserId = host.me();
    promote.TargetUserId = successor.me();
    host.lobby.promote_member(&promote, 0, on_promote);
    const lobby_fault_transport::ticket successor_handoff = faults.next(
        message_type::lobby_infos, owner_id, successor_id);
    const lobby_fault_transport::ticket lost_client_handoff = faults.next(
        message_type::lobby_infos, owner_id, client_id);
    REQUIRE(successor_handoff != 0);
    REQUIRE(lost_client_handoff != 0);
    REQUIRE(faults.deliver(successor_handoff));
    REQUIRE(faults.drop(lost_client_handoff));

    const lobby_fault_transport::ticket disconnect =
        faults.schedule_disconnect(client, owner_id);
    REQUIRE(disconnect != 0);
    REQUIRE(faults.deliver(disconnect));
    client.callbacks.tick();
    CHECK(joined.callback_count == 0);

    client.lobby.expire_join_cleanup_for_test();
    client.callbacks.tick();
    REQUIRE(joined.callback_count == 1);
    CHECK(joined.result == EOS_EResult::EOS_TimedOut);
    CHECK(client.lobby.pending_operation_count() == 0);

    EOS_Lobby_CopyLobbyDetailsHandleOptions copy = {};
    copy.ApiVersion = EOS_LOBBY_COPYLOBBYDETAILSHANDLE_API_LATEST;
    copy.LobbyId = lobby_id.c_str();
    copy.LocalUserId = client.me();
    EOS_HLobbyDetails hidden = reinterpret_cast<EOS_HLobbyDetails>(1);
    CHECK(client.lobby.copy_lobby_details_handle(&copy, &hidden) == EOS_EResult::EOS_NotFound);
    CHECK(hidden == 0);

    EOS_HLobbyDetails successor_details = successor.details_for(lobby_id);
    EOS_LobbyDetails_GetMemberCountOptions count = {};
    count.ApiVersion = EOS_LOBBYDETAILS_GETMEMBERCOUNT_API_LATEST;
    CHECK(successor.lobby.details_member_count(successor_details, &count) == 3);
    successor.lobby.details_release(successor_details);

    join_by_id_capture blocked;
    EOS_Lobby_JoinLobbyByIdOptions rejoin = {};
    rejoin.ApiVersion = EOS_LOBBY_JOINLOBBYBYID_API_LATEST;
    rejoin.LobbyId = lobby_id.c_str();
    rejoin.LocalUserId = client.me();
    client.lobby.join_lobby_by_id(&rejoin, &blocked, on_join_by_id_capture);
    client.callbacks.tick();
    REQUIRE(blocked.callback_count == 1);
    CHECK(blocked.result == EOS_EResult::EOS_Lobby_PresenceLobbyExists);
}

TEST_CASE("a lost destroy terminal ends in bounded hidden quarantine and late terminal converges it") {
    lobby_fixture host;
    lobby_fixture client;
    lobby_fault_transport faults;
    const std::string owner_id = host.settings.product_user_id();
    const std::string client_id = client.settings.product_user_id();
    const std::string lobby_id = create_joinable_lobby(host, "cleanup-lost-terminal");
    const u64 incarnation = host.lobby.lobby_incarnation_for_test(lobby_id);
    make_known_peer(host, client_id);
    make_known_peer(client, owner_id);
    REQUIRE(faults.attach(host));
    REQUIRE(faults.attach(client));

    EOS_Lobby_AddNotifyLobbyMemberStatusReceivedOptions status_options = {};
    status_options.ApiVersion =
        EOS_LOBBY_ADDNOTIFYLOBBYMEMBERSTATUSRECEIVED_API_LATEST;
    const EOS_NotificationId status_note =
        client.lobby.add_notify_lobby_member_status_received(
            &status_options, 0, on_member_status);
    REQUIRE(status_note != EOS_INVALID_NOTIFICATIONID);
    EOS_Lobby_AddNotifyLobbyUpdateReceivedOptions update_options = {};
    update_options.ApiVersion = EOS_LOBBY_ADDNOTIFYLOBBYUPDATERECEIVED_API_LATEST;
    const EOS_NotificationId update_note =
        client.lobby.add_notify_lobby_update_received(
            &update_options, 0, on_lobby_update);
    REQUIRE(update_note != EOS_INVALID_NOTIFICATIONID);

    join_by_id_capture joined;
    const lobby_fault_transport::ticket acknowledgement =
        begin_join_awaiting_ack(host, client, faults, lobby_id, joined);
    deliver_ack_and_drop_echo(host, client, faults, acknowledgement);

    EOS_Lobby_DestroyLobbyOptions destroy = {};
    destroy.ApiVersion = EOS_LOBBY_DESTROYLOBBY_API_LATEST;
    destroy.LobbyId = lobby_id.c_str();
    destroy.LocalUserId = host.me();
    host.lobby.destroy_lobby(&destroy, 0, on_simple);
    const lobby_fault_transport::ticket lost_terminal = faults.next(
        message_type::lobby_destroy, owner_id, client_id);
    REQUIRE(lost_terminal != 0);
    REQUIRE(faults.drop(lost_terminal));

    client.lobby.advance_join_cleanup_for_test();
    client.callbacks.tick();
    const lobby_fault_transport::ticket leave = faults.next(
        message_type::lobby_leave, client_id, owner_id);
    REQUIRE(leave != 0);
    REQUIRE(faults.deliver(leave));
    const lobby_fault_transport::ticket not_found = faults.next(
        message_type::lobby_leave_response, owner_id, client_id);
    REQUIRE(not_found != 0);
    REQUIRE(faults.deliver(not_found));
    CHECK(joined.callback_count == 0);

    client.lobby.expire_join_cleanup_for_test();
    client.callbacks.tick();
    REQUIRE(joined.callback_count == 1);
    CHECK(joined.result == EOS_EResult::EOS_TimedOut);
    CHECK(client.lobby.lobby_incarnation_for_test(lobby_id) == incarnation);

    EOS_Lobby_CopyLobbyDetailsHandleOptions copy = {};
    copy.ApiVersion = EOS_LOBBY_COPYLOBBYDETAILSHANDLE_API_LATEST;
    copy.LobbyId = lobby_id.c_str();
    copy.LocalUserId = client.me();
    EOS_HLobbyDetails hidden = reinterpret_cast<EOS_HLobbyDetails>(1);
    CHECK(client.lobby.copy_lobby_details_handle(&copy, &hidden) == EOS_EResult::EOS_NotFound);
    CHECK(hidden == 0);

    const std::size_t outbound_before_retry = client.lobby.outbound_message_count();
    client.lobby.expire_join_cleanup_for_test();
    client.callbacks.tick();
    CHECK(client.lobby.outbound_message_count() == outbound_before_retry + 1);
    const lobby_fault_transport::ticket slow_retry = faults.next(
        message_type::lobby_leave, client_id, owner_id);
    REQUIRE(slow_retry != 0);
    REQUIRE(faults.drop(slow_retry));
    REQUIRE(joined.callback_count == 1);
    CHECK(joined.result == EOS_EResult::EOS_TimedOut);

    lobby_destroy late_terminal;
    late_terminal.lobby_id = lobby_id;
    late_terminal.incarnation = incarnation;
    late_terminal.revision = 3;
    late_terminal.reason = static_cast<i32>(EOS_ELobbyMemberStatus::EOS_LMS_CLOSED);
    inject_message(client, message_type::lobby_destroy, owner_id, late_terminal);
    client.callbacks.tick();
    CHECK(client.lobby.lobby_incarnation_for_test(lobby_id) == 0);
    CHECK(joined.callback_count == 1);
    CHECK(g_member_status_count == 0);
    CHECK(g_lobby_update_count == 0);

    client.lobby.remove_notify(status_note);
    client.lobby.remove_notify(update_note);
}

TEST_CASE("a current-authority absent roster resolves pending and quarantined ACK cleanup") {
    lobby_fixture host;
    lobby_fixture client;
    lobby_fault_transport faults;
    const std::string owner_id = host.settings.product_user_id();
    const std::string client_id = client.settings.product_user_id();
    const std::string lobby_id = create_joinable_lobby(host, "cleanup-absent-roster");
    const u64 incarnation = host.lobby.lobby_incarnation_for_test(lobby_id);
    make_known_peer(host, client_id);
    make_known_peer(client, owner_id);
    REQUIRE(faults.attach(host));
    REQUIRE(faults.attach(client));

    join_by_id_capture joined;
    const lobby_fault_transport::ticket acknowledgement =
        begin_join_awaiting_ack(host, client, faults, lobby_id, joined);
    deliver_ack_and_drop_echo(host, client, faults, acknowledgement);
    client.lobby.advance_join_cleanup_for_test();
    client.callbacks.tick();
    const lobby_fault_transport::ticket cleanup = faults.next(
        message_type::lobby_leave, client_id, owner_id);
    REQUIRE(cleanup != 0);
    REQUIRE(faults.drop(cleanup));

    bool after_quarantine = false;
    SUBCASE("while cleanup callback is pending") {}
    SUBCASE("after cleanup callback entered quarantine") {
        after_quarantine = true;
        client.lobby.expire_join_cleanup_for_test();
        client.callbacks.tick();
        REQUIRE(joined.callback_count == 1);
        CHECK(joined.result == EOS_EResult::EOS_TimedOut);
        CHECK(client.lobby.lobby_incarnation_for_test(lobby_id) == incarnation);
    }
    if (!after_quarantine) {
        CHECK(joined.callback_count == 0);
    }

    lobby_infos absent = joined_snapshot(lobby_id, owner_id, client_id, 3);
    absent.incarnation = incarnation;
    absent.members.resize(1);
    absent.available_slots = 3;
    inject_message(client, message_type::lobby_infos, owner_id, absent);
    client.callbacks.tick();

    REQUIRE(joined.callback_count == 1);
    CHECK(joined.result == EOS_EResult::EOS_TimedOut);
    CHECK(client.lobby.lobby_incarnation_for_test(lobby_id) == 0);
}

TEST_CASE("cleanup absence below an authority overflow watermark stays fail closed") {
    lobby_fixture host;
    lobby_fixture client;
    lobby_fault_transport faults;
    const std::string owner_id = host.settings.product_user_id();
    const std::string client_id = client.settings.product_user_id();
    const std::string lobby_id = create_joinable_lobby(host, "cleanup-overflow-absence");
    const u64 incarnation = host.lobby.lobby_incarnation_for_test(lobby_id);
    make_known_peer(host, client_id);
    make_known_peer(client, owner_id);
    REQUIRE(faults.attach(host));
    REQUIRE(faults.attach(client));

    join_by_id_capture joined;
    const lobby_fault_transport::ticket acknowledgement =
        begin_join_awaiting_ack(host, client, faults, lobby_id, joined);

    lobby_infos equal_conflict = joined_snapshot(lobby_id, owner_id, client_id, 2);
    equal_conflict.incarnation = incarnation;
    equal_conflict.members.resize(1);
    equal_conflict.available_slots = 3;
    inject_message(client, message_type::lobby_infos, owner_id, equal_conflict);

    lobby_infos malformed = joined_snapshot(lobby_id, owner_id, client_id, 20);
    malformed.incarnation = incarnation;
    REQUIRE(malformed.members.size() == 2);
    malformed.members[1].revision = 1;
    inject_message(client, message_type::lobby_infos, owner_id, malformed);

    deliver_ack_and_drop_echo(host, client, faults, acknowledgement);
    client.lobby.advance_join_cleanup_for_test();
    client.callbacks.tick();
    const lobby_fault_transport::ticket cleanup = faults.next(
        message_type::lobby_leave, client_id, owner_id);
    REQUIRE(cleanup != 0);
    const lobby_leave_request cleanup_request = decode_lobby_leave_ticket(faults, cleanup);
    REQUIRE(faults.drop(cleanup));

    lobby_mutation_response answer;
    answer.request_id = cleanup_request.request_id;
    answer.lobby_id = lobby_id;
    answer.player_id = client_id;
    answer.reason = static_cast<i32>(EOS_EResult::EOS_NotFound);
    answer.has_infos = true;
    answer.infos = joined_snapshot(lobby_id, owner_id, client_id, 3);
    answer.infos.incarnation = incarnation;
    answer.infos.members.resize(1);
    answer.infos.available_slots = 3;
    inject_message(client, message_type::lobby_leave_response, owner_id, answer);
    client.callbacks.tick();

    CHECK(joined.callback_count == 0);
    CHECK(client.lobby.lobby_incarnation_for_test(lobby_id) == incarnation);

    answer.infos.revision = 21;
    inject_message(client, message_type::lobby_leave_response, owner_id, answer);
    client.callbacks.tick();

    REQUIRE(joined.callback_count == 1);
    CHECK(joined.result == EOS_EResult::EOS_TimedOut);
    CHECK(client.lobby.lobby_incarnation_for_test(lobby_id) == 0);
}

TEST_CASE("due quarantine retries rotate fairly when only one may run per frame") {
    lobby_fixture host;
    lobby_fixture client;
    lobby_fault_transport faults;
    const std::string owner_id = host.settings.product_user_id();
    const std::string client_id = client.settings.product_user_id();
    std::vector<std::string> lobby_ids;
    lobby_ids.push_back(create_joinable_lobby(
        host, "fair-quarantine-a", "fair-quarantine-a"));
    lobby_ids.push_back(create_joinable_lobby(
        host, "fair-quarantine-b", "fair-quarantine-b"));
    lobby_ids.push_back(create_joinable_lobby(
        host, "fair-quarantine-c", "fair-quarantine-c"));
    make_known_peer(host, client_id);
    make_known_peer(client, owner_id);
    REQUIRE(faults.attach(host));
    REQUIRE(faults.attach(client));

    std::vector<join_by_id_capture> joined(3);
    for (std::size_t i = 0; i < lobby_ids.size(); ++i) {
        const lobby_fault_transport::ticket acknowledgement =
            begin_join_awaiting_ack(host, client, faults, lobby_ids[i], joined[i]);
        deliver_ack_and_drop_echo(host, client, faults, acknowledgement);
    }

    client.lobby.advance_join_cleanup_for_test();
    client.callbacks.tick();
    std::vector<lobby_fault_transport::ticket> initial = faults.matching(
        message_type::lobby_leave, client_id, owner_id);
    REQUIRE(initial.size() == lobby_ids.size());
    std::set<std::string> initial_ids;
    for (std::size_t i = 0; i < initial.size(); ++i) {
        initial_ids.insert(decode_lobby_leave_ticket(faults, initial[i]).lobby_id);
        REQUIRE(faults.drop(initial[i]));
    }
    CHECK(initial_ids == std::set<std::string>(lobby_ids.begin(), lobby_ids.end()));

    client.lobby.expire_join_cleanup_for_test();
    client.callbacks.tick();
    for (std::size_t i = 0; i < joined.size(); ++i) {
        REQUIRE(joined[i].callback_count == 1);
        CHECK(joined[i].result == EOS_EResult::EOS_TimedOut);
    }

    client.lobby.set_quarantine_retry_limit_for_test(1);
    std::set<std::string> retried_ids;
    for (std::size_t frame = 0; frame < lobby_ids.size(); ++frame) {
        client.lobby.expire_join_cleanup_for_test();
        client.callbacks.tick();
        std::vector<lobby_fault_transport::ticket> retry = faults.matching(
            message_type::lobby_leave, client_id, owner_id);
        REQUIRE(retry.size() == 1);
        retried_ids.insert(decode_lobby_leave_ticket(faults, retry[0]).lobby_id);
        REQUIRE(faults.drop(retry[0]));
    }
    CHECK(retried_ids == std::set<std::string>(lobby_ids.begin(), lobby_ids.end()));

    EOS_Lobby_CopyLobbyDetailsHandleOptions copy = {};
    copy.ApiVersion = EOS_LOBBY_COPYLOBBYDETAILSHANDLE_API_LATEST;
    copy.LocalUserId = client.me();
    for (std::size_t i = 0; i < lobby_ids.size(); ++i) {
        copy.LobbyId = lobby_ids[i].c_str();
        EOS_HLobbyDetails hidden = reinterpret_cast<EOS_HLobbyDetails>(1);
        CHECK(client.lobby.copy_lobby_details_handle(&copy, &hidden) ==
              EOS_EResult::EOS_NotFound);
        CHECK(hidden == 0);
    }
}

TEST_CASE("a delayed old cleanup response cannot erase a recreated same-id join ACK") {
    lobby_fixture host;
    lobby_fixture client;
    lobby_fault_transport faults;
    const std::string owner_id = host.settings.product_user_id();
    const std::string client_id = client.settings.product_user_id();
    const std::string lobby_id = "cleanup-same-id";
    create_joinable_lobby(host, "cleanup-old", lobby_id.c_str());
    const u64 old_incarnation = host.lobby.lobby_incarnation_for_test(lobby_id);
    make_known_peer(host, client_id);
    make_known_peer(client, owner_id);
    REQUIRE(faults.attach(host));
    REQUIRE(faults.attach(client));

    join_by_id_capture old_join;
    const lobby_fault_transport::ticket old_acknowledgement =
        begin_join_awaiting_ack(host, client, faults, lobby_id, old_join);
    deliver_ack_and_drop_echo(host, client, faults, old_acknowledgement);
    client.lobby.advance_join_cleanup_for_test();
    client.callbacks.tick();
    const lobby_fault_transport::ticket old_leave = faults.next(
        message_type::lobby_leave, client_id, owner_id);
    REQUIRE(old_leave != 0);
    REQUIRE(faults.deliver(old_leave));
    const lobby_fault_transport::ticket delayed_old_response = faults.next(
        message_type::lobby_leave_response, owner_id, client_id);
    REQUIRE(delayed_old_response != 0);

    EOS_Lobby_DestroyLobbyOptions destroy = {};
    destroy.ApiVersion = EOS_LOBBY_DESTROYLOBBY_API_LATEST;
    destroy.LobbyId = lobby_id.c_str();
    destroy.LocalUserId = host.me();
    host.lobby.destroy_lobby(&destroy, 0, on_simple);
    host.callbacks.tick();
    lobby_destroy old_terminal;
    old_terminal.lobby_id = lobby_id;
    old_terminal.incarnation = old_incarnation;
    old_terminal.revision = 4;
    old_terminal.reason = static_cast<i32>(EOS_ELobbyMemberStatus::EOS_LMS_CLOSED);
    inject_message(client, message_type::lobby_destroy, owner_id, old_terminal);
    REQUIRE(client.lobby.lobby_incarnation_for_test(lobby_id) == 0);

    create_joinable_lobby(host, "cleanup-new", lobby_id.c_str());
    const u64 new_incarnation = host.lobby.lobby_incarnation_for_test(lobby_id);
    REQUIRE(new_incarnation != old_incarnation);
    join_by_id_capture new_join;
    const lobby_fault_transport::ticket new_acknowledgement =
        begin_join_awaiting_ack(host, client, faults, lobby_id, new_join);

    REQUIRE(faults.deliver(delayed_old_response));
    REQUIRE(faults.deliver(new_acknowledgement));
    const lobby_fault_transport::ticket new_echo = faults.next(
        message_type::lobby_join_ack_response, owner_id, client_id);
    REQUIRE(new_echo != 0);
    REQUIRE(faults.deliver(new_echo));
    client.callbacks.tick();

    REQUIRE(old_join.callback_count == 1);
    CHECK(old_join.result == EOS_EResult::EOS_TimedOut);
    REQUIRE(new_join.callback_count == 1);
    CHECK(new_join.result == EOS_EResult::EOS_Success);
    CHECK(client.lobby.lobby_incarnation_for_test(lobby_id) == new_incarnation);
}

TEST_CASE("a newer authority snapshot that overtakes the join verdict is retained") {
    lobby_fixture client;
    const std::string owner_id(32, 'a');
    const std::string lobby_id = "join-newer-snapshot";
    const u64 incarnation = 41;
    connect_lifecycle(client, owner_id);

    join_lifecycle_capture capture;
    EOS_Lobby_AddNotifyLobbyMemberStatusReceivedOptions status_options = {};
    status_options.ApiVersion =
        EOS_LOBBY_ADDNOTIFYLOBBYMEMBERSTATUSRECEIVED_API_LATEST;
    const EOS_NotificationId status_note =
        client.lobby.add_notify_lobby_member_status_received(
            &status_options, &capture, on_lifecycle_member_status);
    REQUIRE(status_note != EOS_INVALID_NOTIFICATIONID);
    EOS_Lobby_AddNotifyLobbyUpdateReceivedOptions update_options = {};
    update_options.ApiVersion = EOS_LOBBY_ADDNOTIFYLOBBYUPDATERECEIVED_API_LATEST;
    const EOS_NotificationId update_note =
        client.lobby.add_notify_lobby_update_received(
            &update_options, &capture, on_lifecycle_lobby_update);
    REQUIRE(update_note != EOS_INVALID_NOTIFICATIONID);

    EOS_Lobby_JoinLobbyByIdOptions join = {};
    join.ApiVersion = EOS_LOBBY_JOINLOBBYBYID_API_LATEST;
    join.LobbyId = lobby_id.c_str();
    join.LocalUserId = client.me();
    client.lobby.join_lobby_by_id(&join, &capture, on_lifecycle_join);
    lobby_join_probe_response probe;
    probe.request_id = 1;
    probe.incarnation = incarnation;
    probe.reason = static_cast<i32>(EOS_EResult::EOS_Success);
    inject_message(client, message_type::lobby_join_probe_response, owner_id, probe);

    lobby_infos base = joined_snapshot(lobby_id, owner_id,
                                       client.settings.product_user_id(), 2);
    base.incarnation = incarnation;
    base.bucket_id = "base";
    lobby_infos newer = base;
    newer.revision = 3;
    newer.bucket_id = "newer-before-verdict";
    inject_message(client, message_type::lobby_infos, owner_id, newer);

    lobby_join_response verdict;
    verdict.request_id = 1;
    verdict.lobby_id = lobby_id;
    verdict.player_id = client.settings.product_user_id();
    verdict.reason = static_cast<i32>(EOS_EResult::EOS_Success);
    verdict.has_infos = true;
    verdict.infos = base;
    inject_message(client, message_type::lobby_join_response, owner_id, verdict);
    lobby_join_ack acknowledgement;
    acknowledgement.request_id = 1;
    acknowledgement.lobby_id = lobby_id;
    acknowledgement.incarnation = incarnation;
    inject_message(client, message_type::lobby_join_ack_response, owner_id, acknowledgement);
    client.callbacks.tick();

    REQUIRE(capture.member_status_count == 1);
    CHECK(capture.last_member_status == EOS_ELobbyMemberStatus::EOS_LMS_JOINED);
    REQUIRE(capture.join_count == 1);
    CHECK(capture.join_result == EOS_EResult::EOS_Success);
    CHECK(capture.lobby_update_count == 0);
    REQUIRE(capture.visible_event_order.size() == 2);
    CHECK(capture.visible_event_order[0] == "member_status");
    CHECK(capture.visible_event_order[1] == "join");

    EOS_HLobbyDetails details = client.details_for(lobby_id);
    EOS_LobbyDetails_Info* info = 0;
    REQUIRE(client.lobby.details_copy_info(details, &info) == EOS_EResult::EOS_Success);
    REQUIRE(info != 0);
    CHECK(std::string(info->BucketId) == "newer-before-verdict");
    release_lobby_details_info(info);
    client.lobby.details_release(details);

    client.callbacks.tick();
    REQUIRE(capture.lobby_update_count == 1);
    REQUIRE(capture.visible_event_order.size() == 3);
    CHECK(capture.visible_event_order[2] == "lobby_update");
    client.callbacks.tick();
    CHECK(capture.lobby_update_count == 1);

    client.lobby.remove_notify(status_note);
    client.lobby.remove_notify(update_note);
}

TEST_CASE("an authority terminal that overtakes a join success wins") {
    lobby_fixture client;
    const std::string owner_id(32, 'b');
    const std::string lobby_id = "join-terminal-first";
    const u64 incarnation = 52;
    connect_lifecycle(client, owner_id);

    EOS_Lobby_JoinLobbyByIdOptions join = {};
    join.ApiVersion = EOS_LOBBY_JOINLOBBYBYID_API_LATEST;
    join.LobbyId = lobby_id.c_str();
    join.LocalUserId = client.me();
    client.lobby.join_lobby_by_id(&join, 0, on_join_by_id_result);
    lobby_join_probe_response probe;
    probe.request_id = 1;
    probe.incarnation = incarnation;
    probe.reason = static_cast<i32>(EOS_EResult::EOS_Success);
    inject_message(client, message_type::lobby_join_probe_response, owner_id, probe);

    lobby_destroy terminal;
    terminal.lobby_id = lobby_id;
    terminal.incarnation = incarnation;
    terminal.revision = 3;
    terminal.reason = static_cast<i32>(EOS_ELobbyMemberStatus::EOS_LMS_CLOSED);
    inject_message(client, message_type::lobby_destroy, owner_id, terminal);

    lobby_join_response verdict;
    verdict.request_id = 1;
    verdict.lobby_id = lobby_id;
    verdict.player_id = client.settings.product_user_id();
    verdict.reason = static_cast<i32>(EOS_EResult::EOS_Success);
    verdict.has_infos = true;
    verdict.infos = joined_snapshot(lobby_id, owner_id,
                                    client.settings.product_user_id(), 2);
    verdict.infos.incarnation = incarnation;
    inject_message(client, message_type::lobby_join_response, owner_id, verdict);
    client.callbacks.tick();
    CHECK(g_create_result == EOS_EResult::EOS_NotFound);

    EOS_Lobby_CopyLobbyDetailsHandleOptions copy = {};
    copy.ApiVersion = EOS_LOBBY_COPYLOBBYDETAILSHANDLE_API_LATEST;
    copy.LobbyId = lobby_id.c_str();
    copy.LocalUserId = client.me();
    EOS_HLobbyDetails details = reinterpret_cast<EOS_HLobbyDetails>(1);
    CHECK(client.lobby.copy_lobby_details_handle(&copy, &details) == EOS_EResult::EOS_NotFound);
    CHECK(details == 0);
}

TEST_CASE("future-owner state drains after its predecessor handoff arrives") {
    lobby_fixture client;
    const std::string first_owner(32, 'c');
    const std::string next_owner(32, 'd');
    const std::string lobby_id = "deferred-owner-chain";
    lobby_infos base = seed_joined_lobby(client, lobby_id, first_owner);
    connect_lifecycle(client, next_owner);

    lobby_infos handoff = base;
    handoff.revision = 3;
    handoff.owner_id = next_owner;
    handoff.bucket_id = "predecessor-handoff";
    lobby_member successor;
    successor.user_id = next_owner;
    successor.revision = 3;
    handoff.members.push_back(successor);
    handoff.available_slots = 1;

    lobby_infos successor_update = handoff;
    successor_update.revision = 4;
    successor_update.bucket_id = "successor-update";
    inject_message(client, message_type::lobby_infos, next_owner, successor_update);
    inject_message(client, message_type::lobby_infos, first_owner, handoff);

    EOS_HLobbyDetails details = client.details_for(lobby_id);
    EOS_LobbyDetails_Info* info = 0;
    REQUIRE(client.lobby.details_copy_info(details, &info) == EOS_EResult::EOS_Success);
    REQUIRE(info != 0);
    CHECK(std::string(info->BucketId) == "successor-update");
    release_lobby_details_info(info);
    EOS_LobbyDetails_GetLobbyOwnerOptions owner = {};
    owner.ApiVersion = EOS_LOBBYDETAILS_GETLOBBYOWNER_API_LATEST;
    CHECK(client.lobby.details_get_lobby_owner(details, &owner) ==
          id_registry::instance().get_product_user_id(next_owner));
    client.lobby.details_release(details);
}

TEST_CASE("a delayed terminal cannot close a recreated same-id lobby") {
    lobby_fixture client;
    const std::string owner_id(32, 'e');
    const std::string lobby_id = "same-id-new-incarnation";
    const u64 old_incarnation = 71;
    const u64 new_incarnation = 72;
    seed_joined_lobby(client, lobby_id, owner_id, true, old_incarnation);

    lobby_destroy old_terminal;
    old_terminal.lobby_id = lobby_id;
    old_terminal.incarnation = old_incarnation;
    old_terminal.revision = 3;
    old_terminal.reason = static_cast<i32>(EOS_ELobbyMemberStatus::EOS_LMS_CLOSED);
    inject_message(client, message_type::lobby_destroy, owner_id, old_terminal);
    seed_joined_lobby(client, lobby_id, owner_id, true, new_incarnation, 2);

    inject_message(client, message_type::lobby_destroy, owner_id, old_terminal);
    EOS_HLobbyDetails details = client.details_for(lobby_id);
    EOS_LobbyDetails_Info* info = 0;
    REQUIRE(client.lobby.details_copy_info(details, &info) == EOS_EResult::EOS_Success);
    REQUIRE(info != 0);
    CHECK(std::string(info->LobbyId) == lobby_id);
    release_lobby_details_info(info);
    client.lobby.details_release(details);
    CHECK(client.lobby.lobby_incarnation_for_test(lobby_id) == new_incarnation);
}

TEST_CASE("a stale modification handle cannot cross same-id lobby recreation") {
    lobby_fixture host;
    const std::string lobby_id = "same-id-stale-handle";
    create_joinable_lobby(host, "first-lifetime", lobby_id.c_str());
    EOS_HLobbyModification stale = open_host_modification(host, lobby_id);
    EOS_LobbyModification_SetBucketIdOptions bucket = {};
    bucket.ApiVersion = EOS_LOBBYMODIFICATION_SETBUCKETID_API_LATEST;
    bucket.BucketId = "stale-write";
    REQUIRE(host.lobby.modification_set_bucket_id(stale, &bucket) == EOS_EResult::EOS_Success);

    EOS_Lobby_DestroyLobbyOptions destroy = {};
    destroy.ApiVersion = EOS_LOBBY_DESTROYLOBBY_API_LATEST;
    destroy.LobbyId = lobby_id.c_str();
    destroy.LocalUserId = host.me();
    host.lobby.destroy_lobby(&destroy, 0, on_simple);
    host.callbacks.tick();
    REQUIRE(g_simple_result == EOS_EResult::EOS_Success);
    create_joinable_lobby(host, "second-lifetime", lobby_id.c_str());

    EOS_Lobby_UpdateLobbyOptions update = {};
    update.ApiVersion = EOS_LOBBY_UPDATELOBBY_API_LATEST;
    update.LobbyModificationHandle = stale;
    g_simple_callback_count = 0;
    g_simple_result = EOS_EResult::EOS_UnexpectedError;
    host.lobby.update_lobby(&update, 0, on_update_lobby);
    host.callbacks.tick();
    REQUIRE(g_simple_callback_count == 1);
    CHECK(g_simple_result == EOS_EResult::EOS_NotFound);

    EOS_HLobbyDetails details = host.details_for(lobby_id);
    EOS_LobbyDetails_Info* info = 0;
    REQUIRE(host.lobby.details_copy_info(details, &info) == EOS_EResult::EOS_Success);
    REQUIRE(info != 0);
    CHECK(std::string(info->BucketId) == "second-lifetime");
    release_lobby_details_info(info);
    host.lobby.details_release(details);
    host.lobby.modification_release(stale);
}

TEST_CASE("a stale full member handle cannot observe a same-id replacement epoch") {
    lobby_fixture host;
    const std::string lobby_id = "same-id-full-stale-handle";
    create_joinable_lobby(host, "full-first-lifetime", lobby_id.c_str());

    EOS_HLobbyModification populate = open_host_modification(host, lobby_id);
    EOS_LobbyModification_AddMemberAttributeOptions add = {};
    add.ApiVersion = EOS_LOBBYMODIFICATION_ADDMEMBERATTRIBUTE_API_LATEST;
    add.Visibility = EOS_ELobbyAttributeVisibility::EOS_LAT_PUBLIC;
    for (u32 i = 0; i < EOS_LOBBYMODIFICATION_MAX_ATTRIBUTES; ++i) {
        const std::string key = std::string("old-member-") + std::to_string(i);
        EOS_Lobby_AttributeData data = int64_attr(key.c_str(), i);
        add.Attribute = &data;
        REQUIRE(host.lobby.modification_add_member_attribute(populate, &add) ==
                EOS_EResult::EOS_Success);
    }
    EOS_Lobby_UpdateLobbyOptions update = {};
    update.ApiVersion = EOS_LOBBY_UPDATELOBBY_API_LATEST;
    update.LobbyModificationHandle = populate;
    g_simple_callback_count = 0;
    g_simple_result = EOS_EResult::EOS_UnexpectedError;
    host.lobby.update_lobby(&update, 0, on_update_lobby);
    host.callbacks.tick();
    REQUIRE(g_simple_callback_count == 1);
    REQUIRE(g_simple_result == EOS_EResult::EOS_Success);
    host.lobby.modification_release(populate);

    EOS_HLobbyModification stale = open_host_modification(host, lobby_id);
    EOS_Lobby_AttributeData overflow = int64_attr("old-member-overflow", 1);
    add.Attribute = &overflow;
    REQUIRE(host.lobby.modification_add_member_attribute(stale, &add) ==
            EOS_EResult::EOS_LimitExceeded);

    EOS_Lobby_DestroyLobbyOptions destroy = {};
    destroy.ApiVersion = EOS_LOBBY_DESTROYLOBBY_API_LATEST;
    destroy.LobbyId = lobby_id.c_str();
    destroy.LocalUserId = host.me();
    g_simple_callback_count = 0;
    g_simple_result = EOS_EResult::EOS_UnexpectedError;
    host.lobby.destroy_lobby(&destroy, 0, on_simple);
    host.callbacks.tick();
    REQUIRE(g_simple_callback_count == 1);
    REQUIRE(g_simple_result == EOS_EResult::EOS_Success);

    SUBCASE("a hidden joining placeholder cannot change the setter result") {
        const std::string remote_owner(32, '9');
        connect_lifecycle(host, remote_owner);
        EOS_Lobby_JoinLobbyByIdOptions join = {};
        join.ApiVersion = EOS_LOBBY_JOINLOBBYBYID_API_LATEST;
        join.LobbyId = lobby_id.c_str();
        join.LocalUserId = host.me();
        host.lobby.join_lobby_by_id(&join, 0, on_join_by_id_result);

        CHECK(host.lobby.modification_add_member_attribute(stale, &add) ==
              EOS_EResult::EOS_LimitExceeded);
    }

    SUBCASE("a visible replacement cannot authorize the stale epoch") {
        create_joinable_lobby(host, "full-second-lifetime", lobby_id.c_str());
        CHECK(host.lobby.modification_add_member_attribute(stale, &add) ==
              EOS_EResult::EOS_LimitExceeded);

        EOS_LobbyModification_SetBucketIdOptions bucket = {};
        bucket.ApiVersion = EOS_LOBBYMODIFICATION_SETBUCKETID_API_LATEST;
        bucket.BucketId = "stale-replacement-write";
        CHECK(host.lobby.modification_set_bucket_id(stale, &bucket) ==
              EOS_EResult::EOS_Lobby_NotOwner);
    }

    host.lobby.modification_release(stale);
}

TEST_CASE("join replay window accepts modest cross-lobby request reordering") {
    lobby_fixture host;
    const std::string peer_id(32, 'f');
    const std::string first_id = create_joinable_lobby(host, "watermark-one",
                                                       "watermark-lobby-one");
    const std::string second_id = create_joinable_lobby(host, "watermark-two",
                                                        "watermark-lobby-two");
    make_known_peer(host, peer_id);

    lobby_join_request later;
    later.request_id = 2;
    later.lobby_id = second_id;
    later.incarnation = host.lobby.lobby_incarnation_for_test(second_id);
    later.member.user_id = peer_id;
    inject_message(host, message_type::lobby_join_request, peer_id, later);
    lobby_join_request earlier = later;
    earlier.request_id = 1;
    earlier.lobby_id = first_id;
    earlier.incarnation = host.lobby.lobby_incarnation_for_test(first_id);
    inject_message(host, message_type::lobby_join_request, peer_id, earlier);

    EOS_LobbyDetails_GetMemberCountOptions count = {};
    count.ApiVersion = EOS_LOBBYDETAILS_GETMEMBERCOUNT_API_LATEST;
    EOS_HLobbyDetails details = host.details_for(first_id);
    CHECK(host.lobby.details_member_count(details, &count) == 2);
    host.lobby.details_release(details);
    details = host.details_for(second_id);
    CHECK(host.lobby.details_member_count(details, &count) == 2);
    host.lobby.details_release(details);
}

TEST_CASE("failed lobby IDs cannot exhaust accepted-join replay state") {
    lobby_fixture host;
    const std::string peer_id(32, '7');
    const std::string lobby_id = create_joinable_lobby(host, "replay-window-live");
    make_known_peer(host, peer_id);

    lobby_join_request request;
    request.member.user_id = peer_id;
    for (u64 id = 1; id <= 96; ++id) {
        request.request_id = id;
        request.lobby_id = std::string("missing-lobby-") + std::to_string(id);
        request.incarnation = id + 1000;
        inject_message(host, message_type::lobby_join_request, peer_id, request);
    }

    request.request_id = 97;
    request.lobby_id = lobby_id;
    request.incarnation = host.lobby.lobby_incarnation_for_test(lobby_id);
    inject_message(host, message_type::lobby_join_request, peer_id, request);
    EOS_HLobbyDetails details = host.details_for(lobby_id);
    EOS_LobbyDetails_GetMemberCountOptions count = {};
    count.ApiVersion = EOS_LOBBYDETAILS_GETMEMBERCOUNT_API_LATEST;
    CHECK(host.lobby.details_member_count(details, &count) == 2);
    host.lobby.details_release(details);
}

TEST_CASE("a signed absent roster retires a client whose earlier Leave response was lost") {
    lobby_fixture client;
    const std::string owner_id(32, '6');
    const std::string lobby_id = "leave-already-absent";
    const u64 incarnation = 91;
    lobby_infos installed =
        seed_joined_lobby(client, lobby_id, owner_id, true, incarnation);

    EOS_Lobby_LeaveLobbyOptions leave = {};
    leave.ApiVersion = EOS_LOBBY_LEAVELOBBY_API_LATEST;
    leave.LobbyId = lobby_id.c_str();
    leave.LocalUserId = client.me();
    g_simple_callback_count = 0;
    g_simple_result = EOS_EResult::EOS_UnexpectedError;
    client.lobby.leave_lobby(&leave, 0, on_leave);

    lobby_mutation_response absent;
    absent.request_id = 2;
    absent.lobby_id = lobby_id;
    absent.player_id = client.settings.product_user_id();
    absent.reason = static_cast<i32>(EOS_EResult::EOS_NotFound);
    absent.has_infos = true;
    absent.infos = installed;
    absent.infos.revision = 3;
    absent.infos.members.erase(absent.infos.members.begin() + 1);
    absent.infos.available_slots = 3;
    inject_message(client, message_type::lobby_leave_response, owner_id, absent);
    client.callbacks.tick();
    REQUIRE(g_simple_callback_count == 1);
    CHECK(g_simple_result == EOS_EResult::EOS_NotFound);

    EOS_Lobby_CopyLobbyDetailsHandleOptions copy = {};
    copy.ApiVersion = EOS_LOBBY_COPYLOBBYDETAILSHANDLE_API_LATEST;
    copy.LobbyId = lobby_id.c_str();
    copy.LocalUserId = client.me();
    EOS_HLobbyDetails details = reinterpret_cast<EOS_HLobbyDetails>(1);
    CHECK(client.lobby.copy_lobby_details_handle(&copy, &details) == EOS_EResult::EOS_NotFound);
    CHECK(details == 0);
}

namespace {

const std::size_t longest_value = 8192;

// Text without a short period, so a cut or shifted copy cannot compare equal.
std::string long_text(std::size_t length, unsigned seed) {
    std::string text;
    text.reserve(length);
    unsigned state = seed;
    while (text.size() < length) {
        state = state * 1103515245u + 12345u;
        text += static_cast<char>('A' + (state >> 16) % 26);
    }
    return text;
}

EOS_EResult add_lobby_value(lobby_fixture& fx, EOS_HLobbyModification modification,
                            const std::string& key, const std::string& value,
                            EOS_ELobbyAttributeVisibility visibility =
                                EOS_ELobbyAttributeVisibility::EOS_LAT_PUBLIC) {
    EOS_Lobby_AttributeData data = string_attr(key.c_str(), value.c_str());
    EOS_LobbyModification_AddAttributeOptions add = {};
    add.ApiVersion = EOS_LOBBYMODIFICATION_ADDATTRIBUTE_API_LATEST;
    add.Attribute = &data;
    add.Visibility = visibility;
    return fx.lobby.modification_add_attribute(modification, &add);
}

EOS_EResult add_member_value(lobby_fixture& fx, EOS_HLobbyModification modification,
                             const std::string& key, const std::string& value,
                             EOS_ELobbyAttributeVisibility visibility =
                                 EOS_ELobbyAttributeVisibility::EOS_LAT_PUBLIC) {
    EOS_Lobby_AttributeData data = string_attr(key.c_str(), value.c_str());
    EOS_LobbyModification_AddMemberAttributeOptions add = {};
    add.ApiVersion = EOS_LOBBYMODIFICATION_ADDMEMBERATTRIBUTE_API_LATEST;
    add.Attribute = &data;
    add.Visibility = visibility;
    return fx.lobby.modification_add_member_attribute(modification, &add);
}

EOS_EResult commit_result(lobby_fixture& fx, EOS_HLobbyModification modification) {
    g_simple_result = EOS_EResult::EOS_UnexpectedError;
    EOS_Lobby_UpdateLobbyOptions update = {};
    update.ApiVersion = EOS_LOBBY_UPDATELOBBY_API_LATEST;
    update.LobbyModificationHandle = modification;
    fx.lobby.update_lobby(&update, 0, on_update_lobby);
    fx.callbacks.tick();
    fx.lobby.modification_release(modification);
    return g_simple_result;
}

std::string taken_text(EOS_EResult result, EOS_Lobby_Attribute* attribute) {
    if (result != EOS_EResult::EOS_Success) {
        return "not copied";
    }
    const std::string text = attribute->Data->Value.AsUtf8;
    release_lobby_attribute(attribute);
    return text;
}

std::string value_by_key(lobby_fixture& fx, EOS_HLobbyDetails details, const char* key) {
    EOS_LobbyDetails_CopyAttributeByKeyOptions copy = {};
    copy.ApiVersion = EOS_LOBBYDETAILS_COPYATTRIBUTEBYKEY_API_LATEST;
    copy.AttrKey = key;
    EOS_Lobby_Attribute* attribute = 0;
    const EOS_EResult result = fx.lobby.details_copy_attribute_by_key(details, &copy, &attribute);
    return taken_text(result, attribute);
}

std::string value_by_index(lobby_fixture& fx, EOS_HLobbyDetails details, u32 index) {
    EOS_LobbyDetails_CopyAttributeByIndexOptions copy = {};
    copy.ApiVersion = EOS_LOBBYDETAILS_COPYATTRIBUTEBYINDEX_API_LATEST;
    copy.AttrIndex = index;
    EOS_Lobby_Attribute* attribute = 0;
    const EOS_EResult result =
        fx.lobby.details_copy_attribute_by_index(details, &copy, &attribute);
    return taken_text(result, attribute);
}

std::string member_value(lobby_fixture& fx, EOS_HLobbyDetails details, EOS_ProductUserId member,
                         const char* key) {
    EOS_LobbyDetails_CopyMemberAttributeByKeyOptions copy = {};
    copy.ApiVersion = EOS_LOBBYDETAILS_COPYMEMBERATTRIBUTEBYKEY_API_LATEST;
    copy.TargetUserId = member;
    copy.AttrKey = key;
    EOS_Lobby_Attribute* attribute = 0;
    const EOS_EResult result =
        fx.lobby.details_copy_member_attribute_by_key(details, &copy, &attribute);
    return taken_text(result, attribute);
}

EOS_HLobbySearch open_search(lobby_fixture& fx) {
    EOS_Lobby_CreateLobbySearchOptions create = {};
    create.ApiVersion = EOS_LOBBY_CREATELOBBYSEARCH_API_LATEST;
    create.MaxResults = EOS_LOBBY_MAX_SEARCH_RESULTS;
    EOS_HLobbySearch search = 0;
    REQUIRE(fx.lobby.create_lobby_search(&create, &search) == EOS_EResult::EOS_Success);
    return search;
}

EOS_EResult search_for(lobby_fixture& fx, EOS_HLobbySearch search, const std::string& key,
                       const std::string& value) {
    EOS_Lobby_AttributeData data = string_attr(key.c_str(), value.c_str());
    EOS_LobbySearch_SetParameterOptions set = {};
    set.ApiVersion = EOS_LOBBYSEARCH_SETPARAMETER_API_LATEST;
    set.Parameter = &data;
    set.ComparisonOp = EOS_EComparisonOp::EOS_CO_EQUAL;
    return fx.lobby.search_set_parameter(search, &set);
}

void start_search(lobby_fixture& fx, EOS_HLobbySearch search) {
    EOS_LobbySearch_FindOptions find = {};
    find.ApiVersion = EOS_LOBBYSEARCH_FIND_API_LATEST;
    find.LocalUserId = fx.me();
    fx.lobby.search_find(search, &find, 0, on_find);
}

EOS_HLobbyDetails search_row(lobby_fixture& fx, EOS_HLobbySearch search, u32 index) {
    EOS_LobbySearch_CopySearchResultByIndexOptions copy = {};
    copy.ApiVersion = EOS_LOBBYSEARCH_COPYSEARCHRESULTBYINDEX_API_LATEST;
    copy.LobbyIndex = index;
    EOS_HLobbyDetails details = 0;
    REQUIRE(fx.lobby.search_copy_result(search, &copy, &details) == EOS_EResult::EOS_Success);
    return details;
}

session_attribute wire_text(const std::string& key, const std::string& value) {
    session_attribute attribute;
    attribute.key = key;
    attribute.value_type = static_cast<i32>(EOS_EAttributeType::EOS_AT_STRING);
    attribute.as_string = value;
    return attribute;
}

void deliver_next(lobby_fault_transport& faults, message_type type, lobby_fixture& from,
                  lobby_fixture& to) {
    const lobby_fault_transport::ticket ticket = faults.next(
        type, from.settings.product_user_id(), to.settings.product_user_id());
    REQUIRE(ticket != 0);
    REQUIRE(faults.deliver(ticket));
}

} // namespace

TEST_CASE("an owner copies the longest lobby string value back whole") {
    lobby_fixture fx;
    const std::string lobby_id =
        fx.host("long-value", 4, EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED);
    EOS_HLobbyDetails kept = fx.details_for(lobby_id);
    const std::string value = long_text(longest_value, 1);

    EOS_HLobbyModification modification = open_host_modification(fx, lobby_id);
    REQUIRE(add_lobby_value(fx, modification, "rulebook", value) == EOS_EResult::EOS_Success);
    commit_host_modification(fx, modification);

    EOS_HLobbyDetails fresh = fx.details_for(lobby_id);
    CHECK(value_by_key(fx, fresh, "rulebook") == value);
    CHECK(value_by_index(fx, fresh, 0) == value);
    CHECK(value_by_key(fx, kept, "rulebook") == value);
    CHECK(value_by_index(fx, kept, 0) == value);
    fx.lobby.details_release(fresh);
    fx.lobby.details_release(kept);
}

TEST_CASE("a long lobby string value and its change reach a second member and a search") {
    lobby_fixture host;
    lobby_fixture client;
    lobby_fault_transport faults;
    const std::string lobby_id = join_over_fault_transport(host, client, faults, "long-value");
    EOS_HLobbyDetails kept = client.details_for(lobby_id);

    for (unsigned change = 1; change <= 2; ++change) {
        const std::string value = long_text(longest_value, change);
        EOS_HLobbyModification modification = open_host_modification(host, lobby_id);
        REQUIRE(add_lobby_value(host, modification, "rulebook", value) ==
                EOS_EResult::EOS_Success);
        commit_host_modification(host, modification);
        deliver_next(faults, message_type::lobby_infos, host, client);
        client.callbacks.tick();

        EOS_HLobbyDetails fresh = client.details_for(lobby_id);
        CHECK(value_by_key(client, fresh, "rulebook") == value);
        CHECK(value_by_index(client, fresh, 0) == value);
        CHECK(value_by_key(client, kept, "rulebook") == value);
        client.lobby.details_release(fresh);

        EOS_HLobbySearch search = open_search(client);
        REQUIRE(search_for(client, search, "rulebook", value) == EOS_EResult::EOS_Success);
        start_search(client, search);
        deliver_next(faults, message_type::lobby_search, client, host);
        deliver_next(faults, message_type::lobby_search_response, host, client);
        client.callbacks.tick();
        REQUIRE(client.lobby.search_result_count(search) == 1);
        EOS_HLobbyDetails found = search_row(client, search, 0);
        CHECK(value_by_key(client, found, "rulebook") == value);
        CHECK(value_by_index(client, found, 0) == value);
        client.lobby.details_release(found);
        client.lobby.search_release(search);
    }
    client.lobby.details_release(kept);
}

TEST_CASE("a member's long string value reaches the owner and comes back") {
    lobby_fixture host;
    lobby_fixture client;
    lobby_fault_transport faults;
    const std::string lobby_id = join_over_fault_transport(host, client, faults, "long-member");
    const std::string value = long_text(longest_value, 3);

    EOS_HLobbyModification modification = open_host_modification(client, lobby_id);
    REQUIRE(add_member_value(client, modification, "loadout", value) ==
            EOS_EResult::EOS_Success);
    EOS_Lobby_UpdateLobbyOptions update = {};
    update.ApiVersion = EOS_LOBBY_UPDATELOBBY_API_LATEST;
    update.LobbyModificationHandle = modification;
    client.lobby.update_lobby(&update, 0, on_update_lobby);
    client.lobby.modification_release(modification);
    deliver_next(faults, message_type::lobby_member_update, client, host);
    deliver_next(faults, message_type::lobby_member_update_response, host, client);
    client.callbacks.tick();
    CHECK(g_simple_result == EOS_EResult::EOS_Success);

    EOS_HLobbyDetails at_host = host.details_for(lobby_id);
    EOS_HLobbyDetails at_client = client.details_for(lobby_id);
    CHECK(member_value(host, at_host, client.me(), "loadout") == value);
    CHECK(member_value(client, at_client, client.me(), "loadout") == value);
    host.lobby.details_release(at_host);
    client.lobby.details_release(at_client);
}

TEST_CASE("a lobby string value is bounded in bytes at each call that takes one") {
    lobby_fixture fx;
    const std::string lobby_id =
        fx.host("value-bound", 4, EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED);
    EOS_HLobbyModification modification = open_host_modification(fx, lobby_id);
    EOS_HLobbySearch search = open_search(fx);
    std::string two_byte_text;
    for (std::size_t i = 0; i < longest_value / 2; ++i) {
        two_byte_text += "\xc3\xa9";
    }
    const std::string fitting[] = {long_text(longest_value, 4), two_byte_text};
    for (const std::string& value : fitting) {
        CHECK(add_lobby_value(fx, modification, "k", value) == EOS_EResult::EOS_Success);
        CHECK(add_member_value(fx, modification, "k", value) == EOS_EResult::EOS_Success);
        CHECK(search_for(fx, search, "k", value) == EOS_EResult::EOS_Success);
        const std::string longer = value + "x";
        CHECK(add_lobby_value(fx, modification, "k", longer) ==
              EOS_EResult::EOS_InvalidParameters);
        CHECK(add_member_value(fx, modification, "k", longer) ==
              EOS_EResult::EOS_InvalidParameters);
        CHECK(search_for(fx, search, "k", longer) == EOS_EResult::EOS_InvalidParameters);
    }
    fx.lobby.search_release(search);
    fx.lobby.modification_release(modification);
}

TEST_CASE("a lobby attribute key stays bounded at 64 characters") {
    lobby_fixture fx;
    const std::string lobby_id =
        fx.host("key-bound", 4, EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED);
    EOS_HLobbyModification modification = open_host_modification(fx, lobby_id);
    EOS_HLobbySearch search = open_search(fx);
    const std::string longest_key(64, 'k');
    CHECK(add_lobby_value(fx, modification, longest_key, "v") == EOS_EResult::EOS_Success);
    CHECK(add_member_value(fx, modification, longest_key, "v") == EOS_EResult::EOS_Success);
    CHECK(search_for(fx, search, longest_key, "v") == EOS_EResult::EOS_Success);
    CHECK(add_lobby_value(fx, modification, longest_key + "k", "v") ==
          EOS_EResult::EOS_InvalidParameters);
    CHECK(add_member_value(fx, modification, longest_key + "k", "v") ==
          EOS_EResult::EOS_InvalidParameters);
    CHECK(search_for(fx, search, longest_key + "k", "v") ==
          EOS_EResult::EOS_InvalidParameters);
    fx.lobby.search_release(search);
    fx.lobby.modification_release(modification);
}

TEST_CASE("a peer's lobby string values are held to the same bounds") {
    lobby_fixture fx;
    const std::string lobby_id(32, 'b');
    const std::string owner_id(32, 'c');
    const lobby_infos joined = seed_joined_lobby(fx, lobby_id, owner_id);
    EOS_HLobbyDetails kept = fx.details_for(lobby_id);
    const std::string value = long_text(longest_value, 5);

    lobby_infos refused = joined;
    refused.attributes.push_back(wire_text("rulebook", value + "x"));
    inject_lobby_infos(fx, refused, owner_id);
    CHECK(fx.lobby.details_attribute_count(kept) == 0);

    refused = joined;
    refused.attributes.push_back(wire_text(std::string(65, 'k'), "v"));
    inject_lobby_infos(fx, refused, owner_id);
    CHECK(fx.lobby.details_attribute_count(kept) == 0);

    refused = joined;
    refused.members[0].attributes.push_back(wire_text("loadout", value + "x"));
    refused.attributes.push_back(wire_text("seen", "v"));
    inject_lobby_infos(fx, refused, owner_id);
    CHECK(fx.lobby.details_attribute_count(kept) == 0);

    refused = joined;
    for (int i = 0; i < 16; ++i) {
        refused.attributes.push_back(wire_text("a" + std::to_string(i), value));
    }
    lobby_infos accepted = refused;
    refused.attributes.push_back(wire_text("one-more", "x"));
    inject_lobby_infos(fx, refused, owner_id);
    CHECK(fx.lobby.details_attribute_count(kept) == 0);

    for (int i = 0; i < 4; ++i) {
        accepted.members[0].attributes.push_back(wire_text("m" + std::to_string(i), value));
    }
    refused = accepted;
    refused.members[0].attributes.push_back(wire_text("one-more", "x"));
    inject_lobby_infos(fx, refused, owner_id);
    CHECK(fx.lobby.details_attribute_count(kept) == 0);

    inject_lobby_infos(fx, accepted, owner_id);
    CHECK(fx.lobby.details_attribute_count(kept) == 16);
    CHECK(value_by_key(fx, kept, "a15") == value);
    CHECK(member_value(fx, kept, id_registry::instance().get_product_user_id(owner_id), "m3") ==
          value);
    fx.lobby.details_release(kept);
}

TEST_CASE("a peer's search for a value over the bound gets no answer") {
    lobby_fixture host;
    lobby_fixture client;
    lobby_fault_transport faults;
    join_over_fault_transport(host, client, faults, "search-bound");
    lobby_search query;
    query.search_id = "1";
    query.max_results = 1;
    search_parameter parameter;
    parameter.attribute = wire_text("rulebook", long_text(longest_value + 1, 6));
    query.parameters.push_back(parameter);
    inject_message(host, message_type::lobby_search, client.settings.product_user_id(), query);
    CHECK(faults.pending_count() == 0);
    query.parameters[0].attribute.as_string.resize(longest_value);
    inject_message(host, message_type::lobby_search, client.settings.product_user_id(), query);
    CHECK(faults.pending_count() == 1);
}

TEST_CASE("a lobby's string values together stay inside what its owner may send") {
    lobby_fixture fx;
    const std::string lobby_id =
        fx.host("lobby-sum", 4, EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED);
    const std::string value = long_text(longest_value, 7);
    EOS_HLobbyModification first = open_host_modification(fx, lobby_id);
    EOS_HLobbyModification second = open_host_modification(fx, lobby_id);
    for (int i = 0; i < 16; ++i) {
        // Private values count as well: a later update may make them public.
        REQUIRE(add_lobby_value(fx, first, "a" + std::to_string(i), value,
                                i % 2 == 0 ? EOS_ELobbyAttributeVisibility::EOS_LAT_PUBLIC
                                           : EOS_ELobbyAttributeVisibility::EOS_LAT_PRIVATE) ==
                EOS_EResult::EOS_Success);
    }
    CHECK(add_lobby_value(fx, first, "one-more", "x") == EOS_EResult::EOS_LimitExceeded);
    CHECK(add_lobby_value(fx, first, "a0", long_text(longest_value, 8)) ==
          EOS_EResult::EOS_Success);
    CHECK(add_lobby_value(fx, first, "a1", value) == EOS_EResult::EOS_Success);
    CHECK(add_lobby_value(fx, second, "one-more", "x") == EOS_EResult::EOS_Success);
    CHECK(commit_result(fx, first) == EOS_EResult::EOS_Success);
    CHECK(commit_result(fx, second) == EOS_EResult::EOS_InvalidParameters);

    EOS_HLobbyDetails details = fx.details_for(lobby_id);
    CHECK(value_by_key(fx, details, "a0") == long_text(longest_value, 8));
    CHECK(value_by_key(fx, details, "one-more") == "not copied");
    fx.lobby.details_release(details);
}

TEST_CASE("a member's string values together stay inside that member's share") {
    lobby_fixture fx;
    const std::string lobby_id =
        fx.host("member-sum", 4, EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED);
    const std::string value = long_text(longest_value, 9);
    EOS_HLobbyModification first = open_host_modification(fx, lobby_id);
    EOS_HLobbyModification second = open_host_modification(fx, lobby_id);
    for (int i = 0; i < 4; ++i) {
        REQUIRE(add_member_value(fx, first, "m" + std::to_string(i), value,
                                 i % 2 == 0 ? EOS_ELobbyAttributeVisibility::EOS_LAT_PUBLIC
                                            : EOS_ELobbyAttributeVisibility::EOS_LAT_PRIVATE) ==
                EOS_EResult::EOS_Success);
    }
    CHECK(add_member_value(fx, first, "one-more", "x") == EOS_EResult::EOS_LimitExceeded);
    CHECK(add_member_value(fx, first, "m0", long_text(longest_value, 10)) ==
          EOS_EResult::EOS_Success);
    CHECK(add_member_value(fx, first, "m1", value) == EOS_EResult::EOS_Success);
    CHECK(add_member_value(fx, second, "one-more", "x") == EOS_EResult::EOS_Success);
    CHECK(commit_result(fx, first) == EOS_EResult::EOS_Success);
    CHECK(commit_result(fx, second) == EOS_EResult::EOS_InvalidParameters);
}

TEST_CASE("the largest full lobby still fits one frame") {
    lobby_fixture fx;
    const std::string lobby_id(60, 'b');
    const std::string owner_id(32, 'c');
    lobby_infos infos = seed_joined_lobby(fx, lobby_id, owner_id);
    EOS_HLobbyDetails kept = fx.details_for(lobby_id);
    infos.bucket_id = std::string(64, 'b');
    infos.max_members = 64;
    infos.available_slots = 0;
    while (infos.members.size() < 64) {
        lobby_member member;
        member.user_id = std::string(30, 'd') + std::to_string(10 + infos.members.size());
        infos.members.push_back(member);
    }
    for (int i = 0; i < 64; ++i) {
        const std::string key = std::string(62, 'k') + std::to_string(10 + i);
        infos.attributes.push_back(wire_text(key, std::string(2048, 'v')));
        for (lobby_member& member : infos.members) {
            member.attributes.push_back(wire_text(key, std::string(512, 'v')));
        }
    }
    byte_writer writer;
    serialize(writer, infos);
    CHECK(writer.data().size() < max_message_size * 3 / 4);
    inject_lobby_infos(fx, infos, owner_id);
    CHECK(fx.lobby.details_attribute_count(kept) == 64);
    fx.lobby.details_release(kept);
}

TEST_CASE("a search answer leaves out the rows that do not fit") {
    lobby_fixture host;
    lobby_fixture client;
    lobby_fault_transport faults;
    make_known_peer(host, client.settings.product_user_id());
    make_known_peer(client, host.settings.product_user_id());
    REQUIRE(faults.attach(host));
    REQUIRE(faults.attach(client));
    const std::string value = long_text(longest_value, 11);
    for (int i = 0; i < 40; ++i) {
        const std::string lobby_id =
            host.host("many-rows", 4, EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED);
        EOS_HLobbyModification modification = open_host_modification(host, lobby_id);
        for (int k = 0; k < 16; ++k) {
            REQUIRE(add_lobby_value(host, modification, "a" + std::to_string(k), value) ==
                    EOS_EResult::EOS_Success);
        }
        commit_host_modification(host, modification);
    }

    EOS_HLobbySearch search = open_search(client);
    REQUIRE(search_for(client, search, EOS_LOBBY_SEARCH_BUCKET_ID, "many-rows") ==
            EOS_EResult::EOS_Success);
    start_search(client, search);
    deliver_next(faults, message_type::lobby_search, client, host);
    const lobby_fault_transport::ticket answer =
        faults.next(message_type::lobby_search_response, host.settings.product_user_id(),
                    client.settings.product_user_id());
    REQUIRE(answer != 0);
    CHECK(faults.serialized(answer).size() < max_message_size * 3 / 4);
    REQUIRE(faults.deliver(answer));
    client.callbacks.tick();
    const u32 rows = client.lobby.search_result_count(search);
    CHECK(rows == 15);
    for (u32 i = 0; i < rows; ++i) {
        EOS_HLobbyDetails details = search_row(client, search, i);
        CHECK(value_by_key(client, details, "a15") == value);
        client.lobby.details_release(details);
    }
    client.lobby.search_release(search);
}

TEST_CASE("a repeated leave or member's update gets its first answer again") {
    lobby_fixture host;
    lobby_fixture client;
    lobby_fault_transport faults;
    const std::string owner_id = host.settings.product_user_id();
    const std::string client_id = client.settings.product_user_id();
    const std::string lobby_id = join_over_fault_transport(host, client, faults, "repeat-answer");
    EOS_EResult result = EOS_EResult::EOS_UnexpectedError;
    const auto answer = [&](message_type type) {
        const lobby_fault_transport::ticket response = faults.next(type, owner_id, client_id);
        REQUIRE(response != 0);
        const std::vector<u8> bytes = faults.serialized(response);
        result = static_cast<EOS_EResult>(
            decode_lobby_mutation_response_ticket(faults, response, type).reason);
        REQUIRE(faults.drop(response));
        return bytes;
    };

    lobby_member_update update;
    update.request_id = 1000;
    update.lobby_id = lobby_id;
    update.incarnation = host.lobby.lobby_incarnation_for_test(lobby_id);
    update.expected_lobby_revision = 2;
    update.member.user_id = client_id;
    update.member.revision = 2;
    inject_message(host, message_type::lobby_member_update, client_id, update);
    const std::vector<u8> updated = answer(message_type::lobby_member_update_response);
    CHECK(result == EOS_EResult::EOS_Success);
    inject_message(host, message_type::lobby_member_update, client_id, update);
    CHECK(answer(message_type::lobby_member_update_response) == updated);
    update.expected_lobby_revision = 3;
    inject_message(host, message_type::lobby_member_update, client_id, update);
    answer(message_type::lobby_member_update_response);
    CHECK(result == EOS_EResult::EOS_InvalidParameters);

    lobby_leave_request leave;
    leave.request_id = 1001;
    leave.lobby_id = lobby_id;
    leave.incarnation = update.incarnation;
    leave.expected_lobby_revision = 2;
    leave.expected_member_revision = 2;
    inject_message(host, message_type::lobby_leave, client_id, leave);
    const std::vector<u8> left = answer(message_type::lobby_leave_response);
    CHECK(result == EOS_EResult::EOS_Success);
    inject_message(host, message_type::lobby_leave, client_id, leave);
    CHECK(answer(message_type::lobby_leave_response) == left);
    leave.expected_lobby_revision = 3;
    inject_message(host, message_type::lobby_leave, client_id, leave);
    answer(message_type::lobby_leave_response);
    CHECK(result == EOS_EResult::EOS_InvalidParameters);
}

TEST_CASE("the answer to a retried cleanup ends the hidden seat") {
    lobby_fixture host;
    lobby_fixture client;
    lobby_fault_transport faults;
    const std::string owner_id = host.settings.product_user_id();
    const std::string client_id = client.settings.product_user_id();
    const std::string lobby_id = create_joinable_lobby(host, "hidden-seat");
    make_known_peer(host, client_id);
    make_known_peer(client, owner_id);
    REQUIRE(faults.attach(host));
    REQUIRE(faults.attach(client));
    join_by_id_capture joined;
    deliver_ack_and_drop_echo(host, client, faults,
                              begin_join_awaiting_ack(host, client, faults, lobby_id, joined));
    client.lobby.advance_join_cleanup_for_test();
    client.callbacks.tick();
    REQUIRE(faults.drop(faults.next(message_type::lobby_leave, client_id, owner_id)));
    client.lobby.expire_join_cleanup_for_test();
    client.callbacks.tick();
    REQUIRE(joined.result == EOS_EResult::EOS_TimedOut);

    client.lobby.expire_join_cleanup_for_test();
    client.callbacks.tick();
    REQUIRE(faults.deliver(faults.next(message_type::lobby_leave, client_id, owner_id)));
    CHECK(client.lobby.lobby_incarnation_for_test(lobby_id) != 0);
    REQUIRE(faults.deliver(faults.next(message_type::lobby_leave_response, owner_id, client_id)));
    CHECK(client.lobby.lobby_incarnation_for_test(lobby_id) == 0);
    client.lobby.expire_join_cleanup_for_test();
    client.callbacks.tick();
    CHECK(faults.next(message_type::lobby_leave, client_id, owner_id) == 0);
}

TEST_CASE("a lost join acknowledgement is sent again") {
    lobby_fixture host;
    lobby_fixture client;
    lobby_fault_transport faults;
    const std::string owner_id = host.settings.product_user_id();
    const std::string client_id = client.settings.product_user_id();
    const std::string lobby_id = create_joinable_lobby(host, "ack-again");
    make_known_peer(host, client_id);
    make_known_peer(client, owner_id);
    REQUIRE(faults.attach(host));
    REQUIRE(faults.attach(client));
    join_by_id_capture joined;
    REQUIRE(faults.drop(begin_join_awaiting_ack(host, client, faults, lobby_id, joined)));
    std::this_thread::sleep_for(std::chrono::milliseconds(275));
    client.callbacks.tick();
    complete_join_ack(host, client, faults);
    client.callbacks.tick();
    CHECK(joined.result == EOS_EResult::EOS_Success);
}

TEST_CASE("an owner who leaves a lobby without migration closes it") {
    lobby_fixture host;
    lobby_fixture client;
    lobby_fault_transport faults;
    const std::string owner_id = host.settings.product_user_id();
    const std::string client_id = client.settings.product_user_id();
    const std::string lobby_id =
        join_over_fault_transport(host, client, faults, "no-migration", false);
    EOS_Lobby_LeaveLobbyOptions leave = {};
    leave.ApiVersion = EOS_LOBBY_LEAVELOBBY_API_LATEST;
    leave.LobbyId = lobby_id.c_str();
    leave.LocalUserId = host.me();
    host.lobby.leave_lobby(&leave, 0, on_leave);
    host.callbacks.tick();
    CHECK(g_simple_result == EOS_EResult::EOS_Success);
    CHECK(faults.next(message_type::lobby_infos, owner_id, client_id) == 0);
    CHECK(faults.next(message_type::lobby_destroy, owner_id, client_id) != 0);
}

TEST_CASE("an owner stays when the news of its leaving could not be kept") {
    lobby_fixture host;
    lobby_fixture client;
    lobby_fault_transport faults;
    const std::string lobby_id = join_over_fault_transport(host, client, faults, "leave-cap");
    host.lobby.set_publication_limits_for_test(0, 0, 0);
    EOS_Lobby_LeaveLobbyOptions leave = {};
    leave.ApiVersion = EOS_LOBBY_LEAVELOBBY_API_LATEST;
    leave.LobbyId = lobby_id.c_str();
    leave.LocalUserId = host.me();
    host.lobby.leave_lobby(&leave, 0, on_leave);
    host.callbacks.tick();
    CHECK(g_simple_result == EOS_EResult::EOS_TooManyRequests);
    host.lobby.details_release(host.details_for(lobby_id));
}
