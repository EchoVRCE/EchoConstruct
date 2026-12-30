#pragma once

// R-SCREEN: elements added to a canvas. An added element is a copy of a stock prim of the same type (its donor,
// from this canvas or another stock canvas), appended as a root prim at the rect the user placed it, so every
// byte of the new row comes from a real row of the game's format. A project stores the add as a canvas edit
// whose path is kCanvasAddPath and whose value is encode_element_add; the element's other edits (text, colour)
// apply to it like to any stock element once it is added.

#include <array>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo/codecs/ui_canvas.hpp>

namespace echo::codecs {

inline constexpr std::string_view kCanvasAddPath = "+element";
inline constexpr u32 kAddedTextCapacity = 128;   // pool bytes an added text reserves, its NUL included

struct CanvasElementAdd {
    u32                kind{};           // UiPrimType: Text, Group (a panel) or Sprite (an image)
    u64                donor_canvas{};   // the stock canvas holding the donor prim
    u32                donor_prim{};
    std::array<f32, 4> rect{};           // x0, y0, x1, y1 in canvas pixels
    u64                resource{};       // Sprite: the texture; 0 keeps the donor's (a text keeps its font)
    bool               button{};         // the donor is a button: its behaviours are copied, so the copy presses too
    bool operator==(const CanvasElementAdd&) const = default;
};

std::vector<u8>          encode_element_add(const CanvasElementAdd&);
Result<CanvasElementAdd> decode_element_add(std::span<const u8>);

// What a button's panel sets it to do, stored as a canvas edit on the element whose path is kButtonActionPath and
// whose value is encode_button_action. It changes the element's scripts at export, never the canvas bytes.
inline constexpr std::string_view kButtonActionPath = "+action";

enum class ButtonActionKind : u8 {
    Redirect = 1,   // this button's own action, with the name `from` (an event it sends, an element it targets) renamed `to`
    Disable = 2,    // no script answers it: no hover, no press
    Replace = 3,    // it runs the action of the element `from`, which keeps its own
};

struct ButtonAction {
    ButtonActionKind kind{};
    u64              from{};
    u64              to{};
    bool operator==(const ButtonAction&) const = default;
};

std::vector<u8>      encode_button_action(const ButtonAction&);
Result<ButtonAction> decode_button_action(std::span<const u8>);

// "Make unique for this screen": a canvas edit on a copy's button whose path is kUniqueButtonPath and whose value is
// encode_unique_name. The export renames the element in that copy alone, and its scripts become copies answering the
// new name, so the button's action changes on this screen only. Its other edits stay keyed by the stock name.
inline constexpr std::string_view kUniqueButtonPath = "+unique";

std::vector<u8> encode_unique_name(u64 name);
Result<u64>     decode_unique_name(std::span<const u8>);

// The canvas bytes with every kUniqueButtonPath edit's element renamed. Refuses CANVAS.UNIQUE.RECORD (a broken
// record), CANVAS.UNIQUE.ELEMENT (no element has the stock name) and CANVAS.UNIQUE.NAME (another has the new one).
Result<std::vector<u8>> apply_unique_names(std::span<const u8> canvas, std::span<const model::CanvasFieldEdit>);

// The stock canvas bytes for a resource id; nullopt when the install has no such canvas.
using CanvasBytesLookup = std::function<std::optional<std::vector<u8>>(u64 canvas)>;

// Appends one element. Refuses, with the reason, an element the format cannot hold: a kind other than text, panel
// or image, a name another element already has, a missing or mismatched donor, an empty or non-finite rect, an
// image without a texture, or a canvas whose framing is not proven. A button copy (`button`) takes the donor prim of
// any kind with every behaviour that drives it, and refuses a donor no R15PointerInteractBehavior drives.
Result<UiCanvas> add_canvas_element(const UiCanvas& canvas, u64 name_sym, const CanvasElementAdd&, const UiCanvas& donor);

// The stock canvas with a project's edits of one copy: the adds first, in edit order, then every field edit.
// `donors` supplies donor canvases other than `stock` itself.
Result<CanvasDoc> apply_canvas_edits_doc(std::span<const u8> stock, u64 stock_id, std::span<const model::CanvasFieldEdit>,
                                         const CanvasBytesLookup& donors);

// Where the game draws each element of `doc` (ui_canvas_layout), in canvas pixels, one rect per element.
Result<std::vector<std::array<f32, 4>>> canvas_layout_px(const CanvasDoc& doc);

// The field writes that put an element of `doc` at `to` (x0, y0, x1, y1 in canvas pixels, as canvas_layout_px
// reports it): its offsets shifted by the change, so the game lays it out there and its children follow it, with
// the authored position and the stored rect and size moved the same way. Refuses an element the doc does not have
// and an empty or non-finite rect.
struct CanvasFieldWrite { std::string path; std::vector<u8> value; };
Result<std::vector<CanvasFieldWrite>> move_canvas_element(const CanvasDoc& doc, std::size_t element, const std::array<f32, 4>& to);

// The first prim of `kind` in `canvas` that an add may copy: a Group must draw as a plain rect (no resource),
// a Sprite must name a texture. nullopt when the canvas has none.
std::optional<u32> donor_prim_of(const UiCanvas& canvas, u32 kind);

// Whether a kCanvasAddPath edit's value adds a button (an add record with its button flag).
bool adds_button(std::span<const u8> value);

// Whether the game can press a button on this actor's screens. A button's pointer-interact behaviour needs a
// CR15PointerInterfaceCR on the canvas's actor, or the game fails the level (cr15pointerinteractbehavior.cpp:116).
// That interface in turn needs a CR15PointerMeshCR (cr15pointerinterfacecs.cpp:80): a curved screen the game builds
// and draws itself at the actor's origin, facing its +Z (cr15pointermeshcs.cpp). So neither is copied onto a screen
// drawn on its actor's model: the copy would be a second, separately placed screen.
bool actor_takes_button_presses(const model::Actor&);

// The first actor showing a canvas that holds an added button the actor cannot press, or nullptr.
const model::Actor* unpressable_button_screen(const model::Document&);

}  // namespace echo::codecs
