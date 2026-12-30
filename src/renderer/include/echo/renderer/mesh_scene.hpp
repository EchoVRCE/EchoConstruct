#pragma once

// Real level geometry: the decoded CGInstancedModelResource meshes a level places, batched for
// drawing. No graphics API here -- this is a CPU-side build so it can be measured and tested
// without a device, exactly like scene.hpp.
//
// ★ WHERE THE BYTES COME FROM IS THE CALLER'S PROBLEM, NOT THE RENDERER'S. A mesh resource is two
//   files on disk and the renderer has no corpus path, no filesystem business and no way to know
//   whether a level was imported or authored. `MeshProvider` is the seam: the shell reads the
//   extract today, and the assembler's baked units fill the same interface later, without this
//   file changing.

#include <array>
#include <cstdint>
#include <span>
#include <vector>

#include <echo/codecs/probe_resource.hpp>
#include <echo/renderer/scene.hpp>

namespace echo::render {

// Declared in material_scene.hpp, which includes THIS header. The mesh build needs a material only
// to answer one question -- which TEXCOORD set the base colour samples -- and holding a pointer
// rather than the type keeps the geometry build compilable without the material half.
class MaterialCatalogue;

struct MeshBlobs {
    std::vector<u8> header;   // the resource's own file
    std::vector<u8> gpu;      // its GPU sidecar, keyed by the SAME asset hash
    // A mesh list's own CGSceneResource, keyed by the same asset: its +2832 material and +2888
    // shaderset tables are where the engine takes each draw's material. Empty when
    // the provider has none.
    std::vector<u8> scene;
    // A derived model (a Document ModelEdit): the stock model it was derived from. Its batches bind the
    // root's shaderset run while the level table holds no run of their own. 0 for every other asset.
    u64 root_model{};
};

struct MeshProvider {
    virtual ~MeshProvider() = default;
    // False means "this asset has no resource of this kind", which is ordinary and not an error:
    // plenty of placements reference assets the provider's bucket does not hold.
    virtual bool fetch(Symbol64 asset, MeshBlobs& out) = 0;
    // For a provider that serves Document-derived bytes ahead of the corpus: the assets whose bytes changed
    // since the last call, given the Document resources an edit touched (`all`: every one may have). A key
    // an edit removed or renamed is included. A corpus provider changes nothing.
    virtual std::vector<u64> changed_assets(std::span<const ResourceId>, bool /*all*/) { return {}; }
};

// The level's own scene resource and its level-named mesh list: the backdrop the engine draws with
// the level's world transform (CGScene::RenderLevelMeshes). Keyed by the level, so the provider
// fetches it and the renderer never spells a level.
struct EnvironmentProvider {
    virtual ~EnvironmentProvider() = default;
    virtual bool fetch_scene(std::vector<u8>& out) = 0;
    virtual bool fetch_scene_meshes(MeshBlobs& out) = 0;
    // CGReflectionProbeResourceWin10: the probes a backdrop row's k_probe_index picks from.
    virtual bool fetch_probe_resource(std::vector<u8>&) { return false; }
};

// ★ TWO RESOURCES, TWO BUCKETS, ONE SCENE. `statics` serves CGInstancedModelResource (the world
//   the level is built from) and `dynamics` serves CGMeshListResource (the per-actor and skinned
//   meshes). Either may be null, and a null one is not a failure: those placements keep their
//   markers, which is exactly what a missing asset already looks like.
struct MeshSources {
    MeshProvider* statics{};
    MeshProvider* dynamics{};
    // Optional. Present only so a submesh's UV SET can be read off its material while the vertices
    // are being written; null means every submesh bakes TEXCOORD0, which is what 507 of the 508
    // textured world materials ask for anyway.
    MaterialCatalogue* materials{};
    // ★ THE V AXIS, SETTLED BY LOOKING RATHER THAN BY ARGUING. D3D texture space puts (0,0) at the
    //   top-left; the UV set the art was authored in is called `map1`, which is Maya's default name
    //   and Maya's origin is BOTTOM-left. Whether the cooker flipped V is not stated anywhere in
    //   the decoded resources, and a wrong answer is invisible to every count and obvious in the
    //   picture. So both are rendered and committed as evidence
    //   (tests/evidence/rp_tex_vflip_*.png) and the default below is the one the pictures chose.
    bool flip_v{false};
    // Optional: null leaves the level's backdrop out of the scene.
    EnvironmentProvider* environment{};
    // [INFERRED] A skinned row is drawn only for CModelCR placements whose actor's CAnimationCR names a
    // Base or SetupAnim. The engine's draw path has no such gate (it requests the compute skin
    // on every submit; the rest pose is identity), but the game frames show none of the 47 unposed arena
    // rows (8 assets): hiding them passes all 30 calibrated rows and takes p01 local_de from 64.98 back to
    // 20.51 (PREVIEW_C2 Round 12). true draws them in bind pose, should an in-game counter-example appear.
    bool draw_unposed_skinned{false};
    // CModelCR rows without StartVisible (kInstanceHiddenAtRest) are not drawn, as in the game at rest.
    // true draws them, the way gameplay or a script would once it shows the model.
    bool draw_hidden_at_rest{false};
};

// How much of its asset's run a dynamic placement draws. A run is ordered by this, so every row draws
// a prefix: skinned rows the AllRows part, rigid rows AllRows and RigidRows.
enum class RestDraw : u8 { AllRows, RigidRows, None };
inline RestDraw rest_draw(u32 instance_flags, bool draw_unposed_skinned, bool draw_hidden_at_rest) {
    if ((instance_flags & kInstanceHiddenAtRest) != 0 && !draw_hidden_at_rest) return RestDraw::None;
    if ((instance_flags & kInstanceUnposed) != 0 && !draw_unposed_skinned) return RestDraw::RigidRows;
    return RestDraw::AllRows;
}

// One instanced draw: a submesh's index range, drawn once per placement that uses it.
struct MeshBatch {
    static constexpr u32 kNoShaderSet = 0xFFFFFFFFu;   // CGRenderParams' own "absent" value

    u32 index_count{};
    u32 first_index{};
    i32 base_vertex{};
    u32 first_instance{};    // into MeshScene::instances, which is sorted so a batch is contiguous
    u32 instance_count{};
    u32 material_index{};    // into the source resource's material-name table
    // ★ The material's CSymbol64, resolved HERE because only the mesh resource carries the table.
    //   0 means "this resource has no material table" -- which is not a decode failure but a
    //   property of CGMeshListResource, whose material array is supplied by the CALLER
    //   (CGMesh::Initialize indexes SGMeshInit+40) and is not in the file at all.
    u64 material{};
    u8  uv_set{};            // TEXCOORD index the material's uvset property named
    bool skinned{};          // its row is skinned: it draws the posed prefix of its placement run
    u32  run_count{};        // placements in the run at first_instance, drawn or not (instance_count <= run_count)
    // ★ WHAT THE LEVEL'S SHADERSET TABLE IS ADDRESSED BY, CARRIED HERE BECAUSE ONLY THE MESH BUILD
    //   SEES BOTH HALVES. `CGRenderParams+44` is an index into the LEVEL's own
    //   CGStaticInstanceResource+192 span for THIS model -- not into the model's baked
    //   SGMeshShaderSet table, which the engine does not read when a level override exists
    //   (CGInstancedModel::Load [libr15 25518368]). Both fields are needed together: the span is
    //   found by the model asset and the row within it by the index.
    //
    //   ★ SET ONLY ON THE CGInstancedModelResource PATH. `CGMeshListResource` assets are a
    //     different bucket in the same 64-bit hash space and the level's SAssetData map holds none
    //     of them, so filling these in for a dynamic batch would be a lookup that can only miss --
    //     or, on a collision, hit and draw another model's texture. `model_asset == 0` means "this
    //     batch is not addressed by the level table", which is a property of the resource.
    u64 model_asset{};
    u64 root_model{};   // MeshBlobs::root_model of the asset: its shaderset run while the table lacks model_asset's
    u32 shaderset_index{kNoShaderSet};
    // The model file's own `meshshadersets` row for this draw (+0 shaderset, +16 element). An instanced
    // model the level table places no run for binds this row. 0 when the model names none.
    u64 own_shaderset{};
    u32 own_element{};
    // The row's index in the model's mesh table -- the `m` of a lightmap bake id -- and its vertex
    // count. kNoMeshRow on dynamic meshes, which carry no baked lighting.
    static constexpr u32 kNoMeshRow = 0xFFFFFFFFu;
    u32 mesh_row{kNoMeshRow};
    u32 row_vertices{};
    u32 row_triangle_base{};   // the draw's first triangle within its mesh row's index list
    u32 backdrop_row{kNoMeshRow};   // a backdrop draw's row in the level's scene mesh list (mesh_row is cleared for it)
    // A CInstanceModelCR mesh (kInstanceModelRow): a CGInstancedModelResource drawn without a
    // lightmap row, so mesh_row is kNoMeshRow; not a dynamic mesh for ProbeContent::dynamics.
    bool instance_model{};
    // kUnscriptedInstanceModelRow: the same draw, on an actor no script can switch off.
    bool unscripted_instance_model{};
    // kCanvasReceiverRow: drawn with its canvas while one is bound (Game UI on), else as main draws it.
    bool canvas_receiver{};
    Aabb row_bounds{};   // the mesh row's model-space box; zero on batches not drawn from a model's or a mesh list's row
    // The level scene's backdrop draws (SceneMeshList). They bind (shaderset, element) straight from
    // the scene's +2888 row instead of through a model, sort translucents by CGRenderParams+88 before
    // distance, own one identity instance, and draw only while the backdrop is switched on.
    bool environment{};
    // A class -1 backdrop draw whose PS has no port: the generic law stands in for it.
    bool unported_backdrop{};
    u64  shaderset{};
    i32  sort_priority{};
    // A backdrop draw's row record in MeshScene::env_lighting (word offset); kNoEnvLight elsewhere.
    static constexpr u32 kNoEnvLight = 0xFFFFFFFFu;
    u32 env_light{kNoEnvLight};
};

// What the engine binds a scene mesh-list draw's lighting from (DYSON_BACKDROP.md Round 3), one record
// per row: {LPIDX, probe, lightmap set, lightmap page}, then, when the row names a page, its TEXCOORD4
// (LIGHTUV.xy) as two float words per row vertex. LPIDX packs as a static's: probe | dl << 8 | mask << 16.
inline constexpr u32 kEnvLightHeaderWords = 4;
inline constexpr u32 kEnvLightNone = 0xFFFFFFFFu;

// The interleaved vertex the marker cube already uses, so mesh draws reuse the SAME input layout,
// the SAME vertex shader and the SAME pipeline states. Nothing new enters the frame graph.
struct MeshVertexPNT {
    f32 pos[3]{};
    f32 normal[3]{};
    f32 uv[2]{};
    u32 colour{0xFFFFFFFFu};   // COLOR0, RGBA8; no stream means opaque white, as the game binds it
    f32 tangent[4]{};          // xyz, w the bitangent sign; all zero without a stream
    u32 colour1{0xFFFFFFFFu};  // COLOR1, the lit PS's BLEND (the layer weights)
    f32 uv1[2]{};              // TEXCOORD1, which the game's VS passes to UV1.zw unchanged
};

struct MeshScene {
    std::vector<MeshVertexPNT> vertices;
    std::vector<u32>          indices;
    std::vector<GpuInstance>  instances;   // sorted by batch
    std::vector<MeshBatch>    batches;
    std::vector<u32>          env_lighting;   // MeshBatch::env_light records
    // The assets that produced at least one batch. The renderer draws a MARKER for every placement
    // whose asset is NOT in here, so an undecodable mesh degrades to a visible marker rather than
    // to a hole in the level. Kept per KIND, because the two buckets are different namespaces and a
    // shared set would let a static hash suppress a dynamic placement's marker.
    std::vector<u64>          drawn_assets;
    std::vector<u64>          drawn_dynamic_assets;

    // ★★ THE WORLD-SPACE EXTENT OF THE GEOMETRY ACTUALLY DRAWN, and it exists because `SceneData`
    //    cannot supply one. `build_scene` grows its bounds by `kActorMarkerMetres` — half a metre
    //    around each PLACEMENT — because the Document holds no extent for an actor at all until
    //    `CStaticInstanceModelCR` / `CLevelAABBCR` / `CBoundingSphereCR` are decoded. On a stock
    //    level the union of 1,459 marker boxes approximates the arena and the error is invisible;
    //    on an authored import of ONE object it is a half-metre box, and the camera frames that
    //    while the mesh overflows every frame.
    //    ★ So the extent is measured HERE, where the vertices are: each batch's local AABB is walked
    //      from its own index range and every instance's 8 transformed corners grow this box. It is
    //      exact for an affine placement rather than a bounding-sphere approximation.
    //    ★ `has_bounds` is false when nothing was drawn, which is NOT the same as an empty box at
    //      the origin — a caller must fall back to the marker bounds rather than frame a point.
    Aabb bounds{};
    bool has_bounds{false};

    // ★ TWO TRIANGLE COUNTS, AND THEY ARE NOT INTERCHANGEABLE. `triangles` is the UNIQUE geometry
    //   held in the vertex/index buffers -- what memory costs. `triangles_drawn` multiplies each
    //   submesh by the placements that instance it -- what the GPU actually rasterises, and the
    //   number the over-draw comparison is about. Reporting only the first would understate the
    //   frame by the instancing factor.
    u64 triangles{};
    u64 triangles_drawn{};
    u32 assets_requested{};
    u32 assets_decoded{};
    u32 assets_missing{};      // the provider had no such resource -- ordinary
    u32 assets_failed{};       // the provider had one and it did NOT decode -- a defect
    u32 placements_drawn{};    // placements that resolved to real geometry
    u32 rows_near_tier{};      // mesh rows taken from the near tier
    u32 rows_all_tiers{};      // rows the naive "draw everything" form would have taken
    u32 rows_bad_index{};      // rows refused: an index past the row's own vertex buffer
    // ── The UV bake, published because a silent zero here is a level sampling one texel ──────────
    //
    // ★ THE UV SET IS CHOSEN PER SUBMESH, NOT PER MESH. A material names its base colour's UV set
    //   in the `layer0.uvset` property (measured: 0 on 507 of 508 world materials and 1 on exactly
    //   one), and the draws of a mesh row partition that row's vertex buffer, so each draw can
    //   write its own set into its own vertex range. `uv_draws_shared_range` counts the draws where
    //   that is NOT safe -- an index reaching outside the draw's own vertex span -- and those fall
    //   back to set 0 rather than overwriting a neighbour's coordinates.
    u32 uv_rows_without_set{};    // mesh rows whose vertex format carries no TEXCOORD at all
    u32 uv_draws_non_zero_set{};  // draws whose material named a set other than 0
    u32 uv_draws_shared_range{};  // draws refused a non-zero set because their indices leave it
    double build_ms{};

    // ── The CGMeshListResource (per-actor / dynamic) side of the same accounting ───────────
    //
    // ★★ THIS RESOURCE CARRIES NO LOD TIERS AND NONE IS INVENTED FOR IT. Measured over the whole
    //    bucket: no LOD table, `lodchildindices` empty on 626/626 files, `lod_near`/`lod_far` ==
    //    1e6 on 3,762/3,762 meshes (recon/meshlist_layouts §9.5). Its sibling HAS tiers and this
    //    one does not; applying the sibling's `rows_for_distance` here would be inventing a fact,
    //    so every mesh row of a dynamic asset is drawn and there is no tier counter below.
    //
    // ★ THE OVER-DRAW CONTROL IS `distinct_draws` INSTEAD, AND BOTH NUMBERS ARE PUBLISHED. A mesh
    //   row's draws partition its buffers exactly, and a REPEATED (first_vertex, vertex_count,
    //   first_index, index_count) range is a deliberate extra MATERIAL PASS: every repeat differs
    //   in `material_index` and `shaderset_index` and in nothing about its geometry. Corpus-wide
    //   that is 13,456,122 triangle submissions against 6,963,019 of distinct geometry, 1.93x.
    //
    //   ★★ THIS VIEWPORT DRAWS THE DISTINCT RANGES, ONCE EACH, AND THAT IS A DECISION WITH A
    //      REASON RATHER THAN A SAVING. Extra material passes are correct for final image fidelity
    //      in a renderer that HAS materials; materials are not in this resource at all
    //      (`CGMesh::Initialize` indexes a caller-supplied array, recon/meshlist_layouts §8) and
    //      this preview has one opaque pass, so a repeat would submit the same triangles through
    //      the same shader to the same pixels. What it would have cost is measured anyway and
    //      published as `dyn_triangles_all_passes`, so the choice is visible and reversible.
    u32 dyn_assets_requested{};
    u32 dyn_assets_decoded{};
    u32 dyn_assets_missing{};
    u32 dyn_assets_failed{};
    u32 dyn_assets_empty{};        // decoded to the valid 56-byte "no geometry" stub
    u32 dyn_rows{};                // mesh rows drawn -- EVERY row, because there are no tiers
    u32 dyn_rows_skinned{};        // rows whose vertex format carries BLENDINDICES/BLENDWEIGHT
    u32 dyn_unposed_skinned_hidden{};  // (placement, skinned row) pairs not drawn (MeshSources::draw_unposed_skinned)
    bool draw_unposed_skinned{};   // the MeshSources setting this scene was built with
    u32 dyn_hidden_at_rest{};      // placements not drawn because their row lacks StartVisible
    bool draw_hidden_at_rest{};    // the MeshSources setting this scene was built with
    u32 dyn_draws_skipped{};       // draws whose prim_type is not TRIANGLE LIST
    u32 dyn_draws_material{};      // draws bound to a material through their asset's scene resource
    u32 dyn_draws_materialless{};  // draws whose asset's scene resource names no material for them
    u32 dyn_draws_out_of_range{};  // draws whose index range leaves the row's buffer -- a defect
    u32 dyn_rows_bad_index{};      // rows refused: an index past the row's own vertex buffer

    // ★ TWO NAMED GAPS ON THIS PATH, PUBLISHED RATHER THAN PAPERED OVER.
    //
    //   SCENE SETS ARE NOT CONSULTED. `CGMeshData+128` carries a `scene_set_mask` and `CModelCR`
    //   carries `init.activescenesets` / `init.inactivescenesets`; the game shows a mesh only when
    //   its scene set is active. This viewport draws every row of every placement, so a level shows
    //   geometry the running game would have hidden. Filtering needs the scene-set state, which is
    //   not decoded -- and guessing which set is active would hide real geometry, which is the
    //   worse failure for an editor.
    //
    //   SKINNED ROWS ARE DRAWN IN BIND POSE, for posed placements only (MeshSources::draw_unposed_skinned). `dyn_rows_skinned` counts them. The resource carries
    //   blend indices and weights but no bone cache, so there is no pose to apply.
    u32 dyn_placements_drawn{};
    u64 dyn_triangles{};           // DISTINCT geometry held in the buffers
    u64 dyn_triangles_all_passes{};// what summing every renderparams row would have submitted
    u64 dyn_triangles_drawn{};     // distinct x placements -- what the GPU rasterises

    u32 env_batches{};             // backdrop draws appended from the level's scene mesh list
    u32 env_batches_unported{};    // of env_batches, class -1 materials whose unported PS is drawn with the generic law
    u64 env_triangles{};
    u32 env_rows{};                // backdrop rows with a lighting record
    u32 env_rows_paged{};          // of those, rows naming a lightmap page with a TEXCOORD4 stream

    std::vector<Diagnostic> diagnostics;
};

// Decodes every distinct mesh asset the scene references, keeps ONLY the near-field LOD tier, and
// batches placements so one submesh of one asset is a single instanced draw.
//
// ★ THE LOD TIER IS NOT OPTIONAL AND NOT HAND-ROLLED. Drawing every mesh row instead of one tier's
//   rows is 1,353,974 triangles against 844,068 on mpl_arena_a -- the previous editor's over-draw
//   defect, by name. `MeshResource::rows_for_distance` owns the selection because five stock files
//   break the naive index maths (one lists its tiers descending, four carry an empty tier with
//   first_row 0xFFFF between real ones, and 141 assets have a non-monotone band quartet).
MeshScene build_mesh_scene(const SceneData&, const MeshSources&);

// The level's own scene mesh list: CGMeshListResourceWin10\<level> and its 0xE642BFB1ABCF76DF
// sidecar, drawn by the engine with the level's model while the level is visible. Its draws index
// the scene's material table (+2832) and shaderset table (+2888). On mpl_arena_a these are the nine
// backdrop meshes (80 m to 1.1 km) behind the glass; on the menu levels, the type-14 sky dome.
// World-placed: one identity instance, no actor, so nothing here is pickable, editable or exported.

// One +2888 row (our notes 1.3): the shaderset, the material (== +2832[material_index]),
// the shader variant within the shaderset (libr15 PrivLoadMaterials, stride 1128) and the material index.
// A shader or law chosen by the shaderset alone is the wrong permutation for the arena's variant 1-3 draws.
struct SceneShaderBinding {
    u64 shaderset{};
    u64 material{};
    u32 variant{};
    u32 material_index{};
};

struct SceneMeshList {
    MeshScene        mesh;
    std::vector<SceneShaderBinding> batch_binding;   // parallel to mesh.batches; all zero when the table lacks the row
    u32 meshes{};
    u32 draws_bad_material{};           // material_index past the scene's material table
    u32 draws_bad_shaderset{};
    u32 draws_skipped{};                // not a triangle list, or a range past the row
};
Result<SceneMeshList> build_scene_mesh_list(const std::vector<u8>& header, const std::vector<u8>& gpu,
                                            std::span<const u64> materials,
                                            std::span<const std::array<u8, 24>> shadersets, bool flip_v,
                                            std::span<const codecs::ProbePoint> probe_points = {});

// A UV sphere of `radius` centred on the origin (the material ball): vertices and indices only, no batch.
MeshScene make_ball_sphere(f32 radius, u32 rings = 24, u32 segments = 48);

}  // namespace echo::render
