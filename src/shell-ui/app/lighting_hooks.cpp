#include "lighting_hooks.hpp"

#include <cstdio>
#include <imgui.h>
#include <imgui_internal.h>
#include <optional>
#include <span>

#include <echo/document-model/scene_delta.hpp>
#include <echo/renderer/runtime_lights.hpp>

#include "bake_ui.hpp"
#include "job_strip.hpp"
#include "panels.hpp"
#include "theme.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"
#include "ui_mode.hpp"

namespace echo::shell {
namespace {

LightMutant g_mutant = LightMutant::None;

struct ChipText {
    bool        formatted{};
    std::size_t stale{};
    char        text[64]{};
};
ChipText g_chip;

bool g_baked_only_shown = true;

// The bound lightmap is told apart by its light list's storage: each bind installs a new list.
struct PreviewInputs {
    const void* lights{};
    std::size_t count{};
    bool        active{};
    bool        on{};
    bool        operator==(const PreviewInputs&) const = default;
};
std::optional<PreviewInputs> g_preview_pushed;

bool selection_needs_bake(Shell& s) {
    if (!s.bake) return false;
    const std::vector<ActorId>& stale = s.bake->status().stale.hatch;
    if (stale.empty()) return false;
    // A big selection is answered by its first rows: the chip is a hint, Bake out-of-date covers the rest.
    constexpr std::size_t kScanLimit = 256;
    std::size_t           scanned = 0;
    for (const ActorId selected : s.controller.selection().actors()) {
        if (++scanned > kScanLimit) break;
        for (const ActorId id : stale)
            if (id == selected) return true;
    }
    return false;
}

}  // namespace

bool baked_only_preview_shown() { return g_baked_only_shown; }

void set_baked_only_preview_shown(Shell& s, bool shown) {
    g_baked_only_shown = shown;
    sync_baked_only_preview(s);
}

void sync_baked_only_preview(Shell& s) {
    if (s.renderer == nullptr) return;
    const render::LightmapScene& bound = s.renderer->lightmaps();
    const PreviewInputs now{bound.runtime_lights.data(), bound.runtime_lights.size(), bound.active(),
                            g_baked_only_shown && g_mutant != LightMutant::NoPreview};
    if (g_preview_pushed == now) return;
    g_preview_pushed = now;
    render::BakedOnlyPreview preview{now.on, {}};
    if (now.on && now.active) preview.baked = render::baked_only_light_keys(bound.runtime_lights);
    render::set_baked_only_preview(std::move(preview));
    if (!s.session().is_open()) return;
    const model::SceneDelta repack{model::DeltaKind::LightChanged, {}, {}, {}};
    s.renderer->apply_deltas(std::span(&repack, 1), s.controller.document());
    redraw_viewport(s);
}

const char* baked_only_preview_chip() {
    static u32  formatted = 0;
    static char text[96];
    const u32   drawn = g_baked_only_shown ? render::previewed_baked_only_lights() : 0;
    if (drawn == 0) return nullptr;
    if (drawn != formatted) {
        formatted = drawn;
        if (drawn == 1) std::snprintf(text, sizeof text, "Previewing 1 baked-only light: in game it shows after a bake");
        else std::snprintf(text, sizeof text, "Previewing %u baked-only lights: in game they show after a bake", drawn);
    }
    return text;
}

LightMutant light_mutant() { return g_mutant; }

const char* lighting_chip_text(bool checked, std::size_t stale, bool* needs_bake) {
    if (!checked) return nullptr;
    const bool keep_first = g_mutant == LightMutant::ChipStale && g_chip.formatted;
    if (!keep_first && (!g_chip.formatted || g_chip.stale != stale)) {
        g_chip.formatted = true;
        g_chip.stale = stale;
        if (stale == 0) std::snprintf(g_chip.text, sizeof g_chip.text, "Lighting up to date");
        else if (stale == 1) std::snprintf(g_chip.text, sizeof g_chip.text, "1 object needs a bake");
        else std::snprintf(g_chip.text, sizeof g_chip.text, "%zu objects need a bake", stale);
    }
    *needs_bake = g_chip.stale > 0;
    return g_chip.text;
}

void draw_lighting_status_chip(Shell& s) {
    if (!s.bake) return;
    const ui::BakeStatus& status = s.bake->status();
    bool                  needs_bake = false;
    const char*           text = lighting_chip_text(status.checked, status.stale.hatch.size(), &needs_bake);
    if (text == nullptr) return;
    // One item, so the hover and the click below take the icon too.
    ImGui::BeginGroup();
    ImGui::PushStyleColor(ImGuiCol_Text, needs_bake ? tok::warn : tok::ok);
    kit::TextUnformatted(needs_bake ? ICON_LC_TRIANGLE_ALERT " " : ICON_LC_CIRCLE_CHECK " ");
    ImGui::SameLine(0.f, 0.f);
    kit::TextUnformatted(kit::text(text));
    ImGui::PopStyleColor();
    ImGui::EndGroup();
    if (needs_bake) {
        if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        item_tooltip("status.bake_needed");
        if (ImGui::IsItemClicked()) select_bake_needed(s);
    }
    ImGui::SameLine();
    if (kit::IconButton("Open Light & Bake", ICON_LC_CHEVRON_RIGHT)) set_ui_mode(s, UiMode::Light);
    ImGui::SameLine();
    if (kit::IconButton("Show out-of-date lighting", ICON_LC_GRID_2X2, "menu.view.stale_lighting", stale_hatch_shown())) {
        toggle_stale_hatch();
    }
}

void draw_stale_lighting_toggle(Shell&, kit::Size size) {
    if (size == kit::Size::Sm) {
        bool shown = stale_hatch_shown();
        if (kit::Toggle("Show out-of-date lighting##stale_lighting", &shown)) set_stale_hatch_shown(shown);
        item_tooltip("menu.view.stale_lighting");
        return;
    }
    if (kit::ToolButton("Show out-of-date lighting", ICON_LC_TRIANGLE_ALERT, "menu.view.stale_lighting",
                        stale_hatch_shown() ? kit::Tool::On : kit::Tool::Plain)) {
        toggle_stale_hatch();
    }
}

void draw_bake_scope_controls(Shell& s) {
    const BakeScope    scope = bake_scope();
    ProbeClickTargets& at = probe_click_targets();
    const auto         mark = [](std::optional<ClickRect>& target) { target = ClickRect{ImGui::GetItemRectMin(), ImGui::GetItemRectMax()}; };
    if (kit::BeginSegmented("##bake_scope")) {
        if (kit::SegmentButton("Whole level", scope == BakeScope::Whole)) set_bake_scope(BakeScope::Whole);
        mark(at.scope_segment[static_cast<int>(BakeScope::Whole)]);
        if (kit::SegmentButton("Out of date", scope == BakeScope::OutOfDate, ui::shown_text(bake_scope_blocked(s, BakeScope::OutOfDate))))
            set_bake_scope(BakeScope::OutOfDate);
        mark(at.scope_segment[static_cast<int>(BakeScope::OutOfDate)]);
        if (kit::SegmentButton("Selected", scope == BakeScope::Selected, ui::shown_text(bake_scope_blocked(s, BakeScope::Selected))))
            set_bake_scope(BakeScope::Selected);
        mark(at.scope_segment[static_cast<int>(BakeScope::Selected)]);
        if (kit::SegmentButton("New only", scope == BakeScope::New, ui::shown_text(bake_scope_blocked(s, BakeScope::New)))) set_bake_scope(BakeScope::New);
        mark(at.scope_segment[static_cast<int>(BakeScope::New)]);
        kit::EndSegmented();
    }
    kit::SameLineIfFits(kit::ButtonWidth("Bake", kit::Kind::Primary, kit::Size::Sm));
    const char* blocked = bake_blocked_text(s, scope);
    if (kit::Button("Bake", kit::Kind::Primary, kit::Size::Sm, "toolbar.bake", ui::shown_text(blocked)))
        run_bake_scope(s, g_mutant == LightMutant::SegmentWhole ? BakeScope::Whole : scope);
    mark(at.scope_bake);
}

namespace {

void draw_bake_scope_tools(Shell& s) {
    draw_bake_scope_controls(s);
    if (!selection_needs_bake(s)) return;
    if (g_mutant == LightMutant::BakeThisRow) ImGui::NewLine();
    else ImGui::SameLine();
    kit::Chip("Needs bake", kit::Tone::Warn);
    ImGui::SameLine();
    if (kit::Button("Bake this", kit::Kind::Secondary, kit::Size::Sm, nullptr, ui::shown_text(bake_blocked_text(s, BakeScope::Selected))))
        run_bake_scope(s, BakeScope::Selected);
    const ImRect button(ImGui::GetItemRectMin(), ImGui::GetItemRectMax());
    if (ImGui::GetCurrentWindow()->ClipRect.Contains(button)) probe_click_targets().bake_this = ClickRect{button.Min, button.Max};
}

}  // namespace

// Plain widgets go in tool groups: after a kit tool, a bare widget would start a second row the strip clips.
// The groups are pinned: when the strip is short, the Build tools before them move to More, not the bake controls.
void draw_light_toolbar(Shell& s) {
    if (!bake_offered(s)) return;
    // Both groups take their slots every frame, so the strip's measured widths keep their indices while a bake runs.
    if (kit::BeginToolGroup("##bake_scope_tools", true)) {
        if (s.bake->status().badge != ui::LightingBadge::Baking) draw_bake_scope_tools(s);
        kit::EndToolGroup();
    }
    draw_stale_lighting_toggle(s, kit::Size::Md);
    if (kit::BeginToolGroup("##light_jobs", true)) {
        if (any_job_running(s)) draw_job_strip(s, JobStripStyle::Toolbar);
        kit::EndToolGroup();
    }
}

}  // namespace echo::shell
