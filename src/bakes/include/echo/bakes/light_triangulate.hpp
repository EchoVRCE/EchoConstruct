#pragma once
// Derived lights, CPU half: where the stock irradiance volumes say light arrives
// from that no known source explains. Every probe is read through the volume law (volume_law.hlsli) as an
// irradiance field and reduced to its linear moment (DC and a world vector, fit_tables_sphere's rows); the known
// sources' moments, scaled by a robust fit, are subtracted; rays cast along strong residuals are voted into a
// grid, and each peak is refined to the least-squares intersection of the rays that support it. The candidates
// seed the GPU fit (light_set_fit); nothing here reaches a bake, the bake key or the Document.
#include <array>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include <echo/bakes/bake_types.hpp>
#include <echo/codecs/irradiance_volumes.hpp>
#include <echo/codecs/probe_resource.hpp>
#include <echo_contracts.hpp>

namespace echo::bakes {

inline constexpr f32 kTriCell           = 0.5f;    // vote grid cell, m
inline constexpr f32 kTriMaxReach       = 24.f;    // rays, support and reach end this far from a probe
inline constexpr f32 kTriMinDirectional = 0.15f;   // a voting probe's residual |vector| / its own DC
inline constexpr f32 kTriAbsFloor       = 0.05f;   // and / the level's median probe DC
inline constexpr f32 kTriAngleDeg       = 8.f;     // a ray supports a point within this angle ...
inline constexpr f32 kTriMissM          = 0.75f;   // ... or passing this close to it
inline constexpr u32 kTriMinSupport     = 12;
inline constexpr f32 kTriMinAgreement   = 0.4f;    // support / reachable
inline constexpr f32 kTriExpectShare    = 0.6f;    // reachable: the light's predicted |vector| / the probe's DC
inline constexpr f32 kTriMergeDist      = 1.f;     // kLsFoldAgreePos: closer candidates are one
inline constexpr f32 kTriLinkDist       = 3.f;     // kLsLinkDist (R2-1): closer candidates share a group
inline constexpr u32 kTriMaxHypotheses  = 400;
inline constexpr u32 kTriNearProbes     = 64;      // the nearest visible probes measure a candidate's intensity
inline constexpr f32 kTriTagDist        = 1.5f;    // a known light or emitter this close names a candidate

// One probe's linear moment per channel: m[c] = (DC, x, y, z) of its irradiance field over the sphere normals.
struct TriMoment { std::array<std::array<f32, 4>, 3> m{}; };
struct TriProbe { Vec3 pos{}; std::array<u16, 12> half{}; TriMoment moment; u32 volume{}; u64 index{}; };   // half: stock's 12 fp16
TriMoment probe_moment(const std::array<u16, 12>& half) noexcept;

// The stock probes of every volume through the volume law, x fastest (bake_inputs' grid).
Result<std::vector<TriProbe>> stock_probes(const codecs::IrradianceVolumesData&, u32 threads);

// The level's static occluders (BakeInputs instances flagged kOccluder) as a CPU BVH.
class TriGeometry {
public:
    explicit TriGeometry(const BakeInputs&);
    ~TriGeometry();
    TriGeometry(const TriGeometry&) = delete;
    TriGeometry& operator=(const TriGeometry&) = delete;
    bool  visible(Vec3 from, Vec3 to) const;            // nothing blocks the segment (ends excluded by 5 cm)
    f32   free_distance(Vec3 from, Vec3 unit_dir, f32 t_max) const;
    bool  clear(Vec3 p, f32 radius) const;              // no triangle within radius
    std::size_t triangles() const;
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// An emissive lump: the emissive triangles of one 1 m voxel, area-weighted (emission x area, centroid, normal).
struct TriEmitter { Vec3 pos{}, normal{}; Rgb power{}; };
std::vector<TriEmitter> emitter_lumps(const BakeInputs&);
// A material's emitted radiance: its gathered emissive factor x its emissive texture's mean. Gather already applied
// the law's emissive scale and the solver's glow scale, keyed by the base material for a copy or conversion (6.13).
Rgb emitter_radiance(const BakeInputs&, const BakeMaterial&);

// The known sources' moments per probe, unit scale: the direct term of every light the law routes InGi (stock's
// probes carry no other light's direct term, VOL_PARITY E2), and the emitter lumps' direct term.
struct TriPrediction { std::vector<TriMoment> lights, emitters; };
TriPrediction predict_known(const BakeInputs&, std::span<const TriEmitter>, std::span<const TriProbe>,
                            const TriGeometry&, u32 threads);

struct TriCandidate {
    Vec3 pos{};
    Rgb  colour{};               // unit max channel
    f32  intensity{};            // our law's units (k_light applied) or stock units when k_light is 0
    f32  range{};                // the support's 90th percentile distance
    // reachable: visible probes where a light this bright would vote; support: those whose ray meets it.
    u32  support{}, reachable{};
    f32  agreement{};
    f32  median_angle_deg{};
    bool above{};                // support, agreement and clearance thresholds all hold
    bool clear{};                // no geometry within 0.1 m
    u32  group{};                // R2-1 link group
    std::string tag;             // "missing", "light <row> <route>" or "emitter"
    u32  cubes_seen{}, cubes_bright{};
};
struct TriCalibration {
    f32 k_light{}, k_emitter{};
    u32 probes{}, voting{};
    f32 median_dc{};
};
struct TriResult { TriCalibration cal; std::vector<TriCandidate> candidates; };

TriResult triangulate(std::span<const TriProbe>, const TriPrediction&, const TriGeometry&, u32 threads);
void tag_candidates(TriResult&, std::span<const BakeLight>, std::span<const TriEmitter>);

// A stock reflection cube's mip 0 luminance per face (D3D face order, 256^2), and its capture position.
struct TriCube { Vec3 pos{}; std::array<std::vector<f32>, 6> luma; f32 median{}; };
TriCube decode_cube(const codecs::ProbeCubeBlocks&, Vec3 capture_position);
f32 cube_luma(const TriCube&, Vec3 unit_dir) noexcept;   // nearest texel, D3D cube addressing
// Cross-check only (a stock cube can be stale, SHADER_SUN.md): a cube within kTriMaxReach that sees the candidate
// counts as seen, and as bright when the brightest texel within 3 degrees of it is >= 4x the cube's median.
void cross_check_cubes(TriResult&, std::span<const TriCube>, const TriGeometry&);

// T-A2's plant through the real encoder: each probe's law field plus the light's direct term (punctual_factor,
// visibility) is refit with fit_volume_probe and rounded to fp16 as stock stores it, then re-read.
void plant_light(std::vector<TriProbe>&, const BakeLight&, const TriGeometry&, u32 threads);

}  // namespace echo::bakes
