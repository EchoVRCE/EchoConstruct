#include <echo/codecs/block_compress.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>

namespace echo::codecs {
namespace {

using Tile = std::array<std::uint8_t, 64>;   // 16 texels, RGBA

Tile fetch_tile(std::span<const std::uint8_t> rgba, std::uint32_t width, std::uint32_t height,
                std::uint32_t bx, std::uint32_t by) {
    Tile tile{};
    for (std::uint32_t y = 0; y < 4; ++y) {
        const std::uint32_t sy = std::min(by * 4 + y, height - 1);
        for (std::uint32_t x = 0; x < 4; ++x) {
            const std::uint32_t sx = std::min(bx * 4 + x, width - 1);
            const std::size_t   src = (static_cast<std::size_t>(sy) * width + sx) * 4;
            std::copy_n(rgba.data() + src, 4, tile.data() + (y * 4 + x) * 4);
        }
    }
    return tile;
}

int expand5(int v) { return (v << 3) | (v >> 2); }
int expand6(int v) { return (v << 2) | (v >> 4); }

// For each 8-bit target, the endpoint pair whose 2/3 interpolant (the decoder's own integer
// formula) lands nearest, so a flat block decodes to its colour and not the nearest 565 value.
struct SingleColourFit {
    std::uint8_t hi[256], lo[256];
};

SingleColourFit single_colour_fit(int bits) {
    SingleColourFit fit{};
    const int levels = 1 << bits;
    for (int target = 0; target < 256; ++target) {
        int best = 1 << 30;
        for (int hi = 0; hi < levels; ++hi) {
            for (int lo = 0; lo < levels; ++lo) {
                const int eh = bits == 5 ? expand5(hi) : expand6(hi);
                const int el = bits == 5 ? expand5(lo) : expand6(lo);
                const int err = std::abs((2 * eh + el) / 3 - target) * 4 + (hi != lo);
                if (err < best) {
                    best = err;
                    fit.hi[target] = static_cast<std::uint8_t>(hi);
                    fit.lo[target] = static_cast<std::uint8_t>(lo);
                }
            }
        }
    }
    return fit;
}

std::uint16_t pack565(const float c[3]) {
    const auto q = [](float v, int max) {
        return std::clamp(static_cast<int>(std::lround(v / 255.f * max)), 0, max);
    };
    return static_cast<std::uint16_t>((q(c[0], 31) << 11) | (q(c[1], 63) << 5) | q(c[2], 31));
}

void unpack565(std::uint16_t v, int out[3]) {
    out[0] = expand5((v >> 11) & 31);
    out[1] = expand6((v >> 5) & 63);
    out[2] = expand5(v & 31);
}

struct Bc1Fit {
    std::uint16_t c0{}, c1{};
    std::uint32_t indices{};
    int           error{1 << 30};
};

// Orders the endpoints for four-colour mode and gives each texel its nearest palette entry.
Bc1Fit fit_indices(const Tile& tile, std::uint16_t a, std::uint16_t b) {
    Bc1Fit fit;
    fit.c0 = std::max(a, b);
    fit.c1 = std::min(a, b);
    int p[4][3];
    unpack565(fit.c0, p[0]);
    unpack565(fit.c1, p[1]);
    for (int c = 0; c < 3; ++c) {
        p[2][c] = (2 * p[0][c] + p[1][c]) / 3;
        p[3][c] = (p[0][c] + 2 * p[1][c]) / 3;
    }
    // Equal endpoints select three-colour mode, where index 3 is black: every texel stays on 0.
    const int choices = fit.c0 == fit.c1 ? 1 : 4;
    fit.error = 0;
    for (int i = 0; i < 16; ++i) {
        int best = 0, best_d = 1 << 30;
        for (int k = 0; k < choices; ++k) {
            int d = 0;
            for (int c = 0; c < 3; ++c) {
                const int e = tile[i * 4 + c] - p[k][c];
                d += e * e;
            }
            if (d < best_d) best_d = d, best = k;
        }
        fit.indices |= static_cast<std::uint32_t>(best) << (2 * i);
        fit.error += best_d;
    }
    return fit;
}

// Least-squares endpoints for fixed indices: texel i ~ w_i * c0 + (1 - w_i) * c1.
bool refine_endpoints(const Tile& tile, const Bc1Fit& fit, float e0[3], float e1[3]) {
    constexpr float kWeight[4] = {1.f, 0.f, 2.f / 3.f, 1.f / 3.f};
    float aa = 0, bb = 0, ab = 0, ax[3] = {0, 0, 0}, bx[3] = {0, 0, 0};
    for (int i = 0; i < 16; ++i) {
        const float w = kWeight[(fit.indices >> (2 * i)) & 3];
        aa += w * w;
        bb += (1 - w) * (1 - w);
        ab += w * (1 - w);
        for (int c = 0; c < 3; ++c) {
            ax[c] += w * tile[i * 4 + c];
            bx[c] += (1 - w) * tile[i * 4 + c];
        }
    }
    const float det = aa * bb - ab * ab;
    if (std::abs(det) < 1e-4f) return false;
    for (int c = 0; c < 3; ++c) {
        e0[c] = std::clamp((ax[c] * bb - bx[c] * ab) / det, 0.f, 255.f);
        e1[c] = std::clamp((bx[c] * aa - ax[c] * ab) / det, 0.f, 255.f);
    }
    return true;
}

// Candidates: the mean's best single-colour pair and the principal axis's extremes, then
// least-squares refinement of the best until it stops improving.
void encode_bc1(const Tile& tile, std::uint8_t out[8]) {
    static const SingleColourFit fit5 = single_colour_fit(5);
    static const SingleColourFit fit6 = single_colour_fit(6);

    float mean[3] = {0, 0, 0};
    for (int i = 0; i < 16; ++i)
        for (int c = 0; c < 3; ++c) mean[c] += tile[i * 4 + c] / 16.f;
    float cov[3][3] = {};
    for (int i = 0; i < 16; ++i) {
        const float d[3] = {tile[i * 4] - mean[0], tile[i * 4 + 1] - mean[1], tile[i * 4 + 2] - mean[2]};
        for (int r = 0; r < 3; ++r)
            for (int c = 0; c < 3; ++c) cov[r][c] += d[r] * d[c];
    }

    const auto m = [&](int c) { return std::clamp(static_cast<int>(std::lround(mean[c])), 0, 255); };
    Bc1Fit best = fit_indices(tile,
                              static_cast<std::uint16_t>((fit5.hi[m(0)] << 11) | (fit6.hi[m(1)] << 5) | fit5.hi[m(2)]),
                              static_cast<std::uint16_t>((fit5.lo[m(0)] << 11) | (fit6.lo[m(1)] << 5) | fit5.lo[m(2)]));

    // Seeded from the widest channel's covariance column: a (1,1,1) seed is orthogonal to the axis
    // of any block whose texels share one R+G+B, such as a red/green edge, and never leaves it.
    int widest = 0;
    for (int c = 1; c < 3; ++c)
        if (cov[c][c] > cov[widest][widest]) widest = c;
    float axis[3] = {cov[0][widest], cov[1][widest], cov[2][widest]};
    float len = std::sqrt(axis[0] * axis[0] + axis[1] * axis[1] + axis[2] * axis[2]);
    if (len > 1e-6f) {
        for (int it = 0; it < 8 && len > 1e-6f; ++it) {
            for (int c = 0; c < 3; ++c) axis[c] /= len;
            const float n[3] = {cov[0][0] * axis[0] + cov[0][1] * axis[1] + cov[0][2] * axis[2],
                                cov[1][0] * axis[0] + cov[1][1] * axis[1] + cov[1][2] * axis[2],
                                cov[2][0] * axis[0] + cov[2][1] * axis[1] + cov[2][2] * axis[2]};
            len = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
            if (len > 1e-6f) std::copy_n(n, 3, axis);
        }
        const float norm = std::sqrt(axis[0] * axis[0] + axis[1] * axis[1] + axis[2] * axis[2]);
        for (int c = 0; c < 3; ++c) axis[c] /= norm;

        float lo = 1e9f, hi = -1e9f;
        for (int i = 0; i < 16; ++i) {
            const float t = (tile[i * 4] - mean[0]) * axis[0] + (tile[i * 4 + 1] - mean[1]) * axis[1]
                            + (tile[i * 4 + 2] - mean[2]) * axis[2];
            lo = std::min(lo, t);
            hi = std::max(hi, t);
        }
        float e0[3], e1[3];
        for (int c = 0; c < 3; ++c) {
            e0[c] = std::clamp(mean[c] + axis[c] * hi, 0.f, 255.f);
            e1[c] = std::clamp(mean[c] + axis[c] * lo, 0.f, 255.f);
        }
        Bc1Fit fit = fit_indices(tile, pack565(e0), pack565(e1));
        if (fit.error < best.error) best = fit;
        for (int round = 0; round < 4 && best.error > 0; ++round) {
            if (!refine_endpoints(tile, best, e0, e1)) break;
            fit = fit_indices(tile, pack565(e0), pack565(e1));
            if (fit.error >= best.error) break;
            best = fit;
        }
    }

    out[0] = static_cast<std::uint8_t>(best.c0);
    out[1] = static_cast<std::uint8_t>(best.c0 >> 8);
    out[2] = static_cast<std::uint8_t>(best.c1);
    out[3] = static_cast<std::uint8_t>(best.c1 >> 8);
    for (int b = 0; b < 4; ++b) out[4 + b] = static_cast<std::uint8_t>(best.indices >> (8 * b));
}

void bc4_palette(int a0, int a1, int p[8]) {
    p[0] = a0;
    p[1] = a1;
    for (int i = 2; i < 8; ++i) p[i] = ((8 - i) * a0 + (i - 1) * a1) / 7;
}

// Eight-value mode with a0 = max, a1 = min.
void encode_bc4(const Tile& tile, int channel, std::uint8_t out[8]) {
    int lo = 255, hi = 0;
    for (int i = 0; i < 16; ++i) {
        lo = std::min<int>(lo, tile[i * 4 + channel]);
        hi = std::max<int>(hi, tile[i * 4 + channel]);
    }
    out[0] = static_cast<std::uint8_t>(hi);
    out[1] = static_cast<std::uint8_t>(lo);
    std::uint64_t bits = 0;
    if (hi != lo) {
        int p[8];
        bc4_palette(hi, lo, p);
        for (int i = 0; i < 16; ++i) {
            int best = 0, best_d = 1 << 30;
            for (int k = 0; k < 8; ++k) {
                const int d = std::abs(tile[i * 4 + channel] - p[k]);
                if (d < best_d) best_d = d, best = k;
            }
            bits |= static_cast<std::uint64_t>(best) << (3 * i);
        }
    }
    for (int b = 0; b < 6; ++b) out[2 + b] = static_cast<std::uint8_t>(bits >> (8 * b));
}

template <std::size_t BlockBytes, typename Encode>
std::vector<std::uint8_t> compress(std::span<const std::uint8_t> rgba, std::uint32_t width,
                                   std::uint32_t height, Encode encode) {
    const std::uint32_t bw = (width + 3) / 4, bh = (height + 3) / 4;
    std::vector<std::uint8_t> blocks(static_cast<std::size_t>(bw) * bh * BlockBytes);
    if (width == 0 || height == 0 || rgba.size() < static_cast<std::size_t>(width) * height * 4) return {};
    for (std::uint32_t by = 0; by < bh; ++by)
        for (std::uint32_t bx = 0; bx < bw; ++bx)
            encode(fetch_tile(rgba, width, height, bx, by),
                   blocks.data() + (static_cast<std::size_t>(by) * bw + bx) * BlockBytes);
    return blocks;
}

}  // namespace

std::vector<std::uint8_t> compress_bc1(std::span<const std::uint8_t> rgba, std::uint32_t width,
                                       std::uint32_t height) {
    return compress<8>(rgba, width, height, [](const Tile& t, std::uint8_t* out) { encode_bc1(t, out); });
}

std::vector<std::uint8_t> compress_bc3(std::span<const std::uint8_t> rgba, std::uint32_t width,
                                       std::uint32_t height) {
    return compress<16>(rgba, width, height, [](const Tile& t, std::uint8_t* out) {
        encode_bc4(t, 3, out);
        encode_bc1(t, out + 8);
    });
}

std::vector<std::uint8_t> compress_bc5(std::span<const std::uint8_t> rgba, std::uint32_t width,
                                       std::uint32_t height) {
    return compress<16>(rgba, width, height, [](const Tile& t, std::uint8_t* out) {
        encode_bc4(t, 0, out);
        encode_bc4(t, 1, out + 8);
    });
}

void decode_bc1_block(const std::uint8_t* block, std::uint8_t out_rgba[64]) {
    const auto c0 = static_cast<std::uint16_t>(block[0] | (block[1] << 8));
    const auto c1 = static_cast<std::uint16_t>(block[2] | (block[3] << 8));
    int p[4][3];
    unpack565(c0, p[0]);
    unpack565(c1, p[1]);
    for (int c = 0; c < 3; ++c) {
        p[2][c] = c0 > c1 ? (2 * p[0][c] + p[1][c]) / 3 : (p[0][c] + p[1][c]) / 2;
        p[3][c] = c0 > c1 ? (p[0][c] + 2 * p[1][c]) / 3 : 0;
    }
    const std::uint32_t idx = block[4] | (block[5] << 8) | (block[6] << 16) | (static_cast<std::uint32_t>(block[7]) << 24);
    for (int i = 0; i < 16; ++i) {
        const int k = (idx >> (2 * i)) & 3;
        for (int c = 0; c < 3; ++c) out_rgba[i * 4 + c] = static_cast<std::uint8_t>(p[k][c]);
        out_rgba[i * 4 + 3] = 255;
    }
}

void decode_bc4_block(const std::uint8_t* block, std::uint8_t out[16]) {
    int p[8];
    if (block[0] > block[1]) {
        bc4_palette(block[0], block[1], p);
    } else {
        p[0] = block[0];
        p[1] = block[1];
        for (int i = 2; i < 6; ++i) p[i] = ((6 - i) * block[0] + (i - 1) * block[1]) / 5;
        p[6] = 0;
        p[7] = 255;
    }
    std::uint64_t bits = 0;
    for (int b = 0; b < 6; ++b) bits |= static_cast<std::uint64_t>(block[2 + b]) << (8 * b);
    for (int i = 0; i < 16; ++i) out[i] = static_cast<std::uint8_t>(p[(bits >> (3 * i)) & 7]);
}

}  // namespace echo::codecs
