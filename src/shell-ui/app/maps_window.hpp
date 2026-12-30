// The start page (window "maps"): open a map of yours, a game level, a file or a Quest level on the left, make a new map
// on the right, and the first run. It fills the editor while no map is open.
#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include <echo_contracts.hpp>
#include <imgui.h>

namespace echo::shell {

struct Shell;

// ---- first_run.cpp. Shows what is still missing before a map can be made: the game's folder, then the one-time copy of
// its files. True when nothing is; it then draws nothing.
bool draw_game_setup(Shell&);
// Once a frame, the window open or not: the copy goes on when the window is closed.
void tick_game_setup(Shell&);
bool game_copy_running();
void shutdown_first_run(Shell&);   // stops and joins the copy and the move of the game's files

// ---- maps_window.cpp. Cards with a picture on top, as many beside each other as fit.
struct PictureGrid {
    int    columns{1};
    ImVec2 size;
    bool   second_line{};
    int    placed{};
};
PictureGrid begin_picture_grid(float least_card_width, bool second_line = true);
void        end_picture_grid();

struct PictureCard {
    std::filesystem::path picture;   // a map or a PNG, see draw_map_picture
    const char*           icon{};    // in its place while there is none
    std::string           title;
    std::string           below;
    bool                  chosen{};
    bool                  enabled{true};     // off: greyed; the caller ignores its click
    bool                  shares_corner{};   // a small button is drawn over it after this
    std::optional<float>  prepared{};        // still being made: how much is done, 0 to 1, below 0 when not known
};
bool draw_picture_card(PictureGrid&, const PictureCard&);   // clicked. It is the last item, for a tooltip or a popup
// One line of text, cut with "..." at `right`.
void draw_card_line(ImVec2 at, float right, ImU32 colour, const std::string& text);

struct OwnMap {
    std::filesystem::path           file;
    std::string                     name;
    std::string                     saved;   // "Today, 14:05"
    std::filesystem::file_time_type written{};
    bool                            present{};
};
// What was opened lately and everything in the maps folder, the newest first. Read again every two seconds.
const std::vector<OwnMap>& own_maps(const Shell&);

struct GameLevelCard {
    std::string stem, name;
    std::string title, below, tip;
    const char* icon{};
    bool        can_open{};
};
// By kind, Arena first; levels nobody has a name for come last.
std::vector<GameLevelCard> game_level_cards(const Shell&);

// new_project_wizard.cpp. The open map's backdrop: its picture, which opens the ones to pick from, and Remove.
void draw_map_backdrop(Shell&);
bool map_has_no_backdrop(Shell&);

// ---- new_project_wizard.cpp. The New map form. Its choices stay until a map is made from them.
void draw_new_map_form(Shell&);
bool draw_create_map_button(Shell&);   // pressed, or a card was double-clicked
// Makes the map the form describes. A refusal also shows as new_map_error(); after "Cancel" to unsaved changes the status
// holds UI.NEW.CANCELLED and the form stays.
Status             make_chosen_map(Shell&);
const std::string& new_map_error();
void               refuse_new_map(std::string why);
const std::string& new_map_start();             // what is picked, as start_new_map_from takes it
bool               new_map_needs_templates();   // the picked start is made from the game's files after the first copy
// Picks a start in the form: what create_new_map takes, or "own:<file>".
void start_new_map_from(Shell&, std::string from);

// ---- home_page.cpp
enum class AfterNewMap : u8 { Nothing, Import, GamePage, Kits };
void go_on_with(AfterNewMap);   // once a map is open
void draw_setup_card(Shell&);
void draw_learn_links();

}  // namespace echo::shell
