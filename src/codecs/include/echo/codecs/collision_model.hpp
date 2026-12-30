#pragma once

// The collision files as the Document holds them: the level's stock bytes plus who owns each
// piece. CBVH geomIDs are owned by the static prop whose placed render mesh they coincide with; CPhysics
// triangles by the CBVH geom they lie on. Geometry nobody owns is world geometry and never moves.
// The export (assembler/collision_stage.cpp) re-derives all three files from this and the actors'
// current transforms.

#include <optional>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <echo/codecs/collision_cut.hpp>
#include <echo/codecs/collision_hull.hpp>
#include <echo/codecs/collision_slabs.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/codecs/physics_resource.hpp>
#include <echo/document-model/commands.hpp>
#include <echo_contracts.hpp>

namespace echo::codecs {

inline constexpr u32 kWorldOwned = 0xFFFFFFFFu;

const ResourceEmitter& bvh_emitter() noexcept;
const ResourceEmitter& material_types_emitter() noexcept;
const ResourceEmitter& physics_emitter() noexcept;

struct CollisionOwner {
    u64 nodeid{};
    u64 asset{};        // its CStaticInstanceModelCR asset: a duplicate of this asset copies this soup
    Trs import_pose;    // the pose the stock soup was baked at
};

// A prop placed from another level brings the collision its own level baked for it, in model space:
// the export places it like an imported model's mesh-generated collision.
struct CarriedCollision {
    u64               asset{};            // the CStaticInstanceModelCR asset it belongs to
    u64               surface{~0ull};     // the donor's surface type for it
    std::vector<Vec3> positions;
    std::vector<u32>  indices;            // three per triangle
    bool              visible_faces{};    // a split part's own render triangles ("Match visible faces"), not a cut of
                                          // the stock soup
};

struct BvhModel {
    std::vector<u8>             stock;
    std::vector<CollisionOwner> owners;          // ascending nodeid
    std::vector<u32>            geom_owner;      // per geomID: an index into owners, or kWorldOwned
    std::vector<u64>            level_actors;    // every actor the level shipped, ascending
    std::vector<CollisionOwner> bare_props;      // static props owning no collision, ascending nodeid
    bool                        world_removed{}; // a blank map: the world geometry went with the scenery
    std::vector<CarriedCollision> carried;       // ascending asset
    // Level props a split took off their stock collision, ascending nodeid (MATERIALS_SPLITTER §6.6). Their
    // stock triangles are dropped; each exports the carried soup of the asset it draws now.
    std::vector<u64>            released;
    // Deleted faces cut out of the collision no prop owns, in the order the edits made them (design decision COLLCUT).
    std::vector<CollisionCut>   cuts;
    // Edited stock slabs and placed smoothing shapes (F3), one record per key.
    std::vector<SmoothingCollision> smoothing;
};

bool is_released(const BvhModel&, u64 nodeid);

const CarriedCollision* carried_collision_of(const BvhModel&, u64 asset);

// Records a collision_of_prop soup in `doc`'s collision model, in place: that model runs to tens of megabytes. Nullopt when
// the level already holds collision for the asset: its own (the export copies an owner's soup) or carried by an earlier placement.
std::optional<model::BodyPatch> carry_collision_patch(const model::Document& doc, const CarriedCollision& carried);
// The collision `donor` baked for its prop `nodeid`, in model space; null when that prop owns none.
// `donor_materials` is the donor's CMaterialTypes model body, for the surface.
std::optional<CarriedCollision> collision_of_prop(const BvhModel& donor, const model::OpaqueBody* donor_materials,
                                                  u64 nodeid);

// The collision model of `doc` with `release` added to `released` and each of `carry` stored as its asset's
// carried soup, replacing one already there, and `cuts` appended: what a split writes. Nothing when the level has no readable
// collision model.
std::optional<model::BodyPatch> split_collision_patch(const model::Document& doc, std::span<const u64> release,
                                                      std::span<const CarriedCollision> carry,
                                                      std::span<const CollisionCut> cuts = {});

// The collision model of `doc` with its smoothing records replaced by `smoothing`. Nothing when the level has no
// readable collision model.
// The level's stock solver triangles, as shipped (the overlay draws them). Empty without a readable model.
std::vector<SolverTriangle> level_solver_triangles(const model::Document& doc);
// The same two reads from the level's physics and collision model bodies alone, so a worker can run them on copies.
std::vector<SolverTriangle> level_solver_triangles(const model::OpaqueBody& physics);
std::vector<CollisionSlab>  level_slabs(const model::OpaqueBody& bvh, const model::OpaqueBody& physics);

std::optional<model::BodyPatch> smoothing_collision_patch(const model::Document& doc,
                                                          std::vector<SmoothingCollision> smoothing);

struct PhysicsModel {
    std::vector<u8>               stock;
    std::vector<std::vector<u32>> triangle_geom;   // per body, per triangle: CBVH geomID or kWorldOwned
};

model::OpaqueBody       bvh_model_to_body(const BvhModel&);
Result<BvhModel>        bvh_model_from_body(const model::OpaqueBody&);
// A blank map keeps none of its source level's world: not the collision nobody owns, nor the PVS the
// stock bake traced against it. Set when a template creates the map; the export then derives
// collision and visibility from the map's own objects alone.
bool   stock_world_removed(const model::Document&);
Status remove_stock_world(model::Document&);

model::OpaqueBody       material_types_model_to_body(std::vector<u8> stock);
Result<std::vector<u8>> material_types_model_from_body(const model::OpaqueBody&);
model::OpaqueBody       physics_model_to_body(const PhysicsModel&);
Result<PhysicsModel>    physics_model_from_body(const model::OpaqueBody&);

// An imported model's collision, held on its static-instance component as two editor-only fields
// (registry::kFieldCollisionPreset, kFieldCollisionSurface). The export builds the collision from
// the model's own triangles; an actor drawing a Document mesh without these fields exports as
// Block All with the unset surface.
struct ImportedCollision {
    CollisionPreset preset{CollisionPreset::BlockAll};
    u64             surface{~0ull};   // a CSymbol64; ~0 is rad_hash(""), the unset surface
};
FieldId collision_preset_field() noexcept;
FieldId collision_surface_field() noexcept;

// Null when `comp` carries no preset field. An unknown preset value reads as Block All.
std::optional<ImportedCollision> imported_collision_of(const model::ComponentInstance& comp);
void set_imported_collision(model::ComponentInstance& comp, const ImportedCollision&);

// A project saved before these fields existed holds imported models without them; they export as
// Block All with the unset surface, and this writes exactly that onto every static-instance
// component drawing a Document mesh, so the Inspector can edit it. Returns the components written.
std::size_t derive_missing_imported_collision(model::Document& doc);

// The preset field's value for "as the level shipped it". A field cannot be unset, so this is what an
// undo writes back onto a stock or carried prop that had no preset before.
inline constexpr u32 kCollisionAsShipped = 0xFFFFFFFFu;

// The preset chosen on a component; nothing when it has none, holds kCollisionAsShipped or an unknown value.
std::optional<CollisionPreset> chosen_collision_preset(const model::ComponentInstance&);
std::optional<u64>             chosen_collision_surface(const model::ComponentInstance&);

// The Custom preset's three words (registry::kFieldCollisionCustom*). A field never written reads 0.
FieldId    collision_custom_field(int word) noexcept;   // 0 flags, 1 type mask, 2 exclusion
// Whether `field` is one of the editor-only collision fields: preset, surface or a Custom word.
bool       is_collision_field(FieldId field) noexcept;
BodyFilter custom_collision_of(const model::ComponentInstance&);

// What the export writes for a component's choice: the fixed preset's spec, or for Custom the spec built
// from its fields. Nothing when it carries no choice.
std::optional<CollisionPresetSpec> chosen_collision_spec(const model::ComponentInstance&);

// registry::kFieldCollisionShape: Exact when the component carries none or an unknown value.
FieldId        collision_shape_field() noexcept;
CollisionShape chosen_collision_shape(const model::ComponentInstance&);

// Where an actor's collision comes from, which decides what a preset on it rewrites.
//   Imported   a Document mesh: generated from the model, preset field always present.
//   Carried    a prop placed from another level: its donor's soup, Block All until a preset is chosen.
//   Stock      a prop this level shipped: its triangles sit in the level's solver bodies.
//   StockCopy  a new actor drawing a Stock prop's asset: a copy of that prop's triangles.
//   Derived    an actor drawing a split part of a stock model: the soup the split cut for that part, one surface.
// Every kind exports as static level geometry, so the same flags words apply to all five.
enum class CollisionSource { None, Imported, Carried, Stock, StockCopy, Derived };

struct ActorCollision {
    CollisionSource                 source{CollisionSource::None};
    const model::ComponentInstance* component{};   // the static-instance or instance-model component holding the choice
    std::vector<BodyFilter>         shipped;        // Stock/StockCopy: filters of the bodies its triangles ship in, ascending
    u32                             bodies{};       // Stock/StockCopy: solver bodies holding its triangles
    u64                             triangles{};    // solver triangles as shipped (Stock/StockCopy), or model triangles
    std::optional<u64>              surface;        // Imported/Carried/Derived: the surface the export writes; stock keeps its own
    bool                            visible_faces{};   // Derived: the soup is the part's render triangles
    bool                            movable{};         // Imported, with a body of its own instead of a place in the level's
};

// A derived model collides as its root only while it keeps every triangle (MATERIALS_SPLITTER §6.3.6): a
// made-unique copy has its root's shape. A recipe that removed triangles never resolves to its root (B3).
// Derived model key -> root stock model.
std::unordered_map<u64, u64> keep_all_roots(const model::Document&);

// Who owns collision in a Document, read from the collision model and the stock physics bodies.
// Build once per Document revision; `of` is a lookup.
class CollisionIndex {
public:
    static Result<CollisionIndex> build(const model::Document&);
    ActorCollision of(const model::Actor&) const;

private:
    struct OwnerWords {
        std::vector<BodyFilter> filters;
        u32              bodies{};
        u64              triangles{};
    };
    std::unordered_map<u64, u32> owner_of_nodeid_;
    std::unordered_map<u64, u32> owner_of_asset_;
    std::unordered_map<u64, u64> keep_all_root_;     // derived model -> its root, keep-all recipes only
    std::vector<OwnerWords>      owners_;
    std::unordered_set<u64>      level_actors_;
    std::unordered_map<u64, u64> mesh_triangles_;      // Document mesh name -> triangles
    struct CarriedFacts {
        u64  triangles{};
        u64  surface{};
        bool visible_faces{};
    };
    std::unordered_map<u64, CarriedFacts> carried_;
    std::unordered_set<u64>      released_;
    std::unordered_set<u64>      derived_models_;   // every ModelEdit key
};

}  // namespace echo::codecs
