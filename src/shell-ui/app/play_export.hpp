#pragma once
// Play and Export as the title row and the Export window use them. Defined in play_panel.cpp and export_window.cpp.
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include <ui/play_job.hpp>
#include <ui/play_start.hpp>
#include <ui/ux6_parts.hpp>

namespace echo::shell {

struct MenuEntry;

struct JobView {
    bool         play{};   // else an Export
    bool         waiting{}, running{}, cancelling{}, in_game{};
    bool         can_skip_lighting{};   // skip_lighting() would let Play go on now
    bool         over{};   // ended, and everything below is filled in
    std::string  doing;    // "Making the map file"
    float        share{-1.f};   // of that which is done, 0 to 1; below 0: not known
    std::string  refusal;  // why the last start was refused; empty when it wasn't
    ui::JobStage stage{};
    Targets      targets;
    ui::TargetResult pc, quest;
    std::shared_ptr<ui::ServerFileJob> server;   // the file for game servers, still being made while `running`; null: none was tried
    std::optional<std::filesystem::path> output;   // the PC file
    std::size_t  unchecked{};          // parts of scripts nobody has seen work yet
    std::string  lighting_fallback;
    std::string  why;                  // the first reason it failed
    std::string  game_note;            // where the export is in the game, or why it isn't there; empty: it wasn't copied
    bool         not_in_game{};        // written, but it could not be put into the game: game_note says why and what to do
    bool         can_put_old_map_back{};  // the file that had its name there is backed up
    bool         changed_since{};      // the map or its lighting isn't what the file holds any more
};

void    tick_play(Shell&);    // every frame, instead of draw_play_buttons: the running job, its questions, the hooks
void    start_play(Shell&);   // the Play button
// `folder`: null or empty is next to the map. When another map's export lies there it asks, and "Keep both" sets a new
// folder. `pc_name`: the PC file's name without .kfclvl; empty is the map's name. False: refused or cancelled.
bool    start_export_to(Shell&, Targets, std::filesystem::path* folder = nullptr, const std::string& pc_name = {});
// True while the PC is still searched for the script tools: `then` runs once that's known, unless it is cancelled (stop_job)
// or another map is opened. Ask it before confirm_quest_scripts.
bool    quest_export_waits(Shell&, std::function<void(Shell&)> then);
bool    confirm_quest_scripts(Shell&);   // asks when the map has scripts that can't go to Quest. False: no export now
JobView job_view(Shell&);
void    stop_job(Shell&);     // cancels, or closes the game
void    put_old_map_back();   // JobView::can_put_old_map_back; game_note then says how it went
void    skip_lighting();
void    copy_start_command(Shell&);   // to the clipboard: starts the game in this map without the editor
bool    game_running();       // Echo VR from the last Play
bool    has_game_log();       // the log the game itself wrote during the last Play
void    open_game_log(Shell&);
void    restart_play(Shell&);  // closes it and plays the map as it is now

void open_export(Shell&);     // the Export button
void tick_export(Shell&);     // every frame: the zip to share is made when its export ends
bool export_end_is_told();    // an export of the Export window runs: its result page or a note will say how it ended
void open_server_files(Shell&);   // server_files_window.cpp: the game's own levels for somebody's game server
void tick_server_files(Shell&);   // every frame: goes on with the window closed
bool from_game_level(const Shell&);   // the open map is a level of the game, or was made from one
void open_headset_window(Shell&);   // quest_headset_ui.cpp
// Why the map can't take a game level's place on the headset, and what works instead; empty when it can.
const std::string& cannot_replace_on_headset(Shell&);
void poll_headset_job();            // every frame: a running copy goes on with the window closed
void play_entries(Shell&, std::vector<MenuEntry>&);   // the Play button's dropdown

void show_in_explorer(const std::filesystem::path& target, bool select);   // `select`: its folder with it marked, else the folder itself

std::span<const ui::SpawnChoice> play_spawns(Shell&);
void draw_maps_folder_setting();
std::size_t maps_folder_problems();   // files there the game refuses or skips
void draw_map_details(Shell&);   // map name, game mode, title, author, version, description, tags, picture

}  // namespace echo::shell
