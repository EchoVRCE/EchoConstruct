// Gamemode > Match flow & UI > Own values (FW design 2.4): the mode's own values, who uses them, Add and Remove; the
// OwnValueDeclare fix; and --selftest-fw-values, which drives the table by real clicks.
#include "gamemode_page.hpp"
#include "graph_panel.hpp"
#include "panels.hpp"
#include "screens_page.hpp"
#include "selftest_registry.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"

#include <ui/controller.hpp>
#include <ui/evidence_gate.hpp>
#include <ui/fix_registry.hpp>
#include <ui/gamemode_build.hpp>
#include <ui/gamemode_screen.hpp>
#include <ui/gamemode_view.hpp>
#include <ui/session.hpp>
#include <ui/shell_layout.hpp>
#include <ui/value_sources.hpp>

#include <echo/scripting/graph_commands.hpp>
#include <echo/scripting/published_values.hpp>
#include <imgui.h>

#include <algorithm>
#include <chrono>
#include <optional>
#include <cstdio>
#include <string>
#include <tuple>
#include <vector>

namespace echo::shell {

namespace md = model::mode;
namespace values = ui::values;

using NamedPoint = std::pair<std::string, std::pair<float, float>>;

struct OwnValuesProbe {
    float add_x{}, add_y{}, confirm_x{}, confirm_y{};
    std::vector<NamedPoint> remove_at;   // own value name -> its Remove button
    std::vector<NamedPoint> graph_at;    // own value name -> its Add to the open graph button
    bool        dialog_drawn{};
    std::string problem;
};

namespace {

struct OwnRow {
    std::string name, node_class, kind, users;
};

OwnValuesProbe g_probe;
std::string    g_problem;
bool           g_open_add{};
char           g_name[41]{};
int            g_kind{};   // 0 whole number, 1 decimal

std::pair<float, float> item_centre() {
    const ImVec2 lo = ImGui::GetItemRectMin(), hi = ImGui::GetItemRectMax();
    return {(lo.x + hi.x) * 0.5f, (lo.y + hi.y) * 0.5f};
}

// Rebuilt only when the mode changes: the users column walks every part.
const std::vector<OwnRow>& own_rows(const md::ModeSpec& spec) {
    static md::ModeSpec        seen;
    static bool                built{};
    static std::vector<OwnRow> rows;
    if (built && spec == seen) return rows;
    seen  = spec;
    built = true;
    rows.clear();
    for (const md::OwnValue& own : spec.own_values) {
        std::string users;
        for (const std::string& u : values::own_value_users(spec, own.name)) users += (users.empty() ? "" : ", ") + u;
        rows.push_back({own.name, own.node_class, std::string(values::own_kind_title(own.node_class)), users.empty() ? "nothing yet" : users});
    }
    return rows;
}

std::string free_name(const md::ModeSpec& spec) {
    for (u32 n = 1;; ++n) {
        std::string name = "value_" + std::to_string(n);
        if (std::ranges::find(spec.own_values, name, &md::OwnValue::name) == spec.own_values.end()) return name;
    }
}

void report(const Status& done) {
    g_problem = done.ok() || done.diagnostics().empty() ? std::string() : done.diagnostics().front().message;
    g_probe.problem = g_problem;
}

void draw_add_dialog(Shell& s) {
    if (g_open_add) {
        ImGui::OpenPopup("Add own value");
        g_open_add = false;
    }
    g_probe.dialog_drawn = false;
    if (!kit::BeginPopupModal(kit::label("Add own value"), nullptr, ImGuiWindowFlags_AlwaysAutoResize)) return;
    g_probe.dialog_drawn = true;
    std::string name = g_name;
    if (text_field(kit::label("Name"), name)) std::snprintf(g_name, sizeof g_name, "%s", name.c_str());
    kit::RadioButton("Whole number", &g_kind, 0);
    ImGui::SameLine();
    kit::RadioButton("Decimal", &g_kind, 1);
    const bool valid = script::valid_own_name(g_name);
    kit::BeginDisabled(!valid, "why.value.name_invalid");
    if (kit::Button("Add", kit::Kind::Primary, kit::Size::Sm)) {
        report(values::declare_own_value(s.controller, g_name, g_kind == 1 ? "R15NetReal" : "R15NetInt"));
        ImGui::CloseCurrentPopup();
    }
    kit::EndDisabled();
    std::tie(g_probe.confirm_x, g_probe.confirm_y) = item_centre();
    if (!valid && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        kit::SetTooltip("1 to 40 lower-case letters, digits or _, starting with a letter.");
    }
    ImGui::SameLine();
    if (kit::Button("Cancel", kit::Kind::Secondary, kit::Size::Sm)) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

Status declare_unwritten(ui::EditorController& c, const ui::PreflightFinding& finding) {
    const md::ModeSpec            spec = c.session().mode_spec();
    const script::StarterLibrary* lib  = ui::gamemode::mode_starter_library();
    if (lib == nullptr) return Status(std::vector{Diagnostic{Severity::Blocking, "GM.PAGE.LIBRARY", "The pattern library did not load.", {}, {}}});
    std::vector<std::pair<std::string, std::string>> missing;   // name, class
    for (const md::ModePart& part : spec.parts) {
        if (finding.part != 0 && part.id != finding.part) continue;
        const script::Starter* pattern = lib->find_pattern(part.pattern);
        if (pattern == nullptr) continue;
        for (const script::StarterParam& p : pattern->params) {
            const auto arg = std::ranges::find(part.args, p.name, &md::PartArg::name);
            if (p.value_class.empty() || arg == part.args.end() || !arg->literal.starts_with("own:")) continue;
            std::string name;
            if (const auto text = arg->literal.text_form()) name = std::string(text->substr(4));
            const bool known = std::ranges::find(spec.own_values, name, &md::OwnValue::name) != spec.own_values.end() ||
                               std::ranges::find(missing, name, &std::pair<std::string, std::string>::first) != missing.end();
            if (!known && script::valid_own_name(name)) missing.emplace_back(name, p.value_class);
        }
    }
    if (missing.empty()) return Status(std::vector{Diagnostic{Severity::Blocking, "GM.OWN.NOTHING", "Every own value these parts show is declared already.", {}, {}}});
    for (auto& [name, node_class] : missing) {
        const Status done = values::declare_own_value(c, name, node_class);
        if (!done.ok()) return done;
    }
    return Status{};
}

const ui::KnownFixRegistration   kOwnUnwrittenFix{"GM.PART.VALUE_OWN_UNWRITTEN", ui::PreflightFix::OwnValueDeclare, "Declare it under Own values"};
const ui::FixHandlerRegistration kOwnDeclareHandler{ui::PreflightFix::OwnValueDeclare, declare_unwritten, ui::FixSafety::Safe};

}  // namespace

OwnValuesProbe& own_values_probe() { return g_probe; }

void draw_own_values(Shell& s) {
    kit::SubHeading("Own values");
    const md::ModeSpec& spec = s.session().mode_spec();
    kit::TextWrapped("Values this mode keeps itself, written by your own script or a counter part, and shown on screens like the published ones.");
    g_probe.remove_at.clear();
    g_probe.graph_at.clear();
    const std::vector<OwnRow>& rows = own_rows(spec);
    if (rows.empty()) {
        kit::TextDisabled("No own values yet.");
    } else if (ImGui::BeginTable("##own_values", 4, ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_RowBg)) {
        kit::TableSetupColumn(kit::label("Name"));
        kit::TableSetupColumn(kit::label("Kind"));
        kit::TableSetupColumn(kit::label("Used by"));
        kit::TableSetupColumn(kit::label("##actions"), ImGuiTableColumnFlags_WidthFixed);
        ImGui::TableHeadersRow();
        const bool no_graph = graph_panel_view().current.empty();
        for (const OwnRow& row : rows) {
            ImGui::PushID(row.name.c_str());
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            kit::TextUnformatted(kit::text(row.name.c_str()));
            ImGui::TableNextColumn();
            kit::TextUnformatted(kit::text(row.kind.c_str()));
            ImGui::TableNextColumn();
            kit::TextWrapped(kit::format("%s", row.users.c_str()));
            ImGui::TableNextColumn();
            kit::BeginDisabled(no_graph, "why.value.no_graph");
            if (kit::Button("Add to the open script", kit::Kind::Secondary, kit::Size::Sm)) {
                const script::Literal hash{.type = script::PinType::Symbol, .bits = script::own_value_hash(row.name, std::nullopt)};
                graph_panel_add_node(row.node_class, {{"name", hash}});
            }
            kit::EndDisabled();
            g_probe.graph_at.emplace_back(row.name, item_centre());
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                if (no_graph) kit::SetTooltip("Open a script first.");
                else kit::SetTooltip(kit::format("Adds a %s node that reads %s.", row.node_class.c_str(), row.name.c_str()));
            }
            ImGui::SameLine();
            if (kit::Button("Remove", kit::Kind::Secondary, kit::Size::Sm)) report(values::remove_own_value(s.controller, row.name));
            g_probe.remove_at.emplace_back(row.name, item_centre());
            if (ImGui::IsItemHovered()) kit::SetTooltip(kit::format("Removing is refused while a part uses it: %s", row.users.c_str()));
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    if (kit::Button("Add value...", kit::Kind::Secondary, kit::Size::Sm)) {
        const std::string name = free_name(spec);
        std::snprintf(g_name, sizeof g_name, "%s", name.c_str());
        g_kind     = 0;
        g_open_add = true;
    }
    std::tie(g_probe.add_x, g_probe.add_y) = item_centre();
    draw_add_dialog(s);
    if (!g_problem.empty()) kit::TextWrapped(kit::format("%s", g_problem.c_str()));
}

namespace {

}  // namespace

}  // namespace echo::shell
