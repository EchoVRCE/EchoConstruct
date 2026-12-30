#pragma once
// A synthetic PE32+ image for the rekey recipe tests: an executable .text section whose `mov r64, imm64` sites hold
// the given constants, then a .data section. Only the header fields script_rekey and the rekey recipe read are set.
#include <cstring>
#include <span>
#include <vector>

#include <echo/foundation/primitives.hpp>

namespace echo::test {

inline constexpr std::size_t kPeTextAt = 0x400;
inline constexpr std::size_t kPeDataSize = 0x200;

struct SyntheticPe {
    std::vector<u8>          bytes;
    std::vector<std::size_t> immediates;   // file offsets of each site's 8 immediate bytes, ascending
    std::size_t              data_at{};
};

inline SyntheticPe synthetic_pe(std::size_t text_size, u32 seed, std::span<const u64> constants) {
    SyntheticPe pe;
    pe.data_at = kPeTextAt + text_size;
    pe.bytes.assign(pe.data_at + kPeDataSize, 0);
    for (std::size_t i = kPeTextAt; i < pe.bytes.size(); ++i) {
        seed = seed * 1664525u + 1013904223u;
        pe.bytes[i] = static_cast<u8>(seed >> 24);
    }
    const auto put = [&](std::size_t at, u64 value, std::size_t width) { std::memcpy(pe.bytes.data() + at, &value, width); };
    pe.bytes[0] = 'M';
    pe.bytes[1] = 'Z';
    put(0x3C, 0x80, 4);
    std::memcpy(pe.bytes.data() + 0x80, "PE\0\0", 4);
    put(0x84, 0x8664, 2);   // AMD64
    put(0x86, 2, 2);        // sections
    put(0x94, 0xF0, 2);     // the PE32+ optional header's size
    constexpr std::size_t kTable = 0x80 + 24 + 0xF0;
    const auto section = [&](std::size_t index, const char* name, std::size_t raw_at, std::size_t raw_size, u64 characteristics) {
        const std::size_t s = kTable + index * 40;
        std::memcpy(pe.bytes.data() + s, name, std::strlen(name));
        put(s + 8, raw_size, 4);
        put(s + 12, raw_at, 4);
        put(s + 16, raw_size, 4);
        put(s + 20, raw_at, 4);
        put(s + 36, characteristics, 4);
    };
    section(0, ".text", kPeTextAt, text_size, 0x60000020u);
    section(1, ".data", pe.data_at, kPeDataSize, 0xC0000040u);
    for (std::size_t k = 0; k < constants.size(); ++k) {
        const std::size_t at = kPeTextAt + 64 + k * 96;   // 10-byte sites, far apart
        pe.bytes[at] = k % 2 == 0 ? 0x48 : 0x49;
        pe.bytes[at + 1] = static_cast<u8>(0xB8 + k % 8);
        put(at + 2, constants[k], 8);
        pe.immediates.push_back(at + 2);
    }
    return pe;
}

}  // namespace echo::test
