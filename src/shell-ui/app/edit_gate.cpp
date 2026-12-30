#include "edit_gate.hpp"

#include <echo/foundation/primitives.hpp>
#include <algorithm>
#include <cstdio>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

#include <imgui.h>

#include <ui/controller.hpp>
#include <ui/session.hpp>

#include "feedback_probe.hpp"
#include "panels.hpp"
#include "selftest_registry.hpp"
#include "shell.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"

namespace echo::shell {
namespace {

constexpr const char* kNoMapReason = "Open a map to edit it.";
constexpr const char* kAgentReason = "The assistant is applying changes. They finish in a moment, or press Cancel on its bar.";

// Must-fail arms of --selftest-edit-gate (--gate-mutant draw-body / allow-by-default).
bool g_mutant_draw_body = false;
bool g_mutant_allow_by_default = false;

struct GateTables {
    std::vector<std::string> panels;     // sorted PanelSpec ids that work with no map
    std::vector<std::string> commands;   // sorted CommandInfo::text_key values that run with no map
    std::string              errors;     // unknown keys and unreadable files, logged once
    bool                     errors_logged{};
};

std::vector<std::string> read_keys(const std::filesystem::path& path, std::string& errors) {
    std::vector<std::string> keys;
    std::ifstream            in(path, std::ios::binary);
    if (!in) {
        errors += "The editor's table " + echo::path_utf8(path.filename()) + " is missing, so every command waits for a map.\n";
        return keys;
    }
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line.front() == '#') continue;
        keys.push_back(line.substr(0, line.find('\t')));
    }
    std::ranges::sort(keys);
    return keys;
}

// Loaded once, at the first gate question: the panels register during static initialisation, so by then every
// PanelSpec id exists to check the table against.
GateTables load_tables() {
    GateTables     t;
    const auto dir = ui::executable_dir() / "data" / "ui";
    t.panels = read_keys(dir / "panels_without_level.tsv", t.errors);
    t.commands = read_keys(dir / "commands_without_level.tsv", t.errors);
    for (const std::string& key : t.panels) {
        const auto known = std::ranges::any_of(registered_panels(), [&](const PanelSpec* p) { return key == p->id; });
        if (!known) t.errors += "panels_without_level.tsv names \"" + key + "\", which is no panel.\n";
    }
    for (const std::string& key : t.commands) {
        const auto known = std::ranges::any_of(command_table(), [&](const CommandInfo& c) { return c.text_key != nullptr && key == c.text_key; });
        if (!known) t.errors += "commands_without_level.tsv names \"" + key + "\", which is no command.\n";
    }
    return t;
}

GateTables& tables() {
    static GateTables t = load_tables();
    return t;
}

bool listed(const std::vector<std::string>& keys, std::string_view key) {
    const bool found = std::ranges::binary_search(keys, key, std::less<>{});
    return g_mutant_allow_by_default ? !found : found;
}

bool g_agent_applying = false;

struct QueuedEdit {
    std::string                       key, label;
    std::function<void(Shell&)>       run;
    std::function<bool(const Shell&)> ready;
    bool                              had_map{};
    u64                               generation{};
};

std::vector<QueuedEdit> g_queue;

bool map_open(const Shell& s) { return s.controller.session().is_open(); }

void draw_empty_state(Shell& s) {
    kit::EmptyState(ICON_LC_FOLDER_OPEN, ui::shown_text(kNoMapReason), "Open a map you made, or start a new one.");
    if (kit::Button("Open map...", kit::Kind::Primary)) run_command(s, Command::OpenProject);
    ImGui::SameLine();
    if (kit::Button("New map...")) run_command(s, Command::NewFromTemplate);
}

void draw_queue_chips() {
    if (g_queue.empty()) return;
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + px(16), vp->WorkPos.y + vp->WorkSize.y - px(16)), ImGuiCond_Always, ImVec2(0.f, 1.f));
    ImGui::SetNextWindowBgAlpha(0.85f);
    constexpr ImGuiWindowFlags kFlags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings |
                                        ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoDocking;
    if (kit::Begin(kit::label("##edit_queue"), nullptr, kFlags)) {
        for (const QueuedEdit& q : g_queue) kit::ChipF(kit::Tone::Neutral, "Waiting: %s", q.label.c_str());
    }
    ImGui::End();
}

}  // namespace

const char* edit_unavailable_reason(const Shell& s) {
    if (g_agent_applying) return kAgentReason;
    if (!map_open(s)) return kNoMapReason;
    return nullptr;
}

const char* command_unavailable_reason(const Shell& s, Command id) {
    const char* key = command_info(id).text_key;
    if (key != nullptr && listed(tables().commands, key)) return nullptr;
    return edit_unavailable_reason(s);
}

bool panel_works_without_level(std::string_view panel_id) { return listed(tables().panels, panel_id); }

PanelHost panel_host(const Shell& s, std::string_view panel_id) {
    if (panel_works_without_level(panel_id)) return PanelHost::Body;
    if (!map_open(s)) return PanelHost::EmptyState;
    return g_agent_applying ? PanelHost::DisabledBody : PanelHost::Body;
}

void draw_panel_contents(Shell& s, const PanelSpec& spec) {
    switch (g_mutant_draw_body ? PanelHost::Body : panel_host(s, spec.id)) {
        case PanelHost::Body: spec.body(s); return;
        case PanelHost::EmptyState: draw_empty_state(s); return;
        case PanelHost::DisabledBody:
            kit::BeginBanner(kit::Tone::Info, ui::shown_text(kAgentReason));
            kit::EndBanner();
            kit::BeginDisabled(true, "why.edit.gated");
            spec.body(s);
            kit::EndDisabled();
            return;
    }
}

void tick_edit_queue(Shell& s) {
    GateTables& t = tables();
    if (!t.errors_logged) {
        t.errors_logged = true;
        if (!t.errors.empty()) log(s, LogLevel::Warning, t.errors);
    }
    const bool open = map_open(s);
    const u64  generation = s.controller.session().generation();
    // Ready work is taken out before it runs: a run may queue more work, or open another map.
    std::vector<QueuedEdit> due;
    for (auto q = g_queue.begin(); q != g_queue.end();) {
        if (q->had_map && (!open || q->generation != generation)) {
            log(s, LogLevel::Info, "Cancelled: the map closed before \"" + q->label + "\" could run.");
            q = g_queue.erase(q);
        } else if (edit_unavailable_reason(s) == nullptr && (!q->ready || q->ready(s))) {
            due.push_back(std::move(*q));
            q = g_queue.erase(q);
        } else {
            ++q;
        }
    }
    for (QueuedEdit& q : due) q.run(s);
    draw_queue_chips();
}

namespace {

}  // namespace
}  // namespace echo::shell
