#pragma once

// U4: what the Content panel offers, and what placing one of its props brings along.
//
// An entry is one static model as some stock level places it. Placing it copies that level's actor
// (persist::template_from_actor) and, when the open level does not already place the model, the
// model's resource closure:
//   * in the Document, the static-instance table's asset row, the model's shaderset rows and an
//     instance row for the new actor, patched in the SAME command as the add, so one undo removes
//     them together (the preview and X4's static-instance derivation both read that table);
//   * at export, the load list: extend_load_list adds every file the model reaches that the
//     level's carchiveresource does not list, derived from the Document, so it follows undo and
//     survives a save without any state of its own.
// Meshes, materials, shadersets and textures are global assets keyed by their own hash; they keep
// their names and are never copied into the map.

#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <echo/codecs/model_rest.hpp>
#include <echo/document-model/carried.hpp>
#include <echo/document-model/command_stack.hpp>
#include <echo/document-model/physics.hpp>
#include <echo/persistence/edit_ops.hpp>

namespace echo::importers {

// The category of every networked physics object (a body with net physics: balls, toys, discs),
// indexed from each level's actors rather than from its static models. Such an entry's `model` is 0.
inline constexpr std::string_view kPhysicsCategory = "Physics Objects";
struct PaletteEntry {
    std::string level;      // the stock level that places it
    std::string label;      // readable name, from its actor's name
    std::string category;   // the name's leading word ("barrier", "kit", ...), or "other"
    u64         model{};    // the CGInstancedModelResource it draws
    u64         actor{};    // nodeid of the first actor in `level` that draws it
    u32         placed{};   // how many actors in `level` draw it
    Trs         pose;       // that actor's transform: placement keeps its rotation and scale
    // A physics entry's grab-stack rows and kind, which pick Grabbable-on's donor without a level load.
    u32                         grab_rows{};
    model::physics::GrabClass   grab_class{};
    // It draws `model` through its own CInstanceModelCR row, which names the stock model by key: a copy
    // needs no static-instance rows and no model bytes, only the tables its components use.
    bool instance{};
    bool physics() const noexcept { return category == kPhysicsCategory; }
};
// A descendant of an entry's actor (the disc's child), to place with it and parent under it.
struct PaletteChild {
    persist::ActorTemplate actor;
    Trs                    world;    // where it goes when the entry's actor is placed at `at`
    std::size_t            parent{}; // 0: the entry's actor; i + 1: the i-th child
};

struct LoadedLevel {
    model::Document     doc;
    model::CommandStack stack{doc};
};

// The running editor build: its exe's path, size and write time. A cache of what this build derives
// mixes it in, so a rebuilt editor never serves what an older one wrote.
const std::string& running_build_identity();

// The Content palette cache's key: the cache format, the indexing build, the data path, the level list
// and the name, size and time of every file in the directories indexing reads.
u64 palette_cache_key(const std::filesystem::path& corpus, std::vector<std::string> levels, std::string_view build);

// Imports a stock level on its own, for indexing, templates or thumbnails. Thread-safe: each call
// owns everything it touches.
Result<std::unique_ptr<LoadedLevel>> import_level_document(const std::filesystem::path& corpus,
                                                           const std::string& level,
                                                           bool model_collision = true);

class Palette {
public:
    struct BuildStats {
        double      ms{};
        bool        from_cache{};
        std::size_t levels{};
        std::size_t failed{};   // levels that did not import; their names are in the diagnostics
    };

    // Indexes `levels` (plain names) or reads `cache_file` when its key (palette_cache_key) matches.
    // An empty cache_file never caches. `on_level` runs on the calling thread before each level that is indexed,
    // with the number already done; never when the cache answers.
    Result<BuildStats> build(const std::filesystem::path& corpus, std::vector<std::string> levels,
                             const std::filesystem::path& cache_file, const std::function<void(std::size_t)>& on_level = {});

    // The entries the last build() wrote to `cache_file`, for whichever files and build: something to show and place
    // from while build() indexes again. False when there are none.
    bool read_last(const std::filesystem::path& corpus, const std::filesystem::path& cache_file);

    const std::vector<PaletteEntry>& entries() const noexcept { return entries_; }
    const std::filesystem::path&     corpus() const noexcept { return corpus_; }

    // The level's Document, imported on first use and kept for the next few placements. The
    // pointer stays valid until the next call.
    Result<const model::Document*> level_document(const std::string& level);
    // Placing from a held level reads no files. hold_level takes a level of corpus() that a worker read with
    // import_level_document, and keeps it as level_document keeps its own.
    std::shared_ptr<const LoadedLevel> held_level(const std::string& level) const;   // null when it isn't held
    void hold_level(const std::string& level, std::shared_ptr<const LoadedLevel>);
    // The same for the template of the entry placed last: template_of answers it without making it again.
    bool holds_template(std::size_t entry) const { return held_template_ && held_template_->first == entry; }
    void hold_template(std::size_t entry, persist::ActorTemplate tmpl) { held_template_.emplace(entry, std::move(tmpl)); }

    // Stock actors mostly ship without names. `lookup` (the shell's recovered-name pool) names an
    // entry from its actor's nodeid or its model hash; an entry neither resolves reads "prop <hash>".
    void relabel(const std::function<std::string(u64)>& lookup);

    // The entry's actor, with its closure attached when it draws a static model (not an instance entry).
    Result<persist::ActorTemplate> template_of(std::size_t entry);
    // The entry actor's descendants, parents first, placed relative to the entry's actor at `at`.
    // Empty for an actor without children (every static prop).
    Result<std::vector<PaletteChild>> children_of(std::size_t entry, const Trs& at);
    // The stock object whose grab rows Grabbable-on copies to `actor` when it never had its own,
    // from the Physics Objects census and never the open level: one of the same GrabClass (a disc
    // from a disc, a ball from a ball) with the most grab rows, the first by level and nodeid on a
    // tie. With none of its class, a ball or other object takes from the other non-disc class.
    Result<persist::ActorTemplate> grab_donor(const model::Actor& actor);
    // The entry's level, as placing its copy reads it (persist::author_link_copies).
    Result<persist::SourceLevel> source_level(std::size_t entry);

    // The "not part of this map" resolver, shared by every placing path: the entry of `level` that draws
    // `model` (a copy pasted from that level brings its rows along through the entry's template).
    std::optional<std::size_t> entry_for(std::string_view level, u64 model) const;
    // The first entry of any indexed level that draws `model`, a placed prop before a Physics Object: where
    // Change model finds the rows of a stock model the open level has none for. Looked up in a map made on first use.
    std::optional<std::size_t> entry_drawing(u64 model);
    // The CR table state named `type_name` from any indexed stock level, the level with most entries
    // first; nullopt when none has it. Memoized per type once the index holds entries.
    std::optional<persist::StockTableState> stock_table_state(std::string_view type_name);

private:
    std::filesystem::path                              corpus_;
    std::vector<PaletteEntry>                          entries_;
    std::map<std::string, std::shared_ptr<const LoadedLevel>> loaded_;
    std::vector<std::string>                           loaded_order_;
    std::optional<std::pair<std::size_t, persist::ActorTemplate>> held_template_;
    std::map<std::string, std::optional<persist::StockTableState>, std::less<>> stock_tables_;
    std::unordered_map<u64, std::size_t>               entry_of_model_;   // empty until entry_drawing's first call after a build
};

// The template of `entry` from its level's Document `donor`: Palette::template_of without the Palette, for a worker.
Result<persist::ActorTemplate> template_from_entry(const model::Document& donor, const PaletteEntry& entry);

using ActorClosure = decltype(persist::ActorTemplate::closure);

// The closure of a mesh the Document holds (an imported model), for its ActorTemplate: a one-row
// donor table authored from the mesh and the target level, handed to the same closure a stock prop
// takes. The asset row is the mesh's name with one shaderset per submesh; each shaderset is the
// row the target level's table repeats most (imported materials are M3b's), so the model draws lit
// with a stock material the level already loads. The instance row's carried words are the level's
// most common ones. `vertices` is the mesh's vertex count, which its lightmap row must repeat.
// One row of the level's shaderset table: the shaderset asset and the element word as stock rows
// hold it (the low 32 bits select the element).
struct ShadersetRow {
    u64 shaderset{};
    u64 element{};
    bool operator==(const ShadersetRow&) const = default;
};

// `row` pins the shaderset every submesh draws with; without one the level's most used row is taken.
ActorClosure document_mesh_closure(u64 mesh, u32 submeshes, u32 vertices,
                                   std::optional<ShadersetRow> row = std::nullopt);

// Objects of `source` as templates to place in another map, each with its zone shapes and, for a placed model, the
// table rows, lightmap charts and collision it has there. `renamed`: models that `source`'s tables hold under the
// first name and its objects already name by the second.
Result<std::vector<persist::ActorTemplate>> document_templates(const model::Document& source, std::span<const ActorId>,
                                                               const std::unordered_map<u64, u64>& renamed = {});

// The model a placed static prop draws, from its CStaticInstanceModelCR row.
std::optional<u64> static_model_of(const model::Actor&);

// Every way a level object puts a model on screen: one entry per component type that draws one.
enum class DrawPath : u8 {
    StaticInstance,   // CStaticInstanceModelCR `asset`: a static prop, drawn with the static-instance table's rows
    InstanceModel,    // CInstanceModelCR `asset`: a goal, a mover, an imported movable
    MeshList,         // CModelCR `init.modelasset`: a mesh list whose materials are its own scene's (the disc)
};
inline constexpr std::size_t kDrawPathCount = 3;
std::string_view draw_path_component(DrawPath) noexcept;   // "CModelCRWin10"
std::string_view draw_path_field(DrawPath) noexcept;       // "init.modelasset"

struct DrawnModel {
    u64                             asset{};
    DrawPath                        path{};
    const model::ComponentInstance* row{};   // the first component that draws it
};
// Each distinct model the object draws: static rows first, then the other paths, each in component order.
// Everything that asks what an object draws (its materials, who uses a material, the model field) reads this, so
// a draw path is listed in one place.
std::vector<DrawnModel> drawn_models(const model::Actor&);
// What the Materials panel and the agent list for the object: the same without the mesh-list rows the game can
// never draw (codecs::RestModels::ever_drawable). A row a script shows later is listed though the viewport hides it.
std::vector<DrawnModel> listed_models(const codecs::RestModels&, const model::Actor&);
// Test only: drawn_models leaves one path out.
void set_dropped_draw_path_mutant(std::optional<DrawPath>);
// Test only: listed_models keeps only the rows the viewport draws.
void set_listing_rest_only_mutant(bool);
// Test only: a placed static prop keeps the shaderset run of a row the level holds for its model, even when no
// other object draws that model.
void set_keep_stale_run_mutant(bool);

// Projects saved before imports derived their lightmap page hold imported models on page 0, which has
// no textures on any stock level: they render black and the bake refuses the level. Re-derives the page
// of each imported model on a page none of the level's own models read, as a fresh import does: the page
// of the nearest lit stock instance to its first lit instance, or kNoLightmapPage when no instance of it
// is lit. Counts the models changed each way.
struct LightmapPageUpgrade {
    std::size_t relit{};
    std::size_t unlit{};
};
LightmapPageUpgrade point_imported_models_at_the_level_page(model::Document&);

// The level's distinct shaderset rows, most used first, with the number of table rows using each.
Result<std::vector<std::pair<ShadersetRow, u32>>> level_shaderset_rows(const model::Document&);

// Where each row of the level's table is drawn: the model whose run holds it and the row's index in
// that run, in table order.
struct ShadersetRowUser {
    ShadersetRow row;
    u64          model{};
    u32          index{};
};
Result<std::vector<ShadersetRowUser>> level_shaderset_row_users(const model::Document&);

// A SHADERSET BINDS PER MODEL, NOT PER PROP: the static-instance table keys its shaderset run by the
// model asset, so every prop in the level that draws `model` changes together. The patch sets each
// row of the model's run to `row`; nullopt when every row already is.
Result<std::optional<model::BodyPatch>> retarget_model_shadersets(const model::Document&, u64 model, ShadersetRow row);
// The same for only the rows at `indices` of the model's run (the submeshes one material slot draws).
Result<std::optional<model::BodyPatch>> retarget_model_shaderset_rows(const model::Document&, u64 model, std::span<const u32> indices,
                                                                     ShadersetRow row);

// Sets the model's run to exactly `rows`, one per submesh: a re-import can change the submesh count, and the engine
// checks the run's length against the model's. nullopt when the table has no run for the model, or it already reads `rows`.
Result<std::optional<model::BodyPatch>> set_model_shaderset_run(const model::Document&, u64 model, std::span<const ShadersetRow> rows);

// One add from the palette: template_of + persist::author_add.
Result<persist::AuthoredCommand> author_palette_add(Palette&, const model::Document& target, std::size_t entry,
                                                    const Trs& at, std::string_view map_name);

// The level's static-instance file as the Document holds it now (the bytes X4 derives from and the
// preview's shaderset link reads). False when the Document has none.
bool document_static_instances(const model::Document&, std::vector<u8>& out);

// ── The load list ──────────────────────────────────────────────────────────────────────────────
enum class RootChannel : u8;   // resource_closure.hpp
// One stock root's share of an export: the entries it added first, and their corpus bytes.
struct RootCost {
    u64         type{};
    u64         name{};
    RootChannel channel{};
    u32         additions{};
    u64         load_bytes{};
    u32         files_missing{};
};

struct LoadListReport {
    std::vector<u64>              new_models;   // static-instance models the stock list did not name
    std::vector<u64>              new_shadersets;    // static-instance shaderset keys the stock list did not name
    std::vector<u64>              document_meshes;   // Document-held meshes whose header entry was added
    std::vector<u64>              derived_models;   // placed ModelEdits whose header entry was added
    std::vector<u64>              document_materials;   // Document materials and textures whose header entry was added
    std::vector<u64>              stock_textures;   // stock maps a material binds by key that nothing listed loads
    std::vector<u64>              new_tables;   // CR table types the Document declares that the list did not
    std::vector<u64>              dropped_tables;   // CR table types the list named that the Document no longer declares
    std::vector<u64>              new_assets;   // assets actors name (an instance model, a script) the list did not
    std::vector<std::pair<u64, u64>> added;     // (type, name) entries added
    std::size_t                   files_scanned{};
    std::size_t                   files_missing{};   // listed by the donor, absent from the extract
    std::vector<RootCost>         per_root;          // one row per root whose closure was walked
    u64                           load_bytes{};      // corpus bytes (header + gpu) of the closure additions
};

// What an unplaced import leaves in the Document: each Mesh no actor draws (a drawn model draws its detail levels too),
// the materials only such meshes draw with, and the textures only those materials bind (an imported model's resources
// outlive the undo of its placement). Safe to remove: what a script value, an effect, a screen or a Quest choice names
// is left out, and so is `named_elsewhere`, which a host reads from its script graphs. The export drops more: it ships
// only what is drawn. In Document order.
std::vector<ResourceId> unplaced_import_resources(const model::Document&, std::span<const u64> named_elsewhere = {});

// A re-imported mesh can change its vertex count. Points each placed instance's lightmap row for
// `mesh` at `vertices` UVs: in place when it shrinks, a new run of the instance's own chart UV when it
// grows (the export compacts runs no row addresses). The table patch comes first, then the pool's.
// Empty when no row changes.
Result<std::vector<model::BodyPatch>> resize_model_lightmap_rows(const model::Document&, u64 mesh, u32 vertices);

// The Document with every static-instance model that no actor places and the level's stock load
// list does not name dropped from its static-instance table, with that model's shaderset run: a
// foreign prop deleted after placement leaves them behind. Each Document mesh no actor draws is dropped
// too (an imported model's resource outlives the undo of its placement), with the materials only
// dropped meshes drew with and the textures only those materials bound; each dropped mesh adds an
// Info (ASM.MESH.UNPLACED). nullopt when nothing was dropped.
Result<std::optional<model::Document>> without_unplaced_models(const model::Document&,
                                                              std::span<const model::CarriedBlob> blobs);

// Rewrites the carried carchiveresource so it lists every file a static model placed by the
// Document reaches. A model the stock list does not name gets its closure from the level archive
// that lists it with the most entries: starting from the model, every file of that donor list
// whose name appears as a 64-bit value in the bytes of a file already in the closure joins it.
// `storage` receives the rewritten CarriedFile (size, sha, identity offsets) the blob then points
// at. Each ResourceKind::Mesh the Document holds has no donor; it adds the mesh stage's header
// entry under the resource's name. Its gpu sidecar is not listed: no stock list names that type.
// A document that places no new model and holds no unlisted mesh leaves the blobs untouched.
// `opened_values` is row_values of the level as it was opened: a row value in it is never a new
// asset, so an unedited level exports its list as shipped. `shipped` are (type, name) files the map
// ships beside its package that the level must load (its own rules file); `withdrawn` are entries
// of files the map no longer ships.
Result<LoadListReport> extend_load_list(std::vector<model::CarriedBlob>& blobs,
                                        std::unique_ptr<model::CarriedFile>& storage,
                                        const model::Document&, const std::filesystem::path& corpus,
                                        std::string_view level_name, std::string_view parent_name,
                                        std::span<const u64> opened_values,
                                        std::span<const std::pair<u64, u64>> shipped = {},
                                        std::span<const std::pair<u64, u64>> withdrawn = {});

// Every 64-bit value the Document's actor rows hold (0 and ~0 aside) and its load-list seeds, sorted
// and unique.
std::vector<u64> row_values(const model::Document&);
// FROMSCRATCH SEAMS-1 (FS_SEAMS1.md §8, audit R2): every non-zero, non-~0 value of the Document's actor
// component fields plus `seeds`, sorted and unique. The one-argument form passes
// load_list_seed_values(doc), so a level's own seeds (its stock gun meshes in Actor::scene_rows) count
// as "held by the level as opened" and never become new load-list candidates.
std::vector<u64> row_values(const model::Document&, std::span<const u64> seeds);

// carchiveresource as the engine reads it: the archives it depends on, whose headers
// the loader fetches first; (type, name) entries grouped by signed type; per-type version stamps;
// one closing u32.
struct ArchiveStamp {
    u64 type{};
    u32 stamp{};
    u32 flag{};
};
struct LoadList {
    std::vector<u64>                 dependencies;
    std::vector<std::pair<u64, u64>> entries;
    std::vector<ArchiveStamp>        stamps;
    u32                              trailer{};
};
Result<LoadList>        decode_load_list(std::span<const u8>);
std::vector<u8>         encode_load_list(const LoadList&);
// After the last entry of its type, else before the first entry of a signed-greater type: on a
// sorted list that is upper_bound, and a stock list with an unsorted tail keeps its order.
void                    add_load_list_entry(std::vector<std::pair<u64, u64>>& entries, std::pair<u64, u64> entry);

// Every model the level's load list (or an archive it depends on) gives a CSkeletonResource, mapped to a key that is
// equal for byte-identical skeletons: the bytes' FNV-1a, or the model's own name when the corpus lacks the file. A
// model it lists no skeleton for is rigid. Empty when the level carries no readable load list.
std::unordered_map<u64, u64> listed_model_skeletons(const model::CarriedSet&, const std::filesystem::path& corpus);

}  // namespace echo::importers
