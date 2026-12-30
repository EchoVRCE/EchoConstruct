#pragma once
// W4-SHARE: the project's versions as the editor writes and restores them, and kits as files (.eckit).
//
// A share file never holds a game file. A kit's recipe names stock objects by key (they resolve against the
// importing user's own game data); the only bytes it carries are the user's own imported model files, each with its
// derived_from mark. An asset made from the game's files ships by reference only: listed by name, never as bytes.
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo/document-model/kit.hpp>
#include <echo/persistence/versions.hpp>
#include <ui/controller.hpp>
#include <ui/project_assets.hpp>

namespace echo::ui {

struct OwnPiece;

// ── Versions ────────────────────────────────────────────────────────────────────────────────────────
inline constexpr u64 kBackgroundVersionBytes = 20ull << 20;   // larger projects write their version on a worker

// "" when Save version is available, else why not.
std::string version_unavailable_reason(const EditorController&);

// The work as it stands, taken on the UI thread. `unsaved` holds the edits not yet saved (written through the
// autosave writer); without them the project file on disk is the work, and the version is a copy of it.
struct VersionCapture {
    std::filesystem::path                     project;
    std::string                               label;
    persist::VersionKind                      kind{persist::VersionKind::Manual};
    std::optional<EditorController::AutosaveJob> unsaved;
    std::filesystem::path                     staging;   // the unsaved files' name until they take the version's
    u64                                       bytes{};   // the project file's size, for the background choice
};
Result<VersionCapture> capture_version(EditorController&, std::string_view label, persist::VersionKind);
// Any thread. nullopt: an export version equal to the newest version, so none was kept.
Result<std::optional<persist::VersionInfo>> write_version(VersionCapture&);
// Keeps the work as "Before restore", then opens `version` as the project (unsaved until the next Save).
// Keeps the map file as it is on disk now, with everything beside it, as a version named `label`.
Status keep_as_version(const std::filesystem::path& project, std::string_view label);
Status restore_project_version(EditorController&, const std::filesystem::path& version);

// ── Share files ─────────────────────────────────────────────────────────────────────────────────────
inline constexpr u32              kShareFormat = 1;
inline constexpr std::string_view kShareExtension = ".eckit";

enum class ShareKind : u8 { Kit, Prefab };

struct ShareAsset {
    std::string  name;           // the import's name in the project that wrote it
    std::string  entry;          // its file inside the share file: "assets/<n>/<file name>"
    std::string  derived_from;   // "" = the user's own file; a marked asset is refused as bytes
    ImportOrigin origin;         // scale, up axis and stamp as imported; `file` is the source project's path
};

struct ShareFile {
    u32                      format{kShareFormat};
    std::string              build;    // the EchoConstruct build that wrote it
    ShareKind                kind{ShareKind::Kit};
    std::string              name;
    kits::Kit                kit;      // Kit: stock objects by key; kits::write_kit streams it into share.json
    std::string              recipe;   // Prefab: its prefabs.tsv rows
    std::vector<ShareAsset>  assets;
    std::vector<std::string> by_reference;   // assets the recipe uses that were not carried, by name, with why
    std::map<std::string, std::vector<u8>, std::less<>> files;   // entry -> bytes
};

// A relative path of plain names under assets/ (no "..", no drive, no backslash, no leading slash).
bool safe_share_entry(std::string_view entry);

// What every file a share file carries is checked against before the share file is written. stock_match is "" when
// the bytes are none of the game's files, else the game file they are; refused when the comparison cannot run.
// SEAM: when cdn-integ merges, a check over its IndexStockFacts (block level, so a file made from stock bytes is caught
// too, not only a whole copy) replaces extract_stock_check() inside share_guard(); writers and callers stay as they are.
class StockContentCheck {
public:
    virtual ~StockContentCheck() = default;
    virtual Result<std::string> stock_match(std::span<const u8> bytes) const = 0;
};
// Whole-file sha256 against every file of the same size in the stock extract: `corpus` (the main manifest's folder)
// and its sibling manifest folders, the layout dist::StockIndex reads. The extract is listed on the first match only.
std::shared_ptr<const StockContentCheck> extract_stock_check(std::filesystem::path corpus);

// What an export checks the user's imports against.
struct ShareGuard {
    std::vector<std::filesystem::path>       game_roots;   // an import whose file lies under one ships by reference
    std::shared_ptr<const StockContentCheck> stock;        // nullptr: no game files to compare with, so nothing is carried
};
// The session corpus and the editor's stock-derived kits as game roots, and the corpus's stock content check.
ShareGuard share_guard(const EditorController&);

// Stock content goes by reference only: a prefab carries no file, a kit is a kits::Kit (keys only), and every carried
// file passes `stock` (required when any is carried) and carries no derived_from mark. Reading refuses a kit file
// whose recipe does not parse as a kit.
Result<std::vector<u8>> write_share_file(const ShareFile&, const StockContentCheck* stock);
Result<ShareFile>       read_share_file(std::span<const u8>);

// The kit `key` (from `kits_dir`) and the imports named in `imports` (from `sources`). An import whose file lies under
// one of the guard's game roots is game data: it is listed by reference and never carried. An import whose bytes are
// a game file is refused (SHARE.STOCK_BYTES) and nothing is written.
Result<ShareFile> export_kit_file(const std::filesystem::path& kits_dir, const ImportSources& sources, std::string_view key,
                                  std::span<const std::string> imports, const ShareGuard&, const std::filesystem::path& out);
// The same from the editor's kits folder and the open project's imports.
Result<ShareFile> export_kit_file(const EditorController&, std::string_view key, std::span<const std::string> imports,
                                  const ShareGuard&, const std::filesystem::path& out);
// The prefab `key` as a share file. A prefab is a behaviour recipe: its rows name a stock starter graph by key and
// carry no file, so a prefab file holds no asset at all. The rows are read back before writing: a file that would
// lose a step, an argument or the starter graph it names is refused (SHARE.PREFAB_INCOMPLETE).
Result<ShareFile> export_prefab_file(std::string_view key, const std::filesystem::path& out);

// The selected objects as a new kit `<key>.tsv` in the editor's kits folder, listed on the Kits shelf. A kit names
// game objects by reference only, so the members are the selected objects the project's stock level holds (with
// what they need, through the kit closure); an object of the user's own is left out with an Info naming it.
struct SavedKit {
    std::string             key;
    std::vector<Diagnostic> notes;
};
Result<SavedKit> save_selection_as_kit(EditorController&, std::string_view title);

// What a kit can hold of a saved piece: its objects that the game's level has, as the game ships them. Refused when
// it has none.
struct PieceKit {
    kits::Kit                kit;
    std::size_t              objects{};
    std::vector<std::string> without;   // the user's own things that stay behind, in words: "2 scripts"
};
Result<PieceKit> piece_as_kit(const std::filesystem::path& corpus, const OwnPiece&);
Status           write_kit_file(const kits::Kit&, const std::filesystem::path& out);

struct ShareImported {
    ShareKind                kind{ShareKind::Kit};
    std::string              kit_key;      // Kit: the key it was installed under
    std::string              prefab_key;   // Prefab: the key it was installed under
    std::vector<std::string> imports;   // the names the carried assets were registered under
    std::vector<Diagnostic>  notes;     // Info: renamed imports, assets listed by reference
};
// The registration step alone: unpacks `share`'s assets to `<project dir>/imports/<name>/` and writes the project's
// import manifest as `existing` plus one record per asset, each under a free name ("door_2" when `existing` or the
// folder has "door"). Nothing that is on disk is replaced and nothing is written outside that folder.
Result<ShareImported> register_share_assets(const std::filesystem::path& project, const ImportSources& existing, const ShareFile&);
// Writes `kit` into `kits_dir` under its key, or under the next free one. Returns the key it got.
Result<std::string> install_kit(const std::filesystem::path& kits_dir, kits::Kit kit);
// Reads `file`, registers its assets as register_share_assets does, installs the recipe beside the editor's kits
// (renumbered when its key is taken) and reopens the project so the records are its own. Needs a saved project
// with nothing unsaved. A prefab file installs its rows beside the editor's prefabs (renumbered when its key is
// taken) and needs no project. A newer format is refused, naming the build that wrote it.
Result<ShareImported> import_share_file(EditorController&, const std::filesystem::path& file);

// Prefab rows (prefab_library.cpp). Every non-comment row of `key` in the loaded prefab files, "" when none.
std::string prefab_rows(std::string_view key);
// Validates `rows` as exactly one prefab, renames it to a free key, appends it to imported_prefabs.tsv beside
// prefabs.tsv and adds it to the loaded library. Returns the key it took.
Result<std::string> install_prefab_rows(std::string_view rows);

inline bool g_mutant_share_copy_only = false;          // --share-mutant copy-only: files unpacked, manifest untouched
inline bool g_mutant_share_no_stock_check = false;     // --share-mutant no-stock-check: carried bytes never compared
inline bool g_mutant_share_prefab_drops_ref = false;   // --share-mutant prefab-drops-ref: a prefab file loses its graph rows

}  // namespace echo::ui
