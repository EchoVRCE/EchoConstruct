#include "volumetric_light_ui.hpp"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstring>
#include <format>
#include <string>
#include <vector>

#include <lucide_icons.h>
#include <echo/renderer/camera.hpp>
#include <echo/renderer/preview.hpp>
#include <ui/light_gizmos.hpp>
#include <ui/names.hpp>

#include "panels.hpp"
#include "scene_row_paint.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"
#include "ui_mode.hpp"

namespace echo::shell {
namespace {

struct VolumeBadge {
    u32  row{};
    f32  x{}, y{};   // image pixels
    Vec3 centre;
};

constexpr f32 kBadgeRadiusPx = 5.f;

struct VolumeUi {
    std::optional<std::pair<u32, codecs::VolumetricLight>> preview;   // a gizmo drag in progress
    std::optional<std::pair<u32, codecs::VolumetricLight>> draft;     // the card's widget being dragged
    // Refilled in place every frame, so 763 volumes cost no allocation once warm.
    std::vector<VolumeBadge>       badges;
    f32                            badge_radius{};
    // Box select takes a volume only with the wireframe layer on; with the shafts alone, a box over the backdrop
    // keeps taking backdrop pieces instead of one of hundreds of badges.
    bool                           box_pickable{};
    ImVec2                         image_origin{};
    ui::LightWire                  edge;
    std::vector<ui::ScreenSegment> segments;
    std::optional<u32>             revealed;   // the selected row the Hierarchy group last scrolled to
    int                            card_frame{-1};
    VolselMutant                   mutant{};
};
VolumeUi g_volumes;

void report(Shell& s, const Status& status) {
    for (const Diagnostic& d : status.diagnostics()) {
        log(s, log_level(d), d.message);
    }
}

template <class T>
void report_result(Shell& s, const Result<T>& r) {
    for (const Diagnostic& d : r.diagnostics()) {
        log(s, log_level(d), d.message);
    }
}

f32 length(Vec3 v) { return std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z); }

ImU32 wire_colour(const codecs::VolumetricLight& v) {
    const f32 peak = std::max({v.colour.x, v.colour.y, v.colour.z, 1e-3f});
    const auto channel = [&](f32 c) { return std::clamp(c / peak, 0.f, 1.f); };
    return ImGui::ColorConvertFloat4ToU32(ImVec4(channel(v.colour.x), channel(v.colour.y), channel(v.colour.z), 110.f / 255.f));
}

Vec3 volume_centre(const codecs::VolumetricLight& v) {
    Vec3 sum{};
    for (const Vec3& p : v.verts) sum = {sum.x + p.x, sum.y + p.y, sum.z + p.z};
    return {sum.x * 0.125f, sum.y * 0.125f, sum.z * 0.125f};
}

const codecs::VolumetricLight& shown_row(std::span<const codecs::VolumetricLight> rows, u32 row) {
    if (g_volumes.preview && g_volumes.preview->first == row) return g_volumes.preview->second;
    if (g_volumes.draft && g_volumes.draft->first == row) return g_volumes.draft->second;
    return rows[row];
}

void add_in_front(Shell& s) {
    const render::FlyCamera& camera = s.viewport.camera;
    const Vec3 ahead = camera.forward();
    report_result(s, s.controller.add_volumetric_light({camera.eye.x + ahead.x * 5.f, camera.eye.y + ahead.y * 5.f, camera.eye.z + ahead.z * 5.f}));
}

void card_label(const char* label) {
    kit::FieldLabel(ui::shown_text(label));
    ImGui::SetNextItemWidth(-FLT_MIN);
}

}  // namespace

std::optional<u32> selected_volumetric_light(Shell& s) {
    const std::optional<ui::SceneObjectRef> object = s.controller.scene_object();
    if (!object || object->type != ui::SceneObjectRef::Type::VolumetricLight || !s.session().is_open()) return std::nullopt;
    if (object->index >= s.controller.volumetric_lights().size()) return std::nullopt;
    return object->index;
}

void select_volumetric_light(Shell& s, u32 row) {
    const std::span<const codecs::VolumetricLight> rows = s.controller.volumetric_lights();
    if (row < rows.size()) s.controller.select_scene_object(ui::SceneObjectRef{ui::SceneObjectRef::Type::VolumetricLight, row, rows[row].name});
}

std::optional<Aabb> selected_volumetric_light_bounds(Shell& s) {
    const std::optional<u32> row = selected_volumetric_light(s);
    if (!row) return std::nullopt;
    return codecs::volume_bounds(s.controller.volumetric_lights()[*row]);
}

std::optional<VolumeBadgeHit> volumetric_badge_at(ImVec2 image_pixel, const std::function<bool(Vec3 centre)>& shown) {
    const f32                     r = g_volumes.badge_radius;
    std::optional<VolumeBadgeHit> hit;
    f32                           best = 0.f;
    for (const VolumeBadge& badge : g_volumes.badges) {
        const f32 dx = image_pixel.x - badge.x, dy = image_pixel.y - badge.y;
        if (std::abs(dx) > r || std::abs(dy) > r) continue;
        if (shown && !shown(badge.centre)) continue;
        const f32 d = dx * dx + dy * dy;
        if (!hit || d < best) {
            hit = VolumeBadgeHit{badge.row, badge.centre};
            best = d;
        }
    }
    return hit;
}

std::optional<u32> volumetric_light_in_box(ImVec2 lo, ImVec2 hi) {
    if (!g_volumes.box_pickable) return std::nullopt;
    for (const VolumeBadge& badge : g_volumes.badges) {
        if (badge.x >= lo.x && badge.x <= hi.x && badge.y >= lo.y && badge.y <= hi.y) return badge.row;
    }
    return std::nullopt;
}

VolselMutant volsel_mutant() { return g_volumes.mutant; }

void preview_volumetric_light(std::optional<std::pair<u32, codecs::VolumetricLight>> preview) { g_volumes.preview = std::move(preview); }

void delete_selected_volumetric_light(Shell& s) {
    const std::optional<u32> row = selected_volumetric_light(s);
    if (!row) return;
    g_volumes.draft.reset();
    report(s, s.controller.delete_volumetric_light(*row));
}

void duplicate_selected_volumetric_light(Shell& s) {
    if (const std::optional<u32> row = selected_volumetric_light(s)) report_result(s, s.controller.duplicate_volumetric_light(*row));
}

void draw_volumetric_lights_group(Shell& s, float row_height) {
    if (!s.session().is_open()) return;
    const std::span<const codecs::VolumetricLight> rows = s.controller.volumetric_lights();
    if (rows.empty()) return;
    static scene_row::Fold fold;
    bool&                  open = fold.in(s.controller.document_generation());
    // A selection made elsewhere (the viewport, Duplicate) opens the group and scrolls its row into view.
    const std::optional<u32> selected = selected_volumetric_light(s);
    const bool reveal = selected && selected != g_volumes.revealed;
    g_volumes.revealed = selected;
    open = open || reveal;
    ImGui::PushID("volumetric_group");
    (void)scene_row::draw_heading("Soft light blocks", rows.size(), open, row_height);
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
        kit::SetTooltip("The level's light-shaft volumes: boxes of glowing air the game draws over the scene when its "
                          "setting for light in the air is on. They light no surface.");
    }
    if (ImGui::BeginPopupContextItem("##volumetric_group_menu")) {
        if (kit::MenuItem(kit::label(ICON_LC_PLUS "  Add soft light block"))) add_in_front(s);
        ImGui::EndPopup();
    }
    if (reveal) {
        const float y = ImGui::GetCursorPosY() + row_height * static_cast<float>(*selected);
        const float view_top = ImGui::GetScrollY();
        const float view_height = ImGui::GetWindowHeight();
        if (y < view_top || y + row_height > view_top + view_height) ImGui::SetScrollY(std::max(0.f, y - (view_height - row_height) * 0.5f));
    }
    ImGuiListClipper clipper;
    clipper.Begin(open ? static_cast<int>(rows.size()) : 0, row_height);
    while (clipper.Step()) {
        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
            const auto row = static_cast<u32>(i);
            ImGui::PushID(i);
            const scene_row::RowBox box = scene_row::row_box(selected == row, row_height);
            if (box.pressed) select_volumetric_light(s, row);
            bool changed = false;
            if (ImGui::BeginPopupContextItem("##volumetric_menu")) {
                if (selected != row) select_volumetric_light(s, row);
                if (kit::MenuItem(kit::label(ICON_LC_COPY "  Duplicate"), "Ctrl+D")) duplicate_selected_volumetric_light(s), changed = true;
                if (kit::MenuItem(kit::label(ICON_LC_TRASH_2 "  Delete"), "Del")) delete_selected_volumetric_light(s), changed = true;
                ImGui::EndPopup();
            }
            if (!changed) scene_row::draw_entry(box, row_height, 26.f, ICON_LC_BOX, ("Soft light block " + std::to_string(row + 1)).c_str(), false, false);
            ImGui::PopID();
        }
    }
    ImGui::PopID();
}

void draw_volumetric_light_card(Shell& s) {
    const std::optional<u32> row = selected_volumetric_light(s);
    if (!row) return;
    g_volumes.card_frame = ImGui::GetFrameCount();
    const codecs::VolumetricLight& stored = s.controller.volumetric_lights()[*row];
    if (g_volumes.draft && g_volumes.draft->first != *row) g_volumes.draft.reset();
    codecs::VolumetricLight v = g_volumes.draft ? g_volumes.draft->second : stored;

    struct Card {
        bool open;
        Card() : open(kit::BeginCard("volumetric.card", "Soft light block", {.icon = ICON_LC_BOX, .collapsible = false})) {}
        ~Card() { kit::EndCard(); }
    } card;
    if (!card.open) return;
    // The actions first, like the backdrop card: the fields below run past a short Inspector.
    if (kit::Button("Duplicate", kit::Kind::Secondary, kit::Size::Sm)) duplicate_selected_volumetric_light(s);
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) kit::SetTooltip("Ctrl+D");
    ImGui::SameLine();
    if (kit::Button("Delete", kit::Kind::Danger, kit::Size::Sm)) {
        delete_selected_volumetric_light(s);
        return;
    }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) kit::SetTooltip("Del");
    ImGui::PushTextWrapPos(0.f);
    kit::TextColored(to_vec4(tok::text_dim), "A box of glowing air. The game shows it when its "
                                               "setting for light in the air is on. It lights no surface.");
    ImGui::PopTextWrapPos();

    bool commit = false, active = false;
    const auto track = [&] {
        commit = commit || ImGui::IsItemDeactivatedAfterEdit();
        active = active || ImGui::IsItemActive();
    };
    if (kit::BeginFields("##volumetric_card")) {

        const Trs frame = codecs::volume_frame(v);
        Vec3 centre = frame.pos;
        card_label("Centre");
        if (kit::DragFloat3(kit::label("##centre"), &centre.x, 0.05f, 0.f, 0.f, "%.2f m")) {
            Trs to = frame;
            to.pos = centre;
            v = codecs::volume_moved(v, frame, to);
        }
        track();
        Vec3 size{length(v.right) * 2.f, length(v.left) * 2.f, length(v.forward)};
        card_label("Size");
        if (kit::DragFloat3(kit::label("##size"), &size.x, 0.05f, 0.01f, 1e4f, "%.2f m")) {
            const Vec3 was{length(v.right) * 2.f, length(v.left) * 2.f, length(v.forward)};
            Trs to = frame;
            to.scale = {was.x > 0.f ? std::max(size.x, 0.01f) / was.x : 1.f, was.y > 0.f ? std::max(size.y, 0.01f) / was.y : 1.f,
                        was.z > 0.f ? std::max(size.z, 0.01f) / was.z : 1.f};
            v = codecs::volume_moved(v, frame, to);
        }
        track();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) kit::SetTooltip("Width and height of the near face, then the depth the shaft runs.");
        card_label("Colour");
        kit::ColorEdit3(kit::label("##colour"), &v.colour.x, ImGuiColorEditFlags_Float | ImGuiColorEditFlags_HDR);
        track();
        card_label("Intensity");
        kit::DragFloat(kit::label("##intensity"), &v.intensity, 0.05f, 0.f, 1000.f, "%.2f");
        track();
        kit::EndFields();
    }
    // Shape and fade tuning: stock rows rarely differ, so they sit under Advanced.
    const bool advanced = kit::AdvancedFooter("volumetric.advanced", 14);
    if (advanced && kit::BeginFields("##volumetric_advanced")) {
        card_label("Attenuation");
        kit::DragFloat(kit::label("##atten"), &v.atten_factor, 0.01f, 0.f, 100.f, "%.2f");
        track();
        card_label("Near offset");
        kit::DragFloat(kit::label("##near"), &v.near_offset, 0.005f, -100.f, 100.f, "%.3f");
        track();
        card_label("Far offset");
        kit::DragFloat(kit::label("##far"), &v.far_offset, 0.005f, -100.f, 100.f, "%.3f");
        track();
        card_label("Radius offset");
        kit::DragFloat(kit::label("##radius"), &v.radius_offset, 0.005f, -100.f, 100.f, "%.3f");
        track();
        card_label("Offset start");
        kit::DragFloat(kit::label("##offset_start"), &v.offset_start, 0.005f, -100.f, 100.f, "%.3f");
        track();
        card_label("Left slope");
        kit::DragFloat(kit::label("##lslope"), &v.left_slope, 0.005f, -100.f, 100.f, "%.3f");
        track();
        card_label("Right slope");
        kit::DragFloat(kit::label("##rslope"), &v.right_slope, 0.005f, -100.f, 100.f, "%.3f");
        track();
        card_label("Fade");
        int fade = static_cast<int>(std::min(v.fade_type, 1u));
        static const ui::UserText kFades[] = {"Type 0", "Type 1"};
        if (kit::Combo(kit::label("##fade_type"), &fade, kFades)) {
            v.fade_type = static_cast<u32>(fade);
            commit = true;
        }
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) kit::SetTooltip("The fade law: stock lobby rows use type 0, arena rows type 1.");
        card_label("Near fade (m)");
        kit::DragFloat2(kit::label("##prox"), &v.proximity_end, 0.05f, 0.f, 1e4f, "%.2f");
        track();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) kit::SetTooltip("Proximity end, then proximity start.");
        card_label("Near fade level");
        kit::DragFloat(kit::label("##prox_i"), &v.proximity_intensity, 0.01f, 0.f, 100.f, "%.2f");
        track();
        card_label("Far fade (m)");
        kit::DragFloat2(kit::label("##dist"), &v.distant_start, 0.1f, 0.f, 1e5f, "%.1f");
        track();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) kit::SetTooltip("Distant start, then distant end.");
        card_label("Far fade level");
        kit::DragFloat(kit::label("##dist_i"), &v.distant_intensity, 0.01f, 0.f, 100.f, "%.2f");
        track();
        card_label("Slices");
        kit::TextDisabled(kit::format("%.0f (every stock row)", v.slices));
        card_label("Name");
        kit::TextDisabled(kit::format("%s", ui::display_symbol(s.session().names(), v.name).c_str()));
        kit::EndFields();
    }

    if (commit) {
        g_volumes.draft.reset();
        g_volumes.preview.reset();
        if (std::memcmp(&v, &stored, sizeof v) != 0) report(s, s.controller.set_volumetric_light(*row, v, "Edit soft light block"));
    } else if (active) {
        g_volumes.draft.emplace(*row, v);
    } else {
        g_volumes.draft.reset();
    }
}

void draw_volumetric_wires(Shell& s, ImVec2 origin, ImVec2 image) {
    g_volumes.badges.clear();
    g_volumes.image_origin = origin;
    if (!s.session().is_open() || in_game_view(s)) return;
    if (image.x < 1.f || image.y < 1.f) return;
    const std::span<const codecs::VolumetricLight> rows = s.controller.volumetric_lights();
    if (rows.empty()) return;
    // The selected volume keeps its wireframe when the layer is off, so the shaft being edited stays findable.
    const bool every_volume = (viewport_layers(s) & render::kViewVolumetricLights) != 0;
    // Badges follow whatever shows the volumes: the shaded shafts (the default) or the wireframe layer. Settings saved
    // before VOLLIGHT lack the layer bit, so gating on the layer alone left most editors with no badge to click.
    const bool badges = new_layout() ? s.settings.all_icons : every_volume || s.settings.show_light_shafts;
    g_volumes.box_pickable = every_volume;
    const std::optional<u32> selected = selected_volumetric_light(s);
    if (!badges && !selected) return;
    const render::Mat4 view_proj = s.viewport.camera.view_proj(image.x / image.y);
    ImDrawList* draw = ImGui::GetWindowDrawList();
    draw->PushClipRect(origin, ImVec2(origin.x + image.x, origin.y + image.y), true);
    ui::LightWire&                  edge = g_volumes.edge;
    std::vector<ui::ScreenSegment>& segments = g_volumes.segments;
    edge.points.resize(2);
    const auto draw_volume = [&](const codecs::VolumetricLight& v, ImU32 colour, f32 thickness) {
        for (const auto& [a, b] : codecs::kVolumeEdges) {
            edge.points[0] = v.verts[a];
            edge.points[1] = v.verts[b];
            segments.clear();
            ui::project_wire(edge, view_proj, image.x, image.y, segments);
            for (const ui::ScreenSegment& seg : segments) {
                draw->AddLine(ImVec2(origin.x + seg.x0, origin.y + seg.y0), ImVec2(origin.x + seg.x1, origin.y + seg.y1), colour, thickness);
            }
        }
    };
    const f32 thin = px(1.f);
    for (u32 i = 0; i < rows.size(); ++i) {
        if (every_volume && i != selected) draw_volume(rows[i], wire_colour(rows[i]), thin);
    }
    if (selected) draw_volume(shown_row(rows, *selected), tok::accent, px(2.f));

    // No badge with the volumes hidden: a hidden volume is not pickable.
    if (badges) {
        const f32 r = px(kBadgeRadiusPx);
        g_volumes.badge_radius = r;
        for (u32 i = 0; i < rows.size(); ++i) {
            const Vec3 centre = volume_centre(shown_row(rows, i));
            const Vec4 clip = render::mat4_transform(view_proj, {centre.x, centre.y, centre.z, 1.f});
            if (!(clip.w > 0.01f)) continue;   // behind the camera, or a NaN vert
            const f32 x = (clip.x / clip.w * 0.5f + 0.5f) * image.x;
            const f32 y = (0.5f - clip.y / clip.w * 0.5f) * image.y;
            if (!(x >= -r && y >= -r && x <= image.x + r && y <= image.y + r)) continue;
            g_volumes.badges.push_back({i, x, y, centre});
            const bool   on = selected == i;
            const ImU32  colour = on ? tok::accent : (wire_colour(rows[i]) | 0xE0000000);
            const ImVec2 at(origin.x + x, origin.y + y);
            draw->AddRectFilled(ImVec2(at.x - r * 0.45f, at.y - r * 0.45f), ImVec2(at.x + r * 0.45f, at.y + r * 0.45f), colour);
            draw->AddRect(ImVec2(at.x - r, at.y - r), ImVec2(at.x + r, at.y + r), colour, 0.f, 0, px(on ? 2.f : 1.f));
        }
    }
    draw->PopClipRect();
}

}  // namespace echo::shell
