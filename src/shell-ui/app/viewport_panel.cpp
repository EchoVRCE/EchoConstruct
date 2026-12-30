#include <algorithm>
#include <imgui_internal.h>
#include <ui/vis_preview.hpp>
#include <cmath>
#include <cstdio>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <echo/renderer/live_scene.hpp>
#include <ui/box_select.hpp>

#include "viewport_bookmarks.hpp"
#include "collision_overlay_ui.hpp"
#include <ui/light_gizmos.hpp>
#include <ui/transform_gesture.hpp>
#include <ui/tube_assembly.hpp>
#include <ui/object_ref.hpp>
#include <ui/handle_math.hpp>
#include <ui/inspect_setup.hpp>

#include "commands.hpp"
#include "material_drop.hpp"
#include "mouse_prefs.hpp"
#include "getting_started.hpp"
#include "gizmo_overlay.hpp"
#include <echo/persistence/backdrop_edits.hpp>

#include "hierarchy_state.hpp"
#include "light_overlay.hpp"
#include "panels.hpp"
#include "screens_page.hpp"
#include "selection_drag.hpp"
#include "volumetric_light_ui.hpp"
#include "viewport_tools.hpp"
#include <ui/view_fov.hpp>

#include "bake_ui.hpp"
#include "viewport_hooks.hpp"
#include "viewport_tool_hooks.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"
#include "ui_mode.hpp"
#include "library_part.hpp"
#include "new_layout.hpp"
#include <ui/shell_layout.hpp>
#include <ui/ux6_parts.hpp>
#include "spawn_chip.hpp"
#include "user_hidden.hpp"
#include "viewport_ortho.hpp"
#include "editors/model_lods_card.hpp"

namespace echo::shell {

void tick_player_view(Shell&);   // player_view.cpp

namespace {

bool g_context_requested = false;

struct BoxSelect {
    bool   armed{};
    ImVec2 start{};   // screen pixels, where the left press landed
};
BoxSelect g_box;

constexpr f32 kLookRadiansPerPixel = 0.0035f;
constexpr f32 kClickSlopPixels = 4.f;   // a left press that moves less than this and lets go is a click
constexpr f32 kSprintMultiplier = 5.f;
constexpr f32 kSpeedWheelStep = 1.25f;

void pan(ViewportView& v, f32 dx, f32 dy, f32 view_height) {
    const f32 metres_per_pixel = render::metres_per_pixel(v.camera, v.orbit_distance, view_height);
    v.camera.eye = render::vec3_add(v.camera.eye, render::vec3_scale(v.camera.right(), -dx * metres_per_pixel));
    v.camera.eye = render::vec3_add(v.camera.eye, render::vec3_scale(v.camera.up(), dy * metres_per_pixel));
}

void fly(ViewportView& v, const MousePrefs& prefs) {
    POINT cursor{};
    GetCursorPos(&cursor);
    const int dx = cursor.x - v.fly_anchor_x;
    const int dy = cursor.y - v.fly_anchor_y;
    if (dx != 0 || dy != 0) {
        SetCursorPos(v.fly_anchor_x, v.fly_anchor_y);
        v.camera.projection = render::Projection::Perspective;   // turning a flat view leaves it, as in Blender
    }

    const auto axis = [](ImGuiKey plus, ImGuiKey minus) {
        return (ImGui::IsKeyDown(plus) ? 1.f : 0.f) - (ImGui::IsKeyDown(minus) ? 1.f : 0.f);
    };
    render::CameraInput input =
        render::mouse_look(v.camera, static_cast<f32>(dx), static_cast<f32>(prefs.invert_y ? -dy : dy), kLookRadiansPerPixel);
    input.forward = axis(ImGuiKey_W, ImGuiKey_S);
    input.strafe = axis(ImGuiKey_D, ImGuiKey_A);
    input.lift = axis(ImGuiKey_E, ImGuiKey_Q);
    input.speed_scale = (ImGui::GetIO().KeyShift ? kSprintMultiplier : 1.f) * prefs.fly_speed;
    input.dt = std::min(ImGui::GetIO().DeltaTime, 0.1f);
    render::apply(v.camera, input);

    const f32 wheel = ImGui::GetIO().MouseWheel;
    if (wheel != 0.f) {
        v.camera.speed = std::clamp(v.camera.speed * std::pow(kSpeedWheelStep, wheel), 0.05f, 5000.f);
    }
    ImGui::SetMouseCursor(ImGuiMouseCursor_None);
}

struct ViewportClicks {
    bool pick{};      // a left click: not on a gizmo handle, not an Alt-orbit, no drag
    bool press{};     // the left press that may become that click, this frame
};

// The input catcher as it stood at the end of the last frame. The camera moves at the top of the frame, before
// anything projects a point, so it reads the catcher's hover and press from then.
struct Catcher {
    bool hovered{};
    bool active{};
    bool wheel{};   // the wheel zooms: also over a handle, an icon or a bar on the map
};
Catcher           g_catcher;
render::FlyCamera g_camera_at_right_press;

bool same_view(const render::FlyCamera& a, const render::FlyCamera& b) {
    const Vec3 fa = a.forward();
    const Vec3 fb = b.forward();
    return a.eye.x == b.eye.x && a.eye.y == b.eye.y && a.eye.z == b.eye.z && fa.x == fb.x && fa.y == fb.y
           && fa.z == fb.z;
}

// Fly, orbit, pan and wheel, first thing in the viewport's frame: the icons, handles and gizmo drawn after it and
// the image rendered after ImGui all use the camera it leaves. True for a right click that neither turned nor moved
// the camera.
bool move_camera(Shell& s, f32 view_height) {
    ViewportView&  v = s.viewport;
    const ImGuiIO& io = ImGui::GetIO();
    if (g_catcher.hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
        g_camera_at_right_press = v.camera;
        POINT cursor{};
        GetCursorPos(&cursor);
        v.fly_anchor_x = cursor.x;
        v.fly_anchor_y = cursor.y;
        v.flying = true;
    }
    bool context = false;
    if (v.flying && !ImGui::IsMouseDown(ImGuiMouseButton_Right)) {
        v.flying = false;
        context = same_view(v.camera, g_camera_at_right_press);
    }
    if (v.flying) {
        fly(v, mouse_prefs(s));
        return false;
    }
    if (g_catcher.active && io.KeyAlt && !selection_drag_armed() && ImGui::IsMouseDragging(ImGuiMouseButton_Left, 0.f)) {
        if (v.camera.projection == render::Projection::Ortho) {
            v.camera.projection = render::Projection::Perspective;
            redraw_viewport(s);
        }
        const MousePrefs& prefs = mouse_prefs(s);
        render::orbit(v.camera, v.orbit_distance, io.MouseDelta.x, prefs.invert_y ? -io.MouseDelta.y : io.MouseDelta.y,
                      kLookRadiansPerPixel * prefs.orbit_speed);
    }
    if (g_catcher.active && ImGui::IsMouseDragging(ImGuiMouseButton_Middle, 0.f)) {
        pan(v, io.MouseDelta.x, io.MouseDelta.y, view_height);
    }
    if (g_catcher.wheel && io.MouseWheel != 0.f && v.camera.projection == render::Projection::Ortho) {
        v.camera.ortho_height = std::clamp(v.camera.ortho_height * std::pow(0.88f, io.MouseWheel), 0.25f, 5000.f);
        redraw_viewport(s);   // the pose is unchanged, so only this says the image is stale
    } else if (g_catcher.wheel && io.MouseWheel != 0.f) {
        const f32 step = std::max(v.orbit_distance * 0.12f, 0.25f) * io.MouseWheel;
        v.camera.eye = render::vec3_add(v.camera.eye, render::vec3_scale(v.camera.forward(), step));
        v.orbit_distance = std::max(v.orbit_distance - step, 0.5f);
    }
    return context;
}

// False over a list on the map that scrolls itself, and while something is dragged.
bool wheel_over_map(ImVec2 at, ImVec2 size) {
    const ImGuiWindow* under = ImGui::GetCurrentContext()->HoveredWindow;
    return ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows) && ImGui::IsMouseHoveringRect(at, ImVec2(at.x + size.x, at.y + size.y))
           && (under == nullptr || under == ImGui::GetCurrentWindow() || under->ScrollMax.y <= 0.f);
}

// `local` is where the image starts inside the window; the input catcher lies exactly over it.
ViewportClicks viewport_input(ViewportView& v, ImVec2 local, ImVec2 size, bool handles_took_press) {
    ImGuiIO& io = ImGui::GetIO();
    ImGui::SetCursorPos(local);
    g_catcher = {.wheel = wheel_over_map(ImGui::GetCursorScreenPos(), size)};
    // ImGuizmo only grabs when no ImGui item is hovered, so over a handle the catcher stands aside.
    if (!v.flying && gizmo_hot()) return {};
    ImGui::SetNextItemAllowOverlap();
    ImGui::InvisibleButton("##viewport_input", size,
                           ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonRight
                               | ImGuiButtonFlags_MouseButtonMiddle);
    g_catcher.hovered = ImGui::IsItemHovered();
    g_catcher.active = ImGui::IsItemActive();
    g_catcher.wheel |= g_catcher.hovered;
    static bool press_is_pick = false;
    if (ImGui::IsItemActivated()) {
        press_is_pick = ImGui::IsMouseClicked(ImGuiMouseButton_Left) && !io.KeyAlt && !gizmo_hot() && !handles_took_press;
    }
    const bool clicked = ImGui::IsItemDeactivated() && press_is_pick && ImGui::IsMouseReleased(ImGuiMouseButton_Left)
                         && io.MouseDragMaxDistanceSqr[ImGuiMouseButton_Left] < kClickSlopPixels * kClickSlopPixels;
    if (v.flying) return {};
    return {clicked, ImGui::IsItemActivated() && press_is_pick};
}

// Right click, as in Unreal: an unselected object under the cursor becomes the selection; empty
// space keeps the selection the menu then acts on.
void select_for_context_menu(Shell& s, ImVec2 image_origin) {
    if (select_zone_under_mouse(s, image_origin)) return;
    const ImGuiIO&                io = ImGui::GetIO();
    const std::optional<ClickHit> hit = click_hit(s, io.MousePos.x - image_origin.x, io.MousePos.y - image_origin.y);
    if (hit && !s.controller.selection().contains(hit->at.actor)) {
        s.controller.select(std::span<const ActorId>(&hit->at.actor, 1), ui::SelectMode::Replace);
    }
}

// Alt-click picks one row of an actor (a strip, a dot grid, a panel). A release after the drag of an Alt-orbit does not.
bool alt_click_in_image(const ViewportView& v, ImVec2 image_origin) {
    const ImGuiIO& io = ImGui::GetIO();
    if (!io.KeyAlt || !ImGui::IsMouseReleased(ImGuiMouseButton_Left) || !ImGui::IsWindowHovered()) return false;
    const ImVec2 drag = ImGui::GetMouseDragDelta(ImGuiMouseButton_Left, 0.f);
    if (drag.x * drag.x + drag.y * drag.y > 9.f) return false;
    const f32 x = io.MousePos.x - image_origin.x;
    const f32 y = io.MousePos.y - image_origin.y;
    return x >= 0.f && y >= 0.f && x < static_cast<f32>(v.texture_width) && y < static_cast<f32>(v.texture_height);
}

// The level backdrop has no actor. A click that reaches it with nothing nearer names the draw in the Inspector.
bool select_backdrop_under(Shell& s, ImVec2 image_origin, const std::optional<render::PickHit>& hit,
                           ui::SelectMode mode = ui::SelectMode::Replace) {
    if (!backdrop_shown(s)) return false;
    const ViewportView& v = s.viewport;
    const ImGuiIO&      io = ImGui::GetIO();
    const render::Ray   ray = render::ray_through_pixel(v.camera, io.MousePos.x - image_origin.x, io.MousePos.y - image_origin.y,
                                                        v.texture_width, v.texture_height);
    const std::optional<render::LiveScene::BackdropHit> back = s.renderer->live_scene().pick_backdrop(ray, persist::undrawn_backdrop(s.controller.document()));
    if (!back) return false;
    // pick_hit steps its origin past skipped actors, so compare world distances, not ray parameters.
    if (hit && render::vec3_length(render::vec3_sub(hit->point, ray.origin)) <= back->distance * render::vec3_length(ray.dir)) return false;
    const std::vector<render::LiveScene::BackdropDraw> draws = s.renderer->live_scene().backdrop_draws();
    if (back->draw >= draws.size()) return false;
    const ui::BackdropPick pick{back->draw, draws[back->draw].piece};
    s.controller.select_backdrop(std::span(&pick, 1), mode);
    return true;
}

void pick_part_at_mouse(Shell& s, ImVec2 image_origin) {
    const ViewportView& v = s.viewport;
    const ImGuiIO&      io = ImGui::GetIO();
    const std::optional<render::PickHit> hit =
        ui::pick_hit(*s.renderer, v.camera, io.MousePos.x - image_origin.x, io.MousePos.y - image_origin.y,
                     v.texture_width, v.texture_height,
                     [&s](ActorId id) { return pick_blocked(s, id) || gizmo_pick_skipped(id); });
    if ((!hit || hit->layer == render::LiveScene::kNone) && select_backdrop_under(s, image_origin, hit)) return;
    if (!hit) {
        s.controller.clear_selection();
        return;
    }
    if (hit->layer != render::LiveScene::kNone) {
        log(s, LogLevel::Info, layer_hit_text(s, *hit));
        return;
    }
    if (const std::optional<ui::SceneObjectRef> part = ui::part_of_placement(s.renderer->live_scene().scene(), hit->placement)) {
        s.controller.select_scene_object(part);
    } else {
        s.controller.select(std::span<const ActorId>(&hit->actor, 1), ui::SelectMode::Replace);
    }
}

void open_screen_page(Shell& s, ActorId clicked) {
    if (const auto target = screen_target(s, clicked)) screens_page_open(s, target->canvas, target->actor, target->row);
}

// The first click on a screen picks it, and its handles can come up under the mouse. They take the second press, which
// moves nothing, so its release opens the screen.
void open_screen_under_gizmo(Shell& s, ImVec2 image_origin) {
    const ImGuiIO& io = ImGui::GetIO();
    if (!gizmo_hot() || !ImGui::IsWindowHovered() || ImGui::IsAnyItemHovered() || io.KeyCtrl || io.KeyShift || io.KeyAlt) return;
    if (!ImGui::IsMouseReleased(ImGuiMouseButton_Left) || io.MouseClickedLastCount[ImGuiMouseButton_Left] != 2
        || io.MouseDragMaxDistanceSqr[ImGuiMouseButton_Left] >= kClickSlopPixels * kClickSlopPixels) return;
    const std::optional<ClickHit> click = click_hit(s, io.MousePos.x - image_origin.x, io.MousePos.y - image_origin.y);
    if (click && click->on_screen && s.controller.selection().contains(click->at.actor)) open_screen_page(s, click->at.actor);
}

void pick_at_mouse(Shell& s, ImVec2 image_origin) {
    const ImGuiIO&                 io = ImGui::GetIO();
    const std::optional<ClickHit>  click = click_hit(s, io.MousePos.x - image_origin.x, io.MousePos.y - image_origin.y);
    std::optional<render::PickHit> hit;
    if (click) hit = click->at;
    const ui::SelectMode mode = ui::click_select_mode(io.KeyCtrl, io.KeyShift);
    if (hit && hit->layer != render::LiveScene::kNone) {
        log(s, LogLevel::Info, layer_hit_text(s, *hit));   // a layer is never selected, so no gizmo or edit reaches it
        return;
    }
    // With backdrop pieces held, Ctrl and Shift extend that set instead of the actor selection.
    if ((mode == ui::SelectMode::Replace || !s.controller.selection().backdrop().empty())
        && select_backdrop_under(s, image_origin, hit, mode)) return;
    // A tube placed as one is picked as one; the Scene list picks its single pieces.
    if (const std::vector<ActorId> tube = hit ? ui::tubes::placed_tube(s.controller.document(), hit->actor) : std::vector<ActorId>{}; !tube.empty())
        s.controller.select(tube, mode);
    else if (hit) s.controller.select(std::span<const ActorId>(&hit->actor, 1), mode);
    else if (mode == ui::SelectMode::Replace) s.controller.clear_selection();
    if (click && click->on_screen && new_layout() && mode == ui::SelectMode::Replace && io.MouseClickedLastCount[ImGuiMouseButton_Left] == 2)
        open_screen_page(s, hit->actor);
}

// A volume's badge takes the click unless a mesh lies nearer along the ray: volumes are big translucent boxes whose
// centres often sit behind or inside solid objects.
bool pick_volume_badge(Shell& s, ImVec2 image_origin) {
    if (volsel_mutant() == VolselMutant::NoBadgePick) return false;
    const ViewportView& v = s.viewport;
    const ImGuiIO&      io = ImGui::GetIO();
    const ImVec2        mouse(io.MousePos.x - image_origin.x, io.MousePos.y - image_origin.y);
    std::optional<VolumeBadgeHit> badge = volumetric_badge_at(mouse);
    if (!badge) return false;
    if (volsel_mutant() != VolselMutant::BadgeOverGeometry) {
        const std::optional<render::PickHit> hit =
            ui::pick_hit(*s.renderer, v.camera, mouse.x, mouse.y, v.texture_width, v.texture_height,
                         [&s](ActorId id) { return pick_blocked(s, id) || gizmo_pick_skipped(id); });
        if (hit) {
            const render::Ray ray = render::ray_through_pixel(v.camera, mouse.x, mouse.y, v.texture_width, v.texture_height);
            const auto along = [&ray](Vec3 p) {
                return render::vec3_dot(render::vec3_sub(p, ray.origin), ray.dir) / render::vec3_dot(ray.dir, ray.dir);
            };
            // Of stacked badges, the nearest one to the cursor whose volume centre the mesh does not hide.
            const f32 mesh = along(hit->point);
            badge = volumetric_badge_at(mouse, [&](Vec3 centre) { return along(centre) <= mesh; });
            if (!badge) return false;
        }
    }
    select_volumetric_light(s, badge->row);
    return true;
}

// The actors at least ui::kBoxCoverage inside [lo, hi] (image pixels) and the lights whose icon centre it holds, as drawn:
// hidden and locked actors, marker cubes with the markers layer off, and light icons not drawn stay out.
void select_in_box(Shell& s, ImVec2 lo, ImVec2 hi) {
    if (select_collision_in_box(s, lo, hi)) return;   // with Collision on, a box over a slab takes the slab
    const ViewportView& v = s.viewport;
    if (!s.renderer || v.texture_width == 0 || v.texture_height == 0) return;
    const f32  width = static_cast<f32>(v.texture_width);
    const f32  height = static_cast<f32>(v.texture_height);
    const bool markers = !in_game_view(s) && (viewport_layers(s) & render::kViewMarkers) != 0;

    const render::LiveScene&         live = s.renderer->live_scene();
    const render::SceneData&         scene = live.scene();
    std::vector<std::optional<Aabb>> actor_bounds(scene.actor_ids.size());
    for (u32 placement = 0; placement < scene.placement_actor.size(); ++placement) {
        const u32 actor = scene.placement_actor[placement];
        if (actor == render::SceneData::kNoActor || actor >= actor_bounds.size() || actor >= live.document_actors()) continue;
        if (!markers && live.is_marker(placement)) continue;
        const Aabb           b = live.world_bounds(placement);
        std::optional<Aabb>& box = actor_bounds[actor];
        if (!box) {
            box = b;
            continue;
        }
        box->lo = {std::min(box->lo.x, b.lo.x), std::min(box->lo.y, b.lo.y), std::min(box->lo.z, b.lo.z)};
        box->hi = {std::max(box->hi.x, b.hi.x), std::max(box->hi.y, b.hi.y), std::max(box->hi.z, b.hi.z)};
    }

    std::vector<ActorId>                       actor_ids;
    std::vector<std::optional<ui::ScreenRect>> rects;
    for (size_t actor = 0; actor < actor_bounds.size(); ++actor) {
        if (!actor_bounds[actor]) continue;
        const ActorId id = scene.actor_ids[actor];
        if (pick_blocked(s, id) || gizmo_pick_skipped(id)) continue;
        actor_ids.push_back(id);
        rects.push_back(ui::projected_rect(v.camera, *actor_bounds[actor], width, height));
    }
    // Lights are not actors and own no placement, so they go in by the icon the viewport drew for them, as a spawn's
    // icon does: taken when the box holds the icon's centre.
    std::vector<LightId> lights;
    for (const auto& [light, at] : drawn_light_icons()) {
        if (at.x >= lo.x && at.x <= hi.x && at.y >= lo.y && at.y <= hi.y) lights.push_back(light);
    }
    // A light attached to a hidden or locked actor stays out, as that actor does; so does a bake helper, which has no icon.
    std::unordered_map<LightId, std::optional<ActorId>> owner_of;
    const ui::BakeHelpers helpers(s.session().derived_light_tags());
    for (const model::SceneLight& light : s.session().document().lights) {
        if (!helpers.contains(light) || s.controller.selection().contains_light(light.id)) owner_of.emplace(light.id, light.attached_to);
    }
    const auto light_blocked = [&](LightId id) {
        const auto found = owner_of.find(id);
        return found == owner_of.end() || is_hidden(s, id) || is_locked(s, id) || (found->second && pick_blocked(s, *found->second));
    };

    std::erase_if(lights, light_blocked);
    std::vector<ActorId> actors;
    for (const u32 i : ui::rects_in_box(rects, {lo.x, lo.y, hi.x, hi.y})) actors.push_back(actor_ids[i]);
    if (markers) {
        for (const ActorId id : gizmo_part_actors_in_box(s, lo, hi)) {
            if (std::find(actors.begin(), actors.end(), id) == actors.end()) actors.push_back(id);
        }
        for (const LightId id : gizmo_lights_in_box(s, lo, hi)) {
            if (!light_blocked(id) && std::find(lights.begin(), lights.end(), id) == lights.end()) lights.push_back(id);
        }
    }
    const ImGuiIO&       io = ImGui::GetIO();
    const ui::SelectMode mode = io.KeyCtrl    ? ui::SelectMode::Remove
                                : io.KeyShift ? ui::SelectMode::Add
                                              : ui::SelectMode::Replace;
    if (actors.empty() && lights.empty()) {
        // A probe selects as one scene object, so a box over probes alone takes the lowest covered row.
        const std::vector<u32> probes = probes_in_drag_box(lo, hi);
        if (!probes.empty() && mode != ui::SelectMode::Remove) {
            const u32 row = probes.front();
            s.controller.select_scene_object(ui::SceneObjectRef{ui::SceneObjectRef::Type::ReflectionProbe, row, row});
            return;
        }
        if (const std::optional<u32> volume = volumetric_light_in_box(lo, hi); volume && mode != ui::SelectMode::Remove) {
            select_volumetric_light(s, *volume);
            return;
        }
        // BACKDEL1: a box over no object takes the drawn backdrop pieces it covers as it would an actor.
        if (backdrop_shown(s)) {
            const std::vector<render::LiveScene::BackdropDraw> draws = live.backdrop_draws();
            const std::vector<model::BackdropPiece>            undrawn = persist::undrawn_backdrop(s.controller.document());
            std::vector<std::optional<ui::ScreenRect>>         piece_rects(draws.size());
            for (u32 i = 0; i < draws.size(); ++i) {
                if (std::ranges::binary_search(undrawn, draws[i].piece)) continue;
                if (const std::optional<Aabb> box = live.backdrop_bounds(i)) piece_rects[i] = ui::projected_rect(v.camera, *box, width, height);
            }
            std::vector<ui::BackdropPick> picks;
            for (const u32 i : ui::rects_in_box(piece_rects, {lo.x, lo.y, hi.x, hi.y})) picks.push_back({i, draws[i].piece});
            if (!picks.empty()) {
                s.controller.select_backdrop(picks, mode);
                redraw_viewport(s);
                return;
            }
        }
        if (mode != ui::SelectMode::Replace) return;
    }
    s.controller.select_box(actors, lights, mode);
}

// A left press anywhere in the viewport that drags past the click slop draws a box, over objects too; on release
// it selects what the box covers, Shift adding and Ctrl removing. A press on a gizmo handle stays the gizmo's and
// a press without a drag stays a click pick.
void box_select_viewport(Shell& s, ImVec2 origin, ImVec2 image, bool press) {
    const ImGuiIO& io = ImGui::GetIO();
    if (press && !face_mode(s)) g_box = {true, io.MousePos};
    if (!g_box.armed) return;
    const ImVec2 lo(std::min(g_box.start.x, io.MousePos.x), std::min(g_box.start.y, io.MousePos.y));
    const ImVec2 hi(std::max(g_box.start.x, io.MousePos.x), std::max(g_box.start.y, io.MousePos.y));
    const bool   dragged = io.MouseDragMaxDistanceSqr[ImGuiMouseButton_Left] >= kClickSlopPixels * kClickSlopPixels;
    if (ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
        if (dragged) {
            ImDrawList* draw = ImGui::GetWindowDrawList();
            draw->PushClipRect(origin, ImVec2(origin.x + image.x, origin.y + image.y), true);
            draw->AddRectFilled(lo, hi, (tok::text & 0x00FFFFFF) | 0x20000000);
            draw->AddRect(lo, hi, tok::text, 0.f, 0, px(1));
            draw->PopClipRect();
        }
        return;
    }
    g_box.armed = false;
    if (dragged && ImGui::IsMouseReleased(ImGuiMouseButton_Left)) {
        select_in_box(s, ImVec2(lo.x - origin.x, lo.y - origin.y), ImVec2(hi.x - origin.x, hi.y - origin.y));
    }
}

// Draws the one model whose detail level is being looked at with that level alone. A material edit's path: the renderer
// asks the provider what changed and decodes that model again.
void show_previewed_level(Shell& s) {
    ui::ViewportAssets* assets = viewport_assets();
    if (assets == nullptr || s.renderer == nullptr) return;
    const std::optional<ui::inspect::PreviewedLevel> shown = ui::inspect::previewed_level();
    if (!assets->document_models().preview_level(shown ? shown->model : 0, shown ? std::optional(shown->level) : std::nullopt)) return;
    const model::SceneDelta changed{model::DeltaKind::ResourceChanged, {}, {}, {}};
    s.renderer->apply_deltas(std::span(&changed, 1), s.controller.document());
    redraw_viewport(s);
}

// Component and overlay handles run before the viewport's own click, so a press on a handle never becomes a pick or
// a box select (except over an icon, when the handle's object is not selected). True while a handle owns the left button.
bool viewport_handles(Shell& s, ImVec2 origin, ImVec2 image) {
    const ImGuiIO& io = ImGui::GetIO();
    ViewportView&  v = s.viewport;
    const ImVec2   mouse(io.MousePos.x - origin.x, io.MousePos.y - origin.y);
    const bool     inside = ImGui::IsWindowHovered() && mouse.x >= 0.f && mouse.y >= 0.f && mouse.x < image.x && mouse.y < image.y;
    const bool     pressed = inside && !v.flying && !io.KeyAlt && ImGui::IsMouseClicked(ImGuiMouseButton_Left);
    // The selection's own handles keep the press; any other handle (an unselected card, an always-on overlay point such
    // as a forward spawn landing) yields to a visible icon or badge.
    const bool icon_beats_handle = ui::inspect::unselected_handle_hovered() && !collision_handle_hovered() &&
                                   (gizmo_icon_under(s, origin) || light_icon_under(origin) || probe_icon_under(origin)
                                    || volumetric_badge_at(mouse).has_value());
    const bool handle_wants_press = (ui::inspect::handle_hovered() || collision_handle_hovered()) && !icon_beats_handle;
    const ui::inspect::PressTarget target = ui::inspect::resolve_press(pressed, gizmo_hot(), handle_wants_press);

    ui::inspect::HandleFrame frame;
    if (inside || ui::inspect::handle_active()) {
        const render::Ray ray = render::ray_through_pixel(v.camera, mouse.x, mouse.y, v.texture_width, v.texture_height);
        frame.ray = {ray.origin, render::vec3_normalize(ray.dir)};
    }
    frame.eye = v.camera.eye;
    // Per metre of distance: the handles scale by their distance, so a flat view is exact at the orbit pivot.
    frame.metres_per_pixel = render::metres_per_pixel(v.camera, v.orbit_distance, image.y) / std::max(v.orbit_distance, 0.5f);
    frame.forward = v.camera.forward();
    if (v.camera.projection == render::Projection::Perspective)
        frame.view_angle = std::atan(std::tan(v.camera.fovy * 0.5f) * std::hypot(1.f, image.x / std::max(image.y, 1.f)));
    frame.pressed = target == ui::inspect::PressTarget::Handle;
    frame.down = ImGui::IsMouseDown(ImGuiMouseButton_Left);
    frame.escape = ImGui::IsKeyPressed(ImGuiKey_Escape, false);
    frame.delete_pressed = inside && ui::inspect::handle_hovered() && ImGui::IsKeyPressed(ImGuiKey_Delete, false);
    frame.duplicate_pressed = inside && ui::inspect::handle_hovered() && io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_D, false);
    const bool snapping = s.snap != io.KeyCtrl;   // Ctrl held snaps the other way for this drag
    frame.grid = snapping ? s.snap_move : 0.f;
    frame.angle_deg = snapping ? s.snap_angle : 0.f;
    ui::inspect::begin_handle_frame(frame);
    ui::inspect::run_handles(s.controller, s.show_volumes);
    draw_handles(s, origin, image);
    const bool slab_owns = run_collision_handles(s, origin, image, inside, target == ui::inspect::PressTarget::Handle);
    return frame.pressed || ui::inspect::handle_active() || slab_owns;
}

// Pick mode (Scope::pick_actor): a click picks the actor under the mouse for the asking card, Esc cancels.
void pick_mode_viewport(Shell& s, ImVec2 origin, bool clicked) {
    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        ui::inspect::cancel_pick();
        return;
    }
    if (!clicked) return;
    const ViewportView& v = s.viewport;
    const ImGuiIO&      io = ImGui::GetIO();
    const std::optional<ActorId> hit =
        ui::pick_actor(*s.renderer, v.camera, io.MousePos.x - origin.x, io.MousePos.y - origin.y, v.texture_width,
                       v.texture_height, [&s](ActorId id) { return pick_blocked(s, id) || gizmo_pick_skipped(id); });
    if (hit) ui::inspect::deliver_pick(*hit);
}

void overlay_chip(ImDrawList* draw, ImVec2 at, const char* text, ImU32 colour) {
    const ImVec2 pad(px(8), px(4));
    const ImVec2 size = ImGui::CalcTextSize(text);
    draw->AddRectFilled(at, ImVec2(at.x + size.x + pad.x * 2, at.y + size.y + pad.y * 2),
                        (tok::bg_base & 0x00FFFFFF) | 0xC0000000, px(4));
    kit::AddText(draw, ImVec2(at.x + pad.x, at.y + pad.y), colour, kit::gated_text(text));
}

// "3 hidden · Show all": hidden objects are never out of sight without a way back.
void draw_hidden_chip(Shell& s, ImVec2 at, u32 hidden) {
    char text[64];
    std::snprintf(text, sizeof text, "%s  %u hidden · Show all", ICON_LC_EYE_OFF, hidden);
    const ImVec2 pad(px(8), px(4));
    const ImVec2 text_size = ImGui::CalcTextSize(text);
    const ImVec2 box(text_size.x + pad.x * 2, text_size.y + pad.y * 2);
    overlay_chip(ImGui::GetWindowDrawList(), at, text, tok::text);
    const ImVec2 restore = ImGui::GetCursorScreenPos();
    ImGui::SetCursorScreenPos(at);
    if (ImGui::InvisibleButton("Show all", box)) show_all(s);
    item_tooltip("menu.view.show_all");
    ImGui::SetCursorScreenPos(restore);
}

// Centred under the empty hint: the three ways in.
// An object picker's viewport side (object_ref.hpp): the hovered entry is outlined and framed while its list is
// open, and the camera returns when the list closes; Show or a choice frames the object for good and flashes it.
struct ObjectFocusView {
    std::optional<ActorId>                    previewing;
    std::optional<decltype(ViewportView::camera)> camera_before;
    f32                                       orbit_before{};
    std::optional<ActorId>                    flashing;
    double                                    flash_until{};
};
ObjectFocusView g_object_focus;

void frame_box(ViewportView& v, const Aabb& box) {
    const f32 aspect = v.want_height != 0 ? static_cast<f32>(v.want_width) / static_cast<f32>(v.want_height) : 16.f / 9.f;
    v.camera.frame(box, aspect);
    const Vec3 centre{(box.lo.x + box.hi.x) * 0.5f, (box.lo.y + box.hi.y) * 0.5f, (box.lo.z + box.hi.z) * 0.5f};
    v.orbit_distance = std::max(render::vec3_length(render::vec3_sub(centre, v.camera.eye)), 0.5f);
}

// Its drawn placements and screens, else a 1 m box at its pivot (a point, a script, an empty group).
std::optional<Aabb> object_box(Shell& s, ActorId id) {
    if (std::optional<Aabb> drawn = ui::actor_bounds(s.renderer->live_scene(), id, screen_bounds(s, std::span(&id, 1)))) return drawn;
    const model::Actor* a = model::find_actor(s.controller.document(), id);
    if (a == nullptr) return std::nullopt;
    const Vec3 p = a->transform.pos;
    return Aabb{{p.x - 0.5f, p.y - 0.5f, p.z - 0.5f}, {p.x + 0.5f, p.y + 0.5f, p.z + 0.5f}};
}

void outline_box(ImDrawList* draw, const render::Mat4& view_proj, const Aabb& b, ImVec2 origin, ImVec2 image) {
    std::optional<ImVec2> corner[8];
    for (int i = 0; i < 8; ++i) {
        corner[i] = to_screen(view_proj, {(i & 1) != 0 ? b.hi.x : b.lo.x, (i & 2) != 0 ? b.hi.y : b.lo.y, (i & 4) != 0 ? b.hi.z : b.lo.z},
                              origin, image);
    }
    static constexpr int kEdges[12][2] = {{0, 1}, {2, 3}, {4, 5}, {6, 7}, {0, 2}, {1, 3}, {4, 6}, {5, 7}, {0, 4}, {1, 5}, {2, 6}, {3, 7}};
    for (const auto& e : kEdges) {
        if (corner[e[0]] && corner[e[1]]) draw->AddLine(*corner[e[0]], *corner[e[1]], tok::accent, 2.f);
    }
}

void object_focus_viewport(Shell& s, ImVec2 origin, ImVec2 image, bool drawable) {
    const ui::ObjectFocus focus = ui::take_object_focus();
    ObjectFocusView&      f = g_object_focus;
    ViewportView&         v = s.viewport;
    if (!drawable) return;
    if (focus.shown) {
        if (const std::optional<Aabb> box = object_box(s, *focus.shown)) frame_box(v, *box);
        f.camera_before.reset();
        f.previewing.reset();
        f.flashing = focus.shown;
        f.flash_until = ImGui::GetTime() + 1.5;
    } else if (focus.list_open) {
        if (focus.hovered && focus.hovered != f.previewing) {
            if (!f.camera_before) {
                f.camera_before = v.camera;
                f.orbit_before = v.orbit_distance;
            }
            if (const std::optional<Aabb> box = object_box(s, *focus.hovered)) frame_box(v, *box);
            f.previewing = focus.hovered;
        }
    } else if (f.camera_before) {
        v.camera = *f.camera_before;
        v.orbit_distance = f.orbit_before;
        f.camera_before.reset();
        f.previewing.reset();
    }
    std::optional<ActorId> outlined = focus.hovered;
    if (!outlined && f.flashing && ImGui::GetTime() < f.flash_until) outlined = f.flashing;
    if (!outlined) return;
    if (const std::optional<Aabb> box = object_box(s, *outlined)) {
        outline_box(ImGui::GetWindowDrawList(), v.camera.view_proj(image.x / std::max(image.y, 1.f)), *box, origin, image);
    }
}

// The new layout with no map open: the Maps window is the way in, and this brings it back once it is closed.
void draw_no_map(Shell& s, ImVec2 origin, ImVec2 size) {
    if (window_is_open()) return;
    static constexpr char kNew[] = ICON_LC_FILE_PLUS "  New map";
    static constexpr char kOpen[] = ICON_LC_FOLDER_OPEN "  Open a map";
    const float           w = kit::ButtonWidth(kNew, kit::Kind::Primary) + px(8) + kit::ButtonWidth(kOpen);
    ImGui::SetCursorScreenPos(ImVec2(origin.x + (size.x - w) * 0.5f, origin.y + size.y * 0.5f));
    if (kit::Button(kNew, kit::Kind::Primary)) open_window(s, "maps", "new");
    ImGui::SameLine(0.f, px(8));
    if (kit::Button(kOpen)) open_window(s, "maps", "open");
}

void draw_viewport(Shell& s) {
    ViewportView& v = s.viewport;
    // The View menu, its keys, the settings file and the agent set the field of view; a pose set another way (a
    // selftest's --view-pose) holds until one of them changes it. Picking, gizmos and renders all read v.camera.
    static f32 applied_fov = ui::kViewFovDefaultDeg;
    if (ui::viewport_fov_deg() != applied_fov) {
        applied_fov = ui::viewport_fov_deg();
        v.camera.fovy = applied_fov * (3.14159265f / 180.f);
    }
    if (ImGui::IsWindowHovered() && !ImGui::GetIO().WantTextInput && ImGui::GetIO().KeyCtrl) {
        const f32 nudge = (ImGui::IsKeyPressed(ImGuiKey_RightBracket) ? 5.f : 0.f) - (ImGui::IsKeyPressed(ImGuiKey_LeftBracket) ? 5.f : 0.f);
        if (nudge != 0.f) {
            ui::set_viewport_fov_deg(ui::viewport_fov_deg() + nudge);
            save_settings(s);
        }
    } else if (ImGui::IsWindowHovered() && !ImGui::GetIO().WantTextInput && !ImGui::GetIO().KeyAlt) {
        if (ImGui::IsKeyPressed(ImGuiKey_LeftBracket)) step_snap_grid(s, true);
        if (ImGui::IsKeyPressed(ImGuiKey_RightBracket)) step_snap_grid(s, false);
    }
    take_agent_camera_view(s);
    tick_viewport_bookmarks(s, ImGui::IsWindowFocused() || ImGui::IsWindowHovered());
    tick_player_view(s);
    v.visible = s.session().is_open();
    const ImVec2 size = ImGui::GetContentRegionAvail();
    v.want_width = static_cast<u32>(std::max(size.x, 1.f));
    v.want_height = static_cast<u32>(std::max(size.y, 1.f));

    const ImVec2 origin = ImGui::GetCursorScreenPos();
    if (!v.visible) {
        g_catcher = {};
        ui::take_object_focus();
        ImGui::GetWindowDrawList()->AddRectFilled(origin, ImVec2(origin.x + size.x, origin.y + size.y),
                                                  tok::bg_base);
        if (new_layout()) draw_no_map(s, origin, size);
        else draw_home(s);
        return;
    }
    note_map_seen(s);
    ready_viewport_texture(s);

    const bool   context_click = move_camera(s, size.y);
    v.drawn_camera = v.camera;
    const ImVec2 local = ImGui::GetCursorPos();
    const ImVec2 image(static_cast<float>(v.texture_width), static_cast<float>(v.texture_height));
    // Read before the drop: placing one ends the wait for a click.
    const bool placing = new_layout() && library_placing();
    if (v.texture != ImTextureID{}) {
        ImGui::Image(v.texture, image);
        if (s.renderer && new_layout()) {
            accept_library_drop(s);
        } else if (s.renderer) {
            accept_content_drop(s, origin);
            accept_asset_drop(s, origin);
            if (!menus6_mutant("drop-target-off") && ImGui::BeginDragDropTarget()) {
                const ImVec2 mouse = ImGui::GetIO().MousePos;
                accept_material_drop_target(s, ImVec2(mouse.x - origin.x, mouse.y - origin.y));
                ImGui::EndDragDropTarget();
            }
        }
    }
    const bool drawable = s.renderer && v.texture != ImTextureID{};
    if (drawable) show_previewed_level(s);
    if (drawable) draw_light_icons(s, origin, image);
    if (drawable) draw_probe_icons(s, origin, image);
    if (drawable) draw_volumetric_wires(s, origin, image);
    if (drawable) draw_props_being_read(s, origin);
    if (drawable && !in_game_view(s)) draw_screen_outlines(s, origin, image);   // under the icons' names
    if (drawable) draw_gizmo_icons(s, origin, image);
    if (drawable && !in_game_view(s)) draw_collision_overlay(s, origin, image);
    if (drawable && !in_game_view(s)) draw_gizmo(s, origin, image);
    object_focus_viewport(s, origin, image, drawable);
    const bool handles_took_press = drawable && !in_game_view(s) && !face_mode(s) && viewport_handles(s, origin, image);
    ViewportClicks clicks = viewport_input(v, local, size, handles_took_press);
    // The press places a Library item; its release, a later frame, must not pick what lies there.
    static bool press_placed = false;
    if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) press_placed = placing;
    // A job in Details keeps the selection as it is; cutting faces and the viewport's tools need its clicks.
    const bool job_keeps_selection = details_taken() && !face_mode(s) && !viewport_tool_active(s);
    const bool picks_nothing = placing || press_placed || (new_layout() && (dialog_is_open() || job_keeps_selection));
    if (picks_nothing) clicks = {};
    const bool picking = drawable && ui::inspect::picking();
    if (picking) pick_mode_viewport(s, origin, clicks.pick);
    face_mode_viewport(s, origin, image, drawable && !picking && clicks.pick);
    measure_viewport(s, origin, drawable && !in_game_view(s), !picking && !face_mode(s) && clicks.pick);
    const bool tool_active = drawable && !in_game_view(s) && viewport_tool_active(s);
    if (tool_active) run_viewport_tools(s, origin, image, !picking && !face_mode(s) && clicks.press, !picking && !face_mode(s) && clicks.pick);
    if (drawable && !picking && clicks.pick && !face_mode(s) && !measure_mode() && !tool_active && !pick_gizmo_icon(s, origin) && !pick_light_icon(s, origin) && !pick_probe_icon(s, origin) && !pick_volume_badge(s, origin) && !pick_collision_slab(s, origin)) pick_at_mouse(s, origin);
    if (drawable && !picking && !face_mode(s) && !in_game_view(s) && alt_click_in_image(s.viewport, origin)) pick_part_at_mouse(s, origin);
    const bool plain_view = drawable && !picking && !measure_mode() && !tool_active;
    if (new_layout() && plain_view && !picks_nothing && !in_game_view(s) && !face_mode(s)) open_screen_under_gizmo(s, origin);
    const bool alt_press = !picks_nothing && g_catcher.active && ImGui::GetIO().KeyAlt && ImGui::IsMouseClicked(ImGuiMouseButton_Left) && !handles_took_press;
    const bool dragging = new_layout() && plain_view && !in_game_view(s) && !face_mode(s)
                          && run_selection_drag(s, origin, image, clicks.press || alt_press);
    box_select_viewport(s, origin, image, plain_view && !dragging && clicks.press);
    if (context_click || std::exchange(g_context_requested, false)) {
        std::optional<Vec3>           surface;
        std::optional<ui::SurfaceHit> hit;
        if (drawable) {
            select_for_context_menu(s, origin);
            const ImVec2 mouse = ImGui::GetIO().MousePos;
            surface = viewport_surface_at(s, ImVec2(mouse.x - origin.x, mouse.y - origin.y));
            hit = viewport_hit_at(s, ImVec2(mouse.x - origin.x, mouse.y - origin.y));
        }
        open_viewport_context_menu(surface, hit);
    }
    draw_viewport_context_menu(s);
    draw_material_drop_popup(s);
    draw_gizmo_popups(s);
    if (new_layout()) {
        draw_view_menus(s, origin, ImVec2(origin.x + size.x, origin.y + size.y));
        return;
    }

    ImDrawList* draw = ImGui::GetWindowDrawList();
    char        top[224];
    if (view_axis(s) != ViewAxis::Perspective) {
        // The game's shaders read depth and rays as a perspective camera's, so a flat view draws neither.
        std::snprintf(top, sizeof top, "%s  %s    %s %s view, %.1f m tall, no light shafts or volume depth fades (Numpad 5: perspective)",
                      ICON_LC_MAP, level_title(s).c_str(),
                      ICON_LC_AXIS_3D, view_axis_name(view_axis(s)), v.camera.ortho_height);
    } else {
        std::snprintf(top, sizeof top, "%s  %s    %s %.1f m/s  %.0f deg", ICON_LC_MAP, level_title(s).c_str(),
                      ICON_LC_CAMERA, v.camera.speed, v.camera.fovy * (180.f / 3.14159265f));
    }
    overlay_chip(draw, ImVec2(origin.x + px(10), origin.y + px(10)), top, tok::text);
    draw_bake_badges(s, ImVec2(origin.x + px(10), origin.y + px(10) + ImGui::GetFontSize() + px(8) + px(6)),
                     size.x * 0.6f);
    if (ui::vis_preview_settings().display != ui::VisPreviewDisplay::Off) {
        const std::string preview = ICON_LC_SCAN_EYE "  " + ui::vis_preview_hud_text(ui::viewport_vis_preview());
        overlay_chip(draw, ImVec2(origin.x + size.x * 0.5f, origin.y + px(10)), preview.c_str(), tok::text);
    }
    const f32 chip_row = ImGui::GetFontSize() + px(14);
    if (drawable && ui_mode(s) == UiMode::Gamemode) draw_spawn_chip(s, ImVec2(origin.x + px(10), origin.y + px(10) + chip_row * 2.f));
    if (const u32 hidden = hidden_count(s); hidden != 0) draw_hidden_chip(s, ImVec2(origin.x + px(10), origin.y + px(10) + chip_row * 3.f), hidden);
    const ImRect image_rect(origin, ImVec2(origin.x + size.x, origin.y + size.y));
    draw_viewport_add_button(s, image_rect);
    if (!new_frame()) {   // beside the Add button, centred on it
        const ImVec2 add_min = ImGui::GetItemRectMin(), add_max = ImGui::GetItemRectMax();
        kit::PushFont(kit::Font::Status);
        const char* hint = ui_text("viewport.controls_hint");
        const float chip_h = ImGui::GetFontSize() + px(8);
        overlay_chip(draw, ImVec2(add_max.x + px(10), (add_min.y + add_max.y - chip_h) * 0.5f), hint, tok::text_dim);
        kit::PopFont();
    }
    draw_camera_hint(s, image_rect);
}

}  // namespace

void draw_map_view(Shell& s) { draw_viewport(s); }

void frame_selection(Shell& s) {
    if (!s.renderer || !s.session().is_open()) return;
    const ui::Selection& selected = s.controller.selection();
    std::optional<Aabb> box = ui::selection_bounds(s.renderer->live_scene(), selected, screen_bounds(s, selected.actors()));
    if (const std::optional<Aabb> lights = s.controller.selected_light_bounds()) {   // UI_GIZMOS G4: a light's range
        box = box ? Aabb{{std::min(box->lo.x, lights->lo.x), std::min(box->lo.y, lights->lo.y), std::min(box->lo.z, lights->lo.z)},
                         {std::max(box->hi.x, lights->hi.x), std::max(box->hi.y, lights->hi.y), std::max(box->hi.z, lights->hi.z)}}
                  : lights;
    }
    const std::optional<ui::SceneObjectRef> object = s.controller.scene_object();
    const ui::GizmoModel* gizmos = gizmo_model();
    if (!box && object && object->type == ui::SceneObjectRef::Type::ShapeGroup && gizmos && object->index < gizmos->shape_groups().size()) {
        const Vec3 c = gizmos->shape_groups()[object->index].centre;   // GIZMO_W2's cut: F frames the group, not the level
        box = Aabb{{c.x - 2.f, c.y - 2.f, c.z - 2.f}, {c.x + 2.f, c.y + 2.f, c.z + 2.f}};
    }
    if (!box) box = selected_volumetric_light_bounds(s);
    const ViewAxis axis = view_axis(s);
    if (!box) {
        frame_level(s);
        reframe_view_axis(s, axis);
        return;
    }
    ViewportView& v = s.viewport;
    const f32     aspect = v.want_height != 0 ? static_cast<f32>(v.want_width) / static_cast<f32>(v.want_height)
                                              : 16.f / 9.f;
    v.camera.frame(*box, aspect);
    const Vec3 centre{(box->lo.x + box->hi.x) * 0.5f, (box->lo.y + box->hi.y) * 0.5f, (box->lo.z + box->hi.z) * 0.5f};
    v.orbit_distance = std::max(render::vec3_length(render::vec3_sub(centre, v.camera.eye)), 0.5f);
    reframe_view_axis(s, axis);
}

namespace {

const PanelRegistration kViewportPanel{{
    .id = "Viewport",
    .title = "Viewport",
    .icon = ICON_LC_BOX,
    .slot = DockSlot::Centre,
    .order = 0,
    .body = draw_viewport,
    .flags = ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse,
    .edge_to_edge = true,
}};

}  // namespace
}  // namespace echo::shell
