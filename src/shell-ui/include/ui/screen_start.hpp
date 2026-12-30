#pragma once
// What the stock scripts on a screen's actor do to that screen while a level starts, before a match: the "00" of an
// arena score panel, the elements a script hides, the page a kiosk opens. Read from data/ui/screen_start.tsv, which
// tools/gen_screen_start.py makes from the game's scripts. No ImGui.

#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <echo/codecs/ui_canvas.hpp>
#include <echo/document-model/document.hpp>

namespace echo::script { class GraphStore; }

namespace echo::ui {

struct ScreenStartStep {
    enum class What : u8 { Text, Show, Alpha };
    u64         element{};
    What        what{};
    f32         amount{};   // Show: 0 or 1; Alpha: 0 to 1
    std::string text;
    u64         script{};   // the stock script that does it; 0: the level's pages
    friend bool operator==(const ScreenStartStep&, const ScreenStartStep&) = default;
};

// What a screen is asked to show: itself as the level starts, with one of its stacked panels in front (the panel's
// name), or everything its file holds at once.
inline constexpr u64 kScreenAtStart = 0, kScreenEverything = ~u64{0};

struct ScreenStart {
    std::vector<ScreenStartStep> steps;
    bool                         off{};   // the script switches the whole screen off
    u64                          show{kScreenAtStart};
    friend bool operator==(const ScreenStart&, const ScreenStart&) = default;
};

// `component` is the CCanvasUICR component's name: a script addresses one of its actor's screens by it.
// `pages` adds what the level's pages do to this screen.
struct ScreenPageStep {
    u64             component{};   // of the screen's actor; ~0 is any
    ScreenStartStep step;
};
using ScreenPageSteps = std::unordered_map<u64, std::vector<ScreenPageStep>>;   // by the screen's actor nodeid

// A page (CR15UIPageCR) holds elements of screens on other actors. The game hides them all when the level starts, and the
// script of the page that opens shows and writes the ones it wants: the lobby terminal's messages and title.
ScreenPageSteps screen_page_steps(const model::Document&);

ScreenStart screen_start(const model::Actor&, u64 component, const ScreenPageSteps& pages);

// A text or picture that a script writes, so what the screen's file holds is not what a player sees.
struct ScreenWriter {
    u64         element{};
    bool        picture{};
    bool        at_start{};   // when the level starts; otherwise some time while the map runs
    u64         script{};     // the stock script, or 0
    std::string own_script;   // the map's own script, by name
};
// One per element, a script that writes at the start first. Stock scripts come from data/ui/screen_writes.tsv.
std::vector<ScreenWriter> screen_writers(const model::Document&, const model::Actor& screen, u64 component, const ScreenStart&,
                                         const script::GraphStore* own, std::string_view map);

// Whether a script on this page actor opens the actor's own page when the level starts.
bool opens_own_page(const model::Actor&);

// An element the map edits keeps the map's values, so an edit always shows.
void apply_screen_start(codecs::UiCanvas&, const ScreenStart&, std::span<const model::CanvasFieldEdit> edits);

// The large screens nested in a canvas that lie on top of each other, by primitive: the arena spectator screen's goal
// message, player table and key list. The game shows one at a time. Empty when nothing overlaps.
std::vector<std::size_t> stacked_panels(const codecs::UiCanvas&);

// Leaves only the stacked panel named `shown` in view; kScreenAtStart leaves none.
void show_stacked_panel(codecs::UiCanvas&, std::span<const std::size_t> stacked, u64 shown);

// The panel the start steps switch on, or kScreenAtStart.
u64 panel_shown_at_start(const codecs::UiCanvas&, std::span<const std::size_t> stacked, const ScreenStart&);

// The names of the elements that are not drawn, on their own account or their parent's, sorted.
std::vector<u64> elements_out_of_view(const codecs::UiCanvas&);

}  // namespace echo::ui
