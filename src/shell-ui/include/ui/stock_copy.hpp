#pragma once
// "Editing a game asset marks it" (WAVE4_DESIGN W4-MATDROP, re-ruled for 0.2.0). Every material edit that takes a
// Document resource asks this first and journals the mark it returns with its own write, as one undo step.
#include <optional>

#include <echo/document-model/duplicate_resource.hpp>
#include <echo_contracts.hpp>

namespace echo::ui {

class EditorController;

// The derived_from mark the first edit of `id` owes: set for a texture or material the map holds under the game's
// own name and has not marked yet. The row keeps that name, because the game's models draw it by name; moving it to
// the map's name is Duplicate asset's job, on request. None: the map's own asset, or one already marked.
// A model is refused with the way out (Replace, or Make unique).
Result<std::optional<model::DerivedMark>> game_edit_mark(const EditorController&, ResourceId);

// What the user is told when that mark lands (Info MAT.GAME.EDITED).
Diagnostic game_edit_notice(const EditorController&, const model::DerivedMark&);

}  // namespace echo::ui
