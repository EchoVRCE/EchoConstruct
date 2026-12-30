#pragma once
// Opening a map takes seconds. The reading runs on a worker, and the window keeps answering: a small card over it says
// which map is opening, and clicks and keys meant for the old map are dropped until the new one is there.
#include <functional>
#include <string>

namespace echo::shell {

struct OpeningWindow {
    void* hwnd;                                 // the editor's window
    std::function<void(bool closed)> finished;  // after the wait; closed = the user asked to close the window meanwhile
};

void set_opening_window(OpeningWindow);   // on the main thread, once
// The name the card shows for the opens that follow, until hide_opening_card.
void set_opening_name(std::string name);
// What the card says instead, for a wait that opens no map; until hide_opening_card too.
void set_opening_title(std::string title);
// Runs `work` on a worker and returns true when it has. It runs right here instead when the window is hidden (a self-test),
// when this is not the main thread, or inside another such wait.
// With `cancel` the card has a Cancel button, which Escape presses too; it says false when it is too late for that. When it
// was cancelled this returns false at once. `work` may go on for a while then, so it holds everything it uses itself.
bool run_behind_opening_card(std::function<void()> work, const std::function<bool()>& cancel = {});
// True while a wait pumps window messages: the open map may not be read or closed then.
bool map_is_opening();
void note_close_while_opening();
// The card stays up between the waits of one open, and over the frame that shows the new map.
void hide_opening_card();

}  // namespace echo::shell
