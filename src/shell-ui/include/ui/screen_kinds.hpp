#pragma once
// Screens: the component types the game builds its in-world UI from, the object kinds the templates
// place them as, and the stock scripts a screen runs whose logic cannot be edited as a graph yet.
// ImGui-free: the cards, the object templates, preflight and the MCP tools all read this.
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo/document-model/document.hpp>
#include <ui/stock_lift_service.hpp>

namespace echo::ui {

struct ScreenKind {
    std::string_view type_name;     // the CR type without "Win10": "CCanvasUICR"
    std::string_view description;   // one line for the template picker
};

// Every screen kind the object templates name, the canvas first: an object carrying several is named
// by the first, and the others ride along on its template.
std::span<const ScreenKind> screen_kinds() noexcept;
// With or without the "Win10" suffix. nullptr when the type is not a screen kind.
const ScreenKind* screen_kind_for(std::string_view type_name) noexcept;

// A screen type by its name: a screen kind, or a type whose name carries a "UI" word or "Canvas"
// ("CR15UIPage2CRWin10", "CSharedCanvasUICRWin10"). A new UI type in the census therefore reads as a
// screen type before anyone registers it, which is what lets the census test catch it.
bool is_screen_type(std::string_view type_name) noexcept;
bool is_screen_actor(const model::Actor&) noexcept;

// One script a screen actor runs (a CScriptCR row on it). `editable` only when its runtime lift was
// proven to recompile to the same script, the rule the Stock Scripts panel uses.
struct ScreenScript {
    ActorId     actor{};
    u64         asset{};
    bool        editable{};
    bool        pending{};   // no finished lift yet (only requested lifts finish): no verdict either way
    std::string why;   // why not, when not editable
};

// The scripts on `actor` when it is a screen, else nothing.
std::vector<ScreenScript> screen_scripts_of(const model::Actor&, const StockLifts&);
// Every screen actor's scripts, in actor order.
std::vector<ScreenScript> screen_scripts(const model::Document&, const StockLifts&);

// "screen script 'Presentation script on Scoreboard'": the script as `screen` runs it, never hex.
std::string screen_script_label(const model::Document&, ActorId screen, u64 asset);

}  // namespace echo::ui
