#pragma once

// The collision stage, exposed so it can be added to the pipeline and driven by an oracle.
//
// ★ IT IS IN THE PIPELINE. `build_stages()` in src/assembler/assemble.cpp pushes it after the
//   mesh stage. Do NOT register it a second time -- the mesh stage's header once said the opposite
//   of the truth and a reader who followed it would have emitted every artifact twice.

#include <array>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include <echo/codecs/collision_slabs.hpp>
#include <echo/codecs/physics_resource.hpp>
#include <echo/document-model/document.hpp>
#include <echo_contracts.hpp>

namespace echo {

std::unique_ptr<AssemblerStage> make_collision_stage();

// Must-fail levers for collision_split_tests (MATERIALS_SPLITTER B3): each puts back an order §6.6 rules out.
struct CollisionOrderFaults {
    bool skip_released_level_actors{};   // a released level prop keeps the level-actor skip and exports nothing
    bool root_before_carried{};          // every derived model collides as its root before its carried soup counts
    bool keep_stale_runtime_tables{};    // a reshaped stock body keeps its stock +248/+408
    bool skip_unbaked_twins{};           // an unbaked import's movable ships without its static soup
    bool solver_first_soup_only{};       // per preset, only the first mesh-generated soup gets solver bodies (copies fall through)
    bool skip_movable_bodies{};          // movables whose physics takes the model's body ship without one
    bool instance_body_static_form{};    // a movable's body ships without the Prepare tables and corner rows
    bool keep_oversized_triangles{};     // a generated triangle too large for one body is not split (ASM.COLLISION.EXTENT)
};
void set_collision_order_faults(const CollisionOrderFaults&);
// Must-fail lever for xlevel_deleted: the export keeps the collision under deleted backdrop pieces.
void set_skip_backdrop_drop(bool) noexcept;

// Rebuilds a level solver body from its own hulls, the way the export rebuilds a body an edit
// touched. On a shipped level body the result is the stock bytes.
Result<codecs::PhysicsBody> rebake_level_body(const codecs::PhysicsBody&);

// The CPhysicsResource a kUseInstanceModel physics row takes its body from: CPhysicsCS::InitPhysicsCI looks it up
// under CSymbol64::CalculateSymbolValue("~instance_phys", <instance model asset>) (cphysicscs.cpp:477), so
// "<model name>~instance_phys".
u64 instance_body_name(u64 asset) noexcept;

// A movable's own body in the form the stock "~instance_phys" files ship (2,186 of the 2,470 stock Block All
// instance bodies carry exactly these arrays): the vertices welded, every CPhGeo::Prepare table (normals, rest
// vertices, owners, the triangle hierarchy, adjacency, independent edge sets, skinning frames) and one +392 row per
// vertex of each flat face region, with no +168 tree and no +616 materials. The SPhGeoFull header's other words and
// the tail come from `settings`, a level body. Refuses a mesh with no triangle with area or 32768 triangles or more.
Result<codecs::PhysicsBody> bake_instance_body(const codecs::PhysicsBody& settings, std::span<const Vec3> positions,
                                               std::span<const std::array<u32, 3>> triangles);

// Gives a movable's body the settings of the game's sliding doors, so the game takes it along when a script or a slide
// moves the object. What the maker chose stays: which types it stops, and whether bodies, shots and hands meet it. Flags
// without the static bit are the maker's own and stay as they are.
void let_move(codecs::PhysicsBody&);

// The symbol of the `body`th body in a movable's own file: tells a file the export built from one of the game's.
u64 built_body_symbol(u64 file_name, std::size_t body);

// Whether the export built this body of a level's file from a model or a smoothing shape of the map.
bool generated_level_body(const codecs::PhysicsResource& level, const codecs::PhysicsBody&);

// One movable's bodies, `part_size` triangles each. A part that cannot be baked is left out with a Warning naming
// `object`, so players pass through only that part; the result refuses (ASM.COLLISION.INSTANCE_BODY) only when no
// part survives. Under --mutant instance-body-refuse the first bad part refuses, as export used to.
Result<std::vector<codecs::PhysicsBody>> bake_instance_parts(const codecs::PhysicsBody& settings, std::span<const Vec3> positions,
                                                             std::span<const std::array<u32, 3>> triangles,
                                                             std::size_t part_size, const std::string& object);

// A mesh-generated collision's triangles over its placed `positions`, wound for a `mirrored` placement, without those
// with no area. A triangle that names a vertex the model lacks is left out with an ASM.COLLISION.MESH Warning naming
// `object`, so players pass through only that spot. Under --mutant mesh-refuse it refuses, as export used to.
Result<std::vector<std::array<u32, 3>>> collision_triangles(std::span<const Vec3> positions, std::span<const u32> indices,
                                                            bool mirrored, const std::string& object, const std::string& subject);

// Where a point of a stock collision soup, baked with its prop at `import_pose`, lands when the prop stands at `now`.
// An axis the import pose scales to zero keeps the soup's shipped extent (the ASM.COLLISION.POSE heal); nothing only
// when the import rotation cannot be undone. Under --mutant pose-refuse a zero-scale axis refuses, as export used to.
std::optional<Vec3> follow_import_pose(const Trs& import_pose, const Trs& now, Vec3 point);

// The CPhData header of a per-model physics file, from a level file's header: not level data, with the stock 300 m
// zone box.
std::vector<u8> instance_file_header(std::span<const u8> level_header);

// A Document mesh drawn by a movable whose physics row takes the model's body, with a solid collision chosen.
// The body is per model: the first such actor in canonical order decides its preset, shape and surface.
struct MovableBody {
    u64                              mesh{};
    u64                              name{};    // instance_body_name(mesh)
    const model::Actor*              actor{};
    const model::ComponentInstance*  drawn{};   // the CInstanceModelCR row, which carries the collision choice
    const model::MeshBody*           body{};
};
std::vector<MovableBody> movable_bodies(const model::Document&);

// What the export ships for the level's collision: the collision stage run on `doc` alone, with the solver
// triangles read back from the CPhysics it emits. `removed_backdrop` is what the export passes as the deleted or
// replaced backdrop pieces' world triangles. Editor views and agent queries build on this so they show only what
// the game collides with (a blank map's removed world, a deleted backdrop piece's collision and moved or deleted
// props follow the export's rules; mesh-generated collision is in).
struct ShippedCollision {
    bool                          modelled{};   // the Document holds the level's collision model
    std::vector<codecs::Triangle> solver;       // the exported solver triangles, world space
    std::vector<codecs::BodyFilter> filters;    // per solver triangle: the words of the body it ships in
    std::vector<Diagnostic>       refusals;     // blocking diagnostics when the export would ship none
};
struct CollisionStockCache;
struct CollisionBakeMemo;
// The editor's caches and options for shipped_collision. The export passes none: no cache is read, the bake runs on
// one thread and every encode runs.
struct CollisionCaches {
    CollisionStockCache* stock = nullptr;
    CollisionBakeMemo*   bake  = nullptr;
    u64                  stack = 0;              // CommandStack::serial() of the input copy
    std::span<const u64> generations;            // per doc.resources entry, as shipped_collision_input computes
    bool                 physics_only = false;   // skip the CBVH and CMaterialTypes encodes
    u32                  bake_threads = 1;
};
ShippedCollision shipped_collision(const model::Document&, std::span<const codecs::Triangle> removed_backdrop,
                                   const CollisionCaches& = {});
// The process's one stock cache and bake memo, for the editor's shipped_collision (C1, C2).
CollisionStockCache& collision_stock_cache();
CollisionBakeMemo&   collision_bake_memo();
std::size_t          collision_bake_memo_bytes();   // the memo's keys and bodies

}  // namespace echo
