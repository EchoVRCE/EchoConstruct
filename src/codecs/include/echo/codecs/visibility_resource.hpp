#pragma once

// CGVisibilityResourceWin10 -- the level's precomputed visibility (PVS) -- and COccluderMeshCRWin10,
// the component table that attaches occluder meshes to actors.
//
// Visibility is a sequential CStream in the member order of CGVisibilityData::AttachToStream
// [libr15 41989860]: every table is a u32 count followed by its rows, with no padding (4-byte
// alignment throughout), then a 56-byte category block and two u32s.
//
// The world is covered by oriented boxes (`volumes`), each split into a dims.x * dims.y * dims.z
// grid of cells, numbered volume by volume. A cell holds a bit string of `string_words` u32s: bit
// `categories[k].offset + i` says object i of category k is visible from that cell
// [CGVisibility::Query and its per-volume helper]. A point inside no
// volume sees nothing through the PVS; a level with no volumes at all sees everything
// [CGScene::ComputeLevelVisibility sets every flag word to -1].
// Category 4 is indexed by actor (CGScene::QueryActorVis reads +424), category 3 by region
// (GetVisibleRegions reads +416), and category 6 has one object per static instance, indexed by the
// instance's model_slot (its CStaticInstanceModelCR slot), not its row: visibility_tests measures
// that an instance is visible from the cells it stands in 98% of the time by model_slot and 60% by
// row, the same as a rotated control.

#include <array>
#include <optional>
#include <span>
#include <unordered_set>
#include <vector>

#include <echo/codecs/emitters.hpp>
#include <echo_contracts.hpp>

namespace echo::codecs {

const ResourceEmitter& visibility_emitter() noexcept;
const ResourceEmitter& occluder_mesh_cr_emitter() noexcept;

struct VisibilityGrid {
    u32 x{}, y{}, z{};
};
static_assert(sizeof(VisibilityGrid) == 12);

// COBB: centre, rotation, half extents. A point is inside when its local coordinates are within
// +-half on every axis.
struct VisibilityBox {
    Vec3 centre{};
    Quat rotation{};
    Vec3 half{};
};
static_assert(sizeof(VisibilityBox) == 40);

struct VisibilityCategory {
    u32 offset{};
    u32 count{};
};

inline constexpr std::size_t kVisibilityCategories = 7;
inline constexpr std::size_t kRegionCategory = 3;
inline constexpr std::size_t kActorCategory = 4;
inline constexpr std::size_t kStaticInstanceCategory = 6;
inline constexpr std::size_t kMeshCategory = 0;    // one object per row of the level's scene mesh list (XLEVEL X0 Q3)
inline constexpr std::size_t kLightCategory = 1;   // one object per scene light row (E9, E19)
inline constexpr std::size_t kVolumeLightCategory = 2;   // one object per volumetric light row (scene +56)

struct VisibilityResource {
    std::vector<u32>             bits;            // cells * string_words
    std::vector<VisibilityGrid>  grids;           // one per volume
    std::vector<VisibilityBox>   volumes;
    std::vector<VisibilityBox>   regions;
    std::vector<u32>             shadow_bits;     // cells * shadow_lights * string_words
    std::vector<u32>             cascade_bits;    // cells * cascade_rows.size() * string_words
    std::vector<VisibilityGrid>  cascade_rows;    // empty on all 32 stock levels
    std::array<VisibilityCategory, kVisibilityCategories> categories{};
    u32                          string_words{};
    u32                          shadow_lights{};

    u64 cell_count() const;
    u32 object_count() const;
};

// Refuses anything that does not close to EOF or whose tables disagree with the cell count.
Result<VisibilityResource> decode_visibility_resource(std::span<const u8>);
std::vector<u8>            encode_visibility_resource(const VisibilityResource&);

bool visibility_box_holds(const VisibilityBox&, Vec3 p);
// Every cell whose box contains `p`, as the engine's Query finds them.
std::vector<u64> visibility_cells_at(const VisibilityResource&, Vec3 p);

// The bit of object `index` of `category` in `cell`'s main string. A PVS with no volumes is the
// all-visible one: the engine's query finds no cell and sets every flag, so every object reads visible
// from any cell. An object outside its category, or a cell outside the volumes, reads not visible.
bool visibility_bit(const VisibilityResource&, u64 cell, std::size_t category, u32 index);

// One object of the PVS: bit `categories[category].offset + index`.
struct VisibilityObject {
    std::size_t category{};
    u32         index{};
};

// How an edited level's objects map onto the stock PVS. `instance_source[s]` is the stock
// model_slot whose bits the instance now at model_slot s inherits, or nullopt for an instance the
// PVS never saw (moved, added), which becomes visible from every cell.
//
// The bake traced rays, so a stock object can be hidden only because something stood in the way.
// `vacated` lists the stock objects that no longer stand where the bake saw them (moved, deleted).
// A cell that listed one of them, in its main string or any of its shadow strings, may now see past
// where it stood, so its main string opens every object and each of its shadow strings opens every
// caster of that light (the light's string over all cells); a cell that did not list it cannot see
// through that spot. `open_every_cell` treats every cell that way (an occluder mesh's owner moved
// or went). `moved_actors` are category-4 indices whose model moved, opened from every cell.
// `open_other_categories` opens every category but 6 from every cell, for an edit whose objects
// cannot be located. An opened object of categories 0-5 enters the shadow strings only if the stock
// PVS lists it as a caster somewhere; a moved or new instance casts under every light. Regions
// (category 3) are volumes of this file and always keep their stock bits.
struct VisibilityRemap {
    std::vector<std::optional<u32>> instance_source;
    std::vector<VisibilityObject>   vacated;
    std::vector<u32>                moved_actors;
    bool                            open_every_cell{false};
    bool                            open_other_categories{false};
    // Category-4 rows appended after the stock ones (G4: a duplicate's or transplant's word48 = S + j).
    // Each new bit is open from every cell and cast under every light.
    u32                             appended_actors{0};
    // BAKE_LIGHTS §4.4 with R2-2 (packet LP builds it): one entry per output light row (category 1, Document
    // order), the stored light row whose bits it inherits (SceneLightTable::light_source), or nullopt for a light
    // the PVS never saw. Empty = category 1 carried unchanged. It re-lays category 1 in all three string sets in
    // category 6's loop: in the main strings an entry's bit comes from its source, nullopt opens it from every
    // cell; in `shadow_bits` and `cascade_bits` it comes from its source, and nullopt is NEVER A CASTER (all
    // zero, not open). A source past the stored category-1 count is treated as nullopt.
    std::vector<std::optional<u32>> light_source;
    // VOLLIGHT: category 2 the same way, one entry per output volumetric light row; nullopt (or a source past the
    // stored count) opens the row from every cell. Empty = category 2 carried unchanged.
    std::vector<std::optional<u32>> volume_source;
};

// The derived PVS. Grows `string_words` when the object count outgrows it, never shrinks it.
VisibilityResource remap_visibility(const VisibilityResource& stock, const VisibilityRemap&);

// The exported level's object counts for the categories an edit can grow. The engine reads bit
// `category base + row` with no bound (E9), so a category smaller than its exported rows aliases the next
// category's first objects and the game culls whatever lands there.
struct ExportedCounts {
    u32                actors{0};          // category 4 grows to at least this (G4's planned category-4 count)
    std::optional<u32> light_rows;         // category 1: the exported scene's light rows (E19)
    std::optional<u32> static_instances;   // category 6: the exported static instances, by model_slot
    std::optional<u32> mesh_rows;          // category 0: a grafted backdrop's mesh rows (XLEVEL X4)
    std::optional<u32> volume_rows;        // category 2: the exported scene's volumetric light rows
};

// The all-visible PVS: no volumes, so the engine sets every flag word. Categories and string sizes
// are kept so the flag tables stay sized for every object, and `exported` resizes the ones an edit grows
// (an unset count keeps the stock one).
VisibilityResource all_visible(const VisibilityResource& stock, const ExportedCounts& exported = {});

// A point inside none of `regions` (GetVisibleRegions), such as a room built outside the stock map, can draw
// black even with every flag set. The safe fallback adds one region holding any reachable point.
inline constexpr f32 kCatchAllHalf = 1.0e5f;
VisibilityBox catch_all_region() noexcept;
// Every region whose box contains `p` (category-3 indices).
std::vector<u32> visibility_regions_at(const VisibilityResource&, Vec3 p);
// all_visible() plus the catch-all region appended: category 3 grows by one, later offsets re-laid. A null
// `stock` (a level with no carried PVS) starts from zero counts and no regions.
VisibilityResource all_visible_safe(const VisibilityResource* stock, const ExportedCounts& exported = {});

// COccluderMeshCR: a 56-byte table header and 48-byte rows. `actor` is the owning actor (the
// component's SProperties +8, printed as the actor's name in COccluderMeshCS::InitOccluderMeshCI,
// libr15 23315812). The mesh is actor-local: the component binds the actor's transform and expands
// its local bounding sphere, so a moved actor carries its occluder with no file change.
struct OccluderMeshRow {
    u64 word0{};
    u64 actor{};
    u32 word16{};
    u32 word20{};
    u64 word24{};
    u64 mesh_resource{};   // the COccluderMeshResource's name: the level's own hash on stock levels
    u64 mesh_index{};      // row of that resource's CTableXT<SOccluderMeshData>
};
static_assert(sizeof(OccluderMeshRow) == 48);

struct OccluderMeshTable {
    std::array<u8, 56>          header{};   // payload size at +8, count at +40 and +48
    std::vector<OccluderMeshRow> rows;
};

inline constexpr u32 kOccluderHeaderBytes = 56;
inline constexpr u32 kOccluderResourceField = 32;   // offset of mesh_resource within a row

Result<OccluderMeshTable> decode_occluder_mesh_cr(std::span<const u8>);
std::vector<u8>           encode_occluder_mesh_cr(const OccluderMeshTable&);

// The Document's models of the two files: Opaque resources named after their type. Visibility is
// its stock bytes. The occluder table is its stock bytes with every mesh_resource that named the
// level zeroed, plus which rows those were, so export writes the exported level's own hash there
// and the Document holds no level identity.
model::OpaqueBody       visibility_model_to_body(std::vector<u8> stock_bytes);
Result<std::vector<u8>> visibility_model_from_body(const model::OpaqueBody&);

struct OccluderMeshModel {
    OccluderMeshTable table;           // level-named mesh_resource fields zeroed
    std::vector<u32>  identity_rows;   // ascending
};
// Refuses a table that holds the level's hash anywhere but a row's mesh_resource.
Result<model::OpaqueBody>  occluder_model_to_body(std::span<const u8> stock_bytes, u64 level_hash);
Result<OccluderMeshModel>  occluder_model_from_body(const model::OpaqueBody&);

// The rows an export ships of the Document's occluder table `body`. An occluder follows its actor
// at run time, so only a deleted actor's row goes: one the level had at import that the Document no
// longer holds. A blank map keeps none: every row is the source level's, cut for scenery it no longer
// has, and one left on a kept actor that draws nothing would hide what stands behind an empty spot.
Result<OccluderMeshModel>  exported_occluders(const model::Document&, const model::OpaqueBody& body);
// Props whose geometry a split cut (MATERIALS_SPLITTER §6.12, B2): they draw a ModelEdit that drops triangles,
// or an import mesh with geometry_cut. Such a prop stands where it stood but no longer hides what it hid, so the
// PVS vacates it and its occluder rows are dropped. Nodeids.
std::unordered_set<u64> geometry_changed_actors(const model::Document&);
// Must-fail lever for split_tests: false makes geometry_changed_actors empty, putting back the stock PVS and
// occluders over a cut prop. Production never clears it.
void set_split_visibility_rule(bool enabled) noexcept;

}  // namespace echo::codecs
