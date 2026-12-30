#pragma once
// The Graph panel's extension points. graph_panel.cpp calls each hook at a fixed place; the hook's own file draws.
#include <map>
#include <optional>
#include <span>
#include <string>

#include <imgui.h>

#include <echo/scripting/graph_commands.hpp>

#include "shell.hpp"

namespace echo::shell::graph_hooks {

// The panel's state a hook may use, built by graph_panel.cpp for one call. Not kept across frames.
struct PanelAccess {
    Shell&                             shell;
    const script::AuthoredGraph&       graph;       // the graph being drawn
    const script::NodeCatalog*         catalog;     // never null inside a hook
    std::map<std::string, script::Literal, std::less<>>& editing;   // text being typed, by widget key
    ImVec2&                            add_at;      // canvas position of the next added node
    std::span<const u32>               selection;   // ids of the selected nodes, as last drawn
    // The panel's own commit: one undo entry, a refusal shown under the toolbar. False when refused.
    bool (*commit)(Shell&, script::Edit, std::string label, CommandId coalesce,
                   const std::optional<model::DerivedMark>& mark);
};

// Drag payload of a variable row: its NUL-terminated name.
inline constexpr char kVariablePayload[] = "EMK2_VAR";

// graph_variables_ui.cpp
void draw_variables(const PanelAccess&);   // the body of the Variables card
// A drop on the empty canvas, tried before a node-type drop. True: consumed.
bool canvas_drop(const PanelAccess&, ImVec2 canvas_pos, bool alt);
void wire_menu(const PanelAccess&, const script::DataLink&);   // in the right-click menu of an authored data wire

// graph_functions_ui.cpp
void draw_functions(const PanelAccess&);   // in the details column, after the Variables card
void selection_menu(const PanelAccess&);   // in a node's right-click menu while two or more nodes are selected

// graph_why_ui.cpp
void node_menu(const PanelAccess&, u32 node);   // in the right-click menu of `node`
// After a node's title row is drawn, inside the node editor. The rect is the title row in screen pixels.
// Draw on the window draw list only: an ImGui item here would move the node's body.
void node_badges(const script::AuthoredGraph&, const script::GraphNode&, ImVec2 header_min, ImVec2 header_max);
void draw_details_section(const PanelAccess&);   // in the details column, after the Issues card

}
