#pragma once
#include <optional>

// The bake's pure functions (BAKE design 4.6, frozen at BK-S). Reentrant, no globals, no I/O except
// through LevelSources. Functions a later packet implements fail loudly until it lands: a Result or
// Status carries Diagnostic{"BAKE.UNBUILT"}, anything else aborts with that code on stderr.

#include <span>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <echo_contracts.hpp>
#include <echo/document-model/scene_delta.hpp>
#include <echo/bakes/bake_gpu_layout.hpp>
#include <echo/bakes/bake_types.hpp>

namespace echo::bakes {

struct LevelSources {                            // implemented in shell-ui over the session's providers (BK9a)
    virtual ~LevelSources() = default;           // called only on the thread running gather
    virtual bool fetch(ResourceTypeHash type, Symbol64 name, std::vector<u8>& out) = 0;       // project, then level, then parent
    virtual bool fetch_payload(u64 bucket, Symbol64 name, std::vector<u8>& out) = 0;          // GPU sidecar buckets
    virtual bool fetch_stock(std::string_view level, ResourceTypeHash, Symbol64, std::vector<u8>& out) = 0;
};
Result<BakeInputs> gather_bake_inputs(const model::Document&, LevelSources&, const BakeSettings&, const LightAssignment&);
// Adds a family layer's gathered geometry (gathered with BakeSettings::occluders_only) to `into` as
// shadow-casting, light-bouncing surfaces that own no texels: its instances lose kReceiver and kNewInstance
// and no stock set, their refs no UVs, so nothing of the layer is charted, encoded or exported. Its lights,
// volumes and probes stay out. Everything is appended, so the level's own indices are unchanged; a mesh,
// material or texture both hold (same key) is shared. Layer nodeids are salted with `layer_level` so none
// collides with the level's own. The caller recomputes `into.keys`.
void add_occluder_layer(BakeInputs& into, const BakeInputs& layer, u64 layer_level);
model::Sha256 stock_lighting_id(const BakeInputs&);   // the stock bake the level shipped with; probes captured over it
BakeKeys bake_keys(const BakeInputs&);           // lighting: all P1/P2 inputs + quality + version; probes: 4.8
// The lighting key's data alone: no baker_version, no baker_build, so only the gathered data and preset move it
// (the fit's gather digest, LIGHTING-FIT-SHIP 4.7 (i) rev 3.4).
model::Sha256 gather_data_key(const BakeInputs&);

// Staleness (4.8). Geometry (instances, meshes, materials, lights, volumes) stales lighting and,
// through it, probes; a look edit stales probes only.
// Hashes only what gather reads: static props and light owners, lights, volumes, probes, the look,
// the three Opaque tables gather decodes (static instances, lightmap UV pool, scene) and the project
// meshes, materials and textures placed props draw. Dynamic actors (physics objects) do not occlude
// the static bake, so their component tables are not hashed. <= 30 ms on arena (BK9a gate).
LightingFingerprints fingerprints_of(const model::Document&);
// What fingerprints_of reuses between calls on one document: the resource walk (tens of MB of tables) and the
// lowered lights, so the editor re-hashes only the instances after a move. forget_edited drops what edits moved.
struct FingerprintMemo {
    bool resources_valid{}, lights_valid{};
    u64 walked_lights{}, surfaces{}, volumes{}, probes{};
    std::unordered_map<u64, u64> own_rows;   // by nodeid: the lightmap rows a prop draws with, out of `surfaces`
    std::unordered_map<u64, u64> mesh_shapes;   // by Mesh resource name: a placed Document mesh's geometry, folded into its props
    u64 lights{};
    std::vector<LightReach> light_reach;
};
LightingFingerprints fingerprints_of(const model::Document&, FingerprintMemo&);
// A move keeps both parts unless the actor carries a light; a delta kind it cannot place drops the whole memo.
void forget_edited(FingerprintMemo&, const model::Document&, std::span<const model::SceneDelta>);
// The backdrop the probe faces capture: the chosen source (another level's, or the level's own), hidden pieces
// and material swaps. 0 when the level's own backdrop is untouched. Lightmap texels never take backdrop
// occlusion (gather reads no scene mesh list), so only the probes depend on it.
u64 backdrop_fingerprint(const model::Document&);
StaleSummary compare(const LightingFingerprints& now, const LightingFingerprints& baked);
// A change no single object owns (a light, the sun, the environment, materials, volumes, calibration, layer bake
// toggles): it hatches nothing, and only a full bake brings every object up to it.
bool level_lighting_changed(const LightingFingerprints& now, const LightingFingerprints& baked);
StockState stock_state(const LightingFingerprints& now, const LightingFingerprints& stock);
// A static's world mesh bounds as the editor last drew it; sorted by nodeid for surface_states.
struct NodeBounds { ActorNameHash nodeid{}; Aabb box{}; };
// Every static instance of `now`, sorted by actor, with what it needs against `baked` (SurfaceState).
// Neighbours are measured between mesh bounds: `bounds` holds each present static's current box and a
// removed one's last box; a moved static's old box is its current one shifted back by the move. A static
// with no box is measured from its origin.
inline constexpr f32 kNeighbourRadius = 8.f;
std::vector<InstanceBakeState> surface_states(const LightingFingerprints& now, const LightingFingerprints& baked,
                                              std::span<const NodeBounds> bounds = {});
// The statics a bake must re-light against `states`, sorted: those that NeedsBake (added, moved or edited). The
// one staleness rule: the viewport hatches exactly these and "Bake out-of-date objects only" bakes exactly these.
// MayBeOutdated (a neighbour or a light changed) is a hint in the outliner; only a full bake or "selected only"
// re-lights it.
std::vector<ActorId> out_of_date_actors(std::span<const InstanceBakeState> states);
// Test seam: "self-only" marks only the edited instances themselves (no lights, no neighbours, no level-wide
// edits): selective_rebake_tests' must-fail. "origins" ignores the mesh bounds (the step (a) measure).
// "light-hatch" makes a changed light's range and level-wide edits NeedsBake again (the BAKEFIX rule).
// "tables-whole" hashes the gather tables level-wide, so a copy reads every surface out of date. Empty
// restores the product.
void set_surface_states_mutant(std::string_view name);
ProbeLookTerms probe_look_terms(const model::Document&);
SkyInputs sky_inputs(const model::Document&);
// The map's authored environment light (LevelFacts::sky: colour x intensity, scene-referred), or nullopt when its
// intensity is not above 0. When set it replaces the law's ambient_radiance x sky_scale in the occlusion-gated
// ambient term, exactly as stock bakes a level's environment (ENVRAD).
std::optional<Rgb> environment_radiance(const model::Document&);
// The factor the sky law puts on a row's ambient_radiance for a map with these look terms.
f32 sky_scale(SkyLaw, const SkyInputs&) noexcept;
// A row fitted to a stock level's own lightmaps (source "derived|<stock sha256>"). Its ambient_radiance is
// the fitted bake value, so neither the sky law nor the environment light rescales it.
bool is_derived_row(const LightAssignment&) noexcept;
// A row the light solver wrote (source "fitted|<level>"): the map's own law, its values in the map's lights,
// materials and sky. A map with one bakes on it, as one with a derived row does.
bool is_fitted_row(const LightAssignment&) noexcept;
// A blank map's template row (source "template|<key>"): its source level's settings over the '*' law, the
// ambient_radiance fitted for that level, so like a derived row's it is not rescaled.
bool is_template_row(const LightAssignment&) noexcept;
// The strength of the level's light strips (kLightStrip) over its other glow, held in emissive_scales under
// kLightStripsKey. 0: the law gives none, and the bake leaves the strips out.
f32 light_strip_scale(const LightAssignment&) noexcept;
void set_light_strip_scale(LightAssignment&, f32 scale);
// The strength of the level's light sheets over its other glow, held under kLightSheetsKey. 1: the law says nothing of
// them, and they glow as their material does.
f32 light_sheet_scale(const LightAssignment&) noexcept;
void set_light_sheet_scale(LightAssignment&, f32 scale);
// The strength at which a law that routes live spots and points InGi bakes the level's own, held under kLiveLampsKey.
// The game adds them live at full strength either way. 1: the law says nothing of it.
f32 live_lamp_scale(const LightAssignment&) noexcept;
void set_live_lamp_scale(LightAssignment&, f32 scale);
// The law's reflectance, held in emissive_scales under kReflectanceKey. The surfaces in the game's lightmaps throw back
// more light than their pictures show, and nearly without colour, so a law fitted to them may say so. An own map's says
// nothing, and its materials throw back their pictures.
Reflectance law_reflectance(const LightAssignment&) noexcept;
void set_law_reflectance(LightAssignment&, Reflectance);
// Gives a material as gathered that reflectance. One of the project's own keeps its picture.
void set_reflectance(BakeMaterial&, std::span<const BakeTexture>, Reflectance);
// The strength of one material's glow, held under its BakeMaterial::key: over its own glow, or a dark_sheet's radiance.
void set_glow_scale(LightAssignment&, u64 material_key, f32 scale);

Result<ChartPlan> plan_charts(const BakeInputs&);

struct LightTree {                               // BK-LT
    std::vector<gpu::LightNode> nodes;           // [0] = local root; empty when no local emitter
    std::vector<gpu::Emitter> emitters;
    std::vector<gpu::Light> lights;              // every non-Ignored light, row order
    std::vector<gpu::EmissiveTri> emissive_tris;
    std::vector<u32> directional;                // indices into lights
    std::vector<gpu::LightRegion> regions;       // the boxes confining lights (Light::region_first/count)
};
LightTree build_light_tree(const BakeInputs&);   // deterministic
// A light whose visibility the PunOcc map can hold: a RuntimePunOcc light, or a baked-only light flagged for it.
bool punocc_channel(const BakeLight&) noexcept;
// What a PunOcc light gives a surface at p facing n before occlusion: colour luminance x intensity x the
// runtime's distance and cone law x N.l. The visibility pass stores the visibility of the light giving most.
f32 punocc_contribution(const BakeLight&, Vec3 p, Vec3 n) noexcept;
// PunOcc holds one light's visibility per texel, so where a second shadowed light gives at least
// kPunOccOverlapShare of the strongest one's light, the second is shadowed by the first one's occluders.
inline constexpr f32 kPunOccOverlapShare = 0.5f;
inline constexpr u64 kPunOccOverlapWarnTexels = 256;   // a 16 x 16 texel patch
struct PunOccOverlap { u32 light_a{}, light_b{}; u64 texels{}; };   // indices into the lights span, a < b
// Adds the texels of one set, by the pair of the two strongest lights, to `counts`.
void count_punocc_overlaps(std::span<const BakeLight> lights, std::span<const gpu::Texel> texels,
                           std::vector<PunOccOverlap>& counts);
// One BAKE.PUNOCC.OVERLAP warning per pair over kPunOccOverlapWarnTexels, naming both lights, largest first.
std::vector<Diagnostic> punocc_overlap_warnings(std::span<const BakeLight> lights, std::span<const PunOccOverlap> counts);
// Every LightMaskBitFlags among the surfaces the bake traces; every bit when it traces none. A light whose
// light_mask misses all of them lights no surface at runtime, and the tree leaves it out, unless irradiance
// volumes of primary light type 2 name it: then it bounces (RuntimeOnly) only off surfaces inside their boxes.
u32 traced_light_masks(const BakeInputs&);
struct LightPick { u32 light{kNoIndex}; u32 emissive_tri{kNoIndex}; Vec3 point{}; f32 pdf{}; };
LightPick sample_light(const LightTree&, const BakeInputs&, Vec3 p, Vec3 n, f32 u0, f32 u1, f32 u2);   // CPU reference

// fitters (BK2)
inline constexpr u32 kFitNormals = 64;
struct IrradianceSamples { f32 e[kFitNormals][3]; };
IrradianceSamples irradiance_from_sh9(const f32 sh[9][3], Vec3 normal, Vec3 tangent, bool tangent_space);
struct Texel4 { f32 dc[3]; f32 dir[3][3]; };
Texel4 fit_gi4(const IrradianceSamples&, Vec3 geometric_normal);
struct Texel5 { f32 tap[5][3]; };
Texel5 fit_gi5(const IrradianceSamples&);
GiEncodingKind level_gi_encoding(const BakeInputs&);
GiEncodingKind model_gi_encoding(const BakeInputs&, u64 model);
u8 gi_slices_of(GiEncodingKind);
// The k an instance's GI-reading draws use, or the level's when none reads GI.
u8 instance_gi_slices(const BakeInputs&, const BakeInstance&);
// The game bakes one light's directional shadow (DirOcc). When several lights claim it (two sun-flagged lights,
// or an override beside the sun), the brightest keeps it and the others light at runtime with no baked shadow;
// the Warning names them. No diagnostic when at most one claims it.
std::optional<Diagnostic> keep_brightest_dir_occ(std::vector<BakeLight>&, const LightAssignment&);

// encoders (BK5c lighting, BK8b volumes, BK7a probes)
// BK5c; calls encode_volumes for the P2 half. With `base` (a selective rebake's), a page whose every set the raw
// copied from the base (RawLighting::from_base) and that holds the same sets as the base's ships the base's bytes.
Result<LightingArtifacts> encode_lighting(const RawLighting&, const RawVolumes&, const BakeInputs&, const ChartPlan&,
                                          codecs::BcEncoder&, const LightingArtifacts* base = nullptr);
// Why a viewport or the game could not load one of the textures the bake's CGLightMapResource names (each needs its
// resource, its GPU payload and a load-list entry in the bake), or nullopt when every one loads.
std::optional<std::string> missing_page_texture(const LightingArtifacts&);
// BK8b (volume_artifacts.cpp): appends 7 map-scoped 3-D textures per volume (irradiance 0..3 and
// diffuse R11G11B10F, dirshadow and lightshadow BC4), sets irradiance_block (stock rows with offsets
// and counts recomputed) and re-sorts the files. encode_lighting calls it only with baked volumes;
// with none, the stock block and textures ship.
Status encode_volumes(const RawVolumes&, const BakeInputs&, codecs::BcEncoder&, LightingArtifacts& in_out);
Result<ProbeArtifacts> encode_probes(const RawProbes&, const BakeInputs&, codecs::BcEncoder&);   // refuses mipcount 0

}  // namespace echo::bakes
