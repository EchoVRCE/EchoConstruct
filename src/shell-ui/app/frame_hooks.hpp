#pragma once
#include <functional>
#include <string>
#include <string_view>

#include "shell.hpp"

namespace echo::shell {

struct ToastAction {
    std::string                 label;   // empty: the toast has no button
    std::function<void(Shell&)> run;
};

// The Ctrl+K palette's search field, drawn in the top bar `width` wide.
void draw_command_search(Shell&, float width);
void draw_toasts(Shell&);
// The palette's results (and, in classic, its own field): drawn each frame after the panels, a no-op while closed.
void draw_command_palette(Shell&);
void toast(Shell&, LogLevel, std::string_view text, ToastAction = {});
// How work that went on by itself ended. It stays at the bottom of the map until it is clicked, whatever other messages
// come; a newer end of the same `work` ("export") takes its place.
struct EndingNote {
    std::string text;
    bool        failed{};
    ToastAction first, second;
};
void ending_note(Shell&, std::string_view work, EndingNote);
// log() hands every line here; the toast layer picks what it mirrors.
void toast_from_log(Shell&, LogLevel, std::string_view text);
// Whether a reason speaks of the game's insides, so that a maker is sent to the log instead. What he or the game
// called the map, its objects, materials and scripts doesn't count. Reads every name: not for each frame.
bool only_for_the_log(Shell&, std::string_view text);
// Ctrl+K: focuses the palette's search field.
void open_command_search(Shell&);

}  // namespace echo::shell
