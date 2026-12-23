#ifndef EOSR_NET_PEER_CHANNEL_H
#define EOSR_NET_PEER_CHANNEL_H

#include <memory>
#include <string>
#include <vector>

#include "common/types.h"
#include "net/secure_channel.h"

namespace eosr {

// Peers that differ in the protocol, the wire version or the title never finish a handshake.
std::vector<u8> mesh_prologue(const std::string& product_id, const std::string& sandbox_id,
                              const std::string& deployment_id);

// Remembers the 64 most recent sequences; an older one counts as a replay.
class replay_window {
public:
    replay_window();
    // False for a duplicate, or for one too old to tell.
    bool accept(u64 seq);

private:
    u64 highest_;
    u64 seen_; // a bit per sequence at or below highest_, bit 0 being highest_ itself
};

// Noise XX, then sealed frames; the peer's id is derived from the key it proved, never read off the wire.
class peer_channel {
public:
    enum step {
        step_continue, // the handshake has further messages to exchange
        step_done,     // the peer is authenticated and the transport is keyed
        step_failed    // authentication failed; the caller must drop the connection
    };

    peer_channel(bool initiator, const u8 static_priv[32], const u8 static_pub[32],
                 const std::vector<u8>& prologue);
    ~peer_channel();

    peer_channel(const peer_channel&) = delete;
    peer_channel& operator=(const peer_channel&) = delete;

    // False without secure randomness, because a guessable key must not be used.
    bool open(std::vector<u8>& message);

    // Fails on a wrong size, a wrong turn or a bad tag, and there is no way back from that.
    step read_handshake(const u8* message, std::size_t len, std::vector<u8>& reply);

    bool established() const { return established_; }

    // The peer's static public key, once established(). The ids it certifies are recomputed from it.
    const u8* remote_static() const { return remote_static_; }

    // `ad` is the frame's length prefix, so a frame cannot be cut to another length.
    bool seal(const std::vector<u8>& plain, const u8* ad, std::size_t ad_len,
              std::vector<u8>& cipher);
    bool unseal(const u8* cipher, std::size_t len, const u8* ad, std::size_t ad_len,
                std::vector<u8>& plain);

    // The keys are other ones than those of the frames; the sequence is the nonce and only goes up.
    bool seal_datagram(const std::string& sender_id, const std::string& dest_id,
                       const std::vector<u8>& plain, u64& out_seq, std::vector<u8>& out);
    // False also for a sequence already seen or too old to place.
    bool open_datagram(const std::string& sender_id, const std::string& dest_id, u64 seq,
                       const u8* cipher, std::size_t len, std::vector<u8>& plain);

    // Valid once established(). It comes from the sealing key, which only the two ends hold.
    u32 udp_send_tag() const { return udp_send_tag_; }
    u32 udp_recv_tag() const { return udp_recv_tag_; }

private:
    std::unique_ptr<noise_handshake> handshake_;
    cipher_state send_;
    cipher_state recv_;
    u8 remote_static_[32];
    u8 udp_send_[32];
    u8 udp_recv_[32];
    u32 udp_send_tag_;
    u32 udp_recv_tag_;
    u64 udp_seq_;
    replay_window udp_replay_;
    bool initiator_;
    bool established_;
    int message_index_;
};

// One stream frame: the length, then the sealed body, which is bound to that length.
bool seal_frame(peer_channel& channel, const std::vector<u8>& plain, std::vector<u8>& framed);

} // namespace eosr

#endif
