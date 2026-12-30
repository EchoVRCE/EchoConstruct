#pragma once
// CGameLevelResourceWin10, its shape lists and the kit transplant of shapes (FROMSCRATCH_PLAN
// §4.2a G5-G6; layout evidence in our notes).
//
// The file is the engine's SGameLevelData attached in place (CGameLevelResource::Attach):
// a 1400-byte struct image, then every array's elements in fixup order, each aligned to its element
// alignment, nested arrays after their parent array. The struct holds four CTable<CSymbol64> (+48, +112,
// +168, +224) and at +280 a copy of the scene's SShapeLists (+904 in CGSceneResource; the same rows, in
// attach form): per shape array a map0 {key, index}, a map1 {second symbol, index}, both sorted by signed
// key, and the rows. Every map value is the row's index within ITS array [V] (156/156 stock maps).
// emit_game_level_shapes (scene_emit.hpp) is the only writer of the shape lists.
#include <array>
#include <span>
#include <optional>
#include <unordered_map>
#include <vector>

#include <echo/codecs/scene_emit.hpp>
#include <echo_contracts.hpp>

namespace echo::codecs {

struct GameLevelShapeRow {
    u64 key{};
    u64 index{};                          // == the shape's index in its SShapeLists array
};

// SSplineData (field names and offsets from its JSON inspector). Element arrays are
// raw little-endian bytes: knots 4 bytes each, the rest 12 (a float3).
struct GameLevelSpline {
    std::vector<u8> knots, control_points, samples, derivatives;
    u32             degree{}, form{};
};
// The convex hull row: planes (16 bytes each), 24 opaque bytes, points (12 bytes each). No stock
// CGameLevelResource holds one; the offsets come from the fixup.
struct GameLevelConvex {
    std::vector<u8>     planes;
    std::array<u8, 24>  middle{};
    std::vector<u8>     points;
};

inline constexpr std::size_t kShapeArrayCount = 6;   // point, line, sphere, box, spline, convex
inline constexpr u32 kFixedShapeStride[4] = {12, 32, 16, 40};

struct GameLevelShapeArray {
    std::vector<GameLevelShapeRow> map0, map1;
    std::vector<u8>                fixed_rows;   // arrays 0-3: count * kFixedShapeStride bytes
    std::vector<GameLevelSpline>   splines;      // array 4
    std::vector<GameLevelConvex>   convexes;     // array 5
    std::size_t size() const;
};

struct GameLevelResource {
    // The struct image as stored. Encode rewrites every array header in it from the vectors below and
    // keeps the other bytes (level symbols, the map tails, +1384), which no shape edit changes.
    std::array<u8, 1400>                              header{};
    std::array<std::vector<u64>, 4>                   symbol_tables;   // +48, +112, +168, +224
    std::array<GameLevelShapeArray, kShapeArrayCount> shape_arrays;
};

// Struct words a from-scratch level's identity goes into (PackageBuilder::write_identity writes them).
// +0/+8 is a 128-bit level id, a random GUID in stock; the level loader reads
// +16, +32, +40, +1384 and +1392 and hands the struct to CreateComponentSystems, which
// needs +104 == the level's own hash.
inline constexpr u32 kGameLevelIdOffset = 0;
inline constexpr u32 kGameLevelParentOffset = 16;
inline constexpr u32 kGameLevelSelfOffset = 104;
// The level loader applies the level's CGFSEffectsResource at enable when this bit is set (+40 & 1);
// clear on every stock level, where the level script applies it instead.
inline constexpr u32 kGameLevelFlagsOffset = 40;
inline constexpr u8  kOwnPostEffectsBit = 1;
// Its roster row (spec-registry/layouts.cpp); spec_id_of_name resolves it.
inline constexpr std::string_view kGameLevelResourceSpec = "SR-FMT-CGAMELEVELRESOURCEWIN10";
// The resource for a level whose source carries none. The game refuses to load a level without one
// (its loader returns the resource load's error), shapes or not. Fields as every stock mpl_ level
// holds them: +24 and +32 unset, flags +40 = 4, +1384 = 0x3C0, +1392 = 0x40, no symbol tables, no
// shapes; identity words unset until the package writes them. emit_game_level_shapes fills the shapes.
GameLevelResource blank_game_level_resource();
// Refuses (GLR.LAYOUT) a file the model would not write back byte for byte: an array header with a
// pointer, allocator, alignment, flag or capacity other than the attach form's, non-zero padding, or a
// length that does not end exactly at its last array.
Result<GameLevelResource> decode_game_level_resource(std::span<const u8>);
Result<std::vector<u8>>   encode_game_level_resource(const GameLevelResource&);

// The shapes of a scene's packed SShapeLists (SceneResource::shape_lists) as ShapeRefs, in array order and
// index order within each array. geometry is the packed row: fixed rows as stored; a spline is {degree,
// knots table, control points table, form, samples table, derivatives table} (order from the binary
// inspector); a convex is {planes table, 24 bytes, points table}; each table is a u32
// count then its elements. map1_position is the row's position in the scene's map1. node_type and
// shape_list_entry are left empty (they live in other tables).
Result<std::vector<ShapeRef>> shape_refs_from_scene_shape_lists(std::span<const u8> packed);

// The shape set as imported: the Document's stored scene's SShapeLists through
// shape_refs_from_scene_shape_lists. The export's input to emit_game_level_shapes until SG-REBUILD's
// compose_shape_set takes its place at the same call site (assembler/game_level_stage.cpp).
Result<ShapeSet> stored_shape_set(const model::Document&);

// THE kit transplant and G6 import source: the shapes `owner_nodeid` parents in `donor`, lifted from the
// donor's stored scene body (SShapeLists row, map1 key, node type and names), its +872 entry (shape_list_entry.hpp's
// byte form; empty = none yet, derive from geometry) and its CGameLevelResource row. Geometry stays
// world space at the owner's donor world pose, which is returned as `ref_pose`; G5 applies the rigid delta
// to wherever the actor is at emit time, so the bytes copy unchanged for an unmoved (Fixed) owner. K3b
// (kit members) and the importer at G6 (stock_level.cpp, SE's exception) both call it, so a stock shape
// and a kit shape are one representation. An owner with no shapes gives an empty list.
// A shape node is the owner's when the stored graph names the owner as its parent (types 6-10).
struct LiftedShapes {
    Trs                            ref_pose;
    std::vector<model::SceneShape> shapes;      // source child order
};
Result<LiftedShapes> lift_actor_shapes(const model::Document& donor, u64 owner_nodeid);
// The same for each of `owners`, by nodeid, with one read of the scene.
Result<std::unordered_map<u64, LiftedShapes>> lift_shapes_of_actors(const model::Document& donor, std::span<const u64> owners);
// The same for every actor of the level that owns a shape, by nodeid, with one read of its scene.
Result<std::unordered_map<u64, LiftedShapes>> lift_all_actor_shapes(const model::Document& donor);
// What a copy of each object takes along, by nodeid: the shapes it parents, and the root ones no other object names
// (single_shape_owners), so what follows an object when it moves is copied with it. `ref_pose` is the owner's import
// pose, where the stored shapes still are when it has moved since. Empty for a level with no stored scene.
Result<std::unordered_map<u64, LiftedShapes>> lift_shapes_to_copy(const model::Document& level);
// The same lift for shape nodes no actor parents (a capture zone at the graph root), by key, geometry in world
// space. Refuses GLR.LIFT for a key that is not a root shape of the donor's stored graph.
Result<std::vector<model::SceneShape>> lift_root_shapes(const model::Document& donor, std::span<const u64> keys);

// G5 (K3b, taking over GLR-2's writer): the scene's packed SShapeLists (+904) written from the set, the
// inverse of shape_refs_from_scene_shape_lists: per array, map0 by signed key and map1 in map1_order (each
// row's value the shape's index, tail word 0), then the rows in index order. Refuses GLR.SCENE_SHAPES when an
// array's indices are not exactly 0..n-1.
Result<std::vector<u8>> encode_scene_shape_lists(const ShapeSet&);

// F2: the stored scene body with one level-owned shape's SShapeLists row (+904) and its +872 entry object set
// to `row`, every other byte kept. Fixed-stride arrays only (point, line, sphere, box); refuses a shape the
// stored scene lacks, a row of the wrong size, and a scene whose stages do not re-encode to their own bytes.
Result<model::OpaqueBody> scene_body_with_shape_row(const model::OpaqueBody& body, u64 shape_key, std::span<const u8> row);

// Every node of the level's stored scene graph by key, with its stored parent's key (empty = a root). A
// deleted owner's shapes still name it here, which tells an orphaned shape from a foreign one.
Result<std::unordered_map<u64, std::optional<u64>>> stored_node_parents(const model::Document&);

// Every ShapeSet shape has exactly one map0 row (its key) and one map1 row (its map1_key) in its array
// whose value == its ShapeRef::index, and the maps hold no other key. One Blocking GLR.SHAPE_MAP per
// mismatch; GLR.LAYOUT when the file does not decode.
Status check_game_level_shapes(std::span<const u8> game_level, const ShapeSet&);

}  // namespace echo::codecs
