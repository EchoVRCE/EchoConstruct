#pragma once
// S4P: script constant edits as journaled commands. Each reads the row it replaces from the document,
// so undo restores that exact row, or removes the row the edit added. Both compose into author_compound.
#include <echo/persistence/project.hpp>
#include <string>
#include <string_view>

namespace echo::persist {

// Refuses PRJ.SCRIPT_CONST.KEY for an edit without a node, a port or a site (script::script_const_edit
// makes the row; a row without a site cannot reach the export).
Result<AuthoredCommand> author_set_script_const(const model::Document&, model::ScriptConstEdit next, std::string label);
// Refuses PRJ.SCRIPT_CONST.NONE when the document holds no edit of that use.
Result<AuthoredCommand> author_clear_script_const(const model::Document&, u64 asset, std::string_view node,
                                                  std::string_view port, std::string label);

}  // namespace echo::persist
