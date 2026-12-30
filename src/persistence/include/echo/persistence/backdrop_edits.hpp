#pragma once
// BACKDROP: which pieces of the level's backdrop (Document::hidden_backdrop) export leaves undrawn. One gesture is
// one journal entry holding the whole hidden list before and after, as undo, redo and the snapshot carry it.
#include <echo/persistence/project.hpp>

#include <string>
#include <vector>

namespace echo::persist {

// The hidden list becomes `next` (sorted and made unique); undo restores the list `doc` holds now.
AuthoredCommand author_set_hidden_backdrop(const model::Document& doc, std::vector<model::BackdropPiece> next, std::string label);
// BACKDEL1: the deleted list becomes `next` (sorted and made unique), one undo step. Export removes a deleted piece
// from the level; Hide only leaves it undrawn.
AuthoredCommand author_set_deleted_backdrop(const model::Document& doc, std::vector<model::BackdropPiece> next, std::string label);
// Whether export removes `piece` from the level. A bake gathering backdrop geometry skips such pieces.
bool is_deleted(const model::Document& doc, model::BackdropPiece piece);
// The pieces neither the viewport nor the export draws: hidden and deleted, sorted and unique.
std::vector<model::BackdropPiece> undrawn_backdrop(const model::Document& doc);
// BACKDROP2: the backdrop material swaps (Document::backdrop_materials) become `next`, one undo step.
AuthoredCommand author_set_backdrop_materials(const model::Document& doc, std::vector<model::BackdropMaterial> next, std::string label);

// XLEVEL X4: the level draws `next`'s backdrop with `hidden` of its pieces hidden, one undo step. The hidden list and
// the material swaps and deleted pieces name pieces of the backdrop being replaced, so the step clears them; undo
// restores all four.
AuthoredCommand author_set_backdrop_source(const model::Document& doc, model::BackdropSource next,
                                           std::vector<model::BackdropPiece> hidden, std::string label);

}  // namespace echo::persist
