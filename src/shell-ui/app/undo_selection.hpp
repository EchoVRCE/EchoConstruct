#pragma once

namespace echo::shell {

struct Shell;

// The new layout: an undo picks what was picked before the step, a redo what was picked after it.
void watch_selection(Shell&);        // every frame
void bring_back_selection(Shell&);   // right after an undo, a redo or a jump through the history

}  // namespace echo::shell
