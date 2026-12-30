// The Inspector's Blockout section: an editor-made shape's parameters. A value is applied when its widget is let go,
// so a drag regenerates the mesh once, as one undo step, and never per frame.
#include <imgui.h>

#include <algorithm>
#include <optional>
#include <string>

#include <ui/blockout.hpp>
#include <ui/controller.hpp>
#include <ui/inspect.hpp>
#include "editor_kit.hpp"
#include "../kit_imgui.hpp"

namespace echo::ui::inspect {
using namespace editor_kit;
namespace {

struct Draft {
    u32            actor{~0u};
    BlockoutParams params;
};
Draft       g_draft;   // the values while a widget is held
u32         g_refusal_actor = ~0u;
std::string g_refusal;
bool        g_snap = true;
f32         g_grid = 0.25f;

void apply(ActorContext& ctx, const std::string& name, const BlockoutParams& next) {
    const Status status = set_blockout(ctx.controller(), name, g_snap ? snap_blockout(next, g_grid) : clamp_blockout(next));
    g_refusal.clear();
    g_refusal_actor = static_cast<u32>(ctx.actor().id);
    for (const Diagnostic& d : status.diagnostics()) {
        if (d.severity == Severity::Blocking) g_refusal = d.message;
    }
    g_draft.actor = ~0u;
}

bool draws_blockout(const EditorController& c, const model::Actor& actor) { return is_blockout(c, actor); }

void draw_blockout(ActorContext& ctx) {
    const std::optional<PlacedBlockout> placed = blockout_of(ctx.controller(), ctx.actor().id);
    if (!placed) return;
    const u32 id = static_cast<u32>(ctx.actor().id);
    if (g_draft.actor != id || !ImGui::IsAnyItemActive()) g_draft = {id, placed->params};
    BlockoutParams&               p = g_draft.params;
    std::optional<BlockoutParams> commit;
    const auto released = [&] {
        if (ImGui::IsItemDeactivatedAfterEdit()) commit = p;
    };

    ::echo::shell::kit::BeginDisabled(ctx.locked(), "why.object.locked");
    const std::string shown(blockout_shape_label(p.shape));
    if (::echo::shell::kit::BeginCombo(::echo::shell::kit::label("Shape"), ::echo::shell::kit::opt_text(shown.c_str()))) {
        for (u8 i = 0; i < static_cast<u8>(BlockoutShape::Count); ++i) {
            const auto        shape = static_cast<BlockoutShape>(i);
            const std::string label(blockout_shape_label(shape));
            if (::echo::shell::kit::Selectable(::echo::shell::kit::gated_label(label.c_str()), shape == p.shape) && shape != p.shape) {
                commit = p;
                commit->shape = shape;
            }
        }
        ImGui::EndCombo();
    }
    ::echo::shell::kit::SetItemTooltip("Turns it into another shape of the same size.");

    f32 size[3] = {p.size.x, p.size.y, p.size.z};
    if (::echo::shell::kit::DragFloat3(::echo::shell::kit::label("Size"), size, 0.05f, kBlockoutMinSize, kBlockoutMaxSize, "%.2f m")) p.size = {size[0], size[1], size[2]};
    released();
    ::echo::shell::kit::SetItemTooltip("Width, height and depth in metres.");
    if (p.shape == BlockoutShape::Stairs) {
        int steps = static_cast<int>(p.steps);
        if (::echo::shell::kit::DragInt(::echo::shell::kit::label("Steps"), &steps, 0.1f, 1, static_cast<int>(kBlockoutMaxSteps))) p.steps = static_cast<u32>(std::max(steps, 1));
        released();
    }
    if (p.shape == BlockoutShape::Cylinder || p.shape == BlockoutShape::Arch) {
        int segments = static_cast<int>(p.segments);
        if (::echo::shell::kit::DragInt(::echo::shell::kit::label("Segments"), &segments, 0.1f, static_cast<int>(kBlockoutMinSegments), static_cast<int>(kBlockoutMaxSegments))) {
            p.segments = static_cast<u32>(std::max(segments, 1));
        }
        released();
        ::echo::shell::kit::SetItemTooltip("How many flat pieces make the curve.");
    }
    if (p.shape == BlockoutShape::Arch) {
        f32 opening[2] = {p.opening_width, p.opening_height};
        if (::echo::shell::kit::DragFloat2(::echo::shell::kit::label("Opening"), opening, 0.05f, kBlockoutMinSize, kBlockoutMaxSize, "%.2f m")) {
            p.opening_width = opening[0];
            p.opening_height = opening[1];
        }
        released();
        ::echo::shell::kit::SetItemTooltip("The gap's width, and its height at the top of the curve.");
    }
    ::echo::shell::kit::Checkbox(::echo::shell::kit::label("Snap to grid"), &g_snap);
    ::echo::shell::kit::SetItemTooltip("Rounds every size to the grid when it is applied.");
    if (g_snap) {
        ImGui::SameLine();
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 5.f);
        ::echo::shell::kit::DragFloat(::echo::shell::kit::label("Grid"), &g_grid, 0.01f, 0.01f, 10.f, "%.2f m");
        g_grid = std::clamp(g_grid, 0.01f, 10.f);
    }
    if (kit::Button("Reset size", kit::Kind::Secondary, kit::Size::Sm)) commit = default_blockout(p.shape);
    ::echo::shell::kit::EndDisabled();

    if (g_refusal_actor == id && !g_refusal.empty()) banner(kit::Tone::Error, ui::shown_text(g_refusal.c_str()));
    ImGui::PushTextWrapPos(0.f);
    ::echo::shell::kit::TextDisabled("A shape the editor made. A change rebuilds it, and every copy of it, as one undo step; its material, "
                        "collision and place stay. It exports like an imported model, lightmap UVs included.");
    ImGui::PopTextWrapPos();
    if (commit) apply(ctx, placed->name, *commit);
}

const ActorSectionRegistration kBlockoutSection{
    {.title = "Blockout", .draw = draw_blockout, .order = 20, .applies_with = draws_blockout}};

}  // namespace
}  // namespace echo::ui::inspect
