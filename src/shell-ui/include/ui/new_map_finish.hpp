#pragma once
#include <echo_contracts.hpp>

namespace echo::ui {

class EditorController;
struct MapTemplate;

// Gives a map just made from `from` what it still lacks to start a match: the Blank arena's launch tubes, in a folder
// of their own. The undo history starts after it.
Status finish_new_map(EditorController&, const MapTemplate& from);

}  // namespace echo::ui
