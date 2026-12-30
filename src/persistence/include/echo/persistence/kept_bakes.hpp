#pragma once
// LIGHTFIX29: the statics a rebake leaves on their existing bake ("Keep original bake", Document::kept_bakes).
// One gesture is one journal entry holding the whole list before and after, as undo, redo and the snapshot carry it.
#include <echo/persistence/edit_ops.hpp>
#include <echo/persistence/project.hpp>

#include <span>
#include <string>
#include <vector>

namespace echo::persist {

// The kept list becomes `next` (sorted and made unique); undo restores the list `doc` holds now.
AuthoredCommand author_set_kept_bakes(const model::Document& doc, std::vector<ActorNameHash> next, std::string label);

// Delete, and in the same undo step drop the deleted actors' pins, so a later actor of the same name starts unpinned.
Result<AuthoredCommand> author_delete_and_unpin(const model::Document& doc, std::span<const ActorId> ids);

}  // namespace echo::persist
