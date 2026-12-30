#pragma once
// THE scene emitter (FROMSCRATCH_PLAN §4.2 rev 2.1; SE builds it; FS_SEAMS1.md §5).
// Nothing else writes CGSceneResource. Each table has exactly one Document source:
//   lights        <- Document::lights through lower_scene_lights (BAKE_LIGHTS_AUTHORING §4.5)
//   table_168     <- carried byte-for-byte; a changed directional light's slot is rewritten, a new one takes a free slot
//   prop rows     <- every model::Actor::scene_rows, owner nodeid and pose written from the actor at emit time
//   volumes       <- the stored body's rows, +56 CARRIED unless a light was deleted or reordered (N1); VF1 (phase 2)
//   backdrop      <- the stored body's entries (phase 1); BD1's BackdropRow (phase 2)
//   everything else undecoded <- the stored scene body as is
// A phase-2 packet adds a source here and one line to the order; it never writes bytes.
#include <array>
#include <optional>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

#include <echo/codecs/scene_resource.hpp>
#include <echo/codecs/shape_list_entry.hpp>
#include <echo_contracts.hpp>

namespace echo::model {
class CommandStack;
}

namespace echo::codecs {

// BAKE_LIGHTS_AUTHORING §4.5 (frozen by LS0; built by LL). The light table is lowered from Document::lights alone;
// the stored body supplies only the stock rows each light may inherit from (and emit verbatim).
struct LoweredLight {
    u32                     doc_index{};       // index in Document::lights
    std::array<u8, 360>     row{};             // the row as exported: pose resolved, owner applied
    // The stored row whose PVS bits it inherits (§4.4): same engine id AND byte-equal visibility-relevant
    // fields. nullopt: added, or a stock light whose position, orientation, direction, range, fade_range, kind,
    // cone, cone cosines, light_mask, usage bit 0 or flag 0x4 changed. Its bit opens from every cell.
    std::optional<u32>      stock_row;
    // The stored row with the same engine id, whatever changed: what a LightAssignment override follows (F14),
    // so a moved stock light keeps its override while it loses its PVS bits.
    std::optional<u32>      stock_identity;
};
struct SceneLightTable {
    std::vector<LoweredLight>       lights;             // every light, Document order == row order
    std::vector<u32>                directional_rows;   // row indices of directional lights, sun first
    std::array<u8, 7 * 12>          table_168{};        // the scene +168 direction table
    std::vector<std::optional<u32>> light_source;       // == lights[i].stock_row; feeds the PVS remap (LP)
    std::vector<std::optional<u32>> light_identity;     // == lights[i].stock_identity; feeds bakes::remap_overrides
    // The sun's table_168 slot (k_primary_dir_light_idx), and whether the author changed where it lights: added it,
    // or edited its flags, usage or light_mask. nullopt: the level has no sun.
    std::optional<u32>              sun_slot;
    bool                            sun_edited{};
};

// A static row's flag word with the sun's gate opened. The shader adds the primary directional light only to a
// row whose dl byte (the word's low byte) has the sun's slot bit [ps_09.ll:4727-4732]; stock arena carries 0 on
// one half and 1 on the other, so a stock sun opened to every light group still lit one half. A row at dl >=
// 0x80 takes the level's directional table instead and keeps its word.
constexpr u16 open_sun_gate(u16 flag, u32 sun_slot) noexcept {
    return (flag & 0x80u) != 0 || sun_slot >= 7 ? flag : static_cast<u16>(flag | (1u << sun_slot));
}
// Pure, O(lights). Consumers: export (rows, table_168, volume dirlightidx remap, PVS light_source), the bake
// (every light) and the preview (rows whose usage bit 0 is set). The verbatim rule (F13): a light whose
// stock_row is set, whose owner (if any) is at its import pose and whose pose is the one import_scene_lights
// derives for it emits the stored row bytes unchanged.
Result<SceneLightTable> lower_scene_lights(const model::Document&);

// The Document lights a 3.3 project or a fresh import takes, once, from the stored scene body: stock row bytes,
// baked = true, attached (local pose per D10) when every live owner in placement_model's light_owners agrees,
// else unattached at the row's world pose. Empty when the level has no stored scene.
Result<std::vector<model::SceneLight>> import_scene_lights(const model::Document&);

// The one place a Document takes its stored lights: a fresh stock import, and the open of a project saved before
// schema 3.4. When Document::lights is empty, import_scene_lights' lights are created through `stack`'s editor in
// a bulk transaction (no undo entry). A Document that already holds lights is left as it is, so a second call adds
// nothing; a 3.4 project whose author deleted every light must not call it. Returns the number of lights added.
Result<std::size_t> fill_scene_lights(model::Document&, model::CommandStack&);

// §4.4's inheritance, one entry per lowered row, hashed on engine id (+0x118). `inherit` gives each row's
// stock_row (the PVS source); `identity` gives each row's stock_identity. Each stored row is claimed once, in
// lowered order; where stored rows share an id (one stock model scene repeats one on three rows), a row takes the
// first unclaimed one whose visibility fields it matches, else the first unclaimed. LIGHT.ID_CLASH is the validator's.
struct LightSources {
    std::vector<std::optional<u32>> inherit;
    std::vector<std::optional<u32>> identity;
};
Result<LightSources> light_sources(std::span<const std::array<u8, 360>> lowered_rows,
                                   std::span<const SceneLight> stored_rows);

// True when category 1 cannot be carried as stored: the row count changed or some row does not inherit the
// stored row at its own index. visibility_stage (LP) takes the remap path on it.
inline bool lights_changed(const SceneLightTable& table, std::size_t stored_rows) noexcept {
    if (table.light_source.size() != stored_rows) return true;
    for (std::size_t i = 0; i < stored_rows; ++i) {
        if (table.light_source[i] != std::optional<u32>(static_cast<u32>(i))) return true;
    }
    return false;
}

// What import (and the open of a project saved before SE) takes out of the stored scene body: every prop
// row that an actor owns, by owner nodeid ascending as signed int64, to become that actor's scene_rows.
// Ownerless rows stay in the stored body.
struct SceneSourceImport {
    std::vector<std::pair<u64, std::vector<model::ScenePropRow>>> prop_rows;
    // SEAMS-1b (FS_SEAMS1.md §16): every scene-block actor's type-0 node and +816 row, by owner nodeid
    // ascending as signed int64, to become that actor's scene_node. The importer and SE-R's open-time
    // migration of pre-SE-R projects (G9) both take them from here, so the two can never disagree.
    // Imported shapes stay level-owned (SceneNode::shapes empty) until GLR's last step (G6).
    // Rows are found by nodeid (the stored owners of each +816 row), never by the current slot. A shared import
    // pose that lost a member to a delete is resolved exactly when `import_slots` gives every member's slot at
    // import (the project's history records the delete); otherwise a survivor whose row cannot be told apart
    // gets a fresh node from its own data, with a Warning SCN.IMPORT.FRESH_NODE.
    std::vector<std::pair<u64, model::SceneNode>> scene_nodes;
};
Result<SceneSourceImport> import_scene_sources(const model::Document&,
                                               const std::unordered_map<u64, u32>* import_slots = nullptr);
// The stored type-0 nodes whose actor is gone (deleted since import), by nodeid: names and words of the first
// +816 row the stored body gives that nodeid, no stock word48 (G7), ref_pose = its import pose. An actor that
// later enters under such a nodeid (a kit member, say) takes this node, because a nodeless actor whose key is a
// stored type-0 node is an unmigrated scene (SCN.GRAPH.NO_SOURCE). A stored node with no row is left out.
Result<std::unordered_map<u64, model::SceneNode>> free_stored_scene_nodes(const model::Document&);
// The stored +816 row of each actor the import recorded (placement_model's import table order), by nodeid:
// +816 row r is actor-table row r at import (census E). Empty without a stored scene or that record.
Result<std::unordered_map<u64, SceneTransform>> stock_rows_by_nodeid(const model::Document&);

// Pure and deterministic; the preview and the export both call it. emit_scene(import(L)) == stock bytes for
// all 626 scene files, every volume +56 and table_168 included. An actor that was deleted takes its rows with
// it, so no emitted row names a deleted actor (CSPACEFIX's scene ticket).
Result<std::vector<u8>> emit_scene(const model::Document&);

// The Document's stored scene decoded, before emit_scene composes anything into it (BACKDROP2 plans from its tables).
Result<SceneResource> stored_scene_resource(const model::Document&);

// ── SEAMS-1b (FROMSCRATCH_PLAN §4.2a): the shape stores' common input.
// One shape as the three stores see it. `index` is its position in the ShapeSet; it is the value of its
// SShapeLists map0 and map1 rows, its +872 position and its CGameLevelResource row (all four agree).
struct ShapeRef {
    u64             key{}, map1_key{};
    u32             node_type{};          // table_u32_b: 6 spline, 7 point, 8 line, 9 sphere, 10 box
    // Which SShapeLists (+904) array holds its geometry: 0 point, 1 line, 2 sphere, 3 box, 4 spline. This is
    // NOT the +872 CShapeRef +16 kind (codecs::ShapeListEntry::kind, SHP-872); never derive one from the other.
    u8              shapelists_array{};
    std::vector<u8> geometry;             // world space, at the owner's CURRENT pose (G5's rigid delta applied)
    // Its +872 entry; empty = none yet (emit_shape_list derives it from the geometry or refuses). The
    // Document carries it as model::SceneShape::shape_list_entry bytes in shape_list_entry.hpp's format.
    std::optional<ShapeListEntry> shape_list_entry;
    u32             index{};
    // Its row's position in the map1 it came from: the stored level's, or the donor's for a transplant
    // (model::SceneShape::map1_position). Shapes sharing a map1_key are written in this order, positioned
    // ones first; shapes with none (user-made) follow them by index. Same rule for SShapeLists and GLR.
    std::optional<u32> map1_position;
};
// Shape-index order: level-owned shapes in stored order, then actor-owned ones in Document actor order and
// each actor's child order. Deterministic: the same Document always gives the same set.
struct ShapeSet {
    std::vector<ShapeRef> shapes;
};
// SG-REBUILD (src/codecs/scene_graph.cpp). The one place shape indices are assigned.
Result<ShapeSet> compose_shape_set(const model::Document&);
// SHP-872 (src/codecs/shape_list_emit.cpp): the +872 CShapeList block for exactly this set, built from
// SHP-872's own API (shape_list.hpp on fs-shp872): decode the stored block, remove_shapes / insert_shapes to
// the set, encode_shape_list. It never returns the stored block for a set that differs from the stored one
// (no stale carry, audit F2); it refuses, and emit_scene's G5 reports SCN.SHAPES.NO_ENCODER.
Result<std::vector<u8>> emit_shape_list(const model::Document&, const ShapeSet&);
// GLR (src/codecs/game_level_shapes.cpp): the stored CGameLevelResource file with its shape map rewritten
// from this set (one {key, index} row per shape); every other byte as stored.
Result<std::vector<u8>> emit_game_level_shapes(const model::Document&, const ShapeSet&, std::span<const u8> stored_game_level);

}  // namespace echo::codecs
