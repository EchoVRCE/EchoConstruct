#pragma once
// MATED P4 (frozen by seam S0): the .ecmat file (one material: its values, per-group tiling, recipes, sources and
// the FINAL encoded maps) and the Project and User library folders. Import is prepare (off the UI thread,
// cancellable, owned by an EcmatImportJob or by the agent's ec_job) then apply (ONE undo entry, synchronous: the
// packaged maps install as they are; a map is re-made only when this corpus's slot format differs).
// Design: section 4.4.
#include <ui/material_api.hpp>
#include <ui/material_uv.hpp>
#include <echo/importers/texture_recipe.hpp>

#include <array>
#include <atomic>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace echo::ui {
inline constexpr u32 kEcmatFormat = 1;
inline constexpr std::size_t kEcmatMaxEntries = 256, kEcmatMaxEntryBytes = std::size_t{64} << 20,
                             kEcmatMaxTotalBytes = std::size_t{256} << 20;
struct EcmatSocket { std::string id; u64 handle{}; u8 count{}; std::array<f32, 4> value{}; };
struct EcmatMap {
    std::string input_name;
    u64 input{};
    std::optional<importers::TextureRecipe> recipe;   // kept so the map stays editable
    std::string body;                                 // "maps/<input hex>.ectex": the encoded map as it was bound
    std::string png;                                  // "textures/<sha>.<ext>": a plain map's source image
    u64 stock_texture{};                              // a stock map binding (no entry)
};
struct EcmatPackage {
    u32 format{kEcmatFormat};
    std::string name, base_label, corpus;
    MaterialOrigin origin{};
    u64 base{};
    MaterialPass pass{};
    std::optional<importers::ShadersetRow> row;
    std::vector<EcmatSocket> sockets;
    std::vector<EcmatMap> maps;
    MaterialUv uv;                                    // linked plus every group, overrides included
    std::vector<std::pair<std::string, std::vector<u8>>> files;   // maps/*.ectex, textures/<sha>.<ext>, thumb.png
    std::optional<u64> corpus_catalog;                // saving: the catalog hash `corpus` is written from ("catalog:<hex>")
};
Result<EcmatPackage>    package_material(const EditorController&, ResourceId, std::span<const u8> thumb_rgba);
Result<std::vector<u8>> write_ecmat(const EcmatPackage&);
std::filesystem::path   ecmat_map_entry(u64 input);   // "maps/<input, 16 hex>.ectex": a bound map's entry
Result<EcmatPackage>    read_ecmat(std::span<const u8>);   // every limit of section 4.4; touches no file
struct EcmatFit { bool fits{}; std::string code, why; std::vector<std::string> skipped; };
EcmatFit ecmat_fit(const EditorController&, const EcmatPackage&);
// What prepare needs from the controller, captured on the UI thread: the base's slot formats and the recipe inputs.
struct EcmatImportContext {
    EcmatFit fit;
    std::vector<std::pair<u64, u32>> slot_formats;    // input -> the base slot's dxgi format here
    importers::RecipeInputs inputs;
};
EcmatImportContext ecmat_import_context(const EditorController&, const EcmatPackage&);
struct PreparedEcmat {
    EcmatPackage package;
    std::vector<std::pair<u64, importers::TextureImportResult>> maps;   // input -> the body to bind
    std::vector<std::string> notes;                                     // re-made maps, skipped sockets
};
// Off the UI thread. E_CANCELLED when *cancel became true.
Result<PreparedEcmat> prepare_ecmat_import(EcmatPackage, const EcmatImportContext&, const std::atomic<bool>* cancel = nullptr);
// ONE undo entry; all or nothing (the document revision is unchanged on failure).
Result<ResourceId> apply_ecmat_import(EditorController&, PreparedEcmat, std::string_view name = {});
// The UI's owner of one import: runs prepare on a worker, apply on poll. Dropping it cancels; it never joins.
class EcmatImportJob {
public:
    enum class Step : u8 { Preparing, Done, Failed, Cancelled, Stale };
    EcmatImportJob(const EditorController&, EcmatPackage, std::string name = {});
    ~EcmatImportJob();
    EcmatImportJob(const EcmatImportJob&)            = delete;
    EcmatImportJob& operator=(const EcmatImportJob&) = delete;
    Step poll(EditorController&);   // UI thread; allocation-free while preparing
    void cancel();
    std::optional<ResourceId> imported() const noexcept;
    const std::string& error() const noexcept;
    struct State;
private:
    std::shared_ptr<State> s_;
};
enum class LibraryScope : u8 { Project, User };
std::filesystem::path library_dir(const EditorController&, LibraryScope);
struct LibraryEntry {
    LibraryScope scope{};
    std::filesystem::path file;
    std::string name;
    MaterialPass pass{};
    u32 caps{};
    std::vector<u8> thumb_rgba;
    bool fits{};
    std::string why;
};
Result<std::filesystem::path> save_to_library(const EditorController&, ResourceId, LibraryScope, std::string_view name,
                                              bool overwrite, std::span<const u8> thumb_rgba);
Status remove_from_library(const EditorController&, const std::filesystem::path&);   // only inside a library_dir
// Folder listing, stamps and file reads all run on the index's own thread. request_scan only sets a flag.
class MaterialLibraryIndex {
public:
    MaterialLibraryIndex();
    ~MaterialLibraryIndex();
    MaterialLibraryIndex(const MaterialLibraryIndex&)            = delete;
    MaterialLibraryIndex& operator=(const MaterialLibraryIndex&) = delete;
    void request_scan(const EditorController&);   // UI thread, O(1): on window open, focus, a save, and every 5 s
    bool poll();                                  // UI thread, O(1) unless a scan finished; true when entries() changed
    std::span<const LibraryEntry> entries() const noexcept;
    struct State;
private:
    std::shared_ptr<State> s_;
};
inline bool g_mutant_ecmat_drop_recipes = false;   // must-fail: recipes are not written
inline bool g_mutant_ecmat_allow_paths  = false;   // must-fail: entry names are not checked
inline bool g_mutant_ecmat_async_apply  = false;   // must-fail: apply leaves maps to later jobs (more than one undo entry)
}  // namespace echo::ui
