#ifndef EOSR_NET_SECURE_CHANNEL_H
#define EOSR_NET_SECURE_CHANNEL_H

#include <cstddef>
#include <vector>

#include "common/types.h"

namespace eosr {

// Noise's CipherState. Without a key it passes data through unchanged, as the framework says.
class cipher_state {
public:
    cipher_state();
    ~cipher_state();

    cipher_state(const cipher_state&) = delete;
    cipher_state& operator=(const cipher_state&) = delete;

    void init_key(const u8 key[32]);
    bool has_key() const { return has_key_; }

    // `cipher` needs len + 16 bytes. False once the nonces are used up, so none is used twice.
    bool encrypt(u8* cipher, const u8* ad, std::size_t ad_len, const u8* plain, std::size_t len);
    // `plain` needs len - 16 bytes and holds nothing unverified after a failure.
    bool decrypt(u8* plain, const u8* ad, std::size_t ad_len, const u8* cipher, std::size_t len);

    void wipe();

private:
    void build_nonce(u8 out[12]) const;

    u8 key_[32];
    u64 nonce_;
    bool has_key_;
};

// Call write_message and read_message in turn until done(), then split().
class noise_handshake {
public:
    // `prologue` goes into the transcript, so two sides that differ in it fail.
    noise_handshake(bool initiator, const u8 static_priv[32], const u8 static_pub[32],
                    const u8* prologue, std::size_t prologue_len);
    ~noise_handshake();

    noise_handshake(const noise_handshake&) = delete;
    noise_handshake& operator=(const noise_handshake&) = delete;

    // For tests: a fixed ephemeral key, set before our first write.
    void set_fixed_ephemeral(const u8 ephemeral_priv[32]);

    // False on a low-order peer key. Call it only when it is our turn.
    bool write_message(const u8* payload, std::size_t payload_len, std::vector<u8>& out);
    // Read the next handshake message, recovering its payload. False on auth or DH failure.
    bool read_message(const u8* message, std::size_t message_len, std::vector<u8>& payload);

    bool done() const { return done_; }

    // Once, after done(). A refusal leaves the states untouched, so no live transport is set to nonce zero.
    bool split(cipher_state& send, cipher_state& recv, u8 udp_send[32], u8 udp_recv[32]);
    // The transport keys alone, for a caller with no UDP path to key.
    bool split(cipher_state& send, cipher_state& recv);
    // 32-byte final handshake hash (valid once done()); channel-binding value.
    const u8* handshake_hash() const { return handshake_hash_; }
    // The peer's static public key, valid once its `s` token has been read.
    const u8* remote_static() const { return remote_static_; }
    bool have_remote_static() const { return have_rs_; }

private:
    // SymmetricState.
    void mix_hash(const u8* data, std::size_t len);
    bool mix_key(const u8* ikm, std::size_t len); // false if the DH input was the zero secret
    bool encrypt_and_hash(const u8* plain, std::size_t len, std::vector<u8>& out);
    bool decrypt_and_hash(const u8* cipher, std::size_t len, std::vector<u8>& out);
    bool dh(const u8 our_priv[32], const u8 peer_pub[32], u8 out[32]);
    bool ensure_ephemeral(); // false if the platform RNG fails
    // Does this side write (vs read) the message at `index`? Initiator writes even, responder odd.
    bool we_write(int index) const { return (index % 2 == 0) == initiator_; }

    u8 ck_[32];
    u8 h_[32];
    cipher_state cs_;

    bool initiator_;
    u8 s_priv_[32];
    u8 s_pub_[32];
    u8 e_priv_[32];
    u8 e_pub_[32];
    bool have_e_;
    u8 remote_static_[32];
    bool have_rs_;
    u8 re_[32];
    bool have_re_;

    bool fixed_ephemeral_;
    u8 fixed_e_priv_[32];

    int message_index_;
    bool done_;
    bool split_done_; // Split() has already handed out the transport keys; it may not run again
    u8 handshake_hash_[32];
};

} // namespace eosr

#endif
