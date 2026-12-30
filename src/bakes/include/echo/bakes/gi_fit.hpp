// NOTICE: parts of this file are adapted from, or describe, Echo VR's shaders, solely for interoperability (an
// accurate material preview). They are not original EchoConstruct work and this file is excluded from
// EchoConstruct's MIT licence. All rights belong to their respective owners (Echo VR's developer and publisher); no
// ownership is claimed, EchoConstruct is not affiliated with or endorsed by them, and the adapted parts will be
// removed on a rights holder's request. See NOTICE and LICENSE.
#pragma once

// C4 fitters (BAKE design 4.3.4): irradiance at 64 fixed normals -> the game's GI encodings.
// `fit_gi4`, `fit_gi5`, `irradiance_from_sh9` are declared in bake.hpp (frozen); this header adds
// the laws they fit against, the sample directions, the slice mapping, and the AO and volume-probe
// fitters, so the CPU reference, the HLSL port (BK5c) and the tests share one definition.
//
// The laws are the renderer's transcriptions (renderer/baked_gi.hpp, from the shipped shaders),
// restated here because bakes sits below renderer; gi_fit_tests holds the two equal.

#include <array>

#include <echo_contracts.hpp>
#include <echo/bakes/bake.hpp>

namespace echo::bakes {

struct Frame { Vec3 t{}, b{}, n{}; };
// Branchless orthonormal basis around a unit normal (Duff et al. 2017).
Frame frame_from_normal(Vec3 n) noexcept;
// Gram-Schmidt tangent, bitangent = cross(N, T) * handedness: the shader's frame, with
// handedness = TANGENT.w (render::gi_tangent_frame).
Frame frame_from_tangent(Vec3 n, Vec3 tangent, f32 handedness = 1.0f) noexcept;

// The 64 sample directions in their local frame (z = the normal): a Fibonacci spiral over the upper
// hemisphere for surfaces, over the whole sphere for volume probes.
const std::array<Vec3, kFitNormals>& fit_normals_hemisphere() noexcept;
const std::array<Vec3, kFitNormals>& fit_normals_sphere() noexcept;

// ---- 4-slice: one exponentiated-cosine lobe per channel (ps_09.ll:2566-2679) ----------------------
// `dir` is the decoded d_c = 2*slice - 1 in world axes, |dir| = r. Arithmetic in the shader's order.
f32 gi4_evaluate(f32 dc, Vec3 dir, Vec3 normal) noexcept;
IrradianceSamples gi4_samples(const Texel4&, Vec3 geometric_normal) noexcept;
// Slice k (0..3), channel c. Slice 0 = DC; x <- slice 3, y <- slice 1, z <- slice 2.
void gi4_to_slices(const Texel4&, f32 slices[4][3]) noexcept;
Texel4 gi4_from_slices(const f32 slices[4][3]) noexcept;

// The r-table: the lobe's linear-fit ratio |L1| / L0 over the hemisphere normals, for a lobe along the
// normal, inverted into 4096 entries uniform in ratio. It seeds the fitter's r; the fit refines it.
inline constexpr u32 kRTableSize = 4096;
inline constexpr f32 kMaxLobeR = 0.999f;   // stock r peaks at 0.878 on arena (bake_codec_tests census)
struct RTable { std::array<f32, kRTableSize> r{}; f32 max_ratio{}; };
const RTable& gi4_r_table() noexcept;
f32 gi4_r_from_ratio(f32 ratio) noexcept;

// ---- 5-slice: five fixed tangent-space taps (_q2_4E7E_v00_ps.ll:2139-2844) ------------------------
inline constexpr u32 kGiTaps = 5;
inline constexpr f32 kGiTapWeight = 0.865975976f;   // :2154-2156, the renderer's literal
inline constexpr Vec3 kGiTapDirections[kGiTaps] = {   // (t, b, n), :2139, 2313, 2490, 2667, 2844
    {0.839526355f, -0.534037054f, 0.100000001f},
    {-0.247647554f, 0.921233237f, 0.300000042f},
    {-0.399156392f, -0.768553317f, 0.500000000f},
    {0.670809269f, 0.244979382f, 0.700000107f},
    {-0.402912945f, 0.166315958f, 0.900000095f},
};
f32 gi5_evaluate(const f32 taps[kGiTaps], Vec3 tangent_space_normal) noexcept;
IrradianceSamples gi5_samples(const Texel5&) noexcept;   // at the hemisphere normals, tangent space

// ---- AO0/AO1 (BC5 pair, specular occlusion) -------------------------------------------------------
// occ = saturate(a.x + (2b.x-1)(2p.z*k-1) + ((1-2b.y)p.x + (1-2a.y)p.y)*k), a = AO0.xy, b = AO1.xy.
// The bent direction is stored in the space of the shader's p: x <- 1-2b.y, y <- 1-2a.y, z <- 2b.x-1.
struct AoTexel { f32 ao0[2]{}; f32 ao1[2]{}; };
AoTexel fit_ao(f32 visibility, Vec3 bent) noexcept;
Vec3 ao_bent(const AoTexel&) noexcept;
f32 ao_occlusion(const AoTexel&, Vec3 p, f32 k) noexcept;

// ---- irradiance-volume probe (P2) -----------------------------------------------------------------
// Per channel c0 = DC and (c3, c1, c2) = 0.5 + 0.5*d along world (x, y, z): the 4-slice texel's lobe
// and axis order, as the volume sampling law reads them (BK8a, renderer/shaders/volume_law.hlsli).
// The diffuse block holds kVolumeDiffusePerC0 * c0 (census in gi_fit_tests).
inline constexpr f32 kVolumeDiffusePerC0 = 0.28209479f;   // Y00 = 1 / (2 sqrt(pi))
struct VolumeProbe { f32 c[3][4]{}; f32 diffuse[3]{}; };
IrradianceSamples volume_samples(const VolumeProbe&) noexcept;   // at the sphere normals, world axes
VolumeProbe fit_volume_probe(const IrradianceSamples& sphere_samples) noexcept;
IrradianceSamples irradiance_from_sh9_sphere(const f32 sh[9][3]) noexcept;

// ---- the constant tables every fitter reads, for the HLSL port (BK5c) --------------------------------
// Uploaded as-is so the GPU fitter reads the same floats: hemisphere sample normals, the linear-fit
// pseudo-inverse (rows DC, x, y, z), the r-table, the 5-tap matrix and its Gram matrix, and the SH9
// irradiance band scales (pi Y00, 2 pi / 3, pi / 4) as the CPU evaluates them.
struct FitTables {
    std::array<Vec3, kFitNormals> normals{};
    f32 linear[4][kFitNormals]{};
    RTable r_table{};
    f32 taps[kFitNormals][kGiTaps]{};
    f32 gram[kGiTaps][kGiTaps]{};
    f32 sh_band_scale[3]{};
};
const FitTables& fit_tables() noexcept;
// The same with the sphere set's normals, linear fit and r-table: the 4-slice fitter at normal +z on
// these is fit_volume_probe (slice k = c_k), which is how the GPU fits volume probes (BK8b).
const FitTables& fit_tables_sphere() noexcept;

// bake.hpp's irradiance_from_sh9(..., tangent_space = true) is this with TANGENT.w = +1; a
// mirrored-UV vertex (w = -1) has a reflected frame that no choice of tangent reproduces, so the
// 5-slice bake of such a vertex calls this.
IrradianceSamples irradiance_from_sh9_tangent(const f32 sh[9][3], Vec3 normal, Vec3 tangent, f32 handedness) noexcept;

}  // namespace echo::bakes
