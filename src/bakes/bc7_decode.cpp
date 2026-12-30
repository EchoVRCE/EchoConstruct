#include <echo/bakes/bc7_decode.hpp>

#include <cstring>
#include <utility>

namespace echo::bakes {
namespace {

#include "bc7_tables.inc"

struct Bc7Mode {
    u8 subsets, partition_bits, rotation_bits, selector_bits, colour_bits, alpha_bits;
    u8 endpoint_pbits, shared_pbits, index_bits, index2_bits;
};

constexpr Bc7Mode kModes[8] = {
    {3, 4, 0, 0, 4, 0, 1, 0, 3, 0}, {2, 6, 0, 0, 6, 0, 0, 1, 3, 0}, {3, 6, 0, 0, 5, 0, 0, 0, 2, 0},
    {2, 6, 0, 0, 7, 0, 1, 0, 2, 0}, {1, 0, 2, 1, 5, 6, 0, 0, 2, 3}, {1, 0, 2, 0, 7, 8, 0, 0, 2, 2},
    {1, 0, 0, 0, 7, 7, 1, 0, 4, 0}, {2, 6, 0, 0, 5, 5, 1, 0, 2, 0},
};

constexpr u8 kWeights2[] = {0, 21, 43, 64};
constexpr u8 kWeights3[] = {0, 9, 18, 27, 37, 46, 55, 64};
constexpr u8 kWeights4[] = {0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64};

const u8* weights_for(u32 bits) noexcept { return bits == 2 ? kWeights2 : bits == 3 ? kWeights3 : kWeights4; }

class BitReader {
public:
    explicit BitReader(const u8* block) noexcept { std::memcpy(bytes_, block, 16); }
    u32 take(u32 count) noexcept {
        u32 value = 0;
        for (u32 i = 0; i < count; ++i, ++at_) value |= u32{(bytes_[at_ >> 3] >> (at_ & 7)) & 1u} << i;
        return value;
    }

private:
    u8 bytes_[16]{};
    u32 at_{};
};

u8 expand(u32 value, u32 precision) noexcept {
    value <<= 8 - precision;
    return static_cast<u8>(value | (value >> precision));
}

u8 interpolate(u8 e0, u8 e1, u8 weight) noexcept { return static_cast<u8>(((64 - weight) * e0 + weight * e1 + 32) >> 6); }

}  // namespace

void decode_bc7_block(const u8* block16, u8 out_rgba[64]) noexcept {
    BitReader bits(block16);
    u32 mode = 0;
    while (mode < 8 && bits.take(1) == 0) ++mode;
    if (mode == 8) {
        std::memset(out_rgba, 0, 64);
        return;
    }
    const Bc7Mode& m = kModes[mode];
    const u32 shape = bits.take(m.partition_bits);
    const u32 rotation = bits.take(m.rotation_bits);
    const u32 selector = bits.take(m.selector_bits);

    // endpoints[subset * 2 + end][channel], quantised then expanded in place
    u32 endpoints[6][4]{};
    const u32 ends = m.subsets * 2u;
    for (u32 c = 0; c < 3; ++c) {
        for (u32 e = 0; e < ends; ++e) endpoints[e][c] = bits.take(m.colour_bits);
    }
    for (u32 e = 0; e < ends; ++e) endpoints[e][3] = m.alpha_bits ? bits.take(m.alpha_bits) : 255u;
    u32 colour_precision = m.colour_bits, alpha_precision = m.alpha_bits;
    if (m.endpoint_pbits || m.shared_pbits) {
        u32 pbit[6]{};
        if (m.endpoint_pbits) {
            for (u32 e = 0; e < ends; ++e) pbit[e] = bits.take(1);
        } else {
            for (u32 s = 0; s < m.subsets; ++s) pbit[s * 2] = pbit[s * 2 + 1] = bits.take(1);
        }
        for (u32 e = 0; e < ends; ++e) {
            for (u32 c = 0; c < (m.alpha_bits ? 4u : 3u); ++c) endpoints[e][c] = (endpoints[e][c] << 1) | pbit[e];
        }
        ++colour_precision;
        if (m.alpha_bits) ++alpha_precision;
    }
    u8 end8[6][4];
    for (u32 e = 0; e < ends; ++e) {
        for (u32 c = 0; c < 3; ++c) end8[e][c] = expand(endpoints[e][c], colour_precision);
        end8[e][3] = m.alpha_bits ? expand(endpoints[e][3], alpha_precision) : 255;
    }

    const u8* partition = kBc7Partition[m.subsets - 1][shape];
    const u8* anchor = kBc7Anchor[m.subsets - 1][shape];
    const auto is_anchor = [&](u32 texel) {
        for (u32 s = 0; s < m.subsets; ++s) {
            if (anchor[s] == texel) return true;
        }
        return false;
    };
    u32 index[16], index2[16]{};
    for (u32 t = 0; t < 16; ++t) index[t] = bits.take(is_anchor(t) ? m.index_bits - 1u : m.index_bits);
    if (m.index2_bits) {
        for (u32 t = 0; t < 16; ++t) index2[t] = bits.take(t == 0 ? m.index2_bits - 1u : m.index2_bits);
    }

    for (u32 t = 0; t < 16; ++t) {
        const u32 s = partition[t];
        const u8* e0 = end8[s * 2];
        const u8* e1 = end8[s * 2 + 1];
        u8* px = out_rgba + t * 4;
        if (m.index2_bits == 0) {
            const u8 w = weights_for(m.index_bits)[index[t]];
            for (u32 c = 0; c < 4; ++c) px[c] = interpolate(e0[c], e1[c], w);
        } else {
            // Modes 4 and 5: colour and alpha read separate index sets; mode 4's selector swaps them.
            const bool swap = selector != 0;
            const u8 wc = swap ? weights_for(m.index2_bits)[index2[t]] : weights_for(m.index_bits)[index[t]];
            const u8 wa = swap ? weights_for(m.index_bits)[index[t]] : weights_for(m.index2_bits)[index2[t]];
            for (u32 c = 0; c < 3; ++c) px[c] = interpolate(e0[c], e1[c], wc);
            px[3] = interpolate(e0[3], e1[3], wa);
        }
        if (rotation != 0) std::swap(px[3], px[rotation - 1]);
    }
}

}  // namespace echo::bakes
