#pragma once

// The engine's 64-bit name hash (SR-HASH-RADHASH): CRC-64, polynomial 0x95AC9329AC4BC9B5, case-insensitive, and the
// input byte is SIGN-EXTENDED -- a char >= 0x80 contributes 0xFFFFFFFFFFFFFFxx, not 0x00000000000000xx.
// Standard library only: the map loader builds outside the module graph and includes this header by path.

#include <array>
#include <cstdint>
#include <string_view>

namespace echo {
namespace detail {

constexpr std::array<std::uint64_t, 256> rad_fold_table() {
    constexpr std::uint64_t kPolynomial = 0x95AC9329AC4BC9B5ull;
    std::array<std::uint64_t, 256> table{};
    for (std::uint32_t i = 0; i < 256; ++i) {
        std::uint64_t result = 0;
        for (int bit = 7; bit >= 0; --bit) {
            if ((i >> bit) & 1u) result ^= kPolynomial;
            result <<= 1;
        }
        table[i] = result;
    }
    return table;
}
inline constexpr std::array<std::uint64_t, 256> kRadFoldTable = rad_fold_table();

}  // namespace detail

inline constexpr std::uint64_t kRadFoldSeed = 0xFFFFFFFFFFFFFFFFull;

constexpr std::uint64_t rad_fold(std::uint64_t seed, std::string_view s) noexcept {
    std::uint64_t h = seed;
    for (char raw : s) {
        auto c = static_cast<std::uint64_t>(static_cast<std::int64_t>(static_cast<signed char>(raw)));
        if (raw >= 'A' && raw <= 'Z') c += 0x20;
        h = (c ^ detail::kRadFoldTable[(h >> 56) & 0xFFu]) ^ (h << 8);
    }
    return h;
}

}  // namespace echo
