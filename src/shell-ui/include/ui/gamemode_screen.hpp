#pragma once
// F9 G5 (F9_FULL_DESIGN 4.7, M7): the screen binding contract. A gamemode part's `screen` arg is a literal the
// builder, the checks and the MCP layer resolve here, to the binding add_screen_node applies.
#include <echo/document-model/document.hpp>
#include <echo/foundation/key_text.hpp>
#include <echo/scripting/screen_nodes.hpp>
#include <echo_contracts.hpp>
#include <ui/screen_model.hpp>

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace echo::ui::gamemode {

// The laid-out canvas behind a uiasset, as the Screens page shows it; nullptr when it cannot be read. The canvas
// editor registers its cache (the stock bytes live there); with no source the actor-only form cannot pick an element.
using ScreenViewSource = std::function<std::shared_ptr<const ScreenView>(const model::Document&, u64 uiasset)>;
void set_screen_view_source(ScreenViewSource);

// "actor:<nodeid>|<component>|<element>": checked against the document; component and element are names or
// 0x<16 hex> hashes, the component must be a screen kind on that actor, and the element must be on its canvas when
// the canvas can be read.
// "actor:<nodeid>" (actor only): component = the actor's first component whose type is a screen kind, in
// screen_kinds() order; element = that component's first text element in the order the Screens page lists them.
// Refusals GM.SCREEN.NO_ACTOR, GM.SCREEN.NOT_SCREEN, GM.SCREEN.NO_TEXT (names the components and elements found).
// O(components x elements) of one actor.
Result<script::ScreenBinding> resolve_screen_arg(const model::Document&, const foundation::KeyText& literal);
// The characters the bound element's text field holds (its width less the terminator); nullopt when the canvas or the
// element's text field cannot be read.
std::optional<u32> screen_text_cap(const model::Document&, const script::ScreenBinding&);
// A component or element name as a binding carries it: a name, or 0x<16 hex> for one known only by its hash.
u64 screen_name_hash(std::string_view name);

// The text elements an agent can name in a screen arg: every screen component of `actor`, in screen_kinds() order,
// and its canvas's text elements in page order. A component whose canvas cannot be read lists none. Same view
// source and order as resolve_screen_arg, so its first entry is what the actor-only form picks.
struct ScreenText {
    // Keys, not text: a ScreenKey has no conversion to Json or to a string, so writing one out names its symbol as
    // HexKey(symbol, k0xHex16) or through id_name (FWR-152 N6). component is known by its instance name only.
    script::ScreenKey component;
    script::ScreenKey element;
};
std::vector<ScreenText> screen_text_elements(const model::Document&, const model::Actor&);
// The pressable elements a button arg can name: every screen component in the same order, and its canvas's buttons
// in behaviour order, each once.
std::vector<ScreenText> screen_button_elements(const model::Document&, const model::Actor&);
// The CCanvasUICR a scoreboard lives on: the row whose page already holds added elements (the first in canonical
// order when several do), else the actor's first row. Component memory order is the stock file's on a fresh open but
// canonical once a project reopens, so the first row alone moves under a save. Gives the component as 0x<16 hex>, its
// index among the actor's canvas rows (the canvas_row of persist::author_actor_canvas_edits), the uiasset it shows and
// that canvas's view (nullptr when it cannot be read). nullopt when the actor has none.
struct ScreenCanvas {
    script::ScreenKey                 component;   // by its instance name (symbol); see ScreenText
    u32                               row{};
    u64                               shown{};
    std::shared_ptr<const ScreenView> view;
};
std::optional<ScreenCanvas> screen_canvas_row(const model::Document&, const model::Actor&);
// Every CCanvasUICR row of `actor` in row order (a kiosk carries one per page), each with its view.
std::vector<ScreenCanvas> screen_canvas_rows(const model::Document&, const model::Actor&);

namespace detail {
enum class ScreenMutant : u8 { None, ActorOnlyPicksNonText, CanvasRowByMemoryOrder };
void set_screen_mutant(ScreenMutant) noexcept;
}  // namespace detail

}  // namespace echo::ui::gamemode
