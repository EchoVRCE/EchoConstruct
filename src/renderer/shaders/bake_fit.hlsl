// The lightmap fit on the GPU (BAKE design 4.3.4, BK5c): per texel, the GI pass's SH9 sums become
// irradiance at the 64 fit normals, which the 4-slice lobe fitter or the 5-tap NNLS turns into the
// game's GI slices (RGBA16F); the visibility sums become AO0/AO1/DirOcc/PunOcc bytes. A line-for-line
// port of bakes/gi_fit.cpp and render::bake::pack_visibility, reading the CPU's own constant tables
// (bakes::fit_tables), so bake_fit_tests can hold the two equal. Small matrices are unrolled with
// compare-swaps and the samples live in groupshared memory, so nothing spills to scratch.

#include "bake_layout.hlsli"

#define FIT_RS "RootConstants(num32BitConstants=4, b0), SRV(t0), SRV(t1), SRV(t2), UAV(u0), UAV(u1)"
#define FIT_SAMPLES_RS "RootConstants(num32BitConstants=4, b0), SRV(t0), SRV(t1), UAV(u0)"

struct FitConstants {
    uint texel_count;
    uint five;          // 1: 5-slice taps in the texel's tangent frame; 0: 4-slice lobes
    float inv_samples;  // 1 / GI samples: Accum::sh is a sum
    uint texel_first;   // the dispatch's first texel: fit_pass.cpp slices one set into several
};

ConstantBuffer<FitConstants>  fit     : register(b0);
StructuredBuffer<float>       tables  : register(t0);   // bakes::FitTables, flattened (fit_pass.cpp)
StructuredBuffer<BakeTexel>   texels  : register(t1);   // cs_fit_texels
StructuredBuffer<BakeAccum>   accum   : register(t2);   // cs_fit_texels
StructuredBuffer<float>       samples : register(t1);   // cs_fit_samples: per texel E[64][3], then the normal
RWByteAddressBuffer           gi_out  : register(u0);   // [slice][texel] RGBA16F
RWByteAddressBuffer           vis_out : register(u1);   // [texel] AO0.xy AO1.xy bytes, then DirOcc, PunOcc

static const uint kN = 64;
static const uint kTaps = 5;
static const uint kRTableSize = 4096;
static const uint kSamplesStride = kN * 3 + 3;
// Offsets into `tables` (fit_pass.cpp writes them in this order).
static const uint kTabNormals = 0;
static const uint kTabLinear = kTabNormals + kN * 3;
static const uint kTabRTable = kTabLinear + 4 * kN;
static const uint kTabMaxRatio = kTabRTable + kRTableSize;
static const uint kTabTapM = kTabMaxRatio + 1;
static const uint kTabGram = kTabTapM + kN * kTaps;
static const uint kTabShScale = kTabGram + kTaps * kTaps;

static const float kMaxLobeR = 0.999f;
static const uint kLmIterations = 24;
static const uint kLmRetries = 8;
static const uint kAo0Outside = 0x8000u;     // (0, 128): stock out-of-chart AO0
static const uint kAo1Outside = 0x8080u;     // (128, 128)
static const uint kHalfOne = 0x3C00u;
static const uint kNoIndex = 0xFFFFFFFFu;    // bakes::kNoIndex: out of chart

// One channel's 64 samples per thread: [normal][thread in group].
groupshared float gs_e[64][64];

struct Frame { float3 t, b, n; };
struct Lobe { float dc; float r; float3 d; };
struct LobeTerms { float p, q, s, dq, ds; };

float dot3(float3 a, float3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
float3 cross3(float3 a, float3 b) { return float3(a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x); }
float length3(float3 a) { return sqrt(dot3(a, a)); }
float3 to_world(Frame f, float3 l) {
    precise const float3 w = f.t * l.x + f.b * l.y + f.n * l.z;
    return w;
}
float3 local_normal(uint j) { return float3(tables[kTabNormals + 3 * j], tables[kTabNormals + 3 * j + 1], tables[kTabNormals + 3 * j + 2]); }

Frame frame_from_normal(float3 n) {
    const float sign = asfloat((asuint(n.z) & 0x80000000u) | 0x3F800000u);   // copysign(1, n.z)
    precise const float a = -1.0f / (sign + n.z);
    precise const float b = n.x * n.y * a;
    precise const float3 t = float3(1.0f + sign * n.x * n.x * a, sign * b, -sign * n.x);
    precise const float3 bt = float3(b, sign + n.y * n.y * a, -n.y);
    Frame f;
    f.t = t;
    f.b = bt;
    f.n = n;
    return f;
}

Frame frame_from_tangent(float3 n, float3 tangent, float handedness) {
    const float3 t = tangent - n * dot3(n, tangent);
    const float len = length3(t);
    Frame f;
    if (len > 1e-6f) {
        f.t = t * (1.0f / len);
        f.b = cross3(n, t * (1.0f / len));
        f.n = n;
    } else {
        f = frame_from_normal(n);
    }
    if (handedness < 0.0f) f.b = f.b * -1.0f;
    return f;
}

// `precise`: no fused multiply-adds, so E matches the CPU's bits and the lobe fit starts from the same
// numbers (its path is sensitive to the last bit of its input).
float sh9_irradiance(float sh[9], float3 n) {
    precise const float band1 = 0.488603f * (sh[1] * n.y + sh[2] * n.z + sh[3] * n.x);
    precise const float band2 = 1.092548f * (sh[4] * n.x * n.y + sh[5] * n.y * n.z + sh[7] * n.x * n.z)
                        + 0.315392f * sh[6] * (3.0f * n.z * n.z - 1.0f)
                        + 0.546274f * sh[8] * (n.x * n.x - n.y * n.y);
    precise const float e = tables[kTabShScale] * sh[0] + tables[kTabShScale + 1] * band1 + tables[kTabShScale + 2] * band2;
    return e;
}

// ---- 4-slice lobe (gi_fit.cpp fit_lobe) ----------------------------------------------------------------

LobeTerms lobe_terms(float r) {
    LobeTerms t;
    t.q = (1.0f - r) / (1.0f + r);
    t.dq = -2.0f / ((1.0f + r) * (1.0f + r));
    t.p = 2.0f * r + 1.0f;
    t.s = (1.0f - t.q) * (2.0f * r + 2.0f);
    t.ds = -t.dq * (2.0f * r + 2.0f) + 2.0f * (1.0f - t.q);
    return t;
}

float lobe_shape(LobeTerms t, float3 d, float3 n) {
    const float h = (dot3(d, n) + 1.0f) * 0.5f;
    return t.s * (h > 0.0f ? pow(h, t.p) : 0.0f) + t.q;
}

float r_from_ratio(float ratio) {
    if (!(ratio > 0.0f)) return 0.0f;
    const float x = min(ratio / tables[kTabMaxRatio], 1.0f) * (float)(kRTableSize - 1);
    const uint i = min((uint)x, kRTableSize - 2);
    const float u = x - (float)i;
    return tables[kTabRTable + i] * (1.0f - u) + tables[kTabRTable + i + 1] * u;
}

float best_dc(uint lane, Frame frame, float3 d, float r) {
    const LobeTerms t = lobe_terms(r);
    float ge = 0.0f, gg = 0.0f;
    for (uint j = 0; j < kN; ++j) {
        const float g = lobe_shape(t, d, to_world(frame, local_normal(j)));
        ge += g * gs_e[j][lane];
        gg += g * g;
    }
    return gg > 0.0f ? max(0.0f, ge / gg) : 0.0f;
}

float lobe_cost(uint lane, Frame frame, Lobe lobe) {
    const LobeTerms t = lobe_terms(lobe.r);
    float cost = 0.0f;
    for (uint j = 0; j < kN; ++j) {
        const float res = gs_e[j][lane] - lobe.dc * lobe_shape(t, lobe.d, to_world(frame, local_normal(j)));
        cost += res * res;
    }
    return cost;
}

// gi_fit.cpp solve() at n = 4: Gaussian elimination with partial pivoting.
bool solve4(inout float a[4][4], inout float b[4]) {
    [unroll] for (int col = 0; col < 4; ++col) {
        int pivot = col;
        [unroll] for (int row = col + 1; row < 4; ++row) {
            if (abs(a[row][col]) > abs(a[pivot][col])) pivot = row;
        }
        if (!(abs(a[pivot][col]) > 0.0f)) return false;
        [unroll] for (int r = col + 1; r < 4; ++r) {
            if (r == pivot) {
                [unroll] for (int k = 0; k < 4; ++k) {
                    const float swap = a[col][k];
                    a[col][k] = a[r][k];
                    a[r][k] = swap;
                }
                const float swap_b = b[col];
                b[col] = b[r];
                b[r] = swap_b;
            }
        }
        [unroll] for (int row2 = col + 1; row2 < 4; ++row2) {
            const float factor = a[row2][col] / a[col][col];
            [unroll] for (int k2 = col; k2 < 4; ++k2) a[row2][k2] -= factor * a[col][k2];
            b[row2] -= factor * b[col];
        }
    }
    [unroll] for (int row3 = 3; row3 >= 0; --row3) {
        float sum = b[row3];
        [unroll] for (int k3 = row3 + 1; k3 < 4; ++k3) sum -= a[row3][k3] * b[k3];
        b[row3] = sum / a[row3][row3];
    }
    return true;
}

Lobe zero_lobe() {
    Lobe l;
    l.dc = 0.0f;
    l.r = 0.0f;
    l.d = float3(0, 0, 1);
    return l;
}

// gs_e[.][lane] holds the channel's samples; they are normalised in place.
Lobe fit_lobe(uint lane, Frame frame) {
    float peak = 0.0f;
    for (uint j = 0; j < kN; ++j) peak = max(peak, gs_e[j][lane]);
    if (!(peak > 0.0f)) return zero_lobe();
    for (uint j2 = 0; j2 < kN; ++j2) gs_e[j2][lane] = gs_e[j2][lane] / peak;

    float c[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    for (uint j3 = 0; j3 < kN; ++j3) {
        const float e = gs_e[j3][lane];
        [unroll] for (uint k = 0; k < 4; ++k) c[k] += tables[kTabLinear + k * kN + j3] * e;
    }
    const float3 b = to_world(frame, float3(c[1], c[2], c[3]));
    const float b_length = length3(b);
    Lobe lobe = zero_lobe();
    float cost = 0.0f;
    const float seed_r = c[0] > 0.0f ? r_from_ratio(b_length / c[0]) : 0.0f;
    uint brightest = 0;
    for (uint j4 = 1; j4 < kN; ++j4) {
        if (gs_e[j4][lane] > gs_e[brightest][lane]) brightest = j4;
    }
    float3 seeds[3];
    seeds[0] = b_length > 0.0f ? b * (1.0f / b_length) : frame.n;
    seeds[1] = frame.n;
    seeds[2] = to_world(frame, local_normal(brightest));
    [unroll] for (int i = 0; i < 3; ++i) {
        Lobe seed;
        seed.d = seeds[i];
        seed.r = seed_r;
        seed.dc = best_dc(lane, frame, seed.d, seed.r);
        const float seed_cost = lobe_cost(lane, frame, seed);
        if (i == 0 || seed_cost < cost) {
            lobe = seed;
            cost = seed_cost;
        }
    }
    if (lobe.dc == 0.0f) return zero_lobe();

    float lambda = 1e-3f;
    for (uint it = 0; it < kLmIterations && cost > 0.0f; ++it) {
        const LobeTerms t = lobe_terms(lobe.r);
        const Frame around = frame_from_normal(lobe.d);
        float jtj[4][4] = {{0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}};
        float jtr[4] = {0, 0, 0, 0};
        for (uint j5 = 0; j5 < kN; ++j5) {
            const float3 n = to_world(frame, local_normal(j5));
            const float h = (dot3(lobe.d, n) + 1.0f) * 0.5f;
            const float hp = h > 0.0f ? pow(h, t.p) : 0.0f;
            const float ln_h = h > 0.0f ? log(h) : 0.0f;
            const float hp_minus_1 = h > 0.0f ? hp / h : (t.p == 1.0f ? 1.0f : 0.0f);
            const float g = t.s * hp + t.q;
            const float res = gs_e[j5][lane] - lobe.dc * g;
            const float slope = lobe.dc * t.s * t.p * hp_minus_1 * 0.5f;
            float jac[4];
            jac[0] = g;
            jac[1] = lobe.dc * (t.ds * hp + t.s * hp * 2.0f * ln_h + t.dq);
            jac[2] = slope * dot3(around.t, n);
            jac[3] = slope * dot3(around.b, n);
            [unroll] for (uint a = 0; a < 4; ++a) {
                jtr[a] += jac[a] * res;
                [unroll] for (uint k = 0; k < 4; ++k) jtj[a][k] += jac[a] * jac[k];
            }
        }
        const float floor_ = 1e-6f * max(max(jtj[0][0], jtj[1][1]), max(jtj[2][2], jtj[3][3])) + 1e-30f;
        bool improved = false;
        for (uint attempt = 0; attempt < kLmRetries && !improved; ++attempt) {
            float m[4][4];
            float step[4];
            [unroll] for (uint i2 = 0; i2 < 4; ++i2) {
                [unroll] for (uint k = 0; k < 4; ++k) m[i2][k] = jtj[i2][k];
                m[i2][i2] += lambda * jtj[i2][i2] + floor_;
                step[i2] = jtr[i2];
            }
            if (!solve4(m, step)) {
                lambda = min(lambda * 10.0f, 1e8f);
                continue;
            }
            Lobe next;
            next.dc = max(0.0f, lobe.dc + step[0]);
            next.r = clamp(lobe.r + step[1], 0.0f, kMaxLobeR);
            const float3 moved = lobe.d + around.t * step[2] + around.b * step[3];
            next.d = moved * (1.0f / length3(moved));
            const float next_cost = lobe_cost(lane, frame, next);
            if (next_cost < cost) {
                lobe = next;
                cost = next_cost;
                lambda = max(lambda * 0.1f, 1e-7f);
                improved = true;
            } else {
                lambda = min(lambda * 10.0f, 1e8f);
            }
        }
    }
    if (lobe.dc == 0.0f) return zero_lobe();
    lobe.dc *= peak;
    return lobe;
}

// ---- 5-slice taps (gi_fit.cpp fit_taps: NNLS by enumerating supports) ------------------------------------

float tap_m(uint j, uint i) { return tables[kTabTapM + j * kTaps + i]; }
float gram(uint i, uint k) { return tables[kTabGram + i * kTaps + k]; }

// gi_fit.cpp solve_subset: solve() on the compact n x n system of the taps in `mask`.
bool solve_subset(float rhs[kTaps], uint mask, out float z[kTaps]) {
    const uint n = countbits(mask);
    uint index[kTaps];
    [unroll] for (uint p = 0; p < kTaps; ++p) {
        uint m = mask;
        [unroll] for (uint q = 0; q < p; ++q) m &= m - 1u;
        index[p] = firstbitlow(m);
    }
    float a[kTaps][kTaps];
    float b[kTaps];
    [unroll] for (uint i = 0; i < kTaps; ++i) {
        z[i] = 0.0f;
        b[i] = i < n ? rhs[index[i]] : 0.0f;
        [unroll] for (uint k = 0; k < kTaps; ++k) a[i][k] = (i < n && k < n) ? gram(index[i], index[k]) : 0.0f;
    }
    [unroll] for (uint col = 0; col < kTaps; ++col) {
        if (col < n) {
            uint pivot = col;
            [unroll] for (uint row = col + 1; row < kTaps; ++row) {
                if (row < n && abs(a[row][col]) > abs(a[pivot][col])) pivot = row;
            }
            if (!(abs(a[pivot][col]) > 0.0f)) return false;
            [unroll] for (uint r = col + 1; r < kTaps; ++r) {
                if (r == pivot) {
                    [unroll] for (uint k2 = 0; k2 < kTaps; ++k2) {
                        const float swap = a[col][k2];
                        a[col][k2] = a[r][k2];
                        a[r][k2] = swap;
                    }
                    const float swap_b = b[col];
                    b[col] = b[r];
                    b[r] = swap_b;
                }
            }
            [unroll] for (uint row2 = col + 1; row2 < kTaps; ++row2) {
                if (row2 < n) {
                    const float factor = a[row2][col] / a[col][col];
                    [unroll] for (uint k3 = col; k3 < kTaps; ++k3) {
                        if (k3 < n) a[row2][k3] -= factor * a[col][k3];
                    }
                    b[row2] -= factor * b[col];
                }
            }
        }
    }
    [unroll] for (int row3 = (int)kTaps - 1; row3 >= 0; --row3) {
        if ((uint)row3 < n) {
            float sum = b[row3];
            [unroll] for (uint k4 = (uint)row3 + 1; k4 < kTaps; ++k4) {
                if (k4 < n) sum -= a[row3][k4] * b[k4];
            }
            b[row3] = sum / a[row3][row3];
        }
    }
    [unroll] for (uint i2 = 0; i2 < kTaps; ++i2) {
        [unroll] for (uint p2 = 0; p2 < kTaps; ++p2) {
            if (p2 < n && index[p2] == i2) z[i2] = b[p2];
        }
    }
    return true;
}

void fit_taps(uint lane, out float taps[kTaps]) {
    float rhs[kTaps];
    [unroll] for (uint i = 0; i < kTaps; ++i) {
        rhs[i] = 0.0f;
        taps[i] = 0.0f;
    }
    for (uint j = 0; j < kN; ++j) {
        const float e = gs_e[j][lane];
        [unroll] for (uint i2 = 0; i2 < kTaps; ++i2) rhs[i2] += tap_m(j, i2) * e;
    }
    float best_cost = 0.0f;   // the empty support
    for (uint mask = 1; mask < (1u << kTaps); ++mask) {
        float z[kTaps];
        if (!solve_subset(rhs, mask, z)) continue;
        bool feasible = true;
        [unroll] for (uint i3 = 0; i3 < kTaps; ++i3) feasible = feasible && ((mask & (1u << i3)) == 0u || z[i3] > 0.0f);
        if (!feasible) continue;
        float cost = 0.0f;
        [unroll] for (uint i4 = 0; i4 < kTaps; ++i4) {
            float g = 0.0f;
            [unroll] for (uint k = 0; k < kTaps; ++k) g += gram(i4, k) * z[k];
            cost += z[i4] * (g - 2.0f * rhs[i4]);
        }
        if (cost < best_cost) {
            best_cost = cost;
            [unroll] for (uint i5 = 0; i5 < kTaps; ++i5) taps[i5] = z[i5];
        }
    }
}

// ---- output ---------------------------------------------------------------------------------------------

// Round to nearest even, clamped to the largest finite half: codecs::float_to_half. f32tof16's rounding
// is not specified that tightly, so its neighbours are checked (the differences are exact).
uint half_of(float v) {
    v = min(v, 65504.0f);
    uint h = f32tof16(v);
    if (!(v >= 0.0f)) return h;
    float best = abs(f16tof32(h) - v);
    if (h > 0u) {
        const float d = abs(f16tof32(h - 1u) - v);
        if (d < best || (d == best && ((h - 1u) & 1u) == 0u)) {
            h -= 1u;
            best = d;
        }
    }
    if (h < 0x7BFFu) {
        const float d = abs(f16tof32(h + 1u) - v);
        if (d < best || (d == best && ((h + 1u) & 1u) == 0u)) h += 1u;
    }
    return h;
}

void store_slice(uint slice, uint texel, float3 v) {
    const uint2 packed = uint2(half_of(v.x) | (half_of(v.y) << 16), half_of(v.z) | (kHalfOne << 16));
    gi_out.Store2((slice * fit.texel_count + texel) * 8, packed);
}

// The slices of a texel with no light: what the CPU fitters return for E = 0.
void store_unlit(uint texel) {
    const float dir = fit.five != 0 ? 0.0f : 0.5f;
    store_slice(0, texel, float3(0, 0, 0));
    for (uint s = 1; s < 4; ++s) store_slice(s, texel, float3(dir, dir, dir));
    if (fit.five != 0) store_slice(4, texel, float3(0, 0, 0));
}

// Channel c's fit from gs_e: 5 taps, or the lobe's (dc, dir).
void fit_channel(uint lane, Frame frame, uint c, inout float taps[3][kTaps], inout float dc[3], inout float3 dir[3]) {
    if (fit.five != 0) {
        float x[kTaps];
        fit_taps(lane, x);
        [unroll] for (uint i = 0; i < kTaps; ++i) taps[c][i] = x[i];
    } else {
        const Lobe lobe = fit_lobe(lane, frame);
        dc[c] = lobe.dc;
        dir[c] = float3(lobe.d.x * lobe.r, lobe.d.y * lobe.r, lobe.d.z * lobe.r);
    }
}

void store_fit(uint texel, float taps[3][kTaps], float dc[3], float3 dir[3]) {
    if (fit.five != 0) {
        [unroll] for (uint i = 0; i < kTaps; ++i) store_slice(i, texel, float3(taps[0][i], taps[1][i], taps[2][i]));
        return;
    }
    // gi_fit.cpp: an unlit channel takes the lit channels' mean direction.
    float3 mean = float3(0, 0, 0);
    int lit = 0;
    [unroll] for (uint c = 0; c < 3; ++c) {
        if (!(dc[c] > 0.0f)) continue;
        ++lit;
        mean.x += dir[c].x;
        mean.y += dir[c].y;
        mean.z += dir[c].z;
    }
    if (lit != 0 && lit != 3) {
        [unroll] for (uint c2 = 0; c2 < 3; ++c2) {
            if (dc[c2] > 0.0f) continue;
            dir[c2] = float3(mean.x / (float)lit, mean.y / (float)lit, mean.z / (float)lit);
        }
    }
    // gi4_to_slices: slice 0 = DC; x <- slice 3, y <- slice 1, z <- slice 2.
    store_slice(0, texel, float3(dc[0], dc[1], dc[2]));
    store_slice(3, texel, float3((dir[0].x + 1.0f) * 0.5f, (dir[1].x + 1.0f) * 0.5f, (dir[2].x + 1.0f) * 0.5f));
    store_slice(1, texel, float3((dir[0].y + 1.0f) * 0.5f, (dir[1].y + 1.0f) * 0.5f, (dir[2].y + 1.0f) * 0.5f));
    store_slice(2, texel, float3((dir[0].z + 1.0f) * 0.5f, (dir[1].z + 1.0f) * 0.5f, (dir[2].z + 1.0f) * 0.5f));
}

uint unorm8(float v) { return (uint)floor(saturate(v) * 255.0f + 0.5f); }

// visibility_pass.cpp ao_moments + bakes::fit_ao + pack_visibility.
uint2 pack_visibility(BakeAccum a) {
    if (a.samples <= 0.0f) return uint2(kAo0Outside | (kAo1Outside << 16), 0);
    const float inv = 1.0f / a.samples;
    const float m0 = a.bent.w * inv;
    const float m3 = 2.0f * a.bent.z * inv - m0;
    const float3 bent = float3(4.0f * a.bent.x * inv, 4.0f * a.bent.y * inv, 1.5f * (3.0f * m3 - m0));
    const uint ao0x = unorm8(clamp(m0, 0.0f, 1.0f));
    const uint ao0y = unorm8(clamp(0.5f - 0.5f * bent.y, 0.0f, 1.0f));
    const uint ao1x = unorm8(clamp(0.5f + 0.5f * bent.z, 0.0f, 1.0f));
    const uint ao1y = unorm8(clamp(0.5f - 0.5f * bent.x, 0.0f, 1.0f));
    return uint2(ao0x | (ao0y << 8) | (ao1x << 16) | (ao1y << 24),
                 unorm8(a.dir_occ / a.samples) | (unorm8(a.pun_occ / a.samples) << 8));
}

// A point-chart texel's surface faces many ways, so its 4-slice lobe is fitted on the hemisphere around
// where its light comes from (the SH's L1 band, by luminance); its mean normal when that is zero. A
// 5-slice texel is read in each pixel's tangent frame, so it keeps the mean normal (bake_point_texel.hlsli).
float3 point_fit_axis(BakeTexel x, BakeAccum a) {
    if (fit.five != 0) return x.nrm;
    const float3 w = float3(0.2126f, 0.7152f, 0.0722f);
    const float3 l1 = float3(dot(w, float3(a.sh[9], a.sh[10], a.sh[11])), dot(w, float3(a.sh[3], a.sh[4], a.sh[5])),
                             dot(w, float3(a.sh[6], a.sh[7], a.sh[8])));
    return dot(l1, l1) > 1e-20f ? normalize(l1) : x.nrm;
}

[RootSignature(FIT_RS)]
[numthreads(64, 1, 1)]
void cs_fit_texels(uint thread : SV_DispatchThreadID, uint lane : SV_GroupIndex) {
    const uint t = fit.texel_first + thread;
    if (t >= fit.texel_count) return;
    const BakeTexel x = texels[t];
    const BakeAccum a = accum[t];
    vis_out.Store2(t * 8, pack_visibility(a));
    if (x.instance == kNoIndex) {
        store_unlit(t);
        return;
    }
    Frame frame;
    if (x.world_size < 0.0f) frame = frame_from_normal(point_fit_axis(x, a));   // a point-chart texel
    else if (fit.five != 0) frame = frame_from_tangent(x.nrm, x.tan.xyz, abs(x.tan.w) > 1.5f ? x.tan.w - 2.0f * sign(x.tan.w) : x.tan.w);
    else frame = frame_from_normal(x.nrm);
    float taps[3][kTaps];
    float dc[3];
    float3 dir[3];
    [unroll] for (uint z = 0; z < 3; ++z) {
        dc[z] = 0.0f;
        dir[z] = float3(0, 0, 0);
        [unroll] for (uint zi = 0; zi < kTaps; ++zi) taps[z][zi] = 0.0f;
    }
    [unroll] for (uint c = 0; c < 3; ++c) {
        float sh[9];
        [unroll] for (uint k = 0; k < 9; ++k) sh[k] = a.sh[k * 3 + c] * fit.inv_samples;
        for (uint j = 0; j < kN; ++j) gs_e[j][lane] = sh9_irradiance(sh, to_world(frame, local_normal(j)));
        fit_channel(lane, frame, c, taps, dc, dir);
    }
    store_fit(t, taps, dc, dir);
}

// Tests (bake_fit_tests): the same fitter on given irradiance samples, for stock-derived inputs.
[RootSignature(FIT_SAMPLES_RS)]
[numthreads(64, 1, 1)]
void cs_fit_samples(uint thread : SV_DispatchThreadID, uint lane : SV_GroupIndex) {
    const uint t = fit.texel_first + thread;
    if (t >= fit.texel_count) return;
    const uint base = t * kSamplesStride;
    const Frame frame = frame_from_normal(float3(samples[base + kN * 3], samples[base + kN * 3 + 1], samples[base + kN * 3 + 2]));
    float taps[3][kTaps];
    float dc[3];
    float3 dir[3];
    [unroll] for (uint z = 0; z < 3; ++z) {
        dc[z] = 0.0f;
        dir[z] = float3(0, 0, 0);
        [unroll] for (uint zi = 0; zi < kTaps; ++zi) taps[z][zi] = 0.0f;
    }
    [unroll] for (uint c = 0; c < 3; ++c) {
        for (uint j = 0; j < kN; ++j) gs_e[j][lane] = samples[base + j * 3 + c];
        fit_channel(lane, frame, c, taps, dc, dir);
    }
    store_fit(t, taps, dc, dir);
}
