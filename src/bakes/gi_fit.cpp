// NOTICE: parts of this file are adapted from, or describe, Echo VR's shaders, solely for interoperability (an
// accurate material preview). They are not original EchoConstruct work and this file is excluded from
// EchoConstruct's MIT licence. All rights belong to their respective owners (Echo VR's developer and publisher); no
// ownership is claimed, EchoConstruct is not affiliated with or endorsed by them, and the adapted parts will be
// removed on a rights holder's request. See NOTICE and LICENSE.
#include <echo/bakes/gi_fit.hpp>

#include <algorithm>
#include <cmath>
#include <numbers>

namespace echo::bakes {
namespace {

Vec3 operator+(Vec3 a, Vec3 b) noexcept { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Vec3 operator-(Vec3 a, Vec3 b) noexcept { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec3 operator*(Vec3 a, f32 s) noexcept { return {a.x * s, a.y * s, a.z * s}; }
f32 dot(Vec3 a, Vec3 b) noexcept { return a.x * b.x + a.y * b.y + a.z * b.z; }
f32 length(Vec3 a) noexcept { return std::sqrt(dot(a, a)); }
Vec3 cross(Vec3 a, Vec3 b) noexcept { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
Vec3 to_world(const Frame& f, Vec3 local) noexcept { return f.t * local.x + f.b * local.y + f.n * local.z; }

using Samples = std::array<Vec3, kFitNormals>;

Samples fibonacci(bool sphere) {
    Samples out{};
    for (u32 j = 0; j < kFitNormals; ++j) {
        const double z = sphere ? 1.0 - 2.0 * (j + 0.5) / kFitNormals : 1.0 - (j + 0.5) / kFitNormals;
        const double radius = std::sqrt(std::max(0.0, 1.0 - z * z));
        const double phi = j * 2.39996322972865332;   // golden angle
        out[j] = {f32(radius * std::cos(phi)), f32(radius * std::sin(phi)), f32(z)};
    }
    return out;
}

// Solves the n x n system a x = b in place by Gaussian elimination with partial pivoting.
template <class T, int N>
bool solve(T (&a)[N][N], T (&b)[N], int n) noexcept {
    for (int col = 0; col < n; ++col) {
        int pivot = col;
        for (int row = col + 1; row < n; ++row) {
            if (std::fabs(a[row][col]) > std::fabs(a[pivot][col])) pivot = row;
        }
        if (!(std::fabs(a[pivot][col]) > T(0))) return false;
        std::swap(a[col], a[pivot]);
        std::swap(b[col], b[pivot]);
        for (int row = col + 1; row < n; ++row) {
            const T factor = a[row][col] / a[col][col];
            for (int k = col; k < n; ++k) a[row][k] -= factor * a[col][k];
            b[row] -= factor * b[col];
        }
    }
    for (int row = n - 1; row >= 0; --row) {
        T sum = b[row];
        for (int k = row + 1; k < n; ++k) sum -= a[row][k] * b[k];
        b[row] = sum / a[row][row];
    }
    return true;
}

// E(n) ~ a + b.n by least squares over one sample set, as a 4 x 64 matrix applied to E.
struct LinearFit { f32 m[4][kFitNormals]{}; };

LinearFit linear_fit_for(const Samples& normals) {
    double ata[4][4] = {};
    for (const Vec3& n : normals) {
        const double row[4] = {1.0, n.x, n.y, n.z};
        for (int i = 0; i < 4; ++i) {
            for (int k = 0; k < 4; ++k) ata[i][k] += row[i] * row[k];
        }
    }
    LinearFit fit;
    for (int i = 0; i < 4; ++i) {
        double a[4][4];
        std::copy(&ata[0][0], &ata[0][0] + 16, &a[0][0]);
        double e[4] = {};
        e[i] = 1.0;
        solve(a, e, 4);   // column i of (A^T A)^-1
        for (u32 j = 0; j < kFitNormals; ++j) {
            const double row[4] = {1.0, normals[j].x, normals[j].y, normals[j].z};
            double v = 0.0;
            for (int k = 0; k < 4; ++k) v += e[k] * row[k];
            fit.m[i][j] = f32(v);   // (A^T A)^-1 is symmetric, so this is row i of the pseudo-inverse
        }
    }
    return fit;
}

struct LobeTerms { f32 p, q, s, dq, ds; };

LobeTerms lobe_terms(f32 r) noexcept {
    const f32 q = (1.0f - r) / (1.0f + r);
    const f32 dq = -2.0f / ((1.0f + r) * (1.0f + r));
    return {2.0f * r + 1.0f, q, (1.0f - q) * (2.0f * r + 2.0f), dq, -dq * (2.0f * r + 2.0f) + 2.0f * (1.0f - q)};
}

f32 lobe_shape(const LobeTerms& t, Vec3 d, Vec3 n) noexcept {
    const f32 h = (dot(d, n) + 1.0f) * 0.5f;
    return t.s * (h > 0.0f ? std::pow(h, t.p) : 0.0f) + t.q;
}

struct Lobe { f32 dc{}; f32 r{}; Vec3 d{0, 0, 1}; };

struct SampleSet {
    Samples local;
    LinearFit linear;
    RTable table;
};

RTable build_r_table(const Samples& local, const LinearFit& linear) {
    // Forward: ratio(r) for a lobe along +z, on a fine grid of r.
    constexpr u32 kSteps = 16384;
    std::vector<f32> ratio(kSteps + 1);
    for (u32 i = 0; i <= kSteps; ++i) {
        const f32 r = kMaxLobeR * f32(i) / f32(kSteps);
        const LobeTerms t = lobe_terms(r);
        f32 c[4] = {};
        for (u32 j = 0; j < kFitNormals; ++j) {
            const f32 e = lobe_shape(t, {0, 0, 1}, local[j]);
            for (int k = 0; k < 4; ++k) c[k] += linear.m[k][j] * e;
        }
        ratio[i] = std::sqrt(c[1] * c[1] + c[2] * c[2] + c[3] * c[3]) / c[0];
    }
    RTable table;
    table.max_ratio = ratio.back();
    u32 i = 0;
    for (u32 k = 0; k < kRTableSize; ++k) {
        const f32 want = table.max_ratio * f32(k) / f32(kRTableSize - 1);
        while (i + 1 < kSteps && ratio[i + 1] < want) ++i;
        const f32 span = ratio[i + 1] - ratio[i];
        const f32 u = span > 0.0f ? std::clamp((want - ratio[i]) / span, 0.0f, 1.0f) : 0.0f;
        table.r[k] = kMaxLobeR * (f32(i) + u) / f32(kSteps);
    }
    return table;
}

SampleSet make_set(bool sphere) {
    SampleSet set;
    set.local = fibonacci(sphere);
    set.linear = linear_fit_for(set.local);
    set.table = build_r_table(set.local, set.linear);
    return set;
}

const SampleSet& hemisphere_set() {
    static const SampleSet set = make_set(false);
    return set;
}
const SampleSet& sphere_set() {
    static const SampleSet set = make_set(true);
    return set;
}

f32 r_from_ratio(const RTable& table, f32 ratio) noexcept {
    if (!(ratio > 0.0f)) return 0.0f;
    const f32 x = std::min(ratio / table.max_ratio, 1.0f) * f32(kRTableSize - 1);
    const u32 i = std::min(u32(x), kRTableSize - 2);
    const f32 u = x - f32(i);
    return table.r[i] * (1.0f - u) + table.r[i + 1] * u;
}

f32 best_dc(const f32* e, const Vec3* normals, Vec3 d, f32 r) noexcept {
    const LobeTerms t = lobe_terms(r);
    f32 ge = 0.0f, gg = 0.0f;
    for (u32 j = 0; j < kFitNormals; ++j) {
        const f32 g = lobe_shape(t, d, normals[j]);
        ge += g * e[j];
        gg += g * g;
    }
    return gg > 0.0f ? std::max(0.0f, ge / gg) : 0.0f;
}

f32 lobe_cost(const f32* e, const Vec3* normals, const Lobe& lobe) noexcept {
    const LobeTerms t = lobe_terms(lobe.r);
    f32 cost = 0.0f;
    for (u32 j = 0; j < kFitNormals; ++j) {
        const f32 res = e[j] - lobe.dc * lobe_shape(t, lobe.d, normals[j]);
        cost += res * res;
    }
    return cost;
}

constexpr u32 kLmIterations = 24;
constexpr u32 kLmRetries = 8;

// Seeds from the linear fit and the r-table, then Levenberg-Marquardt over (DC, r, two direction
// offsets in the plane normal to d). Fixed iteration counts, so the HLSL port can mirror it.
Lobe fit_lobe(const f32* samples, const Vec3* normals, const Frame& frame, const SampleSet& set) noexcept {
    // Fit E / max E. The DC column of the Jacobian is O(1) and the r and direction columns are
    // O(DC), so on a dim texel the damping floor (relative to the largest diagonal) would freeze r
    // and the direction at their seeds.
    f32 peak = 0.0f;
    for (u32 j = 0; j < kFitNormals; ++j) peak = std::max(peak, samples[j]);
    if (!(peak > 0.0f)) return {};
    f32 e[kFitNormals];
    for (u32 j = 0; j < kFitNormals; ++j) e[j] = samples[j] / peak;

    f32 c[4] = {};
    for (u32 j = 0; j < kFitNormals; ++j) {
        for (int k = 0; k < 4; ++k) c[k] += set.linear.m[k][j] * e[j];
    }
    const Vec3 b = to_world(frame, {c[1], c[2], c[3]});
    const f32 b_length = length(b);
    // Three seeds: the linear fit's direction, the normal, and the brightest sample's normal; the
    // linear fit is poor when the lobe points away from the sampled hemisphere.
    Lobe lobe;
    f32 cost = 0.0f;
    const f32 seed_r = c[0] > 0.0f ? r_from_ratio(set.table, b_length / c[0]) : 0.0f;
    u32 brightest = 0;
    for (u32 j = 1; j < kFitNormals; ++j) {
        if (e[j] > e[brightest]) brightest = j;
    }
    const Vec3 seeds[3] = {b_length > 0.0f ? b * (1.0f / b_length) : frame.n, frame.n, normals[brightest]};
    for (int i = 0; i < 3; ++i) {
        Lobe seed;
        seed.d = seeds[i];
        seed.r = seed_r;
        seed.dc = best_dc(e, normals, seed.d, seed.r);
        const f32 seed_cost = lobe_cost(e, normals, seed);
        if (i == 0 || seed_cost < cost) {
            lobe = seed;
            cost = seed_cost;
        }
    }
    if (lobe.dc == 0.0f) return {};

    f32 lambda = 1e-3f;
    for (u32 it = 0; it < kLmIterations && cost > 0.0f; ++it) {
        const LobeTerms t = lobe_terms(lobe.r);
        const Frame around = frame_from_normal(lobe.d);
        f32 jtj[4][4] = {};
        f32 jtr[4] = {};
        for (u32 j = 0; j < kFitNormals; ++j) {
            const Vec3 n = normals[j];
            const f32 h = (dot(lobe.d, n) + 1.0f) * 0.5f;
            const f32 hp = h > 0.0f ? std::pow(h, t.p) : 0.0f;
            const f32 ln_h = h > 0.0f ? std::log(h) : 0.0f;
            const f32 hp_minus_1 = h > 0.0f ? hp / h : (t.p == 1.0f ? 1.0f : 0.0f);
            const f32 g = t.s * hp + t.q;
            const f32 res = e[j] - lobe.dc * g;
            const f32 slope = lobe.dc * t.s * t.p * hp_minus_1 * 0.5f;
            const f32 jac[4] = {g, lobe.dc * (t.ds * hp + t.s * hp * 2.0f * ln_h + t.dq), slope * dot(around.t, n),
                                slope * dot(around.b, n)};
            for (int a = 0; a < 4; ++a) {
                jtr[a] += jac[a] * res;
                for (int k = 0; k < 4; ++k) jtj[a][k] += jac[a] * jac[k];
            }
        }
        const f32 floor = 1e-6f * std::max({jtj[0][0], jtj[1][1], jtj[2][2], jtj[3][3]}) + 1e-30f;
        bool improved = false;
        for (u32 attempt = 0; attempt < kLmRetries && !improved; ++attempt) {
            f32 a[4][4];
            f32 step[4];
            for (int i = 0; i < 4; ++i) {
                for (int k = 0; k < 4; ++k) a[i][k] = jtj[i][k];
                a[i][i] += lambda * jtj[i][i] + floor;
                step[i] = jtr[i];
            }
            if (!solve(a, step, 4)) {
                lambda = std::min(lambda * 10.0f, 1e8f);
                continue;
            }
            Lobe next;
            next.dc = std::max(0.0f, lobe.dc + step[0]);
            next.r = std::clamp(lobe.r + step[1], 0.0f, kMaxLobeR);
            const Vec3 moved = lobe.d + around.t * step[2] + around.b * step[3];
            next.d = moved * (1.0f / length(moved));
            const f32 next_cost = lobe_cost(e, normals, next);
            if (next_cost < cost) {
                lobe = next;
                cost = next_cost;
                lambda = std::max(lambda * 0.1f, 1e-7f);
                improved = true;
            } else {
                lambda = std::min(lambda * 10.0f, 1e8f);
            }
        }
    }
    if (lobe.dc == 0.0f) return {};
    lobe.dc *= peak;
    return lobe;
}

// M[j][i] = w * saturate(dot(tap_i, n_j)) over the hemisphere normals, and its Gram matrix.
struct TapSystem { f32 m[kFitNormals][kGiTaps]{}; f32 gram[kGiTaps][kGiTaps]{}; };

const TapSystem& tap_system() {
    static const TapSystem system = [] {
        TapSystem s;
        const Samples& local = hemisphere_set().local;
        for (u32 j = 0; j < kFitNormals; ++j) {
            for (u32 i = 0; i < kGiTaps; ++i) {
                s.m[j][i] = kGiTapWeight * std::clamp(dot(kGiTapDirections[i], local[j]), 0.0f, 1.0f);
            }
        }
        for (u32 i = 0; i < kGiTaps; ++i) {
            for (u32 k = 0; k < kGiTaps; ++k) {
                double sum = 0.0;
                for (u32 j = 0; j < kFitNormals; ++j) sum += double(s.m[j][i]) * s.m[j][k];
                s.gram[i][k] = f32(sum);
            }
        }
        return s;
    }();
    return system;
}

// Least squares on the taps in `mask`, the rest held at zero; false when the system is singular.
bool solve_subset(const TapSystem& s, const f32 rhs[kGiTaps], u32 mask, f32 z[kGiTaps]) noexcept {
    int index[kGiTaps];
    int n = 0;
    for (u32 i = 0; i < kGiTaps; ++i) {
        z[i] = 0.0f;
        if (mask & (1u << i)) index[n++] = int(i);
    }
    f32 a[kGiTaps][kGiTaps] = {};
    f32 b[kGiTaps] = {};
    for (int i = 0; i < n; ++i) {
        for (int k = 0; k < n; ++k) a[i][k] = s.gram[index[i]][index[k]];
        b[i] = rhs[index[i]];
    }
    if (!solve(a, b, n)) return false;
    for (int i = 0; i < n; ++i) z[index[i]] = b[i];
    return true;
}

// Non-negative least squares by enumeration: the Gram matrix is positive definite, so the optimum is
// unique, and it is the unconstrained solution on its own support. Every support's solution with all
// taps positive is a candidate; the lowest cost wins. Unlike an active-set walk this does not depend on
// the path, which the GPU port (bake_fit.hlsl) would take with different last bits.
void fit_taps(const f32* e, f32 taps[kGiTaps]) noexcept {
    const TapSystem& s = tap_system();
    f32 rhs[kGiTaps] = {};
    for (u32 i = 0; i < kGiTaps; ++i) {
        for (u32 j = 0; j < kFitNormals; ++j) rhs[i] += s.m[j][i] * e[j];
    }
    f32 best_cost = 0.0f;   // the empty support: all taps 0
    std::fill(taps, taps + kGiTaps, 0.0f);
    for (u32 mask = 1; mask < (1u << kGiTaps); ++mask) {
        f32 z[kGiTaps];
        if (!solve_subset(s, rhs, mask, z)) continue;
        bool feasible = true;
        for (u32 i = 0; i < kGiTaps; ++i) feasible = feasible && (!(mask & (1u << i)) || z[i] > 0.0f);
        if (!feasible) continue;
        // |M z - e|^2 - |e|^2 = z.G z - 2 z.rhs
        f32 cost = 0.0f;
        for (u32 i = 0; i < kGiTaps; ++i) {
            f32 g = 0.0f;
            for (u32 k = 0; k < kGiTaps; ++k) g += s.gram[i][k] * z[k];
            cost += z[i] * (g - 2.0f * rhs[i]);
        }
        if (cost < best_cost) {
            best_cost = cost;
            std::copy(z, z + kGiTaps, taps);
        }
    }
}


constexpr f32 kPi = std::numbers::pi_v<f32>;
constexpr f32 kShBand0 = kPi * 0.282095f, kShBand1 = 2.0f * kPi / 3.0f, kShBand2 = kPi / 4.0f;

f32 sh9_irradiance(const f32 sh[9][3], int c, Vec3 n) noexcept {
    const f32 band1 = 0.488603f * (sh[1][c] * n.y + sh[2][c] * n.z + sh[3][c] * n.x);
    const f32 band2 = 1.092548f * (sh[4][c] * n.x * n.y + sh[5][c] * n.y * n.z + sh[7][c] * n.x * n.z)
                      + 0.315392f * sh[6][c] * (3.0f * n.z * n.z - 1.0f)
                      + 0.546274f * sh[8][c] * (n.x * n.x - n.y * n.y);
    return kShBand0 * sh[0][c] + kShBand1 * band1 + kShBand2 * band2;
}

}  // namespace

Frame frame_from_normal(Vec3 n) noexcept {
    const f32 sign = std::copysign(1.0f, n.z);
    const f32 a = -1.0f / (sign + n.z);
    const f32 b = n.x * n.y * a;
    return {{1.0f + sign * n.x * n.x * a, sign * b, -sign * n.x}, {b, sign + n.y * n.y * a, -n.y}, n};
}

Frame frame_from_tangent(Vec3 n, Vec3 tangent, f32 handedness) noexcept {
    const Vec3 t = tangent - n * dot(n, tangent);
    const f32 len = length(t);
    Frame frame = len > 1e-6f ? Frame{t * (1.0f / len), cross(n, t * (1.0f / len)), n} : frame_from_normal(n);
    if (handedness < 0.0f) frame.b = frame.b * -1.0f;
    return frame;
}

const std::array<Vec3, kFitNormals>& fit_normals_hemisphere() noexcept { return hemisphere_set().local; }
const std::array<Vec3, kFitNormals>& fit_normals_sphere() noexcept { return sphere_set().local; }

f32 gi4_evaluate(f32 dc, Vec3 dir, Vec3 normal) noexcept {
    if (!(dc > 0.0f)) return 0.0f;
    const Vec3 v = dir * dc;
    const f32 len = length(v);
    const f32 r = len / dc;
    const f32 p = 2.0f * r + 1.0f;
    const f32 q = (1.0f - r) / (1.0f + r);
    const f32 s = (1.0f - q) * (2.0f * r + 2.0f);
    f32 ndl = 0.5f;
    if (len > 0.0f) {
        const f32 x = v.x / len, y = v.y / len, z = v.z / len;
        ndl = (x * normal.x + y * normal.y + z * normal.z + 1.0f) * 0.5f;
    }
    return (s * std::pow(std::fabs(ndl), p) + q) * dc;
}

IrradianceSamples gi4_samples(const Texel4& texel, Vec3 geometric_normal) noexcept {
    const Frame frame = frame_from_normal(geometric_normal);
    const Samples& local = hemisphere_set().local;
    IrradianceSamples out{};
    for (u32 j = 0; j < kFitNormals; ++j) {
        const Vec3 n = to_world(frame, local[j]);
        for (int c = 0; c < 3; ++c) {
            out.e[j][c] = gi4_evaluate(texel.dc[c], {texel.dir[c][0], texel.dir[c][1], texel.dir[c][2]}, n);
        }
    }
    return out;
}

void gi4_to_slices(const Texel4& texel, f32 slices[4][3]) noexcept {
    for (int c = 0; c < 3; ++c) {
        slices[0][c] = texel.dc[c];
        slices[3][c] = (texel.dir[c][0] + 1.0f) * 0.5f;
        slices[1][c] = (texel.dir[c][1] + 1.0f) * 0.5f;
        slices[2][c] = (texel.dir[c][2] + 1.0f) * 0.5f;
    }
}

Texel4 gi4_from_slices(const f32 slices[4][3]) noexcept {
    Texel4 texel{};
    for (int c = 0; c < 3; ++c) {
        texel.dc[c] = slices[0][c];
        texel.dir[c][0] = 2.0f * slices[3][c] - 1.0f;
        texel.dir[c][1] = 2.0f * slices[1][c] - 1.0f;
        texel.dir[c][2] = 2.0f * slices[2][c] - 1.0f;
    }
    return texel;
}

const RTable& gi4_r_table() noexcept { return hemisphere_set().table; }

namespace {
FitTables make_fit_tables(const SampleSet& set) {
    FitTables t;
    t.normals = set.local;
    std::copy(&set.linear.m[0][0], &set.linear.m[0][0] + 4 * kFitNormals, &t.linear[0][0]);
    t.r_table = set.table;
    const TapSystem& taps = tap_system();
    std::copy(&taps.m[0][0], &taps.m[0][0] + kFitNormals * kGiTaps, &t.taps[0][0]);
    std::copy(&taps.gram[0][0], &taps.gram[0][0] + kGiTaps * kGiTaps, &t.gram[0][0]);
    t.sh_band_scale[0] = kShBand0;
    t.sh_band_scale[1] = kShBand1;
    t.sh_band_scale[2] = kShBand2;
    return t;
}
}  // namespace

const FitTables& fit_tables_sphere() noexcept {
    static const FitTables tables = make_fit_tables(sphere_set());
    return tables;
}

const FitTables& fit_tables() noexcept {
    static const FitTables tables = make_fit_tables(hemisphere_set());
    return tables;
}
f32 gi4_r_from_ratio(f32 ratio) noexcept { return r_from_ratio(hemisphere_set().table, ratio); }

f32 gi5_evaluate(const f32 taps[kGiTaps], Vec3 n) noexcept {
    f32 sum = 0.0f;
    for (u32 i = 0; i < kGiTaps; ++i) sum += taps[i] * std::clamp(dot(kGiTapDirections[i], n), 0.0f, 1.0f);
    return sum * kGiTapWeight;
}

IrradianceSamples gi5_samples(const Texel5& texel) noexcept {
    const Samples& local = hemisphere_set().local;
    IrradianceSamples out{};
    for (u32 j = 0; j < kFitNormals; ++j) {
        for (int c = 0; c < 3; ++c) {
            const f32 taps[kGiTaps] = {texel.tap[0][c], texel.tap[1][c], texel.tap[2][c], texel.tap[3][c], texel.tap[4][c]};
            out.e[j][c] = gi5_evaluate(taps, local[j]);
        }
    }
    return out;
}

namespace {
IrradianceSamples irradiance_in_frame(const f32 sh[9][3], const Frame& frame) noexcept {
    const Samples& local = hemisphere_set().local;
    IrradianceSamples out{};
    for (u32 j = 0; j < kFitNormals; ++j) {
        const Vec3 n = to_world(frame, local[j]);
        for (int c = 0; c < 3; ++c) out.e[j][c] = sh9_irradiance(sh, c, n);
    }
    return out;
}
}  // namespace

IrradianceSamples irradiance_from_sh9(const f32 sh[9][3], Vec3 normal, Vec3 tangent, bool tangent_space) {
    return irradiance_in_frame(sh, tangent_space ? frame_from_tangent(normal, tangent) : frame_from_normal(normal));
}

IrradianceSamples irradiance_from_sh9_tangent(const f32 sh[9][3], Vec3 normal, Vec3 tangent, f32 handedness) noexcept {
    return irradiance_in_frame(sh, frame_from_tangent(normal, tangent, handedness));
}

IrradianceSamples irradiance_from_sh9_sphere(const f32 sh[9][3]) noexcept {
    const Samples& local = sphere_set().local;
    IrradianceSamples out{};
    for (u32 j = 0; j < kFitNormals; ++j) {
        for (int c = 0; c < 3; ++c) out.e[j][c] = sh9_irradiance(sh, c, local[j]);
    }
    return out;
}

Texel4 fit_gi4(const IrradianceSamples& samples, Vec3 geometric_normal) {
    const SampleSet& set = hemisphere_set();
    const Frame frame = frame_from_normal(geometric_normal);
    Vec3 normals[kFitNormals];
    for (u32 j = 0; j < kFitNormals; ++j) normals[j] = to_world(frame, set.local[j]);
    Texel4 texel{};
    for (int c = 0; c < 3; ++c) {
        f32 e[kFitNormals];
        for (u32 j = 0; j < kFitNormals; ++j) e[j] = samples.e[j][c];
        const Lobe lobe = fit_lobe(e, normals, frame, set);
        texel.dc[c] = lobe.dc;
        texel.dir[c][0] = lobe.d.x * lobe.r;
        texel.dir[c][1] = lobe.d.y * lobe.r;
        texel.dir[c][2] = lobe.d.z * lobe.r;
    }
    // The shader skips a channel whose DC is 0 (ps_09.ll:2644), so its direction is free. Stock
    // writes a direction close to the other channels' there; a flat 0.5 slice instead breaks the
    // BC6H block's shared colour line and costs the lit channels precision. Use the lit mean.
    f32 mean[3] = {};
    int lit = 0;
    for (int c = 0; c < 3; ++c) {
        if (!(texel.dc[c] > 0.0f)) continue;
        ++lit;
        for (int k = 0; k < 3; ++k) mean[k] += texel.dir[c][k];
    }
    if (lit == 0 || lit == 3) return texel;
    for (int c = 0; c < 3; ++c) {
        if (texel.dc[c] > 0.0f) continue;
        for (int k = 0; k < 3; ++k) texel.dir[c][k] = mean[k] / f32(lit);
    }
    return texel;
}

Texel5 fit_gi5(const IrradianceSamples& samples) {
    Texel5 texel{};
    for (int c = 0; c < 3; ++c) {
        f32 e[kFitNormals];
        for (u32 j = 0; j < kFitNormals; ++j) e[j] = samples.e[j][c];
        f32 taps[kGiTaps];
        fit_taps(e, taps);
        for (u32 i = 0; i < kGiTaps; ++i) texel.tap[i][c] = taps[i];
    }
    return texel;
}

AoTexel fit_ao(f32 visibility, Vec3 bent) noexcept {
    AoTexel t;
    t.ao0[0] = std::clamp(visibility, 0.0f, 1.0f);
    t.ao0[1] = std::clamp(0.5f - 0.5f * bent.y, 0.0f, 1.0f);
    t.ao1[0] = std::clamp(0.5f + 0.5f * bent.z, 0.0f, 1.0f);
    t.ao1[1] = std::clamp(0.5f - 0.5f * bent.x, 0.0f, 1.0f);
    return t;
}

Vec3 ao_bent(const AoTexel& t) noexcept {
    return {1.0f - 2.0f * t.ao1[1], 1.0f - 2.0f * t.ao0[1], 2.0f * t.ao1[0] - 1.0f};
}

f32 ao_occlusion(const AoTexel& t, Vec3 p, f32 k) noexcept {
    const f32 occ = t.ao0[0] + (2.0f * t.ao1[0] - 1.0f) * (2.0f * p.z * k - 1.0f)
                    + ((1.0f - 2.0f * t.ao1[1]) * p.x + (1.0f - 2.0f * t.ao0[1]) * p.y) * k;
    return std::clamp(occ, 0.0f, 1.0f);
}

IrradianceSamples volume_samples(const VolumeProbe& probe) noexcept {
    const Samples& local = sphere_set().local;
    IrradianceSamples out{};
    for (int c = 0; c < 3; ++c) {
        const Vec3 d{2.0f * probe.c[c][3] - 1.0f, 2.0f * probe.c[c][1] - 1.0f, 2.0f * probe.c[c][2] - 1.0f};
        for (u32 j = 0; j < kFitNormals; ++j) out.e[j][c] = gi4_evaluate(probe.c[c][0], d, local[j]);
    }
    return out;
}

VolumeProbe fit_volume_probe(const IrradianceSamples& samples) noexcept {
    const SampleSet& set = sphere_set();
    const Frame identity{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
    VolumeProbe probe{};
    for (int c = 0; c < 3; ++c) {
        f32 e[kFitNormals];
        for (u32 j = 0; j < kFitNormals; ++j) e[j] = samples.e[j][c];
        const Lobe lobe = fit_lobe(e, set.local.data(), identity, set);
        probe.c[c][0] = lobe.dc;
        probe.c[c][1] = 0.5f + 0.5f * lobe.d.y * lobe.r;
        probe.c[c][2] = 0.5f + 0.5f * lobe.d.z * lobe.r;
        probe.c[c][3] = 0.5f + 0.5f * lobe.d.x * lobe.r;
        probe.diffuse[c] = kVolumeDiffusePerC0 * lobe.dc;
    }
    return probe;
}

GiEncodingKind level_gi_encoding(const BakeInputs& inputs) { return inputs.encoding; }

u8 gi_slices_of(GiEncodingKind kind) { return kind == GiEncodingKind::Five ? 5 : 4; }

u8 instance_gi_slices(const BakeInputs& inputs, const BakeInstance& instance) {
    for (u32 i = 0; i < instance.ref_count; ++i) {
        const u32 ref = instance.first_ref + i;
        if (ref >= inputs.refs.size() || inputs.refs[ref].mesh >= inputs.meshes.size()) continue;
        const BakeMesh& mesh = inputs.meshes[inputs.refs[ref].mesh];
        for (const MaterialRange& r : mesh.ranges) {
            if (r.material < inputs.materials.size() && inputs.materials[r.material].gi_slices != 0) return inputs.materials[r.material].gi_slices;
        }
    }
    return gi_slices_of(inputs.encoding);
}

GiEncodingKind model_gi_encoding(const BakeInputs& inputs, u64 model) {
    for (const BakeInstance& instance : inputs.instances) {
        if (instance.model != model) continue;
        for (u32 i = 0; i < instance.ref_count; ++i) {
            const u32 ref = instance.first_ref + i;
            if (ref >= inputs.refs.size() || inputs.refs[ref].mesh >= inputs.meshes.size()) continue;
            const BakeMesh& mesh = inputs.meshes[inputs.refs[ref].mesh];
            if (mesh.reads_lightmap) return mesh.encoding;
        }
    }
    return level_gi_encoding(inputs);
}

}  // namespace echo::bakes
