#pragma once
// U1a: canvas field edits as journaled commands (one undo entry each; compound them for a multi-field edit).
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

#include <echo/persistence/project.hpp>

namespace echo::persist {

Result<AuthoredCommand> author_set_canvas_edit(const model::Document&, model::CanvasFieldEdit next, std::string label);
// Back to the stock value. Refused (PRJ.CANVAS_EDIT.NONE) when the project holds no edit of that field.
Result<AuthoredCommand> author_clear_canvas_edit(const model::Document&, u64 asset, u64 element,
                                                 std::string_view path, std::string label);

// U1a2: one field of a canvas element as the Screen card sets it.
struct CanvasValue {
    u64             element{};   // the prim's name symbol
    std::string     path;
    std::vector<u8> value;
};

// `canvas_row` below counts the actor's CCanvasUICR rows in canonical component order (a kiosk carries one per page).
// A saved project reopens in that order while a freshly opened level keeps the game's memory order, so counting in
// memory order would name a different row, and derive a different copy, after save and reopen.

// The canvas that CCanvasUICR row names (uiasset); 0 when there is no such row or it is unset.
u64 actor_shown_canvas(const model::Actor&, u32 canvas_row = 0);
// Every canvas a CCanvasUICR of the document names, sorted and distinct.
std::vector<u64> shown_canvases(const model::Document&);
// Points every canvas row of `actor` back at the game's canvas its copy was made from, so it shows none of the edits.
void show_stock_canvases(const model::Document&, model::Actor& actor);
// The nodeids of the actors with a CCanvasUICR naming `canvas` or a copy of it, in document order, distinct.
std::vector<u64> actors_showing(const model::Document&, u64 canvas);
// The copy an actor edits `source` through: rad_hash("canvas/<source hex>/<actor nodeid hex>"), with "/<row>"
// appended past the first row so two pages of one actor showing the same canvas get separate copies.
u64 actor_canvas_copy(const model::Actor&, u64 source, u32 canvas_row = 0);

// The name "Make unique for this screen" gives `element` in the actor's own copy (a codecs::kUniqueButtonPath edit):
// rad_hash("unique/<copy hex>/<element>"). nullopt when the row names no canvas.
std::optional<u64> actor_unique_element_name(const model::Document&, ActorId, u64 element, u32 canvas_row = 0);
// The screens a shared button action on `element` reaches: every canvas row of every actor showing `source` or a copy
// of it, except those whose copy made that element unique.
std::size_t screens_sharing_element(const model::Document&, u64 source, u64 element);

// Edits of the canvas the actor shows, as ONE undo entry. Copy-on-write, like split and material copies: unless
// the actor already shows its own copy, the entry also re-points its uiasset to that copy and carries over the
// edits of the canvas it showed, so every other actor showing that canvas keeps it. When a duplicate still shows this
// actor's own copy, the entry gives the duplicate a copy of its own first, so it keeps what it shows. Refuses
// PRJ.CANVAS_EDIT.NO_CANVAS when the row names no canvas, PRJ.CANVAS_EDIT.AMBIGUOUS_ROW when an earlier canvas row
// of the actor has the same instance name (the re-point could not tell them apart).
Result<AuthoredCommand> author_actor_canvas_edits(const model::Document&, ActorId, std::vector<CanvasValue>, std::string label,
                                                  u32 canvas_row = 0);

// Reset: Fields clears the element's field edits (an added element stays, as it was added); Element also removes
// an added element. Copy-on-write too, so a copy shared with a duplicate stays as it is for the other actor. When
// nothing of the copy is left, the actor shows the stock canvas again. Refuses PRJ.CANVAS_EDIT.NONE when the
// element has nothing to clear, and PRJ.CANVAS_EDIT.NO_CANVAS when the actor names no canvas.
enum class CanvasClear : u8 { Fields, Element };
Result<AuthoredCommand> author_actor_canvas_clear(const model::Document&, ActorId, u64 element, CanvasClear,
                                                  std::string label, u32 canvas_row = 0);

}  // namespace echo::persist
