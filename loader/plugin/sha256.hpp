#pragma once

// SHA-256 without bcrypt: the plugin imports kernel32 only, so loading it maps nothing new into
// the game process.

#include <cstddef>
#include <cstdint>
#include <string>

namespace echo::maploader {

class Sha256 {
public:
    Sha256() noexcept;
    void        update(const void* data, std::size_t size) noexcept;
    std::string hex_digest() noexcept;   // lowercase, 64 chars; call once

private:
    void compress(const std::uint8_t* block) noexcept;

    std::uint32_t state_[8];
    std::uint8_t  buffer_[64];
    std::size_t   buffered_ = 0;
    std::uint64_t total_bytes_ = 0;
};

}  // namespace echo::maploader
