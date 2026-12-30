#pragma once
// SCREENUI P3 (design §5.1 item 4): the Screens page. One screen at a time at its true layout scale, drawn by the
// game's own canvas raster (the Page preview slot), with its element tree, selection and handles, and properties.

#include <array>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

#include <echo/codecs/ui_canvas_add.hpp>
#include <echo/renderer/preview.hpp>

#include "shell.hpp"

namespace echo::shell {

struct ScreensPageView {
    u64                    canvas{};    // the uiasset shown: a stock canvas or the actor's own copy
    std::optional<ActorId> actor;       // whose copy edits go through; none for a menu or library canvas
    u32                    row{};       // the actor's CanvasRowSet row
    int                    selected{-1};
    u32                    page{}, pages{};   // 1-based page of `pages`; 0 of 0 for a single screen
    u32                    elements{};
    bool                   editable{};
    bool                   image_ready{};     // the game raster's image is drawn, not a plate or "Rendering..."
    const void*            preview_quads{};   // the layout the page last gave its preview slot
    render::CanvasStatus   status;
    std::string            where;
    std::string            problem;           // why the last edit was refused
    std::array<f32, 4>     image_rect{};      // last frame, main-viewport pixels: x0, y0, x1, y1
    f32                    zoom{};            // screen pixels per canvas pixel
};

ScreensPageView screens_page_view();
// 3.3 item 5, once a frame: a screen whose script place arrived (or whose gate moved) after the bind is drawn again.
void            poll_script_places(Shell&);
void            screens_page_open(Shell&, u64 canvas, std::optional<ActorId> actor, u32 row);
void            screens_page_new_screen(Shell&, const Trs& at);   // Add > New screen: the shape chooser, blank first, placed at `at`
void            screens_page_new_screen(Shell&);                  // the same, placed in the middle of the view
bool            screens_page_turn(Shell&, u32 page_index);   // 0-based, within the current screen's pages
void            screens_page_select(int element);
// The selected button's Redirect / Disable / Replace (nullopt: back to its default), one undo step.
bool            screens_page_set_action(Shell&, std::optional<codecs::ButtonAction>);
bool            screens_page_set_text(Shell&, std::string_view text);           // the selected element's
bool            screens_page_move(Shell&, const std::array<f32, 4>& rect_px);    // the selected element's
std::array<f32, 4> screens_page_element_rect(int element);   // where the overlay boxed it last frame, main-viewport pixels

// ---- The Screen page of the new layout (bar_screen.cpp). `actor` carries the screen. The actions work on the screen
// and the element in front; the three `const char*` say why one can't run now, or null.
void        draw_all_screens(Shell&);   // every screen of this map and of the game, with a filter; a click opens its page
void        screen_page_left(Shell&, ActorId actor);
void        screen_page_centre(Shell&, ActorId actor);
void        screen_page_details(Shell&, ActorId actor);
const char* screen_page_locked();
const char* screen_page_needs_element();
const char* screen_page_needs_button();
void        screen_page_add_text(Shell&);
void        screen_page_add_panel(Shell&);
void        screen_page_add_picture(Shell&);   // asks which: one of the game's, or a file
void        screen_page_add_button(Shell&);    // a copy of the selected button, or of the screen's first one
void        screen_page_duplicate(Shell&);
void        screen_page_delete(Shell&);
enum class ScreenOrder : u8 { Front, Forward, Backward, Back };
void        screen_page_order(Shell&, ScreenOrder);
void        screen_page_align(Shell&, std::optional<float> across, std::optional<float> down);   // 0, 0.5 or 1 of the screen
void        screen_page_fit();
std::string screen_page_size();   // "1920 x 1080"
// The page box of a kiosk, and the way back to the page the game starts on. Draws nothing for a single screen.
struct ScreenPageRef;   // gizmo_overlay.hpp
std::optional<ScreenPageRef> screen_page_choice(std::span<const ScreenPageRef> pages, ActorId actor, u32 row);

// The game's own menu screens, to look at: a list to pick from, and the page's three parts.
void choose_menu_screen(Shell&);
void menu_page_left(Shell&, u64 canvas);
void menu_page_centre(Shell&, u64 canvas);
void menu_page_details(Shell&, u64 canvas);

// --selftest-screens. `shot` renders one frame, saves it to the path and returns its pixels (null when not drawn).
int run_screens_selftest(Shell&, const std::string& level, const std::string& mutant, const std::filesystem::path& shots,
                         const std::function<bool()>& frame,
                         const std::function<const render::CapturedFrame*(const std::filesystem::path&)>& shot);

}  // namespace echo::shell
