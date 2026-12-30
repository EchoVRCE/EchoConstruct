#include "spawn_chip.hpp"

#include <cstdio>
#include <vector>

#include "panels.hpp"
#include "shell.hpp"
#include "theme.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"

namespace echo::shell {
namespace {

using model::gameplay::Team;

struct TeamCount {
    const model::Document* document{};
    u64                    generation{~u64{}};
    std::vector<ActorId>   blue, orange;
};
TeamCount g_count;

const TeamCount& counted(const Shell& s) {
    const model::Document& doc = s.controller.document();
    const u64              generation = s.controller.document_generation();
    if (g_count.document == &doc && g_count.generation == generation) return g_count;
    g_count.document = &doc;
    g_count.generation = generation;
    g_count.blue.clear();
    g_count.orange.clear();
    for (const model::gameplay::Spawn& spawn : model::gameplay::read_gameplay(doc).spawns) {
        if (spawn.kind != model::gameplay::SpawnKind::Team) continue;
        if (spawn.team == Team::Blue) g_count.blue.push_back(spawn.actor);
        else if (spawn.team == Team::Orange) g_count.orange.push_back(spawn.actor);
    }
    return g_count;
}

// One team's half of the chip; returns its width.
f32 team_part(Shell& s, ImVec2 at, Team team, const char* name, ImU32 colour) {
    const std::size_t n = team_spawns(s, team).size();
    char              text[48];
    if (n == 0) std::snprintf(text, sizeof text, "%s: none", name);
    else std::snprintf(text, sizeof text, "%s: %zu spawn%s", name, n, n == 1 ? "" : "s");
    const ImVec2 pad(px(8), px(4));
    const ImVec2 size = ImGui::CalcTextSize(text);
    const ImVec2 box(size.x + pad.x * 2, size.y + pad.y * 2);
    ImDrawList*  draw = ImGui::GetWindowDrawList();
    draw->AddRectFilled(at, ImVec2(at.x + box.x, at.y + box.y), (tok::bg_base & 0x00FFFFFF) | 0xC0000000, px(4));
    kit::AddText(draw, ImVec2(at.x + pad.x, at.y + pad.y), n == 0 ? tok::warn : colour, kit::gated_text(text));

    ImGui::SetCursorScreenPos(at);
    ImGui::PushID(static_cast<int>(team));
    if (ImGui::InvisibleButton("Select team spawns", box)) {
        if (n == 0) show_panel("Gamemode");
        else select_team_spawns(s, team);
    }
    ImGui::PopID();
    if (ImGui::IsItemHovered()) {
        kit::SetTooltip(kit::format(n == 0 ? "This team has no spawn points. Click to open the Gamemode setup and add some."
                                 : "Click to select this team's spawn points."));
    }
    return box.x;
}

}  // namespace

std::span<const ActorId> team_spawns(const Shell& s, Team team) {
    const TeamCount& count = counted(s);
    if (team == Team::Blue) return count.blue;
    if (team == Team::Orange) return count.orange;
    return {};
}

void select_team_spawns(Shell& s, Team team) {
    const std::span<const ActorId> spawns = team_spawns(s, team);
    s.controller.select(spawns, ui::SelectMode::Replace);
}

void draw_spawn_chip(Shell& s, ImVec2 at) {
    const ImVec2 restore = ImGui::GetCursorScreenPos();
    const f32    blue = team_part(s, at, Team::Blue, "Blue", tok::team_blue);
    team_part(s, ImVec2(at.x + blue + px(6), at.y), Team::Orange, "Orange", tok::team_orange);
    ImGui::SetCursorScreenPos(restore);
}

}  // namespace echo::shell
