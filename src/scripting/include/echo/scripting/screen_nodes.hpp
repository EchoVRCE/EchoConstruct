#pragma once
// Screen nodes: the stock canvas-UI script nodes (the kiosk screens' text, colour and visibility) under
// screen names, bound to one canvas component and element when placed.

#include <optional>
#include <span>
#include <string>
#include <string_view>

#include <echo/document-model/document.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/scripting/graph_commands.hpp>

namespace echo::script {

enum class ScreenNode : u8 { SetText, SetColour, Show, PointerState };

// The kinds that write what a screen shows; a button's state read (PointerState) and Show Screen do not.
constexpr bool writes_screen_text(ScreenNode k) noexcept { return k == ScreenNode::SetText || k == ScreenNode::SetColour; }

struct ScreenNodeInfo {
    ScreenNode       kind;
    std::string_view type;            // the catalogue type it lowers to
    std::string_view friendly;
    std::string_view actor_port;
    std::string_view component_port;
    std::string_view element_port;    // empty: the node acts on the whole canvas
};

// Show Screen is EnableComponentNode: the stock DLLs' ENABLECANVASNODE is an alias carrying its typehash,
// and is not a registered type of its own. Stock passes the canvas component's type symbol in `type`
// (data/scripts/imported/9a69cb25110dbd29.graph: type and component both SharedCanvasUI).
inline constexpr std::string_view kStockCanvasComponentType = "SharedCanvasUI";

std::span<const ScreenNodeInfo> screen_nodes() noexcept;
const ScreenNodeInfo&           screen_node(ScreenNode) noexcept;
// The screen name for a catalogue type that is only ever a screen node; Show Screen's type is the general
// Enable Component, so it keeps its own name.
std::optional<std::string_view> screen_friendly_name(std::string_view type) noexcept;

// A canvas component, element or behaviour as a screen literal gives it: a name, or "0x<16 hex>" for one known only by
// its symbol (a component's instance name, an unnamed element). The symbol is what the graph stores; name is empty
// when only the symbol is known, and "" makes an empty key.
struct ScreenKey {
    u64         symbol{};
    std::string name;

    ScreenKey() = default;
    ScreenKey(std::string_view text);
    ScreenKey(const std::string& text) : ScreenKey(std::string_view(text)) {}
    ScreenKey(const char* text) : ScreenKey(std::string_view(text)) {}
    static ScreenKey of_symbol(u64 symbol) {
        ScreenKey key;
        key.symbol = symbol;
        return key;
    }
    bool empty() const noexcept { return symbol == 0 && name.empty(); }
};

struct ScreenBinding {
    ActorId       actor{};
    ActorNameHash nodeid{};  // Show Screen's `actor` port is a Symbol: the actor's nodeid, not its ActorId
    ScreenKey   component;   // the canvas component on the actor, by name or by its instance name
    ScreenKey   element;     // the canvas element (text box, panel) Set Screen Text / Colour write
    ScreenKey   behavior;    // the element's R15PointerInteractBehavior instance name; empty when the element is not
                             // pressable or the canvas was not read
    bool        canvas_read{};   // resolve read the canvas (a view that fits its edits) and checked the element on it
    std::string buttons;     // the canvas's pressable elements, comma separated, for the not-a-button sentence
};

// The binding for a canvas on `actor`, nodeid read from the document; nullopt when no such actor.
std::optional<ScreenBinding> screen_binding(const model::Document&, ActorId actor, ScreenKey component, ScreenKey element);

// add_node, then the binding's literals; Show Screen also gets stock's component type, the any-gamespace
// symbol and enable = true. The new node is the graph's last.
Edit add_screen_node(const AuthoredGraph&, const NodeCatalog&, ScreenNode, float x, float y, const ScreenBinding&);

// The binding's literals on an existing node of `kind`, as add_screen_node sets them (patterns' screen parameters).
// Show Screen keeps an `enable` literal the node already has (a pattern's "hide this screen"). PointerState refuses
// GM.SCREEN.CANVAS_UNREAD when the canvas was not read, then GM.SCREEN.NOT_BUTTON when the element is not pressable.
Edit apply_screen_binding(const AuthoredGraph&, const NodeCatalog&, u32 node, ScreenNode, const ScreenBinding&);
// The screen node a catalogue type lowers from; EnableComponentNode reads as Show Screen.
std::optional<ScreenNode> screen_node_for_type(std::string_view type) noexcept;

namespace detail {
enum class ScreenNodeMutant : u8 { None, ButtonSkipBehavior, ButtonSkipCanvasRead };   // gamemode_button_tests must-fails
void set_screen_node_mutant(ScreenNodeMutant) noexcept;
}  // namespace detail

}  // namespace echo::script
