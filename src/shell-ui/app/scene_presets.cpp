#include "scene_presets.hpp"

#include <algorithm>
#include <format>
#include <imgui.h>
#include <ui/ux6_parts.hpp>

namespace echo::shell {
namespace {

ScenePreset g_preset = ScenePreset::All;
u64         g_material = 0;
u64         g_material_generation = ~0ull;   // the document the material filter was picked in

u8 preset_roles(ScenePreset preset) {
    switch (preset) {
    case ScenePreset::GameplayOnly: return ui::kRoleGameplay;
    case ScenePreset::Lights:       return ui::kRoleLight;
    case ScenePreset::Sounds:       return ui::kRoleSound;
    case ScenePreset::All:          break;
    }
    return 0;
}

std::vector<ActorId> selected_actors(Shell& s) {
    const ui::Selection& selection = s.controller.selection();
    return {selection.actors().begin(), selection.actors().end()};
}

void log_refusal(Shell& s, std::span<const Diagnostic> diagnostics) {
    for (const Diagnostic& d : diagnostics) log(s, d.severity == Severity::Blocking ? LogLevel::Warning : LogLevel::Info, d.message);
}

}  // namespace

void        set_scene_preset(Shell&, ScenePreset preset) { g_preset = preset; }
ScenePreset scene_preset(const Shell&) { return g_preset; }

void set_scene_material(Shell& s, u64 material) {
    g_material = material;
    g_material_generation = s.controller.document_generation();
}

u64 scene_material(const Shell& s) {
    return g_material_generation == s.controller.document_generation() ? g_material : 0;
}

bool scene_narrowed(const Shell& s) { return g_preset != ScenePreset::All || scene_material(s) != 0; }

bool scene_filter_keeps(Shell& s, u32 index) {
    const u8 wanted = preset_roles(g_preset);
    if (wanted != 0 && !g_mutant_preset_ignored) {
        const std::span<const u8> roles = ui::scene_roles(s.controller);
        if (index >= roles.size() || (roles[index] & wanted) == 0) return false;
    }
    const u64 material = scene_material(s);
    return material == 0 || ui::actor_uses_material(s.controller, index, material);
}

std::string scene_material_name(Shell& s, u64 material) {
    const std::string_view known = s.session().names().lookup(material);
    return known.empty() ? ui::display_symbol(s.session().names(), material) : std::string(known);
}

void group_selection(Shell& s) {
    const std::vector<ActorId> ids = selected_actors(s);
    const Result<std::string>  made = ui::make_group(s.controller, ids);
    if (!made.ok()) {
        log_refusal(s, made.diagnostics());
        return;
    }
    log(s, LogLevel::Info, std::format("Grouped {} object{} as {}. Click it under Groups in the Scene to select them again; Ctrl+Shift+G ungroups.",
                                       ids.size(), ids.size() == 1 ? "" : "s", made.value()));
    log_refusal(s, made.diagnostics());
}

bool selection_grouped(Shell& s) {
    const ui::Selection& selection = s.controller.selection();
    return std::ranges::any_of(selection.actors(), [&](ActorId id) { return !ui::group_of(s.controller, id).empty(); });
}

void ungroup_selection(Shell& s) {
    std::vector<std::string> names;
    for (ActorId id : selected_actors(s)) {
        std::string name = ui::group_of(s.controller, id);
        if (!name.empty() && std::ranges::find(names, name) == names.end()) names.push_back(std::move(name));
    }
    if (names.empty()) {
        log(s, LogLevel::Info, "The selection is not in a group.");
        return;
    }
    for (const std::string& name : names) {
        const Status removed = ui::remove_group(s.controller, name);
        log_refusal(s, removed.diagnostics());
        if (removed.ok()) log(s, LogLevel::Info, "Ungrouped " + name + ". The objects stay where they are.");
    }
}

void select_group(Shell& s, std::string_view name) {
    const std::vector<ActorId> ids = ui::group_members(s.controller, name);
    if (ids.empty()) {
        log(s, LogLevel::Info, "None of " + std::string(name) + "'s objects are in this level any more.");
        return;
    }
    s.controller.select(ids, ui::SelectMode::Replace);
}

void select_similar(Shell& s, ui::SimilarBy by) {
    const std::vector<ActorId> of = selected_actors(s);
    if (of.empty()) {
        log(s, LogLevel::Info, "Select an object first. Select all like this then picks every object like it.");
        return;
    }
    const std::vector<ActorId> ids = ui::similar_actors(s.controller, of, by);
    if (ids.empty()) {
        log(s, LogLevel::Info, by == ui::SimilarBy::Material ? "The selection draws no material the editor can match." : "Nothing else is like the selection.");
        return;
    }
    s.controller.select(ids, ui::SelectMode::Replace);
    log(s, LogLevel::Info, std::format("Selected {} object{} {}.", ids.size(), ids.size() == 1 ? "" : "s",
                                       by == ui::SimilarBy::Material ? "that share a material with the selection" : "of the same type and model"));
}

void handle_scene_keys(Shell& s) {
    if (!s.session().is_open()) return;
    if (new_layout()) {
        const ui::Selection& picked = s.controller.selection();
        const std::vector<ActorId> actors(picked.actors().begin(), picked.actors().end());
        const std::vector<LightId> lights(picked.lights().begin(), picked.lights().end());
        if (actors.empty() && lights.empty()) return;
        if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_G)) (void)new_folder(s, ObjectIds{actors, lights});
        if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiMod_Shift | ImGuiKey_G)) take_out_of_folder(s, ObjectIds{actors, lights});
        return;
    }
    if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_G)) group_selection(s);
    if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiMod_Shift | ImGuiKey_G)) ungroup_selection(s);
}

}  // namespace echo::shell
