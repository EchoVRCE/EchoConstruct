// NOTICE: parts of this file are adapted from, or describe, Echo VR's shaders, solely for interoperability (an
// accurate material preview). They are not original EchoConstruct work and this file is excluded from
// EchoConstruct's MIT licence. All rights belong to their respective owners (Echo VR's developer and publisher); no
// ownership is claimed, EchoConstruct is not affiliated with or endorsed by them, and the adapted parts will be
// removed on a rights holder's request. See NOTICE and LICENSE.
#include <echo/renderer/baked_gi.hpp>

#include <algorithm>
#include <cmath>

namespace echo::render {
namespace {

// ps_09.ll:2597-2645. The three direction slices are [0,1]-encoded; slice 0 is not.
constexpr f32 decode_axis(f32 slice) noexcept { return 2.0f * slice - 1.0f; }

}  // namespace

GiEncoding gi_encoding(u32 slices_per_set) noexcept {
    switch (slices_per_set) {
        case kGiOnlySlicesPerSet: return GiEncoding::Irradiance;
        case 4: return GiEncoding::DirectionalFour;
        case 5: return GiEncoding::BasisFive;
        default: return GiEncoding::Unknown;
    }
}

GiLobe gi_decode_lobe(const GiChannelSlices& s) noexcept {
    GiLobe lobe;
    lobe.dc = s.t0;
    if (!(s.t0 > 0.0f)) return lobe;   // ps_09.ll:2644 -- `fcmp ogt`, so a NaN DC yields E = 0 too

    // Axis order (3, 1, 2): slice 3 -> x, slice 1 -> y, slice 2 -> z. ps_09.ll:2645-2660.
    lobe.direction = {s.t0 * decode_axis(s.t3), s.t0 * decode_axis(s.t1), s.t0 * decode_axis(s.t2)};
    lobe.length = std::sqrt(lobe.direction.x * lobe.direction.x
                            + lobe.direction.y * lobe.direction.y
                            + lobe.direction.z * lobe.direction.z);
    lobe.r = lobe.length / lobe.dc;                    // :2666-2667 -- by DC, not by length
    lobe.p = 2.0f * lobe.r + 1.0f;                     // :2665-2666
    lobe.q = (1.0f - lobe.r) / (1.0f + lobe.r);        // :2668-2670
    lobe.s = (1.0f - lobe.q) * (2.0f * lobe.r + 2.0f); // :2671-2673
    return lobe;
}

f32 gi_evaluate_lobe(const GiLobe& lobe, Vec3 normal) noexcept {
    if (!(lobe.dc > 0.0f)) return 0.0f;

    // ★ THE GUARD COVERS THE NORMALISE AND NOTHING ELSE, and that is deliberate. Short-circuiting
    //   the whole function to `dc` on a zero-length direction would make the isotropic check below
    //   pass without evaluating one line of the lobe -- so an implementation that normalised r by
    //   `length` instead of by `dc` would score green on the check written to catch exactly that.
    //   Here `r`, `p`, `q` and `s` are still the ones `gi_decode_lobe` produced, and the arithmetic
    //   still runs; only `ndl` is supplied, because `V/|V|` has no limit at zero while `E` does
    //   (`s` -> 0 with `|ndl|^p` bounded, so `E` -> `q*dc` = `dc` for any approach direction).
    f32 ndl = 0.5f;
    if (lobe.length > 0.0f) {
        // ★ THREE DIVISIONS, THEN THE DOT -- which is what :2658-2660 emits (`fdiv` per component,
        //   then `Dot3`), NOT a reciprocal multiplied through and not `dot(V, N) / |V|`. All three
        //   are the same value in real arithmetic and three different values in float, and this
        //   file is the oracle a per-pixel compare against the shader is judged by.
        const f32 x = lobe.direction.x / lobe.length;
        const f32 y = lobe.direction.y / lobe.length;
        const f32 z = lobe.direction.z / lobe.length;
        ndl = (x * normal.x + y * normal.y + z * normal.z + 1.0f) * 0.5f;   // :2661-2663
    }
    return (lobe.s * std::pow(std::fabs(ndl), lobe.p) + lobe.q) * lobe.dc;   // :2674-2679
}

f32 gi_lobe_channel(const GiChannelSlices& s, Vec3 normal) noexcept {
    return gi_evaluate_lobe(gi_decode_lobe(s), normal);
}

bool gi_lobe_isotropic_is_dc() noexcept {
    // The check `recon/shader_math/gi_lobe_example.py` asserts, executed here so it gates this
    // build rather than a script nobody runs. Three DC magnitudes, because the invariant is exact
    // equality and a single one could pass on a coincidence of rounding.
    const Vec3 normals[] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, 0, -1}};
    for (const f32 dc : {0.25f, 1.0f, 7.5f}) {
        const GiChannelSlices flat{dc, 0.5f, 0.5f, 0.5f};
        for (const Vec3& n : normals) {
            if (gi_lobe_channel(flat, n) != dc) return false;
        }
    }
    return true;
}

// ★ THESE WERE READ BY FOLLOWING EACH TAP'S SSA CHAIN -- `fmul` on TANGENT.x, then the two `FMad`s
//   whose addend is the previous result -- and NOT by scanning the lines around each sample for
//   things that look like literals. The window scan is what I wrote first, and it silently mixed
//   literals between adjacent taps: the vectors it produced were wrong in the fourth decimal and
//   came out 1.0001 long, which I nearly reported as evidence of truncated source constants. The
//   chain read gives |d| == 1.000000 on all five. The length check is the only reason the bad
//   extraction did not ship.  `[VERIFIED: _q2_4E7E_v00_ps.ll.txt:2139, 2313, 2490, 2667, 2844]`
constexpr GiBasisDirection kGiBasis[kGiBasisTaps] = {
    { 0.839526355f, -0.534037054f, 0.100000001f},
    {-0.247647554f,  0.921233237f, 0.300000042f},
    {-0.399156392f, -0.768553317f, 0.500000000f},
    { 0.670809269f,  0.244979382f, 0.700000107f},
    {-0.402912945f,  0.166315958f, 0.900000095f},
};

const GiBasisDirection& gi_basis_direction(u32 tap) noexcept {
    return kGiBasis[tap < kGiBasisTaps ? tap : kGiBasisTaps - 1];
}

GiTangentFrame gi_tangent_frame(Vec3 tangent, f32 handedness, Vec3 normal) noexcept {
    // cross(NORMAL, TANGENT) * TANGENT.w -- :920-929, in that operand order.
    const Vec3 c{normal.y * tangent.z - normal.z * tangent.y,
                 normal.z * tangent.x - normal.x * tangent.z,
                 normal.x * tangent.y - normal.y * tangent.x};
    return {tangent, {c.x * handedness, c.y * handedness, c.z * handedness}, normal};
}

Vec3 gi_basis_direction_world(u32 tap, const GiTangentFrame& frame) noexcept {
    const GiBasisDirection& d = gi_basis_direction(tap);
    return {d.t * frame.tangent.x + d.b * frame.bitangent.x + d.n * frame.normal.x,
            d.t * frame.tangent.y + d.b * frame.bitangent.y + d.n * frame.normal.y,
            d.t * frame.tangent.z + d.b * frame.bitangent.z + d.n * frame.normal.z};
}

f32 gi_basis_channel(const f32 taps[kGiBasisTaps], const GiTangentFrame& frame,
                     Vec3 shading_normal) noexcept {
    f32 sum = 0.0f;
    for (u32 i = 0; i < kGiBasisTaps; ++i) {
        const Vec3 d = gi_basis_direction_world(i, frame);
        const f32  dot = d.x * shading_normal.x + d.y * shading_normal.y + d.z * shading_normal.z;
        // A REAL saturate: this argument is a raw cosine over the whole sphere. :2159, DXIL op 7.
        const f32 ndl = dot < 0.0f ? 0.0f : (dot > 1.0f ? 1.0f : dot);
        sum += taps[i] * ndl;
    }
    return sum * kGiBasisTapWeight;   // :2154-2156, one weight for all five taps
}

bool gi_basis_flat_is_n() noexcept {
    // Several tangents and several normals, because the invariant is "for ANY tangent" and a single
    // frame could satisfy it by accident. The expected value is the sum of the `n` coefficients,
    // taken from the table rather than written as 2.5 -- a hard-coded total would survive an edit
    // to the table it is supposed to be checking.
    f32 expect = 0.0f;
    for (u32 i = 0; i < kGiBasisTaps; ++i) expect += kGiBasis[i].n;
    expect *= kGiBasisTapWeight;

    const Vec3 normals[] = {{0, 1, 0}, {1, 0, 0}, {0, 0, -1}, {0.6f, 0.8f, 0.0f}};
    const Vec3 tangents[] = {{1, 0, 0}, {0, 0, 1}, {0.8f, -0.6f, 0.0f}};
    const f32  unit[kGiBasisTaps] = {1, 1, 1, 1, 1};
    for (const Vec3& n : normals) {
        for (const Vec3& t0 : tangents) {
            // Re-orthogonalise the tangent against this normal; a tangent that is not perpendicular
            // to N is not a frame the shader would ever be handed, and testing one would be testing
            // the wrong thing.
            const f32  d = t0.x * n.x + t0.y * n.y + t0.z * n.z;
            const Vec3 t{t0.x - d * n.x, t0.y - d * n.y, t0.z - d * n.z};
            const f32  len = std::sqrt(t.x * t.x + t.y * t.y + t.z * t.z);
            if (len < 1e-4f) continue;
            const Vec3 tn{t.x / len, t.y / len, t.z / len};
            for (const f32 w : {1.0f, -1.0f}) {
                const f32 got = gi_basis_channel(unit, gi_tangent_frame(tn, w, n), n);
                if (std::fabs(got - expect) > 1e-6f) return false;
            }
        }
    }
    return true;
}

// ★ THE ACCUMULATION IS PER TAP, IN THE SHADER'S GROUPING, NOT THE ALGEBRAICALLY-EQUAL FACTORED
//   FORM. The shader multiplies each tap by the whole diffuse product and then sums (:2281-2301,
//   accumulated at :2469); pulling the constants out of the loop and multiplying the basis sum by
//   them once is the same value in real arithmetic and a different one in float. `gi_basis_channel`
//   IS the factored form and is kept as a named helper -- `tests/lighting_main.cpp` measures the
//   gap between the two rather than asserting there is none.
GiDiffuse gi_diffuse_basis5(const f32 red[kGiBasisTaps], const f32 green[kGiBasisTaps],
                            const f32 blue[kGiBasisTaps], const GiTangentFrame& frame,
                            Vec3 shading_normal, GiDiffuse albedo, GiDiffuse world_ambient,
                            f32 occlusion) noexcept {
    const f32*const taps[3] = {red, green, blue};
    const f32       alb[3] = {albedo.r, albedo.g, albedo.b};
    const f32       amb[3] = {world_ambient.r, world_ambient.g, world_ambient.b};
    f32             out[3] = {0.0f, 0.0f, 0.0f};
    for (u32 i = 0; i < kGiBasisTaps; ++i) {
        const Vec3 d = gi_basis_direction_world(i, frame);
        const f32  dot = d.x * shading_normal.x + d.y * shading_normal.y + d.z * shading_normal.z;
        const f32  ndl = dot < 0.0f ? 0.0f : (dot > 1.0f ? 1.0f : dot);
        for (u32 c = 0; c < 3; ++c) {
            // ((albedo * 1/PI) * (k_world_ambient * occlusion)) * ndl -- :2281-2283's exact order.
            const f32 diffuse = (alb[c] * kInversePi) * (amb[c] * occlusion) * ndl;
            out[c] += kGiBasisTapWeight * taps[c][i] * diffuse;
        }
    }
    return {out[0], out[1], out[2]};
}

f32 gi_ggx_alpha(f32 roughness) noexcept {
    const f32 a = roughness * roughness;                       // :2158
    return a > kGiGgxAlphaFloor ? a : kGiGgxAlphaFloor;        // :2159, FMax
}

namespace {

f32 dot3(Vec3 a, Vec3 b) noexcept { return a.x * b.x + a.y * b.y + a.z * b.z; }
f32 saturate(f32 v) noexcept { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); }

// The shader normalises with Rsqrt then three muls (:2188-2190, :2194-2196), not with a divide.
Vec3 normalise_rsqrt(Vec3 v) noexcept {
    const f32 inv = 1.0f / std::sqrt(dot3(v, v));
    return {v.x * inv, v.y * inv, v.z * inv};
}

// One Schlick-GGX lambda term: 1 / (x + sqrt(x^2*(1-k) + k)). :2204-2209 and :2210-2215.
f32 smith_visibility(f32 x, f32 k, f32 one_minus_k) noexcept {
    return 1.0f / (std::sqrt(x * x * one_minus_k + k) + x);
}

}  // namespace

GiGgxTerms gi_ggx_terms(Vec3 light_dir, const GiGgxSurface& s) noexcept {
    GiGgxTerms t;
    t.ndl = saturate(dot3(light_dir, s.normal));               // :2158, the pre-branch N.L

    const Vec3 h = normalise_rsqrt({s.view.x + light_dir.x, s.view.y + light_dir.y,
                                    s.view.z + light_dir.z});
    const f32  ndh = saturate(dot3(s.normal, h));
    const f32  ndl = saturate(dot3(s.normal, light_dir));
    const f32  ndv = saturate(dot3(s.normal, s.view));

    const f32 a2 = s.alpha * s.alpha;                          // :2198
    const f32 k = (s.alpha * 0.5f + 0.5f) * (s.alpha * 0.5f + 0.5f);   // :2200-2202
    const f32 one_minus_k = 1.0f - k;                          // :2203

    t.vis_l = smith_visibility(ndl, k, one_minus_k);
    t.vis_v = smith_visibility(ndv, k, one_minus_k);

    // Isotropic Trowbridge-Reitz. The anisotropic sibling at :2214-2246 is unreachable; see the
    // header. :2216-2222, in this operand order.
    const f32 denom = (a2 - 1.0f) * (ndh * ndh) + 1.0f;
    t.d = a2 / (denom * denom * kGiPi);

    // Schlick, on L.H rather than V.H -- the shader spells `Dot3(d_i, H)` at :2255. The two are
    // equal for an exact half vector and are NOT equal once either has been rounded, so the
    // operand the shader names is the one used. `pow` is Exp(Log(x)*5), base-2. :2258-2260.
    const f32 ldh = saturate(dot3(light_dir, h));
    const f32 fresnel_scale = std::pow(1.0f - ldh, 5.0f);
    t.fresnel = {s.f0.r + (1.0f - s.f0.r) * fresnel_scale,
                 s.f0.g + (1.0f - s.f0.g) * fresnel_scale,
                 s.f0.b + (1.0f - s.f0.b) * fresnel_scale};

    // "Does this surface have any specular at all", scaled so any non-trivial F0 saturates. :2267.
    t.mask = saturate(s.f0.r * kGiSpecularMaskScale + s.f0.g * kGiSpecularMaskScale
                      + s.f0.b * kGiSpecularMaskScale);
    return t;
}

GiDiffuse gi_ggx_specular(Vec3 light_dir, const GiGgxSurface& s) noexcept {
    const GiGgxTerms t = gi_ggx_terms(light_dir, s);
    const f32        common = t.vis_l * t.d * t.vis_v * t.ndl * t.mask;   // :2247-2249, 2269-2270
    return {common * t.fresnel.r, common * t.fresnel.g, common * t.fresnel.b};
}

GiDiffuse gi_ambient_basis5(const f32 red[kGiBasisTaps], const f32 green[kGiBasisTaps],
                            const f32 blue[kGiBasisTaps], const GiTangentFrame& frame,
                            const GiGgxSurface& surface, GiDiffuse albedo,
                            GiDiffuse world_ambient, GiDiffuse world_ambient_spec,
                            f32 occlusion) noexcept {
    const f32*const taps[3] = {red, green, blue};
    const f32       alb[3] = {albedo.r, albedo.g, albedo.b};
    const f32       amb[3] = {world_ambient.r, world_ambient.g, world_ambient.b};
    const f32       ambs[3] = {world_ambient_spec.r, world_ambient_spec.g, world_ambient_spec.b};

    f32 out[3] = {0.0f, 0.0f, 0.0f};
    for (u32 i = 0; i < kGiBasisTaps; ++i) {
        const Vec3      d = gi_basis_direction_world(i, frame);
        const f32       ndl = saturate(dot3(d, surface.normal));
        const GiDiffuse spec = gi_ggx_specular(d, surface);
        const f32       s[3] = {spec.r, spec.g, spec.b};
        for (u32 c = 0; c < 3; ++c) {
            const f32 diffuse = (alb[c] * kInversePi) * (amb[c] * occlusion) * ndl;   // :2281-2283
            out[c] += kGiBasisTapWeight * taps[c][i] * (s[c] * ambs[c] + diffuse);    // :2299-2301
        }
    }
    return {out[0], out[1], out[2]};
}

GiBlocker gi_blocker(const GiLinks& links) noexcept {
    if (!links.gi_page) return GiBlocker::NoGiPage;
    if (!links.linear_hdr) return GiBlocker::AtlasNotLinearHdr;
    if (links.encoding == GiEncoding::Unknown) return GiBlocker::EncodingUnknown;
    // ★ `BasisFive` is NO LONGER A BLOCKER for the diffuse term. Both encodings' diffuse halves are
    //   now transcribed -- the 4-slice exponentiated-cosine lobe and the 5-basis weighted N.L sum.
    //   What is still untranscribed on the 5-basis path is its SPECULAR half (a full analytic GGX
    //   per tap), and on the 4-slice path the equivalent gap is `ComputeSHContribution`'s 3-basis
    //   specular. Both paths are therefore diffuse-only by exactly the same amount, which is why
    //   neither is refused for it: refusing one and not the other would have been a statement about
    //   this lane's reading order, not about the data.
    if (!links.uv_pool) return GiBlocker::NoLightmapUvPool;
    // One set means LIGHTUV.z is 0 and there is nothing left to resolve. Any other count -- 0
    // included, which would mean the ratio produced no sets at all -- leaves the choice open.
    if (links.sets != 1) return GiBlocker::SetIndexUnresolved;
    return GiBlocker::None;
}

std::string_view gi_blocker_reason(GiBlocker b) noexcept {
    switch (b) {
        case GiBlocker::None:
            return "all four links close: the diffuse GI term can run on this level";
        case GiBlocker::NoGiPage:
            return "no lightmap page carries a GI id. The engine's own defaults "
                   "(gi_lightmap_default) have never been located -- only readers, never a writer "
                   "-- so there is nothing to substitute";
        case GiBlocker::AtlasNotLinearHdr:
            return "the GI texture is not BC6H_UF16 with 1 mip and is_srgb 0, which every one of "
                   "the 26 populated pages is. Something has been read wrong";
        case GiBlocker::EncodingUnknown:
            return "GI.array_size / AO.array_size did not divide evenly, so the slice rule is "
                   "neither 4 nor 5 and is not guessed";
        case GiBlocker::EncodingBasisFive:
            return "UNREACHABLE since the 5-basis diffuse term was transcribed: both encodings are "
                   "implemented, each diffuse-only. Kept as a value so a future encoding that is "
                   "genuinely unimplemented has somewhere to land rather than being folded into "
                   "EncodingUnknown";
        case GiBlocker::NoLightmapUvPool:
            return "the level's per-vertex LIGHTUV pool is absent or does not satisfy its size "
                   "law, so there are no atlas coordinates to sample at";
        case GiBlocker::SetIndexUnresolved:
            return "LIGHTUV.z -- the per-instance lightmap SET index -- is not in the shipped level "
                   "data. Swept every field of all six CGStaticInstanceResource tables against "
                   "max(value) == sets-1 over 20 multi-set levels: 0 scored above 2 of 20. The "
                   "meshinstancebindings table that would carry it is count 0 on 635/635 files. "
                   "A guess still samples successfully and still lights the room from next door";
    }
    return "";
}

GiDiffuse gi_diffuse(const GiChannelSlices& red, const GiChannelSlices& green,
                     const GiChannelSlices& blue, Vec3 normal, GiDiffuse albedo,
                     GiDiffuse world_ambient, f32 occlusion) noexcept {
    const f32 common = occlusion * kInversePi;
    return {common * albedo.r * world_ambient.r * gi_lobe_channel(red, normal),
            common * albedo.g * world_ambient.g * gi_lobe_channel(green, normal),
            common * albedo.b * world_ambient.b * gi_lobe_channel(blue, normal)};
}

VolumeMatrix volume_world_to_unit(Vec3 c, Quat q, Vec3 h) noexcept {
    // As in the engine: the rotation's rows are the OBB axes in world space.
    const f32 r[9] = {
        1.0f - 2.0f * (q.y * q.y + q.z * q.z), 2.0f * (q.x * q.y + q.w * q.z), 2.0f * (q.x * q.z - q.w * q.y),
        2.0f * (q.x * q.y - q.w * q.z), 1.0f - 2.0f * (q.x * q.x + q.z * q.z), 2.0f * (q.y * q.z + q.w * q.x),
        2.0f * (q.x * q.z + q.w * q.y), 2.0f * (q.y * q.z - q.w * q.x), 1.0f - 2.0f * (q.x * q.x + q.y * q.y),
    };
    const f32 inv[3] = {1.0f / h.x, 1.0f / h.y, 1.0f / h.z};
    VolumeMatrix out;
    for (int row = 0; row < 3; ++row)
        for (int col = 0; col < 3; ++col) out.m[row * 4 + col] = r[col * 3 + row] * inv[col];
    for (int col = 0; col < 3; ++col)
        out.m[12 + col] = -(c.x * r[col * 3] + c.y * r[col * 3 + 1] + c.z * r[col * 3 + 2]) * inv[col];
    out.m[15] = 1.0f;
    return out;
}

Vec3 volume_unit(const VolumeMatrix& v, Vec3 p) noexcept {
    const f32* m = v.m;
    return {p.x * m[0] + p.y * m[4] + p.z * m[8] + m[12],
            p.x * m[1] + p.y * m[5] + p.z * m[9] + m[13],
            p.x * m[2] + p.y * m[6] + p.z * m[10] + m[14]};
}

Vec3 volume_uvw(const VolumeMatrix& v, Vec3 p) noexcept {
    const Vec3 u = volume_unit(v, p);
    return {u.x * 0.5f + 0.5f, u.y * 0.5f + 0.5f, u.z * 0.5f + 0.5f};
}

Vec3 volume_probe_position(Vec3 c, Quat q, Vec3 h, u32 nx, u32 ny, u32 nz,
                           u32 ix, u32 iy, u32 iz) noexcept {
    const f32 lx = h.x * ((2.0f * ix + 1.0f) / nx - 1.0f);
    const f32 ly = h.y * ((2.0f * iy + 1.0f) / ny - 1.0f);
    const f32 lz = h.z * ((2.0f * iz + 1.0f) / nz - 1.0f);
    const Vec3 ax{1.0f - 2.0f * (q.y * q.y + q.z * q.z), 2.0f * (q.x * q.y + q.w * q.z), 2.0f * (q.x * q.z - q.w * q.y)};
    const Vec3 ay{2.0f * (q.x * q.y - q.w * q.z), 1.0f - 2.0f * (q.x * q.x + q.z * q.z), 2.0f * (q.y * q.z + q.w * q.x)};
    const Vec3 az{2.0f * (q.x * q.z + q.w * q.y), 2.0f * (q.y * q.z - q.w * q.x), 1.0f - 2.0f * (q.x * q.x + q.y * q.y)};
    return {c.x + ax.x * lx + ay.x * ly + az.x * lz,
            c.y + ax.y * lx + ay.y * ly + az.y * lz,
            c.z + ax.z * lx + ay.z * ly + az.z * lz};
}

namespace {

struct AxisTaps {
    u32 lo{}, hi{};
    f32 w{};   // weight of `hi`
};

AxisTaps axis_taps(f32 coord, u32 n) noexcept {
    const f32 t = std::clamp(coord, 0.0f, 1.0f) * static_cast<f32>(n) - 0.5f;
    const f32 f = std::floor(t);
    const i64 i = static_cast<i64>(f);
    const auto clamp_index = [n](i64 k) { return static_cast<u32>(std::clamp<i64>(k, 0, static_cast<i64>(n) - 1)); };
    return {clamp_index(i), clamp_index(i + 1), t - f};
}

void accumulate(VolumeTexel& acc, const VolumeTexel& t, f32 w) noexcept {
    for (int i = 0; i < 4; ++i) {
        acc.irradiance[i].r += w * t.irradiance[i].r;
        acc.irradiance[i].g += w * t.irradiance[i].g;
        acc.irradiance[i].b += w * t.irradiance[i].b;
    }
    acc.dirshadow += w * t.dirshadow;
    acc.lightshadow += w * t.lightshadow;
}

}  // namespace

VolumeTexel volume_sample(const VolumeField& f, Vec3 uvw) noexcept {
    VolumeTexel acc;
    acc.dirshadow = acc.lightshadow = 0.0f;
    if (f.nx == 0 || f.ny == 0 || f.nz == 0 || f.texels.size() < std::size_t{f.nx} * f.ny * f.nz) return acc;
    const AxisTaps x = axis_taps(uvw.x, f.nx), y = axis_taps(uvw.y, f.ny), z = axis_taps(uvw.z, f.nz);
    for (int k = 0; k < 8; ++k) {
        const u32 ix = (k & 1) ? x.hi : x.lo, iy = (k & 2) ? y.hi : y.lo, iz = (k & 4) ? z.hi : z.lo;
        const f32 w = ((k & 1) ? x.w : 1.0f - x.w) * ((k & 2) ? y.w : 1.0f - y.w) * ((k & 4) ? z.w : 1.0f - z.w);
        if (w == 0.0f) continue;
        accumulate(acc, f.texels[(std::size_t{iz} * f.ny + iy) * f.nx + ix], w);
    }
    return acc;
}

GiDiffuse volume_irradiance(const VolumeTexel& t, Vec3 n) noexcept {
    const GiDiffuse* s = t.irradiance;
    return {gi_lobe_channel({s[0].r, s[1].r, s[2].r, s[3].r}, n),
            gi_lobe_channel({s[0].g, s[1].g, s[2].g, s[3].g}, n),
            gi_lobe_channel({s[0].b, s[1].b, s[2].b, s[3].b}, n)};
}

GiDiffuse volume_ambient(const VolumeTexel& t, Vec3 n, GiDiffuse albedo, GiDiffuse look, f32 intensity) noexcept {
    const GiDiffuse e = volume_irradiance(t, n);
    return {intensity * albedo.r * (e.r * kInversePi) * look.r,
            intensity * albedo.g * (e.g * kInversePi) * look.g,
            intensity * albedo.b * (e.b * kInversePi) * look.b};
}

f32 volume_density(Vec3 step) noexcept { return 1.0f / (step.x * step.y * step.z); }

f32 volume_distance2(const VolumeCandidate& v, Vec3 p) noexcept {
    const Vec3 u = volume_unit(v.to_unit, p);
    const bool inside = u.x >= -1.0f && u.y >= -1.0f && u.z >= -1.0f && u.x <= 1.0f && u.y <= 1.0f && u.z <= 1.0f;
    if (inside) return 0.0f;
    const f32 dx = (u.x - std::clamp(u.x, -1.0f, 1.0f)) * v.half_extents.x;
    const f32 dy = (u.y - std::clamp(u.y, -1.0f, 1.0f)) * v.half_extents.y;
    const f32 dz = (u.z - std::clamp(u.z, -1.0f, 1.0f)) * v.half_extents.z;
    return dy * dy + dx * dx + dz * dz;   // the engine's summation order
}

i64 select_volume(std::span<const VolumeCandidate> volumes, Vec3 p) noexcept {
    f32 best = 3.4028235e38f;
    f32 best_density = 0.0f;
    i64 chosen = -1;
    for (std::size_t i = 0; i < volumes.size(); ++i) {
        const f32 density = volumes[i].density, dist = volume_distance2(volumes[i], p);
        if (dist < best) {
            best = dist;
        } else if (std::fabs(dist - best) > 1.1920929e-7f || density <= best_density) {
            continue;
        }
        chosen = static_cast<i64>(i);
        best_density = density;
    }
    return chosen;
}

}  // namespace echo::render
