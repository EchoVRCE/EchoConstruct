#pragma once
// CDN E5: Duplicate asset as ONE journaled undo step, and Document::derived_marks with it.
#include <span>
#include <string>

#include <echo/document-model/duplicate_resource.hpp>
#include <echo/persistence/project.hpp>

namespace echo::persist {

// Moves every renamed row to its map-owned name (author_resource_moves), applies the rewrites, and records each
// row's derived_from mark, as one compound entry: Undo puts the stock-keyed rows, their referrers and the marks back.
Result<AuthoredCommand> author_duplicate_asset(const model::Document&, const model::DuplicatePlan&, std::string label);

// The marks of copies that are not Document resources (a settings file Make my copy writes as a file edit), as one
// journaled step that composes into author_compound: each of `added` replaces a mark of the same (kind, name).
AuthoredCommand author_derived_marks(const model::Document&, std::span<const model::DerivedMark> added, std::string label);

// For the step that deletes the copy itself, in the same undo step: the mark is what keeps a copy's content from being shared.
AuthoredCommand author_forget_derived_mark(const model::Document&, model::ResourceKind, ResourceNameHash name, std::string label);

}  // namespace echo::persist
