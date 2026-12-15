#pragma once
// Self-contained SHA-256 (FIPS 180-4), so the updater doesn't need OpenSSL.

#include <cstddef>
#include <cstdint>
#include <string>

namespace nexrev {

class Sha256 {
public:
    Sha256();
    void update(const void* data, std::size_t len);
    // Finishes the hash; call once.
    std::string hex_digest();

private:
    void transform(const std::uint8_t block[64]);

    std::uint32_t state_[8];
    std::uint8_t buffer_[64];
    std::size_t buffer_len_ = 0;
    std::uint64_t total_len_ = 0;
};

}  // namespace nexrev
