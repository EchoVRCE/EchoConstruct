#pragma once

// Document -> drawable placements. No graphics API here either: a SceneData is a plain array of
// instances plus the bounds and the class census, so the scene build is testable, diffable and
// measurable without a device.
//
// ★ WHAT THIS READS, AND WHAT IT DELIBERATELY DOES NOT.
//
//   It reads `model::Document::actors` and nothing else: each actor's TRS, its visibility, and the
//   set of COMPONENT SYSTEM KEYS it carries. That is the whole input.
//
//   * It never touches `Document::identity` — `no-identity-literals` scans this module, and the
//     renderer has no business knowing which level it is drawing.
//   * It never enumerates `model::ResourceKind` and never reads `Document::resources`, so it cannot
//     branch on the presence or count of a ceiling-class resource (`ceiling-not-branchable`).
//   * It assumes NO registry field ordinal. A component is addressed by its system key alone, and
//     the key is resolved to a printable type name through `codecs::cr_emitter_for_system` — data,
//     not a table written here. See the DEFERRED note in scene.cpp for what that costs today.
//
// ★ THE TRS IS USED AS A WORLD TRANSFORM, AND THAT IS A RECORDED FACT, NOT A GUESS.
//   our notes (D3_actor_recipe.md §1, SOLID, 25/25 arena_a byte-exact round-trips):
//   a CTransformCR entry's `parentxf` SActorComponentPair is `{actor=-1, comp=-1}` — the transform
//   is not parented — while `Actor::parent` comes from a different column of the actor table (the
//   scene-graph link). Composing through `Actor::parent` would therefore move every child actor.
//   `tests/preview_main.cpp` MEASURES the parented-transform population per level rather than
//   trusting this paragraph, and publishes the count.

#include <span>
#include <string>
#include <vector>

#include <echo/document-model/document.hpp>
#include <echo/renderer/affine.hpp>
#include <echo/renderer/camera.hpp>

namespace echo::render {

// 64 bytes: a 3x4 affine plus four words. Matches the HLSL `Instance` in shaders/scene.hlsl.
struct GpuInstance {
    f32 world[12]{};   // row-major float3x4; column 3 is the translation
    u32 rgba{};        // 0xAABBGGRR, the byte order a UNORM4 vertex/structured read expects
    u32 flags{};       // see InstanceFlag
    u32 klass{};       // index into SceneData::classes
    u32 pad{};         // the placement: this instance's index in SceneData::instances
    f32 colour[4]{1.f, 1.f, 1.f, 1.f};   // the placement row's r,g,b,a (CStaticInstanceModelCR +48)
};
static_assert(sizeof(GpuInstance) == 80, "the HLSL StructuredBuffer stride is pinned at 80 bytes");

enum InstanceFlag : u32 {
    kInstanceVisible  = 1u << 0,
    kInstanceSelected = 1u << 1,
    kInstanceUnposed  = 1u << 2,   // a CModelCR placement whose actor's CAnimationCR names no Base/SetupAnim
    kInstanceModelRow = 1u << 3,   // a CInstanceModelCR placement (the goal's scripted meshes): volume-lit, no lightmap row
    kUnscriptedInstanceModelRow = 1u << 4,   // a CInstanceModelCR placement on an actor with no CScriptCR: nothing disables it
    // A CModelCR row without StartVisible (component_flags 0x10) on an actor without a CScriptCR.
    // InitModelCI hides every model node and activation shows only rows with the bit, so
    // the game draws none of these at rest (a scripted actor's row is left drawn: scene.cpp).
    kInstanceHiddenAtRest = 1u << 5,
    kInstanceLayer = 1u << 6,   // a read-only family layer's placement (LiveScene::set_layers): dimmed on request
    // A CInstanceModelCR placement on a scripted actor that carries a CTextureOverrideCR: the model an Override
    // canvas is drawn on (UI_GIZMOS U4). Drawn while the preview binds canvases with Game UI on; otherwise
    // under the switch it also carries, as main drew it; a scripted receiver, which main never drew, is skipped.
    kCanvasReceiverRow = 1u << 7,
    // A static the export ships as a movable (an import no bake covers, LiveScene::set_probe_lit): no lightmap
    // row, volume-lit under SceneData::probe_lit_light_mask, as the game draws it.
    kProbeLitRow = 1u << 8,
    kInstancePreviewCulled = 1u << 9,   // the visibility preview (VISZONES 5.11) says the game culls it from here
    kInstanceBall = 1u << 10,   // the material ball (CaptureOptions::ball): lit from the frame's ball_* words, no placement
    // The user's Hide (editor view state, ui/view_hide.hpp): not drawn in either view, never picked by the viewport.
    kInstanceUserHidden = 1u << 11,
    kInstanceUserLocked = 1u << 12,   // the user's Lock: drawn, but viewport clicks go through it
};
// The flags that pick which preview switch draws a placement. A batch is drawn or skipped whole, so the
// placements of one instance run share them (build_mesh_scene splits an asset's placements by them).
constexpr u32 kDrawSwitchFlags = kInstanceModelRow | kUnscriptedInstanceModelRow | kCanvasReceiverRow;

// One distinct combination of component systems, which is what an actor's KIND amounts to in a
// Document that carries no names. Counts are published so the legend has a denominator.
enum class ClassKind : u8 {
    ComponentSet,   // the actor carries no placement row: keyed by which component systems it has
    MeshAsset,      // keyed by the mesh the placement references -- what the level is built FROM
    // ★ THE PER-ACTOR / DYNAMIC MESH, AND IT IS A SEPARATE KIND FOR A REASON THAT IS NOT
    //   COSMETIC. A `CModelCR` row's `init.modelasset` names a CGMeshListResource; a
    //   `CStaticInstanceModelCR` row's `asset` names a CGInstancedModelResource. The two are
    //   different containers in different buckets, and the key alone does not say which. Folding
    //   them into one kind would let a hash that exists in both buckets be fetched from the wrong
    //   one, and the failure would be a plausible mesh in the right place.
    DynamicMeshAsset,
};

struct SceneClass {
    ClassKind               kind{ClassKind::ComponentSet};
    u64                     key{};
    std::vector<CsNameHash> systems;    // canonical order, deduplicated
    std::vector<std::string> names;     // resolved type names, "0x…" where the key is unknown
    u32                     count{};
    u32                     rgba{};
};

// A button a script on an ancestor shows and places when its menu opens. It has no script of its own and
// codecs::RestModels hides its model at rest (ruling #209b), so the game at rest, the bake and the export leave
// it out. The viewport draws it where the file leaves it, the editor marks it, and the user
// folds it away with Hide.
struct ScriptPlacedButton {
    u32 actor{};          // index in doc.actors
    u32 script_actor{};   // the nearest ancestor that runs a script
    u64 script{};         // that ancestor's script: the one that shows models on actors it names, else its first
};
// Sorted by actor. Scans the document once.
std::vector<ScriptPlacedButton> script_placed_buttons(const model::Document&);

struct SceneData {
    // ★ THE FIRST `actor_instances` ENTRIES ARE ACTOR-INDEXED: instances[i] is doc.actors[i]. That
    //   is what makes `select_instance` an O(1) write instead of a search, and the editor's tree
    //   selection depends on it. Any extra placement rows an actor carries beyond its first are
    //   appended AFTER that prefix, so adding them cannot renumber a selection.
    std::vector<GpuInstance> instances;
    u32 actor_instances{};
    // Per placement (parallel to `instances`): the owning actor's index in doc.actors. Every
    // placement is drawn at its actor's world transform -- 4.1: the actor transform is the single
    // source of truth and export derives the placement's `init_*` copy from it.
    std::vector<u32> placement_actor;
    // Per placement (parallel to `instances`): the index in its actor's `components` of the row that
    // placed it, kNoComponent for an actor drawn as a marker. A part pick selects this row.
    static constexpr u32 kNoComponent = 0xFFFFFFFFu;
    std::vector<u32>     placement_component;
    // Per placement (parallel to `instances`): its CStaticInstanceModelCR LightMaskBitFlags, the high half
    // of the LPIDX the forward shader gates every runtime light with. kAllLightMask where the row has
    // none (a dynamic model, a marker) or the registry does not name the field; a dynamic draws with
    // kDynamicLpidx (lightmap_scene.hpp) instead.
    static constexpr u16 kAllLightMask = 0xFFFF;
    std::vector<u16> placement_light_mask;
    u16              probe_lit_light_mask{kAllLightMask};   // the light mask every kProbeLitRow placement draws under
    // Placements whose named CTransformCR pose differs from the actor's own TRS on import. Such a
    // placement is drawn at the actor pose, not the stale copy; nonzero is a report, not an error.
    u32 placements_off_actor{};
    // Per actor, in doc.actors order. `actor_world` is the actor's TRS as a matrix: it is already
    // a world transform (see the note at the top; measured again by tests/edit_latency_main.cpp,
    // where a child's position sits a median 0.06 m from its parent's and ~68 m from the origin
    // on mpl_combat_dyson), so nothing is composed through `actor_parent`, which is kept for
    // reference and is kNoActor for a root.
    static constexpr u32 kNoActor = 0xFFFFFFFFu;
    std::vector<ActorId> actor_ids;
    std::vector<u64>     actor_nodeids;   // parallel to actor_ids; keys the baked lightmap rows
    std::vector<u32>     actor_parent;
    std::vector<Affine>  actor_world;
    u32 parented_actors{};
    std::vector<SceneClass>  classes;     // sorted by count, descending
    // The true extent of every actor placement. Drawn as the bounds wireframe, always.
    Aabb  bounds{};
    // ★ WHERE THE LEVEL ACTUALLY IS, and what the camera frames. `mpl_combat_dyson` places a
    //   handful of actors ~200 m out while its content sits in a cluster a fraction of that across,
    //   so framing `bounds` put the whole level on screen as a speck -- true, and useless. `focus`
    //   is Tukey's standard outlier fence per axis (Q1 - 1.5*IQR, Q3 + 1.5*IQR), clamped to
    //   `bounds`: a textbook definition of "outlier", not a threshold anybody picked. The outliers
    //   are not hidden -- `bounds` is still drawn, so they stay one keypress away.
    Aabb  focus{};
    u32   actors{};
    u32   visible{};
    // Placement rows read through FieldAccess (14 §12). Published because a zero here on a level
    // that ships CStaticInstanceModelCR means the field reads came back empty, which is the one
    // failure that otherwise looks exactly like a level with no geometry.
    u32   placement_rows{};
    u32   placements_posed{};    // rows whose `transformname` named a transform that was found
    u32   placements_dangling{}; // rows that named one that is NOT there -- a defect, never normal
    u32   distinct_assets{};
    // The per-actor / dynamic side of the same census: `CModelCR` rows and the distinct
    // CGMeshListResource assets they name. Published for the same reason as the static counters --
    // a zero on a level that ships CModelCR rows means the field reads came back empty.
    u32   model_rows{};
    u32   distinct_dynamic_assets{};
    // `CInstanceModelCR` rows: every row read, and the ones placed (the goal script's highspec rows).
    u32   instance_model_rows{};
    u32   instance_model_rows_placed{};
    u32   instance_model_team_overrides{};   // placed goal rows whose team_index a script override sets
    u32   instance_model_rows_unscripted{};   // placed on actors with no CScriptCR
    u32   instance_model_rows_shown{};        // of those, the assets the game shows at rest (drawn with the goal rows)
    u32   instance_model_rows_canvas{};       // placed as canvas receivers (kCanvasReceiverRow)
    // render.kiosk_model: the placements drawing a kiosk page's screen model at its spot, ascending. Empty while
    // the gate is off or absent.
    std::vector<u32> kiosk_model_placements;
    bool             kiosk_model_gate_on{};   // the gate's answer this scene was built with
    u64   revision{};
    double build_ms{};
    // Built with the scene, so a reader never scans for them. Empty under ECHO_SCENE_NO_CANVAS_RECEIVERS.
    std::vector<ScriptPlacedButton> script_placed_buttons;
};

// One instance per actor, in `doc.actors` order, so a selection is an O(1) write rather than a
// rebuild. `revision` is the caller's own change counter and is only carried, never interpreted.
SceneData build_scene(const model::Document&, u64 revision);

// render.kiosk_model (FW-KIOSK). A kiosk page is an Override canvas row (CCanvasUICR with a texture and no model)
// on an actor that carries no model of its own; the game draws it on a model it attaches at run time, which the
// editor otherwise stands in for with the pointer interface's curved strip. While the gate returns true, build_scene
// draws at each such actor, under the actor's frame, the model of a stock receiver of the same texture in this
// document (the first CModelCR on an actor whose Override row replaces it). No such receiver: nothing is drawn.
// The app installs the gate once at start (app/kiosk_view.cpp); build_scene calls it once per build. Null: off.
using KioskModelGate = bool (*)();
void set_kiosk_model_gate(KioskModelGate) noexcept;
// True while the gate answers otherwise than when `scene` was built. The viewport asks once a frame and rebuilds,
// so the switch redraws at once rather than at the next edit (FWR-8).
bool kiosk_model_gate_changed(const SceneData& scene);
// fw_kiosk's "on-strip" must-fail: the canvas bind keeps the curved strip under a page drawn on its kiosk model.
bool kiosk_on_strip_mutant() noexcept;

// Moves the selection highlight. Cheap by construction: no rebuild, no reallocation.
void select_instance(SceneData&, std::size_t actor_index) noexcept;

// The named capture poses, DERIVED from the scene's own bounds rather than chosen by whoever is
// writing the test (`05` §6.1). `index` selects among them; `preview_pose_name` names it.
std::size_t      preview_pose_count() noexcept;
std::string_view preview_pose_name(std::size_t index) noexcept;
FlyCamera        preview_pose(const Aabb& bounds, std::size_t index, f32 aspect) noexcept;

}  // namespace echo::render
