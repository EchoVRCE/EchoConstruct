#include "find_replace.hpp"

#include <algorithm>
#include <chrono>
#include <span>
#include <string>
#include <vector>

#include <imgui.h>
#include <echo/mcp/main_queue.hpp>
#include <ui/find_index.hpp>
#include <ui/shell_layout.hpp>

#include "agent/bridge.hpp"
#include "agent/row_source.hpp"
#include "agent/tools.hpp"
#include "shell.hpp"
#include "theme.hpp"
#include "ui_kit.hpp"
#include "ui_mode.hpp"
#include "kit_imgui.hpp"

namespace echo::shell {
namespace {

using Clock = std::chrono::steady_clock;

constexpr auto kDebounce = std::chrono::milliseconds(150);
constexpr int  kMaxRows  = 500;

struct FindState {
    bool                     open{}, focus{};
    char                     text[128]{};
    char                     with[128]{};
    char                     pattern[128]{"Object ##"};
    int                      start{1};
    ui::FindScope            scope{ui::FindScope::Names};
    std::string              queried;   // what `hits` answers
    ui::FindScope            queried_scope{ui::FindScope::Names};
    ui::FindIndex::Key       queried_key{};
    Clock::time_point        typed_at{};
    bool                     dirty{};
    std::vector<ui::FindHit> hits;
    std::string              status;
};
FindState g_find;

void requery(const ui::EditorController& c) {
    const ui::FindIndex& index = ui::find_index(c);
    g_find.hits          = ui::query(index, g_find.text, g_find.scope);
    g_find.queried       = g_find.text;
    g_find.queried_scope = g_find.scope;
    g_find.queried_key   = index.key;
    g_find.dirty         = false;
}

// The edit runs as one ec_edit batch, the same op the assistant calls: one undo step.
void run(Shell& s, mcp::Json op, const char* label) {
    if (s.controller.edit_locked()) {
        g_find.status = "The assistant is applying an edit; try again when it finishes.";
        return;
    }
    mcp::Json ops = mcp::Json::array();
    ops.push(std::move(op));
    mcp::Json batch = mcp::Json::object();
    batch.set("label", mcp::Json(std::string(label)));
    batch.set("ops", std::move(ops));
    mcp::MainQueue        queue;
    agent::Bridge         bridge(s.controller, queue);
    const mcp::ToolResult result = agent::run_edit(bridge, batch.dump());
    const mcp::Json       reply  = mcp::Json::parse(result.json).value_or(mcp::Json::object());
    g_find.status.clear();
    if (result.is_error || !reply["ok"].as_bool(false)) {
        g_find.status = reply["message"].is_string() ? reply["message"].as_string() : std::string(kNoReason);
        log(s, LogLevel::Warning, g_find.status);
    }
    for (const mcp::Json& o : reply["ops"].items()) {
        for (const mcp::Json& w : o["warnings"].items()) {
            if (w.is_string()) log(s, LogLevel::Info, w.as_string());
        }
    }
    g_find.dirty = true;
}

std::vector<ActorId> hit_actors() {
    std::vector<ActorId> ids;
    for (const ui::FindHit& h : g_find.hits) {
        if (ids.empty() || ids.back() != h.entry->actor) ids.push_back(h.entry->actor);
    }
    return ids;
}

mcp::Json handles_of(const Shell& s, const std::vector<ActorId>& ids) {
    agent::scope_handles_to_map(s.controller);
    mcp::Json out = mcp::Json::array();
    for (ActorId id : ids) {
        if (const model::Actor* a = model::find_actor(s.controller.document(), id)) out.push(mcp::Json(agent::handle_of(*a)));
    }
    return out;
}

const char* scope_key(ui::FindScope scope) {
    switch (scope) {
    case ui::FindScope::All: return "all";
    case ui::FindScope::Names: return "names";
    case ui::FindScope::Models: return "models";
    case ui::FindScope::Materials: return "materials";
    case ui::FindScope::Events: return "events";
    }
    return "all";
}

void draw_hits(Shell& s) {
    if (g_find.hits.empty()) {
        kit::TextDisabled(kit::format("%s", g_find.queried.find_first_not_of(' ') == std::string::npos ? "Type a name to look for." : "Nothing matches."));
        return;
    }
    kit::Text(kit::format("%zu found", g_find.hits.size()));
    if (!ImGui::BeginTable("##find_hits", 4, ImGuiTableFlags_ScrollY | ImGuiTableFlags_RowBg, ImVec2(0, 260))) return;
    kit::TableSetupColumn(kit::label("Found"));
    kit::TableSetupColumn(kit::label("Object"));
    kit::TableSetupColumn(kit::label("Where"));
    kit::TableSetupColumn(kit::label("##go"), ImGuiTableColumnFlags_WidthFixed);
    ImGui::TableHeadersRow();
    ImGuiListClipper clipper;
    clipper.Begin(std::min(static_cast<int>(g_find.hits.size()), kMaxRows));
    while (clipper.Step()) {
        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
            const ui::FindEntry& e = *g_find.hits[static_cast<std::size_t>(i)].entry;
            ImGui::PushID(i);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            kit::TextUnformatted(kit::text(e.text.c_str()));
            if (!e.why_not.empty() && ImGui::IsItemHovered()) kit::SetTooltip(kit::format("Find only: %s", e.why_not.c_str()));
            ImGui::TableNextColumn();
            kit::TextUnformatted(kit::text(e.object.c_str()));
            if (e.hidden) {
                ImGui::SameLine();
                kit::TextDisabled("(hidden)");
            }
            if (e.locked) {
                ImGui::SameLine();
                kit::TextDisabled("(locked)");
            }
            ImGui::TableNextColumn();
            kit::TextUnformatted(kit::text(e.field.c_str()));
            ImGui::TableNextColumn();
            if (kit::Button("Go to", kit::Kind::Secondary, kit::Size::Sm)) {
                const ActorId one[] = {e.actor};
                s.controller.select(one, ui::SelectMode::Replace);
            }
            item_tooltip("find.go_to");
            ImGui::PopID();
        }
    }
    ImGui::EndTable();
    if (g_find.hits.size() > static_cast<std::size_t>(kMaxRows)) kit::TextDisabled(kit::format("Showing the first %d.", kMaxRows));
}

void draw_body(Shell&);

const WindowRegistration kFindWindow({.id = "find_replace", .title = "Find and replace", .size = {640, 0}, .body = draw_body});

}  // namespace

void open_find_replace(Shell& s) {
    g_find.focus = true;
    g_find.dirty = true;
    if (new_layout()) open_window(s, "find_replace");
    else g_find.open = true;
}

const char* find_replace_unavailable_reason(const Shell& s) {
    return s.controller.session().is_open() ? nullptr : "Open a level or project to find and replace in it.";
}

void draw_find_replace(Shell& s) {
    if (!g_find.open) return;
    if (find_replace_unavailable_reason(s) != nullptr) {
        g_find.open = false;
        return;
    }
    ImGui::SetNextWindowSize(ImVec2(620, 0), ImGuiCond_FirstUseEver);
    if (!kit::Begin(kit::label("Find and replace"), &g_find.open, ImGuiWindowFlags_NoCollapse)) {
        ImGui::End();
        return;
    }
    draw_body(s);
    ImGui::End();
}

namespace {

void draw_body(Shell& s) {
    if (const char* why = find_replace_unavailable_reason(s)) return kit::TextWrapped(kit::text(why));
    if (g_find.focus) ImGui::SetKeyboardFocusHere();
    g_find.focus = false;
    if (kit::InputTextWithHint(kit::label("##find_text"), "Find (plain text, any case)", g_find.text, sizeof g_find.text)) {
        g_find.typed_at = Clock::now();
        g_find.dirty    = true;
    }
    item_tooltip("find.text");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(130);
    if (kit::BeginCombo(kit::label("##find_scope"), kit::opt_text(std::string(ui::find_scope_noun(g_find.scope)).c_str()))) {
        for (ui::FindScope scope : {ui::FindScope::Names, ui::FindScope::Models, ui::FindScope::Materials, ui::FindScope::Events, ui::FindScope::All}) {
            if (kit::Selectable(kit::label(std::string(ui::find_scope_noun(scope)).c_str()), scope == g_find.scope)) {
                g_find.scope = scope;
                g_find.dirty = true;
                g_find.typed_at = {};
            }
        }
        ImGui::EndCombo();
    }
    item_tooltip("find.scope");
    kit::TextDisabled("Plain text: * and ? match themselves. Hidden and locked objects are included.");

    // A keystroke waits out the debounce; an edit (the index key moved) re-runs the query at once.
    const ui::FindIndex& index = ui::find_index(s.controller);
    const bool settled = Clock::now() - g_find.typed_at >= kDebounce;
    if ((g_find.dirty && settled) || !(index.key == g_find.queried_key)) requery(s.controller);

    const bool can_replace = g_find.queried_scope == ui::FindScope::Names || g_find.queried_scope == ui::FindScope::Models ||
                             g_find.queried_scope == ui::FindScope::Materials;
    kit::InputTextWithHint(kit::label("##find_with"), "Replace with", g_find.with, sizeof g_find.with);
    item_tooltip("find.with");
    ImGui::SameLine();
    kit::BeginDisabled(!can_replace || g_find.hits.empty(), "why.find.cannot_replace");
    if (kit::Button("Replace all")) {
        mcp::Json op = mcp::Json::object();
        op.set("op", mcp::Json(std::string("find.replace")));
        op.set("text", mcp::Json(g_find.queried));
        op.set("with", mcp::Json(std::string(g_find.with)));
        op.set("scope", mcp::Json(std::string(scope_key(g_find.queried_scope))));
        run(s, std::move(op), "Find and replace");
    }
    item_tooltip("find.replace_all");
    kit::EndDisabled();
    if (!can_replace) kit::TextDisabled("Pick Names, Models or Materials to replace: a replace changes one kind at a time. Event names are find only.");

    draw_hits(s);

    kit::SubHeading("Batch rename");
    ImGui::SetNextItemWidth(220);
    kit::InputText(kit::label("##rename_pattern"), g_find.pattern, sizeof g_find.pattern);
    item_tooltip("find.rename_pattern");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(90);
    kit::InputInt(kit::label("##rename_start"), &g_find.start);
    item_tooltip("find.rename_start");
    if (g_find.start < 0) g_find.start = 0;
    const std::span<const ActorId> selected = s.controller.selection().actors();
    const auto rename = [&](const std::vector<ActorId>& ids) {
        mcp::Json op = mcp::Json::object();
        op.set("op", mcp::Json(std::string("find.rename")));
        op.set("ids", handles_of(s, ids));
        op.set("name", mcp::Json(std::string(g_find.pattern)));
        op.set("start", mcp::Json(static_cast<u64>(g_find.start)));
        run(s, std::move(op), "Batch rename");
    };
    ImGui::SameLine();
    kit::BeginDisabled(selected.empty() || g_find.pattern[0] == '\0', "why.find.rename_selected");
    if (kit::Button("Rename selected")) rename(std::vector<ActorId>(selected.begin(), selected.end()));
    item_tooltip("find.rename_selected");
    kit::EndDisabled();
    ImGui::SameLine();
    kit::BeginDisabled(g_find.hits.empty() || g_find.pattern[0] == '\0', "why.find.rename_found");
    if (kit::Button("Rename found")) rename(hit_actors());
    item_tooltip("find.rename_found");
    kit::EndDisabled();
    kit::TextDisabled("## is the number (Object ## gives Object 01, Object 02, ...), in Scene list order.");
    if (!g_find.status.empty()) kit::TextWrapped(kit::format("%s", g_find.status.c_str()));
}

}  // namespace

}  // namespace echo::shell
