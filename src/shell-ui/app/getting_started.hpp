#pragma once
// The Getting started checklist: the order of work (setup, map, save, place, mode, light, fix, Play, Export), each
// step ticked from state the editor already keeps, each with one button.
#include <string>
#include <string_view>
#include <vector>

#include "shell.hpp"

namespace echo::shell {

// MakeMove and the "try it" steps after it are optional and drawn after PlaceSomething; appended so no value shifts.
enum class StartStep : u8 {
    GameData, OpenMap, SaveProject, PlaceSomething, GameMode, Lighting, FixProblems, Play, Export, MakeMove, AddSound, AddScript, FinishSetup, AddScreen,
    AddVolume, AddFile, AddCosmetic, AddSoundPoint, AddMaterial, AddModel, AddTubes, AddModePart, Count
};

struct StartRow {
    StartStep   step{};
    bool        done{};
    bool        optional{};    // Lighting (Play and Export bake for you) and the three "try it" steps
    bool        reachable{};   // false while an earlier required step blocks it (no game data, no map open)
    std::string detail;        // "3 problems stop Export", "Mode: Combat", or why the row is dimmed
    std::string button;        // the row's one button
};

// Reads cached state only: the session, the bake badge, the Play panel's job tally and the cached Export findings.
std::vector<StartRow> getting_started_rows(Shell&);
void                  run_start_action(Shell&, StartStep);
std::string_view      start_step_guide_section(StartStep);   // the User Guide section its book button opens
std::string_view      start_step_key(StartStep);   // "start.game_data": its ui_text title; "<key>.tip" its tooltip
std::string           start_step_text(std::string_view key, StartStep);   // ui_text(key) with the step's names filled

// A positive fact, never the absence of a finding: the level names a mode (every New Map does) or carries a
// Modified/Custom mode spec.
bool mode_chosen(Shell&);

// Remembers the open map's undo depth the first time it is seen, so a New Map's own setup steps (its game mode,
// parent and host) do not tick "Place something". Called every frame by the viewport.
void note_map_seen(Shell&);

// What the level holds, one count per "try it" step. Getting started ticks a step once its count passes the one the
// map opened with, so a stock level's own doors, sounds and scripts do not tick it.
struct LevelParts {
    std::size_t movers{}, sounds{}, graphs{}, screens{};
    std::size_t volumes{}, files{}, cosmetics{}, sound_points{}, materials{}, models{}, tubes{}, mode_parts{};
};
LevelParts level_parts(Shell&);

// menu_selftest: the checklist on `level`; `mutant` is "", fix-step-ignores-findings or mode-step-no-positive-fact,
// each a must-fail that breaks one rule of the rows above. Returns the failure count.
// PanelOnly (--home-mutant panel-only): a step opens its panel without entering its mode in the new frame.
enum class GettingStartedMutant : u8 { None, FixStepIgnoresFindings, ModeStepNoPositiveFact, PanelOnly };
extern GettingStartedMutant g_getting_started_mutant;

}  // namespace echo::shell
