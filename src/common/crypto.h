#ifndef EOSR_COMMON_CRYPTO_H
#define EOSR_COMMON_CRYPTO_H

#include <string>
#include <vector>

#include "common/types.h"

namespace eosr {

// One SHA-256 compression over a 64-byte block, updating the eight state words.
void sha256_compress(u32 state[8], const u8 block[64]);

// SHA-256 of `data`, returned as 32 raw bytes. A from-scratch implementation of FIPS 180-4.
std::vector<u8> sha256(const u8* data, std::size_t len);

// HMAC-SHA256 of `message` under `key`, returned as 32 raw bytes (RFC 2104).
std::vector<u8> hmac_sha256(const u8* key, std::size_t key_len, const u8* message, std::size_t message_len);

// Two lowercase digits for each byte.
std::string to_hex(const u8* data, std::size_t len);
bool is_lower_hex(const std::string& text, std::size_t size);

// base64url without padding (RFC 7515), used for JWT segments.
std::string base64url_encode(const u8* data, std::size_t len);
std::string base64url_encode(const std::string& text);

// Only the one encoding base64url_encode writes is read: no padding, no spare bits.
bool base64url_decode(const std::string& text, std::vector<u8>& out);

// Each field is its big-endian u32 length, then its bytes, so ("ab", "c") and ("a", "bc") hash differently.
class canonical_encoder {
public:
    canonical_encoder& field(const u8* data, std::size_t len);
    canonical_encoder& field(const std::string& text);
    canonical_encoder& field_u32(u32 value);
    canonical_encoder& field_u64(u64 value);
    // A bare byte without a length: a fixed-width value needs none.
    canonical_encoder& raw_u8(u8 value);

    const std::vector<u8>& data() const { return buffer_; }

private:
    std::vector<u8> buffer_;
};

// Monocypher stays behind this interface. Key material is raw bytes, so callers can wipe it.

constexpr std::size_t x25519_key_len = 32; // both public and secret keys
constexpr std::size_t aead_key_len = 32;
constexpr std::size_t aead_nonce_len = 12; // IETF ChaCha20-Poly1305, RFC 8439
constexpr std::size_t aead_tag_len = 16;

// The X25519 public key for a secret key (Curve25519, RFC 7748).
void x25519_public_key(u8 out_public[x25519_key_len], const u8 secret[x25519_key_len]);

// False when the result is the all-zero point (a low-order public key), which must not be used.
bool x25519_shared(u8 out_shared[x25519_key_len], const u8 secret[x25519_key_len],
                   const u8 peer_public[x25519_key_len]);

constexpr std::size_t xeddsa_signature_len = 64;
constexpr std::size_t xeddsa_random_len = 64;

// XEdDSA with SHA-512 (signal.org/docs/specifications/xeddsa, section 3); `random` is fresh each time.
void xeddsa_sign(u8 out_signature[xeddsa_signature_len], const u8 secret[x25519_key_len],
                 const u8* message, std::size_t len, const u8 random[xeddsa_random_len]);
bool xeddsa_check(const u8 signature[xeddsa_signature_len], const u8 public_key[x25519_key_len],
                  const u8* message, std::size_t len);

// IETF ChaCha20-Poly1305 (RFC 8439); encryption in place is allowed (cipher == plain).
void aead_encrypt(u8* cipher, u8 mac[aead_tag_len], const u8 key[aead_key_len],
                  const u8 nonce[aead_nonce_len], const u8* ad, std::size_t ad_len,
                  const u8* plain, std::size_t len);

// Decrypt and verify. Returns false (and leaves `plain` untouched-or-zeroed) on any tag mismatch.
bool aead_decrypt(u8* plain, const u8 key[aead_key_len], const u8 nonce[aead_nonce_len],
                  const u8 mac[aead_tag_len], const u8* ad, std::size_t ad_len, const u8* cipher,
                  std::size_t len);

// HKDF-SHA256 (RFC 5869) into `num_outputs` keys of 32 bytes; `num_outputs` must be 1 to 3.
void hkdf_sha256(const u8* salt, std::size_t salt_len, const u8* ikm, std::size_t ikm_len,
                 std::size_t num_outputs, std::vector<std::vector<u8> >& out);

// Overwrite `size` bytes at `secret` so it cannot be read from freed memory (not optimized away).
void secure_wipe(void* secret, std::size_t size);

} // namespace eosr

#endif
