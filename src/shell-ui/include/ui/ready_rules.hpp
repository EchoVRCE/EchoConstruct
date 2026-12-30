#pragma once
// What isn't ready in a map, as sentences: the one list Play, Export, Check map and the status bar show (UX.md 8).
#include <span>
#include <string>
#include <vector>

#include <echo/document-model/validate.hpp>
#include <echo_contracts.hpp>

namespace echo::ui {

enum class ReadyFix : u8 { None, QuestFiles, ScriptTools, FinishLighting, Problem };
enum class ReadyLighting : u8 { Quiet, NotDone, Unfinished, Running };

struct ReadyProblem {
    std::string text;
    std::string fix_label;
    bool        blocking{};
    std::size_t row{};   // the caller's own index, handed back in ReadyItem::row
    bool        to_place{};   // something a new map still waits for: comes last, and is no problem
    bool        in_vain{};    // the map runs, but something its maker built does nothing in the game
};

struct ReadyFacts {
    bool pc{}, quest{};   // the ticked targets
    bool quest_files{};
    bool has_scripts{};
    bool pc_tools_missing{};
    ReadyLighting             lighting{};
    std::string               lighting_detail;       // "3 things changed since last time", "About 3 minutes left"
    bool                      lighting_by_itself{};  // Play and Export finish it first
    std::vector<ReadyProblem> problems;
};

struct ReadyItem {
    std::string text;
    std::string fix_label;
    ReadyFix    fix{};
    std::size_t row{};
    bool        stops_pc{}, stops_quest{};
    bool        to_place{};         // a to-do of a new map, drawn without a warning sign
    bool        in_vain{};
};

// Worst first.
std::vector<ReadyItem> ready_items(const ReadyFacts&);
// Nothing is wrong or unfinished: what is left is only to place, and the match runs without it (a mode's checklist blocks
// on what its match can't do without).
bool ready_as_it_is(std::span<const ReadyItem>);

// "Orange needs 1 more spawn point." In a mode whose teams share the spawn points, "The map needs ...".
std::string spawns_missing_text(const model::SpawnShortfall&, bool teams_apart);
u32         spawns_missing(const model::SpawnShortfall&);

struct LightingChanges {
    u32  objects{};
    bool lights{}, materials{}, layers{};
    bool operator==(const LightingChanges&) const = default;
};
// "3 objects and the lights changed since last time". A changed material shows as the objects that wear it, so it's
// named only when no object changed.
std::string lighting_changes_text(const LightingChanges&);

}  // namespace echo::ui
