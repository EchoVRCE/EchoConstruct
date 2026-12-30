#pragma once
// The Stock Scripts panel's model (SCRIPTING_V1_REVIEW §5.6). Each stock script the level runs is a
// sealed component: the game's compiled DLL, carried unchanged (re-keyed only at verified
// immediates). The author sees what it does, switches it off for the map or replaces it with an
// authored graph, and is told plainly that its logic is not yet editable as a graph unless its
// runtime lift was proven to recompile to a script that works the same.

#include <echo/foundation/hex_key.hpp>
#include <echo/foundation/keys.hpp>
#include <echo/persistence/stock_scripts.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <ui/stock_lift_service.hpp>

#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace echo::ui {

// What the census and the lift know about one stock script (data/scripts/stock_scripts.tsv).
class EditorController;

struct StockScriptFacts {
    std::string              tier;           // core | weak_gl | presentation | unlifted
    u32                      nodes{};
    double                   values_per_row{};
    std::vector<std::string> functions;      // display names from the lift
    std::string              first_refusal;  // "CODE: sentence", empty when the lift recorded none
};

struct StockScriptCatalog {
    std::unordered_map<u64, StockScriptFacts> facts;
    std::unordered_map<u64, std::string>      roles;    // stock_script_roles.tsv
    // imported/import_status.tsv (mod_load --import-all): a script the importer rebuilds has
    // imported/<asset>.graph; one it refuses, the reason. Not an editability decision: only a
    // recompile-verified runtime lift (stock_lift_service) makes a script editable.
    std::unordered_set<u64>                   importable;
    std::unordered_map<u64, std::string>      import_refused;
    std::filesystem::path                     imported_dir;

    // Reads the tables in `dir`. The import status may be absent; the facts
    // table may not.
    static Result<StockScriptCatalog> load(const std::filesystem::path& dir);
};

// Where the tables are: <exe>/script/scripts, else data/scripts in a source tree above the working
// directory. nullopt when neither exists.
std::optional<std::filesystem::path> find_stock_script_data();

// The tables from find_stock_script_data, read once. nullptr when they cannot be found or read.
const StockScriptCatalog* shared_stock_script_catalog();
inline bool is_game_script(u64 asset) {
    const StockScriptCatalog* catalog = shared_stock_script_catalog();
    return catalog != nullptr && catalog->facts.contains(asset);
}

enum class ScriptCategory : u8 { GamemodeLogic, GameStateReads, Presentation, NoRecoveredClasses, NotInCensus };
std::string_view category_label(ScriptCategory);
// The census tier of `asset` as a category; NotInCensus when stock_scripts.tsv has no row for it.
ScriptCategory script_category(const StockScriptCatalog&, u64 asset);

struct StockScriptEntry {
    u64                            asset{};
    std::string                    role;       // empty when the census names none
    ScriptCategory                 category{ScriptCategory::NotInCensus};
    u32                            nodes{};
    double                         values_per_row{};
    std::vector<std::string>       functions;
    std::vector<persist::ScriptRow> rows;       // on and switched off
    std::size_t                    rows_on{};
    bool                           editable_as_graph{};
    std::string                    not_editable;   // why not, when not
    bool                           openable{};     // "Open as graph" is offered
    std::string                    not_openable;   // why not, when not offered
    // The runtime lift from the game install: set when it finished; `lifting` while it runs.
    std::string                    title;      // script_list_titles: unique among the model's scripts
    std::shared_ptr<const script::StockLift> lifted;
    bool                           lifting{};

    bool on() const noexcept { return rows_on != 0; }
};

struct StockScriptsModel {
    std::vector<StockScriptEntry> scripts;    // gamemode logic first, then by category, larger first
    std::size_t                   running{};  // scripts with a row on the level
    std::size_t                   editable{}; // of those, the ones with a recompile-verified lift

    // "N of M stock scripts on this level are editable as graphs"
    std::string count_line() const;
};

// Every script the level's CScriptCR rows name (or kept switched off) other than `authored`, the
// assets this map's own graphs build to. `lifts` are the finished runtime lifts: a complete one makes
// its script editable and openable; a refused one gives the reason. A script with no entry there is
// shown as still lifting.
StockScriptsModel stock_scripts_model(const model::Document&, const StockScriptCatalog&, std::span<const u64> authored = {},
                                      const StockLifts* lifts = nullptr);

// For a gamemode-logic script: what the map stops running when it is switched off. Empty otherwise.
std::string switch_off_warning(const StockScriptEntry&);

// "Open as graph": the imported graph of `asset` joins the level's graphs as `graph`, and each object
// running the script runs the graph instead in the same slot with the same per-row values, as ONE
// undo entry (persist::author_edit_stock_as_graph). Refuses a script the importer did not import.
Result<persist::AuthoredCommand> open_stock_as_graph(const model::Document&, const StockScriptCatalog&,
                                                     std::shared_ptr<script::GraphStore>, u64 asset,
                                                     std::string_view map, std::string_view graph);

// The same for a graph lifted at runtime: `text` is the StockLift's graph.
Result<persist::AuthoredCommand> open_stock_graph_text(const model::Document&, std::shared_ptr<script::GraphStore>, u64 asset,
                                                       std::string_view map, std::string_view graph, std::string_view text);

// Stock script `asset` opened as a graph on `map`: the graph is stored under the key's local name, stock_<16 hex>
// (stock_graph_asset reads it back), and its script asset is the key's hash.
inline Result<keys::MapScopedKey> stock_graph_key(std::string_view map, u64 asset) {
    return keys::map_scoped(map, "stock_", foundation::HexKey(asset, foundation::kHex16));
}

// open_stock_graph_text with the graph stored under stock_graph_key(map, asset).
inline Result<persist::AuthoredCommand> open_stock_graph_text(const model::Document& doc, std::shared_ptr<script::GraphStore> store,
                                                              u64 asset, std::string_view map, std::string_view text) {
    const Result<keys::MapScopedKey> key = stock_graph_key(map, asset);
    if (!key.has_value()) return std::vector<Diagnostic>(key.diagnostics().begin(), key.diagnostics().end());
    const std::string_view graph = std::string_view(key.value().name).substr(map.size() + 1);
    return open_stock_graph_text(doc, std::move(store), asset, map, graph, text);
}

// Switches `asset` off and attaches `graph` (built under map_scoped(map, graph)) to the object that
// ran it, as ONE undo entry.
Result<persist::AuthoredCommand> replace_stock_script(const model::Document&, u64 asset, std::string_view map,
                                                      std::string_view graph);

// The one naming of scripts in user-facing text (GUI and MCP alike). Machine fields keep the raw ids.
std::string friendly_label(std::string_view raw_name);   // "enter_fade_in_time" -> "Enter fade in time"
// "bannertopgroup" -> "banner top group", in small letters; empty when it isn't made of the words the editor knows.
std::string known_words_apart(std::string_view run);
// The role ("Arena round rules"), else the script's own name, else the object that runs it: "Script on Spawn orb 2"
// (its census category in place of "Script" when known), with " (2)" etc. when that object runs several such scripts.
// Never hex: the asset id belongs in tooltips.
std::string script_display_name(const model::Document&, ActorId host, Symbol64 instance);
// A script named by asset alone, on a level: by the first object that runs it.
std::string script_display_name(const model::Document&, u64 asset);
// With no level to find its object: the role, the name, else its category with its unnamed number
// ("<category> (unnamed <kind> #n)"), else shown_symbol(asset) alone for a script outside the census.
std::string script_display_name(u64 asset);
// `asset` as `host` runs it; the first object that runs it when `host` does not.
std::string script_name_on(const model::Document&, ActorId host, u64 asset);
// For an edit that touches `asset` level-wide: its one object's title, else "Gamemode logic script on 3 objects".
std::string script_asset_label(const model::Document&, u64 asset);
// One title per script of the level, on or switched off, all different: an alike pair is told apart by its object,
// then by "(2 of 3)" in asset-id order over the whole level, so one title names one script in every list. Never hex.
std::unordered_map<u64, std::string> level_script_titles(const model::Document&);
// level_script_titles for `assets`, in their order; an asset not on the level gets script_display_name(asset).
std::vector<std::string> script_list_titles(const model::Document&, std::span<const u64> assets);
// The same title for a per-frame caller: rebuilt only when the document, an edit, a label or the object names move.
std::string script_level_title(const EditorController&, u64 asset);
// Must-fail plant: lists use the titles made with no level, as before SCRPARAM #6.
void plant_doc_free_list_titles_for_test(bool on);
// Must-fail plant: alike titles are left without their "(k of n)".
void plant_unnumbered_alike_titles_for_test(bool on);
// Must-fail plant: a script with no name is titled by its short asset id again.
void plant_hex_script_title_for_test(bool on);
// A stock script opened as a graph is stored as stock_<16 hex>; nullopt for any other graph name.
std::optional<u64> stock_graph_asset(std::string_view graph);
// The user's graph name as written, else (stock_<id>) the script's display name.
std::string graph_display_name(std::string_view graph);
// The same on a level: a stock graph named as the object that runs its script.
std::string graph_display_name(const model::Document&, std::string_view graph);
// `text` with every stock_<16 hex> graph name and every "script <16 hex>" replaced by the display name.
std::string name_scripts_in(std::string text);

namespace detail {
// A12 must-fail arm (preflight_tests --mutant raw-script-id): names stay raw ids.
inline bool g_raw_script_ids = false;
}  // namespace detail

}  // namespace echo::ui
