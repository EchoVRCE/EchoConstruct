// NOTICE: parts of this file are adapted from, or describe, Echo VR's shaders, solely for interoperability (an
// accurate material preview). They are not original EchoConstruct work and this file is excluded from
// EchoConstruct's MIT licence. All rights belong to their respective owners (Echo VR's developer and publisher); no
// ownership is claimed, EchoConstruct is not affiliated with or endorsed by them, and the adapted parts will be
// removed on a rights holder's request. See NOTICE and LICENSE.
#pragma once

// The bake's value types (BAKE design 4.6, frozen at BK-S). Every struct is a value type; inputs,
// raw results and artifacts are moved, never aliased; artifacts are shared_ptr<const> once built.

#include <array>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <echo_contracts.hpp>
#include <echo/codecs/bc_encoder.hpp>
#include <echo/codecs/probe_resource.hpp>
#include <echo/document-model/carried.hpp>

namespace echo::codecs { struct SceneLight; }

namespace echo::bakes {

inline constexpr u32 kBakerVersion = 27;    // bump on ANY change to output bytes; part of both keys (27: a glow's light follows its strength on every part)
// This build's bake code: a hash of every TU on the bake path, the headers they include and the
// shaders they compile in, which CMake takes from the build graph. Part of both keys too, so a bake
// change nobody versioned still reads old bakes as stale.
u64 baker_build_fingerprint() noexcept;
inline constexpr u32 kNoIndex = 0xFFFFFFFFu;
using echo::Rgb;   // echo_contracts.hpp (BAKE_LIGHTS LS0)
struct Affine3x4 { f32 m[3][4]{}; };        // row-major: world = m * [p, 1]

// -- quality ---------------------------------------------------------------------------------------------
enum class BakeQuality : u8 { Preview = 0, Final = 1 };
// gi_seed picks the lightmap GI paths: Final's own, so its samples never repeat a Preview's. gi_smooth_radius 0
// leaves the fitted GI as sampled; otherwise the edge-aware smoothing radius in texels. dilate_gutters pads every
// chart with its edge texels (stock's bakes do), so bilinear reads at a chart edge never pull in black.
struct BakePreset {
    u32 texel_samples{}; u32 volume_samples{}; u32 prefilter_samples{}; codecs::BcQuality bc6h{};
    u32 gi_seed{1}; u32 gi_smooth_radius{}; bool dilate_gutters{true};
    // Scales both GI noise stops (gi_filter.hpp). new_chart_scale multiplies the texel density of the charts
    // the bake makes for new meshes; stock charts keep stock's UVs and the game's lightmap pages.
    f32 gi_filter_strength{1.f}; f32 new_chart_scale{1.f};
    // After the fit, the facing edges of each UV seam take one value (SEAMSTITCH); off leaves the GI as fitted.
    bool stitch_seams{true};
};
// The Final bake's quality, chosen per project (BAKEQUALITY). Normal is the Final every earlier bake used.
// Light transport is linear in samples, so a level changes noise, not brightness; Custom bounces do change
// brightness, and the solved lighting rows were fitted at the law's bounces.
enum class FinalLevel : u8 { Draft = 0, Normal = 1, High = 2, Ultra = 3, Custom = 4 };
struct FinalQualitySetting {
    FinalLevel level{FinalLevel::Normal};
    // Read only at Custom.
    u32 texel_samples{1024};
    u32 bounces{};              // 0: the law's
    f32 filter_strength{1.f};   // 0: no GI filter
    f32 new_chart_scale{1.f};
    bool volume_lights{};       // "Include volumetric lights in bake": volume_emitters.hpp; read at every level
    bool operator==(const FinalQualitySetting&) const = default;
};
inline constexpr u32 kCustomSamplesMin = 64, kCustomSamplesMax = 16384;
inline constexpr f32 kFilterStrengthMax = 2.f, kNewChartScaleMin = 0.5f, kNewChartScaleMax = 2.f;
// Preview {256,256,256,Fast, seed 1, no smoothing} (BK5c: S 64 left 29 % of arena's texels black). Final follows
// `final_quality`: Normal {1024,1024,1024,Normal, seed 2, radius 2} (BAKEFIX); Draft, High and Ultra change
// samples only. Custom bounces and the new-chart scale apply to Preview too, so both bakes light and chart alike.
BakePreset preset_for(BakeQuality, const FinalQualitySetting& final_quality = {}) noexcept;
FinalQualitySetting clamped(FinalQualitySetting) noexcept;
u32 custom_bounces(const FinalQualitySetting&) noexcept;   // 0 unless Custom overrides the law's
const char* final_level_name(FinalLevel) noexcept;
// The project file's line ("" for the default): "draft", or "custom spp=4096 bounces=0 filter=1 new_charts=1".
std::string format_final_quality(const FinalQualitySetting&);
Result<FinalQualitySetting> parse_final_quality(std::string_view text);
struct BakeSettings {
    BakeQuality quality{BakeQuality::Preview};
    bool        geometry_only{};   // for measuring stock charts: no texture is read, so none can refuse
    // A family layer traced only to cast shadows and bounce light: nothing of it is lit or exported, so the
    // receiver-only checks (which lightmap page its props read) do not apply.
    bool        occluders_only{};
    FinalQualitySetting final_quality{};
    bool        read_stock_page{};   // a selective bake over the game's own bake: read the stock lit page's blocks
};

// -- which parts this build can bake (V2-1) ------------------------------------------------------------------
// Flipped per ship, each bit after its gate (SHIP3_PLAN 2.1), and narrowed per level by
// ui::bake_parts_for. It drives both ensure_bake (a disabled part is never baked, so no stub is ever
// called) and the assembler's require_fresh_* (a disabled part never refuses an export).
// volumes (P2, BK8b) rides inside the lighting part: with it off a lighting bake leaves the level's stock
// irradiance volumes in the export. Only a blank map bakes them (D1); a stock-derived map keeps its own.
// MVP: lighting (gi-parity arena 5/5, dyson 12/12, G-L3); volumes, which bake_parts_for keeps to blank maps
// and the levels whose verdict row bakes them (G-V2); reflections, blank maps and the rows that re-capture them
// (G-LOOK). The rows are data/bake_level_verdicts.tsv, written by the gates (ui/level_verdicts.hpp).
struct BakeParts { bool lighting{}; bool probes{}; bool volumes{}; };
inline constexpr BakeParts kShippedBakeParts{true, true, true};

// -- light routing (4.3.6; defaults from BK6a) ---------------------------------------------------------------
using echo::LightKind;   // SGLightParams +4; echo_contracts.hpp (BAKE_LIGHTS LS0)
enum class LightRoute : u8 {
    InGi,           // direct + bounce baked into GI; no occlusion channel
    RuntimeDirOcc,  // direct at runtime; visibility baked into DirOcc; AT MOST ONE light per level
    RuntimePunOcc,  // direct at runtime; visibility baked into PunOcc per PunOccPolicy
    RuntimeOnly,    // direct at runtime; no baked channel (match-state, gameplay, animated lights)
    Ignored,        // in no baked product
};
// bounce_in_gi is read only for Runtime* routes: the direct term is never in GI, the indirect is
// when this is set. BK6 fits it per class.
struct LightRule { LightRoute route{LightRoute::InGi}; bool bounce_in_gi{true}; };
enum class PunOccPolicy : u8 { StrongestPunctual, UnionOfRouted };
// ConstantSky: a path ray that escapes the scene sees ambient_radiance, at any vertex. ShortRangeSky: only
// the first ray from the texel or probe sees it, weighted by the visibility pass's obscurance (a miss 1,
// a hit at t saturate(t / kAoRadius)): stock's ambient is blocked by geometry within about 1 m and by
// nothing farther.
enum class AmbientModel : u8 { None, ConstantSky, ShortRangeSky };
// How the map's own look settings set the sky the bake uses. Uniform: ambient_radiance as
// written. Exposure: ambient_radiance is display-referred, and the bake lights with ambient_radiance / exp2(exposure),
// the map's authored tonemap exposure: a map its look shows brighter carries a dimmer sky in its lightmap.
enum class SkyLaw : u8 { Uniform, Exposure };
// Approximate: a derived row whose held-out fit misses the parity gate somewhere (fit_error_ev says by how much).
enum class CalibrationStatus : u8 { Provisional, Calibrated, Inherited, Uncalibrated, Approximate };
// Which geometry casts DirOcc shadows. Arena's stock DirOcc is 99.7 % lit although its full
// geometry blocks every sun ray, so BK6 fits this per level.
enum class DirOccOccluders : u8 { AllGeometry, ExcludeShell, None };
inline constexpr u32 kSunLightFlag = 0x100000;      // the primary directional light (BK6a)
inline constexpr u32 kPunOccLightFlag = 0x400000;   // punctual lights PunOcc masks (BK6a)
inline constexpr u32 kLightUsageRuntime = 0x1;      // SceneLight::usage bit: the runtime adds the light
inline constexpr u32 kLightUsageDefault = 0x7;      // the usage of a light made without a scene row
// LightAssignment::outside_sky_range: no sky seen directly outside the visibility volumes. Each surface a probe's
// path meets reflects an unoccluded ambient sky, so the sky reaches such a probe only by way of what it sees.
inline constexpr f32 kOutsideSkySurfacesOnly = -1.f;
// LightAssignment::emissive_scales' key for the level's light strips (kLightStrip); no material has it.
inline constexpr u64 kLightStripsKey = ~u64{0};
// Its key for the level's light sheets (BakeMaterial::light_sheet).
inline constexpr u64 kLightSheetsKey = kLightStripsKey - 1;
// Its key for the live lamps a fitted law bakes (live_lamp_scale).
inline constexpr u64 kLiveLampsKey = kLightSheetsKey - 1;
// Its key for the reflectance of the game's own materials (Reflectance).
inline constexpr u64 kReflectanceKey = kLiveLampsKey - 1;

// What the game's own materials throw back of the light on them: `grey` of it without colour, and `picture` times
// what their picture shows. The default is the picture alone.
struct Reflectance {
    f32 grey{0.f}, picture{1.f};
    bool operator==(const Reflectance&) const = default;
};

struct LightAssignment {
    // BK6a: stock GI holds no direct light. The sun (kSunLightFlag) is runtime x DirOcc, other
    // directional lights runtime with no mask (arena's second one), flagged punctual lights runtime x
    // PunOcc, other punctual lights runtime with no mask.
    LightRule directional{LightRoute::RuntimeDirOcc, true};            // directional with kSunLightFlag
    LightRule secondary_directional{LightRoute::RuntimeOnly, true};    // directional without it
    LightRule spot{LightRoute::RuntimeOnly, true};
    LightRule point{LightRoute::RuntimeOnly, true};
    LightRule punocc_punctual{LightRoute::RuntimePunOcc, true};   // spot or point with kPunOccLightFlag
    std::vector<std::pair<u32, LightRule>> overrides;    // scene light row -> rule; sorted by row, unique
    LightRule emissive{};                                // route InGi or Ignored only
    f32 emissive_scale{1.f};
    u32 bounces{2};                                      // 1..4
    AmbientModel ambient{AmbientModel::None};
    Rgb ambient_radiance{};                              // read iff ambient != None
    // The volume probes' sky below the horizon over ambient_radiance, per channel; 1: a uniform sky. Derived
    // per level from its stock probes (lighting_derivation's fit_ground_ratio); lightmaps keep the uniform sky.
    Rgb ground_ratio{1.f, 1.f, 1.f};
    // Volume probes outside the level's visibility volumes: the sky's occlusion range in m (a first ray hitting
    // at t counts saturate(t / range)); 0: only rays that leave the level see the sky; kOutsideSkySurfacesOnly:
    // they see no sky, only the surfaces it lights (arena: its backstage is open space, dark in stock). Inside
    // them the range is kAoRadius. Derived per level from its stock probes (lighting_derivation's
    // fit_outside_sky_range).
    f32 outside_sky_range{};
    f32 sun_angular_radius_deg{0.5f};                    // DirOcc penumbra
    DirOccOccluders dirocc_occluders{DirOccOccluders::AllGeometry};
    PunOccPolicy punocc{PunOccPolicy::StrongestPunctual};
    CalibrationStatus status{CalibrationStatus::Provisional};
    f32 fit_error_ev{};                                  // a derived row's worst held-out set |EV|; 0 otherwise
    std::string source;                                  // "<level>|<row sha256 hex>" in data/bake_calibration.tsv
    // Per material (BakeMaterial::key), a factor on its emission per channel: the light solver's fitted values,
    // the map's own (its law row, LevelFacts::law). Sorted by key, unique.
    std::vector<std::pair<u64, Rgb>> emissive_scales;
    SkyLaw sky_law{SkyLaw::Uniform};
};
// An override first; else a directional light takes directional with kSunLightFlag and
// secondary_directional without it; else a spot or point light the runtime does not add (usage without
// kLightUsageRuntime) is baked whole, InGi with bounce, as the stock lightmaps hold its direct light; else one
// carrying kPunOccLightFlag takes punocc_punctual; else the class default.
inline constexpr LightRule kBakedLightRule{LightRoute::InGi, true};
// BAKE_LIGHTS §4.3: `baked` false (a Runtime only light) is Ignored whatever the class or an override says.
inline constexpr LightRule kNotBakedLightRule{LightRoute::Ignored, false};
LightRule rule_for(const LightAssignment&, u32 light_row, LightKind, u32 light_flags,
                   u32 light_usage = kLightUsageDefault, bool baked = true) noexcept;
// BAKE_LIGHTS F14 (packet LB): `overrides` are keyed by stored (stock) light row. Each follows its light to the
// output row whose `stock_identity` (scene_emit.hpp LoweredLight) names that stored row; the result is keyed by
// output row, sorted and unique. An override whose light was deleted is dropped with Info BAKE.OVERRIDE_DROPPED.
Result<std::vector<std::pair<u32, LightRule>>> remap_overrides(const LightAssignment&,
                                                               std::span<const std::optional<u32>> stock_identity);
// Refuses bounces outside 1..4, unsorted or duplicate overrides, an emissive route other than InGi
// or Ignored, secondary_directional routed RuntimeDirOcc, and more than one RuntimeDirOcc override.
// A level with two sun-flagged lights, or an override plus the sun, needs the level's lights: gather
// checks the at-most-one RuntimeDirOcc rule there.
Status validate(const LightAssignment&);
Result<LightAssignment> calibration_for(std::string_view level, std::string_view calibration_tsv);
// The key every solved-lighting file and the shipped manifest are filed under (LIGHTING-FIT-SHIP 4.1).
inline constexpr std::string_view kFitKeyScheme = "light-fit-law/1";
// The key a lighting fit under `law` is solved, shipped and looked up by: 64 lowercase hex, the SHA-256 of the
// scheme, the law's values, kLightFitMethodVersion and kBakerVersion. Provenance stays out (status, fit_error_ev,
// and source but for the derived/template row kind, which the fit's gather reads in bake_inputs.cpp), so a
// cosmetic edit of the '*' row keeps every shipped fit.
std::string law_fit_key(const LightAssignment& law);
// `law` with that provenance cleared, as the key hashes it.
LightAssignment canonical_fit_law(const LightAssignment& law);
std::string serialise(const LightAssignment&);   // one TSV cell; parse(serialise(a)) == a
Result<LightAssignment> parse_assignment(std::string_view);

// -- inputs (C1) ---------------------------------------------------------------------------------------------
enum class GiEncodingKind : u8 { Four, Five };
// Backdrop: a row of the level's scene mesh list, charted by its own TEXCOORD4 in its own stock set; the mesh list
// ships those UVs, so the chart never moves.
// Unfolded: gather made them (unfolded_lightmap_uvs), in metres.
enum class UvSource : u8 { StockSpan, SameLevelDuplicate, DonorLevel, Imported, None, Backdrop, Unfolded };
// How a material's surface meets light in the bake. BakeMaterial carries the engine's raw
// EBlendMode (material resource +24, copied by CGMaterial::Load to CGMaterial+24) and EMaterialType;
// alpha_class is the ONE mapping from them, read off CGMaterial::ConvertToBlendState
// (src, dst, op per mode) and verified on all 1,713 stock materials
// ({0: 1305, 1: 102, 7: 91, 8: 50, 10: 13, 11: 3, 12: 149}):
//   0  blending off .............................. Opaque, or AlphaTest on EMaterialType 10 "Alpha Tested"
//   1  ONE, ONE, ADD ............................. Additive
//   3  DST_COLOR, ZERO, ADD (multiply) ........... Blended
//   6  ONE, INV_DST_COLOR, ADD (screen) .......... Additive
//   7  SRC_ALPHA, INV_SRC_ALPHA, ADD ............. Blended
//   8  SRC_ALPHA, ONE, ADD ....................... Additive
//  10  SRC_ALPHA, INV_SRC_ALPHA, ADD, RGB writes . Blended
//  11  ONE, INV_SRC_ALPHA, ADD (premultiplied) ... Blended
//  12  ONE, SRC1_COLOR, ADD (dual source) ........ Blended: adds its colour and filters what is behind
//  15  blending off, alpha to coverage ........... AlphaTest
// Every other value (the min/max/subtract families, 16 depth-only, 26+) has no class: gather refuses
// the material by name rather than guess how it meets light.
enum class AlphaMode : u8 { Opaque, AlphaTest, Blended, Additive };
std::optional<AlphaMode> alpha_class(u16 blend_mode, u16 material_type) noexcept;
struct MaterialRange { u32 first_index{}; u32 index_count{}; u32 material{kNoIndex}; };
struct BakeMesh {
    u64 key{}; u32 vertex_count{};
    std::vector<Vec3> positions, normals;       // object space
    std::vector<Vec4> tangents;                 // w = handedness
    std::vector<Vec2> uv0;                      // render UVs (texture fetch at hits)
    std::vector<u32>  colour0;                  // COLOR0 RGBA8 (red in the low byte); empty when none
    std::vector<u32>  indices;                  // triangle list
    std::vector<MaterialRange> ranges;          // BLAS geometry order == this order
    bool reads_lightmap{}; GiEncodingKind encoding{GiEncodingKind::Four};
};
struct BakeMaterial {
    u64 key{};
    u32 albedo_texture{kNoIndex};   Rgb albedo_factor{1, 1, 1};
    u32 emissive_texture{kNoIndex}; Rgb emissive_factor{};
    std::optional<Rgb> own_emission;            // emissive_factor before the law's and the project's strengths; unset: the same
    u16 blend_mode{}; u16 material_type{};      // raw engine values; alpha_class classifies them
    f32 alpha_cutoff{0.5f}; u32 alpha_texture{kNoIndex};
    bool two_sided{};
    bool casts_shadow{true};                    // engine material flags bit1; see passes_light
    bool emissive_vertex_colour{};              // emission x saturate(COLOR0.rgb)^2.2 (codecs::law_vertex_colour)
    u8 gi_slices{};                             // its pixel shader's LIGHTUV.z multiplier: 4, 5, or 0 (reads no GI)
    bool shader_known{};                        // gather resolved its shaderset element, so gi_slices is that element's
    bool shader_glows{};                        // codecs::row_glows: its element draws an emission, which needs no GI
    bool light_sheet{};                         // an unedited game material that light passes through; see light_sheet_scale
    bool law_glow{};                            // light_dark_sheet gave it its glow
    bool game_owned{};                          // an unedited game material: the law's reflectance is for these
    u64 resource{};                             // the material resource's name, for messages
    // Every map samples at uv * uv_scale + uv_offset (bake_material_uv): its pixel shader's constant TEXCOORD0
    // scale (shader_uv_scale), else its layer0.uvtransform.
    Vec2 uv_scale{1, 1};
    Vec2 uv_offset{};
};
// Whether light passes through it: additive geometry, and every material the engine keeps out of its
// shadow maps (flags bit1 clear: on stock data exactly the blended, additive and decal materials).
// Such a surface stops no ray; what it emits reaches the scene by NEE alone.
bool passes_light(const BakeMaterial& m) noexcept;
// A light sheet with a glow picture and no glow strength in its file: its shader holds the strength, which we do not
// read. The game's lightmaps have its light, so a law fitted to them may give it one in emissive_scales; without that
// it stays dark.
bool dark_sheet(const BakeMaterial& m) noexcept;
void light_dark_sheet(BakeMaterial& m, Rgb radiance) noexcept;
struct BakeTexture { u64 key{}; u32 width{}, height{}; bool srgb{}; std::vector<u8> rgba8; };   // <= 256^2, mip 0
struct MeshRef {                                 // one lightmapped mesh of one instance
    u32 mesh{};                                  // index into BakeInputs::meshes
    u64 bake_id{};                               // rad_hash_seeded(actor, "mesh-<m>")
    UvSource uv{UvSource::None};
    std::vector<Vec2> source_uv;                 // chart-local UVs for a new chart; empty for StockSpan
    bool occluder{true};                         // false: a coarser LOD tier of the mesh, lit but casting nothing
};
// kNoEmission: its surfaces emit nothing. kRuntimeSurface: filled at runtime (codecs::surface_filled_at_runtime: UI
// canvases, texture overrides); it never carries kOccluder, so light passes through it, and it emits the luminance of
// its carried emission in grey: the bake knows how bright the screen is, not what it will show (EMITLAW.md).
// kKeepStock: "Keep original bake" on a stock static; its chart keeps the stock lit page's texels in every bake.
// kLightStrip: an unlit glowing row of the level's backdrop, gathered only under a law with a light_strip_scale.
enum InstanceFlag : u16 { kOccluder = 1, kReceiver = 2, kNewInstance = 4, kNoEmission = 8, kRuntimeSurface = 16, kKeepStock = 32,
                          kLightStrip = 64 };
struct BakeInstance {
    ActorId actor{};                             // this open's id, for names and binding; never keyed
    u64 nodeid{};                                // the stable identity: orders instances and keys the bake
    u64 model{}; Affine3x4 world{};
    u32 first_ref{}, ref_count{};                // into BakeInputs::refs
    i16 stock_set{-1};                           // word8 when the chart was made (-1: none)
    u16 flags{};
    Vec3 chart_scale{1, 1, 1};                   // per-axis scale when its chart was made
    std::array<f32, 4> colour{1, 1, 1, 1};       // the placement's instance colour at rest (law_vertex_colour)
    u16 light_mask{0xFFFF};                      // its LightMaskBitFlags: a light reaches it only where light_reaches
    // A dynamic CModel: its reflection constant is probe 0 wherever it stands (LIGHTMASK.md Round 2), so
    // no probe is selected by its position. Read by probe coverage only, so the bake key leaves it out.
    bool constant_probe{false};
    f32 emission_scale{1.f};                     // multiplies lod_emission_gains; gather sets it on light strips, tests' emitter variants on any
};
// Units and law.md: linear colour times a unitless intensity; metres; radians.
struct BakeLight {
    u32 row{}; LightKind kind{}; u32 flags{};
    Vec3 position{}, direction{};                // world; direction = where the light travels, unit length
    Rgb colour{}; f32 intensity{}; f32 range{}; f32 cone{};   // cone: spot outer half-angle, radians
    LightRule rule{};                            // resolved by gather via rule_for
    f32 fade_range{};                            // distance term d^-n - fade_range^-n
    f32 atten_exponent{};                        // n
    f32 cone_cos_inner{-1.f}, cone_cos_outer{-1.f};
    f32 spot_falloff{};                          // extra cos^spot_falloff on spots
    f32 offset_start{}, offset_dist{};           // near-light fade-in window
    f32 filter_size{};                           // SGLightParams +0x50: the cascades' blur width and margin
    u32 shadow_mask{};                           // SGLightParams +0x150 (codecs::SceneLight::shadow_mask)
    // SGLightParams +0xD4: ANDed with a surface's LightMaskBitFlags before the forward shader adds the
    // light (ps_09.ll: (flags >> 16) & lmask). All bits for a light made without a scene row.
    u32 light_mask{0xFFFF};
    u32 dir_slot{7};                             // directional: its row in CGSceneData +168 (directional_slot)
    // The sun as the author added or edited it: the export opens its slot bit on every static row
    // (codecs::open_sun_gate), so the preview passes every row's slot mask for it.
    bool sun_gate_open{false};
    u32 usage{kLightUsageDefault};               // codecs::SceneLight::usage
    bool baked{true};                            // model::SceneLight::baked; false: rule_for gives Ignored
};
// The level's directional-light slot of a direction: the CGSceneData +168 row equal to it, or 7 when
// none is, the value k_primary_dir_light_idx takes then (BK14.md).
u32 directional_slot(std::span<const std::array<u8, 12>> slots, Vec3 direction) noexcept;
// The light an irradiance volume of primary light type 2 names. Its dirlightidx (+56) indexes the forward
// directional-light array, not the scene's lights: CGIrradianceVolumes::SubmitLightVolumes reads
// lights[dirlightidx] when it is at most 6, and that array holds the directional lights in row order (war_room's
// two volumes name 0 and 1, its two directionals, which share one direction). kNoIndex when there are fewer.
u32 nth_directional(std::span<const BakeLight> lights, u32 ordinal) noexcept;
// The forward shader's gate on every runtime light (ps_09.ll; renderer runtime_lights masked_out): a light adds
// to a surface only when its light_mask meets the surface's LightMaskBitFlags, both read as 16 bits.
constexpr bool light_reaches(u32 light_mask, u32 surface_mask) noexcept { return (light_mask & surface_mask & 0xFFFFu) != 0; }
inline constexpr u32 kDiffuseLightFlag = 0x1;    // clear: the forward shader adds no diffuse from it

// A scene light row as the baker sees it, its rule resolved by rule_for. Refuses an unknown kind.
Result<BakeLight> bake_light(const codecs::SceneLight&, u32 row, const LightAssignment&);
// The PC forward shader's per-light factor at a surface point (ps_03's clustered-light loops):
// diffuse irradiance = colour * intensity * punctual_factor * max(0, N.l), before albedo / pi.
// Directional lights return 1. Not clamped, as the shader does not clamp: where fade_range < range
// (13 stock lights) the distance term d^-n - fade_range^-n is negative between fade_range and range,
// and GI transport carries that negative light as the game renders it.
f32 punctual_factor(const BakeLight&, Vec3 surface) noexcept;
// A spot the runtime never adds (usage without kLightUsageRuntime) exists only in the lightmap. The stock baker
// spread such spots far wider than the runtime cone, so punctual_factor gives them that
// fitted profile instead, on stock and custom maps alike.
bool baked_spot(const BakeLight&) noexcept;
// The cosine to the axis below which punctual_factor is 0 for a spot: the authored outer cone, or the baked profile's.
f32 spot_support_cos(const BakeLight&) noexcept;
// A baked spot's profile is baked_spot_scale x cos_axis^baked_spot_exponent, in place of the runtime cone.
f32 baked_spot_scale(const BakeLight&) noexcept;
f32 baked_spot_exponent() noexcept;
// How far from a point or spot light, along unit `from_light`, its near window reaches (the factor is 0
// inside it). The engine's spot shadow map starts there: its near plane is offset_start + near_plane, and
// near_plane is 1 cm on every light of the scored maps. So nothing nearer the light, its own fixture
// included, shadows it. Directional: 0.
f32 near_window_distance(const BakeLight&, Vec3 from_light) noexcept;
struct VolumeSpec {
    u32 index{}; Obb box{}; Vec3 step{}; u32 nx{}, ny{}, nz{};
    u32 primary_light_type{}; u32 light_ref{}; bool shadow_bake{}; bool ignore_dynamic{};
    std::array<u8, 120> row{};                   // stock row verbatim; the encoder rewrites offsets/counts only
    std::vector<u16> stock_samples;              // the stock block's samples (12 fp16 per probe); G-V2 only, not keyed
};
struct ProbeSpec { u32 index{}; Vec3 position{}; };
// The map's authored look terms the sky law reads (CGFullScreenEffectSettings): the tonemap exposure (+156, base 2)
// and the fog colour the shader gets (+208 rgb x +224 intensity). A map with no look settings has the engine's
// defaults, exposure 0 and no fog.
struct SkyInputs { f32 exposure{}; Rgb fog{}; };
// Membership pinned by C-LOOK (probe_look_tests): every look field that changes a captured face.
struct ProbeLookTerms {
    Rgb world_ambient{}; f32 emissive_look_scale{1.f};
    // Stored words the capture reads today: ambient specular tint (3) and intensity, SG rough cutoff,
    // cubemap offset, fog density. Whether a capture should read them is the capture policy's call (R0/R1).
    std::array<f32, 7> captured_words{};
};   // membership pinned by C-LOOK (6.4)
struct StockLayout {
    u32 set_count{};
    std::vector<u32> pool;                       // stock LIGHTUV pool, R16G16_UNORM as u32
    struct Row { u64 bake_id{}; u32 first{}; u32 count{}; };
    std::vector<Row> meshes;                     // stock `meshes` table, stock order
    f32 texels_per_metre{}; u32 pad_texels{2};
    u32 lit_page{};                              // the CGLightMap page the level's baked statics read
    u32 page_count{};                            // the level's CGLightMap page count, kept by the bake
    // The stock lit page's blocks, read only when a static keeps its stock bake (kKeepStock): mip 0 of every
    // array slice, slice-major, at the page's own size (a set is 1024 x 1024; some stock pages are smaller).
    // Slots as the page: GI BC6H (sets x gi_slices), AO0, AO1 BC5, DirOcc, PunOcc BC4 (one slice per set).
    struct Page { u32 sets{}; u32 gi_slices{}; std::array<u32, 5> width{}, height{}; std::array<std::vector<u8>, 5> blocks; };
    Page page;
};
// read_page: the gather also reads the stock lit page's blocks, for a selective bake over the game's own bake.
struct StockState { bool lightmap_is_stock{}; bool probes_are_stock{}; bool read_page{}; };
struct BakeKeys { model::Sha256 lighting{}; model::Sha256 probes{}; };
struct BakeInputs {                              // immutable after gather; owns every byte it needs
    std::string level; std::string map_name; u64 corpus_id{}; u32 baker_version{kBakerVersion};
    u64 baker_build{baker_build_fingerprint()};
    BakeQuality quality{}; BakePreset preset{}; GiEncodingKind encoding{};
    FinalQualitySetting final_quality{};   // set_quality re-derives `preset` from it
    bool bake_volumes{};                         // BakeParts::volumes; in the lighting key
    bool blank_map{};                            // codecs::stock_world_removed: its stock volumes lit a removed world
    std::vector<BakeInstance> instances;         // sorted by nodeid
    std::vector<MeshRef>      refs;
    std::vector<BakeMesh>     meshes;            // sorted by key
    std::vector<BakeMaterial> materials;         // sorted by key
    std::vector<BakeTexture>  textures;          // sorted by key
    std::vector<BakeLight>    lights;            // sorted by row
    LightAssignment assignment;
    std::vector<VolumeSpec> volumes;             // stock order
    // The level's visibility (PVS) volumes. A volume probe outside all of them is outside the playable
    // space: the sky reaches it only along rays that leave the level, not by the short-range law
    // (VOL-PARITY). Empty: every probe is inside.
    std::vector<Obb> visibility_volumes;
    std::vector<ProbeSpec>  probes;              // the document's set, else stock order
    std::vector<Obb>        probe_parallax;      // parallel to probes; world boxes (probe_set.hpp)
    bool                    probe_set_is_stock{};   // read from the level's resource, not the document
    std::optional<codecs::ReflectionProbeResource> probe_base;   // the level's own tables, when it has them
    std::vector<Obb>        playable;            // the level's PVS volumes; none on a blank map or a PVS-less level
    ProbeLookTerms probe_look;
    u64            backdrop{};                   // backdrop_fingerprint: the backdrop the probe faces capture
    StockLayout stock;
    // A selective bake with no bake of ours under it: every texel no traced chart owns keeps the stock lit page,
    // so the game's original bake survives byte for byte outside what is re-lit (keep_stock_except).
    bool        stock_base{};
    StockState  stock_state;
    BakeKeys    keys;                            // bake_keys(*this), set by gather
};

// -- charts (C3) ---------------------------------------------------------------------------------------------
struct MeshSpan { u64 bake_id{}; u32 first{}; u32 count{}; };
struct InstanceChart { ActorId actor{}; i16 set{-1}; u32 first_span{}; u32 span_count{}; bool new_chart{}; };
struct IslandRect { ActorId actor{}; u32 ref{}; u32 island{}; u16 set{}; u16 x{}, y{}, w{}, h{}; };
struct ChartPlan {
    u32 set_count{};
    std::vector<u8> set_slices;                  // GI k each set is fitted and shipped at; empty: all level_slices
    u8 level_slices{};                           // the k of the level's lit page
    std::vector<InstanceChart> instances;        // parallel to BakeInputs::instances
    std::vector<MeshSpan> spans;                 // referenced by InstanceChart
    std::vector<MeshSpan> meshes_rows;           // the shipped `meshes` table, sorted by signed bake_id
    std::vector<u32> pool;                       // the shipped LIGHTUV pool
    std::vector<IslandRect> new_islands;
    u32 unlit_new{};                             // case (d) count
    bool identity{};                             // pool + meshes + word8 byte-equal to stock
    std::vector<Diagnostic> warnings;            // e.g. BAKE.CHART.SHRUNK: a prop baked below the level's density
};

// Where each chart set ships: sets at the plan's level k fill the level's lit page in set order, the
// others a second page of their own (one GI array serves one k).
struct SetPage { bool level_page{}; u32 index{}; };
inline std::vector<SetPage> set_pages(const ChartPlan& plan) {
    std::vector<SetPage> pages(plan.set_count);
    u32 on_level = 0, on_other = 0;
    for (u32 set = 0; set < plan.set_count; ++set) {
        const bool level = set >= plan.set_slices.size() || plan.set_slices[set] == plan.level_slices;
        pages[set] = {level, level ? on_level++ : on_other++};
    }
    return pages;
}
// The word8 a row whose charts were packed into `set` ships: the set's index within its model's page.
inline u32 page_word8(const std::vector<SetPage>& page_of_set, i16 set) {
    return set >= 0 && static_cast<u32>(set) < page_of_set.size() ? page_of_set[static_cast<u32>(set)].index
                                                                   : static_cast<u32>(static_cast<i32>(set));
}

// -- reports and raw GPU results -----------------------------------------------------------------------------
struct StageTiming { std::string stage; double ms{}; };
struct BakeReport {
    std::vector<StageTiming> stages;
    u64 rays{}; double rays_per_second{}; u32 sample_batch{};
    u32 texels_in_chart{}, texels_inside_geometry{}, dead_probes_filled{}, standins_in_capture{}, values_clamped{};
    u64 working_set_increment_peak{}, vram_peak{};           // over the idle editor
    std::string adapter, driver;
    std::vector<Diagnostic> warnings;
};
struct RawLighting {
    model::Sha256 key{}; u32 set_count{}; u32 slices_per_set{};   // 4 or 5: the widest set's k, the gi stride
    std::vector<u8> set_slices;                  // each set's k (<= slices_per_set); its extra slices stay zero
    std::vector<u16> gi;                         // RGBA16F [set][slice][y][x], 1024 x 1024
    std::vector<u8>  ao0, ao1;                   // RG8 [set][y][x]
    std::vector<u8>  dir_occ, pun_occ;           // R8  [set][y][x]
    std::vector<u32> owners;                     // [set][y][x] the texel's BakeInputs instance; kNoIndex out of chart
    std::vector<u8>  from_base;                  // per set, a selective rebake's: 1 = every texel copied from the base
    std::vector<u8>  from_stock;                 // [set][4x4 block] 1 = every texel is the stock page's; empty: no pins
    BakeReport report;
};
// A bake's lightmaps before encoding, kept in the bake cache so a selective rebake re-lights only some charts.
// raw.owners index `nodeids` (the baked inputs' instances).
struct LightmapBase {
    RawLighting raw;
    std::vector<u64> nodeids;
};
// What a selective rebake traces: `retrace` per BakeInputs instance (1 = light it again); every other charted
// texel whose owner sits on the same texel in `base` keeps the base's value.
struct LightmapRebake {
    const LightmapBase* base{};
    std::vector<u8> retrace;
};
struct VolumeBake {
    u32 index{};
    std::vector<u16> samples;                    // 12 fp16 per probe [R c0..c3, G c0..c3, B c0..c3], x fastest
    std::vector<u16> diffuse;                    // 3 fp16 per probe
    std::vector<u16> dirshadow;                  // 1 fp16 per probe (1 where not shadow_bake, as stock)
    std::vector<u16> lightshadow;                // 1 fp16 per probe; empty unless shadow_bake
    u32 dead_filled{};
};
struct RawVolumes { model::Sha256 key{}; std::vector<VolumeBake> volumes; BakeReport report; };
struct ProbeCube {
    u32 index{}; u32 face_size{256}; u32 mips{9};
    std::array<std::vector<u16>, 6> faces;       // RGBA16F; per face the mip chain 0..8 back to back; D3D face order
};
struct RawProbes { model::Sha256 key{}; std::vector<ProbeCube> cubes; BakeReport report; };

// -- artifacts: exactly what ships ---------------------------------------------------------------------------
enum class ArtifactRole : u8 { LightMapResource, GiTexture, Ao0Texture, Ao1Texture, DirOccTexture, PunOccTexture,
                               VolumeTexture, ProbeSidecar, ProbeResource };
struct ArtifactFile {
    ArtifactRole role{}; ResourceTypeHash type{}; Symbol64 name{};   // new ids are map-scoped (D4)
    std::string type_name;                       // engine type name, or the bucket "0x..." for payload files
    std::vector<u8> bytes;
};
struct ResourceRef { ResourceTypeHash type{}; Symbol64 name{}; };
struct LightingArtifacts {                       // P1 + P2
    model::Sha256 key{}; BakeQuality quality{}; CalibrationStatus calibration{}; f32 fit_error_ev{};
    u32 baker_version{kBakerVersion};            // the baker that wrote these bytes; another one is stale
    u64 baker_build{baker_build_fingerprint()};
    ChartPlan charts;
    std::vector<ArtifactFile> files;             // sorted by (type, name)
    std::vector<u8> irradiance_block;            // CGSceneData+280 member
    std::vector<ResourceRef> load_list_add, load_list_drop;
    BakeReport report;
    std::shared_ptr<const LightmapBase> lightmaps;   // the raw lightmaps of a fresh bake, for the cache; never serialised
};
struct ProbeArtifacts {                          // P3
    model::Sha256 key{}; model::Sha256 captured_over{};   // the lighting key, or the stock id of the level
    BakeQuality quality{};
    u32 baker_version{kBakerVersion};
    u64 baker_build{baker_build_fingerprint()};
    std::vector<ArtifactFile> files;             // the sidecar, then the tables author_probe_tables wrote
    BakeReport report;
};
struct LightingFingerprints;
struct ProbeSet;
struct BakeState {                               // what the viewport shows and an export ships
    std::shared_ptr<const LightingArtifacts> lighting;   // null: stock lighting ships
    std::shared_ptr<const ProbeArtifacts>    probes;     // null: stock probes ship
    std::shared_ptr<const LightingFingerprints> covers;  // a partial bake: what `lighting` is current for
                                                         // (partial_bake_from); null: the inputs it was baked at
    std::shared_ptr<const ProbeSet> fitted_probes;       // BAKE.PROBE.EMPTY: the set this bake fitted and captured for a
                                                         // level with none, for the editor to place; never cached
};
BakeQuality effective_quality(const BakeState&) noexcept;   // min over parts; a stock part counts as Final

// -- fingerprints and staleness (4.8) ------------------------------------------------------------------------
// Keyed on the actor's nodeid, the name hash a save + open keeps; ActorIds are allocated per open.
// `actor` is this document's id for that nodeid, carried so a stale summary can hatch it, and is
// never compared.
// `position` is the actor's world origin: surface_states' fallback for a static with no mesh bounds; never compared.
struct InstanceFingerprint {
    ActorNameHash nodeid{}; ActorId actor{}; u64 hash{}; Vec3 position{};
    bool operator==(const InstanceFingerprint& o) const { return nodeid == o.nodeid && hash == o.hash; }
};
// One lowered light: where it reaches. `everywhere` for a directional light (and the sun).
struct LightReach {
    u64 hash{}; Vec3 position{}; f32 range{}; bool everywhere{};
    bool operator==(const LightReach& o) const { return hash == o.hash; }   // the hash folds the whole row
};
struct LightingFingerprints {                    // Document fields only; no decode
    std::vector<InstanceFingerprint> instances;  // static instances, sorted by nodeid
    u64 lights{}, materials{}, volumes{}, probe_positions{}, calibration{};
    u64 probe_look{};                            // hash of the level look the capture bakes in
    u64 layers{};                                // family layers' bake toggles off their stock set; 0: as stock
    u64 backdrop{};                              // backdrop_fingerprint; 0: the level's own backdrop, untouched
    std::vector<u64> kept;                       // Document::kept_bakes ("Keep original bake"), sorted
    std::vector<LightReach> light_reach;         // the lowered lights, sorted by hash; empty when lowering refused
    bool lightmap_empty{};                       // stock set only: its light map has no baked page (light_map_is_empty)
    bool operator==(const LightingFingerprints&) const = default;
};
// Selective rebake: what one static surface needs against a bake. NeedsBake: added, moved or edited since.
// MayBeOutdated: within kNeighbourRadius of an added, moved or removed instance, or within a changed light's
// range plus kNeighbourRadius, or any surface after a level-wide edit (sun, environment, materials, volumes,
// calibration, layers); a hint, never re-lit by "out-of-date only".
enum class SurfaceState : u8 { Current, NeedsBake, MayBeOutdated };
struct InstanceBakeState { ActorId actor{}; SurfaceState state{}; };
struct StaleSummary {
    bool lighting_stale{}, probes_stale{};
    u32 changed_instances{}; bool lights_changed{}, materials_changed{}, look_changed{};
    u32 added_instances{};                       // statics the compared bake has no lighting for: what "new only" bakes
    bool layers_changed{};                       // a layer's bake toggle moved
    bool baker_changed{};                        // a bound part was baked by another kBakerVersion
    bool settings_changed{};                     // level_lighting_changed: lights, materials, layers, volumes, calibration
    bool never_baked{};                          // the level ships no baked lightmap and no bound bake lights it
    std::vector<ActorId> hatch;                 // sorted; shipped_staleness: out_of_date_actors of the surface states
};

}  // namespace echo::bakes
