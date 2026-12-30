#pragma once
// What of a map's scripts can't go to Quest: all of them without Google's Android tools, with the tools those with a step
// the Quest game doesn't have. Said before the export and in its report, and taken out of the Quest half's copy of the map, so the level always loads (docs/QUEST_SCRIPTS.md).
#include <echo/document-model/document.hpp>
#include <echo/document-model/game_rules.hpp>
#include <echo/document-model/mode_spec.hpp>
#include <echo/quest/quest_preflight.hpp>
#include <echo/quest/report.hpp>

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace echo::script { class EventRegistry; class GraphStore; }

namespace echo::ui {

struct ExportSnapshot;

struct PcOnlyThing {
    enum class Kind : u8 { Rules, Script, Zone, Values, Steps, Buttons } kind{};
    std::string        name;     // as the user knows it; empty for Buttons
    u64                asset{};  // the script; a zone's nodeid
    std::vector<u64>   nodeids;  // the objects it is on
    std::optional<int> lead;     // Rules: "First to N" is played on Quest as a lead of N
    std::vector<quest::NeededStep> steps{};   // a script of a Quest map with scripts: it is left out only when the game lacks one
};

struct PcOnlySource {
    const model::Document&       doc;
    const script::GraphStore*    graphs{};
    const script::EventRegistry* events{};
    const model::mode::ModeSpec& mode;
    std::string_view             map;   // the name the map's scripts are keyed by
    const quest::QuestExportContext* game{};   // null: every own script is listed with its steps, for quest_preflight to judge
};
std::vector<PcOnlyThing> pc_only_things(const PcOnlySource&);

// "Your rules 'First to 15' work on PC only for now. On Quest the map runs without them."
std::string pc_only_sentence(const PcOnlyThing&);

// The rules as the Quest map plays them without the mode's script: a match without a time limit would have no end, so it
// gets the game's own limits back, and "First to N" ends at a lead of N.
model::rules::Edits quest_rules_without_script(model::rules::Edits, const std::vector<PcOnlyThing>&);

// Said before and after a combat map's Quest export.
inline constexpr const char* kCombatUnfinished = "Combat maps on Quest are not finished. The file is written, but only one combat map has run on a headset so far. "
                                                 "The PC version is not affected.";
// `gametype`: what the map is played as. A map with the game's combat rules, made from one of its combat levels or placed
// under one counts whatever it is played as.
bool is_combat_map(const model::Document&, std::string_view gametype, std::string_view level, std::string_view parent);

// Takes every such thing out of the Quest copy and reports each one. The copy then builds with the game's own scripts.
Status leave_out_pc_only(ExportSnapshot& copy, const std::string& level, std::string_view map, quest::ConversionReport&);

// The same for a Quest map with scripts: only the scripts with a step the game doesn't have, and the zones only they listen to.
Status leave_out_unknown_steps(ExportSnapshot& copy, const std::string& level, std::string_view map, const quest::QuestExportContext& game,
                               quest::ConversionReport&);

}  // namespace echo::ui
