#pragma once

// The DXR foundation under GpuBaker (BAKE design 4.3.2, 4.3.3, 4.9; packet BK3): acceleration
// structures with a per-session BLAS cache, the per-set texel G-buffer, the tile scheduler and the
// rays/s probe. Private to the renderer module; the bake passes (BK5a/b/c, BK8b) and the BK3 harness
// build on it. One thread owns a DxrBaker: create, use and destroy it there.

#include <atomic>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include <echo_contracts.hpp>
#include <echo/bakes/bake.hpp>
#include <echo/bakes/bake_gpu_layout.hpp>
#include <echo/renderer/bake.hpp>

struct ID3D12Device;

namespace echo::render::bake {

inline constexpr u32 kSetSize = 1024;                  // texels per side of one lightmap set (4.3.2)
inline constexpr u32 kTileTexels = 65536;              // one texel block (4.3.3)
// Tile GPU budget. Design 4.9 planned 12 ms (TDR-safe); BK3's hitch harness measured the viewport median
// at 20-30x idle with 5-11 ms tiles on a fast card, and within 1.5x idle at <= 3 ms.
inline constexpr double kTileSeconds = 0.003;
inline constexpr u32 kRaysPerTexelSample = 8;          // visibility 3 + GI 2B+1 at B = 2 (4.9)
inline constexpr u32 kMaxSampleBatch = 512;            // Final S

// k = the largest power of two with kTileTexels * k * rays_per_sample <= R * kTileSeconds, in [1, max_samples].
u32 sample_batch_for(double rays_per_second, u32 rays_per_sample, u32 max_samples) noexcept;

// The 5.3 sentence for a device without DXR 1.1.
std::string no_dxr_sentence(std::string_view adapter);
// Test seam: >= 0 makes create() treat the device as reporting that D3D12_RAYTRACING_TIER; < 0 clears it.
void force_raytracing_tier(int tier) noexcept;
// `device`'s D3D12_RAYTRACING_TIER, or the forced one (then `device` may be null).
int raytracing_tier(ID3D12Device* device);

// TLAS instance masks. Every ray but the sun's traces 0xFF; the sun's traces kSceneMask alone when the
// level's DirOcc occluders exclude its shell.
inline constexpr u32 kSceneMask = 0x01;
inline constexpr u32 kShellMask = 0x02;

// VIS_RS b1 in bake_visibility.hlsl (BK5a).
struct VisibilityConstants {
    u32 dirocc_light{bakes::kNoIndex};   // index into the uploaded lights; kNoIndex: no routed sun, DirOcc = 1
    u32 sun_mask{};                      // occluders of the sun ray; 0: none, DirOcc = 1
    f32 cos_sun_radius{1.f};
    f32 ao_radius{};
    u32 punocc_policy{};                 // bakes::PunOccPolicy
    u32 light_count{};                   // set by run_visibility_tiles
    u32 flags{};                         // kVisibility* bits
    u32 seed{};
    f32 light_clearance{};               // PunOcc rays stop this far short of the light
    u32 pad[3]{};
};
static_assert(sizeof(VisibilityConstants) == 48);
inline constexpr u32 kVisibilityBackFacesLit = 1;   // no sun ray where N.l <= 0: DirOcc = 1 there
inline constexpr u32 kVisibilityObscurance = 2;     // an AO ray hitting at t counts t / ao_radius visible
// bake_visibility_tests' must-fail: ray origins half a texel off the surface and unbounded across the footprint,
// which start above a plate lying on the surface and behind the far side of a crease.
inline constexpr u32 kVisibilityLiftedOrigins = 8;
inline constexpr u32 kVisibilityAoCullBackFaces = 4;   // AO rays pass through back faces (single-sided occluders)

// VOLUME_RS b2 and t13 in bake_volume.hlsl (BK8b).
// Two root constants: the volume root signature is at D3D12's 64-DWORD limit with the light-region table.
struct VolumePassConstants { f32 cos_sun_radius{1.f}; f32 light_clearance{}; };
static_assert(sizeof(VolumePassConstants) == 8);
struct VolumeLights { u32 dir_light{bakes::kNoIndex}; u32 shadow_light{bakes::kNoIndex}; u32 sun_mask{}; u32 pad{}; };
static_assert(sizeof(VolumeLights) == 16);

struct TraceRay { Vec3 origin; f32 t_min; Vec3 dir; f32 t_max; };
struct TraceHit { f32 t; u32 instance; u32 geometry; u32 primitive; };   // t < 0: miss; instance = TLAS row

// One TLAS row per (BakeInputs instance, ref): the order gpu::Instance rows and TLAS InstanceIDs use.
struct TlasRow { u32 instance; u32 ref; u32 mesh; };

struct SceneStats {
    u32 meshes{}, blas_built{}, blas_reused{}, tlas_rows{}, triangles{};
    double upload_ms{}, blas_ms{}, tlas_ms{};   // wall time, each including its GPU wait
};

struct RayRates {
    u64 primary_rays{}, secondary_rays{};
    double primary_gpu_ms{}, secondary_gpu_ms{};     // timestamp queries around each dispatch
    double primary_per_second{}, secondary_per_second{};
    u32 primary_hits{}, secondary_hits{};
};

struct TileRun {
    u32 sample_batch{}, final_sample_batch{}, tiles_done{};   // k at the start and the end
    bool cancelled{};
    double wall_ms{}, cancel_to_idle_ms{};           // cancel_to_idle: from seeing cancel to the queue drained
    std::vector<double> tile_gpu_ms;                 // per completed tile, from timestamps
};

// How the GI pass finds emissive surfaces. Mis: area NEE over emissive clusters, power-heuristic
// weighted against the path's BSDF hits. BsdfOnly: path hits alone (the brute-force reference).
// MisWithoutNee: the Mis weights with the NEE term dropped, a must-fail for the tests.
enum class EmissiveSampling : u8 { Mis, BsdfOnly, MisWithoutNee };

struct FitRun {
    double filter_ms{}, fit_ms{}, readback_ms{};   // GI filter; GPU dispatch + wait; copy into RawLighting
    std::vector<u8> buried;                        // the set's buried texels, kept for ECHO_BAKE_TEXEL_LIGHTS only
};
struct GpuMemory {                                // bytes of committed resources the baker owns now
    u64 blas{}, tlas{}, scratch{}, geometry{}, gbuffer{}, accumulators{}, staging{};
    u64 total() const noexcept { return blas + tlas + scratch + geometry + gbuffer + accumulators + staging; }
};

class DxrBaker {
public:
    static Result<std::unique_ptr<DxrBaker>> create(ID3D12Device* device);
    ~DxrBaker();
    DxrBaker(const DxrBaker&) = delete;
    DxrBaker& operator=(const DxrBaker&) = delete;

    // Uploads geometry, builds the BLAS of every mesh not already cached (by BakeMesh::key, checked
    // against vertex/index/range counts) and a fresh TLAS over every instance ref. `shell` (per
    // BakeInputs instance, may be empty) puts an occluder under kShellMask instead of kSceneMask.
    Result<SceneStats> prepare_scene(const bakes::BakeInputs&, std::span<const u8> shell = {});
    std::span<const TlasRow> tlas_rows() const noexcept;

    // Nearest hit per ray against the prepared TLAS, double-sided, every geometry treated as opaque.
    Result<std::vector<TraceHit>> trace(std::span<const TraceRay>);

    // Rasterises every chart triangle of `set` in lightmap-UV space (kSetSize^2, conservative) into
    // the GPU texel buffer (G-buffer order: row-major, top row first). With `readback`, also returns it.
    Result<std::vector<bakes::gpu::Texel>> build_gbuffer(const bakes::BakeInputs&, const bakes::ChartPlan&, u32 set,
                                                         bool readback);

    // Primary (surface-sampled, group-coherent) and secondary (shuffled, uniform) rays on the prepared TLAS:
    // eight back-to-back dispatches of `rays_per_kind` each, timed with GPU timestamps.
    Result<RayRates> measure(u32 rays_per_kind);
    u32 sample_batch() const noexcept;            // k from the last measure()
    void set_sample_batch(u32 k) noexcept;        // tests: C-DET with two batch sizes

    // The tile loop (set -> sample batch -> texel block) over the texels of the last build_gbuffer,
    // `samples` samples of kRaysPerTexelSample occlusion rays each, into the set's accumulators.
    // Cancel is checked between tiles; at most four tiles are in flight. Between batches k halves while
    // tiles run over 1.5x the budget and doubles (to kMaxSampleBatch) while they run under 0.25x; the
    // accumulated bytes do not depend on k.
    Result<TileRun> run_occlusion_tiles(u32 set, u32 samples, BakeProgress&, const std::atomic<bool>& cancel);
    Result<std::vector<bakes::gpu::Accum>> read_accumulators(u32 count = kSetSize * kSetSize);   // the first `count`

    // GI pass (BK5b, gi_pass.cpp). prepare_gi uploads what hit shading and next-event estimation read
    // on the prepared scene: materials (bakes::alpha_class per range), hit textures, the light tree and
    // the routing constants of `in.assignment` (ambient, emissive route, bounces).
    Status prepare_gi(const bakes::BakeInputs& in, const bakes::LightTree& tree);
    // `samples` paths per texel of the last build_gbuffer (or set_texels) into the set's accumulators:
    // Accum::sh is the SUM over samples of the incident indirect + ambient radiance, world-space SH9
    // per channel (divide by `samples`); every other Accum field is left as it was. Same seed, same bytes.
    Result<TileRun> run_gi_tiles(u32 set, u32 samples, u32 seed, BakeProgress&, const std::atomic<bool>& cancel);
    // 2B, + 1 when a light routes InGi (NEE at the texel), + B when emissive NEE runs (texel and
    // vertices 1..B-1)
    u32 gi_rays_per_sample() const noexcept;
    void set_emissive_sampling(EmissiveSampling) noexcept;   // default Mis; tests compare the others
    // The retired bounce firefly clamp (nonlinear, biased dark near small bright emitters): tests' must-fail only.
    void set_firefly_clamp(bool) noexcept;
    // The solver's source-tagged GI pass over the last build_gbuffer's (or set_texels') set. `slots` holds each
    // of the set's texels' slot, kNoIndex where it is not sampled. Returns, per slot, `sources` rgb sums over
    // the samples (divide by `samples`) of each source's E at the texel's normal, through the same SH9 cosine
    // weights sh9_irradiance applies: source 0 the ambient sky, 1 + 2i light i's direct term at the texel and
    // 2 + 2i its bounce (i in LightTree::lights order; every light's direct is tagged, InGi or not), and
    // material_base + m the emission of material m (the material table's order, its default last). Accum::sh
    // is the untagged pass's, from the same paths, so the InGi channels sum to sh9_irradiance of it.
    Result<std::vector<f32>> run_gi_tag(u32 set, std::span<const u32> slots, u32 slot_count, u32 sources, u32 material_base,
                                        u32 samples, u32 seed, BakeProgress&, const std::atomic<bool>& cancel);
    u32 emissive_clusters() const noexcept;                  // from the last prepare_gi
    // Tests: the texel G-buffer becomes `texels` (at most kSetSize^2, the rest out of chart) as set `set`.
    Status set_texels(u32 set, std::span<const bakes::gpu::Texel> texels);
    // BK5a: the lights the visibility pass reads (LightTree::lights order), then its tile loop, which
    // shares run_occlusion_tiles' scheduling, cancel and byte-stability across k.
    Status set_lights(std::span<const bakes::gpu::Light>);
    Result<TileRun> run_visibility_tiles(u32 set, u32 samples, const VisibilityConstants&, BakeProgress&,
                                         const std::atomic<bool>& cancel);

    // BK5c (fit_pass.cpp): the last build_gbuffer's set, its GI and visibility sums -> the fitted GI
    // slices (RGBA16F, 5 per texel when `five`, else 4) and the AO0/AO1/DirOcc/PunOcc bytes, written into
    // `out` at `set` (out's buffers sized by the caller for out.set_count sets). `gi_samples` divides
    // Accum::sh. The GPU port of bakes::fit_gi4/fit_gi5 and pack_visibility.
    // `texels` (this set's G-buffer, read back) is needed only for smoothing or gutters; empty skips both.
    Result<FitRun> fit_set(u32 set, u32 gi_samples, bool five, bakes::RawLighting& out, std::span<const bakes::gpu::Texel> texels = {},
                           u32 smooth_radius = 0, bool dilate_gutters = false, f32 filter_strength = 1.f, bool stitch_seams = false);
    // Tests: the same fitter on given irradiance samples (and, for 4-slice, geometric normals), to
    // RGBA16F slices [slice][texel].
    Result<std::vector<u16>> fit_samples(std::span<const bakes::IrradianceSamples>, std::span<const Vec3> normals,
                                         bool five,
                                         bool sphere = false);   // sphere: the volume-probe sets (fit_tables_sphere), normals +z

    // BK8b (volume_pass.cpp). set_probes makes `probes` (Texel.pos = the probe, instance = its volume,
    // at most kSetSize^2) the tile loop's texels as `set`, with `volumes` (per volume) naming its shadow
    // lights. run_volume_tiles needs prepare_gi(): `samples` sphere samples per probe into the
    // accumulators, laid out as bake_volume.hlsl states. Same seed, same bytes.
    Status set_probes(u32 set, std::span<const bakes::gpu::Texel> probes, std::span<const VolumeLights> volumes);
    Result<TileRun> run_volume_tiles(u32 set, u32 samples, u32 seed, const VolumePassConstants&, BakeProgress&,
                                     const std::atomic<bool>& cancel);
    u32 volume_rays_per_sample() const noexcept;

    GpuMemory memory() const noexcept;
    const std::string& adapter() const noexcept;
    bool conservative_raster() const noexcept;

private:
    struct Impl;
    explicit DxrBaker(std::unique_ptr<Impl>);
    std::unique_ptr<Impl> impl_;
};

}  // namespace echo::render::bake

namespace echo::render::bake {

// ---- the visibility pass (BAKE design 4.3.3, 4.3.4; packet BK5a; visibility_pass.cpp) ----
// Fitted on stock arena + dyson: AO a.x agreement peaks at 0.5-1 m.
inline constexpr f32 kAoRadius = 1.0f;
// A PunOcc ray ends this far short of its light, as the GI pass's does (kRayOffset). A light's own fixture
// is let through by housing_passes, not by distance: a longer clearance drops every occluder that close to
// the light, which lights a whole corridor whose lamp hangs within it of the walls.
inline constexpr f32 kPunOccLightClearance = 1.0e-3f;

// The occluders `DirOccOccluders::ExcludeShell` leaves out of the sun ray, per BakeInputs instance.
std::vector<u8> shell_instances(const bakes::BakeInputs&);

// The constants for a level: the one RuntimeDirOcc light of `lights` (LightTree::lights), the sun
// mask for the level's occluder policy, the sun's angular radius and the PunOcc policy.
Result<VisibilityConstants> visibility_constants(const bakes::BakeInputs&, std::span<const bakes::gpu::Light> lights);

// AO from one texel's accumulated tangent-frame moments (Accum.bent = sum V*x, V*y, V*z, V over
// cosine-weighted rays): visibility = E[V]; bent = the least-squares fit of V over the hemisphere in
// the shader's basis (x, y, 2z - 1), which matches stock's bent z better than the mean direction.
struct AoMoments { f32 visibility{}; Vec3 bent{}; };
AoMoments ao_moments(const bakes::gpu::Accum&) noexcept;

// One set's accumulators into RawLighting's AO0/AO1 (RG8), DirOcc and PunOcc (R8) at slice `set`.
// `out` must already be sized for out.set_count sets. Out-of-chart texels take the stock fill.
void pack_visibility(std::span<const bakes::gpu::Accum>, u32 set, bakes::RawLighting& out);

struct VisibilityRun {
    u32 sets{}, samples{};
    double gbuffer_ms{}, tiles_ms{}, readback_ms{}, pack_ms{}, total_ms{};
    u64 rays{};
    bool cancelled{};
};
// Every set of `plan` through the pass into out.ao0/ao1/dir_occ/pun_occ (sized here). The scene must
// be prepared with shell_instances(in) and the lights set (LightTree::lights).
Result<VisibilityRun> bake_visibility(DxrBaker&, const bakes::BakeInputs&, const bakes::ChartPlan&,
                                      const VisibilityConstants&, u32 samples, bakes::RawLighting& out,
                                      BakeProgress&, const std::atomic<bool>& cancel);


// ---- the lightmap bake (BAKE design 4.3.3-4.3.4; packet BK5c; fit_pass.cpp) ----
struct LightmapBakeTimes {
    double prepare_ms{}, gbuffer_ms{}, visibility_ms{}, gi_ms{}, filter_ms{}, fit_ms{}, readback_ms{}, total_ms{};
    u32 sets{};                                    // charted sets baked
    u32 tiles{};                                   // visibility + GI tiles: each is one CPU round trip
    double max_tile_ms{};                          // the longest tile on the GPU (the viewport hitch)
    u64 retraced_texels{};                         // a selective rebake's traced chart texels in sets it merged
};
// Every charted set: G-buffer, visibility tiles, GI tiles (one accumulator run, in.preset.texel_samples
// samples each), then the GPU fit. `gi_seed` picks the GI paths (tests measure noise with two). Uncharted sets hold the no-light bytes. Refuses BAKE.CANCELLED.
// With `rebake`, a charted texel whose owner sits on the same texel of the base and is not retraced keeps the base's
// value and is not traced; a gutter texel no traced texel reaches keeps it too. A set with nothing to trace and the
// base's layout is the base's set, byte for byte (RawLighting::from_base).
Result<bakes::RawLighting> bake_lightmaps(DxrBaker&, const bakes::BakeInputs&, const bakes::ChartPlan&,
                                          const bakes::LightTree&, BakeProgress&, const std::atomic<bool>& cancel,
                                          LightmapBakeTimes* times = nullptr, u32 gi_seed = 1,
                                          const bakes::LightmapRebake* rebake = nullptr);


// ---- the irradiance-volume bake (BAKE design 4.4; packet BK8b; volume_pass.cpp) ----
struct VolumeBakeTimes {
    double prepare_ms{}, tiles_ms{}, readback_ms{}, finish_ms{}, total_ms{};
    u32 probes{}, tiles{};
    double max_tile_ms{};
    u64 rays{};
};
// The per-volume shadow lights (indices into `lights`, LightTree::lights): the RuntimeDirOcc sun for
// the directional term under the level's occluder policy, and for a shadowbake volume of primary
// light type 2 the level's punctual light its +56 counts to (point and spot lights in row order).
std::vector<VolumeLights> volume_lights(const bakes::BakeInputs&, std::span<const bakes::gpu::Light> lights,
                                        const VisibilityConstants&);
// Every volume of `in`: prepare, probes (the shader's grid, in chunks of kSetSize^2), in.preset.volume_samples
// sphere samples each, readback, dead fill, the GPU lobe fit (sphere set) and bakes::pack_volume. Refuses
// BAKE.CANCELLED.
Result<bakes::RawVolumes> bake_volumes(DxrBaker&, const bakes::BakeInputs&, const bakes::LightTree&, BakeProgress&,
                                       const std::atomic<bool>& cancel, VolumeBakeTimes* times = nullptr, u32 seed = 1);
}  // namespace echo::render::bake
