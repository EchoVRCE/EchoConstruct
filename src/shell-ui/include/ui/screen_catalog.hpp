#pragma once
#include <optional>
#include <vector>
// SCREENUI P1 (design §5.1 item 2): every screen of the open level with where it shows and, when it doesn't, why;
// the in-game menu screens; and the stock library. Rebuilt on level load and on canvas deltas, never per frame.
// No ImGui.

#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo_contracts.hpp>
#include <ui/canvas_rows.hpp>
#include <ui/canvas_set.hpp>
#include <echo/renderer/preview.hpp>
#include <memory>

namespace echo::script { struct AuthoredGraph; }

namespace echo::ui {

enum class ScreenWhere : u8 {
    Drawn,          // on its surface in the viewport
    Page,           // one page of a multi-page screen; another page is the one shown
    Unplaced,       // a free canvas with no place in the level
    NotDrawnMode,   // a free canvas whose canvas mode the game never draws in the world
    NoReceiver,     // an override canvas with no actor to receive it
    NoTarget,       // an override canvas with no surface that takes its texture
    NotOnMesh,      // its receiver's mesh never samples the texture it replaces
    FollowsPlayer,  // docked to the view or turned to the player at runtime
    MenuLevel,      // an in-game menu screen: an edit applies only when this map is played
    MainMenu,       // the pre-map main menu: loads before any map, so it cannot be edited
    Library,        // a stock canvas, by itself
};

struct ScreenEntry {
    static constexpr u32 kNoRow = 0xFFFFFFFFu;
    u64                    canvas{};
    std::optional<ActorId> actor;
    u32                    row{kNoRow};   // CanvasRowSet row; kNoRow for a shared row, a menu or the library
    ScreenWhere            where{};
    u32                    page{}, pages{};   // 1-based page of `pages`; 0 of 0 for a single screen
    u32                    buttons{};
    bool                   editable{true};
    std::string            reason;        // why it is not drawn, or what an edit to it does
    u32                    actor_row{kNoRow};   // CanvasRow::row, the ordinal among the actor's canvas rows
    std::string            in_game;       // why it looks different, or shows only, while playing; part of `reason` too

    // Why the map shows this screen empty or not at all; "" when what is shown is all there is.
    const std::string& note() const noexcept { return where == ScreenWhere::Drawn || where == ScreenWhere::Page ? in_game : reason; }
};

struct ScreenCatalog {
    std::vector<ScreenEntry> level;
    std::vector<ScreenEntry> menus;     // in-game menus first, then the main-menu-only ones
    std::vector<ScreenEntry> library;   // every stock canvas, by id
};

// The canvases the game's two menu levels load. A canvas both load counts as in-game.
struct MenuCanvases {
    std::vector<u64> ingame;      // mnu_master_mp_ingame: served once a custom map is live
    std::vector<u64> main_only;   // mnu_master alone: loads before any map is mounted
};

// The resource names of a level's archive file: u32 dependency count, u32, 8 B per dependency, then a u32 entry
// count before 16 B (type, name) entries. Empty on a short or unreadable file.
std::vector<u64> archive_resource_names(std::span<const u8> archive);
// archive_resource_names of a stock level's archive in the corpus; empty when the level has none.
std::vector<u64> level_archive_names(const std::filesystem::path& corpus, std::string_view level);
// Read once per corpus: two small archive files.
MenuCanvases menu_canvases(const CanvasCorpus& corpus);

u32 pointer_buttons(const codecs::UiCanvas&);

// `shown` is the bind's shown_placements(), sorted.
ScreenCatalog build_screen_catalog(const CanvasRowSet& rows, const LevelCanvases& bound, std::span<const u32> shown, const CanvasCorpus& corpus,
                                   const MenuCanvases& menus);

const char* screen_where_label(ScreenWhere);

// 3.3 item 5: where a start-up script puts a screen's actor, read from the script's literals alone.
enum class ScriptPlace : u8 { Placed, GateOff, Reading, FollowsPlayer, ParentMissing };
struct LiteralScreenPlace {
    ScriptPlace    state{};
    u64            parent{};   // the placement's parent actor; 0: the world
    render::Affine world{};    // Placed: where the screen is drawn
    std::string    note;       // "Placed by its script.", or why it is drawn where the file leaves it
};

// The place an equivalent stock script gives `actor` by literals (literals::literal_placements through
// equivalent_stock_graph), or nullopt when no script places it so. Main thread, and it never waits: the scripts are
// read on a worker and cached per (install, lift generation, the level's scripts); until they arrive the answer is
// Reading. `offered` is screens.literal_placement: until it is offered, a literal place is GateOff. A script that
// attaches the actor to the player places it at runtime, so it is never Placed.
// A level's script assets, read once on first use: a bind or a read asks for them for every row it places.
class ScriptAssets {
public:
    ScriptAssets(const model::Document& doc, LaunchNames names) : doc_(doc), names_(std::move(names)) {}
    const model::Document&     doc() const noexcept { return doc_; }
    const std::vector<u64>&    get();
    foundation::IdNamerSources names() const { return names_(); }   // main thread, at a launch

private:
    const model::Document&          doc_;
    LaunchNames                     names_;
    std::optional<std::vector<u64>> assets_;
};
std::optional<LiteralScreenPlace> literal_screen_place(ScriptAssets&, const std::filesystem::path& corpus, ActorId actor, bool offered);
std::optional<LiteralScreenPlace> literal_screen_place(const model::Document&, const std::filesystem::path& corpus, ActorId actor, bool offered,
                                                       LaunchNames names);

// Before exit: stops a running literal read and waits for it (it ends within about a second of the stop).
void shutdown_screen_literals();
// Tests only: literal placements come from these graphs in place of the level's stock scripts; empty restores them.
void set_literal_graphs_for_test(std::vector<std::shared_ptr<const script::AuthoredGraph>> graphs);
// Tests only: runs on the next literal worker after its namer is installed, before the read (hexfix_p2 worker-names).
void set_literal_worker_probe_for_test(std::function<void()> probe);

inline constexpr std::string_view kPlacedByScriptNote = "Placed by its script.";

// The viewport's draw of a free screen the file leaves Unplaced: placed in the world where literal_screen_place, with
// screens.literal_placement as it is now, says its script puts it. bind_level_canvases calls it for every draw; any
// other draw is left as it is. It never waits: a draw asked while the scripts are read stays Unplaced, and
// script_places_moved names it once they arrive.
void place_by_script(ScriptAssets&, const std::filesystem::path& corpus, ActorId actor, render::CanvasDraw& draw);
// The actors whose script place may now draw differently from their last place_by_script (the scripts arrived, the
// gate or the stock lifts moved), each named once. Main thread, once a frame; it never waits.
// A placed screen whose script's parent object moved since it was drawn is named too, so it follows that object.
std::vector<ActorId> script_places_moved(const model::Document&);

}  // namespace echo::ui
