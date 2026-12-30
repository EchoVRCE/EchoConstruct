#pragma once

// The Document's model of the level's two placement files, CGSceneResource and
// CGStaticInstanceResource (X4). Each is an Opaque resource named after its type.
//
// The stored bytes are the file with every actor-owned transform copy zeroed: export rebuilds each
// copy from the owning actors, so nothing in the Document can hold a stale one. What is kept beside
// the bytes is the pairing measured at import (which actors a copy belongs to) and the pose every
// actor had at import, which is the pose the level's baked bounds were computed for.

#include <optional>
#include <span>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <echo/codecs/emitters.hpp>
#include <echo/codecs/mesh_surgery.hpp>
#include <echo/codecs/table_edits.hpp>
#include <echo/codecs/tables.hpp>
#include <echo_contracts.hpp>

namespace echo::codecs {

const ResourceEmitter& scene_emitter() noexcept;
const ResourceEmitter& static_instance_emitter() noexcept;

// Per row: the nodeids of the actors whose import pose equals the row's, ascending as signed
// int64. Empty when no actor stands there; such a row is not a copy and keeps its stored pose.
using RowOwners = std::vector<std::vector<u64>>;
using ImportPoses = std::vector<std::pair<u64, Trs>>;

struct ScenePlacementModel {
    std::vector<u8>  remainder;      // encoded scene, owned poses zeroed
    RowOwners        prop_owners;    // one per transforms_816 row
    RowOwners        light_owners;   // one per light (position only)
    ImportPoses      import_poses;   // every actor at import, ascending by nodeid
    // Every actor's nodeid by its actor-table slot at import. Empty in a body stored before K3b recorded it.
    std::vector<u64> import_table_order;
    // VOLLIGHT: once the volumetric light table (+56) is edited, the stored row each current row came from, or
    // kNoVolumeSource for one the level's PVS never saw (added, or reshaped). nullopt: the table is as imported.
    std::optional<std::vector<u32>> volume_source;
    // Every actor's fingerprint (actor_fingerprints) at import, ascending by nodeid. Empty in a body stored before
    // it was recorded.
    std::vector<std::pair<u64, u64>> import_fingerprints;
    // actor_draw_fingerprints at import, ascending by nodeid. Empty in a body stored before it was recorded.
    std::vector<std::pair<u64, u64>> import_draw_fingerprints;
    // actor_script_values at import, ascending by nodeid. nullopt in a body stored before it was recorded.
    std::optional<std::vector<std::pair<u64, u64>>> import_script_values;
};
inline constexpr u32 kNoVolumeSource = 0xFFFFFFFFu;

model::OpaqueBody            scene_model_to_body(const ScenePlacementModel&);
Result<ScenePlacementModel>  scene_model_from_body(const model::OpaqueBody&);
// Only the import poses, without copying the encoded scene.
Result<ImportPoses>          scene_import_poses_from_body(const model::OpaqueBody&);
// The document's import poses by nodeid (model::ImportPoses); nullopt when the level carries its scene
// undecoded or the table is torn.
std::optional<std::unordered_map<u64, Trs>> import_pose_map(const model::Document&);
// The actor-table slot each actor held at import, by nodeid, deleted actors included; empty when the level
// carries no scene body or its body predates the record.
std::unordered_map<u64, u32> import_actor_slots(const model::Document&);

// A hash of everything on the actor that can change what it draws, except its pose (the import pose table holds
// that): visibility, parent, every component's system, instance name and fields, scene rows and scene node.
// Component and field order do not count.
std::unordered_map<u64, u64> actor_fingerprints(const model::Document&);
// actor_fingerprints without the plain values a script instance stores (numbers, flags, text, sounds; actor_script_values
// has those) and without a row's place in its table, which moves when another object is added.
std::unordered_map<u64, u64> actor_draw_fingerprints(const model::Document&);
// A hash of the plain values each actor's scripts store, whatever the order of the rows. An actor without any is left out.
std::unordered_map<u64, u64> actor_script_values(const model::Document&);
// Stores actor_fingerprints, actor_draw_fingerprints and actor_script_values in the scene body as the level's imported state. False when there is no scene body.
bool record_import_fingerprints(model::Document&);
// For the export's rewritten copy of `source`: an object nobody changed in `source` since the import counts as unchanged
// in `exported` too, and a changed one keeps its record. False when `source` lacks a record; then nothing is written.
// `left_out` are scripts (by asset) whose rows do not count as a change of the object that has them.
bool follow_import_fingerprints(model::Document& exported, const model::Document& source, const std::unordered_set<u64>& left_out = {});
// The script a component runs; nullopt for any other component.
std::optional<u64> script_asset_of(const model::ComponentInstance&);
// A document of the actors alone, without the rows of these scripts: for the fingerprints above.
model::Document actors_without_scripts(const model::Document&, const std::unordered_set<u64>& assets);
// The fingerprints the import recorded, by nodeid; nullopt when the scene body is missing or predates them.
std::optional<std::unordered_map<u64, u64>> import_fingerprint_map(const model::Document&);
// The draw fingerprints the import recorded; nullopt when the body predates them.
std::optional<std::unordered_map<u64, u64>> import_draw_fingerprint_map(const model::Document&);
// The script values the import recorded; nullopt when the body predates them.
std::optional<std::unordered_map<u64, u64>> import_script_value_map(const model::Document&);
// For a project saved without them: takes the draw fingerprints and script values of `as_imported`, its level freshly read from the game
// files. An object that does not have the state there that `doc` recorded keeps counting as edited. `carried_systems` are
// the tables the project holds as bytes: an older editor could not read them, so its record knows nothing of their rows.
void take_import_draw_fingerprints(model::Document& doc, model::Document as_imported, const std::unordered_set<CsNameHash>& carried_systems);

// The static-instance file needs no pairing: its rows are keyed by the actor's nodeid.
model::OpaqueBody            static_instance_model_to_body(std::vector<u8> stock_bytes);
Result<std::vector<u8>>      static_instance_model_from_body(const model::OpaqueBody&);

// The level's lightmap UV pool: one R16G16_UNORM (u, v) per vertex, addressed by the static-instance
// table's `meshes` spans and sized by its lightmap_uv_bytes. The type's name is not recovered, so it
// is named by its hash, as its corpus directory is. Modelled as its bytes; the export appends to it.
inline constexpr std::size_t kLightmapUvBytes = 4;
const ResourceEmitter&       lightmap_uv_emitter() noexcept;
model::OpaqueBody            lightmap_uv_model_to_body(std::vector<u8> pool);
Result<std::vector<u8>>      lightmap_uv_model_from_body(const model::OpaqueBody&);
// The pool replaced, every other field of `body` kept.
model::OpaqueBody            lightmap_uv_body_with_pool(model::OpaqueBody body, std::vector<u8> pool);

// The texel density and padding new lightmap charts are cut at, measured (measure_stock_charts) on
// the stock charts of the level a map was made from. Recorded beside the pool for a map that keeps
// none of those charts, such as a blank map; absent from every stock import.
struct ChartDensity {
    f32 texels_per_metre{};
    u32 pad_texels{};
};
Result<std::optional<ChartDensity>> recorded_chart_density(const model::OpaqueBody& pool);
Status                              record_chart_density(model::Document&, ChartDensity);
// The lightmap UVs a prop placed from another level was charted with there, by its `meshes` key
// here. Its span in the pool holds one borrowed texel (its look until the level is baked); a bake
// charts it from these instead. Recorded beside the pool; absent from every stock import.
using DonorCharts = std::unordered_map<u64, std::vector<u32>>;
Result<DonorCharts>                 recorded_donor_charts(const model::OpaqueBody& pool);
// `body` with exactly `charts` recorded, every other field kept.
model::OpaqueBody                   lightmap_uv_body_with_donor_charts(model::OpaqueBody body, const DonorCharts& charts);
// The same two edits in place: `uvs` go in at the pool's end, `charts` replace the ones their keys had. Nullopt when the
// body's fields are not laid out as this file writes them.
std::optional<model::BodyPatch>     lightmap_uv_rows_added(const model::OpaqueBody& pool, std::vector<u8> uvs, const DonorCharts& charts);
// The pool as UV values, and the pool file those values ship as. Every exported pool is encoded from
// values: the Document's modelled pool while the level ships stock lighting, a bake's ChartPlan pool
// once it ships baked lighting.
Result<std::vector<u32>>     lightmap_uvs_from_body(const model::OpaqueBody&);
std::vector<u8>              encode_lightmap_uv_pool(std::span<const u32> uvs);

// A component table that gained rows (an added or duplicated actor) needs capacity for them. Stock
// tables ship capacity == count, so a grown slot gets exactly its row count; a table that shrank
// keeps the capacity it has.
void grow_capacity_to_rows(const CrEmitter&, CrTable&);

// The FieldId of a named field in a component system's record, or nullopt if it has none.
std::optional<FieldId> record_field_id(CsNameHash system, std::string_view field_name) noexcept;

struct StaticInstanceResource;

// Whose lightmap rows each placed static prop draws with once exported (L1C), by nodeid: its own row
// in `table` (a copy gets its own when it is made: give_copies_own_rows); else its model's first placed
// prop with a row, preferring a baked one. A prop
// whose model no row-owning prop draws is absent. The export and the preview both bind through this.
std::unordered_map<u64, u64> lightmap_row_sources(const model::Document&, const StaticInstanceResource& table);

// The model whose lightmap rows a placed model can draw with: an uncut ModelEdit (every triangle kept, so
// every row and vertex count is its root's) reads its root's rows; any other model its own.
u64 lightmap_model(const model::Document&, u64 model);

// -- carried lightmap spans (MATERIALS_SPLITTER §6.7, S5) --------------------------------------------------

// A cut derived instance's lightmap rows, as picks of root-model vertices: row m, vertex v takes the UV the
// root's row `rows[m][v].row`, vertex `rows[m][v].vertex` has on `owner`, the prop whose rows hold the root
// geometry (the stock prop the first cut was made on). Recorded beside the pool, so a pool that ships later
// (a bake made before the cut) is carried the same way.
struct CarryRecipe {
    u64                                    owner{};
    std::vector<u32>                       owner_counts;   // vertex count of each of the owner's root rows
    Trs                                    pose{};         // where the instance stood when its spans were carried
    std::vector<std::vector<VertexSource>> rows;
};
using CarryRecipes = std::unordered_map<u64, CarryRecipe>;   // by the derived instance's nodeid
Result<CarryRecipes> recorded_carry_recipes(const model::OpaqueBody& pool);
model::OpaqueBody    lightmap_uv_body_with_carry_recipes(model::OpaqueBody body, const CarryRecipes& recipes);

// One derived instance a split makes: `actor` (the kept part, which keeps its nodeid, or a new piece) placed at
// `pose`, made from the prop `source` drew with (its lightmap_row_sources entry before the split), with the
// derived model's vertex_source.
struct DerivedSpan {
    u64                                    actor{};
    u64                                    source{};
    Trs                                    pose{};
    std::vector<std::vector<VertexSource>> vertex_source;
};

// Writes each derived instance's spans into the Document's modelled pool: uv[v] = the source's UV at
// vertex_source[m][v], appended to the pool, with `meshes` rows (actor, m) (its old rows go) and, for a
// new piece, the source's instance row (its word8) under the piece's nodeid. A source charted on another
// level (its span a borrowed texel) also gets its donor chart remapped under the new keys, and every
// instance's recipe is recorded. All sources are read before anything is written, so the kept part may be
// its own source. Refuses LIGHTMAP.CARRY.* without writing when a pick lies outside the source's rows.
Status carry_spans(model::Document&, std::span<const DerivedSpan>);

// A copy's own static-instance and lightmap rows, cloned from the rows its source draws with, so that every
// later move, cut and bake of the copy reads and writes its rows alone. `source_pose` is where the source
// stands, where the cloned texels were charted.
// A copy that already has a row, or whose source has none, is left as it is.
// Load repair for projects saved before a piece split off an import took a static-instance row: each rowless prop
// drawing an import mesh takes the instance row (and no lightmap rows) of a prop drawing a mesh of the same split
// root, so the export and a bound bake can place it and the bake charts it afresh. Returns how many props and models
// it gave rows; `pieces` gets the props.
Result<std::size_t> give_rowless_import_pieces_rows(model::Document&, std::vector<ActorId>* pieces = nullptr);

// A Document mesh's model, the model its asset row is cloned from when it has none (its split root), and how many
// submeshes the mesh draws.
struct MeshRowFit {
    u64 model{};
    u64 source{};
    u32 submeshes{};
};
// Gives each model an asset row whose shaderset run counts the mesh's submeshes: the engine finds a model only
// through that row and hard-errors when the run and the mesh disagree, and a cut drops the submeshes it left
// empty. A model with no row takes its source's; one whose source has none either is left alone. Returns how
// many rows it added or refitted.
Result<std::size_t> fit_mesh_asset_rows(model::Document&, std::span<const MeshRowFit>);

struct CopyRows {
    u64 copy{};
    u64 source{};
    Trs source_pose{};
};
Status give_copies_own_rows(model::Document&, std::span<const CopyRows>);

// Where each carry recipe sits in the UV body's recipe field, by actor, for one write generation of the
// UV resource (the caller's token). An index held at another generation is rebuilt by one walk of the
// field. `own_rows_edits` stages what its own patch does to the field; `commit_recipe_index` takes that in
// once the caller has applied the patch, so a run of copies never walks the field again. A caller that does not
// see the apply passes the index back with the new generation: the next call takes the staged edit in itself when
// the field holds exactly what it wrote.
struct RecipeIndex {
    struct Record {
        u64 offset{};
        u64 size{};
    };
    struct Staged {
        bool                                 valid{};
        u64                                  base_generation{};
        u64                                  field_size{};
        u32                                  count{};
        std::vector<std::pair<u64, Record>>  appended;
    };
    bool                              built{};
    u64                               generation{};
    u64                               field_size{};   // 0 when the field is absent
    u32                               count{};
    std::unordered_map<u64, Record>   by_actor;
    Staged                            staged;
};
void commit_recipe_index(RecipeIndex&, u64 new_generation);

// The native form of give_copies_own_rows (PERF_TABLES s3.9.1): patches that turn `si` and `uv` into what it
// writes, except that new recipe records are appended rather than sorted (records are read by actor, in any
// order). `index` may be null, which walks the recipe field once.
ProducerResult own_rows_edits(const model::OpaqueBody& si, const model::OpaqueBody& uv, std::span<const CopyRows> copies,
                              RecipeIndex* index = nullptr, u64 uv_generation = 0);
// The model a stored static-instance row (with its lightmap spans and stock category-6 bits) was built for, by actor,
// recorded when a model swap made the actor draw another. The row stays in the table, because its model_slot is part
// of the shipped permutation the encoder and the stock visibility bits are keyed by, but it is the actor's only while
// the actor draws that model again; otherwise the actor exports, lights and bakes as a rowless prop.
using RowModels = std::unordered_map<u64, u64>;
Result<RowModels> recorded_row_models(const model::OpaqueBody& static_instances);
RowModels         recorded_row_models(const model::Document&);
// The static-instance body with `actor`'s row recorded as built for `built_for`. A row already recorded keeps its
// model (the one its spans fit). The table bytes are not touched.
Result<model::OpaqueBody> static_instance_body_with_row_model(model::OpaqueBody body, u64 actor, u64 built_for);
// Static props whose stored row was built for a model other than the one they draw now.
std::vector<u64> model_swapped_actors(const model::Document&);
// The donor charts and carry recipe `actor`'s rows in `table` were charted with, taken out of the UV pool body.
// False when it held none.
Result<bool> drop_carried_charts(model::OpaqueBody& uv_pool, const StaticInstanceResource& table, u64 actor);
// Where a world-space point baked with its actor at `ref` lies once the actor stands at `now`.
Vec3 carry_point(const Trs& ref, const Trs& now, Vec3 p);
// What a radius or half-extent baked at `ref` is multiplied by at `now`; exact for uniform scale.
f32 largest_scale_ratio(const Trs& ref, const Trs& now);
// The pose an actor's world-space bounds (CLevelAABBCR, CBoundingSphereCR) were baked at: its import pose, or for an
// actor the level did not ship the CTransformCR init pose its copied components carry, else its transform. The export
// carries the bounds from this pose to the actor's transform.
Trs bounds_reference_pose(const std::unordered_map<u64, Trs>& import_poses, const model::Actor&);
// `actor`'s CLevelAABBCR and CBoundingSphereCR records as a model swap leaves them, only those that change. Stock ships
// every one of them zeroed and the game computes the bounds from the drawn model at load (CBoundingSphereCS), so the
// swap clears any it carries (an import's box is its old model's) to stock's zeros.
std::vector<model::ComponentInstance> bounds_after_model_swap(const model::Actor& actor);
// A copy's rows hold its source's texels, never texels of its own, so every bake charts it afresh.
bool rows_are_cloned(const model::Actor&);

// A pool's rows by mesh key, and one prop's rows 0, 1, ... up to the first miss.
using RowUvs = std::unordered_map<u64, std::span<const u32>>;
std::vector<std::span<const u32>> rows_of(const RowUvs&, u64 actor);

// A recipe over a pool that may predate it (a bake's ChartPlan pool). Charted: the pool's rows of `actor`
// already describe the derived model (a bake made after the cut); keep them. Carried: `rows` are the
// recipe's UVs, read from the rows of `owner`: the actor's own near rows when they hold every pick (only its detail
// levels changed since), else the recipe owner's root rows. NoRoot: the pool has neither.
enum class PoolCarryFit : u8 { Charted, Carried, NoRoot };
struct PoolCarry {
    PoolCarryFit                fit{PoolCarryFit::NoRoot};
    u64                         owner{};
    std::vector<std::vector<u32>> rows;
};
PoolCarry carry_over_pool(const RowUvs&, u64 actor, const CarryRecipe&);

// Test lever for the M5 must-fail: every carried vertex takes its source span's first UV, the one-texel
// path of a borrowed span. stock_order: derived vertex v takes its source row's UV v, not its pick's.
struct CarryFaults {
    bool borrowed_texel = false;
    bool stock_order = false;
    bool copies_share_texels = false;   // a copy bakes into the texels its rows were cloned from
    bool mesh_rows_unfit = false;       // fit_mesh_asset_rows does nothing
    bool row_model_unrecorded = false;  // a model swap leaves the stored row the prop's own
    bool model_bounds_kept = false;     // a model swap leaves the old model's bounds records
};
void set_carry_faults(CarryFaults) noexcept;
const CarryFaults& carry_faults() noexcept;

}  // namespace echo::codecs
