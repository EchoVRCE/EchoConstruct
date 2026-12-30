#pragma once
#include <cstddef>
#include <cstdint>

#include "add_catalog.hpp"
#include <ui/game_hub_steps.hpp>
#include "shell.hpp"

namespace echo::shell {

namespace game_hub = ui::game_hub;

// The Rules panel's game-mode summary: what the mode is, who wins, Complete or how many to fix, and a way to the
// Gamemode page, which holds every control.
void draw_gamemode_summary(Shell&);
// Map settings > Game mode, and the answer on its closed header ("First to 10").
void        draw_game_mode_section(Shell&);
void        draw_gamemode_page(Shell&);   // the Map settings window's Game mode: all of it, in eight steps
std::string game_mode_answer(Shell&);
// Sets a ready-made mode up on the open map (use_ready_mode). The level a mode's screens are copied
// from may still load: poll_ready_mode, called every frame, finishes the choice then.
void choose_ready_mode(Shell&, std::string key, bool discard_edits = false, bool replace_own = false);
void poll_ready_mode(Shell&);
// What is missing for spawns, goals and the disc, each with its Fix.
void        draw_team_findings(Shell&);

// The Game page (panel id "Gamemode"): the game-mode setup as 8 step cards under one header.
struct GameHubProbe {
    u32           shown_to_fix{}, shown_done{};   // what the header last drew
    std::uint64_t header_allocs{};                // allocations inside the header, summed over its draws
    int           header_draws{};
};
// Opens the Game page scrolled to that step's card and holds the card open until the next jump.
void focus_game_step(std::size_t step);
// Copies the two-player test sheet and saves it beside the export when an export folder is set; logs the outcome.
void save_two_player_sheet(Shell&);

// gamemode_toolbar.cpp: the Gamemode mode's toolbar, and its Scene filter while the mode is on.
// The toolbar's add tools: `item` through run_add at the viewport centre, one undo step.
bool add_from_game_toolbar(Shell&, AddItem item);
enum class GameMutant : u8 { None, CountOff, FilterStuck, TwoSteps };

}  // namespace echo::shell
