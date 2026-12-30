#pragma once
#include <string_view>

namespace echo::shell {

struct Shell;

// The new layout's side of command_palette.cpp's three functions of the same jobs.
void focus_search_box(Shell&);
void draw_search_box(Shell&, float width);
void draw_search_results(Shell&);
// A dropdown's row was used: the box lists the last six when it opens empty.
void note_search_used(std::string_view name);

}  // namespace echo::shell
