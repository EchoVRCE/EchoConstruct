#pragma once
// P3 internal: the recipe and UV records kept beside the project as `<project>.materials`, and the content-addressed
// source store `<project>.materials.d/src`. EditorController has no member for them (controller.hpp is not P3's
// file), so each controller's records live in a table keyed by its address and are reset whenever its document is
// replaced (open, new, recover, close).
#include <ui/material_api.hpp>
#include <ui/material_recipe.hpp>
#include <ui/material_uv.hpp>
#include <ui/preflight.hpp>

#include <atomic>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <unordered_map>
#include <vector>

namespace echo::ui::mated {

struct RecipeRecord {
    u64                      texture{};   // the Texture resource's name when it was installed
    u64                      body{};      // texture_body_hash of the installed body
    importers::TextureRecipe recipe;
    std::string              json;        // recipe_to_json(recipe), one line
};
struct MeshUvRecord {
    u64         mesh{};       // the Mesh resource's name
    u32         part{};       // submesh index
    u64         uv0{};        // hash of the part's UV0 after `applied` was written
    UvTransform applied;
    u64         material{};
};
struct UvOverride {
    u64         material{};
    std::string prefix;
};
// W4-MATLAYERS: one bake of a material's paint layers. It is the material's stack while every made map is still what
// its slot binds, so Undo and Redo bring a stack back with its maps.
struct LayerBaseRecord {
    u64                                       input{};
    std::optional<model::SocketId>            binding;   // as Socket::bound; saved "tex:<name>", "map:<key>" or "default" (none)
    std::string                               sha;       // "tex:" bases: the source store's copy of the body (.ectex)
    std::shared_ptr<const model::TextureBody> body;      // that body once read; null until then
};
struct LayerRecord {
    u64                              material{};   // the material resource's name
    std::vector<std::pair<u64, u64>> made;         // input -> texture_body_hash of the map the bake bound
    std::vector<LayerBaseRecord>     bases;        // one per painted slot
    std::string                      stack;        // paint_layers_to_text
};

// The linked tiling that went with a material's tiling-group values. A material whose every group is set on its own
// can't read its linked tiling back from a group, and the sidecar isn't on the undo stack, so the value is kept per
// group values: undo and redo bring back the values, and with them the record.
struct LinkedUvRecord {
    u64         material{};
    u64         groups{};   // hash of every tiling group's values
    UvTransform linked;
};

// The picture an imported material's own file gave a slot, noted when the user changes that slot: Reset binds it again.
struct FileMapRecord {
    u64 material{};
    u64 input{};
    u64 texture{};   // the Texture resource's name; 0: the file gave the slot no picture
};

struct MaterialSidecar {
    std::vector<RecipeRecord> recipes;   // newest last
    std::vector<MeshUvRecord> mesh_uv;
    std::vector<UvOverride>   overrides;
    std::vector<LinkedUvRecord> linked_uv;   // newest last
    std::vector<std::pair<u64, UvTransform>> unused_uv;
    std::vector<LayerRecord>  layers;    // newest last
    std::vector<Diagnostic>   notes;     // MAT.RECIPE.SIDECAR from the last read
    struct CachedHash {
        u64         stack{}, generation{}, hash{};
        const void* blocks{};   // the body's smallest mip bytes: a rewrite allocates new ones
    };
    std::unordered_map<u64, CachedHash> body_hashes;   // texture name -> its body hash at (stack, generation)
    std::string unread;   // the file as it was when it could not be read: a save without records of its own keeps it
    std::vector<FileMapRecord> file_maps;   // one per (material, input)
};

MaterialSidecar&      sidecar(const EditorController&);
void                  reset_sidecar(const EditorController&);
void                  read_sidecar(const EditorController&, const std::filesystem::path& project);
// Also copies every source a kept record reads from the untitled store into the project's own.
bool                  write_sidecar(const EditorController&, const std::filesystem::path& project);
// `store_owner`: the project whose store takes the layers' pictures, when `project` only stands in for it.
bool                  write_sidecar(const EditorController&, const std::filesystem::path& project, const std::filesystem::path& store_owner);
std::filesystem::path sidecar_path(const std::filesystem::path& project);
std::filesystem::path source_store(const std::filesystem::path& project);   // empty project: the untitled store
std::filesystem::path store_folder(const std::filesystem::path& project);   // `<project>.materials.d`: src and library

// Why a project may not be saved as `target`: it lies inside a project's material store or bake cache, which the
// editor manages (a store carried into itself nests until the path is too long). Empty when it may.
std::string save_target_refusal(const std::filesystem::path& target);

// Save As carries `<from>.materials.d` into `<to>.materials.d` on a worker thread, `library` first, then `src`.
// Content-named `src` files are hard links on the same volume (they are written once, by rename, and never changed)
// and copies elsewhere. A marker file in the target store names the source until every file has arrived, so a carry
// cut short by an exit or a kill resumes when the project opens, and until then the readers (recipe_source_path, the
// Project library) also look in the source store. A newer Save As onto the same target drops or stops the older carry. Returns the warning when the carry cannot start; nothing when it started or there
// is nothing to carry (same project, never saved, no store).
std::optional<Diagnostic> start_store_carry(const std::filesystem::path& from_project, const std::filesystem::path& to_project);
// A project's first save: lands untitled-store files `sources` in `project`'s src the way a Save As carries one, so a
// kill mid-copy never leaves a torn file under its name, and a torn one already there is replaced. Always a copy, never
// a hard link to the file in %TEMP%. Reads the store's verified list once. False when any could not land.
bool land_store_sources(const std::vector<std::filesystem::path>& sources, const std::filesystem::path& project);
std::optional<Diagnostic> resume_store_carry(const std::filesystem::path& project);
// The store folders a carry into `project`'s store still reads from, nearest first; empty when none is pending.
std::vector<std::filesystem::path> arriving_stores(const std::filesystem::path& project);
std::vector<std::filesystem::path> arriving_sources(const std::filesystem::path& project);   // their `src` folders
// The Project library of `project` as the editor shows it: its store's `library` files, then the entries a pending
// carry is still to bring. One file per name, the store's own first.
std::vector<std::filesystem::path> library_files(const std::filesystem::path& project);
std::filesystem::path              find_library_file(const std::filesystem::path& project, const std::filesystem::path& name);
// Held by a library save or delete across its check and its write, and by the carry landing an entry.
std::unique_lock<std::recursive_mutex> lock_store_libraries();
// Deletes library entry `name` from `project`'s store; a pending carry then never brings it back. The source store is
// not touched. False with `ec` clear: no such entry.
bool remove_library_entry(const std::filesystem::path& project, const std::filesystem::path& name, std::error_code& ec);
// Copies a store for a template: its files without the carry's marker, journal or temp files, plus those a pending
// carry into it is still to bring.
bool copy_store(const std::filesystem::path& from_store, const std::filesystem::path& to_store);
struct StoreCarryProgress {
    std::size_t           done{}, total{};
    std::filesystem::path to;   // the target store folder
};
std::optional<StoreCarryProgress> store_carry_progress();   // while a carry runs
std::vector<Diagnostic>           take_store_carry_reports();   // finished carries' warnings, each once
std::vector<Diagnostic>           wait_store_carries();         // tests: blocks until every queued carry ends; their warnings
bool                              store_carries_pending();
bool                              store_carry_stopping();   // the running carry was asked to stop
// Exit: stops the running carry within one copy or hash chunk and drops the queued ones; each resumes when its project opens.
void stop_store_carries();

// One carry, here and now (the worker's body). `since`: a library entry the target got after it is newer and stays.
struct StoreCarryResult {
    std::string                        refused;   // nothing was copied, and why
    std::vector<std::filesystem::path> failed;    // files that did not arrive and are still at the source, relative
    std::vector<std::filesystem::path> kept_in;   // the store folders those are still in
    std::vector<std::filesystem::path> gone;      // files that left the source before they were copied
    std::size_t                        linked{}, copied{};
    bool                               stopped{};
};
StoreCarryResult carry_store(const std::filesystem::path& from_store, const std::filesystem::path& to_store,
                             std::filesystem::file_time_type since, std::stop_token stop = {});

inline bool g_force_store_copy = false;   // tests: the cross-volume path (copies, never hard links)
inline std::function<void(std::size_t file)> g_store_carry_step_hook;   // tests: runs on the worker before each file
inline std::function<void(const std::filesystem::path&)> g_store_carry_land_hook;   // tests: a library entry copied, not yet landed
inline std::atomic<std::size_t> g_store_carry_hashes{0};   // tests: files the carry read whole to check
inline std::function<void(std::uintmax_t bytes)> g_store_carry_hash_hook;   // tests: after each chunk a hash reads
inline std::function<void(const std::filesystem::path& target, const std::filesystem::path& temp)> g_store_source_land_hook;   // tests: a src file whole beside its target, not yet renamed
inline bool g_mutant_carry_hash_unstoppable = false;   // must-fail: a stop waits for the whole file's hash
inline bool g_mutant_carry_forgets_verified = false;   // must-fail: a file hashed whole before is hashed again
inline bool g_mutant_carry_verified_by_size = false;   // must-fail: a verified file counts as whole by name and size alone
inline bool g_mutant_first_save_in_place = false;      // must-fail: the first save copies to the final name, keeping one there
inline bool g_mutant_carry_lands_unrecorded = false;   // must-fail: a file just landed is not put on the verified list
inline bool g_mutant_links_from_temp = false;          // must-fail: stores under %TEMP% (the untitled one too) hard-link
inline bool g_mutant_skip_carry_store = false;     // must-fail: Save As copies no store
inline bool g_mutant_save_into_store = false;      // must-fail: no refusal of a target inside a store
inline bool g_mutant_carry_trusts_names = false;   // must-fail: a same-named target is kept unchecked; *.tmp carried
inline bool g_mutant_carry_stops_at_error = false; // must-fail: the first failure ends the carry
inline bool g_mutant_carry_no_fallback = false;    // must-fail: readers do not look in a store still arriving
inline bool g_mutant_carry_no_library_fallback = false;   // must-fail: the Project library lists only what has arrived
inline bool g_mutant_carry_no_identity = false;    // must-fail: no supersede, and any carry's end clears the marker
inline bool g_mutant_carry_rehashes = false;       // must-fail: a finished earlier copy is hashed again
inline bool g_mutant_carry_lands_blind = false;    // must-fail: a library entry lands without looking again under the lock
inline bool g_mutant_carry_resurrects = false;     // must-fail: a resumed carry brings back deleted library entries
inline constexpr std::size_t kRecordsPerTexture = 64;
inline constexpr std::size_t kLinkedRecordsPerMaterial = 64;

// The texture a material's slot binds now: the custom or stock edit's, or an imported body's binding. Null: none.
const model::Resource* slot_texture(const EditorController&, const codecs::MaterialRef&, Symbol64 input);
// texture_body_hash of a Document texture, cached per (stack serial, generation): equal keys mean equal bytes.
u64 cached_body_hash(const EditorController&, const model::Resource& texture);
void remember_body_hash(const EditorController&, const model::Resource& texture, u64 hash);

void                 remember_file_map(const EditorController&, u64 material, Symbol64 input, u64 texture);
const FileMapRecord* file_map(const EditorController&, u64 material, Symbol64 input);
// material_api.cpp: the slot of an imported material draws its file's picture again, and a re-import updates it again.
Status reset_to_file_map(EditorController&, ResourceId material, Symbol64 input, CommandId key);

// material_api.cpp: binds `body` under `name` to an imported (MaterialBody) material's slot, joining `key`.
Status bind_body_texture(EditorController&, ResourceId material, Symbol64 input, u64 name, model::TextureBody body, CommandId key);
// material_api.cpp: runs `write` with the open material gesture's key set to `key` (0: a fresh one), then restores it.
Status with_material_key(EditorController&, CommandId key, const std::function<Status()>& write);
// material_api.cpp: writes `next` over a Document mesh, joining the open material gesture's key.
Status write_mesh_body(EditorController&, const model::Resource& mesh, model::MeshBody next, const std::string& label);
// material_api.cpp: the stock values a material's tiling is relative to: a custom material's base, or the stock
// material an imported body was converted from. An error for an import of its own (its stock is the identity).
Result<MaterialGraph> stock_values_graph(const EditorController&, ResourceId material);

// material_uv.cpp: keeps Mesh-channel UVs right across a write that reassigns parts or rebases a material. Build
// it before the write and call finish() after it, inside the same undo scope; a nested hook defers to the outer.
struct UvBefore;
class UvHook {
public:
    UvHook(EditorController&, std::span<const ResourceId> named);
    UvHook(const UvHook&) = delete;
    UvHook& operator=(const UvHook&) = delete;
    ~UvHook();
    Status finish();

private:
    EditorController&         c_;
    std::unique_ptr<UvBefore> before_;   // null in a nested hook
};
// Preflight: Warning MAT.UV.STOCK_UNTILED per tiled Mesh-channel material that game props also draw.
void uv_findings(const EditorController&, std::span<const MaterialSummary> custom, std::vector<PreflightFinding>& out);

// Preflight: the sidecar's read note, and MAT.RECIPE.SOURCE_MISSING per bound made map whose layer image is gone.
void recipe_findings(const EditorController&, std::vector<PreflightFinding>& out);

// A StockMap layer may name a Document texture (the slot's current made or imported map), which the corpus
// callback cannot find. Those bodies are copied here, on the calling (UI) thread, because the callbacks run on workers.
importers::RecipeInputs with_document_maps(const EditorController&, const importers::TextureRecipe&, importers::RecipeInputs);

// The queue's evaluate + encode, replaceable by tests so the queue path runs without P2's engine.
struct RecipeBuild {
    u32 side{};
    std::optional<importers::TextureImportResult> encoded;
    std::string error;
};
using RecipeBuilder = std::function<RecipeBuild(const importers::TextureRecipe&, const importers::RecipeInputs&,
                                                const RecipeSlotFormat&, bool preview, const std::atomic<bool>& cancel)>;
void set_recipe_builder_for_test(RecipeBuilder);
inline bool g_mutant_uv_hook_own_entry = false;   // must-fail: a hooked rebase or pass change opens no scope, so the tiling write is its own undo entry
inline bool g_mutant_recipe_names_document_map = false;   // must-fail: the record keeps a StockMap naming a Document map   // empty: the real evaluate_recipe + import_texture_pixels
u64  recipe_full_builds_for_test() noexcept;       // full-size builds that ran to the end

}  // namespace echo::ui::mated
