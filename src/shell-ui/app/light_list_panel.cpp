#include "light_list_panel.hpp"

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>
#include <imgui.h>
#include <imgui_internal.h>
#include <echo/document-model/scene_lights.hpp>
#include <ui/object_names.hpp>

#include "alloc_counter.hpp"
#include "kit_imgui.hpp"
#include "panels.hpp"
#include "ui_kit.hpp"
#include "ui_mode.hpp"
#include "volumetric_light_ui.hpp"

namespace echo::shell {
namespace {

struct LightCache {
    u64                    session{~0ull}, document{~0ull}, content{~0ull};
    std::size_t            light_count{~std::size_t{0}};
    std::size_t            volume_count{~std::size_t{0}};
    std::vector<LightRow>  lights;
    std::vector<VolumeRow> volumes;
    LightIndex             index;
};
LightCache g_cache;

void rebuild(Shell& s, std::span<const codecs::VolumetricLight> volumes) {
    using Kind = decltype(model::LightFields::kind);
    const std::vector<model::SceneLight>& lights = s.session().document().lights;
    const ui::BakeHelpers                 helpers(s.session().derived_light_tags());
    g_cache.lights.clear();
    g_cache.index.sun.reset();
    g_cache.index.fog_lights = 0;
    for (std::size_t i = 0; i < lights.size(); ++i) {
        if (helpers.contains(lights[i])) continue;   // the Scene list has them, in a row of their own
        const model::LightFields f = model::read_fields(lights[i]);
        LightRow&                row = g_cache.lights.emplace_back();
        if (f.sun && !g_cache.index.sun) g_cache.index.sun = g_cache.lights.size() - 1;
        row.id = lights[i].id;
        row.sun = f.sun;
        row.label = ui::plain_light_name(lights[i].name);
        if (f.kind == Kind::Directional) {
            row.label += f.sun ? "  ·  sun" : "  ·  sunlight";
        } else {
            char kind[48];
            std::snprintf(kind, sizeof kind, "  ·  %s%s  ·  %.0f m", f.kind == Kind::Spot ? "spot" : "all around", f.volumetric_fog ? "  ·  fog" : "", f.range);
            row.label += kind;
        }
        if (f.volumetric_fog) ++g_cache.index.fog_lights;
    }
    g_cache.volumes.resize(volumes.size());
    for (std::size_t i = 0; i < volumes.size(); ++i) {
        g_cache.volumes[i].row = static_cast<u32>(i);
        std::snprintf(g_cache.volumes[i].label, sizeof g_cache.volumes[i].label, "Light beam %zu", i + 1);
    }
    g_cache.index.lights = g_cache.lights;
    g_cache.index.volumes = g_cache.volumes;
}

bool light_selected(Shell& s, LightId id) {
    const std::span<const LightId> selected = s.controller.selection().lights();
    return std::find(selected.begin(), selected.end(), id) != selected.end();
}

bool found(const char* label, const char* search) { return search[0] == '\0' || ImStristr(label, nullptr, search, nullptr) != nullptr; }

void draw_light_row(Shell& s, const LightRow& row) {
    kit::ListRowOpts opts;
    opts.icon = row.sun ? ui::UserText(ICON_LC_SUN) : ui::UserText(ICON_LC_LIGHTBULB);
    opts.selected = light_selected(s, row.id);
    if (kit::ListRow("##light", ui::shown_text(row.label.c_str()), opts)) {
        s.controller.select_box({}, std::span<const LightId>(&row.id, 1), ImGui::GetIO().KeyCtrl ? ui::SelectMode::Toggle : ui::SelectMode::Replace);
    }
}

void draw_light_list_body(Shell& s) {
    if (!s.session().is_open()) {
        kit::EmptyState(ICON_LC_LIGHTBULB, "No level open", nullptr);
        return;
    }
    const LightIndex& index = light_index(s);
    if (index.lights.empty() && index.volumes.empty()) {
        kit::EmptyState(ICON_LC_LIGHTBULB, "No lights yet", "Right-click in the map to add one, or drag one from the Library.");
        return;
    }
    static char             search[64]{};
    static std::vector<int> shown;
    kit::SearchField("##light_search", search, sizeof search, "Search lights");
    shown.clear();
    for (std::size_t i = 0; i < index.lights.size(); ++i) {
        if (found(index.lights[i].label.c_str(), search)) shown.push_back(static_cast<int>(i));
    }
    char heading[48];
    std::snprintf(heading, sizeof heading, "LIGHTS (%zu)", index.lights.size());
    kit::GroupLabel(kit::text(heading));
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(shown.size()));
    while (clipper.Step()) {
        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
            const int light = shown[static_cast<std::size_t>(i)];
            ImGui::PushID(light);
            draw_light_row(s, index.lights[static_cast<std::size_t>(light)]);
            ImGui::PopID();
        }
    }
    if (index.volumes.empty()) return;
    const std::optional<u32> volume_selected = selected_volumetric_light(s);
    kit::GroupLabel("LIGHT BEAMS");
    for (const VolumeRow& row : index.volumes) {
        if (!found(row.label, search)) continue;
        ImGui::PushID(static_cast<int>(row.row) + 1'000'000);
        kit::ListRowOpts opts;
        opts.icon = ICON_LC_BOX;
        opts.selected = volume_selected == row.row;
        if (kit::ListRow("##volume", ui::shown_text(row.label), opts)) select_volumetric_light(s, row.row);
        ImGui::PopID();
    }
}

bool          g_counting = false;
std::uint64_t g_allocations = 0;
int           g_bodies = 0;
bool          g_skip_bodies = false;

}  // namespace

void draw_light_list(Shell& s) {
    if (lighting_probe::skipping_bodies()) return;
    if (!lighting_probe::counting()) return draw_light_list_body(s);
    alloc_count_begin();
    draw_light_list_body(s);
    lighting_probe::note_body(alloc_count_end());
}

namespace {

const PanelRegistration kLightListPanel{{
    .id = "LightList",
    .title = "Light list",
    .icon = ICON_LC_LIGHTBULB,
    .slot = DockSlot::RightLower,
    .order = 6,
    .body = draw_light_list,
    .focus_in = mode_bit(UiMode::Light),
}};

}  // namespace

namespace lighting_probe {
std::uint64_t allocations() { return g_allocations; }
bool          counting() { return g_counting; }
void          note_body(std::uint64_t allocations) {
    g_allocations += allocations;
    ++g_bodies;
}
bool skipping_bodies() { return g_skip_bodies; }
}  // namespace lighting_probe

const LightIndex& light_index(Shell& s) {
    const std::span<const codecs::VolumetricLight> volumes = s.controller.volumetric_lights();
    const u64                                      session = s.session().generation();
    const u64                                      document = s.controller.document_generation();
    const u64                                      content = s.controller.content_revision();
    const std::size_t                              light_count = s.session().document().lights.size();
    if (session != g_cache.session || document != g_cache.document || content != g_cache.content || light_count != g_cache.light_count ||
        volumes.size() != g_cache.volume_count) {
        g_cache.session = session;
        g_cache.document = document;
        g_cache.content = content;
        g_cache.light_count = light_count;
        g_cache.volume_count = volumes.size();
        rebuild(s, volumes);
    }
    return g_cache.index;
}

}  // namespace echo::shell
