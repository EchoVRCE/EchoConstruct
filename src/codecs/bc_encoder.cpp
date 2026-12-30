#include <echo/codecs/bc_encoder.hpp>
#include <echo/codecs/bc_decode.hpp>
#include <echo/foundation/worker_pool.hpp>

#include <BC.h>
#include <bc7e_ispc.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <span>
#include <string>
#include <thread>

namespace echo::codecs {

namespace {
std::atomic<u32>  g_encode_thread_cap{0};
std::atomic<bool> g_reference_bc7{false};
std::atomic<bool> g_legacy_bc7{false};
}  // namespace

void set_encode_threads(u32 threads) noexcept { g_encode_thread_cap = threads; }

u32 encode_threads() noexcept {
    const u32 hardware = std::max(1u, std::thread::hardware_concurrency());
    const u32 cap = g_encode_thread_cap.load();
    return cap == 0 ? hardware : std::min(cap, hardware);
}

namespace {

Status refuse(std::string message) {
    return Status({{Severity::Blocking, "BC.INPUT", std::move(message), "BcEncoder", {}}});
}

Status check_surface(std::size_t elements, std::size_t per_texel, u32 width, u32 height, const char* format) {
    if (width == 0 || height == 0 || width % 4 != 0 || height % 4 != 0) {
        return refuse(std::string(format) + " surface is " + std::to_string(width) + "x" + std::to_string(height)
                      + "; both sides must be non-zero multiples of 4.");
    }
    if (elements != std::size_t(width) * height * per_texel) {
        return refuse(std::string(format) + " input holds " + std::to_string(elements) + " values; a "
                      + std::to_string(width) + "x" + std::to_string(height) + " surface needs "
                      + std::to_string(std::size_t(width) * height * per_texel) + ".");
    }
    return {};
}

// Blocks are independent, so rows of blocks split across threads give the same bytes as one thread.
template <class EncodeRow>
void for_each_block_row(u32 block_rows, const EncodeRow& encode_row) {
    const u32 workers = std::min<u32>(block_rows, encode_threads());
    if (workers <= 1) {
        for (u32 row = 0; row < block_rows; ++row) encode_row(row);
        return;
    }
    run_on_workers(workers, [&](unsigned worker, unsigned count) {
        for (u32 row = worker; row < block_rows; row += count) encode_row(row);
    });
}

// BC4 as stock's encoder writes it (VOL_PARITY Round 7, derived from the 160594 stock volume blocks):
//   - a constant block v is 8-value (v + 1, v), except 255, which is 6-value (0, 255);
//   - otherwise the least squared error over the decoded (rounded) palette, searching 8-value pairs within
//     kBc4Reach of (max, min) and 6-value pairs within kBc4Reach of the min and max that are neither 0 nor 255;
//   - ties go to 8-value mode, then to the pair nearest those anchors, a 6-value a0 on the anchor first, then the
//     lowest a0 and a1; each texel takes the first nearest palette entry.
constexpr int kBc4Reach = 32;

void bc4_decoded_palette(int a0, int a1, int p[8]) {
    p[0] = a0;
    p[1] = a1;
    if (a0 > a1) {
        for (int k = 2; k < 8; ++k) p[k] = ((8 - k) * a0 + (k - 1) * a1 + 3) / 7;
    } else {
        for (int k = 2; k < 6; ++k) p[k] = ((6 - k) * a0 + (k - 1) * a1 + 2) / 5;
        p[6] = 0;
        p[7] = 255;
    }
}

// Each texel takes the first nearest entry of the decoded palette.
void write_bc4_block(const u8 texels[16], int a0, int a1, u8 out[8]) {
    int p[8];
    bc4_decoded_palette(a0, a1, p);
    u64 bits = 0;
    for (int i = 0; i < 16; ++i) {
        int index = 0;
        for (int k = 1; k < 8; ++k)
            if (std::abs(texels[i] - p[k]) < std::abs(texels[i] - p[index])) index = k;
        bits |= u64(index) << (3 * i);
    }
    out[0] = static_cast<u8>(a0);
    out[1] = static_cast<u8>(a1);
    for (int b = 0; b < 6; ++b) out[2 + b] = static_cast<u8>(bits >> (8 * b));
}

void encode_bc4_block(const u8 texels[16], u8 out[8]) {
    int lo = 255, hi = 0, lo_inner = 255, hi_inner = -1;
    for (int i = 0; i < 16; ++i) {
        lo = std::min<int>(lo, texels[i]);
        hi = std::max<int>(hi, texels[i]);
        if (texels[i] != 0 && texels[i] != 255) {
            lo_inner = std::min<int>(lo_inner, texels[i]);
            hi_inner = std::max<int>(hi_inner, texels[i]);
        }
    }
    if (hi_inner < 0) lo_inner = 0, hi_inner = 255;
    int best_a0, best_a1;
    if (lo == hi) {
        best_a0 = lo == 255 ? 0 : lo + 1;
        best_a1 = lo == 255 ? 255 : lo;
    } else {
        int best_error = INT_MAX, best_key = INT_MAX;
        best_a0 = hi, best_a1 = lo;
        for (const bool eight : {true, false}) {
            const int c0 = eight ? hi : lo_inner, c1 = eight ? lo : hi_inner;
            for (int a0 = std::max(0, c0 - kBc4Reach); a0 <= std::min(255, c0 + kBc4Reach); ++a0) {
                for (int a1 = std::max(0, c1 - kBc4Reach); a1 <= std::min(255, c1 + kBc4Reach); ++a1) {
                    if (a0 == a1 || (a0 > a1) != eight) continue;
                    int p[8];
                    bc4_decoded_palette(a0, a1, p);
                    int error = 0;
                    for (int i = 0; i < 16 && error <= best_error; ++i) {
                        int nearest = INT_MAX;
                        for (int k = 0; k < 8; ++k) nearest = std::min(nearest, (texels[i] - p[k]) * (texels[i] - p[k]));
                        error += nearest;
                    }
                    const int key = 2 * (std::abs(a0 - c0) + std::abs(a1 - c1)) + (!eight && a0 != c0);
                    // 8-value pairs are all tried first, so a 6-value pair must be strictly better to win.
                    if (error < best_error || (error == best_error && eight && key < best_key)
                        || (error == best_error && !eight && best_a0 < best_a1 && key < best_key)) {
                        best_error = error, best_key = key, best_a0 = a0, best_a1 = a1;
                    }
                }
            }
        }
    }
    write_bc4_block(texels, best_a0, best_a1, out);
}

int bc4_error(const u8 texels[16], int a0, int a1, int give_up_at) {
    int p[8];
    bc4_decoded_palette(a0, a1, p);
    int error = 0;
    for (int i = 0; i < 16 && error < give_up_at; ++i) {
        int nearest = INT_MAX;
        for (int k = 0; k < 8; ++k) nearest = std::min(nearest, (texels[i] - p[k]) * (texels[i] - p[k]));
        error += nearest;
    }
    return error;
}

// The 8-value endpoints that fit, in least squares, the ramp positions the texels take from (a0, a1).
bool bc4_least_squares(const u8 texels[16], int& a0, int& a1) {
    int p[8];
    bc4_decoded_palette(a0, a1, p);
    double ww = 0, wv = 0, vv = 0, wt = 0, vt = 0;
    for (int i = 0; i < 16; ++i) {
        int index = 0;
        for (int k = 1; k < 8; ++k)
            if (std::abs(texels[i] - p[k]) < std::abs(texels[i] - p[index])) index = k;
        const double w = index == 0 ? 1.0 : index == 1 ? 0.0 : (8 - index) / 7.0, v = 1.0 - w;
        ww += w * w, wv += w * v, vv += v * v, wt += w * texels[i], vt += v * texels[i];
    }
    const double det = ww * vv - wv * wv;
    if (det < 1e-9) return false;
    a0 = std::clamp(int(std::lround((wt * vv - vt * wv) / det)), 0, 255);
    a1 = std::clamp(int(std::lround((vt * ww - wt * wv) / det)), 0, 255);
    return a0 > a1;
}

void encode_bc4_fast_block(const u8 texels[16], u8 out[8]) {
    int lo = 255, hi = 0, lo_inner = 255, hi_inner = -1;
    for (int i = 0; i < 16; ++i) {
        lo = std::min<int>(lo, texels[i]);
        hi = std::max<int>(hi, texels[i]);
        if (texels[i] != 0 && texels[i] != 255) {
            lo_inner = std::min<int>(lo_inner, texels[i]);
            hi_inner = std::max<int>(hi_inner, texels[i]);
        }
    }
    if (lo == hi) return write_bc4_block(texels, lo == 255 ? 0 : lo + 1, lo == 255 ? 255 : lo, out);
    int best_a0 = hi, best_a1 = lo, best = bc4_error(texels, hi, lo, INT_MAX);
    const auto consider = [&](int a0, int a1) {
        if (a0 == a1) return;
        if (const int e = bc4_error(texels, a0, a1, best); e < best) best = e, best_a0 = a0, best_a1 = a1;
    };
    int a0 = hi, a1 = lo;
    for (int pass = 0; pass < 2 && best > 0 && bc4_least_squares(texels, a0, a1); ++pass) consider(a0, a1);
    const int c0 = best_a0, c1 = best_a1;
    for (int d0 = -1; d0 <= 1; ++d0) {
        for (int d1 = -1; d1 <= 1; ++d1) {
            const int n0 = std::clamp(c0 + d0, 0, 255), n1 = std::clamp(c1 + d1, 0, 255);
            if (n0 > n1) consider(n0, n1);
        }
    }
    if (lo == 0 || hi == 255) consider(hi_inner < 0 ? 0 : lo_inner, hi_inner < 0 ? 255 : std::max(hi_inner, lo_inner + 1));
    write_bc4_block(texels, best_a0, best_a1, out);
}

// The 16 texels of block (bx, by) of an RGBA8 surface, as DirectXTex's float input.
void load_rgba8_block(std::span<const u8> rgba8, u32 width, u32 bx, u32 by, bool opaque, DirectX::XMVECTOR texels[16]) {
    for (u32 i = 0; i < 16; ++i) {
        const u8* t = &rgba8[((std::size_t(by) * 4 + i / 4) * width + bx * 4 + i % 4) * 4];
        texels[i] = DirectX::XMVectorSet(f32(t[0]) / 255.0f, f32(t[1]) / 255.0f, f32(t[2]) / 255.0f,
                                         opaque ? 1.0f : f32(t[3]) / 255.0f);
    }
}

// DirectXTex fits endpoints to the block, which rarely lands back on the endpoints of a block the texels were
// decoded from. Each colour and alpha half is therefore also rebuilt from endpoints recovered from the block, and
// whichever half decodes closer to the input is kept: an unchanged (white-tinted) map then re-encodes almost exactly.
struct Block16 {
    DirectX::XMFLOAT4 texel[16];
};

Block16 decoded(void (*decode)(DirectX::XMVECTOR*, const u8*) noexcept, const u8* block) {
    DirectX::XMVECTOR v[16];
    decode(v, block);
    Block16 out;
    for (int i = 0; i < 16; ++i) DirectX::XMStoreFloat4(&out.texel[i], v[i]);
    return out;
}

f32 colour_error(const Block16& got, const Block16& want, bool alpha_1bit) {
    f32 error = 0;
    for (int i = 0; i < 16; ++i) {
        const DirectX::XMFLOAT4 &g = got.texel[i], &w = want.texel[i];
        const bool transparent = alpha_1bit && w.w < 0.5f;
        if (alpha_1bit && (g.w < 0.5f) != transparent) error += 16.0f;   // a changed mask always loses
        if (!transparent) error += (g.x - w.x) * (g.x - w.x) + (g.y - w.y) * (g.y - w.y) + (g.z - w.z) * (g.z - w.z);
    }
    return error;
}

f32 alpha_error(const Block16& got, const Block16& want) {
    f32 error = 0;
    for (int i = 0; i < 16; ++i) error += (got.texel[i].w - want.texel[i].w) * (got.texel[i].w - want.texel[i].w);
    return error;
}

u16 to_565(const DirectX::XMFLOAT4& c) {
    const auto q = [](f32 v, int top) { return u16(std::lround(std::clamp(v, 0.0f, 1.0f) * f32(top))); };
    return u16(q(c.x, 31) << 11 | q(c.y, 63) << 5 | q(c.z, 31));
}

DirectX::XMFLOAT4 from_565(u16 v) {
    return {f32((v >> 11) & 31) / 31.0f, f32((v >> 5) & 63) / 63.0f, f32(v & 31) / 31.0f, 1.0f};
}

// A BC1-layout colour half for endpoints (c0, c1): each texel takes its nearest palette entry, and transparent
// texels take index 3 of the 3-colour palette.
void colour_half(u16 c0, u16 c1, bool three, const Block16& want, bool alpha_1bit, u8 out[8]) {
    const DirectX::XMFLOAT4 e0 = from_565(c0), e1 = from_565(c1);
    DirectX::XMFLOAT4 palette[4] = {e0, e1, {}, {}};
    for (int k = 2; k < 4; ++k) {
        const f32 t = three ? 0.5f : f32(k - 1) / 3.0f;
        palette[k] = {e0.x + (e1.x - e0.x) * t, e0.y + (e1.y - e0.y) * t, e0.z + (e1.z - e0.z) * t, 1.0f};
    }
    u32 indices = 0;
    for (int i = 0; i < 16; ++i) {
        const DirectX::XMFLOAT4& w = want.texel[i];
        u32 best = 3;
        if (!(alpha_1bit && w.w < 0.5f)) {
            f32 best_d = 1e30f;
            for (u32 k = 0; k < (three ? 3u : 4u); ++k) {
                const DirectX::XMFLOAT4& p = palette[k];
                const f32 d = (p.x - w.x) * (p.x - w.x) + (p.y - w.y) * (p.y - w.y) + (p.z - w.z) * (p.z - w.z);
                if (d < best_d) best_d = d, best = k;
            }
        }
        indices |= best << (2 * i);
    }
    std::memcpy(out, &c0, 2);
    std::memcpy(out + 2, &c1, 2);
    std::memcpy(out + 4, &indices, 4);
}

// Endpoints recovered from the block's two most distant opaque texels: each is tried at every palette position
// of each mode, and the endpoints that put both there are solved for. A block decoded from BC1 holds its texels
// on such a palette, so one of these reproduces it even when no texel sits on an endpoint. `bc1` allows the
// 3-colour mode, which BC1 selects by endpoint order; BC3's colour half is always 4-colour.
template <class Consider>
void recovered_colour_halves(const Block16& want, bool alpha_1bit, bool bc1, const Consider& consider) {
    int a = -1, b = -1;
    f32 widest = -1;
    bool any_transparent = false;
    for (int i = 0; i < 16; ++i) {
        if (alpha_1bit && want.texel[i].w < 0.5f) {
            any_transparent = true;
            continue;
        }
        for (int j = i; j < 16; ++j) {
            if (alpha_1bit && want.texel[j].w < 0.5f) continue;
            const DirectX::XMFLOAT4 &p = want.texel[i], &q = want.texel[j];
            const f32 d = (p.x - q.x) * (p.x - q.x) + (p.y - q.y) * (p.y - q.y) + (p.z - q.z) * (p.z - q.z);
            if (d > widest) widest = d, a = i, b = j;
        }
    }
    if (a < 0) return;
    if (widest == 0) {   // one colour: fit it at the palette's interpolated entry, channel by channel
        const DirectX::XMFLOAT4& v = want.texel[a];
        for (const bool three : {false, true}) {
            if (three ? !bc1 : any_transparent) continue;
            const f32 t = three ? 0.5f : 1.0f / 3.0f;
            int ends[3][2] = {};
            const f32 channel[3] = {v.x, v.y, v.z};
            for (int c = 0; c < 3; ++c) {
                const int top = c == 1 ? 63 : 31;
                f32 best = 1e30f;
                for (int e0 = 0; e0 <= top; ++e0) {
                    for (int e1 = 0; e1 <= top; ++e1) {
                        const f32 error = std::abs((f32(e0) + t * f32(e1 - e0)) / f32(top) - channel[c]);
                        if (error < best) best = error, ends[c][0] = e0, ends[c][1] = e1;
                    }
                }
            }
            u16 c0 = u16(ends[0][0] << 11 | ends[1][0] << 5 | ends[2][0]), c1 = u16(ends[0][1] << 11 | ends[1][1] << 5 | ends[2][1]);
            if (three ? c0 > c1 : c0 < c1) std::swap(c0, c1);
            if (!three && c0 == c1 && bc1) continue;
            u8 half[8];
            colour_half(c0, c1, three, want, alpha_1bit, half);
            consider(half);
        }
    }
    const DirectX::XMFLOAT4 &pa = want.texel[a], &pb = want.texel[b];
    static constexpr f32 kFour[] = {0.0f, 1.0f / 3.0f, 2.0f / 3.0f, 1.0f};
    static constexpr f32 kThree[] = {0.0f, 0.5f, 1.0f};
    for (const bool three : {false, true}) {
        if (three ? !bc1 : any_transparent) continue;
        const std::span<const f32> positions = three ? std::span<const f32>(kThree) : std::span<const f32>(kFour);
        for (const f32 ta : positions) {
            for (const f32 tb : positions) {
                if (ta == tb && (ta != 0.0f || a != b)) continue;
                // texel = e0 + t * (e1 - e0) at both texels; a uniform block solves to e0 = e1 = its colour.
                const auto solve = [&](f32 va, f32 vb, f32& e0, f32& e1) {
                    const f32 span = ta == tb ? 0.0f : (va - vb) / (ta - tb);
                    e0 = va - ta * span, e1 = e0 + span;
                };
                DirectX::XMFLOAT4 e0{0, 0, 0, 1}, e1{0, 0, 0, 1};
                solve(pa.x, pb.x, e0.x, e1.x);
                solve(pa.y, pb.y, e0.y, e1.y);
                solve(pa.z, pb.z, e0.z, e1.z);
                u16 c0 = to_565(e0), c1 = to_565(e1);
                if (three ? c0 > c1 : c0 < c1) std::swap(c0, c1);
                if (!three && c0 == c1 && bc1) continue;   // equal endpoints decode as 3-colour in BC1
                u8 half[8];
                colour_half(c0, c1, three, want, alpha_1bit, half);
                consider(half);
            }
        }
    }
}

// The alpha analogue for BC3's BC4-layout half, in both modes: 8-value, and 6-value whose palette also holds 0
// and 255 (texels at those take them, so its extremes are taken over the other texels). Each solved endpoint
// pair is also tried at +-1 to absorb the decoder's rounding. Stops once a candidate reproduces the block.
template <class Consider>
void recovered_alpha_halves(const Block16& want, const Consider& consider) {
    u8 a[16];
    for (int i = 0; i < 16; ++i) a[i] = u8(std::lround(std::clamp(want.texel[i].w, 0.0f, 1.0f) * 255.0f));
    for (const bool six : {false, true}) {
        int lo = 256, hi = -1;
        for (const u8 v : a)
            if (!six || (v != 0 && v != 255)) lo = std::min<int>(lo, v), hi = std::max<int>(hi, v);
        if (hi < 0) continue;
        const int steps = six ? 5 : 7;
        for (int ka = 0; ka <= steps; ++ka) {
            for (int kb = 0; kb <= steps; ++kb) {
                if (ka == kb && lo != hi) continue;
                const f32 ta = f32(ka) / f32(steps), tb = f32(kb) / f32(steps);
                const f32 span = ka == kb ? 0.0f : f32(hi - lo) / (ta - tb);
                const f32 e0 = f32(hi) - ta * span, e1 = e0 + span;
                for (int d0 = -1; d0 <= 1; ++d0) {
                    for (int d1 = -1; d1 <= 1; ++d1) {
                        const int a0 = std::clamp(int(std::lround(e0)) + d0, 0, 255);
                        const int a1 = std::clamp(int(std::lround(e1)) + d1, 0, 255);
                        if (six ? a0 > a1 : a0 <= a1) continue;
                        int p[8];
                        bc4_decoded_palette(a0, a1, p);
                        u64 bits = 0;
                        int error = 0;
                        for (int i = 0; i < 16; ++i) {
                            int index = 0;
                            for (int k = 1; k < 8; ++k)
                                if (std::abs(a[i] - p[k]) < std::abs(a[i] - p[index])) index = k;
                            error += std::abs(a[i] - p[index]);
                            bits |= u64(index) << (3 * i);
                        }
                        u8 half[8] = {u8(a0), u8(a1)};
                        for (int byte = 0; byte < 6; ++byte) half[2 + byte] = u8(bits >> (8 * byte));
                        consider(half);
                        if (error == 0) return;
                    }
                }
            }
        }
    }
}

Block16 wanted(const DirectX::XMVECTOR texels[16]) {
    Block16 w;
    for (int i = 0; i < 16; ++i) DirectX::XMStoreFloat4(&w.texel[i], texels[i]);
    return w;
}

void refine_bc1(u8 block[8], const DirectX::XMVECTOR texels[16], bool alpha_1bit) {
    const Block16 want = wanted(texels);
    f32 best = colour_error(decoded(DirectX::D3DXDecodeBC1, block), want, alpha_1bit);
    recovered_colour_halves(want, alpha_1bit, true, [&](const u8* half) {
        if (best == 0) return;
        const f32 error = colour_error(decoded(DirectX::D3DXDecodeBC1, half), want, alpha_1bit);
        if (error < best) best = error, std::memcpy(block, half, 8);
    });
}

void refine_bc3(u8 block[16], const DirectX::XMVECTOR texels[16]) {
    const Block16 want = wanted(texels);
    const Block16 theirs = decoded(DirectX::D3DXDecodeBC3, block);
    f32 best_alpha = alpha_error(theirs, want), best_colour = colour_error(theirs, want, false);
    u8 trial[16];
    std::memcpy(trial, block, 16);
    recovered_alpha_halves(want, [&](const u8* half) {
        if (best_alpha == 0) return;
        std::memcpy(trial, half, 8);
        const f32 error = alpha_error(decoded(DirectX::D3DXDecodeBC3, trial), want);
        if (error < best_alpha) best_alpha = error, std::memcpy(block, half, 8);
    });
    std::memcpy(trial, block, 8);
    recovered_colour_halves(want, false, false, [&](const u8* half) {
        if (best_colour == 0) return;
        std::memcpy(trial + 8, half, 8);
        const f32 error = colour_error(decoded(DirectX::D3DXDecodeBC3, trial), want, false);
        if (error < best_colour) best_colour = error, std::memcpy(block + 8, half, 8);
    });
}

template <class EncodeBlock>
Status encode_rgba8(std::span<const u8> rgba8, u32 width, u32 height, u32 block_bytes, const char* format,
                    std::vector<u8>& out, const EncodeBlock& encode_block) {
    if (Status s = check_surface(rgba8.size(), 4, width, height, format); !s.ok()) return s;
    const u32 bw = width / 4;
    out.assign(std::size_t(bw) * (height / 4) * block_bytes, 0);
    for_each_block_row(height / 4, [&](u32 by) {
        DirectX::XMVECTOR texels[16];
        for (u32 bx = 0; bx < bw; ++bx) encode_block(&out[(std::size_t(by) * bw + bx) * block_bytes], texels, bx, by);
    });
    return {};
}

// BC7 mode 6: one subset, RGBA endpoints of 7 bits plus a p-bit each, 4-bit indices. It fits a block whose alpha
// varies with its colour, the case DirectXTex's mode search misses (our notes MAT-P7M-BC7).
constexpr i32 kBc7Weights4[16] = {0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64};
// A block that already decodes within this summed squared error (0..255 per channel) is not re-fitted.
constexpr u32 kBc7RefitAbove = 16;

using Texels8 = std::array<std::array<i32, 4>, 16>;
using Endpoint = std::array<i32, 4>;

u32 bc7_error(const u8* block, const Texels8& px) {
    DirectX::XMVECTOR decoded[16];
    DirectX::D3DXDecodeBC7(decoded, block);
    u32 error = 0;
    for (u32 i = 0; i < 16; ++i) {
        DirectX::XMFLOAT4 v;
        DirectX::XMStoreFloat4(&v, decoded[i]);
        const f32 c[4] = {v.x, v.y, v.z, v.w};
        for (u32 k = 0; k < 4; ++k) {
            const i32 d = i32(std::lround(std::clamp(c[k], 0.0f, 1.0f) * 255.0f)) - px[i][k];
            error += u32(d * d);
        }
    }
    return error;
}

Endpoint quantise_mode6(const std::array<f32, 4>& v, i32 p) {
    Endpoint e{};
    for (u32 k = 0; k < 4; ++k) e[k] = std::clamp(i32(std::lround((v[k] - f32(p)) * 0.5f)), 0, 127) * 2 + p;
    return e;
}

u32 assign_mode6(const Endpoint& a, const Endpoint& b, const Texels8& px, std::array<u8, 16>& index) {
    i32 palette[16][4];
    for (u32 j = 0; j < 16; ++j)
        for (u32 k = 0; k < 4; ++k) palette[j][k] = ((64 - kBc7Weights4[j]) * a[k] + kBc7Weights4[j] * b[k] + 32) >> 6;
    u32 total = 0;
    for (u32 i = 0; i < 16; ++i) {
        u32 best = UINT_MAX;
        for (u32 j = 0; j < 16; ++j) {
            u32 e = 0;
            for (u32 k = 0; k < 4; ++k) {
                const i32 d = palette[j][k] - px[i][k];
                e += u32(d * d);
            }
            if (e < best) best = e, index[i] = u8(j);
        }
        total += best;
    }
    return total;
}

void put_bits(u8* block, u32& pos, u32 value, u32 bits) {
    for (u32 b = 0; b < bits; ++b, ++pos)
        if ((value >> b) & 1u) block[pos >> 3] |= u8(1u << (pos & 7));
}

// Endpoints from the principal axis, then alternating index assignment and a least-squares endpoint solve.
void encode_mode6(const Texels8& px, u8* block) {
    std::array<f32, 4> mean{};
    for (const auto& t : px)
        for (u32 k = 0; k < 4; ++k) mean[k] += f32(t[k]) / 16.0f;
    f32 cov[4][4]{};
    for (const auto& t : px)
        for (u32 r = 0; r < 4; ++r)
            for (u32 c = 0; c < 4; ++c) cov[r][c] += (f32(t[r]) - mean[r]) * (f32(t[c]) - mean[c]);
    std::array<f32, 4> axis{1, 1, 1, 1};
    for (int it = 0; it < 8; ++it) {
        std::array<f32, 4> next{};
        for (u32 r = 0; r < 4; ++r)
            for (u32 c = 0; c < 4; ++c) next[r] += cov[r][c] * axis[c];
        const f32 norm = std::sqrt(next[0] * next[0] + next[1] * next[1] + next[2] * next[2] + next[3] * next[3]);
        if (norm < 1e-6f) break;
        for (u32 k = 0; k < 4; ++k) axis[k] = next[k] / norm;
    }
    f32 lo = 0, hi = 0;
    for (const auto& t : px) {
        f32 d = 0;
        for (u32 k = 0; k < 4; ++k) d += (f32(t[k]) - mean[k]) * axis[k];
        lo = std::min(lo, d), hi = std::max(hi, d);
    }
    std::array<f32, 4> e0, e1;
    for (u32 k = 0; k < 4; ++k) e0[k] = mean[k] + axis[k] * lo, e1[k] = mean[k] + axis[k] * hi;

    Endpoint best_a{}, best_b{};
    std::array<u8, 16> best_index{};
    i32 best_p0 = 0, best_p1 = 0;
    u32 best_error = UINT_MAX;
    for (int it = 0; it < 3; ++it) {
        std::array<u8, 16> pass_index{};
        u32 pass_error = UINT_MAX;
        for (i32 p0 = 0; p0 < 2; ++p0) {
            for (i32 p1 = 0; p1 < 2; ++p1) {
                const Endpoint a = quantise_mode6(e0, p0), b = quantise_mode6(e1, p1);
                std::array<u8, 16> index{};
                const u32 e = assign_mode6(a, b, px, index);
                if (e < pass_error) pass_error = e, pass_index = index;
                if (e < best_error) best_error = e, best_a = a, best_b = b, best_p0 = p0, best_p1 = p1, best_index = index;
            }
        }
        f32 aa = 0, ab = 0, bb = 0;
        std::array<f32, 4> ax{}, bx{};
        for (u32 i = 0; i < 16; ++i) {
            const f32 w = f32(kBc7Weights4[pass_index[i]]) / 64.0f, v = 1.0f - w;
            aa += v * v, ab += v * w, bb += w * w;
            for (u32 k = 0; k < 4; ++k) ax[k] += v * f32(px[i][k]), bx[k] += w * f32(px[i][k]);
        }
        const f32 det = aa * bb - ab * ab;
        if (std::abs(det) < 1e-6f) break;
        for (u32 k = 0; k < 4; ++k) {
            e0[k] = std::clamp((ax[k] * bb - bx[k] * ab) / det, 0.0f, 255.0f);
            e1[k] = std::clamp((bx[k] * aa - ax[k] * ab) / det, 0.0f, 255.0f);
        }
    }
    // Pixel 0's index is stored without its top bit, so it must be below 8: swap the endpoints when it is not.
    if (best_index[0] >= 8) {
        std::swap(best_a, best_b);
        std::swap(best_p0, best_p1);
        for (u8& i : best_index) i = u8(15 - i);
    }
    std::memset(block, 0, 16);
    u32 pos = 0;
    put_bits(block, pos, 1u << 6, 7);
    for (u32 k = 0; k < 4; ++k) {
        put_bits(block, pos, u32(best_a[k]) >> 1, 7);
        put_bits(block, pos, u32(best_b[k]) >> 1, 7);
    }
    put_bits(block, pos, u32(best_p0), 1);
    put_bits(block, pos, u32(best_p1), 1);
    put_bits(block, pos, best_index[0], 3);
    for (u32 i = 1; i < 16; ++i) put_bits(block, pos, best_index[i], 4);
}

// Modes 4 and 5 code colour and alpha on separate lines with separate indices, so a block whose alpha does not
// follow its colour (white and black texels, each at many opacities) fits; rotation swaps alpha with one colour
// channel to give that channel the separate line instead.
constexpr i32 kBc7Weights2[4] = {0, 21, 43, 64};
constexpr i32 kBc7Weights3[8] = {0, 9, 18, 27, 37, 46, 55, 64};

i32 expand_bits(i32 q, u32 bits) { return (q << (8 - bits)) | (q >> (2 * bits - 8)); }

// Endpoints (expanded to 8 bits) and indices for `dims` channels of the block, fitted on one line.
struct LineFit {
    std::array<i32, 3> q0{}, q1{};   // quantised endpoints
    std::array<u8, 16> index{};
};

template <u32 Dims>
LineFit fit_line(const std::array<std::array<f32, Dims>, 16>& px, u32 bits, const i32* weights, u32 levels) {
    std::array<f32, Dims> mean{};
    for (const auto& t : px)
        for (u32 k = 0; k < Dims; ++k) mean[k] += t[k] / 16.0f;
    std::array<f32, Dims> axis;
    axis.fill(1.0f);
    if constexpr (Dims > 1) {
        f32 cov[Dims][Dims]{};
        for (const auto& t : px)
            for (u32 r = 0; r < Dims; ++r)
                for (u32 c = 0; c < Dims; ++c) cov[r][c] += (t[r] - mean[r]) * (t[c] - mean[c]);
        for (int it = 0; it < 8; ++it) {
            std::array<f32, Dims> next{};
            f32 norm = 0;
            for (u32 r = 0; r < Dims; ++r) {
                for (u32 c = 0; c < Dims; ++c) next[r] += cov[r][c] * axis[c];
                norm += next[r] * next[r];
            }
            if (norm < 1e-12f) break;
            for (u32 k = 0; k < Dims; ++k) axis[k] = next[k] / std::sqrt(norm);
        }
    }
    f32 lo = 0, hi = 0;
    for (const auto& t : px) {
        f32 d = 0;
        for (u32 k = 0; k < Dims; ++k) d += (t[k] - mean[k]) * axis[k];
        lo = std::min(lo, d), hi = std::max(hi, d);
    }
    std::array<f32, Dims> e0, e1;
    for (u32 k = 0; k < Dims; ++k) e0[k] = mean[k] + axis[k] * lo, e1[k] = mean[k] + axis[k] * hi;
    const i32 top = (1 << bits) - 1;
    LineFit best;
    f32 best_error = 1e30f;
    for (int it = 0; it < 3; ++it) {
        LineFit fit;
        i32 a[Dims], b[Dims];
        for (u32 k = 0; k < Dims; ++k) {
            fit.q0[k] = std::clamp(i32(std::lround(e0[k] * top / 255.0f)), 0, top);
            fit.q1[k] = std::clamp(i32(std::lround(e1[k] * top / 255.0f)), 0, top);
            a[k] = expand_bits(fit.q0[k], bits), b[k] = expand_bits(fit.q1[k], bits);
        }
        f32 error = 0;
        for (u32 i = 0; i < 16; ++i) {
            f32 nearest = 1e30f;
            for (u32 j = 0; j < levels; ++j) {
                f32 e = 0;
                for (u32 k = 0; k < Dims; ++k) {
                    const f32 d = f32(((64 - weights[j]) * a[k] + weights[j] * b[k] + 32) >> 6) - px[i][k];
                    e += d * d;
                }
                if (e < nearest) nearest = e, fit.index[i] = u8(j);
            }
            error += nearest;
        }
        if (error < best_error) best_error = error, best = fit;
        f32 aa = 0, ab = 0, bb = 0;
        std::array<f32, Dims> ax{}, bx{};
        for (u32 i = 0; i < 16; ++i) {
            const f32 w = f32(weights[fit.index[i]]) / 64.0f, v = 1.0f - w;
            aa += v * v, ab += v * w, bb += w * w;
            for (u32 k = 0; k < Dims; ++k) ax[k] += v * px[i][k], bx[k] += w * px[i][k];
        }
        const f32 det = aa * bb - ab * ab;
        if (std::abs(det) < 1e-6f) break;
        for (u32 k = 0; k < Dims; ++k) {
            e0[k] = std::clamp((ax[k] * bb - bx[k] * ab) / det, 0.0f, 255.0f);
            e1[k] = std::clamp((bx[k] * aa - ax[k] * ab) / det, 0.0f, 255.0f);
        }
    }
    // Pixel 0's index is stored without its top bit: swap the endpoints when it is set.
    if (best.index[0] >= levels / 2) {
        std::swap(best.q0, best.q1);
        for (u8& i : best.index) i = u8(levels - 1 - i);
    }
    return best;
}

// Mode 4 (index_mode 0: colour 2-bit, alpha 3-bit; 1: the reverse) or mode 5, with `rotation` 0..3.
void encode_separate_alpha(const Texels8& px, u32 mode, u32 rotation, u32 index_mode, u8* block) {
    std::array<std::array<f32, 3>, 16> colour;
    std::array<std::array<f32, 1>, 16> alpha;
    for (u32 i = 0; i < 16; ++i) {
        std::array<i32, 4> t = px[i];
        if (rotation != 0) std::swap(t[rotation - 1], t[3]);
        colour[i] = {f32(t[0]), f32(t[1]), f32(t[2])};
        alpha[i] = {f32(t[3])};
    }
    const bool m4 = mode == 4;
    const u32 colour_bits = m4 ? 5 : 7, alpha_bits = m4 ? 6 : 8;
    const bool colour_3bit = m4 && index_mode == 1, alpha_3bit = m4 && index_mode == 0;
    const LineFit c = fit_line<3>(colour, colour_bits, colour_3bit ? kBc7Weights3 : kBc7Weights2, colour_3bit ? 8 : 4);
    const LineFit a = fit_line<1>(alpha, alpha_bits, alpha_3bit ? kBc7Weights3 : kBc7Weights2, alpha_3bit ? 8 : 4);
    std::memset(block, 0, 16);
    u32 pos = 0;
    put_bits(block, pos, 1u << mode, mode + 1);
    put_bits(block, pos, rotation, 2);
    if (m4) put_bits(block, pos, index_mode, 1);
    for (u32 k = 0; k < 3; ++k) {
        put_bits(block, pos, u32(c.q0[k]), colour_bits);
        put_bits(block, pos, u32(c.q1[k]), colour_bits);
    }
    put_bits(block, pos, u32(a.q0[0]), alpha_bits);
    put_bits(block, pos, u32(a.q1[0]), alpha_bits);
    // The 2-bit index set comes first, then the 3-bit one (mode 4); mode 5 stores colour, then alpha.
    const LineFit& first = m4 && index_mode == 1 ? a : c;
    const LineFit& second = m4 && index_mode == 1 ? c : a;
    const u32 first_bits = 2, second_bits = m4 ? 3 : 2;
    put_bits(block, pos, first.index[0], first_bits - 1);
    for (u32 i = 1; i < 16; ++i) put_bits(block, pos, first.index[i], first_bits);
    put_bits(block, pos, second.index[0], second_bits - 1);
    for (u32 i = 1; i < 16; ++i) put_bits(block, pos, second.index[i], second_bits);
}

Texels8 load_texels8(std::span<const u8> rgba8, u32 width, u32 bx, u32 by) {
    Texels8 px;
    for (u32 i = 0; i < 16; ++i) {
        const u8* t = &rgba8[((std::size_t(by) * 4 + i / 4) * width + bx * 4 + i % 4) * 4];
        for (u32 k = 0; k < 4; ++k) px[i][k] = t[k];
    }
    return px;
}

#include "bc7_partitions.inc"

// A two-subset BC7 mode: `bits` per endpoint channel before the p-bit, which mode 1 shares between a subset's
// two endpoints. Modes 1 and 3 carry no alpha (it decodes as 255).
struct TwoSubsetMode {
    u32  mode, channels, bits;
    bool shared_pbit;
    u32  index_bits;
};
constexpr TwoSubsetMode kBc7Mode1{1, 3, 6, true, 3}, kBc7Mode3{3, 3, 7, false, 2}, kBc7Mode7{7, 4, 5, false, 2};

const i32* bc7_weights(u32 index_bits) {
    return index_bits == 2 ? kBc7Weights2 : index_bits == 3 ? kBc7Weights3 : kBc7Weights4;
}

struct SubsetFit {
    Endpoint q0{}, q1{};   // stored endpoint values, without the p-bit
    i32      p0 = 0, p1 = 0;
    u32      error = UINT_MAX;
};

// The principal axis of `members`' texels over the first `channels` channels, and their mean.
void principal_axis(const Texels8& px, u16 members, u32 channels, std::array<f32, 4>& mean, std::array<f32, 4>& axis,
                    f32& variance, f32& along) {
    mean = {};
    const u32 n = u32(std::popcount(members));
    for (u32 i = 0; i < 16; ++i)
        if ((members >> i) & 1u)
            for (u32 k = 0; k < channels; ++k) mean[k] += f32(px[i][k]);
    for (u32 k = 0; k < channels; ++k) mean[k] /= f32(n);
    f32 cov[4][4]{};
    for (u32 i = 0; i < 16; ++i) {
        if (!((members >> i) & 1u)) continue;
        f32 d[4];
        for (u32 k = 0; k < channels; ++k) d[k] = f32(px[i][k]) - mean[k];
        for (u32 r = 0; r < channels; ++r)
            for (u32 c = r; c < channels; ++c) cov[r][c] += d[r] * d[c];
    }
    for (u32 r = 0; r < channels; ++r)
        for (u32 c = 0; c < r; ++c) cov[r][c] = cov[c][r];
    // Start on the widest channel's column: never orthogonal to the principal axis when anything varies.
    u32 widest = 0;
    variance = 0;
    for (u32 k = 0; k < channels; ++k) {
        variance += cov[k][k];
        if (cov[k][k] > cov[widest][widest]) widest = k;
    }
    axis = {};
    for (u32 k = 0; k < channels; ++k) axis[k] = cov[k][widest];
    along = 0;
    for (int it = 0; it < 4; ++it) {
        f32 norm = 0;
        for (u32 k = 0; k < channels; ++k) norm += axis[k] * axis[k];
        if (norm < 1e-12f) {
            axis = {1, 0, 0, 0};
            return;
        }
        norm = std::sqrt(norm);
        for (u32 k = 0; k < channels; ++k) axis[k] /= norm;
        std::array<f32, 4> next{};
        for (u32 r = 0; r < channels; ++r)
            for (u32 c = 0; c < channels; ++c) next[r] += cov[r][c] * axis[c];
        along = 0;
        for (u32 k = 0; k < channels; ++k) along += next[k] * axis[k];
        axis = next;
    }
    f32 norm = 0;
    for (u32 k = 0; k < channels; ++k) norm += axis[k] * axis[k];
    norm = std::sqrt(std::max(norm, 1e-12f));
    for (u32 k = 0; k < channels; ++k) axis[k] /= norm;
}

// One subset's endpoints and p-bits, from the principal axis and two least-squares passes; `index` receives the
// members' palette indices.
SubsetFit fit_subset(const Texels8& px, u16 members, const TwoSubsetMode& m, std::array<u8, 16>& index) {
    const u32  levels = 1u << m.index_bits, ch = m.channels;
    const i32* weights = bc7_weights(m.index_bits);
    std::array<f32, 4> mean, axis;
    f32 variance = 0, along = 0;
    principal_axis(px, members, ch, mean, axis, variance, along);
    f32 lo = 0, hi = 0;
    for (u32 i = 0; i < 16; ++i) {
        if (!((members >> i) & 1u)) continue;
        f32 d = 0;
        for (u32 k = 0; k < ch; ++k) d += (f32(px[i][k]) - mean[k]) * axis[k];
        lo = std::min(lo, d), hi = std::max(hi, d);
    }
    std::array<f32, 4> e0{}, e1{};
    for (u32 k = 0; k < ch; ++k) e0[k] = mean[k] + axis[k] * lo, e1[k] = mean[k] + axis[k] * hi;

    const u32 full_bits = m.bits + 1;
    const f32 full_top = f32((1 << full_bits) - 1);
    const i32 top = (1 << m.bits) - 1;
    const auto quantise = [&](f32 v, i32 p) { return std::clamp(i32(std::lround((v * full_top / 255.0f - f32(p)) * 0.5f)), 0, top); };
    SubsetFit best;
    std::array<u8, 16> best_index{};
    for (int pass = 0; pass < 2; ++pass) {
        std::array<u8, 16> pass_index{};
        u32 pass_error = UINT_MAX;
        for (u32 combo = 0; combo < (m.shared_pbit ? 2u : 4u); ++combo) {
            SubsetFit fit;
            fit.p0 = i32(combo & 1u);
            fit.p1 = m.shared_pbit ? fit.p0 : i32(combo >> 1);
            i32 palette[16][4];
            {
                i32 a[4], b[4];
                for (u32 k = 0; k < ch; ++k) {
                    fit.q0[k] = quantise(e0[k], fit.p0), fit.q1[k] = quantise(e1[k], fit.p1);
                    a[k] = expand_bits((fit.q0[k] << 1) | fit.p0, full_bits), b[k] = expand_bits((fit.q1[k] << 1) | fit.p1, full_bits);
                }
                for (u32 j = 0; j < levels; ++j)
                    for (u32 k = 0; k < ch; ++k) palette[j][k] = ((64 - weights[j]) * a[k] + weights[j] * b[k] + 32) >> 6;
            }
            std::array<u8, 16> trial{};
            u32 total = 0;
            for (u32 i = 0; i < 16; ++i) {
                if (!((members >> i) & 1u)) continue;
                u32 nearest = UINT_MAX;
                for (u32 j = 0; j < levels; ++j) {
                    u32 e = 0;
                    for (u32 k = 0; k < ch; ++k) {
                        const i32 d = palette[j][k] - px[i][k];
                        e += u32(d * d);
                    }
                    if (e < nearest) nearest = e, trial[i] = u8(j);
                }
                total += nearest;
            }
            fit.error = total;
            if (total < pass_error) pass_error = total, pass_index = trial;
            if (total < best.error) best = fit, best_index = trial;
        }
        f32 aa = 0, ab = 0, bb = 0;
        std::array<f32, 4> ax{}, bx{};
        for (u32 i = 0; i < 16; ++i) {
            if (!((members >> i) & 1u)) continue;
            const f32 w = f32(weights[pass_index[i]]) / 64.0f, v = 1.0f - w;
            aa += v * v, ab += v * w, bb += w * w;
            for (u32 k = 0; k < ch; ++k) ax[k] += v * f32(px[i][k]), bx[k] += w * f32(px[i][k]);
        }
        const f32 det = aa * bb - ab * ab;
        if (std::abs(det) < 1e-6f) break;
        for (u32 k = 0; k < ch; ++k) {
            e0[k] = std::clamp((ax[k] * bb - bx[k] * ab) / det, 0.0f, 255.0f);
            e1[k] = std::clamp((bx[k] * aa - ax[k] * ab) / det, 0.0f, 255.0f);
        }
    }
    for (u32 i = 0; i < 16; ++i)
        if ((members >> i) & 1u) index[i] = best_index[i];
    return best;
}

void encode_two_subset(const Texels8& px, const TwoSubsetMode& m, u32 partition, u8* block) {
    const u16 in_second = kBc7Partition2[partition];
    const u16 members[2] = {u16(~in_second), in_second};
    const u32 anchor[2] = {0, kBc7Anchor2[partition]};
    const u32 levels = 1u << m.index_bits;
    std::array<u8, 16> index{};
    SubsetFit fit[2] = {fit_subset(px, members[0], m, index), fit_subset(px, members[1], m, index)};
    // Each subset's anchor index is stored without its top bit: swap that subset's endpoints when it is set.
    for (u32 s = 0; s < 2; ++s) {
        if (index[anchor[s]] < levels / 2) continue;
        std::swap(fit[s].q0, fit[s].q1);
        std::swap(fit[s].p0, fit[s].p1);
        for (u32 i = 0; i < 16; ++i)
            if ((members[s] >> i) & 1u) index[i] = u8(levels - 1 - index[i]);
    }
    std::memset(block, 0, 16);
    u32 pos = 0;
    put_bits(block, pos, 1u << m.mode, m.mode + 1);
    put_bits(block, pos, partition, 6);
    for (u32 k = 0; k < m.channels; ++k)
        for (u32 s = 0; s < 2; ++s) {
            put_bits(block, pos, u32(fit[s].q0[k]), m.bits);
            put_bits(block, pos, u32(fit[s].q1[k]), m.bits);
        }
    for (u32 s = 0; s < 2; ++s) {
        put_bits(block, pos, u32(fit[s].p0), 1);
        if (!m.shared_pbit) put_bits(block, pos, u32(fit[s].p1), 1);
    }
    for (u32 i = 0; i < 16; ++i) put_bits(block, pos, index[i], m.index_bits - (i == anchor[0] || i == anchor[1] ? 1 : 0));
}

// The `count` partitions whose two subsets lie closest to a line each (least variance off the principal axes),
// best first.
void rank_partitions(const Texels8& px, u32 channels, u32 count, u32* ranked) {
    f32 residual[64];
    u32 filled = 0;
    for (u32 p = 0; p < 64; ++p) {
        f32 r = 0;
        for (const u16 members : {u16(~kBc7Partition2[p]), kBc7Partition2[p]}) {
            std::array<f32, 4> mean, axis;
            f32 variance = 0, along = 0;
            principal_axis(px, members, channels, mean, axis, variance, along);
            r += std::max(0.0f, variance - along);
        }
        u32 at = filled;
        while (at > 0 && residual[at - 1] > r) {
            if (at < count) residual[at] = residual[at - 1], ranked[at] = ranked[at - 1];
            --at;
        }
        if (at < count) residual[at] = r, ranked[at] = p;
        filled = std::min(filled + 1, count);
    }
}

// A block whose mode-6 fit decodes within this summed squared error is kept as it is: refine_bc7's threshold.
// At 48 an alpha-varying stock map lost 2 dB of colour and 12 dB of alpha.
constexpr u32 kBc7GoodEnough = kBc7RefitAbove;
// Alpha blocks get more partitions: mode 7's 5-bit endpoints need a closer partition than modes 1 and 3.
constexpr u32 kBc7MaxPartitionTries = 16;

// The fast BC7 search (TEXPERF_1107): mode 6; then, for a block it leaves visibly off, modes 4 and 5 when alpha
// varies, and the two-subset modes (1 and 3 opaque, 7 with alpha) on the partitions that fit lines best. Each
// candidate is judged on its decoded bytes. Tens of microseconds a block where D3DXEncodeBC7 takes ~4 ms.
void encode_bc7_fast(const Texels8& px, BcQuality quality, u8* block) {
    encode_mode6(px, block);
    u32 best = bc7_error(block, px);
    if (best <= kBc7GoodEnough) return;
    bool opaque = true;
    for (const auto& t : px) opaque = opaque && t[3] == 255;
    u8 candidate[16];
    const auto consider = [&] {
        if (const u32 e = bc7_error(candidate, px); e < best) best = e, std::memcpy(block, candidate, 16);
    };
    if (!opaque) {
        for (u32 rotation = 0; rotation < (quality == BcQuality::Quick ? 1u : 4u); ++rotation) {
            encode_separate_alpha(px, 5, rotation, 0, candidate);
            consider();
            for (u32 index_mode = 0; index_mode < 2; ++index_mode) {
                encode_separate_alpha(px, 4, rotation, index_mode, candidate);
                consider();
            }
        }
    }
    if (quality == BcQuality::Quick) return;
    const u32 tries = opaque ? (quality == BcQuality::Normal ? 6 : 2) : (quality == BcQuality::Normal ? kBc7MaxPartitionTries : 8);
    u32 ranked[kBc7MaxPartitionTries];
    rank_partitions(px, opaque ? 3 : 4, tries, ranked);
    for (u32 t = 0; t < tries; ++t) {
        if (opaque) {
            encode_two_subset(px, kBc7Mode1, ranked[t], candidate);
            consider();
            encode_two_subset(px, kBc7Mode3, ranked[t], candidate);
            consider();
        } else {
            encode_two_subset(px, kBc7Mode7, ranked[t], candidate);
            consider();
        }
    }
}

bool refine_bc7_block(std::span<const u8> rgba8, u32 width, u32 bx, u32 by, u8* block) {
    const Texels8 px = load_texels8(rgba8, width, bx, by);
    // An opaque block is left to the encoder's own mode search: re-fitting every busy block of a GPU encode took
    // longer on the CPU than the encode itself (TEXPERF), and these candidates exist for alpha that varies.
    if (std::ranges::all_of(px, [](const auto& t) { return t[3] == 255; })) return false;
    const u32 current = bc7_error(block, px);
    if (current <= kBc7RefitAbove) return false;
    // Each candidate is judged on its decoded bytes, so one only ever replaces a block it decodes closer than.
    u32 best = current;
    u8 candidate[16];
    const auto consider = [&] {
        if (const u32 e = bc7_error(candidate, px); e < best) best = e, std::memcpy(block, candidate, 16);
    };
    encode_mode6(px, candidate);
    consider();
    for (u32 rotation = 0; rotation < 4; ++rotation) {
        encode_separate_alpha(px, 5, rotation, 0, candidate);
        consider();
        for (u32 index_mode = 0; index_mode < 2; ++index_mode) {
            encode_separate_alpha(px, 4, rotation, index_mode, candidate);
            consider();
        }
    }
    return best < current;
}

// BC6H UF16 mode 11: one region, 10-bit endpoints, 4-bit indices, fitted in the decoder's unquantised domain, where
// a stored half h is (u * 31) >> 6 of the interpolated value u. A few microseconds a block where DirectXTex's
// D3DXEncodeBC6HU searches all 14 modes at ~2 ms.
i32 bc6h_unquantise10(i32 q) { return q == 0 ? 0 : q == 1023 ? 0xFFFF : ((q << 16) + 0x8000) >> 10; }

void encode_bc6h_mode11(const std::array<std::array<f32, 3>, 16>& px, u8* block) {
    std::array<f32, 3> mean{};
    for (const auto& t : px)
        for (u32 k = 0; k < 3; ++k) mean[k] += t[k] / 16.0f;
    f32 cov[3][3]{};
    for (const auto& t : px)
        for (u32 r = 0; r < 3; ++r)
            for (u32 c = 0; c < 3; ++c) cov[r][c] += (t[r] - mean[r]) * (t[c] - mean[c]);
    u32 widest = 0;
    for (u32 k = 1; k < 3; ++k)
        if (cov[k][k] > cov[widest][widest]) widest = k;
    std::array<f32, 3> axis{cov[0][widest], cov[1][widest], cov[2][widest]};
    for (int it = 0; it < 4; ++it) {
        const f32 norm = std::sqrt(axis[0] * axis[0] + axis[1] * axis[1] + axis[2] * axis[2]);
        if (norm < 1e-12f) {
            axis = {1, 0, 0};
            break;
        }
        std::array<f32, 3> next{};
        for (u32 r = 0; r < 3; ++r)
            for (u32 c = 0; c < 3; ++c) next[r] += cov[r][c] * axis[c] / norm;
        axis = next;
    }
    const f32 norm = std::sqrt(std::max(axis[0] * axis[0] + axis[1] * axis[1] + axis[2] * axis[2], 1e-12f));
    for (f32& a : axis) a /= norm;
    f32 lo = 0, hi = 0;
    for (const auto& t : px) {
        const f32 d = (t[0] - mean[0]) * axis[0] + (t[1] - mean[1]) * axis[1] + (t[2] - mean[2]) * axis[2];
        lo = std::min(lo, d), hi = std::max(hi, d);
    }
    std::array<f32, 3> e0, e1;
    for (u32 k = 0; k < 3; ++k) e0[k] = mean[k] + axis[k] * lo, e1[k] = mean[k] + axis[k] * hi;
    const auto quantise = [](f32 u) { return std::clamp(i32(std::lround((u - 32.0f) / 64.0f)), 0, 1023); };

    std::array<i32, 3> best_a{}, best_b{};
    std::array<u8, 16> best_index{};
    f32 best_error = 1e30f;
    for (int pass = 0; pass < 3; ++pass) {
        std::array<i32, 3> qa, qb;
        i32 palette[16][3];
        for (u32 k = 0; k < 3; ++k) {
            qa[k] = quantise(e0[k]), qb[k] = quantise(e1[k]);
            const i32 a = bc6h_unquantise10(qa[k]), b = bc6h_unquantise10(qb[k]);
            for (u32 j = 0; j < 16; ++j) palette[j][k] = (a * (64 - kBc7Weights4[j]) + b * kBc7Weights4[j] + 32) >> 6;
        }
        std::array<u8, 16> index{};
        f32 error = 0;
        for (u32 i = 0; i < 16; ++i) {
            f32 nearest = 1e30f;
            for (u32 j = 0; j < 16; ++j) {
                f32 e = 0;
                for (u32 k = 0; k < 3; ++k) {
                    const f32 d = f32(palette[j][k]) - px[i][k];
                    e += d * d;
                }
                if (e < nearest) nearest = e, index[i] = u8(j);
            }
            error += nearest;
        }
        if (error < best_error) best_error = error, best_a = qa, best_b = qb, best_index = index;
        f32 aa = 0, ab = 0, bb = 0;
        std::array<f32, 3> ax{}, bx{};
        for (u32 i = 0; i < 16; ++i) {
            const f32 w = f32(kBc7Weights4[index[i]]) / 64.0f, v = 1.0f - w;
            aa += v * v, ab += v * w, bb += w * w;
            for (u32 k = 0; k < 3; ++k) ax[k] += v * px[i][k], bx[k] += w * px[i][k];
        }
        const f32 det = aa * bb - ab * ab;
        if (std::abs(det) < 1e-6f) break;
        for (u32 k = 0; k < 3; ++k) {
            e0[k] = std::clamp((ax[k] * bb - bx[k] * ab) / det, 0.0f, 65535.0f);
            e1[k] = std::clamp((bx[k] * aa - ax[k] * ab) / det, 0.0f, 65535.0f);
        }
    }
    // Texel 0's index is stored without its top bit: swap the endpoints when it is set.
    if (best_index[0] >= 8) {
        std::swap(best_a, best_b);
        for (u8& i : best_index) i = u8(15 - i);
    }
    std::memset(block, 0, 16);
    u32 pos = 0;
    put_bits(block, pos, 0x03, 5);
    for (u32 k = 0; k < 3; ++k) put_bits(block, pos, u32(best_a[k]), 10);
    for (u32 k = 0; k < 3; ++k) put_bits(block, pos, u32(best_b[k]), 10);
    put_bits(block, pos, best_index[0], 3);
    for (u32 i = 1; i < 16; ++i) put_bits(block, pos, best_index[i], 4);
}

// A decoded BC6H block's error, read the two ways the bake codec gate reads it: the worst texel relative to itself
// (floored at 1/64), and the worst texel relative to the block's brightest value, which weighs a tenth as much.
f32 bc6h_block_error(const u8* block, const std::array<std::array<f32, 3>, 16>& source) {
    u16 decoded[16][3];
    decode_bc6h_uf16_block(block, decoded);
    f32 worst_texel = 0, worst_diff = 0, block_max = 1e-6f;
    for (u32 i = 0; i < 16; ++i) {
        f32 diff = 0, scale = 1.0f / 64.0f;
        for (u32 k = 0; k < 3; ++k) {
            diff = std::max(diff, std::fabs(half_to_float(decoded[i][k]) - source[i][k]));
            scale = std::max(scale, source[i][k]);
            block_max = std::max(block_max, source[i][k]);
        }
        worst_texel = std::max(worst_texel, diff / scale);
        worst_diff = std::max(worst_diff, diff);
    }
    return std::max(worst_texel, 0.1f * worst_diff / block_max);
}

// Mode 11 holds one colour line at 10 bits; a block it leaves this far off (three hues, a dark texel beside a bright
// one, values below its quantisation step) gets DirectXTex's 14-mode search too.
constexpr f32 kBc6hReferenceAbove = 0.03f;

class CpuBcEncoder final : public BcEncoder {
public:
    // One search for every quality (DirectXTex's reference BC6H encoder had no quality knob either).
    Status bc6h_uf16(std::span<const u16> rgba16f, u32 width, u32 height, BcQuality,
                     std::vector<u8>& out) override {
        if (Status s = check_surface(rgba16f.size(), 4, width, height, "BC6H"); !s.ok()) return s;
        const u32 bw = width / 4;
        out.assign(std::size_t(bw) * (height / 4) * 16, 0);
        for_each_block_row(height / 4, [&](u32 by) {
            std::array<std::array<f32, 3>, 16> px, linear;
            for (u32 bx = 0; bx < bw; ++bx) {
                for (u32 i = 0; i < 16; ++i) {
                    const u16* t = &rgba16f[((std::size_t(by) * 4 + i / 4) * width + bx * 4 + i % 4) * 4];
                    // UF16 stores no sign and no infinity: negatives clamp to 0, the rest to the largest finite half.
                    for (u32 k = 0; k < 3; ++k) {
                        const u16 h = (t[k] & 0x8000u) ? u16(0) : u16(std::min<u32>(t[k], 0x7BFF));
                        px[i][k] = f32(h) * 64.0f / 31.0f;
                        linear[i][k] = half_to_float(h);
                    }
                }
                u8* block = &out[(std::size_t(by) * bw + bx) * 16];
                encode_bc6h_mode11(px, block);
                const f32 mode11_error = bc6h_block_error(block, linear);
                if (mode11_error <= kBc6hReferenceAbove) continue;
                DirectX::XMVECTOR texels[16];
                for (u32 i = 0; i < 16; ++i) texels[i] = DirectX::XMVectorSet(linear[i][0], linear[i][1], linear[i][2], 1.0f);
                u8 reference[16];
                DirectX::D3DXEncodeBC6HU(reference, texels, DirectX::BC_FLAGS_NONE);
                if (bc6h_block_error(reference, linear) < mode11_error) std::memcpy(block, reference, 16);
            }
        });
        return {};
    }

    Status bc5(std::span<const u8> rg8, u32 width, u32 height, std::vector<u8>& out) override {
        if (Status s = check_surface(rg8.size(), 2, width, height, "BC5"); !s.ok()) return s;
        const u32 bw = width / 4;
        out.assign(std::size_t(bw) * (height / 4) * 16, 0);
        for_each_block_row(height / 4, [&](u32 by) {
            DirectX::XMVECTOR texels[16];
            for (u32 bx = 0; bx < bw; ++bx) {
                for (u32 i = 0; i < 16; ++i) {
                    const u8* t = &rg8[((std::size_t(by) * 4 + i / 4) * width + bx * 4 + i % 4) * 2];
                    texels[i] = DirectX::XMVectorSet(f32(t[0]) / 255.0f, f32(t[1]) / 255.0f, 0.0f, 1.0f);
                }
                DirectX::D3DXEncodeBC5U(&out[(std::size_t(by) * bw + bx) * 16], texels, DirectX::BC_FLAGS_NONE);
            }
        });
        return {};
    }

    Status bc4(std::span<const u8> r8, u32 width, u32 height, std::vector<u8>& out) override {
        if (Status s = check_surface(r8.size(), 1, width, height, "BC4"); !s.ok()) return s;
        const u32 bw = width / 4;
        out.assign(std::size_t(bw) * (height / 4) * 8, 0);
        for_each_block_row(height / 4, [&](u32 by) {
            u8 texels[16];
            for (u32 bx = 0; bx < bw; ++bx) {
                for (u32 i = 0; i < 16; ++i) texels[i] = r8[(std::size_t(by) * 4 + i / 4) * width + bx * 4 + i % 4];
                encode_bc4_block(texels, &out[(std::size_t(by) * bw + bx) * 8]);
            }
        });
        return {};
    }
};

}  // namespace

std::unique_ptr<BcEncoder> make_cpu_bc_encoder() { return std::make_unique<CpuBcEncoder>(); }

namespace {

class FallbackBcEncoder final : public BcEncoder {
public:
    FallbackBcEncoder(std::unique_ptr<BcEncoder> preferred, std::unique_ptr<BcEncoder> cpu)
        : preferred_(std::move(preferred)), cpu_(std::move(cpu)) {}

    Status bc6h_uf16(std::span<const u16> rgba16f, u32 width, u32 height, BcQuality quality, std::vector<u8>& out) override {
        return either([&](BcEncoder& e) { return e.bc6h_uf16(rgba16f, width, height, quality, out); });
    }
    Status bc5(std::span<const u8> rg8, u32 width, u32 height, std::vector<u8>& out) override {
        return either([&](BcEncoder& e) { return e.bc5(rg8, width, height, out); });
    }
    Status bc4(std::span<const u8> r8, u32 width, u32 height, std::vector<u8>& out) override {
        return either([&](BcEncoder& e) { return e.bc4(r8, width, height, out); });
    }
    Status bc1(std::span<const u8> rgba8, u32 width, u32 height, bool alpha_1bit, std::vector<u8>& out) override {
        return either([&](BcEncoder& e) { return e.bc1(rgba8, width, height, alpha_1bit, out); });
    }
    Status bc3(std::span<const u8> rgba8, u32 width, u32 height, std::vector<u8>& out) override {
        return either([&](BcEncoder& e) { return e.bc3(rgba8, width, height, out); });
    }
    Status bc7(std::span<const u8> rgba8, u32 width, u32 height, BcQuality quality, std::vector<u8>& out) override {
        return either([&](BcEncoder& e) { return e.bc7(rgba8, width, height, quality, out); });
    }

private:
    // A lost or released GPU device fails the call; the CPU then gives the same format.
    template <class Encode>
    Status either(const Encode& encode) {
        if (preferred_)
            if (Status s = encode(*preferred_); s.ok()) return s;
        return encode(*cpu_);
    }

    std::unique_ptr<BcEncoder> preferred_, cpu_;
};

std::mutex& preferred_mutex() {
    static std::mutex mutex;
    return mutex;
}

std::function<std::unique_ptr<BcEncoder>()>& preferred_factory() {
    static std::function<std::unique_ptr<BcEncoder>()> factory;
    return factory;
}

}  // namespace

void set_preferred_bc_encoder(std::function<std::unique_ptr<BcEncoder>()> factory) {
    const std::lock_guard lock(preferred_mutex());
    preferred_factory() = std::move(factory);
}

std::unique_ptr<BcEncoder> make_preferred_bc_encoder() {
    // Called outside the lock: a GPU factory takes the driver mutex, which the UI thread holds around each frame.
    std::function<std::unique_ptr<BcEncoder>()> factory;
    {
        const std::lock_guard lock(preferred_mutex());
        factory = preferred_factory();
    }
    std::unique_ptr<BcEncoder> preferred = factory ? factory() : nullptr;
    if (!preferred) return make_cpu_bc_encoder();
    return std::make_unique<FallbackBcEncoder>(std::move(preferred), make_cpu_bc_encoder());
}

Status BcEncoder::bc1(std::span<const u8> rgba8, u32 width, u32 height, bool alpha_1bit, std::vector<u8>& out) {
    return encode_rgba8(rgba8, width, height, 8, "BC1", out, [&](u8* block, DirectX::XMVECTOR* texels, u32 bx, u32 by) {
        load_rgba8_block(rgba8, width, bx, by, !alpha_1bit, texels);
        DirectX::D3DXEncodeBC1(block, texels, 0.5f, DirectX::BC_FLAGS_NONE);
        refine_bc1(block, texels, alpha_1bit);
    });
}

Status BcEncoder::bc3(std::span<const u8> rgba8, u32 width, u32 height, std::vector<u8>& out) {
    return encode_rgba8(rgba8, width, height, 16, "BC3", out, [&](u8* block, DirectX::XMVECTOR* texels, u32 bx, u32 by) {
        load_rgba8_block(rgba8, width, bx, by, false, texels);
        DirectX::D3DXEncodeBC3(block, texels, DirectX::BC_FLAGS_NONE);
        refine_bc3(block, texels);
    });
}

Status BcEncoder::bc7(std::span<const u8> rgba8, u32 width, u32 height, BcQuality quality, std::vector<u8>& out) {
    if (g_reference_bc7) {
        const u32 flags = quality == BcQuality::Normal  ? DirectX::BC_FLAGS_USE_3SUBSETS
                          : quality == BcQuality::Quick ? DirectX::BC_FLAGS_FORCE_BC7_MODE6
                                                        : DirectX::BC_FLAGS_NONE;
        return encode_rgba8(rgba8, width, height, 16, "BC7", out, [&](u8* block, DirectX::XMVECTOR* texels, u32 bx, u32 by) {
            load_rgba8_block(rgba8, width, bx, by, false, texels);
            DirectX::D3DXEncodeBC7(block, texels, flags);
            refine_bc7_block(rgba8, width, bx, by, block);
        });
    }
    if (Status s = check_surface(rgba8.size(), 4, width, height, "BC7"); !s.ok()) return s;
    const u32 bw = width / 4;
    out.assign(std::size_t(bw) * (height / 4) * 16, 0);
    if (g_legacy_bc7) {
        for_each_block_row(height / 4, [&](u32 by) {
            for (u32 bx = 0; bx < bw; ++bx) encode_bc7_fast(load_texels8(rgba8, width, bx, by), quality, &out[(std::size_t(by) * bw + bx) * 16]);
        });
        return {};
    }
    static std::once_flag tables;
    std::call_once(tables, [] { ispc::bc7e_compress_block_init(); });
    ispc::bc7e_compress_block_params params;
    // Fast is the cheapest preset within 0.1 dB of the in-tree search on texture_speed_tests' alpha chain; it needs
    // the p-bit search. Normal is the next preset up; Quick is mode 6 alone, as the in-tree Quick was.
    switch (quality) {
    case BcQuality::Quick: ispc::bc7e_compress_block_params_init_ultrafast(&params, false); break;
    case BcQuality::Fast: ispc::bc7e_compress_block_params_init_slow(&params, false); break;
    case BcQuality::Normal: ispc::bc7e_compress_block_params_init_basic(&params, false); break;
    }
    for_each_block_row(height / 4, [&](u32 by) {
        thread_local std::vector<u32> pixels;
        pixels.resize(std::size_t(bw) * 16);
        for (u32 bx = 0; bx < bw; ++bx)
            for (u32 row = 0; row < 4; ++row)
                std::memcpy(&pixels[std::size_t(bx) * 16 + row * 4], &rgba8[((std::size_t(by) * 4 + row) * width + bx * 4) * 4], 16);
        ispc::bc7e_compress_blocks(bw, reinterpret_cast<u64*>(&out[std::size_t(by) * bw * 16]), pixels.data(), &params);
    });
    return {};
}

void use_reference_bc7_for_tests(bool on) noexcept { g_reference_bc7 = on; }
void use_legacy_bc7_for_tests(bool on) noexcept { g_legacy_bc7 = on; }

Status encode_bc4_fast(std::span<const u8> r8, u32 width, u32 height, std::vector<u8>& out) {
    if (Status s = check_surface(r8.size(), 1, width, height, "BC4"); !s.ok()) return s;
    const u32 bw = width / 4;
    out.assign(std::size_t(bw) * (height / 4) * 8, 0);
    for_each_block_row(height / 4, [&](u32 by) {
        u8 texels[16];
        for (u32 bx = 0; bx < bw; ++bx) {
            for (u32 i = 0; i < 16; ++i) texels[i] = r8[(std::size_t(by) * 4 + i / 4) * width + bx * 4 + i % 4];
            encode_bc4_fast_block(texels, &out[(std::size_t(by) * bw + bx) * 8]);
        }
    });
    return {};
}

Status encode_bc5_fast(std::span<const u8> rg8, u32 width, u32 height, std::vector<u8>& out) {
    if (Status s = check_surface(rg8.size(), 2, width, height, "BC5"); !s.ok()) return s;
    const u32 bw = width / 4;
    out.assign(std::size_t(bw) * (height / 4) * 16, 0);
    for_each_block_row(height / 4, [&](u32 by) {
        u8 texels[2][16];
        for (u32 bx = 0; bx < bw; ++bx) {
            for (u32 i = 0; i < 16; ++i)
                for (u32 c = 0; c < 2; ++c) texels[c][i] = rg8[((std::size_t(by) * 4 + i / 4) * width + bx * 4 + i % 4) * 2 + c];
            u8* block = &out[(std::size_t(by) * bw + bx) * 16];
            encode_bc4_fast_block(texels[0], block);
            encode_bc4_fast_block(texels[1], block + 8);
        }
    });
    return {};
}

Result<Bc7Refit> refine_bc7(std::span<const u8> rgba8, u32 width, u32 height, BcQuality quality, std::span<const u32> scores,
                            const Bc7RefitPolicy& policy, std::span<u8> blocks) {
    const auto refuse_refine = [](std::string message) {
        return Result<Bc7Refit>(std::vector<Diagnostic>{{Severity::Blocking, "BC.INPUT", std::move(message), "BcEncoder", {}}});
    };
    if (Status s = check_surface(rgba8.size(), 4, width, height, "BC7"); !s.ok()) {
        return Result<Bc7Refit>(std::vector<Diagnostic>(s.diagnostics().begin(), s.diagnostics().end()));
    }
    const u32 bw = width / 4, bh = height / 4;
    const std::size_t count = std::size_t(bw) * bh;
    const std::string surface = std::to_string(width) + "x" + std::to_string(height) + " surface.";
    if (blocks.size() != count * 16) return refuse_refine("BC7 refine was given " + std::to_string(blocks.size()) + " block bytes for a " + surface);
    if (!scores.empty() && scores.size() != count) return refuse_refine("BC7 refine was given " + std::to_string(scores.size()) + " block scores for a " + surface);

    std::vector<u32> cpu_scores;
    if (scores.empty()) {
        cpu_scores.resize(count);
        for_each_block_row(bh, [&](u32 by) {
            for (u32 bx = 0; bx < bw; ++bx) {
                const std::size_t i = std::size_t(by) * bw + bx;
                cpu_scores[i] = bc7_error(&blocks[i * 16], load_texels8(rgba8, width, bx, by));
            }
        });
        scores = cpu_scores;
    }
    struct Bad { u32 score, index; };
    std::vector<Bad> bad;
    u64 surface_sse = 0;
    for (std::size_t i = 0; i < count; ++i) {
        surface_sse += scores[i];
        if (scores[i] > policy.refit_above) bad.push_back({scores[i], u32(i)});
    }
    // The worst blocks carry most of the squared error, so they buy the most PSNR per CPU block.
    const auto worse = [](const Bad& a, const Bad& b) { return a.score != b.score ? a.score > b.score : a.index < b.index; };
    if (bad.size() > policy.max_refits) {
        std::nth_element(bad.begin(), bad.begin() + policy.max_refits, bad.end(), worse);
        bad.resize(policy.max_refits);
    }
    if (policy.target_block_sse > 0) {
        std::sort(bad.begin(), bad.end(), worse);
        const u64 target_sse = u64(policy.target_block_sse) * count;
        std::size_t needed = 0;
        while (needed < bad.size() && surface_sse > target_sse) surface_sse -= bad[needed++].score - policy.refit_above;
        bad.resize(needed);
    }
    std::atomic<u32> refit{0}, replaced{0};
    for_each_block_row(u32(bad.size()), [&](u32 k) {
        const u32 bx = bad[k].index % bw, by = bad[k].index / bw;
        u8* block = &blocks[std::size_t(bad[k].index) * 16];
        const Texels8 px = load_texels8(rgba8, width, bx, by);
        const u32 current = bc7_error(block, px);
        if (current <= policy.refit_above) return;
        u8 candidate[16];
        encode_bc7_fast(px, quality, candidate);
        refit.fetch_add(1, std::memory_order_relaxed);
        if (bc7_error(candidate, px) < current) std::memcpy(block, candidate, 16), replaced.fetch_add(1, std::memory_order_relaxed);
    });
    return Result<Bc7Refit>(Bc7Refit{refit.load(), replaced.load()});
}

Status decode_bc(u32 dxgi_format, std::span<const u8> blocks, u32 width, u32 height, std::vector<f32>& rgba) {
    using DecodeBlock = void (*)(DirectX::XMVECTOR*, const u8*) noexcept;
    DecodeBlock decode_block = nullptr;
    u32 block_bytes = 16;
    switch (dxgi_format) {
        case 71: case 72: decode_block = DirectX::D3DXDecodeBC1, block_bytes = 8; break;
        case 77: case 78: decode_block = DirectX::D3DXDecodeBC3; break;
        case 80: decode_block = DirectX::D3DXDecodeBC4U, block_bytes = 8; break;
        case 83: decode_block = DirectX::D3DXDecodeBC5U; break;
        case 95: decode_block = DirectX::D3DXDecodeBC6HU; break;
        case 98: case 99: decode_block = DirectX::D3DXDecodeBC7; break;
        default: return refuse("DXGI format " + std::to_string(dxgi_format) + " is not a block format this decoder reads.");
    }
    if (width == 0 || height == 0 || width % 4 != 0 || height % 4 != 0) {
        return refuse("block surface is " + std::to_string(width) + "x" + std::to_string(height)
                      + "; both sides must be non-zero multiples of 4.");
    }
    const u32 bw = width / 4;
    if (blocks.size() != std::size_t(bw) * (height / 4) * block_bytes) {
        return refuse("DXGI format " + std::to_string(dxgi_format) + " surface " + std::to_string(width) + "x"
                      + std::to_string(height) + " needs " + std::to_string(std::size_t(bw) * (height / 4) * block_bytes)
                      + " block bytes; " + std::to_string(blocks.size()) + " were given.");
    }
    rgba.assign(std::size_t(width) * height * 4, 0.0f);
    for_each_block_row(height / 4, [&](u32 by) {
        DirectX::XMVECTOR texels[16];
        for (u32 bx = 0; bx < bw; ++bx) {
            decode_block(texels, &blocks[(std::size_t(by) * bw + bx) * block_bytes]);
            for (u32 i = 0; i < 16; ++i) {
                f32* t = &rgba[((std::size_t(by) * 4 + i / 4) * width + bx * 4 + i % 4) * 4];
                DirectX::XMStoreFloat4(reinterpret_cast<DirectX::XMFLOAT4*>(t), texels[i]);
            }
        }
    });
    return {};
}

}  // namespace echo::codecs
