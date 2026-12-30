#pragma once
// Viewport tools a packet adds from its own file (WAVE7 5.3 item 8). While a registered tool is active the click
// chain hands it the viewport's presses and clicks, and picking and box select stand aside as they do for Measure.
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <imgui.h>

namespace echo::shell {

struct Shell;

struct ViewportTool {
    std::string_view id;
    bool (*active)(const Shell&);
    // origin: the image's top-left on screen; image: its size. pressed / clicked: the left button went down / was
    // clicked on the image this frame and no other mode took it.
    void (*on_viewport)(Shell&, ImVec2 origin, ImVec2 image, bool pressed, bool clicked);
};

// A tool with no id, an id already registered, or a missing callback is refused: see viewport_tool_problems().
struct ViewportToolRegistration {
    explicit ViewportToolRegistration(const ViewportTool&);
};

std::span<const ViewportTool> viewport_tools();
std::vector<std::string>      viewport_tool_problems();
bool                          viewport_tool_active(const Shell&);
// Calls every active tool. viewport_panel.cpp: once per frame, after measure_viewport.
void run_viewport_tools(Shell&, ImVec2 origin, ImVec2 image, bool pressed, bool clicked);

}  // namespace echo::shell
