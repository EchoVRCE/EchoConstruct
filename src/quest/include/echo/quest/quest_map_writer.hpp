#pragma once
// The Quest map file: a package of its own, never a dual one. Its level is
// <map>_lowspec, written to <out_dir>/quest/<map>_lowspec/<map>_lowspec.quest.kfclvl by the one map writer over the
// Quest stock and the Android package layout.
#include <deque>
#include <filesystem>
#include <map>
#include <optional>
#include <span>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <echo/distribution/map_stock.hpp>
#include <echo/quest/emit_quest.hpp>
#include <echo/quest/report.hpp>

namespace echo::quest {

// The level the Quest client loads for a requested one: CR15Game::LoadLevelName appends "_lowspec" to every name.
// nEVR's combat.levelname (on by default on the combat and q15t APKs) keeps r14_glb_global_mp plain there.
enum class QuestApk : u8 { Standard, CombatOrQ15t };
inline constexpr std::string_view kQuestLevelSuffix = "_lowspec";
std::string quest_load_name(std::string_view requested, QuestApk);
u64         quest_load_hash(u64 requested_hash, QuestApk) noexcept;   // rad_hash continuation: CSymbol64::Append
// The name rule a written Quest map obeys on some APK: ends in _lowspec, or is r14_glb_global_mp.
bool is_quest_load_name(std::string_view level) noexcept;
// <quest level>.quest.kfclvl: the suffix every PC loader and PC maps index refuses by name.
std::string quest_map_file_name(std::string_view quest_level);

// The level-name words inside a level's own rows (LOWSPEC_HASH_CHECK, 16 stock _lowspec twins): CGameLevelResource +0x68;
// CComponentSpaceResource +0x00 and each (system, level) entry's level word; the load-list (carchiveresource) entries
// that name the level; COccluderMeshCR mesh_resource fields that name it. The twins hold the _lowspec hash in every one
// and the plain hash nowhere. Parents and other levels' hashes are not self words. One table for both writers and V1H.
struct LevelSelfWordType {
    u64 android_type;
    u64 win10_type;
};
std::span<const LevelSelfWordType> level_self_word_types() noexcept;
// Byte offsets of the self words in `bytes`, a row of `android_type` named `level_hash`: the fixed fields, and the
// load-list entries and occluder meshes whose value is `level_hash`. Empty for another type; nullopt when it does not decode.
std::optional<std::vector<std::size_t>> level_self_word_offsets(u64 android_type, std::span<const u8> bytes, u64 level_hash);
// `bytes` with every self word set to `to`; nullopt when the row does not decode.
std::optional<std::vector<u8>> rename_level_row(u64 android_type, std::span<const u8> bytes, u64 from, u64 to);
// Whether the little-endian u64 `word` occurs at any byte offset of `bytes`.
bool holds_word(std::span<const u8> bytes, u64 word);
// Whether a row may hold the plain name of PC level `pc_level`: the headset appends _lowspec to the name when it loads
// the level. The stock Quest rows that do are region tables, scripts, material effects, and a level's reference to its
// parent; a level's rows never hold their own plain name.
bool may_name_pc_level(u64 android_type, u64 row_name, u64 pc_level) noexcept;

// One level of an export and the name the headset loads it by. Every row named after the level takes that name.
struct LevelRename {
    std::string pc_name, quest_name;
    u64         pc{}, quest{};
};
// `main` (nothing when it keeps its name), then each family copy: every level name whose own package holds its level row.
std::vector<LevelRename> level_renames(std::optional<LevelRename> main, std::span<const QuestEmitOutput> levels,
                                       std::span<const std::string> level_names, QuestApk);
const LevelRename* find_rename(std::span<const LevelRename>, u64 pc_level) noexcept;
// The ledger of the whole map file: every level's rows with the names the file writes them under, one row per PC key.
// A row one level writes and another leaves out is written.
std::vector<LedgerRow> map_ledger(std::span<const QuestEmitOutput> levels, std::span<const std::string> level_names,
                                  const std::string& map_name, QuestApk);

// The Quest stock as the map writer sees it: presence, Quest bytes (sha256, memoized per key) and the Quest roster.
// session_held is always false: Quest's session-held lists are not mapped.
class QuestMapStock final : public dist::MapStock {
public:
    // `name_of` names a row the stock cannot read (the report's row names); without it the row is "an unnamed <Type>".
    explicit QuestMapStock(const QuestExportContext&, std::function<std::string(u64)> name_of = {});
    bool contains(u64 type, u64 name) const noexcept override;
    Result<bool> same_bytes(u64 type, u64 name, std::span<const u8> bytes) const override;
    bool session_held(u64 type, u64 name) const noexcept override;
    std::optional<dist::StockLevelInfo> level(std::string_view name) const override;
    std::optional<u64> stock_parent(u64 level_hash) const noexcept override;

    // The Quest level that loads for PC level `pc_name` (quest_load_name); nothing when the Quest data does not ship
    // it. Parents and clone sources map through this (follow-up 3.5).
    std::optional<std::string> quest_level_name(std::string_view pc_name, QuestApk) const;

    struct Counterpart {
        std::string quest_level, pc_level;
    };
    // The Quest level standing in for PC level `pc_name` when Quest does not ship that level's own twin: of the levels
    // Quest ships that share at least the first two name parts (the family), the one sharing the most, its base level
    // first (mpl_lobby_b_combat -> mpl_lobby_b), then the shortest name. Nothing when Quest ships no level of the family.
    std::optional<Counterpart> quest_counterpart(std::string_view pc_name, QuestApk) const;

private:
    const QuestExportContext&                         ctx_;
    std::function<std::string(u64)>                   name_of_;
    std::unordered_map<u64, u64>                      parent_of_;   // Quest level hash -> its parent's hash (0: root)
    std::map<std::string, std::string, std::less<>>   pc_twin_;     // Quest level name -> its PC level name
    mutable std::map<std::pair<u64, u64>, std::string> stock_sha_;  // single-threaded: one writer call owns the stock
};
const dist::MapPlatformOps& android_map_platform();
// The same, naming a row too large for a part (QUEST.MAP.TOO_LARGE) through `name_of`.
dist::MapPlatformOps android_map_platform(std::function<std::string(u64)> name_of);

// A row as the Quest report names it: its type and, when `name_of` knows the hash, its name; never the hash itself.
std::string quest_row_name(u64 android_type, u64 name, const std::function<std::string(u64)>& name_of);

struct QuestMapRequest {
    std::filesystem::path out_file;                            // <out_dir>/quest/<map>_lowspec/<map>_lowspec.quest.kfclvl
    dist::MapFile         map;                                 // as PC: name, gametypes, parent, author, version, thumbnail,
                                                               // submode, config_redirects, clone_source, force_replace_stock;
                                                               // the writer renames the level and parent to quest_load_name
    std::span<const QuestEmitOutput>       levels;             // one, or a host family; rows de-duplicated as in the pack
    std::span<const std::filesystem::path> forbidden_roots;    // the install and the Quest data: INSIDE_QUEST_DATA
    std::span<const std::filesystem::path> pc_maps_roots;      // every PC maps folder the editor knows: INSIDE_PC_MAPS
    const QuestExportContext*              context = nullptr;  // the Quest stock and roster the map is written against
    QuestApk                               apk = QuestApk::Standard;
    std::span<const std::string>           level_names;        // the PC name of each of `levels` (the main one's may be the
                                                               // Quest level it replaces); required for a family
    std::function<std::string(u64)>        name_of;            // the report's row names; "" for a hash it cannot name
};
// The rows named after the map's level or a family copy (the level root and its level-named rows) are re-keyed to the
// name the headset loads, and the level's own name inside them with it. Refuses with QUEST.MAP.{NAME, TOO_LARGE, NO_PARENT, KEY_CONFLICT, WRITE}, QUEST.WRITE.INSIDE_QUEST_DATA,
// QUEST.WRITE.INSIDE_PC_MAPS, or any code build_map_file returns. A PC map's engine limits are not written; success
// reports QS.F15.ENGINE_LIMITS_OMITTED as an entry, not a diagnostic.
Status write_quest_map(const QuestMapRequest&, ConversionReport&);

// write_quest_map's names and rows, shared with the Quest .nevrmap (CDN E4): `map` is the request's map with the level,
// parent and clone source renamed to what the headset loads, and every level's rows once in packing order. Each
// level's own rows are re-keyed and rewritten into `renamed_rows`, which must outlive `map`. A parent or clone source Quest
// does not ship is replaced by its quest_counterpart (QS.F15.LEVEL_COUNTERPART); a clone source with none is left out
// (QS.F15.CLONE_SOURCE_PC_ONLY) and a parent with none loads under the global level. Those entries go to `notes` when
// given. Refuses QUEST.MAP.{NAME, NO_PARENT (not even the global level ships), KEY_CONFLICT, WRITE, PC_LEVEL_HASH}.
Status gather_quest_map(const QuestMapRequest&, const QuestMapStock&, dist::MapFile& map, std::deque<std::vector<u8>>& renamed_rows,
                        std::vector<ConversionEntry>* notes = nullptr);

// write_quest_map's step after gathering: each JsonConfig redirect of `quest` whose alias row the Quest map does not ship
// is dropped (the headset then loads the game's own file for that key), with a QS.F15.RULES_PC_ONLY entry naming the
// rules file by its own file name. `pc` is the PC map the redirects and rows came from. Never refuses for the redirect.
Status drop_unshipped_redirects(const dist::MapFile& pc, dist::MapFile& quest, ConversionReport&);

}  // namespace echo::quest
