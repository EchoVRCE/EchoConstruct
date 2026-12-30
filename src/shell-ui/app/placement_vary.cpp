#include "placement_vary.hpp"

#include <random>
#include <utility>

#include <imgui.h>
#include <ImGuizmo.h>   // needs imgui.h first

#include "add_catalog.hpp"
#include "theme.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"
#include "vertex_snap.hpp"

namespace echo::shell {
namespace {

bool g_options_open = false;

VaryRng& session_rng() {
    static VaryRng rng{(static_cast<u64>(std::random_device{}()) << 32) ^ std::random_device{}()};
    return rng;
}

}  // namespace

PlacementVary& placement_vary(Shell&) { return placement_vary_state(); }

PlacementVariation next_variation(Shell& s, const AddPlace& place) { return next_variation(s, place, AddItem::Props); }

PlacementVariation next_variation(Shell&, const AddPlace& place, AddItem item) {
    return vary_placement(placement_vary_state(), session_rng(), place, item);
}

u64 placement_vary_seed() { return session_rng().seed(); }

bool vertex_snap_held(const Shell&) {
    return ImGuizmo::IsUsing() && !ImGui::GetIO().WantTextInput && ImGui::IsKeyDown(ImGuiKey_V);
}

void open_placement_options(Shell&) { g_options_open = true; }

const char* placement_options_unavailable_reason(const Shell&) { return nullptr; }

void draw_placement_options(Shell&) {
    if (!g_options_open) return;
    ImGui::SetNextWindowPos(ImGui::GetIO().MousePos, ImGuiCond_Appearing);
    const ImGuiWindowFlags flags = ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings;
    if (!kit::Begin(kit::label("Placement options###placement_options"), &g_options_open, flags)) {
        ImGui::End();
        return;
    }
    PlacementVary& v = placement_vary_state();
    kit::Checkbox(kit::label("Random turn"), &v.random_turn);
    item_tooltip("placement.random_turn");
    kit::BeginDisabled(!v.random_turn, "why.placement.turn_off");
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 8.f);
    kit::DragFloat(kit::label("Turn step"), &v.turn_step_deg, 1.f, 0.f, 180.f, kit::opt_text(v.turn_step_deg > 0.f ? "%.0f\xc2\xb0" : "any angle"),
                     ImGuiSliderFlags_AlwaysClamp);
    item_tooltip("placement.turn_step");
    kit::EndDisabled();

    kit::Checkbox(kit::label("Random size"), &v.random_size);
    item_tooltip("placement.random_size");
    kit::BeginDisabled(!v.random_size, "why.placement.size_off");
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 8.f);
    kit::DragFloat(kit::label("Smallest"), &v.size_min, 0.01f, 0.01f, 100.f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
    // Swapped on release, not mid-drag, where the dragged field would jump to the other value.
    bool released = ImGui::IsItemDeactivatedAfterEdit();
    item_tooltip("placement.size_min");
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 8.f);
    kit::DragFloat(kit::label("Largest"), &v.size_max, 0.01f, 0.01f, 100.f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
    released = ImGui::IsItemDeactivatedAfterEdit() || released;
    item_tooltip("placement.size_max");
    if (released && v.size_min > v.size_max) std::swap(v.size_min, v.size_max);
    kit::EndDisabled();

    kit::Checkbox(kit::label("Align to surface"), &v.align_to_surface);
    item_tooltip("placement.align");
    kit::TextDisabled(kit::format("%s", ui_text("placement.vertex_snap_hint")));
    if (kit::Button("Reset")) v = PlacementVary{};
    item_tooltip("placement.reset");
    ImGui::End();
}

}  // namespace echo::shell
