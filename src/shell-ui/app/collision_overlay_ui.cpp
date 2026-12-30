#include "ui_kit.hpp"
#include "collision_overlay_ui.hpp"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstring>
#include <string>

#include <echo/codecs/physics_resource.hpp>
#include <echo/renderer/live_scene.hpp>
#include <echo/renderer/affine.hpp>
#include <ui/collision_overlay.hpp>
#include <ui/controller.hpp>
#include <ui/views.hpp>

#include <ui/gizmo_model.hpp>
#include <ui/scene_rows.hpp>

#include "panels.hpp"
#include "scene_row_paint.hpp"
#include "shell.hpp"
#include "theme.hpp"
#include "kit_imgui.hpp"

namespace echo::shell {

std::optional<ImVec2> to_screen(const render::Mat4& view_proj, const Vec3& p, ImVec2 origin, ImVec2 image);

namespace {

struct CollisionUi {
    bool                 on{};
    bool                 grab{};   // View > Grabbable surfaces: the same geometry tinted by grab class
    ui::CollisionOverlay& overlay = ui::level_collision_overlay();
    ui::SlabHandles      handles;
    bool                 editing{};   // a card field is being dragged
    u64                  editing_key{};
    Obb                  edit;
    Vec3                 euler{};
    std::string          message;
    const render::PreviewRenderer* published_to{};   // the renderer holding the overlay's view
    u64                  published_revision{};
    std::optional<Obb>   gizmo_preview;
    std::optional<u64>   held_until_rebuild;   // the overlay's view revision when a committed gizmo box was held
    u64                  held_key{};
    std::vector<std::pair<u64, ImVec2>> symbols;   // of the invisible shapes this frame, on the screen
};
CollisionUi g_collision;

Obb shown_box(const ui::OverlayItem& item) {
    const bool held_for_another = g_collision.held_until_rebuild && g_collision.held_key != item.key;
    return g_collision.gizmo_preview && !held_for_another ? *g_collision.gizmo_preview : g_collision.handles.shown(item);
}

struct PresetLabel { codecs::CollisionPreset preset; const char* name; const char* tip; };
constexpr PresetLabel kPresetLabels[] = {
    {codecs::CollisionPreset::BlockAll, "Blocks everything", "Players, bodies, discs and bullets all stop here. Right for smoothing a wall."},
    {codecs::CollisionPreset::OverlapGrabbable, "Grab only", "Hands can grab it and bullets stop, but bodies pass through."},
    {codecs::CollisionPreset::PlayersPass, "Players pass through", "Everything except players stops here."},
    {codecs::CollisionPreset::DiscOnly, "Discs only", "Only discs bounce off it, like the arena's shields."},
    {codecs::CollisionPreset::TeamedPlayersOnly, "Teamed players only", "Only players on a team collide with it."},
    {codecs::CollisionPreset::BlueTeamPasses, "Blue team passes", "Stops discs and the orange team, like the arena's blue barrier."},
    {codecs::CollisionPreset::OrangeTeamPasses, "Orange team passes", "Stops discs and the blue team, like the arena's orange barrier."},
};

ImU32 tint_colour(ui::OverlayTint tint) {
    switch (tint) {
        case ui::OverlayTint::Collision: return IM_COL32(120, 170, 230, 70);
        case ui::OverlayTint::Slab:      return IM_COL32(255, 150, 40, 230);
        case ui::OverlayTint::Edited:    return IM_COL32(255, 225, 70, 240);
        case ui::OverlayTint::Placed:    return IM_COL32(80, 225, 125, 240);
        case ui::OverlayTint::Selected:  return IM_COL32(255, 255, 255, 255);
        case ui::OverlayTint::AxisX:     return IM_COL32(235, 85, 85, 235);
        case ui::OverlayTint::AxisY:     return IM_COL32(110, 215, 95, 235);
        case ui::OverlayTint::AxisZ:     return IM_COL32(95, 145, 245, 235);
    }
    return IM_COL32_WHITE;
}

ui::inspect::Ray mouse_ray(const Shell& s, ImVec2 origin) {
    const ViewportView& v = s.viewport;
    const ImVec2        mouse = ImGui::GetIO().MousePos;
    const render::Ray   ray = render::ray_through_pixel(v.camera, mouse.x - origin.x, mouse.y - origin.y, v.texture_width, v.texture_height);
    return {ray.origin, render::vec3_normalize(ray.dir)};
}

render::Mat4 view_proj_of(const Shell& s, ImVec2 image) { return s.viewport.camera.view_proj(image.x / std::max(image.y, 1.f)); }

void draw_lines(ImDrawList* draw, const render::Mat4& view_proj, std::span<const ui::OverlayLine> lines, ImVec2 origin, ImVec2 image, f32 width) {
    for (const ui::OverlayLine& line : lines) {
        const std::optional<ImVec2> a = to_screen(view_proj, line.a, origin, image);
        const std::optional<ImVec2> b = to_screen(view_proj, line.b, origin, image);
        if (a && b) draw->AddLine(*a, *b, tint_colour(line.tint), width);
    }
}

void refresh_overlay(Shell& s) {
    g_collision.overlay.refresh(s.controller);
    if (g_collision.held_until_rebuild && *g_collision.held_until_rebuild != g_collision.overlay.view_revision() &&
        !g_collision.overlay.building()) {
        g_collision.held_until_rebuild.reset();
        g_collision.gizmo_preview.reset();
    }
}

const ui::OverlayItem* selected_item(Shell& s) {
    const std::optional<u64> key = selected_collision(s);
    if (!key) return nullptr;
    refresh_overlay(s);
    return g_collision.overlay.item(*key);
}

// In front of the camera, or out along the camera's ray to `at`.
bool place_from_camera(Shell& s, codecs::SmoothingKind kind, std::optional<Vec3> at = std::nullopt) {
    const ViewportView& v = s.viewport;
    if (v.texture_width == 0 || v.texture_height == 0) {
        g_collision.message = "Show the viewport first: the collision goes in front of its camera.";
        return false;
    }
    const render::Ray centre = render::ray_through_pixel(v.camera, v.texture_width * 0.5f, v.texture_height * 0.5f, v.texture_width, v.texture_height);
    Vec3 eye = centre.origin;
    Vec3 dir = render::vec3_normalize(centre.dir);
    f32  distance = std::clamp(v.orbit_distance, 2.f, 15.f);
    if (at) {   // stands on the clicked point, upright and turned to the camera
        const f32 level = std::hypot(dir.x, dir.z);
        const f32 half_height = kind == codecs::SmoothingKind::Panel ? 1.f : 0.5f;
        dir = level > 1e-3f ? Vec3{dir.x / level, 0.f, dir.z / level} : Vec3{0.f, 0.f, -1.f};
        distance = 1.f;
        eye = {at->x - dir.x, at->y + half_height, at->z - dir.z};
    }
    const Result<u64> placed = ui::place_smoothing_shape(s.controller, kind, eye, dir, distance);
    if (placed.has_value()) {
        g_collision.on = true;
        g_collision.message.clear();
    } else {
        g_collision.message = "The collision could not be added to this level.";
    }
    return placed.has_value();
}

constexpr f32 kSymbolRadius = 11.f;

const char* shape_icon(bool wall) { return wall ? ICON_LC_SQUARE : ICON_LC_BOX; }

void select_collision(Shell& s, u64 key) { s.controller.select_scene_object(ui::SceneObjectRef{ui::SceneObjectRef::Type::CollisionBody, 0, key}); }

// Read again only when the map's collision changes.
std::span<const ui::InvisibleShape> placed_shapes(Shell& s) {
    static std::vector<ui::InvisibleShape>    shapes;
    static std::optional<std::pair<u64, u64>> read;
    const std::pair<u64, u64>                 now{s.controller.document_generation(), s.controller.collision_revision()};
    if (read != now) shapes = ui::invisible_shapes(s.controller), read = now;
    return shapes;
}

// In the normal view: a faint outline and a symbol to click, on and off with the icons of areas.
void draw_invisible_shapes(Shell& s, ImVec2 origin, ImVec2 image) {
    const bool areas = (s.settings.gizmo_categories & 1u << static_cast<u32>(ui::GizmoCategory::Volumes)) != 0;
    if (!s.session().is_open() || !areas || (viewport_layers(s) & render::kViewMarkers) == 0) return;
    const std::optional<u64> selected = selected_collision(s);
    const render::Mat4       view_proj = view_proj_of(s, image);
    ImDrawList*              draw = ImGui::GetWindowDrawList();
    draw->PushClipRect(origin, ImVec2(origin.x + image.x, origin.y + image.y), true);
    for (const ui::InvisibleShape& shape : placed_shapes(s)) {
        if (selected == shape.key) continue;   // its handles show it
        const std::array<Vec3, 8> corners = ui::obb_corners(shape.box);
        for (int i = 0; i < 8; ++i) {
            for (const int bit : {1, 2, 4}) {
                if ((i & bit) != 0) continue;
                const std::optional<ImVec2> a = to_screen(view_proj, corners[i], origin, image), b = to_screen(view_proj, corners[i | bit], origin, image);
                if (a && b) draw->AddLine(*a, *b, IM_COL32(80, 225, 125, 120), px(1));
            }
        }
        const std::optional<ImVec2> at = to_screen(view_proj, shape.box.pos, origin, image);
        if (!at) continue;
        const char*  icon = shape_icon(shape.wall);
        const ImVec2 size = ImGui::CalcTextSize(icon);
        draw->AddCircleFilled(*at, px(kSymbolRadius), IM_COL32(0, 0, 0, 130));
        kit::AddText(draw, ImVec2(at->x - size.x * 0.5f, at->y - size.y * 0.5f), IM_COL32(150, 240, 180, 230), kit::text(icon));
        g_collision.symbols.emplace_back(shape.key, *at);
    }
    draw->PopClipRect();
}

bool begin_card_fields(const char* id) {
    if (!ImGui::BeginTable(id, 2, ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_PadOuterX)) return false;
    kit::TableSetupColumn(kit::label("Field"), ImGuiTableColumnFlags_WidthStretch, 0.34f);
    kit::TableSetupColumn(kit::label("Value"), ImGuiTableColumnFlags_WidthStretch, 0.66f);
    return true;
}

void card_label(const char* label, const char* tip_key) {
    ImGui::TableNextRow();
    ImGui::TableNextColumn();
    ImGui::AlignTextToFramePadding();
    kit::TextUnformatted(kit::text(label));
    item_tooltip(tip_key);
    ImGui::TableNextColumn();
    ImGui::SetNextItemWidth(-FLT_MIN);
}

}  // namespace

bool add_smoothing_shape(Shell& s, bool panel, std::optional<Vec3> at) {
    return place_from_camera(s, panel ? codecs::SmoothingKind::Panel : codecs::SmoothingKind::Box, at);
}

std::optional<u64> selected_collision(const Shell& s) {
    const std::optional<ui::SceneObjectRef> object = s.controller.scene_object();
    if (!object || object->type != ui::SceneObjectRef::Type::CollisionBody) return std::nullopt;
    return object->key;
}

void draw_collision_overlay(Shell& s, ImVec2 origin, ImVec2 image) {
    // The geometry draws in the renderer's own frame (set_collision_view), with the camera the image was rendered
    // with; here it is only kept current and labelled.
    const bool shown = (g_collision.on || g_collision.grab) && s.session().is_open() && s.renderer != nullptr;
    g_collision.symbols.clear();
    if (!shown) {
        draw_invisible_shapes(s, origin, image);
        if (g_collision.published_to != nullptr && g_collision.published_to == s.renderer.get()) {
            s.renderer->set_collision_view(nullptr);
            redraw_viewport(s);
        }
        g_collision.published_to = nullptr;
        return;
    }
    g_collision.overlay.follow_render_mesh(s.renderer->live_scene().mesh(), s.renderer->live_scene().geometry_serial());
    g_collision.overlay.set_grab_view(g_collision.grab);
    refresh_overlay(s);
    if (g_collision.published_to != s.renderer.get() || g_collision.published_revision != g_collision.overlay.view_revision()) {
        s.renderer->set_collision_view(g_collision.overlay.view());
        g_collision.published_to = s.renderer.get();
        g_collision.published_revision = g_collision.overlay.view_revision();
        redraw_viewport(s);
    }
    const bool   building = g_collision.overlay.building();
    std::string  legend = building                                      ? "Building collision view..."
                          : !g_collision.overlay.build_error().empty() ? g_collision.overlay.build_error()
                                   : "Collision:  blue = on visible surfaces   orange = invisible slab   yellow = moved slab   green = added";
    if (g_collision.grab && !building && g_collision.overlay.build_error().empty()) {
        const ui::CollisionOverlay::GrabCounts n = g_collision.overlay.grab_counts();
        legend = "Hands:  green = grabbable (" + std::to_string(n.grabbable) + ")   amber = push off only (" + std::to_string(n.push_only)
                 + ")   red = hands and players pass (" + std::to_string(n.pass_through) + ")";
    }
    ImDrawList*  draw = ImGui::GetWindowDrawList();
    const ImVec2 size = ImGui::CalcTextSize(legend.c_str());
    const ImVec2 at(origin.x + image.x - size.x - px(18), origin.y + px(10));
    draw->PushClipRect(origin, ImVec2(origin.x + image.x, origin.y + image.y), true);
    draw->AddRectFilled(at, ImVec2(at.x + size.x + px(16), at.y + size.y + px(8)), IM_COL32(0, 0, 0, 170), px(4));
    kit::AddText(draw, ImVec2(at.x + px(8), at.y + px(4)), IM_COL32(235, 235, 235, 255), kit::text(legend.c_str()));
    draw->PopClipRect();
}

bool draw_invisible_shapes_group(Shell& s, float row_height, std::string_view search) {
    static scene_row::Group          group;
    const std::optional<u64>         selected = selected_collision(s);
    std::vector<scene_row::GroupRow> rows;
    for (const ui::InvisibleShape& shape : placed_shapes(s)) rows.push_back({shape.key, shape.name, shape_icon(shape.wall), selected == shape.key});
    bool shown = false;
    if (const auto key = scene_row::draw_group(group, "Invisible blocks and walls", rows, search, s.controller.document_generation(), row_height, shown)) select_collision(s, *key);
    return shown;
}

bool pick_collision_slab(Shell& s, ImVec2 origin) {
    if (!s.session().is_open()) return false;
    const ImVec2 mouse = ImGui::GetIO().MousePos;
    for (const auto& [key, at] : g_collision.symbols) {
        if (std::hypot(at.x - mouse.x, at.y - mouse.y) > px(kSymbolRadius)) continue;
        select_collision(s, key);
        return true;
    }
    if (!g_collision.on) return false;
    g_collision.overlay.refresh(s.controller);
    const std::optional<u64> key = g_collision.overlay.pick(mouse_ray(s, origin));
    if (!key) return false;
    s.controller.select_scene_object(ui::SceneObjectRef{ui::SceneObjectRef::Type::CollisionBody, 0, *key});
    return true;
}

bool select_collision_in_box(Shell& s, ImVec2 lo, ImVec2 hi) {
    if (!g_collision.on || !s.session().is_open()) return false;
    g_collision.overlay.refresh(s.controller);
    const ViewportView& v = s.viewport;
    const ImVec2        image(static_cast<f32>(v.texture_width), static_cast<f32>(v.texture_height));
    const render::Mat4  view_proj = view_proj_of(s, image);
    std::optional<u64>  nearest;
    f32                 best = FLT_MAX;
    for (const ui::OverlayItem& item : g_collision.overlay.items()) {
        bool inside = true;
        for (const Vec3& corner : ui::obb_corners(item.box)) {
            const std::optional<ImVec2> at = to_screen(view_proj, corner, ImVec2(0.f, 0.f), image);
            if (!at || at->x < lo.x || at->y < lo.y || at->x > hi.x || at->y > hi.y) {
                inside = false;
                break;
            }
        }
        const Vec3 d{item.box.pos.x - v.camera.eye.x, item.box.pos.y - v.camera.eye.y, item.box.pos.z - v.camera.eye.z};
        const f32  distance = d.x * d.x + d.y * d.y + d.z * d.z;
        if (inside && distance < best) {
            nearest = item.key;
            best = distance;
        }
    }
    if (!nearest) return false;
    s.controller.select_scene_object(ui::SceneObjectRef{ui::SceneObjectRef::Type::CollisionBody, 0, *nearest});
    return true;
}

std::optional<std::pair<u64, Obb>> selected_collision_box(Shell& s) {
    const ui::OverlayItem* item = selected_item(s);
    if (item == nullptr) return std::nullopt;
    return std::pair{item->key, shown_box(*item)};
}

void preview_collision_box(std::optional<Obb> box) {
    g_collision.gizmo_preview = box;
    g_collision.held_until_rebuild.reset();
}

void set_grab_view(bool on) { g_collision.grab = on; }
bool grab_view_shown() { return g_collision.grab; }

void hold_collision_box(u64 key, const Obb& box) {
    g_collision.gizmo_preview = box;
    g_collision.held_until_rebuild = g_collision.overlay.view_revision();
    g_collision.held_key = key;
}

void set_collision_view(bool on) { g_collision.on = on; }
bool collision_view_shown() { return g_collision.on; }

bool collision_handle_hovered() { return g_collision.handles.hovered() || g_collision.handles.active(); }

std::optional<float> collision_face_handle_clearance(Shell& s, ImVec2 origin, ImVec2 image) {
    const ui::OverlayItem* item = selected_item(s);
    if (item == nullptr) return std::nullopt;
    const Obb                    box = shown_box(*item);
    const f32                    metres_per_pixel = 2.f * std::tan(s.viewport.camera.fovy * 0.5f) / std::max(image.y, 1.f);
    std::vector<ui::OverlayLine> lines;
    std::vector<Vec3>            dots;
    ui::slab_handle_shapes(box, ui::slab_handle_radius(box, s.viewport.camera.eye, metres_per_pixel), lines, dots);
    const render::Mat4          view_proj = view_proj_of(s, image);
    const std::optional<ImVec2> centre = to_screen(view_proj, box.pos, origin, image);
    if (!centre) return std::nullopt;
    std::optional<float> nearest;
    for (std::size_t i = 1; i < dots.size() && i <= 6; ++i) {   // [0] is the centre, [1..6] the faces
        const std::optional<ImVec2> at = to_screen(view_proj, dots[i], origin, image);
        if (!at) continue;
        const float distance = std::hypot(at->x - centre->x, at->y - centre->y);
        if (distance > gizmo_centre_zone() && (!nearest || distance < *nearest)) nearest = distance;
    }
    return nearest;
}

float gizmo_centre_zone() { return px(36.f); }

bool run_collision_handles(Shell& s, ImVec2 origin, ImVec2 image, bool inside, bool pressed) {
    const ui::OverlayItem* item = selected_item(s);
    ui::SlabHandleInput    in;
    in.has_ray = inside || g_collision.handles.active();
    if (in.has_ray) in.ray = mouse_ray(s, origin);
    in.pressed = pressed && g_collision.handles.hovered();
    in.down = ImGui::IsMouseDown(ImGuiMouseButton_Left);
    in.escape = ImGui::IsKeyPressed(ImGuiKey_Escape, false);
    in.metres_per_pixel = 2.f * std::tan(s.viewport.camera.fovy * 0.5f) / std::max(image.y, 1.f);
    in.grid = s.snap ? s.snap_move : 0.f;
    in.angle_deg = s.snap ? s.snap_angle : 0.f;
    const bool was_dragging = g_collision.handles.active();
    g_collision.handles.run(s.controller, item, in);
    if (was_dragging && !g_collision.handles.active()) {
        const bool committed = g_collision.handles.last_status().ok();
        g_collision.message = committed ? "" : "The collision could not be moved there.";
        // As after a gizmo drag: the overlay shows the old box until its worker rebuild lands.
        const std::optional<codecs::SmoothingCollision> stored = item && committed ? s.controller.smoothing_record(item->key) : std::nullopt;
        if (stored && std::memcmp(&stored->box, &item->box, sizeof(Obb)) != 0) hold_collision_box(item->key, stored->box);
    }
    if (item == nullptr) return false;

    const Obb                    box = shown_box(*item);
    std::vector<ui::OverlayLine> lines;
    std::vector<Vec3>            dots;
    ui::slab_handle_shapes(box, ui::slab_handle_radius(box, s.viewport.camera.eye, in.metres_per_pixel), lines, dots);
    const render::Mat4 view_proj = view_proj_of(s, image);
    ImDrawList*        draw = ImGui::GetWindowDrawList();
    draw->PushClipRect(origin, ImVec2(origin.x + image.x, origin.y + image.y), true);
    draw_lines(draw, view_proj, lines, origin, image, px(1.5f));
    for (std::size_t i = 0; i < dots.size(); ++i) {
        const std::optional<ImVec2> at = to_screen(view_proj, dots[i], origin, image);
        if (!at) continue;
        draw->AddCircleFilled(*at, px(i == 0 ? 6.f : 5.f), i == 0 ? IM_COL32(255, 255, 255, 240) : IM_COL32(255, 200, 60, 240));
        draw->AddCircle(*at, px(i == 0 ? 6.f : 5.f), IM_COL32(0, 0, 0, 160), 0, px(1));
    }
    draw->PopClipRect();
    return g_collision.handles.active() || in.pressed;
}

void delete_selected_collision(Shell& s) {
    const std::optional<u64> key = selected_collision(s);
    if (!key) return;
    g_collision.handles.reset();
    g_collision.editing = false;
    const Status deleted = s.controller.delete_smoothing(*key);
    if (deleted.ok()) {
        s.controller.select_scene_object(std::nullopt);
        g_collision.message.clear();
    } else {
        g_collision.message = "The collision could not be deleted.";
    }
}

void draw_collision_card(Shell& s) {
    const u64              key = *selected_collision(s);
    const ui::OverlayItem* item = selected_item(s);
    const std::span<const ui::InvisibleShape> shapes = placed_shapes(s);
    const auto             shape = std::ranges::find(shapes, key, &ui::InvisibleShape::key);
    const bool             placed = shape != shapes.end();
    kit::PushFont(kit::Font::Title);
    kit::TextUnformatted(kit::text(!placed       ? ICON_LC_BRICK_WALL "  Collision Slab"
                                   : shape->wall ? ICON_LC_SQUARE "  Invisible wall"
                                                 : ICON_LC_BOX "  Invisible block"));
    kit::PopFont();
    ImGui::PushTextWrapPos(0.f);
    if (item == nullptr) {
        kit::TextColored(to_vec4(tok::text_dim), kit::text(placed ? "Its settings appear here in a moment." : "This collision is no longer in the level. Undo brings it back."));
        ImGui::PopTextWrapPos();
        return;
    }
    kit::TextColored(to_vec4(tok::text_dim), kit::format("%s",
                       placed ? "Invisible collision you added. Players and bullets hit it, but it is never drawn in the game."
                              : "Invisible collision the level ships with to smooth walls and edges. No object owns it. "
                                "Players and bullets hit it, but it is never drawn in the game."));
    if (!placed && item->edited) kit::TextColored(to_vec4(tok::text_dim), "Moved or resized from where it shipped.");
    ImGui::PopTextWrapPos();

    if (!g_collision.editing || g_collision.editing_key != key) {
        g_collision.editing = false;
        g_collision.edit = shown_box(*item);
        g_collision.euler = ui::euler_degrees_of(g_collision.edit.rot);
    }
    bool changed = false, committed = false;
    Vec3 size{g_collision.edit.half.x * 2.f, g_collision.edit.half.y * 2.f, g_collision.edit.half.z * 2.f};
    if (begin_card_fields("##collision_slab")) {
        kit::PushFont(kit::Font::Mono);
        card_label("Position", "slab.position");
        changed |= kit::DragFloat3(kit::label("##position"), &g_collision.edit.pos.x, 0.05f, 0.f, 0.f, "%.2f m");
        committed |= ImGui::IsItemDeactivatedAfterEdit();
        card_label("Rotation", "slab.rotation");
        if (kit::DragFloat3(kit::label("##rotation"), &g_collision.euler.x, 0.5f, 0.f, 0.f, "%.1f\xc2\xb0")) {
            g_collision.edit.rot = ui::quat_from_euler_degrees(g_collision.euler);
            changed = true;
        }
        committed |= ImGui::IsItemDeactivatedAfterEdit();
        card_label("Size", "slab.size");
        if (kit::DragFloat3(kit::label("##size"), &size.x, 0.02f, 0.02f, 500.f, "%.2f m")) {
            g_collision.edit.half = {std::max(size.x, 0.02f) * 0.5f, std::max(size.y, 0.02f) * 0.5f, std::max(size.z, 0.02f) * 0.5f};
            changed = true;
        }
        committed |= ImGui::IsItemDeactivatedAfterEdit();
        kit::PopFont();

        card_label("Stops", "slab.collision");
        const PresetLabel* current = nullptr;
        for (const PresetLabel& label : kPresetLabels) {
            const codecs::CollisionPresetSpec* spec = codecs::collision_preset_spec(static_cast<u32>(label.preset));
            if (spec != nullptr && spec->filter == item->filter) current = &label;
        }
        if (kit::BeginCombo(kit::label("##stops"), kit::opt_text(current != nullptr ? current->name : "Custom (as the level shipped it)"))) {
            for (const PresetLabel& label : kPresetLabels) {
                if (kit::Selectable(kit::gated_label(label.name), &label == current)) {
                    const codecs::CollisionPresetSpec* spec = codecs::collision_preset_spec(static_cast<u32>(label.preset));
                    if (spec != nullptr && !s.controller.set_smoothing_filter(key, spec->filter).ok()) {
                        g_collision.message = "That setting could not be applied.";
                    }
                }
                if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) kit::SetTooltip(kit::format("%s", label.tip));
            }
            ImGui::EndCombo();
        }
        ImGui::EndTable();
    }
    if (changed) {
        g_collision.editing = true;
        g_collision.editing_key = key;
    }
    if (committed && g_collision.editing) {
        g_collision.editing = false;
        if (!s.controller.set_smoothing_box(key, g_collision.edit).ok()) g_collision.message = "The collision could not be changed that way.";
    }

    ImGui::Spacing();
    ImGui::PushTextWrapPos(0.f);
    kit::TextColored(to_vec4(tok::text_dim), "In the viewport: drag the white dot to move it, a yellow dot to resize one side, "
                                               "and a ring to turn it, or use the Move, Rotate and Scale gizmo (W, E, R). "
                                               "Undo works as usual.");
    ImGui::PopTextWrapPos();
    if (kit::Button(ICON_LC_TRASH_2 "  Delete", kit::Kind::Secondary, kit::Size::Md, "slab.delete")) delete_selected_collision(s);
    if (!g_collision.message.empty()) {
        ImGui::PushTextWrapPos(0.f);
        kit::TextColored(ImVec4(1.f, 0.6f, 0.35f, 1.f), kit::format("%s", g_collision.message.c_str()));
        ImGui::PopTextWrapPos();
    }
}

void draw_add_smoothing_menu(Shell& s) {
    if (!kit::BeginMenu(kit::label(ICON_LC_BRICK_WALL "  Add Smoothing Collision"), kit::EnabledIf{s.session().is_open(), "why.menu.no_map"})) {
        item_tooltip("menu.edit.add_smoothing");
        return;
    }
    if (kit::MenuItem(kit::label(ICON_LC_BOX "  Box"))) place_from_camera(s, codecs::SmoothingKind::Box);
    item_tooltip("menu.edit.add_smoothing.box");
    if (kit::MenuItem(kit::label(ICON_LC_SQUARE "  Panel"))) place_from_camera(s, codecs::SmoothingKind::Panel);
    item_tooltip("menu.edit.add_smoothing.panel");
    ImGui::EndMenu();
}

namespace {
GrabViewItemProbe g_grab_item;
}  // namespace

void draw_collision_view_item(Shell& s) {
    kit::MenuItem(kit::label(ICON_LC_BRICK_WALL "  Collision"), nullptr, &g_collision.on, kit::EnabledIf{s.session().is_open(), "why.menu.no_map"});
    kit::MenuItem(kit::label(ICON_LC_HAND "  Grabbable surfaces"), nullptr, &g_collision.grab, kit::EnabledIf{s.session().is_open(), "why.menu.no_map"});
    const ImVec2 lo = ImGui::GetItemRectMin(), hi = ImGui::GetItemRectMax();
    g_grab_item = {(lo.x + hi.x) * 0.5f, (lo.y + hi.y) * 0.5f, ImGui::GetFrameCount()};
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) {
        kit::SetTooltip("Tints the level's collision by what hands can do: green surfaces can be grabbed, amber ones only "
                          "pushed off, red ones let hands and players through. Make grabbable is under Collision in Details.");
    }
    item_tooltip("menu.view.collision");
}

void collision_toolbar_button(Shell& s) {
    ImGui::SameLine();
    if (toolbar_button(ICON_LC_BRICK_WALL, "Collision", "toolbar.collision", g_collision.on ? ButtonKind::Toggled : ButtonKind::Plain,
                       s.session().is_open())) {
        g_collision.on = !g_collision.on;
    }
}

}  // namespace echo::shell
