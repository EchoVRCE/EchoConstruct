#include "viewport_tool_hooks.hpp"

#include <algorithm>

namespace echo::shell {
namespace {

struct ToolRegistry {
    std::vector<ViewportTool> tools;
    std::vector<std::string>  problems;
};

ToolRegistry& tool_registry() {
    static ToolRegistry r;
    return r;
}

}  // namespace

ViewportToolRegistration::ViewportToolRegistration(const ViewportTool& tool) {
    ToolRegistry& r = tool_registry();
    if (tool.id.empty()) {
        r.problems.emplace_back("a viewport tool with no id is not offered");
    } else if (tool.active == nullptr || tool.on_viewport == nullptr) {
        r.problems.push_back("viewport tool '" + std::string(tool.id) + "' is not offered: it needs both callbacks");
    } else if (std::ranges::any_of(r.tools, [&](const ViewportTool& t) { return t.id == tool.id; })) {
        r.problems.push_back("viewport tool '" + std::string(tool.id) + "' is not offered: another tool already has this id");
    } else {
        r.tools.push_back(tool);
    }
}

std::span<const ViewportTool> viewport_tools() { return tool_registry().tools; }

std::vector<std::string> viewport_tool_problems() { return tool_registry().problems; }

bool viewport_tool_active(const Shell& s) {
    return std::ranges::any_of(tool_registry().tools, [&](const ViewportTool& t) { return t.active(s); });
}

void run_viewport_tools(Shell& s, ImVec2 origin, ImVec2 image, bool pressed, bool clicked) {
    for (const ViewportTool& tool : tool_registry().tools) {
        if (tool.active(s)) tool.on_viewport(s, origin, image, pressed, clicked);
    }
}

}  // namespace echo::shell
