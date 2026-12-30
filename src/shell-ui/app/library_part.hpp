#pragma once

namespace echo::shell {

struct Shell;

// A tile was clicked and waits for a click in the map: the viewport leaves that click to accept_library_drop.
bool library_placing();
// Places what accept_library_drop took in this frame. After the windows are drawn: they show it in the next frame.
void run_late_drop(Shell&);

}  // namespace echo::shell
