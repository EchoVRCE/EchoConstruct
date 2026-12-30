#pragma once

// The editable scene the viewport draws, kept current by edits instead of rebuilt by them. No
// graphics API: it owns the CPU copies of the three instance arrays (placements, markers, mesh
// instances), knows which slots of each an actor owns, and records which slots changed so the GPU
// side uploads only those. A transform edit is O(moved actors): nothing follows implicitly, so a
// moved subtree arrives as one delta per actor. Add / remove re-runs build_scene and re-batches the
// decoded meshes; an asset the library lacks is decoded alone and appended (extend_library).

#include <array>
#include <memory>
#include <optional>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <echo/document-model/document.hpp>
#include <echo/renderer/affine.hpp>
#include <echo/renderer/face_pick.hpp>
#include <echo/renderer/mesh_scene.hpp>
#include <echo/renderer/scene.hpp>

namespace echo::render {

class ShaderSetLink;
struct LightmapScene;

struct Ray {
    Vec3 origin{};
    Vec3 dir{};   // need not be normalised; PickHit::distance is then in units of |dir|
};

struct PickHit {
    ActorId actor{};
    f32     distance{};
    Vec3    point{};
    bool    front_facing{true};   // the hit triangle's vertex normals face the ray's origin
    // The hit triangle by its model's mesh-table row and its index in that row (kNoMeshRow on a
    // marker or a row-less draw), and the placement hit, valid until the next structural rebuild.
    u32 mesh_row{MeshBatch::kNoMeshRow};
    u32 triangle{};
    u32 placement{0xFFFFFFFFu};
    // A read-only layer's placement: its LiveScene::LayerScene::layer, and `actor` is ActorId{} so nothing selects it.
    u32 layer{0xFFFFFFFFu};
    // The hit triangle's world-space corners (none on a marker cube) and the hit point's weights on them, in order.
    std::optional<std::array<Vec3, 3>> tri;
    Vec3                               bary{};
};

// The ray through pixel (x, y) of a width x height view, pixel centres at +0.5, y down.
Ray ray_through_pixel(const FlyCamera&, f32 x, f32 y, u32 width, u32 height) noexcept;

// What a pick may hit. The default is every placement, which is what pick_exhaustive() holds pick() to;
// the preview narrows it to what its viewport draws.
struct PickFilter {
    bool markers{true};             // the marker cube of an actor without a mesh
    bool hidden_in_game{true};      // batches the game does not draw at rest (LiveScene::hidden_in_game)
    bool unscripted_drawn{false};   // the preview's unscripted switch is on: those batches are drawn in game
    // False: only the faces the scene pass rasterises. It culls back faces by world-space winding on every
    // batch, two-sided materials included (MaterialPass::two_sided), so a mirrored placement shows its other side.
    bool back_faces{true};
    bool user_hidden{true};   // false: skip what the user hid (kInstanceUserHidden)
    bool user_locked{true};   // false: skip what the user locked (kInstanceUserLocked), so a click reaches what is behind
    std::span<const ActorId> skip{};   // sorted; never hit (a vertex snap skips the selection it drags)
};

struct PickStats {
    u32 candidates{};           // placements whose bounds the ray entered
    u32 triangle_tests{};
    u32 meshes_tested{};
    u32 nodes_visited{};        // tree nodes entered: the placement tree's and the mesh trees'
};

// What the edit path did, counted so a bench can prove which path ran.
struct LiveCounters {
    u64 transform_updates{};     // actors whose world matrix was re-derived
    u64 slots_patched{};         // instance slots marked for upload
    u64 structural_rebuilds{};   // build_scene re-runs for add / remove / component edits
    u64 library_extensions{};    // extend_library calls that appended geometry
    u64 assets_appended{};       // mesh assets those calls added to the library
};

class LiveScene {
public:
    static constexpr u32 kNone = 0xFFFFFFFFu;

    void reset(SceneData scene, MeshScene mesh);

    // Read-only levels drawn with the document (the D2 composite view). Their placements follow the
    // document's in every array, flagged kInstanceLayer, and survive rebuild_structure; their actors
    // have no actor_index, so selection, edits and the hatch never reach them, and their marker cubes
    // are neither drawn nor picked. reset() drops them: a new level sends its own. Their mesh classes
    // resolve through take_unresolved_assets / extend_library like an edit's.
    struct LayerScene {
        u32       layer{};   // the caller's index, returned in PickHit::layer
        SceneData scene;
        // The layer level's own shaderset table: the game loads a sub-level with its own static instances, so
        // the layer's classes bind their materials through it. Null binds them through the open level's.
        std::shared_ptr<ShaderSetLink> link;
        // The layer level's own baked lighting (build_layer_lightmaps); null draws its placements without a lightmap.
        std::shared_ptr<const LightmapScene> lightmaps;
    };
    void set_layers(std::vector<LayerScene>);
    const std::vector<LayerScene>& layers() const noexcept { return layers_; }
    u32  layer_of(u32 placement) const noexcept;   // kNone for the document's own
    u32  document_placements() const noexcept { return doc_placements_; }
    u32  document_actors() const noexcept { return doc_actors_; }
    // Changes whenever placements' geometry may have: reset() and a library extension that appended meshes.
    u64  geometry_serial() const noexcept { return geometry_serial_; }
    std::size_t layer_count() const noexcept { return layers_.size(); }

    // Drag path: draws the actor's placements at `world`. The document state is untouched, so a
    // cancelled drag is undone by any transform delta for the actor. Children do not follow here:
    // the controller previews every actor of a dragged subtree, one call each.
    bool set_actor_world(ActorId, const Affine& world);
    // Commit / undo / redo path: re-reads the actors' TRS from the document. Children are not
    // implied; the command that moves a parent carries its children's new transforms as deltas.
    void update_transforms(std::span<const ActorId>, const model::Document&, u64 revision);
    // Add / remove / component edits: build_scene again, then re-batch the existing mesh groups.
    // Placements of an asset the mesh library does not hold draw as markers until extend_library.
    void rebuild_structure(const model::Document&, u64 revision);
    // The mesh classes some placement references that the library has no group for. Each is
    // returned once per level, so an asset that will not decode stays a marker instead of being
    // fetched again on every edit; the level's own classes count as already tried. `retry_tried`
    // returns them anyway, for when a resource edit may have supplied one.
    std::vector<SceneClass> take_unresolved_assets(bool retry_tried = false);
    // Appends `extra` -- build_mesh_scene over one probe placement per class of `classes`, class
    // index = position in `classes` -- to the library and re-batches. Returns the first new batch.
    u32 extend_library(std::span<const SceneClass> classes, MeshScene extra);
    // The static mesh assets among `keys` stop drawing their library geometry, so their placements draw
    // markers until extend_library decodes the new bytes. The old geometry stays in the library, unreferenced,
    // until the level reloads; their face BVHs are dropped. Returns the groups retired.
    u32 retire_assets(std::span<const u64> keys);
    // How many of `keys` the library draws as static mesh assets.
    u32 count_drawn_assets(std::span<const u64> keys) const;
    void set_selection(std::span<const ActorId>);
    // The actors the visibility preview culls (kInstancePreviewCulled); kept across rebuilds like the selection.
    void set_preview_culled(std::span<const ActorId>);
    // The actors the user hid and locked (kInstanceUserHidden, kInstanceUserLocked); kept across rebuilds and resets
    // by ActorId, like the visibility preview's set.
    void set_user_hidden(std::span<const ActorId>);
    void set_user_locked(std::span<const ActorId>);
    // The instances drawn with the stale-lighting hatch; kept across edits like the selection.
    void set_hatch(std::span<const ActorId>);
    // The statics drawn as the export ships them, volume-lit under `light_mask` with no lightmap row (kProbeLitRow), and
    // the imports that move.
    // Kept across edits and resets by actor. Returns whether any placement changed; the caller rebinds lighting.
    bool set_probe_lit(std::span<const ActorId>, u16 light_mask);
    // The out-of-date statics drawn without the hatch: a placement keeps its last bound bake while its own rows
    // resolve, else it draws probe-lit like the set above, so a never-baked object is not black. Kept like the
    // probe-lit set. Returns whether a placement changed; the caller rebinds, then calls resolve_unbaked_fallback.
    bool set_unbaked_fallback(std::span<const ActorId>);
    // Against a bind's LightmapScene::placement_baked: true when a flag changed and the placements must bind again.
    bool resolve_unbaked_fallback(std::span<const u8> placement_baked);
    std::span<const ActorId> unbaked_fallback() const noexcept { return unbaked_fallback_; }
    // The receiver placements whose own mesh shows a canvas (CanvasBind::shown_placements, passed in by the
    // editor's canvas wiring). Their actors' marker cubes go last in markers(), for the preview to hide while
    // it draws canvases; they are still picked. Kept across edits by actor, like the hatch.
    void set_canvas_shown_placements(std::span<const u32> placements);

    const SceneData&             scene() const noexcept { return scene_; }
    const MeshScene&             mesh() const noexcept { return mesh_; }
    // The markers of actors whose canvas shows on their own mesh come last, so the first markers().size() -
    // canvas_receiver_markers() are the rest.
    std::span<const GpuInstance> markers() const noexcept { return markers_; }
    u32                          canvas_receiver_markers() const noexcept { return canvas_receiver_markers_; }
    std::span<const u32>         selected_placements() const noexcept { return selected_; }
    std::span<const u32>         hatched_placements() const noexcept { return hatched_; }
    std::span<const ActorId>     selection() const noexcept { return selection_; }
    u32  actor_index(ActorId) const noexcept;          // kNone when unknown
    // An actor index's placements, ascending; empty when unknown.
    std::span<const u32> placements_of(u32 actor_index) const noexcept {
        if (static_cast<std::size_t>(actor_index) + 1 >= placements_first_.size()) return {};
        return {placements_.data() + placements_first_[actor_index], placements_first_[actor_index + 1] - placements_first_[actor_index]};
    }
    bool is_marker(u32 placement) const noexcept { return group_of_placement_[placement] == kNone; }   // the marker cube
    // The world-space corners of the placement's own box (its mesh's bounds, or the marker cube), bit 0/1/2 = hi x/y/z.
    std::array<Vec3, 8> placement_corners(u32 placement) const noexcept;
    u32  mesh_slot(u32 placement) const noexcept { return mesh_slot_[placement]; }
    std::span<const MeshBatch> group_batches(u32 placement) const noexcept;

    // Slots changed since clear_dirty(). `all_*` means the array was rebuilt (and may have resized).
    struct Dirty {
        std::vector<u32> markers;
        std::vector<u32> meshes;
        bool             all_markers{};
        bool             all_meshes{};
        bool             overlay{};
        bool any() const noexcept {
            return all_markers || all_meshes || overlay || !markers.empty() || !meshes.empty();
        }
    };
    const Dirty& dirty() const noexcept { return dirty_; }
    // World-space bounds of a placement: its mesh's local bounds (or the marker cube) transformed.
    Aabb world_bounds(u32 placement) const noexcept;
    void         clear_dirty();

    std::optional<PickHit> pick(const Ray&, PickStats* stats = nullptr, const PickFilter& = {}) const;
    // The linear scan pick() replaced: every placement's box, then every triangle of each mesh entered.
    // pick_bvh_tests holds pick() to it, hit for hit; nothing else should call it.
    std::optional<PickHit> pick_linear(const Ray&, PickStats* stats = nullptr, const PickFilter& = {}) const;
    // pick() builds its trees on first use; this builds them all now (the placement tree and every
    // placed mesh's), and pick_tree_bytes() is what they hold.
    void        build_pick_trees() const;
    std::size_t pick_tree_bytes() const noexcept;
    struct PickTreeCounters {
        u64 rebuilds{};   // of the placement tree
        u64 refits{};
    };
    PickTreeCounters pick_tree_counters() const noexcept { return placement_tree_.counters; }
    // Every triangle of every placement, no bounds and no early-out: the oracle pick() is held to.
    std::optional<PickHit> pick_exhaustive(const Ray&, const PickFilter& = {}) const;

    // The level backdrop (the scene's own mesh list, MeshBatch::environment) has no actor, but the viewport can
    // still name a draw: `draw` counts the backdrop's batches in order, stable until the level reloads.
    struct BackdropDraw {
        u64 material{};
        u64 shaderset{};
        i32 sort_priority{};
        u32 triangles{};
        model::BackdropPiece piece;   // what Document::hidden_backdrop names it by
    };
    std::vector<BackdropDraw> backdrop_draws() const;
    struct BackdropHit {
        u32 draw{};
        f32 distance{};   // in units of |ray.dir|, as PickHit::distance
    };
    std::optional<BackdropHit> pick_backdrop(const Ray&, std::span<const model::BackdropPiece> hidden = {}) const;   // sorted
    std::optional<Aabb>        backdrop_bounds(u32 draw) const;

    // Face mode. The placement's model triangles with their BVH and welded adjacency, built on the
    // first call per model and shared by every placement of it; null for a marker or the backdrop.
    // Rebuilt when the model's batches change; invalidate_faces() drops every model's.
    std::shared_ptr<const ModelFaces> model_faces(u32 placement) const;
    void                              invalidate_faces() noexcept { faces_.clear(); }
    // The ray against that placement alone, through its BVH. `hit.triangle` is a model triangle.
    struct FaceHit {
        u32         triangle{};
        RowTriangle row{};
        f32         distance{};
        Vec3        point{};
    };
    std::optional<FaceHit> pick_face(const Ray&, u32 placement, u32* triangle_tests = nullptr) const;

    // A batch of this placement the game does not draw at rest: an unscripted instance-model group (unless
    // the unscripted switch draws it) or an unposed placement's skinned row (MeshSources::draw_unposed_skinned).
    bool hidden_in_game(const MeshBatch&, u32 placement, bool unscripted_drawn) const noexcept;
    // Per actor (doc.actors order): 1 where any of its placements has a batch hidden in game.
    std::vector<u8> actors_hidden_in_game(bool unscripted_drawn) const;

    LiveCounters counters;

private:
    struct Group {
        ClassKind kind{};
        u64       key{};
        u32       switches{};      // its placements' kDrawSwitchFlags
        u32       batch_begin{};
        u32       batch_end{};
        Aabb      local_bounds{};
        bool      environment{};   // the level's backdrop: one identity instance, no placement
        bool      retired{};       // its asset's bytes changed (retire_assets); no placement draws it
    };

    void index_scene();
    void mark_document_extent();
    void append_layers();
    void truncate_layers();
    struct PickedTriangle {
        RowTriangle row;
        u32         batch{kNone};   // in mesh_.batches; kNone on a marker cube
        u32         first_index{};
    };
    PickHit make_hit(u32 placement, f32 t, bool front, const PickedTriangle&, const Ray& ray) const;
    void measure_group(Group&) const;
    void mark_level_assets_tried();
    void rebuild_markers();
    void rebatch_meshes();
    void write_world(u32 placement, const Affine& world);
    void write_actor(u32 actor, const Affine& world);
    void apply_selection();
    bool resolve_probe_lit();
    void mark_marker(u32 slot);
    void mark_mesh(u32 slot);
    struct TriangleHit {
        u32 batch;   // in mesh_.batches; kNone: no hit
        u32 index;   // the triangle's first index
        f32 t;
    };
    // One mesh group's triangles in a tree, shared by every placement of the group.
    struct MeshTree;
    // A tree over placement world boxes. Edits refit it; structural changes rebuild it.
    struct PlacementTree {
        BoxBvh            bvh;
        std::vector<Vec3> lo, hi;               // per item
        std::vector<u32>  placement_of_item;
        std::vector<u32>  item_of_placement;    // kNone where the linear scan skips the placement too
        std::vector<u32>  moved;                // placements written since the last refit
        std::size_t       refit_moves{};        // moves refitted since the last rebuild
        bool              rebuild{true};
        PickTreeCounters  counters;
    };
    bool hit_placement(u32 placement, const Ray&, f32 max_t, f32& t, PickStats* stats, bool linear, bool* front,
                       const PickFilter&, PickedTriangle* picked) const;
    TriangleHit nearest_triangle(u32 placement, Vec3 o, Vec3 d, f32 max_t, f32 facing_sign, const PickFilter&,
                                 bool linear, PickStats* stats) const;
    std::optional<PickHit> pick_among(std::span<const u32> placements, const Ray&, const PickFilter&, bool linear,
                                      PickStats& stats) const;
    bool            placement_pick_box(u32 placement, Vec3& lo, Vec3& hi) const;
    void            refresh_placement_tree() const;
    const MeshTree& mesh_tree(u32 group) const;

    SceneData                scene_;
    MeshScene                mesh_;
    std::vector<GpuInstance> markers_;
    u32                      canvas_receiver_markers_{};
    std::vector<Group>       groups_;

    struct LayerRange {
        u32 first{};   // placements [first, end)
        u32 end{};
        u32 layer{};
    };
    std::vector<LayerScene> layers_;
    std::vector<LayerRange> layer_ranges_;
    u32                     doc_placements_{};
    u32                     doc_actors_{};
    u64                     geometry_serial_{};
    u32                     doc_classes_{};

    std::unordered_map<u32, u32> actor_of_id_;
    std::vector<u32>             placements_first_;   // CSR: actor -> its placements
    std::vector<u32>             placements_;
    std::vector<u32>             marker_slot_;        // per placement
    std::vector<u32>             mesh_slot_;          // per placement
    std::vector<u32>             group_of_placement_;
    std::unordered_set<u64>      assets_tried_;       // group_key of every class decoded or attempted

    std::vector<ActorId> selection_;
    std::vector<ActorId> preview_culled_;
    std::vector<u32>     culled_placements_;
    std::vector<ActorId> user_hidden_;
    std::vector<ActorId> user_locked_;
    std::vector<u32>     hidden_placements_;
    std::vector<u32>     locked_placements_;
    void collect_placements(std::span<const ActorId>, std::vector<u32>& out) const;
    void resolve_user_flags();
    void set_instance_flag(u32 placement, u32 flag, bool on);
    std::vector<u32>     selected_;                   // placements of the selection
    std::vector<ActorId> hatch_;
    std::vector<ActorId> probe_lit_;
    u16                  probe_lit_mask_{SceneData::kAllLightMask};
    std::vector<ActorId> unbaked_fallback_;
    std::vector<u8>      fallback_baked_;   // the last bind's placement_baked; empty after a renumbering
    std::vector<ActorId> canvas_shown_actors_;   // sorted
    std::vector<u32>     hatched_;                    // placements of the hatch

    void resolve_hatch();

    mutable std::vector<std::shared_ptr<const ModelFaces>> faces_;   // per group, built on demand

    // pick()'s trees, built on demand like faces_. LiveScene is main-thread only (MCP reads go through MainQueue).
    mutable PlacementTree                                placement_tree_;
    mutable std::vector<std::shared_ptr<const MeshTree>> mesh_trees_;   // per group

    Dirty            dirty_;
    std::vector<u8>  marker_dirty_;
    std::vector<u8>  mesh_dirty_;
};

}  // namespace echo::render
