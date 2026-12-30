// The Graph panel's Variables card.
#include "graph_hooks.hpp"

#include <algorithm>
#include <cstdio>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <imgui.h>

#include <echo/scripting/graph_refactor.hpp>

#include "graph_panel.hpp"
#include "panels.hpp"
#include "theme.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"

namespace echo::shell::graph_hooks {
namespace {

using script::AuthoredGraph;
using script::NodeTypeInfo;
using script::Edit;
using script::Literal;
using script::PinType;

char new_var[64]{};
int  new_var_kind{};

// The row being renamed, and the starting value being typed: kept by name, since the graph is a new snapshot
// after every edit.
std::string renaming;
char        rename_text[64]{};
bool        rename_focus{};
std::string typing_start;
double      typed_start[4]{};
std::string uses_note;

bool commit(const PanelAccess& a, Edit e, std::string label) {
    uses_note.clear();
    return a.commit(a.shell, std::move(e), std::move(label), CommandId{0}, std::nullopt);
}

std::string node_name(const PanelAccess& a, u32 id) {
    const script::GraphNode* n = a.graph.node(id);
    const NodeTypeInfo*      e = n ? a.catalog->find(n->type) : nullptr;
    return e ? e->friendly : n ? n->type : std::string();
}

// A text variable's starting text, held in `editing` while typed and committed when the field is left.
void draw_variable_text(const PanelAccess& a, const script::GraphVariable& v) {
    char key[96];
    std::snprintf(key, sizeof key, "var/%s", v.name.c_str());
    char buf[script::kMaxVariableText + 1]{};
    const auto held = a.editing.find(std::string_view(key));
    std::snprintf(buf, sizeof buf, "%s", held != a.editing.end() ? held->second.text.c_str() : v.initial_text ? v.initial_text->c_str() : "");
    ImGui::SetNextItemWidth(px(220));
    const bool changed = kit::InputTextWithHint(kit::label("##text"), "starting text (empty)", buf, sizeof buf);
    if (ImGui::IsItemHovered()) kit::SetTooltip(kit::format("The text '%s' holds when the script starts.", v.name.c_str()));
    if (changed || ImGui::IsItemActive()) a.editing[key] = Literal{PinType::FixedText, 0, buf};
    const auto drop_held = [&] {
        if (const auto it = a.editing.find(std::string_view(key)); it != a.editing.end()) a.editing.erase(it);
    };
    if (ImGui::IsItemDeactivatedAfterEdit()) {
        drop_held();
        if (std::string_view(buf) != v.initial_text.value_or("")) {
            commit(a, script::set_variable_text(a.graph, v.name, buf), "Set starting text of " + v.name);
        }
    } else if (!ImGui::IsItemActive()) {
        drop_held();
    }
}

// The starting value of a number, an integer, a true/false or a vector variable.
void draw_variable_numbers(const PanelAccess& a, const script::GraphVariable& v, const std::vector<double>& stored) {
    const auto set = [&](const std::vector<double>& to) {
        if (to != stored) commit(a, script::set_variable_numbers(a.graph, v.name, to), "Set starting value of " + v.name);
    };
    if (v.kind == script::VarKind::Bool || v.kind == script::VarKind::Flag) {
        bool on = stored.front() != 0.0;
        if (kit::Toggle("##start_on", &on)) set({on ? 1.0 : 0.0});
        if (ImGui::IsItemHovered()) kit::SetTooltip(kit::format("Whether '%s' is true when the script starts.", v.name.c_str()));
        return;
    }
    const bool   typing = typing_start == v.name;
    const int    lanes  = static_cast<int>(stored.size());
    double       value[4]{};
    std::copy_n(typing ? typed_start : stored.data(), lanes, value);
    ImGui::SetNextItemWidth(px(lanes == 1 ? 110.0f : 220.0f));
    const bool changed = v.kind == script::VarKind::Int ? kit::InputScalarN(kit::label("##start"), ImGuiDataType_Double, value, lanes, nullptr, nullptr, "%.0f")
                                                        : kit::InputScalarN(kit::label("##start"), ImGuiDataType_Double, value, lanes, nullptr, nullptr, "%g");
    if (ImGui::IsItemHovered()) kit::SetTooltip(kit::format("What '%s' holds when the script starts.", v.name.c_str()));
    if (changed) {
        typing_start = v.name;
        std::copy_n(value, lanes, typed_start);
    }
    if (ImGui::IsItemDeactivatedAfterEdit()) {
        typing_start.clear();
        set(std::vector<double>(value, value + lanes));
    } else if (typing && !ImGui::IsItemActive()) {
        typing_start.clear();
    }
}

void draw_rename(const PanelAccess& a, const script::GraphVariable& v) {
    ImGui::SetNextItemWidth(px(110));
    if (rename_focus) ImGui::SetKeyboardFocusHere();
    rename_focus = false;
    const bool entered = kit::InputText(kit::label("##rename"), rename_text, sizeof rename_text, ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll);
    const bool left    = ImGui::IsItemDeactivated();
    const bool keep    = entered || (ImGui::IsItemDeactivatedAfterEdit() && !ImGui::IsKeyPressed(ImGuiKey_Escape));
    if (keep && v.name != rename_text) {
        const std::string from = v.name;   // `v` is the old snapshot's once the edit lands
        if (!commit(a, script::rename_variable(a.graph, from, rename_text), "Rename variable " + from + " to " + rename_text)) {
            if (!entered) renaming.clear();
            return;
        }
        if (const auto held = a.editing.find("var/" + from); held != a.editing.end()) a.editing.erase(held);
    }
    if (entered || left) renaming.clear();
}

void select_uses(const PanelAccess& a, const std::string& name) {
    std::vector<u32> nodes;
    for (const script::VariableUse& use : script::variable_uses(a.graph, name)) {
        if (std::find(nodes.begin(), nodes.end(), use.node) == nodes.end()) nodes.push_back(use.node);
    }
    uses_note = nodes.empty() ? "'" + name + "' is not used anywhere yet."
                              : "'" + name + "' is used by " + std::to_string(nodes.size()) + (nodes.size() == 1 ? " node, now selected." : " nodes, now selected.");
    if (!nodes.empty()) graph_probe::select(std::move(nodes));
}

// A name no variable has yet, from the input the wire feeds.
std::string free_name(const AuthoredGraph& g, std::string_view port) {
    std::string base;
    for (const char c : port) base += (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ? c : '_';
    if (base.empty() || (base[0] >= '0' && base[0] <= '9')) base = "value_" + base;
    std::string name = base;
    for (int n = 2; !script::add_variable(g, name, script::VarKind::Real).graph && n < 1000; ++n) name = base + "_" + std::to_string(n);
    return name;
}

// The wires into the selected nodes, each offered as a new variable.
void draw_promote(const PanelAccess& a) {
    if (a.selection.empty()) return;
    ImGui::SetNextItemWidth(px(220));
    if (!kit::BeginCombo(kit::label("##promote"), "Promote a wire to a variable")) return;
    bool any = false;
    for (const script::DataLink& l : a.graph.data) {
        if (std::find(a.selection.begin(), a.selection.end(), l.to) == a.selection.end()) continue;
        any = true;
        ImGui::PushID(&l);
        const std::string row = node_name(a, l.from) + " '" + l.out_port + "' into " + node_name(a, l.to) + " '" + l.in_port + "'";
        if (kit::Selectable(kit::label(row.c_str()))) {
            const std::string name = new_var[0] ? std::string(new_var) : free_name(a.graph, l.in_port);
            if (commit(a, script::promote_wire_to_variable(a.graph, *a.catalog, l.from, l.out_port, l.to, l.in_port, name), "Promote wire to variable " + name)) {
                new_var[0] = 0;
            }
            ImGui::PopID();
            break;   // the graph this loop walks was replaced
        }
        ImGui::PopID();
    }
    if (!any) kit::TextDisabled("No wire carries a value into the selected node.");
    ImGui::EndCombo();
}

}

void wire_menu(const PanelAccess& a, const script::DataLink& l) {
    if (kit::MenuItem("Promote to variable")) {
        const std::string name = new_var[0] ? std::string(new_var) : free_name(a.graph, l.in_port);
        if (commit(a, script::promote_wire_to_variable(a.graph, *a.catalog, l.from, l.out_port, l.to, l.in_port, name), "Promote wire to variable " + name)) {
            new_var[0] = 0;
        }
    }
}

void draw_variables(const PanelAccess& a) {
    for (const script::GraphVariable& v : a.graph.variables) {
        const std::string_view      kind  = script::variable_kind_label(v.kind);
        const script::VariableNodes nodes = script::variable_nodes(*a.catalog, v.kind);
        ImGui::PushID(v.name.c_str());
        if (renaming == v.name) {
            draw_rename(a, v);
        } else {
            kit::Selectable(kit::label(v.name.c_str()), false, ImGuiSelectableFlags_AllowDoubleClick, {px(110), 0});
            if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
                renaming = v.name;
                std::snprintf(rename_text, sizeof rename_text, "%s", v.name.c_str());
                rename_focus = true;
            }
            if (ImGui::BeginDragDropSource()) {
                ImGui::SetDragDropPayload(kVariablePayload, v.name.c_str(), v.name.size() + 1);
                kit::Text(kit::format("%s (%.*s)", v.name.c_str(), static_cast<int>(kind.size()), kind.data()));
                ImGui::EndDragDropSource();
            }
            if (ImGui::IsItemHovered()) {
                kit::SetTooltip("Drag onto a matching port to read this variable there, or onto the canvas for a node that reads it "
                                  "(hold Alt for one that stores into it). Double-click to rename it everywhere it is used.");
            }
        }
        ImGui::SameLine();
        kit::TextDisabled(kit::format("%.*s", static_cast<int>(kind.size()), kind.data()));
        for (const auto type : {script::kGetVariableType, script::kSetVariableType}) {
            const bool get = type == script::kGetVariableType;
            if (!(get ? nodes.get : nodes.set)) continue;   // no node of this kind exists for the variable's kind
            ImGui::SameLine();
            if (kit::Button(ui::shown_text(type == script::kGetVariableType ? "Get" : "Set"), kit::Kind::Secondary, kit::Size::Sm)) {
                commit(a, script::add_variable_node(a.graph, *a.catalog, v.name, !get, a.add_at.x, a.add_at.y), std::string(get ? "Get " : "Set ") + v.name);
            }
            if (ImGui::IsItemHovered()) {
                kit::SetTooltip(kit::format(get ? "Add a node that reads '%s'." : "Add a node that stores into '%s'.", v.name.c_str()));
            }
        }
        ImGui::SameLine();
        if (kit::Button("Uses", kit::Kind::Tertiary, kit::Size::Sm)) select_uses(a, v.name);
        if (ImGui::IsItemHovered()) kit::SetTooltip(kit::format("Select every node that reads or stores '%s'.", v.name.c_str()));
        ImGui::SameLine();
        if (kit::Button(ICON_LC_X, kit::Kind::Tertiary, kit::Size::Sm, "graph.remove_variable")) {
            commit(a, script::remove_variable(a.graph, v.name), "Delete variable " + v.name);
            ImGui::PopID();
            break;   // the list this loop walks was replaced
        }
        if (v.kind == script::VarKind::String) {
            draw_variable_text(a, v);
        } else if (const auto stored = script::variable_numbers(v)) {
            draw_variable_numbers(a, v, *stored);
        }
        ImGui::PopID();
    }
    if (!uses_note.empty()) kit::TextDisabled(kit::format("%s", uses_note.c_str()));
    const std::span<const script::VarKind> kinds = script::offered_variable_kinds(*a.catalog);
    new_var_kind = std::clamp(new_var_kind, 0, std::max(0, static_cast<int>(kinds.size()) - 1));
    ImGui::SetNextItemWidth(px(110));
    kit::InputTextWithHint(kit::label("##var"), "name", new_var, sizeof new_var);
    ImGui::SetNextItemWidth(px(110));
    if (!kinds.empty() && kit::BeginCombo(kit::label("##kind"), kit::opt_text(script::variable_kind_label(kinds[new_var_kind]).data()))) {
        for (int i = 0; i < static_cast<int>(kinds.size()); ++i) {
            if (kit::Selectable(kit::label(script::variable_kind_label(kinds[i]).data()), i == new_var_kind)) new_var_kind = i;
        }
        ImGui::EndCombo();
    }
    ImGui::SameLine();
    if (kit::Button("Add", kit::Kind::Secondary, kit::Size::Sm) && !kinds.empty()) {
        if (commit(a, script::add_variable(a.graph, new_var, kinds[new_var_kind]), "Add variable")) new_var[0] = 0;
    }
    draw_promote(a);
}

bool canvas_drop(const PanelAccess& a, ImVec2 canvas_pos, bool alt) {
    const ImGuiPayload* payload = ImGui::AcceptDragDropPayload(kVariablePayload);
    if (payload == nullptr) return false;
    const std::string           name(static_cast<const char*>(payload->Data));
    const script::GraphVariable* v = nullptr;
    for (const script::GraphVariable& x : a.graph.variables) {
        if (x.name == name) v = &x;
    }
    if (v == nullptr) return true;
    // A kind only one of the two nodes takes gets that node, whichever key is held.
    const script::VariableNodes nodes = script::variable_nodes(*a.catalog, v->kind);
    const bool                  set   = alt ? nodes.set : !nodes.get;
    commit(a, script::add_variable_node(a.graph, *a.catalog, name, set, canvas_pos.x, canvas_pos.y), std::string(set ? "Set " : "Get ") + name);
    return true;
}

}
