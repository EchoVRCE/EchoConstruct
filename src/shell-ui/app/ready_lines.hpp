#pragma once
// The parts of ready_lines (ui/ux6_parts.hpp) only the Play, Export and Check map code needs.
#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <ui/preflight.hpp>
#include <ui/ux6_parts.hpp>

namespace echo::ui { struct MapCost; }

namespace echo::shell {

enum class Target : u8 { Pc, Quest };

bool target_stopped(Shell&, Target);   // no file can be made for it now
// The open map is a combat map: its Quest version is unfinished (ui::kCombatUnfinished).
bool combat_map_open(Shell&);
// The versions the open map is exported for.
Targets saved_targets(Shell&);
// What the Quest version leaves out, one sentence each, from quest_findings().
std::span<const std::string> stays_on_pc(Shell&);
// The line is about one of issue_rows(), so a list of those rows says it already.
bool from_issue_row(const ReadyLine&);
// How many of ready_lines()'s lines the user still has to see to: the status bar's count.
std::size_t things_left(Shell&, Targets);
// False for a moment after a map opens, while its problems are looked for the first time.
bool problems_known(Shell&);
// What the Quest version changes or loses, worded for the map's maker. The problems among them are ready_lines too.
std::vector<ui::PreflightFinding> quest_findings(const ui::MapCost*, const model::Document&);
// The section of Details a problem with this code is about; empty: no one section.
std::string_view details_section_of(std::string_view code);
// False while something is still to be done, or the lighting is still being compared.
bool nothing_left(Shell&, Targets);
// The lines, if any, only say what could still be placed or will be done by itself.
bool ready_as_it_is(Shell&, Targets);
// A fix that was pressed runs after the last line is drawn: `lines` may be ready_lines()'s own answer.
void draw_ready_lines(Shell&, std::span<const ReadyLine> lines);

// The Quest game's files are chosen and still there. The disk is asked every 2 seconds at most.
bool quest_files_set(Shell&);
// The folder dialog for the Quest files. False: cancelled or refused (it says why).
bool choose_quest_files(Shell&);
// Settings > Game, with the question to download the script tools open when they are missing.
void offer_script_tools(Shell&);
// toolchain_ui.cpp: looks for the compiler again and, if it is still missing, asks to download it in draw_toolchain_section.
void ask_toolchain_install();

}  // namespace echo::shell
