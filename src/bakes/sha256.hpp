#pragma once

// SHA-256 (FIPS 180-4) for the bake keys. bakes may not link persistence, which owns the other one.

#include <cstddef>
#include <span>
#include <string>
#include <string_view>

#include <echo_contracts.hpp>
#include <echo/document-model/carried.hpp>

namespace echo::bakes {

class Sha256Stream {
public:
    void bytes(const void* data, std::size_t size) noexcept;
    model::Sha256 finish() noexcept;

private:
    void block(const u8* p) noexcept;
    u32 state_[8]{0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au, 0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
    u8 pending_[64]{};
    std::size_t pending_size_{};
    u64 total_{};
};

model::Sha256 sha256_of(std::span<const u8> bytes) noexcept;
std::string hex_of(const model::Sha256&);

}  // namespace echo::bakes
