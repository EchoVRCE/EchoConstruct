#include <echo/codecs/bc_decode.hpp>

#include <bit>
#include <cmath>
#include <cstring>

namespace echo::codecs {
namespace {

class BitReader {
public:
    explicit BitReader(const u8* block16) noexcept {
        std::memcpy(&lo_, block16, 8);
        std::memcpy(&hi_, block16 + 8, 8);
    }
    u32 bit() noexcept {
        const u32 b = pos_ < 64 ? u32(lo_ >> pos_) & 1u : u32(hi_ >> (pos_ - 64)) & 1u;
        ++pos_;
        return b;
    }
    u32 bits(u32 count) noexcept {
        u32 v = 0;
        for (u32 i = 0; i < count; ++i) v |= bit() << i;
        return v;
    }
    void seek(u32 pos) noexcept { pos_ = pos; }

private:
    u64 lo_{}, hi_{};
    u32 pos_{};
};

// Endpoint fields as the D3D11 spec names them: W/X are region 0's pair, Y/Z region 1's; D is the shape.
enum Field : u8 { RW, GW, BW, RX, GX, BX, RY, GY, BY, RZ, GZ, BZ, D };
struct Seg { Field field; u8 first; u8 last; };   // bits first..last of the field, in stream order

struct Bc6hMode {
    u8 code;
    bool two_regions;
    bool transformed;
    u8 index_bits;
    u8 endpoint_bits[3];
    u8 delta_bits[3];
    const Seg* layout;
    u8 layout_count;
};

constexpr Seg kM00[] = {{GY,4,4},{BY,4,4},{BZ,4,4},{RW,0,9},{GW,0,9},{BW,0,9},{RX,0,4},{GZ,4,4},{GY,0,3},{GX,0,4},
    {BZ,0,0},{GZ,0,3},{BX,0,4},{BZ,1,1},{BY,0,3},{RY,0,4},{BZ,2,2},{RZ,0,4},{BZ,3,3},{D,0,4}};
constexpr Seg kM01[] = {{GY,5,5},{GZ,4,4},{GZ,5,5},{RW,0,6},{BZ,0,0},{BZ,1,1},{BY,4,4},{GW,0,6},{BY,5,5},{BZ,2,2},
    {GY,4,4},{BW,0,6},{BZ,3,3},{BZ,5,5},{BZ,4,4},{RX,0,5},{GY,0,3},{GX,0,5},{GZ,0,3},{BX,0,5},{BY,0,3},{RY,0,5},
    {RZ,0,5},{D,0,4}};
constexpr Seg kM02[] = {{RW,0,9},{GW,0,9},{BW,0,9},{RX,0,4},{RW,10,10},{GY,0,3},{GX,0,3},{GW,10,10},{BZ,0,0},
    {GZ,0,3},{BX,0,3},{BW,10,10},{BZ,1,1},{BY,0,3},{RY,0,4},{BZ,2,2},{RZ,0,4},{BZ,3,3},{D,0,4}};
constexpr Seg kM06[] = {{RW,0,9},{GW,0,9},{BW,0,9},{RX,0,3},{RW,10,10},{GZ,4,4},{GY,0,3},{GX,0,4},{GW,10,10},
    {GZ,0,3},{BX,0,3},{BW,10,10},{BZ,1,1},{BY,0,3},{RY,0,3},{BZ,0,0},{BZ,2,2},{RZ,0,3},{GY,4,4},{BZ,3,3},{D,0,4}};
constexpr Seg kM0A[] = {{RW,0,9},{GW,0,9},{BW,0,9},{RX,0,3},{RW,10,10},{BY,4,4},{GY,0,3},{GX,0,3},{GW,10,10},
    {BZ,0,0},{GZ,0,3},{BX,0,4},{BW,10,10},{BY,0,3},{RY,0,3},{BZ,1,1},{BZ,2,2},{RZ,0,3},{BZ,4,4},{BZ,3,3},{D,0,4}};
constexpr Seg kM0E[] = {{RW,0,8},{BY,4,4},{GW,0,8},{GY,4,4},{BW,0,8},{BZ,4,4},{RX,0,4},{GZ,4,4},{GY,0,3},{GX,0,4},
    {BZ,0,0},{GZ,0,3},{BX,0,4},{BZ,1,1},{BY,0,3},{RY,0,4},{BZ,2,2},{RZ,0,4},{BZ,3,3},{D,0,4}};
constexpr Seg kM12[] = {{RW,0,7},{GZ,4,4},{BY,4,4},{GW,0,7},{BZ,2,2},{GY,4,4},{BW,0,7},{BZ,3,3},{BZ,4,4},{RX,0,5},
    {GY,0,3},{GX,0,4},{BZ,0,0},{GZ,0,3},{BX,0,4},{BZ,1,1},{BY,0,3},{RY,0,5},{RZ,0,5},{D,0,4}};
constexpr Seg kM16[] = {{RW,0,7},{BZ,0,0},{BY,4,4},{GW,0,7},{GY,5,5},{GY,4,4},{BW,0,7},{GZ,5,5},{BZ,4,4},{RX,0,4},
    {GZ,4,4},{GY,0,3},{GX,0,5},{GZ,0,3},{BX,0,4},{BZ,1,1},{BY,0,3},{RY,0,4},{BZ,2,2},{RZ,0,4},{BZ,3,3},{D,0,4}};
constexpr Seg kM1A[] = {{RW,0,7},{BZ,1,1},{BY,4,4},{GW,0,7},{BY,5,5},{GY,4,4},{BW,0,7},{BZ,5,5},{BZ,4,4},{RX,0,4},
    {GZ,4,4},{GY,0,3},{GX,0,4},{BZ,0,0},{GZ,0,3},{BX,0,5},{BY,0,3},{RY,0,4},{BZ,2,2},{RZ,0,4},{BZ,3,3},{D,0,4}};
constexpr Seg kM1E[] = {{RW,0,5},{GZ,4,4},{BZ,0,0},{BZ,1,1},{BY,4,4},{GW,0,5},{GY,5,5},{BY,5,5},{BZ,2,2},{GY,4,4},
    {BW,0,5},{GZ,5,5},{BZ,3,3},{BZ,5,5},{BZ,4,4},{RX,0,5},{GY,0,3},{GX,0,5},{GZ,0,3},{BX,0,5},{BY,0,3},{RY,0,5},
    {RZ,0,5},{D,0,4}};
constexpr Seg kM03[] = {{RW,0,9},{GW,0,9},{BW,0,9},{RX,0,9},{GX,0,9},{BX,0,9}};
constexpr Seg kM07[] = {{RW,0,9},{GW,0,9},{BW,0,9},{RX,0,8},{RW,10,10},{GX,0,8},{GW,10,10},{BX,0,8},{BW,10,10}};
// The high endpoint bits of the last two modes are stored most significant first.
constexpr Seg kM0B[] = {{RW,0,9},{GW,0,9},{BW,0,9},{RX,0,7},{RW,11,10},{GX,0,7},{GW,11,10},{BX,0,7},{BW,11,10}};
constexpr Seg kM0F[] = {{RW,0,9},{GW,0,9},{BW,0,9},{RX,0,3},{RW,15,10},{GX,0,3},{GW,15,10},{BX,0,3},{BW,15,10}};

template <std::size_t N>
constexpr Bc6hMode mode(u8 code, bool two, bool transformed, u8 ib, u8 w, u8 dr, u8 dg, u8 db, const Seg (&l)[N]) {
    return {code, two, transformed, ib, {w, w, w}, {dr, dg, db}, l, u8(N)};
}

constexpr Bc6hMode kModes[] = {
    mode(0x00, true, true, 3, 10, 5, 5, 5, kM00),  mode(0x01, true, true, 3, 7, 6, 6, 6, kM01),
    mode(0x02, true, true, 3, 11, 5, 4, 4, kM02),  mode(0x06, true, true, 3, 11, 4, 5, 4, kM06),
    mode(0x0a, true, true, 3, 11, 4, 4, 5, kM0A),  mode(0x0e, true, true, 3, 9, 5, 5, 5, kM0E),
    mode(0x12, true, true, 3, 8, 6, 5, 5, kM12),   mode(0x16, true, true, 3, 8, 5, 6, 5, kM16),
    mode(0x1a, true, true, 3, 8, 5, 5, 6, kM1A),   mode(0x1e, true, false, 3, 6, 6, 6, 6, kM1E),
    mode(0x03, false, false, 4, 10, 10, 10, 10, kM03), mode(0x07, false, true, 4, 11, 9, 9, 9, kM07),
    mode(0x0b, false, true, 4, 12, 8, 8, 8, kM0B), mode(0x0f, false, true, 4, 16, 4, 4, 4, kM0F),
};

// Two-region shapes shared with BC7: bit i set = texel i is in region 1. Then region 1's anchor texel.
constexpr u16 kShapes[32] = {0xCCCC, 0x8888, 0xEEEE, 0xECC8, 0xC880, 0xFEEC, 0xFEC8, 0xEC80, 0xC800, 0xFFEC, 0xFE80,
                             0xE800, 0xFFE8, 0xFF00, 0xFFF0, 0xF000, 0xF710, 0x008E, 0x7100, 0x08CE, 0x008C, 0x7310,
                             0x3100, 0x8CCE, 0x088C, 0x3110, 0x6666, 0x366C, 0x17E8, 0x0FF0, 0x718E, 0x399C};
constexpr u8 kAnchor2[32] = {15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15,
                             15, 2,  8,  2,  2,  8,  8,  15, 2,  8,  2,  2,  8,  8,  2,  2};
constexpr int kWeights3[8] = {0, 9, 18, 27, 37, 46, 55, 64};
constexpr int kWeights4[16] = {0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64};

int sign_extend(int v, int bits) noexcept {
    const int m = 1 << (bits - 1);
    v &= (1 << bits) - 1;
    return (v ^ m) - m;
}

int unquantize_unsigned(int comp, int bits) noexcept {
    if (bits >= 15) return comp;
    if (comp == 0) return 0;
    if (comp == (1 << bits) - 1) return 0xFFFF;
    return ((comp << 16) + 0x8000) >> bits;
}

}  // namespace

void decode_bc6h_uf16_block(const u8* block16, u16 out_rgb[16][3]) noexcept {
    BitReader in(block16);
    u32 code = in.bits(2);
    if (code > 1) code |= in.bits(3) << 2;
    const Bc6hMode* m = nullptr;
    for (const Bc6hMode& candidate : kModes) {
        if (candidate.code == code) m = &candidate;
    }
    if (m == nullptr) {
        std::memset(out_rgb, 0, sizeof(u16) * 48);
        return;
    }

    int ep[4][3] = {};   // W, X, Y, Z
    u32 shape = 0;
    for (u32 s = 0; s < m->layout_count; ++s) {
        const Seg& seg = m->layout[s];
        const int step = seg.last >= seg.first ? 1 : -1;
        for (int b = seg.first;; b += step) {
            const u32 v = in.bit();
            if (seg.field == D) shape |= v << b;
            else ep[seg.field / 3][seg.field % 3] |= int(v) << b;
            if (b == seg.last) break;
        }
    }

    const int regions = m->two_regions ? 2 : 1;
    if (m->transformed) {
        for (int e = 1; e < regions * 2; ++e) {
            for (int c = 0; c < 3; ++c) {
                const int wrap = (1 << m->endpoint_bits[c]) - 1;
                ep[e][c] = (sign_extend(ep[e][c], m->delta_bits[c]) + ep[0][c]) & wrap;
            }
        }
    }
    int unq[4][3];
    for (int e = 0; e < regions * 2; ++e) {
        for (int c = 0; c < 3; ++c) unq[e][c] = unquantize_unsigned(ep[e][c], m->endpoint_bits[c]);
    }

    in.seek(m->two_regions ? 82 : 65);
    const u32 anchor = m->two_regions ? kAnchor2[shape] : 0;
    for (u32 i = 0; i < 16; ++i) {
        const u32 nbits = m->index_bits - ((i == 0 || i == anchor) ? 1u : 0u);
        const u32 index = in.bits(nbits);
        const int region = m->two_regions ? int((kShapes[shape] >> i) & 1u) : 0;
        const int w = m->two_regions ? kWeights3[index] : kWeights4[index];
        for (int c = 0; c < 3; ++c) {
            const int a = unq[region * 2][c];
            const int b = unq[region * 2 + 1][c];
            const int interpolated = (a * (64 - w) + b * w + 32) >> 6;
            out_rgb[i][c] = u16((interpolated * 31) >> 6);
        }
    }
}

void decode_bc4_unorm_block(const u8* block8, f32 out[16]) noexcept {
    u64 data = 0;
    std::memcpy(&data, block8, 8);
    const u32 r0 = block8[0];
    const u32 r1 = block8[1];
    const f32 f0 = f32(r0) / 255.0f;
    const f32 f1 = f32(r1) / 255.0f;
    for (u32 i = 0; i < 16; ++i) {
        u32 index = u32(data >> (3 * i + 16)) & 7u;
        f32 v;
        if (index == 0) {
            v = f0;
        } else if (index == 1) {
            v = f1;
        } else if (r0 > r1) {
            index -= 1;
            v = (f0 * f32(7u - index) + f1 * f32(index)) / 7.0f;
        } else if (index == 6) {
            v = 0.0f;
        } else if (index == 7) {
            v = 1.0f;
        } else {
            index -= 1;
            v = (f0 * f32(5u - index) + f1 * f32(index)) / 5.0f;
        }
        out[i] = v;
    }
}

std::vector<u16> decode_bc6h_uf16(std::span<const u8> blocks, u32 width, u32 height) {
    std::vector<u16> out(std::size_t(width) * height * 4);
    const u32 bw = width / 4;
    u16 texels[16][3];
    for (u32 by = 0; by < height / 4; ++by) {
        for (u32 bx = 0; bx < bw; ++bx) {
            decode_bc6h_uf16_block(blocks.data() + (std::size_t(by) * bw + bx) * 16, texels);
            for (u32 i = 0; i < 16; ++i) {
                u16* t = &out[((std::size_t(by) * 4 + i / 4) * width + bx * 4 + i % 4) * 4];
                t[0] = texels[i][0];
                t[1] = texels[i][1];
                t[2] = texels[i][2];
                t[3] = 0x3C00;
            }
        }
    }
    return out;
}

std::vector<f32> decode_bc5_unorm(std::span<const u8> blocks, u32 width, u32 height) {
    std::vector<f32> out(std::size_t(width) * height * 2);
    const u32 bw = width / 4;
    f32 r[16], g[16];
    for (u32 by = 0; by < height / 4; ++by) {
        for (u32 bx = 0; bx < bw; ++bx) {
            const u8* block = blocks.data() + (std::size_t(by) * bw + bx) * 16;
            decode_bc4_unorm_block(block, r);
            decode_bc4_unorm_block(block + 8, g);
            for (u32 i = 0; i < 16; ++i) {
                f32* t = &out[((std::size_t(by) * 4 + i / 4) * width + bx * 4 + i % 4) * 2];
                t[0] = r[i];
                t[1] = g[i];
            }
        }
    }
    return out;
}

std::vector<f32> decode_bc4_unorm(std::span<const u8> blocks, u32 width, u32 height) {
    std::vector<f32> out(std::size_t(width) * height);
    const u32 bw = width / 4;
    f32 r[16];
    for (u32 by = 0; by < height / 4; ++by) {
        for (u32 bx = 0; bx < bw; ++bx) {
            decode_bc4_unorm_block(blocks.data() + (std::size_t(by) * bw + bx) * 8, r);
            for (u32 i = 0; i < 16; ++i) out[(std::size_t(by) * 4 + i / 4) * width + bx * 4 + i % 4] = r[i];
        }
    }
    return out;
}

f32 half_to_float(u16 h) noexcept {
    const u32 sign = u32(h & 0x8000u) << 16;
    const u32 exponent = (h >> 10) & 0x1Fu;
    const u32 mantissa = h & 0x3FFu;
    if (exponent == 0) {
        const f32 magnitude = f32(mantissa) * 5.9604645e-8f;   // 2^-24, exact
        return sign ? -magnitude : magnitude;
    }
    if (exponent == 31) return std::bit_cast<f32>(sign | 0x7F800000u | (mantissa << 13));
    return std::bit_cast<f32>(sign | ((exponent + 112) << 23) | (mantissa << 13));
}

u16 float_to_half(f32 f) noexcept {
    const u32 x = std::bit_cast<u32>(f);
    const u16 sign = u16((x >> 16) & 0x8000u);
    const u32 magnitude = x & 0x7FFFFFFFu;
    if (magnitude > 0x7F800000u) return u16(sign | 0x7E00u);
    if (magnitude >= 0x477FF000u) return u16(sign | 0x7BFFu);   // rounds to infinity: clamp
    if (magnitude < 0x38800000u) {
        // Subnormal: scaling by 2^24 is exact, and nearbyint rounds half to even; 1024 is the
        // smallest normal's bit pattern, so the carry lands correctly.
        return u16(sign | u16(std::nearbyint(std::bit_cast<f32>(magnitude) * 16777216.0f)));
    }
    const u32 rebased = magnitude - 0x38000000u;
    u32 h = rebased >> 13;
    const u32 rest = rebased & 0x1FFFu;
    if (rest > 0x1000u || (rest == 0x1000u && (h & 1u))) ++h;
    return u16(sign | h);
}

}  // namespace echo::codecs
