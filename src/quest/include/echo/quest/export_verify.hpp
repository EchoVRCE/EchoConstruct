#pragma once
// Quest export verification (QUEST_EXPORT_DESIGN §10.1, §9.3): the structure checks on a written headset pack, read
// from the pack and the user's Quest data alone. Nothing here writes the Quest data, links or copies stock files, or
// needs both on one drive. census_export, ledger_tsv and parse_ledger_tsv are declared in emit_quest.hpp.
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo/distribution/engine_mount.hpp>
#include <echo/quest/emit_quest.hpp>
#include <echo/quest/quest_content_pack.hpp>
#include <echo/quest/quest_source.hpp>
#include <echo/quest/row_source.hpp>

namespace echo::quest {

struct QuestMaterialLayouts;

inline constexpr std::string_view kScratchMarker = ".echoconstruct-scratch";   // a folder a test made and may delete
inline constexpr std::string_view kInsideQuestData = "QUEST.WRITE.INSIDE_QUEST_DATA";
inline constexpr u32              kMaxAddedParts = 7;

// Whether `path` is one of `roots` or under one. Compared canonical (junctions and ".." resolved) and, on Windows,
// case-insensitive, so another spelling of a protected folder still counts as inside it. Empty roots are ignored.
bool inside_any_root(const std::filesystem::path& path, std::span<const std::filesystem::path> roots);

// Writes `text` through a temporary file and a rename. Refuses kInsideQuestData when `path` is inside a root.
Status write_guarded(const std::filesystem::path& path, std::string_view text, std::span<const std::filesystem::path> protected_roots);

// A test's scratch folder: created and marked; an existing marked folder is emptied first, an unmarked one refused.
Result<std::filesystem::path> make_scratch_dir(const std::filesystem::path& dir);
// Deletes `dir` only when it holds kScratchMarker, clearing read-only files first.
Status remove_scratch_dir(const std::filesystem::path& dir);

// §9.3: every call that would create a hard link, symbolic link or junction in the sources under `roots`, as
// "<file>:<line>: <name>". Empty means clean.
std::vector<std::string> scan_for_link_calls(std::span<const std::filesystem::path> roots);

// The pack's manifest file, the stock manifest it replaces, and both decoded.
struct PackManifests {
    u64                   replaced{};          // the stock manifest id the pack's manifests folder names
    std::filesystem::path pack_android, stock_android;
    std::vector<u8>       pack_file;           // the pack's manifest file bytes, as written
    dist::Manifest        pack, stock;
};
// Folder-form Quest data only (rad15\android, its parent, or the folder above it).
Result<PackManifests> read_pack_manifests(const std::filesystem::path& quest_data, const std::filesystem::path& pack_dir);

// The Android keys the pack writes: its rows that the stock manifest lacks or that it repoints.
std::vector<AssetKey> written_quest_index(const PackManifests&);

// V1: Boot layout, stock frames and entries unchanged except `repointed` (Android keys), our rows inside our frames and
// our frames inside our parts, every part closed as EVR-Runtime wants it, no stock part shipped, at most kMaxAddedParts.
// One line per defect.
std::vector<std::string> verify_container(const PackManifests&, std::span<const AssetKey> repointed);
// V2: the overlay source opens and every row in the pack's own frames reads back at its listed size.
std::vector<std::string> verify_reopen(const std::filesystem::path& quest_data, const std::filesystem::path& pack_dir, const PackManifests&);
// V9: the rules table is clean and every entry renders with no placeholder left.
std::vector<std::string> verify_report(const ConversionReport&);

// One row of a source; nullopt when the source does not hold it.
using RowReader = std::function<std::optional<std::vector<u8>>(u64 type, u64 name)>;

// V3: the import direction takes our rows back to the PC rows they came from. Same rows must be the PC bytes; a
// Converted small-diff row's pc_small_diff inverse must be the PC bytes unless the inverse keeps the row; a Converted
// F6 row must go back through inverse_material. Rows of other families, and outputs the Quest stock holds (stand-ins),
// are listed in `unchecked` with the reason.
// Rows changed on purpose for Quest (kQuestCopyRule) must be the ones the report names: each goes back to the content the
// report gives, isn't the PC row, and holds no object the report calls hidden.
struct ReimportInput {
    std::span<const LedgerRow>  ledger;
    RowReader                   pc;        // Win10 rows: the PC map's own rows, then the PC stock
    RowReader                   ours;      // Android rows the pack writes, through the overlay source
    std::span<const AssetKey>   written;   // written_quest_index
    const QuestMaterialLayouts* layouts{}; // null: F6 rows are unchecked
    std::span<const std::pair<u64, u64>> level_names{};   // PC level -> the name its rows have in the package
    const ConversionReport*     report{};
};
struct ReimportResult {
    std::vector<std::string> defects, unchecked;
    std::size_t              checked{};
};
ReimportResult verify_reimport(const ReimportInput&);

// The package against the game: what ends a level's load and can be read from the files. Component systems by the names
// the game knows and with their tables, scripts the app has a library for, load lists, versions, picture sizes, and
// models, materials, shaders and screens that read and find what they need. One line per fault, starting with its file.
struct LoadInput {
    std::span<const AssetKey> written;          // Android keys the package writes
    RowReader                 read;             // an Android row, the package's before the stock's
    QuestPresence             has, in_stock;    // with the package, and the Quest game alone
    std::map<u64, u32>        stock_versions;   // stock_type_versions
    std::set<u64>             libraries;        // the scripts the pack brings a library for
    bool                      map_file{};       // a map file alone, before its pack is made
};
std::vector<std::string> verify_load(const LoadInput&);
// Every script of the pack that the Quest game lacks has its library in the pack: the row's own module, one Android loads.
std::vector<std::string> verify_libraries(const ContentPack&, const std::filesystem::path& unpacked, std::span<const AssetKey> written, const RowReader&,
                                          const QuestPresence& in_stock);
std::map<u64, u32>       stock_type_versions(const QuestSource&);   // by Android type, from the stock load lists

// A content pack opened and checked against the game alone: V1, V2, V10 and V11. The export and quest_export_verify both
// run it. What only the PC map can show, such as a changed name inside a package, is the tool's to find.
struct PackCheck {
    struct Finding {
        std::string              check;
        std::vector<std::string> defects;   // empty: clean
    };
    std::vector<Finding>               findings;   // of every check that ran
    ContentPack                        content;
    PackManifests                      manifests;
    std::vector<AssetKey>              written;    // written_quest_index
    std::shared_ptr<const QuestSource> stock;
    std::unique_ptr<RowSource>         rows;       // the pack over the stock; null when a file did not open, the last finding
};
// Unpacks `zip` into `folder`, which must not exist yet and is the caller's to delete. Adds to `ledger` the names its rows
// have in the pack. With `combat`, `stock` and `rows` hold the combat pack over the game; a pack in the place of a level
// without combat is refused, because it may not lean on that pack.
PackCheck check_pack_file(const std::filesystem::path& zip, const std::filesystem::path& folder, const std::filesystem::path& quest_data,
                          std::vector<LedgerRow>& ledger, const CombatLayer* combat = nullptr);
// The names a combat map may use besides the game's: `with_pack` is the game with the pack over it.
std::vector<u64> combat_pack_names(const QuestSource& with_pack, const CombatLayer&);

// V4: every 64-bit value in a row the pack writes that names a PC row (`pc_names`) must name a row the headset holds:
// the pack's manifest (which keeps every stock entry of the manifest it replaces) or another stock manifest. RAD's
// own Quest rows leave the CParticleEffectCR effect-name column (+32 in a record) dangling, so that column is skipped.
// A type whose own stock Quest rows name absent PC rows says nothing either, and is left out.
// Materials are verify_load's: the game reads only the picture names their shaders ask for.
std::vector<std::string> verify_references(const std::filesystem::path& quest_data, const std::filesystem::path& pack_dir,
                                           const PackManifests&, std::span<const u64> pc_names, std::span<const u64> combat_names = {});

// V7: two exports of one level (twice, or Both and Quest-only) wrote the same files with the same bytes.
std::vector<std::string> verify_determinism(const std::filesystem::path& pack_a, const std::filesystem::path& pack_b);

// V5's input: the pack's component-table rows in extract layout, <out>/0000000000000000/<Type>Android/0x<name>.bin,
// for `tools/quest_census.py --probe-output <out> --quest <Quest extract>`. Rows of types the swap table does not
// name, and GPU sidecars, are skipped. Writes through write_guarded; returns the number of rows written.
Result<std::size_t> dump_pack_tables(const std::filesystem::path& quest_data, const std::filesystem::path& pack_dir, const PackManifests&,
                                     const std::filesystem::path& out, std::span<const std::filesystem::path> protected_roots);

// The Quest map file (follow-up 3.7), read whole: manifest.json, the Android ADDS package (parts as stored) and the
// overrides it lists. Refuses QUEST.VERIFY.MAP when the file is not a zip, has no manifest.json, does not hold exactly
// one ADDS manifest, or that manifest does not decode as an Android manifest. Every other defect is V1's to report.
struct QuestMapContents {
    std::string                           manifest_json;
    std::vector<std::string>              members;      // every zip member, in archive order
    std::vector<u16>                      methods;      // each member's zip method, in the same order
    u64                                   package{};    // the ADDS package id (its manifest member's name)
    dist::ManifestVariant                 variant{};
    dist::Manifest                        adds;
    std::vector<std::vector<u8>>          parts;        // packages/<id>_<n> at n; empty when the file lacks it
    std::vector<std::pair<AssetKey, u64>> overrides;    // (Android type, stock name) -> alias, as listed
};
Result<QuestMapContents> read_quest_map_file(const std::filesystem::path& quest_kfclvl);

// What a Quest loader serves while the map is live: the stock plus the map's ADDS rows, each overridden (type, stock
// name) read from its alias. The executable reference model of the future loader's lookup. Single-threaded.
std::unique_ptr<RowSource>         map_file_source(std::shared_ptr<const QuestSource> stock, std::shared_ptr<const QuestMapContents> map);
Result<std::unique_ptr<RowSource>> open_map_file_source(const std::filesystem::path& stock_quest_data, const std::filesystem::path& quest_kfclvl);

// The "overrides" of a map file's manifest.json, PC or Quest: {"type": "<hex>", "name": "<hex>", "alias": "<hex>"} each.
std::optional<std::vector<std::pair<AssetKey, u64>>> parse_overrides(std::string_view manifest_json);

// The keys the map changes on the headset, sorted: its ADDS rows, an alias mapped back to its stock key through
// "overrides" (V6's quest_index).
std::vector<AssetKey> written_map_index(const QuestMapContents&);

// V1 on the file: the zip rules, format 2 with "platform": "android" last and no scripts, android members only, a Boot
// ADDS manifest whose frames sit inside its parts and rows inside their frames, every override alias an ADDS row and
// no override's stock name one.
std::vector<std::string> verify_map_container(const QuestMapContents&);
// The rows against manifest.json's own list: none missing, none too many, each with the listed size and content.
std::vector<std::string> verify_map_file_list(const RowSource& source, const QuestMapContents&);
// V2 on the file: every ADDS row reads back through `source` at its listed size, and each overridden stock key reads
// its alias's row.
std::vector<std::string> verify_map_reopen(const RowSource& source, const QuestMapContents&);
// V1H on the file: no ADDS row holds the PC level's hash (the level name without _lowspec) at any byte offset, and
// every self word (level_self_word_offsets) of the level's own rows holds the level's hash.
std::vector<std::string> verify_map_own_level(const RowSource& source, const QuestMapContents&);
// V4 on the file: a value in an ADDS row that names a PC row must name a stock or ADDS row.
std::vector<std::string> verify_map_references(const QuestSource& stock, const RowSource& source, const QuestMapContents&,
                                               std::span<const u64> pc_names, std::span<const u64> combat_names = {});
// V5's input from the file, as dump_pack_tables; an alias row is written under its stock name.
Result<std::size_t> dump_map_tables(const RowSource& source, const QuestMapContents&, const std::filesystem::path& out,
                                    std::span<const std::filesystem::path> protected_roots);
// V7 on the file: two exports of one level wrote the same map file bytes.
std::vector<std::string> verify_map_determinism(const std::filesystem::path& file_a, const std::filesystem::path& file_b);

}  // namespace echo::quest
