#pragma once
// The level's BAKED GI, resolved per placement and per mesh row, ready for the forward pass.
//
// What the engine does at static-instance init (`staticinit.c:770-805`):
// for mesh row m of the instance owned by actor A it looks up
// `bake_id = rad_hash_seeded(A, "mesh-<m>")` in the SI resource's `meshes` table, requires the
// row's vertex count to match, and hands the vertex shader that row's first vertex in the LIGHTUV
// pool; the instance's `word8` is the lightmap set, `LIGHTUV.z`. This file reproduces that lookup
// and nothing else. The arithmetic that consumes it lives in `baked_gi.hpp` and `shaders/scene.hlsl`.
#include <array>
#include <functional>
#include <span>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include <echo/bakes/bake_types.hpp>
#include <echo/codecs/probe_choice.hpp>
#include <echo/codecs/static_instance_resource.hpp>
#include <echo/document-model/document.hpp>
#include <echo/renderer/baked_gi.hpp>
#include <echo/renderer/decal_scene.hpp>
#include <echo/renderer/look_constants.hpp>
#include <echo/renderer/material_scene.hpp>
#include <echo/renderer/probe_scene.hpp>
#include <echo/renderer/mesh_scene.hpp>
#include <echo/renderer/scene.hpp>
#include <echo/renderer/volume_scene.hpp>

namespace echo::render {

struct LightmapProvider {
    virtual ~LightmapProvider() = default;
    virtual bool fetch_static_instances(std::vector<u8>& out) = 0;   // CGStaticInstanceResourceWin10
    virtual bool fetch_light_uv_pool(std::vector<u8>& out) = 0;      // 0xDD3FF9850E4EED35, R16G16_UNORM
    virtual bool fetch_light_maps(std::vector<u8>& out) = 0;         // CGLightMapResourceWin10
    virtual bool fetch_texture(Symbol64 asset, TextureBlobs& out) = 0;
    // CGSceneResourceWin10: its +280 member holds the irradiance volumes (volume_scene.hpp).
    virtual bool fetch_scene(std::vector<u8>&) { return false; }
    // Appends the scene resources of the sub-levels the engine loads under this level
    // (registry/level_session_roles.tsv); a level without sub-levels appends nothing.
    virtual void fetch_companion_scenes(std::vector<std::vector<u8>>&) {}
    // A bound bake's static-instance table and LIGHTUV pool for `doc`'s placements, as the export binds
    // them (the Document's rows with the bake's sets, `meshes` rows and pool). False: no bake is bound,
    // and the Document's tables apply.
    virtual bool fetch_bound_tables(const model::Document&, std::vector<u8>& /*table*/, std::vector<u8>& /*pool*/) {
        return false;
    }
    // Why the last fetch_bound_tables came back with an empty table (the export planner's refusal); empty
    // when it did not refuse.
    virtual std::string bound_tables_refusal() const { return {}; }
    virtual bool fetch_probe_resource(std::vector<u8>&) { return false; }   // CGReflectionProbeResourceWin10
    virtual bool fetch_probe_sidecar(std::vector<u8>&) { return false; }    // its payload, bucket 0x5004F0B9F6645271
    virtual bool fetch_decals(std::vector<u8>&) { return false; }           // CDecalCRWin10
};

// (set << 24) | five-slice bit | first pool vertex. `set` counts across every GI page (LightmapPageSets).
// build_lightmap_scene counts, and leaves unlit, a row whose set or first vertex does not fit (stock sets
// are < 256 and pools < 2^23 vertices; a re-bake may not be).
inline constexpr u32 kLightmapNone = 0xFFFFFFFFu;
inline constexpr u32 kLightmapFirstMask = 0x007FFFFFu;
inline constexpr u32 kLightmapFiveSlices = 0x00800000u;   // the row's page holds 5 GI slices per set, else 4 (1 on one-slice scenes)
inline constexpr u32 kLightmapSetShift = 24;
inline constexpr u32 kLightmapSetMax = 0xFFu;

u64 lightmap_bake_id(u64 actor_nodeid, u32 mesh_row) noexcept;

inline constexpr u32 kLightmapPlacementWords = 3;
// A dynamic CModel's LPIDX: its reflectioncb is the constant {probe 0, light_mask 1, lightmap 0, dirlight ~0}
// that the scene constructor writes, so it takes light channel 0 only.
// The dl byte stays 0: it cannot encode dirlight ~0, and the bound dynamic programs do not read it.
// scene.hlsl's DYNAMIC_LPIDX is the same value.
inline constexpr u32 kDynamicLightMask = 1;
inline constexpr u32 kDynamicLpidx = kDynamicLightMask << 16;
// The same constructor's k_dirlight_mask (all directional lights). LPIDX's dl byte cannot hold it, so the VS
// carries reflectioncb.k_dirlight_mask in its own 32-bit output (scene.hlsl DLMASK, DYNAMIC_DIRLIGHT_MASK).
inline constexpr u32 kDynamicDirlightMask = 0xFFFFFFFFu;

// A static instance's LPIDX as the engine packs it (SGInstanceDataPacked +28):
// probe | dl << 8 | LightMaskBitFlags << 16, where probe and dl are the low bytes of its SInstanceData
// row's +12 (`asset_word`) and +14 (`flag`). An instance with no row gets probe 0 and dl 0xFF.
u32 placement_lpidx(const codecs::StaticInstance* row, u32 light_mask) noexcept;

struct LightmapSpan {
    u32 first{};
    u32 count{};
};

// What static-instance init reads, keyed by actor nodeid, so an edit that renumbers the placements
// leaves every other prop's lighting where it was.
struct LightmapBinding {
    codecs::StaticInstanceResource        table;
    std::unordered_map<u64, u32>          row_of_actor;   // the actor's row in table.instances
    std::unordered_map<u64, LightmapSpan> span_of_bake;   // `meshes`: bake id -> LIGHTUV span
    std::unordered_map<u64, u64>          lit_as;         // placed prop -> whose rows it draws (L1C)
    std::unordered_map<u64, codecs::StockProbeWord> stock_probe;   // from the Document's own table, whatever is bound
    std::unordered_map<u64, u64>          page_of_model;  // SAssetData +16: the CGLightMap page a model's rows read
};

// One GI-carrying CGLightMap page inside the scene's single texture array. The engine binds a page per
// model (the engine copies SAssetData +16 into the draw) and a shader reads slice k * set + i with
// its own literal k, so a page's sets are numbered from `first_set` and its GI starts at slice
// k * first_set; its occlusion maps start at slice `first_set`.
struct LightmapPageSets {
    u32 page{};             // index in CGLightMapResource
    u32 first_set{};
    u32 sets{};
    u32 slices_per_set{};   // k: 1, 4 or 5
};

// One occlusion lightmap array (one slice per set, sampled at LIGHTUV.xyz): BC4_UNORM for DirOcc/PunOcc,
// the AO pair in whatever format the page ships. Empty when the level's page leaves the slot to the
// engine default.
struct OcclusionMap {
    u32             format{};
    u32             width{}, height{}, slices{};
    std::vector<u8> texels;   // slice-major, one mip per slice
    bool bound() const noexcept { return !texels.empty(); }
};

// A family layer's own baked lighting. The game loads a layer as a sub-level with its own CGLightMapResource and
// static-instance table, so its placements resolve through its binding, never the open level's. Its pages sit in the
// scene's arrays after the level's (merge_layer_lightmaps) and its pool after the level's (append_layer_pools). Atlases
// of one width and different heights share the array: each slice is padded to the tallest, and a pool's v is scaled
// by its atlas height over the array's, so every LIGHTUV still lands on the texel it names.
struct LayerGi {
    u32                           layer{};     // LiveScene::LayerScene::layer
    LightmapBinding               binding;
    std::vector<LightmapPageSets> pages;       // numbered in the scene's sets
    std::vector<u32>              uv_pool;
    u32                           uv_base{};   // where uv_pool starts in the scene's
    u32                           atlas_height{};
};

inline constexpr u32 kNoLayer = 0xFFFFFFFFu;   // LiveScene::kNone: the open level's own placement

struct LightmapScene {
    GiBlocker   blocker{GiBlocker::NoGiPage};   // None: the term runs
    std::string why;                            // what is missing when it does not
    GiEncoding  encoding{GiEncoding::Unknown};
    u32         slices_per_set{};
    u32         sets{};
    u32         gi_page{0xFFFFFFFFu};           // the first GI page's index (first_set 0): what CGMeshData+132 rows may name
    std::vector<LightmapPageSets> pages;        // every page carrying GI, in CGLightMapResource order
    LinearRgb   world_ambient;                  // k_world_ambient = ambient tint x intensity
    f32         fog_density{};                  // k_fog_density, read by the runtime lights' fog term
    f32         exposure{};                     // the level's authored k_exposure, whatever the display look
    bool        ambient_read{};                 // k_world_ambient came from the Document: a layer's GI may light it

    u32             gi_format{};                // BC6H_UF16
    u32             gi_width{}, gi_height{}, gi_slices{};
    std::vector<u8> gi_texels;                  // slice-major, one mip per slice
    u64             gi_uploaded_fnv1a{};        // of gi_texels as the preview uploaded them (it frees them)
    OcclusionMap    dir_occ;                    // k_dirlight_occlusion_map (BK14)
    OcclusionMap    pun_occ;                    // k_punctual_occlusion_map (BK14)
    OcclusionMap    ao0, ao1;                   // k_ambient_lightmap_ao0/1: the ambient specular's bent cone
    // The level's lights where the Document places them, routed; the renderer draws the Runtime* ones
    // (runtime_lights.hpp). Filled by the shell's loader; set_runtime_lights replaces them.
    std::vector<bakes::BakeLight> runtime_lights;
    // The bound bake whose tables the placements bind; every rebind re-reads them from it. Null: the
    // Document's tables.
    std::shared_ptr<LightmapProvider> baked_tables;

    LightmapBinding  binding;
    std::vector<u32> uv_pool;                   // one R16G16_UNORM pair per vertex
    // Per SceneData placement: {first row record, row count, LPIDX}; count 0 = no baked lighting.
    // Rebuilt from `binding` whenever the placements are renumbered (bind_lightmap_placements).
    std::vector<u32> placement_rows;            // kLightmapPlacementWords per placement
    std::vector<codecs::StockProbeWord> placement_stock_probe;   // per placement: its own row's probe word, else none
    std::vector<u32> row_records;               // kLightmapNone or (set << 24) | kLightmapFiveSlices? | first
    std::vector<LayerGi> layer_gi;              // the shown layers that carry their own GI
    std::vector<u32> level_pool;                // the open level's pool as read; uv_pool starts with it, scaled
    u32              level_atlas_height{};      // the open level's GI atlas height, before any layer padded the array

    u32 placements_baked{};      // at least one row resolved
    u32 placements_unbaked{};    // a mesh placement whose instance has word8 == -1 or no rows
    u32 placements_off_page{};   // of those, a lit row whose model's asset row names no GI page
    u32 placements_lit_unbound{};   // the table has rows under its actor's keys, yet none of them resolved
    std::vector<u32> lit_unbound_placements;   // which placements those are; a bind refuses the ones its bake charted
    std::vector<u8>  placement_baked;   // by placement: 1 when its own rows resolve, whether or not it draws probe-lit
    u32 placements_instance_model{};   // a CInstanceModelCR row: LPIDX only, never a lightmap row
    u32 placements_not_mesh{};         // its class is no static mesh asset
    u32 placements_no_drawn_row{};     // its model draws no mesh row
    u32 placements_no_actor{};         // no actor nodeid to key its row by
    u32 rows_resolved{};
    u32 rows_missing{};          // no bake id in `meshes`: the engine writes -1 here too
    u32 rows_count_mismatch{};   // bake id found, vertex count differs: the engine writes -1
    u32 rows_unaddressable{};    // set > kLightmapSetMax or span past the pool / kLightmapFirstMask
    std::vector<Diagnostic> diagnostics;
    VolumeScene volumes;   // the level's irradiance volumes for surfaces with no row (BK13b)
    ProbeScene  probes;    // the level's reflection probes for the ambient specular (BK13c)
    DecalScene  decals;    // the level's decals (decal_scene.hpp), built whatever the GI's blocker

    bool active() const noexcept { return blocker == GiBlocker::None; }
};

// How the scene pass shades one drawn placement of a batch on a level whose baked GI is live: the
// decision shade_forward takes (scene.hlsl), in its order. Only StandIn draws an editor colour in
// place of the engine's radiance, and each one carries the reason the preview has no engine path.
enum class SurfacePath : u8 { Unlit, Lightmapped, VolumeLit, EngineDefaultIrradiance, Emissive, StandIn };
inline constexpr std::size_t kSurfacePaths = 6;

// A drawn placement the level's lightmap does not reach; `why` is set for a StandIn only.
struct RowlessPlacement {
    u32         batch{};
    u32         placement{};
    SurfacePath path{};
    const char* why{};
};

struct SurfacePathCensus {
    std::array<u64, kSurfacePaths> instances{};
    u64                            flat_albedo{};   // lit, but a batch with no base-colour source
    std::vector<RowlessPlacement>  rowless;
};

SurfacePathCensus census_surface_paths(const MeshScene&, const MaterialScene&, const LightmapScene&,
                                       bool material_law, bool volume_lighting);

// k_world_ambient from the Document's post-process settings; false (with why) when it has none.
bool document_world_ambient(const model::Document&, LinearRgb& out, std::string& why);

// The Document's own static-instance table and LIGHTUV pool, which an add appends rows to. False
// when the Document does not model them (the level's files then stand in).
bool document_lightmap_tables(const model::Document&, std::vector<u8>& table, std::vector<u8>& pool);

// Replaces the binding and pool from a table and pool, with lit-as taken from `doc`. False (with
// why) when the table does not decode or the pool's size disagrees with it.
bool read_lightmap_tables(LightmapScene&, const model::Document&, const std::vector<u8>& table,
                          std::vector<u8> pool, std::string& why);

// Replaces the binding and pool from the bound bake's tables. Each placement then draws only its own
// baked rows (no lit-as), as the export binds a chart plan. False (with why) when they do not read.
bool read_baked_lightmap_tables(LightmapScene&, const model::Document&, LightmapProvider& baked, std::string& why);

// Placement rows and row records for the placements as they are numbered now.
// layer_of(placement) names a placement's layer (kNoLayer for the open level's); empty: every placement is the level's.
using PlacementLayer = std::function<u32(u32)>;
void bind_lightmap_placements(LightmapScene&, const SceneData&, const MeshScene&, const PlacementLayer& layer_of = {});
// After a bind: the term runs when any placement resolved a row, else it is refused.
void settle_baked_gi(LightmapScene&);
// A layer level's own pages and tables, loaded as the open level's are and bound to no placement.
LightmapScene build_layer_lightmaps(const model::Document& layer_doc, LightmapProvider&);
struct LayerLightmaps {
    const LightmapScene* gi{};
    u32                  layer{};   // LiveScene::LayerScene::layer
};
// The open level's arrays (take_gi_arrays) with each layer's GI and occlusion slices after them and each layer's
// binding in layer_gi. A layer without GI, or whose atlas cannot share the array, is left out with a diagnostic;
// with none merged the texels stay empty.
LightmapScene merge_layer_lightmaps(const LightmapScene& level, std::span<const LayerLightmaps> layers);
// Lays uv_pool out again: the level's pool, then each layer's, each scaled to the array's height.
void append_layer_pools(LightmapScene&);
// The array half of a scene (pages, sizes, GI and occlusion texels), moving the texels out of `from`.
LightmapScene take_gi_arrays(LightmapScene& from);
// Copies the array half's sizes and the layers' bindings into `to`; its texels stay with the caller.
void adopt_gi_arrays(LightmapScene& to, const LightmapScene& arrays);

LightmapScene build_lightmap_scene(const model::Document&, const SceneData&, const MeshScene&, LightmapProvider&);

}  // namespace echo::render
