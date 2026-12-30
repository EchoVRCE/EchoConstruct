#pragma once
// A stock script's edits on Quest. They patch the PC module's bytes. A place moved in a script the Quest game has too is
// patched into that game's module by the export's script step (script_values_arm64.hpp); for any other value the Quest
// half rebuilds the script from its verified graph. All of it happens on the Quest half's own copy of the map.
#include <echo/quest/report.hpp>
#include <ui/map_builder.hpp>

#include <atomic>
#include <filesystem>
#include <functional>
#include <optional>
#include <stop_token>
#include <string>
#include <vector>

namespace echo::quest { struct QuestExportContext; }
namespace echo::script { class ScriptSoCache; }

namespace echo::ui {

// The NDK the environment names for the Quest scripts; empty: the editor's own Android tools, if they are installed.
std::filesystem::path android_ndk_root();

// True when the Quest half builds the map's scripts into the headset pack: quest::app_runs_map_scripts, and both script
// compilers are on this computer. Else it runs on the game's own scripts (leave_out_pc_only).
// Waits for the first search for the compiler: on the window's thread ask script_compiler_known() before it, and before
// pc_only_things() and pc_only_sentence().
bool quest_ships_map_scripts();

// False while the search still runs. Never waits; starts the first search.
bool script_compiler_known();
// For a job's worker: waits for the search. False when `cancel` came first.
bool wait_for_script_compiler(const std::atomic<bool>& cancel);
// Searches again, after the compiler was installed or on "Check again".
void recheck_script_compiler();

// True when the document holds an edit of a stock script that the Quest game's own module would run without.
bool has_script_edits(const model::Document&);

// Checking a rebuilt script against the game's own takes 5 to 30 seconds when no verdict is known for it.
struct ScriptChecks {
    std::stop_token stop;
    std::function<void(u64 asset, std::size_t at, std::size_t count)> on_check;   // before each such check: script `at` of `count`; count 0: done
};

// The map's stock scripts that the Quest game does not have and the export can rebuild from their graphs. Empty without
// both script compilers, and for a combat map: it can't be played on Quest with or without them.
std::vector<u64> rebuildable_missing_scripts(const model::Document&, const std::filesystem::path& corpus, const quest::QuestExportContext&,
                                             const std::filesystem::path& ndk_root, const ScriptChecks& = {});

struct QuestCopyTarget {
    std::string                map;             // the level's name in the report
    std::filesystem::path      ndk_root;        // empty: the editor's own Android tools
    std::optional<std::string> replace_level;   // the stock Quest level the map takes the place of
    std::atomic<bool>*         cancel = nullptr;
    const quest::QuestExportContext* game = nullptr;   // both games' stock files; null: every value goes through a graph
    ScriptChecks               checks;
    script::ScriptSoCache*     cache = nullptr;   // null: ScriptSoCache::shared()
};
using QuestCopyBuild = std::function<Result<BuiltMap>(const ExportSnapshot&, const ExportOptions&, const ScriptProvider&)>;

// Builds `copy` with each stock script's edited values left for the script step to patch, or moved into a graph that
// replaces the script there. An edit that can do neither, or whose graph does not build for the headset, is taken out of
// the copy, so Quest runs the game's own script, and gets its own QS.F4.EDIT_PC_ONLY line. The rebuildable missing scripts
// become graphs the same way; one that fails stays out, for report_missing_scripts to name. A stock script whose build ran
// out of time gets QS.F4.SCRIPT_TIMED_OUT instead; when one of the project's own did, there is no copy.
Result<BuiltMap> build_quest_copy(ExportSnapshot& copy, const ExportOptions&, const ScriptProvider&, const QuestCopyTarget&,
                                  const QuestCopyBuild&, quest::ConversionReport&);

}  // namespace echo::ui
