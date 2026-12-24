#include "interfaces/p2p.h"

#include "common/eos_names.h"
#include "core/label_registry.h"
#include "core/runtime.h"
#include "core/trace_event.h"
#include "core/tracer.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <memory>

#include "common/ids.h"
#include "common/types.h"
#include "core/callback_manager.h"
#include "core/frame_result.h"
#include "core/settings.h"
#include "interfaces/callback_info.h"
#include "net/messages.h"
#include "net/message_router.h"
#include "net/wire.h"

namespace eosr {

namespace {

const callback_type_id cb_connection_request = 1;
const callback_type_id cb_connection_established = 2;
const callback_type_id cb_connection_closed = 3;
const callback_type_id cb_connection_interrupted = 4;
const callback_type_id cb_packet_queue_full = 5;
const callback_type_id cb_query_nat = 6;

// Defaults the SDK reports until a game configures them.
const u16 default_port = 7777;
const u16 default_additional_ports = 99;

// The API's channel is a uint8_t, so anything above is malformed.
const i32 max_channel = 255;

// A size of zero is reported as unlimited, but no queue may grow without end; these limits always hold.
const u64 hard_queue_bytes = 4u * 1024u * 1024u;
const std::size_t hard_queue_packets = 4096;
const std::size_t hard_pending_connection_events = 4096;
const std::size_t hard_pending_overflow_events = 4096;
const std::size_t hard_notification_attempts_per_frame = 4096;

// The most one frame adds to a grace time: a game that did not run has not read its peers either.
constexpr std::chrono::milliseconds longest_frame(1000);

u64 effective_queue_bytes(u64 configured) {
    if (configured == EOS_P2P_MAX_QUEUE_SIZE_UNLIMITED || configured > hard_queue_bytes) {
        return hard_queue_bytes;
    }
    return configured;
}

bool exceeds_byte_limit(u64 held, u64 arriving, u64 limit) {
    return held > limit || arriving > limit - held;
}

// The socket name may come without its end; strnlen is not in C++11.
std::size_t bounded_length(const char* text, std::size_t max_length) {
    std::size_t length = 0;
    while (length < max_length && text[length] != '\0') {
        length++;
    }
    return length;
}

// 1 to 32 characters of a small alphabet; checked for the game's names and the peers'.
bool socket_name_is_valid(const std::string& name) {
    if (name.empty() || name.size() > EOS_P2P_SOCKETID_SOCKETNAME_SIZE - 1) {
        return false;
    }
    for (std::size_t i = 0; i < name.size(); i++) {
        const char c = name[i];
        const bool allowed = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                             (c >= '0' && c <= '9') || c == '-' || c == '_' || c == ' ' ||
                             c == '+' || c == '=' || c == '.';
        if (!allowed) {
            return false;
        }
    }
    return true;
}

bool socket_id_is_valid(const EOS_P2P_SocketId* socket) {
    if (socket == 0 || socket->ApiVersion != EOS_P2P_SOCKETID_API_LATEST) {
        return false;
    }
    return socket_name_is_valid(
        std::string(socket->SocketName,
                    bounded_length(socket->SocketName, EOS_P2P_SOCKETID_SOCKETNAME_SIZE)));
}

std::string socket_name_of(const EOS_P2P_SocketId* socket) {
    return std::string(socket->SocketName,
                       bounded_length(socket->SocketName, EOS_P2P_SOCKETID_SOCKETNAME_SIZE));
}

void write_socket_id(EOS_P2P_SocketId* out, const std::string& name) {
    if (out == 0) {
        return;
    }
    out->ApiVersion = EOS_P2P_SOCKETID_API_LATEST;
    std::memset(out->SocketName, 0, EOS_P2P_SOCKETID_SOCKETNAME_SIZE);
    const std::size_t copy = (name.size() < EOS_P2P_SOCKETID_SOCKETNAME_SIZE - 1)
                                 ? name.size()
                                 : EOS_P2P_SOCKETID_SOCKETNAME_SIZE - 1;
    std::memcpy(out->SocketName, name.data(), copy);
}

// The versions that added the fields: an older game passes a shorter struct, and reading on is unsafe.
const i32 sendpacket_with_reliability = 2;
const i32 sendpacket_with_disable_auto_accept = 3;
const i32 receivepacket_with_requested_channel = 2;
const i32 packet_size_with_requested_channel = 2;

// Null when the caller's struct is too old to have the field.
const u8* requested_channel_of(i32 version, i32 introduced, const u8* field) {
    return (version >= introduced) ? field : 0;
}

// A game older than the field never asked for loss, so its packets are reliable.
bool packet_must_arrive(const EOS_P2P_SendPacketOptions* options) {
    if (options->ApiVersion < sendpacket_with_reliability) {
        return true;
    }
    return options->Reliability != EOS_EPacketReliability::EOS_PR_UnreliableUnordered;
}

// Never the packet's body, which may hold anything; the peer and the socket are pseudonyms.
void trace_packet(const char* event, const std::string& peer, const std::string& socket,
                  u8 channel, std::size_t bytes, bool include_reliability, bool reliable) {
    tracer& trace = global_tracer();
    if (!trace.enabled()) return;
    std::vector<trace_field> fields;
    fields.push_back(make_field(field_id::peer,
                                tv_label(trace.label(label_kind::puid, peer))));
    fields.push_back(make_field(field_id::socket,
                                tv_label(trace.label(label_kind::socket, socket))));
    fields.push_back(make_field(field_id::channel, tv_int(channel)));
    fields.push_back(make_field(field_id::bytes, tv_uint(bytes)));
    if (include_reliability) {
        fields.push_back(make_field(field_id::reliability,
                                    tv_enum(reliable ? "reliable" : "unreliable")));
    }
    trace.record_net(event, fields);
}

const message_type handled_messages[] = {
    message_type::p2p_connect_request,
    message_type::p2p_connect_response,
    message_type::p2p_data,
    message_type::p2p_connection_close,
    // A peer leaving the mesh takes its connections with it, so we have to hear about that too.
    message_type::peer_connected,
    message_type::peer_disconnected
};

} // namespace

sdk_p2p::sdk_p2p(sdk_settings& settings, callback_manager& callbacks, message_router& network)
    : settings_(settings),
      callbacks_(callbacks),
      network_(network),
      nat_queried_(false),
      relay_control_(EOS_ERelayControl::EOS_RC_AllowRelays),
      port_(default_port),
      additional_ports_(default_additional_ports),
      incoming_queue_max_bytes_(EOS_P2P_MAX_QUEUE_SIZE_UNLIMITED),
      outgoing_queue_max_bytes_(EOS_P2P_MAX_QUEUE_SIZE_UNLIMITED),
      last_notification_attempts_(0),
      last_frame_(std::chrono::steady_clock::now()),
      registered_(false) {
}

sdk_p2p::~sdk_p2p() {
    emu_deinit();
}

void sdk_p2p::emu_init() {
    if (registered_) {
        return;
    }
    callbacks_.register_frame(this);
    callbacks_.register_callbacks(this);
    for (message_type type : handled_messages) {
        network_.register_listener(type, this);
    }
    registered_ = true;
}

void sdk_p2p::emu_deinit() {
    if (!registered_) {
        return;
    }
    for (message_type type : handled_messages) {
        network_.unregister_listener(type, this);
    }
    callbacks_.unregister_callbacks(this);
    callbacks_.unregister_frame(this);
    receive_queue_.clear();
    connections_.clear();
    pending_events_.clear();
    overflows_.clear();
    notify_filters_.clear();
    registered_ = false;
}

bool sdk_p2p::is_local_user(EOS_ProductUserId user) const {
    return id_registry::instance().owns_product_user_id(user) &&
           user->id_str == settings_.product_user_id();
}

u64 sdk_p2p::internal_queue_byte_capacity() {
    return hard_queue_bytes;
}

std::size_t sdk_p2p::internal_queue_packet_capacity() {
    return hard_queue_packets;
}

std::size_t sdk_p2p::pending_connection_event_capacity() {
    return hard_pending_connection_events;
}

std::size_t sdk_p2p::pending_overflow_event_capacity() {
    return hard_pending_overflow_events;
}

std::size_t sdk_p2p::notification_attempt_capacity_per_frame() {
    return hard_notification_attempts_per_frame;
}

std::size_t sdk_p2p::last_notification_attempt_count() const {
    return last_notification_attempts_;
}

bool sdk_p2p::can_create_connection(const std::string& peer) const {
    // The router limits its peers too; this keeps the map finite without it.
    const std::size_t per_peer = static_cast<std::size_t>(EOS_P2P_MAX_CONNECTIONS);
    if (connections_.size() >= message_router::peer_capacity() * per_peer) {
        return false;
    }

    std::size_t peer_connections = 0;
    std::map<connection_key, connection>::const_iterator it = connections_.begin();
    for (; it != connections_.end(); ++it) {
        if (it->first.peer == peer && ++peer_connections >= per_peer) {
            return false;
        }
    }
    return true;
}

void sdk_p2p::remember_filter(EOS_NotificationId id, const EOS_P2P_SocketId* socket_filter) {
    if (id == EOS_INVALID_NOTIFICATIONID) {
        return;
    }
    notify_filter filter;
    filter.socket = (socket_filter != 0) ? socket_name_of(socket_filter) : std::string();
    notify_filters_[id] = filter;
}

void sdk_p2p::queue_event(pending_event::kind type, const std::string& peer,
                          const std::string& socket, EOS_EConnectionClosedReason reason,
                          bool reconnected) {
    // The newest goes, or many short connections would fill this list instead of the map.
    if (pending_events_.size() >= hard_pending_connection_events) {
        return;
    }
    pending_event event;
    event.type = type;
    event.peer = peer;
    event.socket = socket;
    event.reason = reason;
    event.reconnected = reconnected;
    pending_events_.push_back(event);

    tracer& trace = global_tracer();
    if (!trace.enabled()) {
        return;
    }
    const char* net_event = 0;
    bool is_close = false;
    if (type == pending_event::established) {
        net_event = "p2p_open";
    } else if (type == pending_event::closed || type == pending_event::interrupted) {
        net_event = "p2p_close";
        is_close = true;
    }
    if (net_event == 0) {
        return;
    }
    std::vector<trace_field> fields;
    fields.push_back(make_field(field_id::peer, tv_label(trace.label(label_kind::puid, peer))));
    if (!socket.empty()) {
        fields.push_back(
            make_field(field_id::socket, tv_label(trace.label(label_kind::socket, socket))));
    }
    if (is_close) {
        fields.push_back(
            make_field(field_id::reason, tv_enum(connection_closed_reason_name(reason))));
    }
    trace.record_net(net_event, fields, type == pending_event::interrupted);
}

// An empty peer or socket means all of them.
void sdk_p2p::flush_packets(const std::string& peer, const std::string& socket) {
    std::deque<received_packet>::iterator it = receive_queue_.begin();
    while (it != receive_queue_.end()) {
        const bool same_peer = peer.empty() || it->peer == peer;
        const bool same_socket = socket.empty() || it->socket == socket;
        if (same_peer && same_socket) {
            it = receive_queue_.erase(it);
        } else {
            ++it;
        }
    }
}

void sdk_p2p::discard_delayed(const std::string& peer, const std::string& socket) {
    std::map<connection_key, connection>::iterator it = connections_.begin();
    for (; it != connections_.end(); ++it) {
        const bool same_peer = peer.empty() || it->first.peer == peer;
        const bool same_socket = socket.empty() || it->first.socket == socket;
        if (same_peer && same_socket) {
            it->second.delayed.clear();
        }
    }
}

EOS_EResult sdk_p2p::send_packet(const EOS_P2P_SendPacketOptions* options) {
    if (options == 0 || !version_ok(options->ApiVersion, EOS_P2P_SENDPACKET_API_LATEST) ||
        !socket_id_is_valid(options->SocketId) ||
        (options->DataLengthBytes > 0 && options->Data == 0)) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (!is_local_user(options->LocalUserId) ||
        !id_registry::instance().owns_product_user_id(options->RemoteUserId)) {
        return EOS_EResult::EOS_InvalidUser;
    }
    if (options->DataLengthBytes > EOS_P2P_MAX_PACKET_SIZE) {
        return EOS_EResult::EOS_LimitExceeded;
    }

    connection_key key;
    key.peer = options->RemoteUserId->id_str;
    key.socket = socket_name_of(options->SocketId);
    std::map<connection_key, connection>::iterator it = connections_.find(key);

    const bool disable_auto_accept =
        (options->ApiVersion >= sendpacket_with_disable_auto_accept) &&
        (options->bDisableAutoAcceptConnection == EOS_TRUE);

    // Before the queue limits, so a full queue cannot change this answer into LimitExceeded.
    const bool request_waits = it != connections_.end() && it->second.state == connection_requested;
    const bool none = it == connections_.end() || it->second.state == connection_closed;
    if (disable_auto_accept && (none || request_waits)) {
        return EOS_EResult::EOS_NoConnection;
    }
    if (none && close_is_unheard(key)) {
        // Lost with the connection; a new one would close a second time when the game answers the event.
        return EOS_EResult::EOS_Success;
    }
    if (request_waits) {
        accept_request(key, it->second);
    }

    std::vector<u8> data;
    if (options->DataLengthBytes != 0) {
        const u8* begin = static_cast<const u8*>(options->Data);
        data.assign(begin, begin + options->DataLengthBytes);
    }
    const bool reliable = packet_must_arrive(options);
    const bool will_wait = it == connections_.end() || it->second.state != connection_open;
    // An interrupted connection keeps every packet that has to arrive.
    const bool may_wait = options->bAllowDelayedDelivery == EOS_TRUE ||
                          (reliable && it != connections_.end() && it->second.interrupted);

    // Checked before anything changes: a refused packet must not leave a connection or a request behind.
    if (will_wait && may_wait) {
        const u64 held = outgoing_queued_bytes();
        const u64 limit = effective_queue_bytes(outgoing_queue_max_bytes_);
        if (exceeds_byte_limit(held, static_cast<u64>(data.size()), limit) ||
            outgoing_queued_packets() >= hard_queue_packets) {
            return EOS_EResult::EOS_LimitExceeded;
        }
    }

    if (none) {
        // Auto-accept opens the connection from our side and asks the peer to agree.
        if (!begin_connection(key)) {
            return EOS_EResult::EOS_LimitExceeded;
        }
        it = connections_.find(key);
    }

    if (it->second.state != connection_open) {
        // Delayed delivery holds the packet until the peer agrees; without it the packet is dropped.
        if (!may_wait) {
            return EOS_EResult::EOS_Success;
        }
        // Capacity was admitted above before any connection or network side effect.
        delayed_packet waiting;
        waiting.data = data;
        waiting.channel = options->Channel;
        waiting.reliable = reliable;
        it->second.delayed.push_back(waiting);
        trace_packet("p2p_send", key.peer, key.socket, options->Channel, data.size(), true,
                     reliable);
        return EOS_EResult::EOS_Success;
    }

    // What is still held goes first, so a reliable packet never overtakes it.
    if ((reliable && !send_waiting(key, it->second)) ||
        !send_p2p(message_type::p2p_data, key.peer, key.socket, options->Channel, data, reliable)) {
        return EOS_EResult::EOS_LimitExceeded;
    }
    trace_packet("p2p_send", key.peer, key.socket, options->Channel, data.size(), true, reliable);
    return EOS_EResult::EOS_Success;
}

bool sdk_p2p::begin_connection(const connection_key& key) {
    if (connections_.find(key) == connections_.end() && !can_create_connection(key.peer)) {
        // A close that still waits gives way to what the game opens now.
        std::map<connection_key, connection>::iterator it = connections_.begin();
        while (it != connections_.end() &&
               (it->first.peer != key.peer || it->second.state != connection_closed)) {
            ++it;
        }
        if (it == connections_.end()) {
            return false;
        }
        connections_.erase(it);
    }
    connection& entry = connections_[key];
    entry.state = connection_pending;
    entry.expiring = false;
    entry.handshake_due = true;
    send_waiting(key, entry);
    return true;
}

void sdk_p2p::accept_request(const connection_key& key, connection& entry) {
    entry.handshake_due = true;
    establish(key, entry);
}

void sdk_p2p::establish(const connection_key& key, connection& entry) {
    entry.state = connection_open;
    queue_event(pending_event::established, key.peer, key.socket,
                EOS_EConnectionClosedReason::EOS_CCR_Unknown, entry.interrupted);
    entry.interrupted = false;
    entry.expiring = false;
    send_waiting(key, entry);
}

void sdk_p2p::forget_request(const connection_key& key) {
    for (std::size_t i = pending_events_.size(); i-- > 0;) {
        const pending_event& event = pending_events_[i];
        if (event.type == pending_event::request && event.peer == key.peer &&
            event.socket == key.socket) {
            pending_events_.erase(pending_events_.begin() + i);
            return;
        }
    }
}

bool sdk_p2p::close_is_unheard(const connection_key& key) const {
    for (std::size_t i = 0; i < pending_events_.size(); i++) {
        const pending_event& event = pending_events_[i];
        if (event.type == pending_event::closed && event.peer == key.peer &&
            event.socket == key.socket &&
            event.reason != EOS_EConnectionClosedReason::EOS_CCR_ClosedByLocalUser) {
            return true;
        }
    }
    return false;
}

void sdk_p2p::report_closed(const connection_key& key, const connection& entry,
                            EOS_EConnectionClosedReason reason) {
    if (entry.state != connection_requested) {
        queue_event(pending_event::closed, key.peer, key.socket, reason);
    } else {
        forget_request(key);
    }
}

std::map<sdk_p2p::connection_key, sdk_p2p::connection>::iterator sdk_p2p::end_connection(
    std::map<connection_key, connection>::iterator it) {
    connection& entry = it->second;
    entry = connection();
    entry.state = connection_closed;
    entry.expiring = true;
    entry.close_due = true;
    send_waiting(it->first, entry);
    return entry.close_due ? ++it : connections_.erase(it);
}

void sdk_p2p::lose_peer(const std::string& peer) {
    std::map<connection_key, connection>::iterator it = connections_.begin();
    while (it != connections_.end()) {
        connection& entry = it->second;
        if (it->first.peer != peer) {
            ++it;
            continue;
        }
        if (entry.state == connection_requested) {
            forget_request(it->first);
            connections_.erase(it++); // the game never accepted it, and a returning peer asks again
            continue;
        }
        if (entry.state == connection_open) {
            entry.state = connection_pending;
            entry.interrupted = true;
            queue_event(pending_event::interrupted, peer, it->first.socket,
                        EOS_EConnectionClosedReason::EOS_CCR_Unknown);
        }
        entry.expiring = true;
        entry.waited = std::chrono::milliseconds(0);
        ++it;
    }
}

void sdk_p2p::ask_again(const std::string& peer) {
    std::map<connection_key, connection>::iterator it = connections_.begin();
    while (it != connections_.end()) {
        connection& entry = it->second;
        if (it->first.peer == peer && entry.state == connection_closed) {
            connections_.erase(it++); // the peer may have asked anew, and a late close would end that
            continue;
        }
        if (it->first.peer == peer && entry.state == connection_pending) {
            entry.close_due = false;
            entry.waited = std::chrono::milliseconds(0);
            entry.expiring = entry.interrupted;
            entry.handshake_due = true;
            send_waiting(it->first, entry);
        }
        ++it;
    }
}

void sdk_p2p::expire_connections() {
    const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
    const std::chrono::milliseconds frame = std::min(
        longest_frame, std::chrono::duration_cast<std::chrono::milliseconds>(now - last_frame_));
    last_frame_ += std::chrono::duration_cast<std::chrono::milliseconds>(now - last_frame_);
    std::map<connection_key, connection>::iterator it = connections_.begin();
    while (it != connections_.end()) {
        connection& entry = it->second;
        if (entry.expiring) {
            entry.waited += frame;
        }
        if (!entry.expiring || entry.waited < network_.peer_timeout()) {
            ++it;
            continue;
        }
        if (entry.state == connection_closed) {
            connections_.erase(it++);
            continue;
        }
        const connection_key key = it->first;
        const bool was_open = entry.interrupted;
        // A peer that is back but never answered must not keep our request.
        it = end_connection(it);
        flush_packets(key.peer, key.socket);
        queue_event(pending_event::closed, key.peer, key.socket,
                    was_open ? EOS_EConnectionClosedReason::EOS_CCR_ConnectionClosed
                             : EOS_EConnectionClosedReason::EOS_CCR_ConnectionFailed);
    }
}

bool sdk_p2p::send_waiting(const connection_key& key, connection& entry) {
    if (entry.close_due) {
        entry.close_due = !send_p2p(message_type::p2p_connection_close, key.peer, key.socket, 0,
                                    std::vector<u8>(), true);
    }
    if (entry.close_due || entry.state == connection_closed) {
        return false;
    }
    const bool open = entry.state == connection_open;
    if (entry.handshake_due) {
        entry.handshake_due = !send_p2p(
            open ? message_type::p2p_connect_response : message_type::p2p_connect_request,
            key.peer, key.socket, 0, std::vector<u8>(), true);
    }
    if (entry.handshake_due || !open) {
        return false;
    }
    std::size_t sent = 0;
    while (sent < entry.delayed.size() &&
           send_p2p(message_type::p2p_data, key.peer, key.socket, entry.delayed[sent].channel,
                    entry.delayed[sent].data, entry.delayed[sent].reliable)) {
        sent++;
    }
    entry.delayed.erase(entry.delayed.begin(), entry.delayed.begin() + sent);
    return entry.delayed.empty();
}

bool sdk_p2p::send_p2p(message_type type, const std::string& peer, const std::string& socket,
                       u8 channel, const std::vector<u8>& data, bool reliable) {
    p2p_data payload;
    payload.socket_name = socket;
    payload.channel = static_cast<i32>(channel);
    payload.data = data;
    byte_writer writer;
    serialize(writer, payload);

    // A lost datagram holds up nothing after it. Until the peer's port is known, the mesh carries it.
    if (!reliable && type == message_type::p2p_data &&
        network_.send_datagram(peer, writer.data())) {
        return true;
    }

    net_envelope envelope;
    envelope.type_tag = static_cast<u16>(type);
    envelope.source_id = settings_.product_user_id();
    envelope.dest_id = peer;
    envelope.game_id = settings_.product_id();
    envelope.payload = writer.data();
    return network_.send(envelope);
}

EOS_EResult sdk_p2p::get_next_received_packet_size(
    const EOS_P2P_GetNextReceivedPacketSizeOptions* options, u32* out_packet_size) {
    if (options == 0 || out_packet_size == 0 ||
        !version_ok(options->ApiVersion, EOS_P2P_GETNEXTRECEIVEDPACKETSIZE_API_LATEST)) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (!is_local_user(options->LocalUserId)) {
        return EOS_EResult::EOS_InvalidUser;
    }
    const u8* requested = requested_channel_of(
        options->ApiVersion, packet_size_with_requested_channel, options->RequestedChannel);
    for (std::size_t i = 0; i < receive_queue_.size(); i++) {
        if (requested == 0 || receive_queue_[i].channel == *requested) {
            *out_packet_size = static_cast<u32>(receive_queue_[i].data.size());
            return EOS_EResult::EOS_Success;
        }
    }
    return EOS_EResult::EOS_NotFound;
}

EOS_EResult sdk_p2p::receive_packet(const EOS_P2P_ReceivePacketOptions* options,
                                    EOS_ProductUserId* out_peer, EOS_P2P_SocketId* out_socket,
                                    u8* out_channel, void* out_data, u32* out_bytes_written) {
    if (options == 0 || out_peer == 0 || out_socket == 0 || out_channel == 0 || out_data == 0 ||
        out_bytes_written == 0 ||
        !version_ok(options->ApiVersion, EOS_P2P_RECEIVEPACKET_API_LATEST)) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (!is_local_user(options->LocalUserId)) {
        return EOS_EResult::EOS_InvalidUser;
    }
    const u8* requested = requested_channel_of(
        options->ApiVersion, receivepacket_with_requested_channel, options->RequestedChannel);
    for (std::deque<received_packet>::iterator it = receive_queue_.begin(); it != receive_queue_.end();
         ++it) {
        if (requested != 0 && it->channel != *requested) {
            continue;
        }
        // A small buffer cuts the packet; it is used up either way.
        const std::size_t copied = (it->data.size() < options->MaxDataSizeBytes)
                                       ? it->data.size()
                                       : static_cast<std::size_t>(options->MaxDataSizeBytes);
        if (copied != 0) {
            std::memcpy(out_data, it->data.data(), copied);
        }
        *out_bytes_written = static_cast<u32>(copied);
        *out_peer = id_registry::instance().get_product_user_id(it->peer);
        write_socket_id(out_socket, it->socket);
        *out_channel = it->channel;
        trace_packet("p2p_receive", it->peer, it->socket, it->channel, copied, false, false);
        receive_queue_.erase(it);
        return EOS_EResult::EOS_Success;
    }
    return EOS_EResult::EOS_NotFound;
}

EOS_EResult sdk_p2p::accept_connection(const EOS_P2P_AcceptConnectionOptions* options) {
    if (options == 0 ||
        !version_ok(options->ApiVersion, EOS_P2P_ACCEPTCONNECTION_API_LATEST) ||
        !socket_id_is_valid(options->SocketId)) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (!is_local_user(options->LocalUserId) ||
        !id_registry::instance().owns_product_user_id(options->RemoteUserId)) {
        return EOS_EResult::EOS_InvalidUser;
    }

    connection_key key;
    key.peer = options->RemoteUserId->id_str;
    key.socket = socket_name_of(options->SocketId);
    std::map<connection_key, connection>::iterator it = connections_.find(key);

    if (it != connections_.end() && it->second.state == connection_open) {
        return EOS_EResult::EOS_Success; // already open; accepting again changes nothing
    }

    if (it != connections_.end() && it->second.state == connection_requested) {
        // Both sides have agreed now, and the answer opens it on the peer's side too.
        accept_request(key, it->second);
        return EOS_EResult::EOS_Success;
    }

    // Nobody has asked us, so this is us opening the connection. We wait for the peer to agree.
    if (it == connections_.end() || it->second.state == connection_closed) {
        return begin_connection(key) ? EOS_EResult::EOS_Success : EOS_EResult::EOS_LimitExceeded;
    }
    it->second.handshake_due = true;
    send_waiting(key, it->second);
    return EOS_EResult::EOS_Success;
}

EOS_EResult sdk_p2p::close_connection(const EOS_P2P_CloseConnectionOptions* options) {
    if (options == 0 ||
        !version_ok(options->ApiVersion, EOS_P2P_CLOSECONNECTION_API_LATEST)) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    // A null socket id closes every socket we share with the peer.
    if (options->SocketId != 0 && !socket_id_is_valid(options->SocketId)) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (!is_local_user(options->LocalUserId) ||
        !id_registry::instance().owns_product_user_id(options->RemoteUserId)) {
        return EOS_EResult::EOS_InvalidUser;
    }

    const std::string peer = options->RemoteUserId->id_str;
    const std::string socket =
        (options->SocketId != 0) ? socket_name_of(options->SocketId) : std::string();

    std::map<connection_key, connection>::iterator it = connections_.begin();
    while (it != connections_.end()) {
        if (it->first.peer == peer && (socket.empty() || it->first.socket == socket) &&
            it->second.state != connection_closed) {
            report_closed(it->first, it->second,
                          EOS_EConnectionClosedReason::EOS_CCR_ClosedByLocalUser);
            it = end_connection(it);
        } else {
            ++it;
        }
    }
    // Closing stops receiving, so anything already queued from the peer on that socket is dropped.
    flush_packets(peer, socket);
    return EOS_EResult::EOS_Success;
}

EOS_EResult sdk_p2p::close_connections(const EOS_P2P_CloseConnectionsOptions* options) {
    if (options == 0 ||
        !version_ok(options->ApiVersion, EOS_P2P_CLOSECONNECTIONS_API_LATEST) ||
        !socket_id_is_valid(options->SocketId)) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (!is_local_user(options->LocalUserId)) {
        return EOS_EResult::EOS_InvalidUser;
    }

    const std::string socket = socket_name_of(options->SocketId);
    std::map<connection_key, connection>::iterator it = connections_.begin();
    while (it != connections_.end()) {
        if (it->first.socket == socket && it->second.state != connection_closed) {
            const std::string peer = it->first.peer;
            report_closed(it->first, it->second,
                          EOS_EConnectionClosedReason::EOS_CCR_ClosedByLocalUser);
            it = end_connection(it);
            flush_packets(peer, socket);
        } else {
            ++it;
        }
    }
    return EOS_EResult::EOS_Success;
}

namespace {

template <class info_type, class delegate_type>
EOS_NotificationId register_connection_notify(callback_manager& callbacks, i_run_callback* owner,
                                              callback_type_id type, void* client_data,
                                              delegate_type delegate, const char* event) {
    std::unique_ptr<frame_result> result(new frame_result());
    info_type* info = static_cast<info_type*>(result->create_callback(
        type, sizeof(info_type), reinterpret_cast<completion_delegate>(delegate)));
    info->ClientData = client_data;
    return callbacks.add_notification(owner, std::move(result), event);
}

} // namespace

EOS_NotificationId sdk_p2p::add_notify_connection_request(
    const EOS_P2P_SocketId* socket_filter, void* client_data,
    EOS_P2P_OnIncomingConnectionRequestCallback delegate) {
    if (delegate == 0 || (socket_filter != 0 && !socket_id_is_valid(socket_filter))) {
        return EOS_INVALID_NOTIFICATIONID;
    }
    const EOS_NotificationId id =
        register_connection_notify<EOS_P2P_OnIncomingConnectionRequestInfo>(
            callbacks_, this, cb_connection_request, client_data, delegate,
            "P2PConnectionRequest");
    remember_filter(id, socket_filter);
    return id;
}

EOS_NotificationId sdk_p2p::add_notify_connection_established(
    void* client_data, EOS_P2P_OnPeerConnectionEstablishedCallback delegate,
    const EOS_P2P_SocketId* socket_filter) {
    if (delegate == 0 || (socket_filter != 0 && !socket_id_is_valid(socket_filter))) {
        return EOS_INVALID_NOTIFICATIONID;
    }
    const EOS_NotificationId id =
        register_connection_notify<EOS_P2P_OnPeerConnectionEstablishedInfo>(
            callbacks_, this, cb_connection_established, client_data, delegate,
            "P2PConnectionEstablished");
    remember_filter(id, socket_filter);
    return id;
}

EOS_NotificationId sdk_p2p::add_notify_connection_closed(
    void* client_data, EOS_P2P_OnRemoteConnectionClosedCallback delegate,
    const EOS_P2P_SocketId* socket_filter) {
    if (delegate == 0 || (socket_filter != 0 && !socket_id_is_valid(socket_filter))) {
        return EOS_INVALID_NOTIFICATIONID;
    }
    const EOS_NotificationId id = register_connection_notify<EOS_P2P_OnRemoteConnectionClosedInfo>(
        callbacks_, this, cb_connection_closed, client_data, delegate, "P2PConnectionClosed");
    remember_filter(id, socket_filter);
    return id;
}

EOS_NotificationId sdk_p2p::add_notify_connection_interrupted(
    void* client_data, EOS_P2P_OnPeerConnectionInterruptedCallback delegate,
    const EOS_P2P_SocketId* socket_filter) {
    if (delegate == 0 || (socket_filter != 0 && !socket_id_is_valid(socket_filter))) {
        return EOS_INVALID_NOTIFICATIONID;
    }
    const EOS_NotificationId id =
        register_connection_notify<EOS_P2P_OnPeerConnectionInterruptedInfo>(
            callbacks_, this, cb_connection_interrupted, client_data, delegate,
            "P2PConnectionInterrupted");
    remember_filter(id, socket_filter);
    return id;
}

EOS_NotificationId sdk_p2p::add_notify_incoming_packet_queue_full(
    void* client_data, EOS_P2P_OnIncomingPacketQueueFullCallback delegate) {
    if (delegate == 0) {
        return EOS_INVALID_NOTIFICATIONID;
    }
    // Silent until the game sets a limit and a packet goes over it.
    return register_connection_notify<EOS_P2P_OnIncomingPacketQueueFullInfo>(
        callbacks_, this, cb_packet_queue_full, client_data, delegate,
        "P2PIncomingPacketQueueFull");
}

void sdk_p2p::remove_notify(EOS_NotificationId id) {
    notify_filters_.erase(id);
    callbacks_.remove_notification(this, id);
}

void sdk_p2p::query_nat_type(const EOS_P2P_QueryNATTypeOptions* options, void* client_data,
                             EOS_P2P_OnQueryNATTypeCompleteCallback delegate) {
    if (delegate == 0) {
        return;
    }
    const bool valid = options != 0 &&
                       version_ok(options->ApiVersion, EOS_P2P_QUERYNATTYPE_API_LATEST);

    std::unique_ptr<frame_result> result(new frame_result());
    EOS_P2P_OnQueryNATTypeCompleteInfo* info = static_cast<EOS_P2P_OnQueryNATTypeCompleteInfo*>(
        result->create_callback(cb_query_nat, sizeof(EOS_P2P_OnQueryNATTypeCompleteInfo),
                                reinterpret_cast<completion_delegate>(delegate)));
    info->ResultCode = valid ? EOS_EResult::EOS_Success : EOS_EResult::EOS_InvalidParameters;
    info->ClientData = client_data;
    // A LAN peer is always directly reachable, so the query always resolves to an open NAT.
    info->NATType = valid ? EOS_ENATType::EOS_NAT_Open : EOS_ENATType::EOS_NAT_Unknown;
    result->set_done(true);
    if (!callbacks_.add_callback(this, std::move(result))) {
        return;
    }
    if (valid) {
        // A rejected completion cannot establish a cached query result the game never received.
        nat_queried_ = true;
    }
}

EOS_EResult sdk_p2p::get_nat_type(EOS_ENATType* out_nat_type) const {
    if (out_nat_type == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (!nat_queried_) {
        // Nothing is cached until a query completes.
        return EOS_EResult::EOS_NotFound;
    }
    *out_nat_type = EOS_ENATType::EOS_NAT_Open;
    return EOS_EResult::EOS_Success;
}

EOS_EResult sdk_p2p::set_relay_control(const EOS_P2P_SetRelayControlOptions* options) {
    if (options == 0 ||
        !version_ok(options->ApiVersion, EOS_P2P_SETRELAYCONTROL_API_LATEST)) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    // We always reach a LAN peer directly, so this setting only has to be reported back faithfully.
    relay_control_ = options->RelayControl;
    return EOS_EResult::EOS_Success;
}

EOS_EResult sdk_p2p::get_relay_control(EOS_ERelayControl* out_relay_control) const {
    if (out_relay_control == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    *out_relay_control = relay_control_;
    return EOS_EResult::EOS_Success;
}

EOS_EResult sdk_p2p::set_port_range(const EOS_P2P_SetPortRangeOptions* options) {
    if (options == 0 || !version_ok(options->ApiVersion, EOS_P2P_SETPORTRANGE_API_LATEST)) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    port_ = options->Port;
    additional_ports_ = options->MaxAdditionalPortsToTry;
    return EOS_EResult::EOS_Success;
}

EOS_EResult sdk_p2p::get_port_range(u16* out_port, u16* out_additional_ports) const {
    if (out_port == 0 || out_additional_ports == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    *out_port = port_;
    *out_additional_ports = additional_ports_;
    return EOS_EResult::EOS_Success;
}

EOS_EResult sdk_p2p::set_packet_queue_size(const EOS_P2P_SetPacketQueueSizeOptions* options) {
    if (options == 0 ||
        !version_ok(options->ApiVersion, EOS_P2P_SETPACKETQUEUESIZE_API_LATEST)) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    incoming_queue_max_bytes_ = options->IncomingPacketQueueMaxSizeBytes;
    outgoing_queue_max_bytes_ = options->OutgoingPacketQueueMaxSizeBytes;
    return EOS_EResult::EOS_Success;
}

u64 sdk_p2p::incoming_queued_bytes() const {
    u64 total = 0;
    for (std::size_t i = 0; i < receive_queue_.size(); i++) {
        total += receive_queue_[i].data.size();
    }
    return total;
}

// Only packets for peers that have not agreed yet; on an open connection nothing waits here.
u64 sdk_p2p::outgoing_queued_bytes() const {
    u64 total = 0;
    std::map<connection_key, connection>::const_iterator it = connections_.begin();
    for (; it != connections_.end(); ++it) {
        for (std::size_t i = 0; i < it->second.delayed.size(); i++) {
            total += it->second.delayed[i].data.size();
        }
    }
    return total;
}

u64 sdk_p2p::outgoing_queued_packets() const {
    u64 total = 0;
    std::map<connection_key, connection>::const_iterator it = connections_.begin();
    for (; it != connections_.end(); ++it) {
        total += it->second.delayed.size();
    }
    return total;
}

EOS_EResult sdk_p2p::get_packet_queue_info(EOS_P2P_PacketQueueInfo* out_info) const {
    if (out_info == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    out_info->IncomingPacketQueueMaxSizeBytes = incoming_queue_max_bytes_;
    out_info->IncomingPacketQueueCurrentSizeBytes = incoming_queued_bytes();
    out_info->IncomingPacketQueueCurrentPacketCount = receive_queue_.size();
    out_info->OutgoingPacketQueueMaxSizeBytes = outgoing_queue_max_bytes_;
    out_info->OutgoingPacketQueueCurrentSizeBytes = outgoing_queued_bytes();
    out_info->OutgoingPacketQueueCurrentPacketCount = outgoing_queued_packets();
    return EOS_EResult::EOS_Success;
}

EOS_EResult sdk_p2p::clear_packet_queue(const EOS_P2P_ClearPacketQueueOptions* options) {
    if (options == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (!version_ok(options->ApiVersion, EOS_P2P_CLEARPACKETQUEUE_API_LATEST)) {
        return EOS_EResult::EOS_IncompatibleVersion;
    }
    if (!is_local_user(options->LocalUserId)) {
        return EOS_EResult::EOS_InvalidUser;
    }
    if (options->RemoteUserId != 0 &&
        !id_registry::instance().owns_product_user_id(options->RemoteUserId)) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    // Null means every socket. A malformed id must not turn into that.
    if (options->SocketId != 0 && !socket_id_is_valid(options->SocketId)) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    // Received packets and waiting ones both go. No peer means every peer, and no socket every socket.
    const std::string peer =
        (options->RemoteUserId != 0) ? options->RemoteUserId->id_str : std::string();
    const std::string socket =
        (options->SocketId != 0) ? socket_name_of(options->SocketId) : std::string();
    flush_packets(peer, socket);
    discard_delayed(peer, socket);
    return EOS_EResult::EOS_Success;
}

void sdk_p2p::clear_packet_queue() {
    receive_queue_.clear();
}

void sdk_p2p::fire_connection_notifications(const notification_batch& batch,
                                             std::size_t& attempts) {
    std::vector<pending_event> events;
    events.swap(pending_events_);
    for (std::size_t i = 0; i < events.size(); i++) {
        const pending_event& event = events[i];
        const std::vector<EOS_NotificationId>* ids = &batch.requests;
        if (event.type == pending_event::established) {
            ids = &batch.established;
        } else if (event.type == pending_event::interrupted) {
            ids = &batch.interrupted;
        } else if (event.type == pending_event::closed) {
            ids = &batch.closed;
        }
        if (ids->empty()) {
            continue;
        }
        if (attempts >= hard_notification_attempts_per_frame) {
            break; // this event and every newer one are dropped deterministically
        }

        EOS_ProductUserId local =
            id_registry::instance().get_product_user_id(settings_.product_user_id());
        EOS_ProductUserId remote = id_registry::instance().get_product_user_id(event.peer);
        EOS_P2P_SocketId socket;
        write_socket_id(&socket, event.socket);

        // Counted before the filter, so many registrations that do not match cannot make unbounded work.
        for (std::size_t n = 0;
             n < ids->size() && attempts < hard_notification_attempts_per_frame; n++) {
            ++attempts;
            std::map<EOS_NotificationId, notify_filter>::iterator filter =
                notify_filters_.find((*ids)[n]);
            if (filter != notify_filters_.end() && !filter->second.socket.empty() &&
                filter->second.socket != event.socket) {
                continue; // this listener only wants a different socket
            }
            std::unique_ptr<frame_result> note =
                callbacks_.clone_notification(this, (*ids)[n]);
            if (!note) {
                continue;
            }
            const EOS_P2P_SocketId* event_socket = new EOS_P2P_SocketId(socket);

            if (event.type == pending_event::request) {
                EOS_P2P_OnIncomingConnectionRequestInfo* info =
                    note->get_callback<EOS_P2P_OnIncomingConnectionRequestInfo>();
                info->LocalUserId = local;
                info->RemoteUserId = remote;
                info->SocketId = event_socket;
            } else if (event.type == pending_event::established) {
                EOS_P2P_OnPeerConnectionEstablishedInfo* info =
                    note->get_callback<EOS_P2P_OnPeerConnectionEstablishedInfo>();
                info->LocalUserId = local;
                info->RemoteUserId = remote;
                info->SocketId = event_socket;
                info->ConnectionType = event.reconnected
                                           ? EOS_EConnectionEstablishedType::EOS_CET_Reconnection
                                           : EOS_EConnectionEstablishedType::EOS_CET_NewConnection;
                info->NetworkType = EOS_ENetworkConnectionType::EOS_NCT_DirectConnection;
            } else if (event.type == pending_event::interrupted) {
                EOS_P2P_OnPeerConnectionInterruptedInfo* info =
                    note->get_callback<EOS_P2P_OnPeerConnectionInterruptedInfo>();
                info->LocalUserId = local;
                info->RemoteUserId = remote;
                info->SocketId = event_socket;
            } else {
                EOS_P2P_OnRemoteConnectionClosedInfo* info =
                    note->get_callback<EOS_P2P_OnRemoteConnectionClosedInfo>();
                info->LocalUserId = local;
                info->RemoteUserId = remote;
                info->SocketId = event_socket;
                info->Reason = event.reason;
            }
            callbacks_.queue_notification(this, (*ids)[n], std::move(note));
        }
    }
}

// It is about the queue and no connection, so no socket filter applies.
void sdk_p2p::fire_queue_full_notifications(const std::vector<EOS_NotificationId>& ids,
                                            std::size_t& attempts) {
    std::vector<overflow_packet> dropped;
    dropped.swap(overflows_);
    if (ids.empty()) {
        return;
    }
    const EOS_ProductUserId local =
        id_registry::instance().get_product_user_id(settings_.product_user_id());

    for (std::size_t i = 0;
         i < dropped.size() && attempts < hard_notification_attempts_per_frame; i++) {
        // Queue a clone so it follows the same owner/notification lease rules as every other event.
        for (std::size_t n = 0;
             n < ids.size() && attempts < hard_notification_attempts_per_frame; n++) {
            ++attempts;
            std::unique_ptr<frame_result> note = callbacks_.clone_notification(this, ids[n]);
            if (!note) {
                continue;
            }
            EOS_P2P_OnIncomingPacketQueueFullInfo* info =
                note->get_callback<EOS_P2P_OnIncomingPacketQueueFullInfo>();
            // The limit of that moment; the game may have changed it since.
            info->PacketQueueMaxSizeBytes = dropped[i].queue_max_bytes;
            info->PacketQueueCurrentSizeBytes = dropped[i].queue_size_bytes;
            info->OverflowPacketLocalUserId = local;
            info->OverflowPacketChannel = dropped[i].channel;
            info->OverflowPacketSizeBytes = dropped[i].size_bytes;
            callbacks_.queue_notification(this, ids[n], std::move(note));
        }
    }
}

bool sdk_p2p::cb_run_frame() {
    std::map<connection_key, connection>::iterator it = connections_.begin();
    while (it != connections_.end()) {
        send_waiting(it->first, it->second);
        if (it->second.state == connection_closed && !it->second.close_due) {
            connections_.erase(it++);
        } else {
            ++it;
        }
    }

    notification_batch batch;
    // One lookup per type and frame, and none for types without an event.
    if (!pending_events_.empty()) {
        batch.requests = callbacks_.notification_ids(this, cb_connection_request);
        batch.established = callbacks_.notification_ids(this, cb_connection_established);
        batch.interrupted = callbacks_.notification_ids(this, cb_connection_interrupted);
        batch.closed = callbacks_.notification_ids(this, cb_connection_closed);
    }
    if (!overflows_.empty()) {
        batch.queue_full = callbacks_.notification_ids(this, cb_packet_queue_full);
    }

    std::size_t attempts = 0;
    if (!pending_events_.empty()) {
        fire_connection_notifications(batch, attempts);
    }
    if (!overflows_.empty()) {
        // Also with no budget left, so that the records are dropped in this frame.
        fire_queue_full_notifications(batch.queue_full, attempts);
    }
    last_notification_attempts_ = attempts;
    // Last, when no event waits: the closed events are the first of the next frame and always fit.
    expire_connections();
    return false;
}

bool sdk_p2p::run_callbacks(frame_result&) {
    return false;
}

void sdk_p2p::free_callback(frame_result& result) {
    // Each copied event owns its SocketId; the registrations keep a null one.
    if (result.type_id() == cb_connection_request) {
        EOS_P2P_OnIncomingConnectionRequestInfo* info =
            result.get_callback<EOS_P2P_OnIncomingConnectionRequestInfo>();
        delete info->SocketId;
        info->SocketId = 0;
    } else if (result.type_id() == cb_connection_established) {
        EOS_P2P_OnPeerConnectionEstablishedInfo* info =
            result.get_callback<EOS_P2P_OnPeerConnectionEstablishedInfo>();
        delete info->SocketId;
        info->SocketId = 0;
    } else if (result.type_id() == cb_connection_interrupted) {
        EOS_P2P_OnPeerConnectionInterruptedInfo* info =
            result.get_callback<EOS_P2P_OnPeerConnectionInterruptedInfo>();
        delete info->SocketId;
        info->SocketId = 0;
    } else if (result.type_id() == cb_connection_closed) {
        EOS_P2P_OnRemoteConnectionClosedInfo* info =
            result.get_callback<EOS_P2P_OnRemoteConnectionClosedInfo>();
        delete info->SocketId;
        info->SocketId = 0;
    }
}

void sdk_p2p::remember_overflow(u8 channel, u32 packet_size, u64 queue_size,
                                u64 queue_max) {
    // The packet is gone already; the list of losses must stay finite too.
    if (overflows_.size() >= hard_pending_overflow_events) {
        return;
    }
    overflow_packet dropped;
    dropped.channel = channel;
    dropped.size_bytes = packet_size;
    dropped.queue_size_bytes = queue_size;
    dropped.queue_max_bytes = queue_max;
    overflows_.push_back(dropped);
}

bool sdk_p2p::on_network_message(const net_envelope& message) {
    // The mesh's peer events are the only sign that a connection has gone.
    if (message.type_tag == static_cast<u16>(message_type::peer_disconnected)) {
        lose_peer(message.source_id);
        return true;
    }
    if (message.type_tag == static_cast<u16>(message_type::peer_connected)) {
        ask_again(message.source_id);
        return true;
    }

    // A peer controls every byte here, so ours, misaddressed and malformed messages go first.
    if (message.source_id.empty() || message.source_id == settings_.product_user_id()) {
        return true;
    }
    if (!message.dest_id.empty() && message.dest_id != settings_.product_user_id()) {
        return true;
    }

    p2p_data payload;
    byte_reader reader(message.payload.data(), message.payload.size());
    if (!deserialize(reader, payload) || !reader.at_end()) {
        return true;
    }
    if (!socket_name_is_valid(payload.socket_name)) {
        return true;
    }

    connection_key key;
    key.peer = message.source_id;
    key.socket = payload.socket_name;
    std::map<connection_key, connection>::iterator it = connections_.find(key);

    // Until the peer has our close, all it says is about the closed connection, its own close too.
    if (it != connections_.end() && it->second.close_due) {
        if (message.type_tag == static_cast<u16>(message_type::p2p_connection_close)) {
            it->second.close_due = false;
            if (it->second.state == connection_closed) {
                connections_.erase(it);
            }
        }
        return true;
    }

    if (message.type_tag == static_cast<u16>(message_type::p2p_data)) {
        // Wider on the wire than in the API.
        if (payload.channel < 0 || payload.channel > max_channel) {
            return true;
        }
        if (payload.data.size() > EOS_P2P_MAX_PACKET_SIZE) {
            return true;
        }
        // Before we accept, data is only a request to connect.
        if (it == connections_.end()) {
            if (!can_create_connection(key.peer)) {
                return true;
            }
            connection entry;
            entry.state = connection_requested;
            connections_.insert(std::make_pair(key, entry));
            queue_event(pending_event::request, key.peer, key.socket,
                        EOS_EConnectionClosedReason::EOS_CCR_Unknown);
            return true;
        }
        if (it->second.state != connection_open) {
            return true;
        }

        // Over the game's limit the packet is refused, and the game is told which one it lost.
        const u64 held = incoming_queued_bytes();
        const u64 arriving = static_cast<u64>(payload.data.size());
        const u64 limit = effective_queue_bytes(incoming_queue_max_bytes_);
        if (exceeds_byte_limit(held, arriving, limit) ||
            receive_queue_.size() >= hard_queue_packets) {
            remember_overflow(static_cast<u8>(payload.channel),
                              static_cast<u32>(payload.data.size()), held, limit);
            return true;
        }

        received_packet packet;
        packet.peer = message.source_id;
        packet.socket = payload.socket_name;
        packet.channel = static_cast<u8>(payload.channel);
        packet.data = payload.data;
        receive_queue_.push_back(packet);
        return true;
    }

    if (message.type_tag == static_cast<u16>(message_type::p2p_connect_request)) {
        if (it == connections_.end()) {
            if (!can_create_connection(key.peer)) {
                return true;
            }
            connection entry;
            entry.state = connection_requested;
            connections_.insert(std::make_pair(key, entry));
            queue_event(pending_event::request, key.peer, key.socket,
                        EOS_EConnectionClosedReason::EOS_CCR_Unknown);
            return true;
        }
        if (it->second.state == connection_pending) {
            // Both sides asked at the same time, so both agree.
            accept_request(key, it->second);
            return true;
        }
        if (it->second.state == connection_open) {
            // It asked again for one we have already opened; confirm so its side settles too.
            it->second.handshake_due = true;
            send_waiting(key, it->second);
        }
        return true;
    }

    if (message.type_tag == static_cast<u16>(message_type::p2p_connect_response)) {
        // An answer opens only a connection that we asked for.
        if (it != connections_.end() && it->second.state == connection_pending) {
            establish(key, it->second);
        }
        return true;
    }

    if (message.type_tag == static_cast<u16>(message_type::p2p_connection_close)) {
        // A close for a connection we do not have tells us nothing and must not reach the game.
        if (it != connections_.end()) {
            report_closed(key, it->second, EOS_EConnectionClosedReason::EOS_CCR_ClosedByPeer);
            connections_.erase(it);
            flush_packets(key.peer, key.socket);
        }
        return true;
    }

    return false;
}

} // namespace eosr
