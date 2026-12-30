// "Why didn't this run?": the entry in a node's menu, the mark on a node that has a finding, and the card after
// Issues. All three read one cached analysis of the graph (script::findings_cache); nothing here walks the graph.
#include "graph_hooks.hpp"

#include <algorithm>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include <imgui.h>
#include <imgui_node_editor.h>

#include <echo/scripting/graph_why.hpp>
#include <ui/event_xref.hpp>

#include "command_hooks.hpp"
#include "panels.hpp"
#include "play_panel.hpp"
#include "theme.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"

namespace echo::shell::graph_hooks {
namespace {

namespace ed = ax::NodeEditor;
using script::FindingsCache;
using script::WhyFix;
using script::WhyKind;
using script::WhyLine;

struct State {
    // The analysis of the graph the panel draws, and what it was asked for: checked by address and revision each
    // frame, analysed again only when one of them moved.
    std::shared_ptr<const FindingsCache::Entry> entry;
    std::string                                 graph;   // its name in the level; empty for a script shown as shipped
    const script::AuthoredGraph*                drawn{};
    const void*                                 store{};
    u64                                         store_revision{}, doc_revision{};

    std::vector<u32>     selection;   // as the card last saw it, for the Graph menu's command
    u32                  go_to{};     // a node to select and centre; its next draw takes it
    bool                 asked{};     // the command was run: the card scrolls to its answer once
    std::string          refusal;     // why the last offered fix did nothing

    const FindingsCache::Entry* answered_for{};
    u32                         answered_node{};
    std::vector<WhyLine>        answer;
};

State& state() {
    static State s;
    return s;
}

void refresh(const PanelAccess& a) {
    State& st = state();
    const std::shared_ptr<script::GraphStore>& store    = a.shell.session().graphs();
    const u64                                  doc_rev  = a.shell.controller.content_revision();
    const u64                                  store_rev = store ? store->revision() : 0;
    if (st.drawn == &a.graph && st.store == store.get() && st.store_revision == store_rev && st.doc_revision == doc_rev) return;
    st.drawn          = &a.graph;
    st.store          = store.get();
    st.store_revision = store_rev;
    st.doc_revision   = doc_rev;
    st.entry.reset();
    st.graph.clear();
    st.refusal.clear();
    if (!store) return;
    for (const std::string& name : store->names()) {
        if (store->get(name).get() == &a.graph) st.graph = name;
    }
    if (st.graph.empty()) return;
    const std::string map = a.shell.session().export_map_name();
    st.entry = script::findings_cache().get({*store, a.shell.controller.document(), doc_rev, *a.catalog, &ui::editor_event_registry(), map}, st.graph);
    if (st.go_to != 0 && a.graph.node(st.go_to) == nullptr) st.go_to = 0;
}

const std::vector<WhyLine>& answer_for(u32 node) {
    State& st = state();
    if (st.answered_for != st.entry.get() || st.answered_node != node) {
        st.answered_for  = st.entry.get();
        st.answered_node = node;
        st.answer        = st.entry ? script::why_not_run(st.entry->findings, node) : std::vector<WhyLine>{};
    }
    return st.answer;
}

u32 added_node(const script::AuthoredGraph& before, const script::AuthoredGraph& after) {
    const auto it = std::ranges::find_if(after.nodes, [&](const script::GraphNode& n) { return before.node(n.id) == nullptr; });
    return it == after.nodes.end() ? 0 : it->id;
}

// Adds the node a fix offers, set up by `finish`, as one undo step, and goes to it.
template <typename Finish>
void add_fix_node(const PanelAccess& a, std::string_view type, const char* label, Finish finish) {
    script::Edit edit = script::add_node(a.graph, *a.catalog, type, a.add_at.x, a.add_at.y);
    u32 id = 0;
    if (edit.graph) {
        id   = added_node(a.graph, *edit.graph);
        edit = finish(*edit.graph, id);
    }
    if (a.commit(a.shell, std::move(edit), label, CommandId{0}, std::nullopt)) state().go_to = id;
}

void attach_to_level(const PanelAccess& a) {
    State& st = state();
    const model::Document&       doc  = a.shell.controller.document();
    const std::optional<ActorId> host = script::level_script_owner(doc);
    if (!host) {
        st.refusal = script::attach_unavailable(doc);
        return;
    }
    auto made = script::ScriptAttachCommand::make(doc, *host, script::ScriptAttachCommand::Direction::Attach, a.shell.session().export_map_name(), st.graph,
                                                  a.graph.instance);
    if (!made.has_value()) {
        st.refusal = made.diagnostics().front().message;
        return;
    }
    persist::AuthoredCommand authored{std::move(made.value()), persist::JournaledCommand{"script.attach", {}}};
    a.shell.controller.submit_command(std::move(authored), "Attach script");
}

void apply_fix(const PanelAccess& a, const WhyLine& line) {
    state().refusal.clear();
    switch (line.fix) {
        case WhyFix::None: break;
        case WhyFix::Attach: attach_to_level(a); break;
        case WhyFix::RemoveNode: {
            const u32 ids[] = {line.node};
            a.commit(a.shell, script::remove_nodes(a.graph, ids), "Remove node", CommandId{0}, std::nullopt);
            break;
        }
        case WhyFix::AddSendEvent: {
            const script::GraphNode* listener = a.graph.node(line.node);
            if (listener == nullptr) break;
            const auto event = std::ranges::find_if(listener->literals, [&](const auto& l) { return l.second.bits == line.event; });
            if (event == listener->literals.end()) break;
            add_fix_node(a, script::kSendEventType, "Add Send Event", [&](const script::AuthoredGraph& g, u32 id) {
                return script::set_literal(g, *a.catalog, id, "event", event->second);
            });
            break;
        }
        case WhyFix::AddSetVariable:
            add_fix_node(a, script::kSetVariableType, "Add Set Variable", [&](const script::AuthoredGraph& g, u32 id) {
                return script::set_node_variable(g, *a.catalog, id, line.variable);
            });
            break;
    }
}

// The fix a line offers, as a button or as a menu item. Each label is spelled out so the agent-parity scan sees it.
bool fix_clicked(WhyFix fix, bool in_menu) {
    switch (fix) {
        case WhyFix::None: return false;
        case WhyFix::Attach: return in_menu ? kit::MenuItem("Attach to the level") : kit::Button("Attach to the level");
        case WhyFix::RemoveNode: return in_menu ? kit::MenuItem("Remove") : kit::Button("Remove");
        case WhyFix::AddSendEvent: return in_menu ? kit::MenuItem("Add Send Event") : kit::Button("Add Send Event");
        case WhyFix::AddSetVariable: return in_menu ? kit::MenuItem("Add Set Variable") : kit::Button("Add Set Variable");
    }
    return false;
}

ImU32 line_colour(const WhyLine& line) {
    return line.kind == WhyKind::NothingStops ? tok::ok : line.stops ? tok::error : tok::warn;
}

void draw_lines(const PanelAccess& a, std::span<const WhyLine> lines, bool in_menu, u32 about) {
    for (std::size_t i = 0; i < lines.size(); ++i) {
        const WhyLine& line = lines[i];
        ImGui::PushID(static_cast<int>(i));
        ImGui::PushTextWrapPos(in_menu ? ImGui::GetCursorPosX() + px(420) : 0.0f);
        ImGui::PushStyleColor(ImGuiCol_Text, to_vec4(line_colour(line)));
        ImGui::Bullet();
        ImGui::PopStyleColor();
        ImGui::SameLine();
        kit::TextUnformatted(kit::text(line.text.c_str()));
        ImGui::PopTextWrapPos();
        const bool elsewhere = line.node != 0 && line.node != about;
        if (elsewhere && (in_menu ? kit::MenuItem("Go to") : kit::Button("Go to"))) state().go_to = line.node;
        if (line.fix != WhyFix::None) {
            if (elsewhere && !in_menu) ImGui::SameLine();
            if (fix_clicked(line.fix, in_menu)) apply_fix(a, line);
        }
        ImGui::PopID();
    }
}

bool ask_why(Shell&) {
    state().asked = true;
    return true;
}
std::string ask_why_unavailable(const Shell&) { return state().selection.size() == 1 ? "" : "Select one node on the Script page first."; }

const ExtCommandRegistration kAskWhy{{"graph.why", "Graph", "Why didn't this run?", "", "kind:graph_finding", ask_why, ask_why_unavailable, nullptr}};

}  // namespace

void node_menu(const PanelAccess& a, u32 node) {
    refresh(a);
    if (!state().entry || !kit::BeginMenu(kit::label("Why didn't this run?"))) return;
    draw_lines(a, answer_for(node), true, node);
    ImGui::EndMenu();
}

void node_badges(const script::AuthoredGraph& g, const script::GraphNode& n, ImVec2 header_min, ImVec2 header_max) {
    State& st = state();
    if (st.go_to == n.id && st.drawn == &g) {
        st.go_to = 0;
        ed::SelectNode(ed::NodeId(n.id));
        ed::NavigateToSelection();
    }
    if (!st.entry || st.entry->graph.get() != &g) return;
    const std::span<const WhyLine> lines = st.entry->findings.of(n.id);
    if (lines.empty()) return;
    const bool   stops  = std::ranges::any_of(lines, &WhyLine::stops);
    const float  radius = (header_max.y - header_min.y) * 0.3f;
    const ImVec2 centre{header_max.x - radius * 1.5f, (header_min.y + header_max.y) * 0.5f};
    ImDrawList*  draw = ImGui::GetWindowDrawList();
    draw->AddCircleFilled(centre, radius, stops ? tok::error : tok::warn);
    const ImVec2 mark = ImGui::CalcTextSize("!");
    kit::AddText(draw, {centre.x - mark.x * 0.5f, centre.y - mark.y * 0.5f}, tok::bg_base, "!");
    if (!ImGui::IsMouseHoveringRect({centre.x - radius, centre.y - radius}, {centre.x + radius, centre.y + radius})) return;
    ed::Suspend();
    ImGui::BeginTooltip();
    ImGui::PushTextWrapPos(px(380));
    for (const WhyLine& line : lines) kit::TextUnformatted(kit::text(line.text.c_str()));
    kit::TextDisabled("Right-click the node and choose Why didn't this run? for everything on the way to it.");
    ImGui::PopTextWrapPos();
    ImGui::EndTooltip();
    ed::Resume();
}

void draw_details_section(const PanelAccess& a) {
    refresh(a);
    State& st = state();
    st.selection.assign(a.selection.begin(), a.selection.end());
    std::size_t found = 0;
    bool        stops = false;
    if (st.entry) {
        for (const WhyLine& line : st.entry->findings.lines) {
            if (line.kind == WhyKind::BuildProblem || line.kind == WhyKind::CheckWarning) continue;   // the Issues card lists those
            ++found;
            stops = stops || line.stops;
        }
    }
    char summary[32];
    std::snprintf(summary, sizeof summary, "%zu found", found);
    const kit::Tone tone = stops ? kit::Tone::Error : found != 0 ? kit::Tone::Warn : kit::Tone::Ok;
    if (kit::BeginCard("graph.why", "Why didn't this run?", {.summary = ui::shown_text(st.entry ? summary : nullptr), .summary_tone = tone, .default_open = true})) {
        if (!st.entry) {
            kit::TextDisabled("This script is shown as the game ships it. Open it as a graph to ask why a step does not run.");
        } else if (a.selection.size() == 1) {
            if (st.asked) ImGui::SetScrollHereY(0.0f);
            draw_lines(a, answer_for(a.selection.front()), false, a.selection.front());
        } else {
            ImGui::PushTextWrapPos(0);
            kit::TextDisabled("Select one node to see what stops it, or right-click it.");
            ImGui::PopTextWrapPos();
        }
        if (!st.refusal.empty()) {
            ImGui::PushTextWrapPos(0);
            kit::TextColored(to_vec4(tok::error), kit::format("%s", st.refusal.c_str()));
            ImGui::PopTextWrapPos();
        }
        if (st.entry && found != 0) {
            kit::SubHeading("In this graph");
            ImGui::PushID("all");
            for (std::size_t i = 0; i < st.entry->findings.lines.size(); ++i) {
                const WhyLine& line = st.entry->findings.lines[i];
                if (line.kind == WhyKind::BuildProblem || line.kind == WhyKind::CheckWarning) continue;
                ImGui::PushID(static_cast<int>(i));
                draw_lines(a, {&line, 1}, false, 0);
                ImGui::PopID();
            }
            ImGui::PopID();
        }
    }
    kit::EndCard();
    st.asked = false;
}

}  // namespace echo::shell::graph_hooks
