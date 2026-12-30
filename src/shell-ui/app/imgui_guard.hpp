#pragma once
// Dear ImGui's own error reports go to editor.log, once each, and never to a red "Programmer error" tooltip over the
// user's work. A selftest can also watch for ids that two visible items share.

#include <string>
#include <vector>

namespace echo::shell {
struct Shell;
}

namespace echo::shell::imgui_guard {

void install(Shell&);          // once, right after ImGui::CreateContext
void note_hovered_conflict();   // once a frame, right before ImGui::NewFrame: two items under the mouse share an id

void watch_ids(bool on);   // selftests: needs ECHO_UI_TEST_HOOKS, else it records nothing
bool can_watch_ids();
// The same for buttons and boxes that cover each other or run out of their panel. `where` starts each fault; "" ends it.
void watch_places(std::string where);
const std::vector<std::string>& faults();   // every distinct error, shared id and bad place since the start

}  // namespace echo::shell::imgui_guard
