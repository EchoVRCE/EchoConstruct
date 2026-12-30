#include <cfloat>
#include "light_overlay.hpp"

#include <ui/object_names.hpp>

#include <ui/probe_fit.hpp>
#include <echo/bakes/probe_set.hpp>
#include <algorithm>
#include <cmath>
#include <memory>
#include <numbers>
#include <string>
#include <unordered_map>
#include <vector>

#include <ui/light_gizmos.hpp>
#include <ui/light_views.hpp>

#include "gizmo_overlay.hpp"
#include "panels.hpp"
#include "scene_row_paint.hpp"
#include "ui_mode.hpp"
#include "ui_kit.hpp"
#include "user_hidden.hpp"
#include "kit_imgui.hpp"
#include "viewport_tools.hpp"

namespace echo::shell {
namespace {

constexpr std::size_t kMaxSelectedLabels = 16;   // a select-all shows wires, not a wall of chips

struct LightOverlay {
    const ui::EditorController*                 subscribed_to{};
    u64                                         generation{~0ull};
    std::size_t                                 tag_count{~std::size_t{0}};   // a tag change carries no delta
    bool                                        dirty{true};
    std::vector<ui::LightView>                  views;
    std::unordered_map<u32, std::vector<u32>>   rows_of_owner;   // ActorId value -> views attached to it
    std::string                                 refusal;          // why light_views refused, shown as a chip
    std::vector<ui::LightIcon>                  icons;            // this frame's layout, for the click
    ImVec2                                      origin{}, image{};   // where that layout was drawn
    ui::LightPickCycle                          cycle;
    std::vector<LightId>                        stock;   // sorted: the lights the game's own level came with
};
LightOverlay g_lights;

// An owner dragged in the viewport moves its lights with it before the drag commits.
void follow_owner_preview(const model::Document& doc, ActorId owner, const Trs& owner_world) {
    const auto attached = g_lights.rows_of_owner.find(static_cast<u32>(owner));
    if (attached == g_lights.rows_of_owner.end()) return;
    model::Document stand_in;   // just the owner at its preview pose, so light_world_pose applies D10's own law
    model::Actor& actor = stand_in.actors.emplace_back();
    actor.id = owner;
    actor.transform = owner_world;
    for (u32 v : attached->second) {
        const u32 row = g_lights.views[v].row;
        if (row >= doc.lights.size()) continue;
        const Result<Trs> world = model::light_world_pose(stand_in, doc.lights[row]);
        if (world.ok()) ui::apply_light_pose(g_lights.views[v], world.value());
    }
}

void refresh(Shell& s) {
    ui::EditorController& c = s.controller;
    if (g_lights.subscribed_to != &c) {
        c.subscribe([](auto) { g_lights.dirty = true; });
        c.on_light_preview([](LightId id, const Trs& world) {
            for (ui::LightView& view : g_lights.views) {
                if (view.id == id) ui::apply_light_pose(view, world);
            }
        });
        c.on_preview([&s](ActorId id, const ui::Transform& world) {
            if (s.session().is_open()) follow_owner_preview(s.session().document(), id, world);
        });
        g_lights.subscribed_to = &c;
        g_lights.dirty = true;
    }
    const std::size_t tag_count = s.session().derived_light_tags().tags.size();
    if (c.document_generation() != g_lights.generation || tag_count != g_lights.tag_count) {
        g_lights.generation = c.document_generation();
        g_lights.tag_count = tag_count;
        g_lights.dirty = true;
    }
    if (!g_lights.dirty) return;
    g_lights.dirty = false;
    g_lights.views.clear();
    g_lights.rows_of_owner.clear();
    g_lights.refusal.clear();
    const model::Document& doc = s.session().document();
    Result<std::vector<ui::LightView>> built = ui::light_views(doc, &s.session().derived_light_tags());
    if (!built.ok()) {
        g_lights.refusal = built.diagnostics().empty() ? "lights cannot be drawn" : built.diagnostics().front().message;
        return;
    }
    g_lights.views = std::move(built.value());
    for (u32 v = 0; v < g_lights.views.size(); ++v) {
        const std::optional<ActorId>& owner = doc.lights[g_lights.views[v].row].attached_to;
        if (owner) g_lights.rows_of_owner[static_cast<u32>(*owner)].push_back(v);
    }
}

ImU32 colour(const Rgb& c, f32 alpha) {
    return ImGui::ColorConvertFloat4ToU32(ImVec4(c.r, c.g, c.b, std::clamp(alpha, 0.f, 1.f)));
}

const char* glyph_text(ui::LightGlyph glyph) {
    switch (glyph) {
        case ui::LightGlyph::Bulb: return ICON_LC_LIGHTBULB;
        case ui::LightGlyph::Flashlight: return ICON_LC_FLASHLIGHT;
        case ui::LightGlyph::Sun: return ICON_LC_SUN;
        case ui::LightGlyph::SunMedium: return ICON_LC_SUN_MEDIUM;
    }
    return ICON_LC_LIGHTBULB;
}

ImFont* icon_font() { return fonts().ui ? fonts().ui : ImGui::GetFont(); }

void draw_icon(ImDrawList* draw, ImVec2 centre, const ui::LightView& view, f32 alpha, bool selected, bool hovered) {
    const ui::LightIconStyle style = ui::light_icon_style(view);
    const f32 radius = px(ui::kLightIconRadiusPx);
    draw->AddCircleFilled(centre, radius, (tok::bg_base & 0x00FFFFFF) | (static_cast<ImU32>(200.f * alpha) << 24));
    const ImU32 tint = colour(style.tint, alpha);
    const f32   ring_radius = radius - px(1.f);
    const f32   ring_width = px(1.5f);
    if (style.ring == ui::LightRing::Solid) {
        draw->AddCircle(centre, ring_radius, tint, 0, ring_width);
    } else if (style.ring == ui::LightRing::Dashed) {
        constexpr int kDashes = 8;
        const f32 step = 2.f * std::numbers::pi_v<f32> / kDashes;
        for (int i = 0; i < kDashes; ++i) {
            draw->PathArcTo(centre, ring_radius, step * i, step * (i + 0.5f), 6);
            draw->PathStroke(tint, ImDrawFlags_None, ring_width);
        }
    }
    ImFont*      font = icon_font();
    const char*  glyph = glyph_text(style.glyph);
    const f32    size = font->FontSize;
    const ImVec2 extent = font->CalcTextSizeA(size, FLT_MAX, 0.f, glyph);
    kit::AddText(draw, font, size, ImVec2(std::floor(centre.x - extent.x * 0.5f), std::floor(centre.y - extent.y * 0.5f)),
                  colour(style.tint, alpha * style.glyph_alpha), kit::text(glyph));
    if (style.derived_pip) {
        const ImVec2 pip(centre.x + radius * 0.75f, centre.y - radius * 0.75f);
        const f32    pip_radius = px(5.f);
        draw->AddCircleFilled(pip, pip_radius, tint);
        ImFont*      small = fonts().status ? fonts().status : ImGui::GetFont();
        const f32    small_size = std::min(small->FontSize, pip_radius * 2.f);
        const ImVec2 d_extent = small->CalcTextSizeA(small_size, FLT_MAX, 0.f, "D");
        kit::AddText(draw, small, small_size, ImVec2(pip.x - d_extent.x * 0.5f, pip.y - d_extent.y * 0.5f),
                      (tok::bg_base & 0x00FFFFFF) | (static_cast<ImU32>(255.f * alpha) << 24), "D");
    }
    if (selected) draw->AddCircle(centre, radius + px(3.f), tok::accent, 0, px(2.f));
    else if (hovered) draw->AddCircle(centre, radius + px(3.f), IM_COL32(255, 255, 255, 170), 0, px(1.5f));
}

void draw_label(ImDrawList* draw, ImVec2 centre, const std::string& text) {
    const ImVec2 pad(px(6.f), px(3.f));
    const ImVec2 extent = ImGui::CalcTextSize(text.c_str());
    const ImVec2 at(centre.x + px(ui::kLightIconRadiusPx) + px(4.f), centre.y - extent.y * 0.5f - pad.y);
    draw->AddRectFilled(at, ImVec2(at.x + extent.x + pad.x * 2.f, at.y + extent.y + pad.y * 2.f),
                        (tok::bg_base & 0x00FFFFFF) | 0xD8000000, px(4.f));
    kit::AddText(draw, ImVec2(at.x + pad.x, at.y + pad.y), tok::text, kit::gated_text(text.c_str()));
}

std::string label_of(const model::Document& doc, const ui::LightView& view, std::size_t also_under) {
    std::string label = view.row < doc.lights.size() ? ui::plain_light_name(doc.lights[view.row].name) : std::string("Light");
    if (label.empty()) label = "Light";
    label += "  ";
    label += ui::light_value_text(view);
    if (also_under > 0) label += "  (+" + std::to_string(also_under) + " under it: click again to cycle)";
    return label;
}

}  // namespace

void note_stock_lights(Shell& s) {
    g_lights.stock.clear();
    if (!s.session().is_open() || !s.session().project_path().empty()) return;
    for (const auto& light : s.session().document().lights) g_lights.stock.push_back(light.id);
    std::ranges::sort(g_lights.stock);
}

void draw_light_icons(Shell& s, ImVec2 origin, ImVec2 image) {
    g_lights.icons.clear();
    g_lights.origin = origin;
    g_lights.image = image;
    if (!s.session().is_open() || in_game_view(s) || (viewport_layers(s) & render::kViewMarkers) == 0) return;
    if ((s.settings.gizmo_categories & (1u << static_cast<u32>(ui::GizmoCategory::Lights))) == 0) return;   // View > Gizmos
    if (image.x < 1.f || image.y < 1.f) return;
    refresh(s);
    ImDrawList* draw = ImGui::GetWindowDrawList();
    draw->PushClipRect(origin, ImVec2(origin.x + image.x, origin.y + image.y), true);
    if (!g_lights.refusal.empty()) {
        const std::string text = std::string(ICON_LC_TRIANGLE_ALERT "  ") + g_lights.refusal;
        draw_label(draw, ImVec2(origin.x, origin.y + image.y - px(48.f)), text);
    }
    const std::vector<ui::LightView>& views = g_lights.views;
    if (views.empty()) {
        draw->PopClipRect();
        return;
    }

    std::vector<LightId> selected(s.controller.selection().lights().begin(), s.controller.selection().lights().end());
    std::sort(selected.begin(), selected.end());
    const auto is_selected = [&](LightId id) { return std::binary_search(selected.begin(), selected.end(), id); };
    const std::unique_ptr<bool[]> keep(new bool[views.size()]);
    for (std::size_t i = 0; i < views.size(); ++i) keep[i] = is_selected(views[i].id) && !is_hidden(s, views[i].id);

    const render::Mat4 view_proj = s.viewport.camera.view_proj(image.x / image.y);
    g_lights.icons = ui::layout_light_icons(views, view_proj, image.x, image.y, px(ui::kLightIconRadiusPx),
                                            std::span<const bool>(keep.get(), views.size()));
    std::erase_if(g_lights.icons, [&](const ui::LightIcon& icon) {
        return is_hidden(s, views[icon.view].id) || (ui::is_bake_helper(views[icon.view]) && !keep[icon.view]);
    });
    if (new_layout() && !s.settings.all_icons) {
        constexpr f32 kFadeStart = 12.f, kFadeEnd = kLightIconRange;
        const Vec3    eye = s.viewport.camera.eye;
        std::erase_if(g_lights.icons, [&](ui::LightIcon& icon) {
            if (keep[icon.view]) return false;
            const LightId id = views[icon.view].id;
            if (std::ranges::binary_search(g_lights.stock, id) || light_behind(id)) return true;
            const Vec3 at = views[icon.view].world.pos;
            const f32  away = std::hypot(at.x - eye.x, at.y - eye.y, at.z - eye.z);
            icon.alpha *= std::clamp((kFadeEnd - away) / (kFadeEnd - kFadeStart), 0.f, 1.f);
            return icon.alpha < ui::kLightIconMinAlpha;
        });
    }

    std::vector<u32> under;
    const ImGuiIO& io = ImGui::GetIO();
    const ImVec2   mouse(io.MousePos.x - origin.x, io.MousePos.y - origin.y);
    const bool     pointer_free = ImGui::IsWindowHovered() && !s.viewport.flying && !gizmo_hot();
    if (pointer_free && mouse.x >= 0.f && mouse.y >= 0.f && mouse.x < image.x && mouse.y < image.y) {
        under = ui::light_icons_under(g_lights.icons, mouse.x, mouse.y, px(ui::kLightIconHitRadiusPx));
    }
    const std::optional<u32> hovered = under.empty() ? std::nullopt : std::optional<u32>(under.front());

    std::vector<ui::ScreenSegment> segments;
    for (u32 v = 0; v < views.size(); ++v) {
        if (!keep[v]) continue;
        const ImU32 tint = colour(ui::light_icon_style(views[v]).tint, 0.85f);
        for (const ui::LightWire& wire : ui::light_wires(views[v])) {
            segments.clear();
            ui::project_wire(wire, view_proj, image.x, image.y, segments);
            for (const ui::ScreenSegment& seg : segments) {
                draw->AddLine(ImVec2(origin.x + seg.x0, origin.y + seg.y0), ImVec2(origin.x + seg.x1, origin.y + seg.y1),
                              tint, px(1.5f));
            }
        }
    }

    const auto centre_of = [&](const ui::LightIcon& icon) { return ImVec2(origin.x + icon.x, origin.y + icon.y); };
    for (const bool selected_pass : {false, true}) {
        for (const ui::LightIcon& icon : g_lights.icons) {
            if (keep[icon.view] != selected_pass) continue;
            draw_icon(draw, centre_of(icon), views[icon.view], icon.alpha, selected_pass, hovered == icon.view);
        }
    }

    const model::Document& doc = s.session().document();
    std::size_t labelled = 0;
    for (const ui::LightIcon& icon : g_lights.icons) {
        if (!keep[icon.view] || icon.view == hovered || labelled++ >= kMaxSelectedLabels) continue;
        draw_label(draw, centre_of(icon), label_of(doc, views[icon.view], 0));
    }
    if (hovered) {
        const auto icon = std::find_if(g_lights.icons.begin(), g_lights.icons.end(),
                                       [&](const ui::LightIcon& i) { return i.view == *hovered; });
        draw_label(draw, centre_of(*icon), label_of(doc, views[*hovered], under.size() - 1));
    }
    draw->PopClipRect();
}

LightClickTargets& light_click_targets() {
    static LightClickTargets targets;
    return targets;
}

std::vector<std::pair<LightId, ImVec2>> drawn_light_icons() {
    std::vector<std::pair<LightId, ImVec2>> out;
    out.reserve(g_lights.icons.size());
    for (const ui::LightIcon& icon : g_lights.icons) out.emplace_back(g_lights.views[icon.view].id, ImVec2(icon.x, icon.y));
    return out;
}

Vec3 light_duplicate_aside(Shell& s, std::span<const LightId> lights) {
    const render::FlyCamera& camera = s.viewport.camera;
    const Vec3 forward = camera.forward();
    f32 deepest = 0.f;
    for (const model::SceneLight& light : s.session().document().lights) {
        if (std::find(lights.begin(), lights.end(), light.id) == lights.end()) continue;
        const Result<Trs> world = model::light_world_pose(s.session().document(), light);
        if (world.ok()) deepest = std::max(deepest, render::vec3_dot(render::vec3_sub(world.value().pos, camera.eye), forward));
    }
    f32 metres = 0.5f;
    const f32 image_height = g_lights.image.y > 1.f ? g_lights.image.y : static_cast<f32>(s.viewport.want_height);
    if (image_height > 1.f) {
        const f32 metres_per_px = 2.f * deepest * std::tan(camera.fovy * 0.5f) / image_height;
        metres = std::max(metres, 3.f * px(ui::kLightIconHitRadiusPx) * metres_per_px);
    }
    return render::vec3_scale(render::vec3_normalize(camera.right()), metres);
}

namespace {
// A click goes past a locked light to what is behind it.
std::vector<LightId> clickable_lights(f32 x, f32 y) {
    std::vector<LightId> ids;
    if (g_lights.subscribed_to == nullptr) return ids;
    const ui::ActorVisibility& visibility = g_lights.subscribed_to->visibility();
    for (u32 v : ui::light_icons_under(g_lights.icons, x, y, px(ui::kLightIconHitRadiusPx))) {
        const LightId id = g_lights.views[v].id;
        if (!visibility.locked_lights.contains(static_cast<u32>(id))) ids.push_back(id);
    }
    return ids;
}
}  // namespace

bool light_icon_under(ImVec2 origin) {
    const ImGuiIO& io = ImGui::GetIO();
    return !clickable_lights(io.MousePos.x - origin.x, io.MousePos.y - origin.y).empty();
}

bool pick_light_icon(Shell& s, ImVec2 origin) {
    const ImGuiIO& io = ImGui::GetIO();
    const f32 x = io.MousePos.x - origin.x;
    const f32 y = io.MousePos.y - origin.y;
    const std::optional<LightId> pick = g_lights.cycle.click(clickable_lights(x, y), x, y, ImGui::GetTime());
    if (!pick) return false;
    s.controller.select_light(*pick, io.KeyCtrl || io.KeyShift);
    return true;
}

namespace {

bool begin_probe_fields(const char* id) {
    if (!ImGui::BeginTable(id, 2, ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_PadOuterX)) return false;
    kit::TableSetupColumn(kit::label("Field"), ImGuiTableColumnFlags_WidthStretch, 0.34f);
    kit::TableSetupColumn(kit::label("Value"), ImGuiTableColumnFlags_WidthStretch, 0.66f);
    return true;
}

}  // namespace

namespace {

void report_probe(Shell& s, const Status& status) {
    for (const Diagnostic& d : status.diagnostics()) {
        log(s, log_level(d), d.message);
    }
}

struct ProbeUi {
    std::vector<ui::ProbeIcon>          icons;   // drawn last frame, image pixels
    std::optional<std::pair<u32, Vec3>> preview;
    bool                                editing{};
    u32                                 editing_row{};
    Vec3                                position{};
    Vec3                                size{};
};
ProbeUi g_probes;

std::optional<bakes::ProbeSet> own_probes(Shell& s) {
    const model::ProbeSetBody* body = bakes::document_probe_set(s.session().document());
    if (body == nullptr) return std::nullopt;
    return bakes::probe_set_from_body(*body);
}

void probe_field_label(const char* label) {
    ImGui::TableNextRow();
    ImGui::TableNextColumn();
    ImGui::AlignTextToFramePadding();
    kit::TextUnformatted(kit::text(label));
    ImGui::TableNextColumn();
    ImGui::SetNextItemWidth(-FLT_MIN);
}

}  // namespace

std::optional<u32> selected_probe(Shell& s) {
    const std::optional<ui::SceneObjectRef> object = s.controller.scene_object();
    if (!object || object->type != ui::SceneObjectRef::Type::ReflectionProbe || !s.session().is_open()) return std::nullopt;
    const std::optional<bakes::ProbeSet> set = own_probes(s);
    if (!set || object->index >= set->probes.size()) return std::nullopt;   // undone since it was selected
    return object->index;
}

bool draw_probes_group(Shell& s, float row_height, std::string_view search) {
    static scene_row::Group              group;
    const std::optional<bakes::ProbeSet> set = own_probes(s);
    if (!set) return false;
    const std::optional<u32>         selected = selected_probe(s);
    std::vector<scene_row::GroupRow> rows;
    for (u32 row = 0; row < set->probes.size(); ++row) rows.push_back({row, "Reflection point " + std::to_string(row + 1), ICON_LC_APERTURE, selected == row});
    bool shown = false;
    if (const auto row = scene_row::draw_group(group, "Reflection points", rows, search, s.controller.document_generation(), row_height, shown))
        s.controller.select_scene_object(ui::SceneObjectRef{ui::SceneObjectRef::Type::ReflectionProbe, static_cast<u32>(*row), *row});
    return shown;
}

void preview_probe(std::optional<std::pair<u32, Vec3>> preview) { g_probes.preview = preview; }

void draw_probe_icons(Shell& s, ImVec2 origin, ImVec2 image) {
    g_probes.icons.clear();
    if (!s.session().is_open() || in_game_view(s)) return;
    const bool markers = (viewport_layers(s) & render::kViewMarkers) != 0;
    const f32  radius = px(ui::kProbeIconRadiusPx);
    g_probes.icons = ui::probe_icons(s.session().document(), s.viewport.camera, image.x, image.y, radius, markers);
    const std::optional<u32> selected = selected_probe(s);
    if (new_layout() && !s.settings.all_icons) {
        std::erase_if(g_probes.icons, [&](const ui::ProbeIcon& icon) { return selected != icon.row; });
    }
    ImDrawList*              draw = ImGui::GetWindowDrawList();
    draw->PushClipRect(origin, ImVec2(origin.x + image.x, origin.y + image.y), true);
    for (const ui::ProbeIcon& icon : g_probes.icons) {
        ImVec2 at(origin.x + icon.x, origin.y + icon.y);
        if (g_probes.preview && g_probes.preview->first == icon.row) {
            const Vec3 p = g_probes.preview->second;
            const std::optional<ui::ScreenRect> moved = ui::projected_rect(s.viewport.camera, Aabb{p, p}, image.x, image.y);
            if (!moved) continue;
            at = ImVec2(origin.x + moved->x0, origin.y + moved->y0);
        }
        const bool  on = selected == icon.row;
        const ImU32 colour = on ? tok::accent : IM_COL32(190, 220, 255, 230);
        draw->AddCircleFilled(at, radius * 0.5f, colour);
        draw->AddCircle(at, radius, colour, 0, px(on ? 2.f : 1.5f));
    }
    draw->PopClipRect();
}

bool pick_probe_icon(Shell& s, ImVec2 origin) {
    const ImVec2             mouse = ImGui::GetIO().MousePos;
    const std::optional<u32> row = ui::probe_icon_at(g_probes.icons, mouse.x - origin.x, mouse.y - origin.y);
    if (!row) return false;
    s.controller.select_scene_object(ui::SceneObjectRef{ui::SceneObjectRef::Type::ReflectionProbe, *row, *row});
    return true;
}

bool probe_icon_under(ImVec2 origin) {
    const ImVec2 mouse = ImGui::GetIO().MousePos;
    return ui::probe_icon_at(g_probes.icons, mouse.x - origin.x, mouse.y - origin.y).has_value();
}

std::vector<u32> probes_in_drag_box(ImVec2 lo, ImVec2 hi) { return ui::probes_in_box(g_probes.icons, {lo.x, lo.y, hi.x, hi.y}); }

void delete_selected_probe(Shell& s) {
    const std::optional<u32> row = selected_probe(s);
    if (!row) return;
    g_probes.editing = false;
    report_probe(s, s.controller.delete_reflection_probe(*row));
}

void draw_probe_card(Shell& s) {
    const std::optional<u32>             row = selected_probe(s);
    const std::optional<bakes::ProbeSet> set = own_probes(s);
    if (!row || !set) return;
    kit::SubHeading(ICON_LC_BOX "  Reflection point");
    ImGui::PushTextWrapPos(0.f);
    kit::TextColored(to_vec4(tok::text_dim), "Captures the level around this point for the shiny surfaces near it. "
                                               "Its box is the room the reflection is fitted to.");
    ImGui::PopTextWrapPos();

    const Vec3 position = set->probes[*row].position;
    const Vec3 half = set->parallax[*row].half;
    if (!g_probes.editing || g_probes.editing_row != *row) {
        g_probes.editing = false;
        g_probes.position = position;
        g_probes.size = {half.x * 2.f, half.y * 2.f, half.z * 2.f};
    }
    bool changed = false, committed = false;
    if (begin_probe_fields("##reflection_probe")) {
        probe_field_label("Position");
        changed |= kit::DragFloat3(kit::label("##probe_position"), &g_probes.position.x, 0.05f, 0.f, 0.f, "%.2f m");
        committed |= ImGui::IsItemDeactivatedAfterEdit();
        probe_field_label("Box size");
        changed |= kit::DragFloat3(kit::label("##probe_box"), &g_probes.size.x, 0.05f, 0.1f, 4000.f, "%.2f m");
        committed |= ImGui::IsItemDeactivatedAfterEdit();
        ImGui::EndTable();
    }
    if (changed) {
        g_probes.editing = true;
        g_probes.editing_row = *row;
    }
    if (committed && g_probes.editing) {
        g_probes.editing = false;
        const Vec3 p = g_probes.position;
        if (p.x != position.x || p.y != position.y || p.z != position.z) {
            report_probe(s, s.controller.move_reflection_probe(*row, p));
        }
        const Vec3 h{std::max(g_probes.size.x, 0.1f) * 0.5f, std::max(g_probes.size.y, 0.1f) * 0.5f,
                     std::max(g_probes.size.z, 0.1f) * 0.5f};
        if (h.x != half.x || h.y != half.y || h.z != half.z) {
            report_probe(s, s.controller.set_reflection_probe_extent(*row, h));
        }
    }
    ImGui::Spacing();
    ImGui::PushTextWrapPos(0.f);
    kit::TextColored(to_vec4(tok::text_dim), "In the viewport: drag the arrows to move it. Finish the lighting to see the change.");
    ImGui::PopTextWrapPos();
    if (kit::Button("Delete reflection point", kit::Kind::Danger, kit::Size::Sm)) delete_selected_probe(s);
}

}  // namespace echo::shell
