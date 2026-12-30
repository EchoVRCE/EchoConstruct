#pragma once
// script_reach for a whole level: the project's graphs plus every game script its objects run, read from the game files.
#include <string>
#include <string_view>
#include <unordered_set>

#include <echo/assembler/script_reach.hpp>
#include <echo/assembler/stock_files.hpp>

namespace echo {

struct LevelScriptReach {
    ScriptReach reach;        // any_actor: a graph picks objects while the game runs, or a script cannot be read
    std::string stock_picks;  // not empty: a game script builds names, keeps lists or reads tags to pick objects

    // For a user that must not trust such a game script either.
    ScriptReach strict() &&;
};

// `map` is the name the graphs are attached under.
LevelScriptReach level_script_reach(const model::Document&, const script::GraphStore* graphs, const script::NodeCatalog* catalog,
                                    std::string_view map, const StockFileFetch* files);

// The objects a script may move, show, hide, spawn or swap, for the visibility build. Scripts and graphs without a node
// that does so are left out, so one that only reads objects names none. A game script that picks objects while it runs
// reaches those a script or component names; it cannot name an object the user added, and the level's own objects
// were hidden under the same script when the level shipped. any_actor: a project graph picks what it changes, or a
// script cannot be read.
ScriptReach objects_scripts_change(const model::Document&, const script::GraphStore* graphs, const script::NodeCatalog* catalog,
                                   std::string_view map, const StockFileFetch* files);

// What a changed stored value on `hosts` may move, show, hide, spawn or swap in a way the level never did: the hosts whose
// script does so or hands values on, what they name, and so on through the scripts of those. Empty: nothing.
// any_actor: such a script picks objects while it runs, or can't be read (`files` null, or the project's own script).
ScriptReach script_values_change(const model::Document&, const std::unordered_set<u64>& hosts, const StockFileFetch* files);

// The map's own attached scripts that can't change what is seen, by asset: every node of such a script only waits, counts,
// decides, plays a sound, shakes a controller, changes a light's brightness, writes to the log or sends an event. A node not known to be one of these
// counts as changing something.
std::unordered_set<u64> still_own_scripts(const model::Document&, const script::GraphStore* graphs, std::string_view map);
// The game's files, which also say of each script in `still` that it is one: the visibility build knows a script only by
// its file, and the map's own have none before the export.
StockFileFetch with_still_scripts(StockFileFetch files, std::unordered_set<u64> still);
bool           is_still_script(u64 asset, const StockFileFetch* files);

// The objects the map's own attached scripts name, still ones left out: such a script may move one that sits elsewhere.
// any_actor: one that moves or shows something picks it while the game runs.
ScriptReach own_scripts_reach(const model::Document&, const script::GraphStore* graphs, const script::NodeCatalog* catalog,
                              std::string_view map);
// with_still_scripts, whose files also tell the visibility build that reach.
StockFileFetch with_own_scripts(StockFileFetch files, std::unordered_set<u64> still, const ScriptReach& reach);
struct OwnScriptObjects {
    std::unordered_set<u64> objects;
    bool                    any{};
};
OwnScriptObjects own_script_objects(const StockFileFetch* files);

// Whether a module picks an object while it runs and may change it. True too when the module does not say what it does.
bool module_changes_any_object(std::span<const u8> module);

}  // namespace echo
