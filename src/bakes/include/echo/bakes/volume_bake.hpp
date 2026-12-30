#pragma once
// The irradiance-volume bake's CPU half (BAKE design 4.4, BK8b): the probe grid the game's shader
// reads, the per-probe sums the GPU volume pass accumulates, dead-probe fill, the fit to the stored
// L1 lobe, and the encoder's pieces (R11G11B10F packing). encode_volumes itself is in bake.hpp.
#include <span>
#include <vector>

#include <echo_contracts.hpp>
#include <echo/bakes/bake.hpp>

namespace echo::bakes {

u64 volume_probe_count(const VolumeSpec&) noexcept;

// Probe (ix, iy, iz) where the shader samples it: uvw = (i + 0.5) / n, so world = centre +
// R * (h * ((2i + 1) / n - 1)). Spacing 2h/n, not the row's step (BK8a).
Vec3 volume_probe_position(const VolumeSpec&, u32 ix, u32 iy, u32 iz) noexcept;
// Whether `p` lies in one of the level's visibility volumes (BakeInputs::visibility_volumes), by the
// PVS's own cell test; true when the level has none.
bool in_visibility_volumes(std::span<const Obb> volumes, Vec3 p) noexcept;

// The held-out split of a level's probes. Per-level parameters fitted to the stock probes read only the fit
// half; the probe gates' verdicts read only the other. The halves alternate in blocks of kHeldOutBlock probes
// a side, like a 3D checkerboard: neighbouring probes see nearly the same scene, so a per-probe checkerboard
// would leave each held-out probe's twins in the fit half.
inline constexpr u32 kHeldOutBlock = 4;
bool probe_in_fit_half(u32 ix, u32 iy, u32 iz) noexcept;
// Per probe, volume by volume and x fastest (the stock block's order): 1 in the fit half.
std::vector<u8> fit_half_mask(std::span<const VolumeSpec>);

// One probe's sums over `samples` sphere samples, as the volume pass leaves them in gpu::Accum:
// sh = sum of incident radiance * Y * 4 pi (world SH9, [k * 3 + c]); back = the dead test's rays whose first
// hit was a back face; dir_vis / light_vis = visible shadow rays.
struct ProbeSums { f32 sh[27]{}; f32 back{}; f32 dir_vis{}; f32 light_vis{}; };

// > 50 % of a probe's dead-test rays met a back face first: it sits inside geometry. The test traces the first
// kDeadTestRays samples' directions unrotated, so every bake of a probe, whatever its seed and sample count,
// takes the same decision (a reference bake is the preset's method with more samples).
inline constexpr f32 kDeadProbeBackFraction = 0.5f;
inline constexpr u32 kDeadTestRays = 256;   // mirrored in bake_volume.hlsl
// Dead probes take the mean of their live 6-neighbours, pass by pass (a probe filled in one pass is
// live in the next); after this many passes the rest take the volume's live mean.
inline constexpr u32 kDeadFillPasses = 3;

// Sums (x fastest, volume_probe_count entries) -> what the fit reads: dead fill, then per probe the
// SH's irradiance at the sphere normals and the two visibility fractions. Deterministic.
struct VolumeFitInput {
    std::vector<IrradianceSamples> irradiance;
    std::vector<f32> dir_vis, light_vis;
    u32 dead_filled{};
};
VolumeFitInput volume_fit_input(const VolumeSpec&, std::span<const ProbeSums>, u32 samples);
// The fit's output, RGBA16F [4][probe] with slice k = c_k: DxrBaker::fit_samples on the sphere set
// (the bake), or fit_volume_probe per probe (fit_volume_cpu, its reference).
std::vector<u16> fit_volume_cpu(const VolumeFitInput&, u32 threads = 0);
// -> the stored blocks: samples [R c0..c3, G.., B..], diffuse = Y00 * c0, and for a shadowbake volume
// the two visibilities.
VolumeBake pack_volume(const VolumeSpec&, const VolumeFitInput&, std::span<const u16> fitted);

// A blank map that ships no baked volumes: each of the level's volume grids lit by the bake's own sky
// (ambient_radiance above the horizon, x ground_ratio below) with nothing in the way, run through the bake's
// fit and encode_volumes. CPU only. The result holds the irradiance block, its textures and their load-list
// rows, nothing else.
Result<LightingArtifacts> encode_sky_volumes(const BakeInputs&, codecs::BcEncoder&);

// DXGI_FORMAT_R11G11B10_FLOAT: unsigned 6e5 / 6e5 / 5e5 floats truncated toward zero (stock's
// textures are their fp16 blocks truncated), negative and NaN to 0, overflow to the largest finite value.
u32 pack_r11g11b10(f32 r, f32 g, f32 b) noexcept;

}  // namespace echo::bakes
