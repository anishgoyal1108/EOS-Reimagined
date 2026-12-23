#include "manager/sha256.h"

#include <cstring>

#include "common/crypto.h"

namespace eosr {
namespace manager {

sha256_hasher::sha256_hasher()
    : buffer_size_(0), byte_count_(0), finalized_(false) {
    const unsigned int initial[8] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
    std::memcpy(state_, initial, sizeof(state_));
    std::memset(buffer_, 0, sizeof(buffer_));
}

void sha256_hasher::update(const unsigned char* data, std::size_t size) {
    if (finalized_ || (data == 0 && size != 0)) {
        return;
    }
    byte_count_ += static_cast<unsigned long long>(size);
    while (size != 0) {
        const std::size_t space = sizeof(buffer_) - buffer_size_;
        const std::size_t count = size < space ? size : space;
        std::memcpy(buffer_ + buffer_size_, data, count);
        buffer_size_ += count;
        data += count;
        size -= count;
        if (buffer_size_ == sizeof(buffer_)) {
            sha256_compress(state_, buffer_);
            buffer_size_ = 0;
        }
    }
}

void sha256_hasher::update(const std::string& data) {
    update(reinterpret_cast<const unsigned char*>(data.data()), data.size());
}

std::string sha256_hasher::final_hex() {
    if (finalized_) {
        return std::string();
    }
    const unsigned long long bit_count = byte_count_ * 8;
    buffer_[buffer_size_++] = 0x80;
    if (buffer_size_ > 56) {
        std::memset(buffer_ + buffer_size_, 0, sizeof(buffer_) - buffer_size_);
        sha256_compress(state_, buffer_);
        buffer_size_ = 0;
    }
    std::memset(buffer_ + buffer_size_, 0, 56 - buffer_size_);
    for (int i = 0; i < 8; i++) {
        buffer_[56 + i] = static_cast<unsigned char>((bit_count >> (56 - i * 8)) & 0xff);
    }
    sha256_compress(state_, buffer_);
    finalized_ = true;

    unsigned char digest[32];
    for (std::size_t i = 0; i < 8; i++) {
        for (std::size_t k = 0; k < 4; k++) {
            digest[i * 4 + k] = static_cast<unsigned char>((state_[i] >> (24 - k * 8)) & 0xff);
        }
    }
    return to_hex(digest, sizeof(digest));
}

std::string sha256_hex(const unsigned char* data, std::size_t size) {
    sha256_hasher hasher;
    hasher.update(data, size);
    return hasher.final_hex();
}

std::string sha256_hex(const std::string& data) {
    return sha256_hex(reinterpret_cast<const unsigned char*>(data.data()), data.size());
}

bool is_lower_hex(const std::string& value, std::size_t size) {
    if (value.size() != size) return false;
    for (std::size_t i = 0; i < value.size(); i++)
        if (!((value[i] >= '0' && value[i] <= '9') ||
              (value[i] >= 'a' && value[i] <= 'f'))) return false;
    return true;
}

} // namespace manager
} // namespace eosr
