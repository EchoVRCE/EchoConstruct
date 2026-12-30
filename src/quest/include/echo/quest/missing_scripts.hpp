#pragma once
// The PC game's scripts that the Quest game does not have: what a map loses without them, for the "Before export" list
// and the conversion report.
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::quest {

struct QuestExportContext;
class ConversionReport;

inline constexpr std::string_view kCombatUnfinished = "Combat maps on Quest are not finished";
inline constexpr std::string_view kCombatUnfinishedWhy = "only one combat map has run on a headset so far; the PC version is not affected";

// The scripts of `assets` that the PC game has and the Quest game does not. The project's own scripts are not among them.
std::vector<u64> scripts_missing_on_quest(std::span<const u64> assets, const QuestExportContext&);

// True for a map that runs the game's combat match rules.
bool is_combat_map(std::span<const u64> script_assets);

struct ScriptLoss {
    std::string what;    // "Doors and moving parts that stay still: 2"
    std::string names;   // "launch catapult, spawn room barrier"
};
// One line per effect, the ones a player notices first.
std::vector<ScriptLoss> script_losses(std::span<const u64> missing);
// True for a script script_losses names by what it does.
bool             is_known_missing_script(u64 asset);
// The scripts a ScriptLoss::names word stands for: two maps can have one each.
std::vector<u64> missing_scripts_called(std::string_view name);

// Adds the map's losses to the report, with the combat line when the map is a combat map: by its scripts, or as `combat_map` says.
Status report_missing_scripts(std::span<const u64> script_assets, const QuestExportContext&, const std::string& level, ConversionReport&,
                              bool combat_map = false);

}  // namespace echo::quest
