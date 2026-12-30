#pragma once

// G3b: the stock balance files a level's rules come from, and the rows its map file ships for them.
//
// A level's CR15NetBalanceSettingsCR lists the CJsonResource hashes the rules scripts read. The
// engine finds a combat map's file by the name "<level>_map_settings", so a map
// exported under a new name ships that file as an ADD under its own name and re-points the list
// entry from the template's hash to it; without both, a clone silently runs on script defaults.
// Arena rules are "mp_arena_rules" for every arena, and the engine finds JsonConfig files only by the
// name they are registered under (D2c P0 F11), so edited arena rules ship as an ADD "<map>_arena_rules",
// registered by the map, plus a config redirect mp_arena_rules -> <map>_arena_rules that the loader
// applies only while this map is live (D2c section 11). A reopened map reads its own file back.

#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo/codecs/json_resource.hpp>
#include <echo/distribution/play.hpp>
#include <echo/document-model/carried.hpp>
#include <echo/document-model/game_rules.hpp>
#include <echo/foundation/keys.hpp>

namespace echo::ui {

class EditorController;
class NameTable;

inline constexpr std::string_view kBalanceListType = "CR15NetBalanceSettingsCRWin10";

struct StockRulesFile {
    model::rules::File   file{};
    std::string          name;   // "mpl_combat_dyson_map_settings", "mp_arena_rules"
    u64                  hash{};
    codecs::JsonResource resource;
};

struct StockRules {
    std::optional<StockRulesFile> map_settings;
    std::optional<StockRulesFile> arena;
    const StockRulesFile* file(model::rules::File f) const {
        const std::optional<StockRulesFile>& slot = f == model::rules::File::MapSettings ? map_settings : arena;
        return slot ? &*slot : nullptr;
    }
};

// How many times a balance list file's bytes hold `hash` as a little-endian u64.
std::size_t hash_occurrences(std::span<const u8> balance_list, u64 hash);

// The names the Document's CR15NetBalanceSettingsCR rows list, row by row in Document order. Empty
// when the level has none.
std::vector<u64> read_balance_list(const model::Document&);

// Re-points the one listed name `listed` to `replacement` in the Document's balance-settings rows.
// Refuses unless exactly one entry names `listed`.
Status relist_settings_file(model::Document&, u64 listed, u64 replacement);

// The editable files `level` lists, read and decoded from the corpus's CJsonResourceWin10 folder.
// When the list names mp_arena_rules, the level's own "<level>_arena_rules" is its arena file if the
// corpus holds one (a map reopened from its exported files), else mp_arena_rules.
// A listed mp_arena_rules the corpus lacks is left out (the game supplies it); a listed
// "<level>_map_settings" the corpus lacks refuses, as does a file that does not decode.
Result<StockRules> stock_rules(std::span<const u64> listed, const std::filesystem::path& corpus, std::string_view level);

// The body a map ships for `file`: the stock body with the edits written in.
Result<std::string> effective_body(const StockRulesFile&, const model::rules::Edits&);

struct RulesRow {
    u64             type{};
    u64             name{};
    std::vector<u8> bytes;
    dist::RowRole   role{};
    u64             replaces{};   // the file this row's file took over (list entry, registration), 0 when none
    u64             answers_for{};   // the JsonConfig key the loader answers with this row (config_redirects)
    bool            relisted{};      // the balance list's entry for `replaces` must name this row's file instead
};

// The name a map's own arena rules ship under: "<map>_arena_rules".
Result<keys::LevelDerivedKey> arena_rules_key(std::string_view map_name);

// The names a balance list file lists, in row order; nullopt when the bytes are not a balance list.
std::optional<std::vector<u64>> balance_list_names(std::span<const u8> balance_list);

// The JsonConfig names the game registers for a level whose parent is `parent`: the CJsonConfigCR
// rows of the global levels a multiplayer level loads under (r14_glb_global_root, _mp) and of the
// parent, read from the corpus.
Result<std::vector<u64>> stock_json_configs(const std::filesystem::path& corpus, std::string_view parent);

// Refuses each name the balance list lists that no CJsonConfigCR in `registered` names: the game
// fails the level's load on the first one it cannot find.
// Refuses each object holding more than one balance-settings row: every stock row has its own
// bundle owner (FROMSCRATCH K-1), and export_rules runs this first. The object is named as the Hierarchy
// names it (`names`), never by its id.
std::vector<Diagnostic> shared_balance_owners(const model::Document&, const NameTable& names);

std::vector<Diagnostic> unregistered_rules_files(std::span<const u64> listed, std::span<const u64> registered);

// The listed names nothing in `registered` registers whose file the game ships (it is in the corpus): the export
// registers each one on the map's own CJsonConfigCR rows and load list instead of refusing RULES.EXPORT.UNREGISTERED.
std::vector<u64> registrable_rules_files(std::span<const u64> listed, std::span<const u64> registered,
                                         const std::filesystem::path& corpus);

// Refuses a combat map (its balance list names "<source>_map_settings" for `map_name` or one of
// `sources`) that does not list, ship (an ADD row in `rows`) and register (`map_registered`, the
// map's own CJsonConfigCR names) "<map_name>_map_settings": the combat round script reads its round
// timers from the file named after the match level, and a miss reads 0. A stock level under its
// own name (`map_is_stock`) uses the file the game ships.
std::vector<Diagnostic> missing_level_settings(std::span<const u64> listed, std::span<const std::string_view> sources,
                                               std::string_view map_name, bool map_is_stock, std::span<const RulesRow> rows,
                                               std::span<const u64> map_registered);

// The rule rows a map named `map_name`, built from `level`, ships; refuses on any invalid value.
//   combat, new name:  ADD "<map>_map_settings" (the stock body when unedited), `relisted`: the
//                      export re-points the balance list's entry to it (relist_settings_file),
//                      registers it (codecs::register_json_config) and lists it
//   combat, own name:  a stock level: OVERRIDE of its key, only when something was edited;
//                      any other level: ADD of its own "<level>_map_settings" always, since only
//                      its map file carries it
//   arena:             OVERRIDE mp_arena_rules, only when its body differs from stock
// An `edited_texts` entry (the File Editor's saved text, by the file's hash; the arena's also by
// mp_arena_rules) replaces the stock text the values are written over, so an edited text alone
// differs from stock and ships.
// Edits in a file the level does not load cannot reach the game: with `skipped` they are left out and a Warning
// RULES.EXPORT.UNLISTED_SKIPPED per file says so; without it the export refuses RULES.EXPORT.UNLISTED.
struct EditedRulesText {
    u64              hash{};
    std::string_view body;
};
Result<std::vector<RulesRow>> export_rules(const model::Document&, const model::rules::Edits&, const std::filesystem::path& corpus,
                                           std::string_view level, std::string_view map_name, bool level_is_stock, const NameTable& names,
                                           std::span<const EditedRulesText> edited_texts = {},
                                           std::vector<Diagnostic>* skipped = nullptr);

// GM-P1: where a combat map's rules come from. Every "<level>_map_settings" the corpus holds is a source; picking one
// re-points the balance list's settings entry to it, and the export ships that body under the map's own name.
struct RulesSource {
    std::string level;   // "mpl_combat_dyson"
    std::string name;    // "mpl_combat_dyson_map_settings"
    u64         hash{};
};
// The corpus's map settings files, by level name; read once per corpus.
const std::vector<RulesSource>& rules_sources(const std::filesystem::path& corpus);

// Makes the map's combat rules come from `source_level`'s settings file, as one undo step with the rule edits: an edit
// whose path the new body holds is kept, any other is dropped only with `drop_lost`. Refuses MODE.RULES_SOURCE.FAMILY
// (not a combat mode), .UNKNOWN (no such source, or the level lists no settings file), .KIT (the listed file came
// with a kit's balance owner) and .EDIT_LOST (edits the new body cannot hold, naming them).
Status set_rules_source(EditorController&, std::string_view source_level, bool drop_lost);

// A settings file has a section per objective ("payload", "capture_point"). When the one a map lists has none for the
// objective the map plays, its clocks are made for another match, so the file of the level the objective's piece comes
// from takes its place, with the rule edits it holds. An Info says so; a no-op otherwise. `join`: apply_grouped's key.
Status take_objective_rules(EditorController&, const std::string& label, CommandId join);

// VAL.SPAWN.PRIMARY's heal on an arena map with spawn points but no primary one: the lowest Blue spawn point (else the
// lowest team one, else the first) becomes the primary, as one undo step, with a VAL.SPAWN.PRIMARY_DEFAULTED Info
// naming it. Its Primary flag is ticked, so it keeps its team id; without a flags field it takes the primary's id.
// A no-op on other maps and on an arena map that has a primary (controller_spawn_ids.cpp).
Status default_primary_spawn(EditorController&);

// One rule as the Rules panel, the Gamemode page's Match flow and the gamemode read list it: a "spawn_timers|*" field
// expands to one row per key its body holds, labelled from the key.
struct RuleRow {
    const model::rules::Field* field{};
    std::string                path;
    std::string                label;
    double                     number{};
    std::optional<double>      stock;   // the game's value; nullopt when the stock body lacks the path
    bool                       edited{};
};
// The rows of `stock`'s fields in table order (groups stay together), over the body with `edits` written in.
Result<std::vector<RuleRow>> rule_rows(const StockRulesFile& stock, const model::rules::Edits& edits);
// One sentence of the round flow the values make ("Rounds of 600 s after a 15 s wait ..."); empty when none apply.
// `clock_decides`: see clock_decides_round (map_templates.hpp).
std::string flow_sentence(model::rules::File, std::span<const RuleRow>, bool clock_decides = false);

namespace detail {
// Must-fail plants: SkipRelist moves the edits but leaves the balance list on the old source; KeepStarFilter drops
// wildcard fields instead of expanding them; SourceNotSaved reopens a saved project on the level's own settings file.
void plant_skip_relist_for_test(bool on);
void plant_keep_star_filter_for_test(bool on);
void plant_source_not_saved_for_test(bool on);
// ERRFIX-7 plant: registrable_rules_files finds none.
void plant_refuse_registrable_for_test(bool on);
void plant_refuse_unlisted_for_test(bool on);   // export refuses RULES.EXPORT.UNLISTED even when given `skipped`
void plant_shared_owner_hex_for_test(bool on);   // RULES.EXPORT.SHARED_OWNER names the object by its hex id again
void forget_rules_source_for_test(EditorController&);   // called by open_project; a no-op unless planted
}  // namespace detail

}  // namespace echo::ui
