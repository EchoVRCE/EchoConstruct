#pragma once
// The Quest .nevrmap (CDN_DESIGN 10.4 E4): the Quest package of a CDN map, beside the PC one and written by the same
// E1 writer, its level <id>_lowspec. Every Android row the Quest export wrote goes through the ledger row it came from:
// - the map's own row ships, converted or the same;
// - a Duplicate asset row (an E5 derived_from mark) becomes a recipe over the player's own Quest copy of the stock
//   asset, or a stand-in made from no game bytes (NEVRMAP.QUEST_STANDIN, listed in standins[]);
// - a PC stock row ships nothing: the Quest stock serves its output, or it is refused (NEVRMAP.QUEST_STOCK_DERIVED),
//   or, when the caller marks it optional, left out with a Warning.
// - a script row (Android StreamingScript) the Quest list names is referenced when its bytes are the game's, else
//   refused (NEVRMAP.SCRIPT_OVERRIDE); a copy of a listed script under a new name is refused (NEVRMAP.STOCK_BYTES).
// The E1 writer then checks every shipped byte against both the Quest and the PC stock lists.
#include <deque>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo/distribution/nevrmap_writer.hpp>
#include <echo/distribution/stock_index.hpp>
#include <echo/quest/emit_quest.hpp>
#include <echo/quest/platform_corpus.hpp>
#include <echo/quest/quest_map_writer.hpp>
#include <echo/quest/texture_quest_format.hpp>

namespace echo::quest {

inline constexpr std::string_view kFindingQuestStandin      = "NEVRMAP.QUEST_STANDIN";         // Warning
inline constexpr std::string_view kFindingQuestStockDerived = "NEVRMAP.QUEST_STOCK_DERIVED";   // Blocking
inline constexpr std::string_view kFindingQuestStockDropped = "NEVRMAP.QUEST_STOCK_DROPPED";   // Warning
inline constexpr std::string_view kFindingQuestReferenced   = "NEVRMAP.QUEST_REFERENCED";      // Info
inline constexpr std::string_view kFindingQuestLedger       = "NEVRMAP.QUEST_LEDGER";          // Blocking: an unexplained row

struct QuestNevrmapSources {
    const nevrmap::StockFacts&            quest_stock;     // Android keys: the Quest install (E0's Quest list)
    const nevrmap::StockFacts&            pc_stock;        // Win10 keys: the PC install (E0's PC list)
    std::span<const nevrmap::StockMark>   derived_marks;   // the PC export's marks (Win10 keys), never the Document
    std::function<bool(const LedgerRow&)> optional_row;    // empty: no PC stock row is optional
    std::span<const dist::StockScript>    quest_scripts;   // quest_stock_scripts(); empty: script rows route by ledger alone
    // The parent of a level the Quest game ships (QuestMapStock::stock_parent). A list of the game's files names no
    // levels, so without this quest_stock knows none and every map is refused NEVRMAP.PARENT. Empty: quest_stock answers.
    std::function<std::optional<u64>(u64)> quest_parent;
};

inline constexpr std::string_view kQuestStockScriptsEmpty = "QUEST.STOCK_SCRIPTS_EMPTY";   // Blocking

// The Android StreamingScript type (StreamingScriptAndroid): a Quest script's row, named by the script's asset hash.
u64 quest_stock_script_type();
// The Quest game's own scripts as hashes only, ECSH2's Quest scripts section (CDN_DESIGN 10.3 E0 Rev 2, 10.4 E4):
// every StreamingScript row of the user's Quest data with the sha256 of its decompressed bytes, ascending, one per
// hash. Rows under nevrmap::kStockBytesMinSize are left out, as E0 leaves them out of the PC list. Reads only.
// Refused QUEST.STOCK_SCRIPTS_EMPTY rather than empty: real Quest data always has scripts.
Result<std::vector<dist::StockScript>> quest_stock_scripts(const PlatformCorpus& corpus);

// The Quest export as the package sees it. `map.name` is the CDN id, `map.parent` the Quest level it loads under, and
// `map.resources` the Android rows with the own level's rows already keyed and rewritten under `quest_level`.
struct QuestNevrmapRows {
    dist::MapFile                           map;
    std::vector<std::span<const LedgerRow>> ledgers;   // one per level; they name the own level by `pc_level`
    u64                                     pc_level{}, quest_level{};
    // A parent or clone source Quest does not ship and what stood in for it (QS.F15.*). The package has no Quest
    // report, so these become findings and result notes, never a silent swap.
    std::vector<ConversionEntry> level_notes;
};

struct QuestNevrmapRequest {
    dist::MapFile                    map;      // the PC map's metadata; name = the CDN id
    std::span<const QuestEmitOutput> levels;   // one, or a host family
    const QuestExportContext*        context = nullptr;
    QuestApk                         apk = QuestApk::Standard;
};
// The rows write_quest_map would write, through the same gather_quest_map. `renamed_rows` must outlive `out`, and so
// must the request's levels.
Status quest_nevrmap_rows(const QuestNevrmapRequest&, QuestNevrmapRows& out, std::deque<std::vector<u8>>& renamed_rows);

struct QuestNevrmapResult {
    std::filesystem::path                file;       // <out_dir>/<id>.android-arm64.nevrmap
    std::vector<nevrmap::NevrmapFinding> notes;      // every stand-in level, stand-in, dropped row and reference, for the Publish page
    std::vector<u64>                     standins;   // the stood-in asset names, sorted, as the index lists them
};

// Every finding, E4's and the E1 writer's, without writing anything.
std::vector<nevrmap::NevrmapFinding> quest_nevrmap_findings(const QuestNevrmapRows&, const QuestNevrmapSources&);
// `options` as for the PC package (the same source_sha256); its platform, marks and stand-ins are set here.
Result<QuestNevrmapResult> write_quest_nevrmap(const QuestNevrmapRows&, const QuestNevrmapSources&, nevrmap::NevrmapOptions options,
                                               const std::filesystem::path& scratch_dir, const std::filesystem::path& out_dir);

// The texture stand-in: 4x4 magenta BGRA8, fully resident, made from no game bytes. Built once.
const Result<QuestTextureFiles>& quest_standin_texture();

}  // namespace echo::quest
