#pragma once
// The scene node-graph rebuild (FROMSCRATCH_PLAN §4.2a G1-G5, G7-G9; packet SG-REBUILD
// builds it in src/codecs/scene_graph.cpp). emit_scene rebuilds the graph,
// the +816 rows and word48 through these whenever the actors carry scene nodes (every export once G9 is on).
//
// The engine facts the rebuild follows (R-K3B §1-§2, [V]):
//   * a node's id is the SIGNED-sorted position of its key in slot_by_name; the slot field is never read,
//     so any add or delete renumbers every later node and the whole graph is rebuilt, never patched;
//   * +816 row i is actor i, and the scene block (actors with a type-0 node) is first in the actor table;
//   * word48 is the PVS category-4 index (QueryActorVis, no bound and no -1 sentinel).
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include <echo/codecs/scene_emit.hpp>
#include <echo/codecs/scene_resource.hpp>
#include <echo_contracts.hpp>

namespace echo::codecs {

// G1: one logical node. Sibling order is the order of `nodes` (gate (a) settles the stock edge numbering).
struct LogicalNode {
    u64                key{};
    u32                type{};            // table_u32_b
    u64                names{};
    std::optional<u64> parent;            // the parent node's KEY; empty = a root
};
struct LogicalGraph {
    std::vector<LogicalNode> nodes;
};

// G1: the Document's logical node set: the stored body's level-owned nodes (volumes, types 2/20/29, shapes
// not yet on an actor), each live actor's scene_node (type 0, parented to its actor-table parent's node if
// that parent has one) and its shapes. A level-owned node whose parent key left the set becomes a root.
Result<LogicalGraph> logical_scene_graph(const model::Document&);
// The stored graph read back as logical nodes (gate (a): rebuild(decode(stock)) == stock; step 0).
Result<LogicalGraph> decode_logical_graph(const SceneNodeGraph&);
// G2: the canonical graph. Node id = signed-sorted key position, vertex i <-> node i, slot = row,
// graph_words {-1, -1, E, E}, tails 0, free_list empty. O(V log V + E).
Result<SceneNodeGraph> rebuild_scene_graph(const LogicalGraph&);

// The actor-table slot an imported actor declares (its extras component's slot field); empty for an
// actor the editor created.
std::optional<u32> declared_actor_slot(const model::Actor&);

// G3: the actor-table row order. EmitActorTable, scene_block_order, the +816 rows and visibility all follow
// it. Declared slots keep their order and a new actor takes the first free slot; then the scene block
// (scene_node present) moves first, each group keeping that order. Stock writes the block as rows 0..K-1
// in slot order, which is NOT signed nodeid order on 30 of 30 graph levels (fs_sgrebuild_tests census E),
// so slot order is what reproduces stock. With no scene_node anywhere this is the pre-SEAMS-1b order
// exactly. Refuses ASM.ACTOR.SLOT when two declared slots collide.
Result<std::vector<const model::Actor*>> actor_table_order(const model::Document&);
Result<std::vector<ActorId>> scene_block_order(const model::Document&);

// G4's mode: the stored PVS's category-4 count on a level whose export keeps its PVS, empty on an
// all-visible export (no stored visibility, or the stock world removed).
std::optional<u32> stock_category4_count(const model::Document&);

// G4: word48 per scene-block row.
//   stock_category4_count empty  -> all-visible map: dense rank 0..K-1 over rows with has_w48, in row order;
//                                   category4_count >= K.
//   stock_category4_count = S    -> PVS-keeping level: w48_stock carried verbatim; a has_w48 row with no
//                                   w48_stock (transplant, duplicate) gets S + j in row order, and its bits
//                                   are opened from every cell through remap_visibility. category4_count =
//                                   S + appended. A has_w48 row is NEVER given -1 or a stock index.
inline constexpr u32 kNoWord48 = 0xFFFFFFFFu;   // the stored value of a row WITHOUT has_w48 only
struct Word48Plan {
    std::vector<u32> value;               // per scene-block row; kNoWord48 iff the row has no has_w48
    u32              category4_count{};
    u32              appended{};          // PVS-keeping only: rows given S + j
};
Result<Word48Plan> plan_word48(const model::Document&, std::span<const ActorId> scene_block,
                               std::optional<u32> stock_category4_count);

// G3: +816 row i from actor i's world transform (scale = scale.x), its node's w0/w8/w52 and plan.value[i].
Result<std::vector<SceneTransform>> scene_transforms(const model::Document&, std::span<const ActorId> scene_block,
                                                     const Word48Plan&);

// G9 guard, run first by emit_scene once SG-REBUILD wires it. Refuses SCN.GRAPH.NO_SOURCE ("this project's
// scene data predates the current format; reopen it so it is upgraded, or re-import the level") when a
// stored type-0 node key is a live actor's nodeid while that actor has no scene_node, or when the scene
// block would differ from the stored +816 count with no recorded add or delete. A rebuild never runs on an
// empty or misaligned +816.
Status check_scene_sources(const model::Document&);

// Gate (c): the engine-semantic checker (R-K3B §5.3 in C++). templates_tests runs it on every template
// export; K3b, SE-R and GLR run it in their done-criteria. Each failed clause is one Blocking diagnostic:
//   SCN.CHECK.NODE_ID       a key's binary-search position != its node id
//   SCN.CHECK.PARENT        an engine-style Parent() != the actor-table parent
//   SCN.CHECK.ROW_816       +816 row i != actor i (count, or transform)
//   SCN.CHECK.W48_DENSE     word48 not dense 0..K-1 in row order on an all-visible export
//   SCN.CHECK.SHAPE_INDEX   a shape missing from, or indexed differently in, map0 / map1 / +872 / game level
//   SCN.CHECK.ROOTS_LEAVES  the root or leaf lists disagree with the vertices
//   SCN.CHECK.NO_GAME_LEVEL game_level is empty (the shape clause is never skipped silently)
//   SCN.CHECK.SHAPE_OWNER   an actor whose source owns shapes does not parent exactly that many shape nodes
//                           (none for a copy the edit recorded SCN.SHAPES.NOT_COPIED for); the SHAPE_INDEX
//                           clause then holds each of them to map0 / map1 / +872 / the game level
struct ExportedActor {
    u64                nodeid{};
    std::optional<u64> parent_nodeid;
    Trs                world;                 // the actor's world transform as exported
    u32                source_shapes{};       // the shapes its source owns (0 = no ownership claim)
    bool               shapes_not_copied{};   // the edit recorded SCN.SHAPES.NOT_COPIED for this actor
};
struct SceneGraphCheckInput {
    std::span<const u8>            scene;        // the exported CGSceneResource
    std::span<const ExportedActor> actors;       // the exported actor table, in table order
    std::span<const u8>            game_level;   // the exported CGameLevelResource
    bool                           all_visible{};
};
Status scene_graph_check(const SceneGraphCheckInput&);

// scene_graph_check's actor table from the Document alone, in actor_table_order: each actor's transform, its
// actor-table parent and source_shapes = the distinct shapes it owns (its carried scene_node's plus the
// stored shapes whose stored parent it is), raised to the count its node recorded at the lift
// (SceneNode::owned_shapes).
Result<std::vector<ExportedActor>> scene_check_actors(const model::Document&);

// What every export runs on the scene and game level it wrote: scene_graph_check over scene_check_actors,
// all-visible exactly when the Document keeps no stock PVS (stock_category4_count empty).
Status check_exported_scene(const model::Document&, std::span<const u8> scene, std::span<const u8> game_level);

// True iff the owner is listed in data/scene/decorative_shape_owners.tsv (nodeid, evidence), a measured
// list whose rows each show no RefPoint name lookup (RefPointIndex -> IndexOfName) and no collision table
// reaches the owner's shapes. A GunPool-closure member is never listed. Missing file = empty list = all
// Blocking (fail closed).
// Refuses SCN.SHAPES.NO_OWNER when no actor has that nodeid.
Result<bool> shapes_are_decorative(const model::Document&, u64 owner_nodeid);
// Replaces the decorative list with this decorative_shape_owners.tsv text: a `nodeid<TAB>evidence` header,
// then one row per owner (nodeid in 0x-hex or decimal, evidence non-empty); blank and `#` lines are skipped.
// The app installs the file at startup; never installed = the empty list. A malformed file refuses
// SCN.SHAPES.DECORATIVE_PARSE and leaves the installed list unchanged.
Status install_decorative_shape_owners(std::string_view tsv);

// G5's ShapeSet from the stored level's shapes (in stored order, as decoded by GLR's
// shape_refs_from_scene_shape_lists) followed by every actor-owned shape in Document actor order and child
// order. `index` is the shape's position within its own SShapeLists array. Refuses SCN.SHAPES.DUPLICATE_KEY,
// SCN.SHAPES.NODE_TYPE, and what place_owned_shapes refuses. compose_shape_set (scene_emit.hpp) is this with
// GLR's stored_shape_set (no stored scene: no stored shapes). A stored shape that exactly one object parents or
// names follows that object from its import pose; one that can't follow all the way is a Warning,
// SCN.SHAPES.PARTLY_FOLLOWS. A detail zone's shape stays: its maker places it on its own, and an old map doesn't
// record whether he did.
Result<ShapeSet> compose_shape_set_from(const model::Document&, std::vector<ShapeRef> stored);
// True when an imported object has moved, so compose_shape_set may differ from the stored set.
bool stored_shapes_may_move(const model::Document&);
// One owner's shapes as export writes them. An owner scaled since its shapes' ref_pose has them scaled in the
// capture frame by its per-axis scale ratio: points, spline points and directions any way; box half extents
// along the owner axes the box shares; a sphere's radius and a line's length only by an even ratio. Then an
// owner away from ref_pose has its rows and +872 entry copies moved rigidly by current * inverse(ref_pose).
// A shape that cannot follow the scale (uneven on a sphere, line or turned box, a mirrored line, a zero capture
// scale) keeps its size and is a Warning, SCN.SHAPES.PARTLY_FOLLOWS, as a stored one is. Refuses SCN.SHAPES.MOVED
// for a moved convex hull or an entry that does not hold its row where measured, SCN.SHAPES.NODE_TYPE. Validate
// runs it so Export never refuses what it showed green.
Result<std::vector<ShapeRef>> place_owned_shapes(const model::Actor&);
// The one object each stored shape belongs to, by shape key: its graph parent or an object whose fields name it.
// A shape of several objects has none, nor has a detail zone's: its maker places it by hand, on its own.
std::unordered_map<u64, u64> single_shape_owners(const model::Document&, const LogicalGraph&, std::span<const ShapeRef>);
// table_u32_b node type -> its SShapeLists array (7 point 0, 8 line 1, 9 sphere 2, 10 box 3, 6 spline 4).
std::optional<u8> shapelists_array_of(u32 node_type);
// The order of one array's SShapeLists map1 rows, as ShapeSet positions: by signed map1_key; shapes sharing
// a map1_key keep their source map1 order (map1_position), and shapes without one follow by index. GLR's
// CGameLevelResource map1 uses the same rule (FS_GLR tie-order ruling).
std::vector<std::size_t> map1_order(const ShapeSet&, u8 shapelists_array);

}  // namespace echo::codecs
