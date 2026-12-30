#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <numbers>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <echo/codecs/emitters.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/codecs/static_instance_resource.hpp>
#include <echo/codecs/visibility_resource.hpp>
#include <echo/renderer/camera.hpp>
#include <echo/renderer/face_pick.hpp>
#include <echo/renderer/live_scene.hpp>
#include <echo/persistence/backdrop_edits.hpp>
#include <echo/spec-registry/registry.hpp>
#include <echo/foundation/hex_key.hpp>
#include <echo/foundation/id_name.hpp>
#include <ui/inspect.hpp>
#include <ui/inspect_setup.hpp>
#include <ui/map_builder.hpp>

#include <echo/codecs/box_cut.hpp>
#include <echo/codecs/mesh_resource.hpp>
#include <echo/persistence/minted_name.hpp>

#include "material_surface.hpp"
#include "gizmo_overlay.hpp"
#include "lights_selftest.hpp"
#include "panels.hpp"
#include "play_panel.hpp"
#include "viewport_tools.hpp"
#include <ui/shell_layout.hpp>
#include <ui/object_names.hpp>
#include "tool_dock.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"

namespace echo::shell {
namespace {

constexpr u32 kNone = render::ModelFaces::kNone;

// Screen centres of the Faces panel's controls as last drawn, for the selftest's clicks.
struct PanelSpots {
    std::optional<ImVec2> split, remove, every_copy, cut, match, show_box, box_cut;
};

struct FaceTool {
    bool                                      active{};
    ActorId                                   actor{};
    u32                                       placement{kNone};
    std::shared_ptr<const render::ModelFaces> faces;
    std::vector<u32>                          selected;   // sorted model triangles
    u32                                       selected_faces{};
    u32                                       anchor{kNone};   // the last clicked triangle: Grow measures from its plane
    std::vector<u32>                          hovered;    // sorted
    std::vector<u8>                           in_hovered;
    std::string                               refusal;
    bool                                      overlay_dirty{};
    bool                                      dimmed{};

    bool        every_copy{};
    bool        deleting{};
    bool        cut_collision{true};
    float       cut_depth{};   // 0: auto, the prop's own thickness at the face
    std::string split_note;   // the last split's outcome, or why it was refused

    bool cut_box_on{};
    Obb  cut_box{{0, 0, 0}, {}, {0.25f, 0.25f, 0.25f}};   // in the prop's model space
    Vec3 cut_turn{};                                     // degrees about x, y, z
    bool cut_caps{true};
    bool slice{};                  // Slice (SLICE): the cut box's middle plane cuts, normal along its z
    bool slice_keep_front{true};   // keep the half the normal points into
    bool slice_keep_both{};        // the other half becomes a new prop

    // Cached answers, re-asked after a delta that can change them (a drag's transform deltas cannot).
    const ui::EditorController* subscribed{};
    bool                        stale{true};
    ActorId                     copies_actor{};
    u32                         copies{};
    ActorId                     shape_actor{};
    std::optional<bool>         shape;

    ImVec2     image_origin{}, image_size{};
    PanelSpots spots;

    u64                              materials_revision{~u64{0}};
    std::vector<ui::MaterialSummary> materials;   // the library, for "Material for these faces"
    std::optional<ResourceId>        face_material;
    std::string                      material_note;
};

FaceTool g_tool;

void clear_hover() {
    for (u32 t : g_tool.hovered) g_tool.in_hovered[t] = 0;
    if (!g_tool.hovered.empty()) g_tool.overlay_dirty = true;
    g_tool.hovered.clear();
}

void set_selected(std::vector<u32> triangles) {
    g_tool.selected = std::move(triangles);
    g_tool.selected_faces = g_tool.faces ? g_tool.faces->count_faces(g_tool.selected) : 0;
    g_tool.overlay_dirty = true;
}

void drop_target() {
    g_tool.actor = ActorId{};
    g_tool.placement = kNone;
    g_tool.faces.reset();
    g_tool.selected.clear();
    g_tool.selected_faces = 0;
    g_tool.anchor = kNone;
    g_tool.hovered.clear();
    g_tool.in_hovered.clear();
    g_tool.overlay_dirty = true;
}

void push_overlay(Shell& s) {
    if (!s.renderer) return;
    const bool dim = g_tool.active && g_tool.faces != nullptr;
    if (dim != g_tool.dimmed) {
        s.renderer->set_dim_unselected(dim);
        g_tool.dimmed = dim;
        redraw_viewport(s);
    }
    if (!g_tool.overlay_dirty) return;
    render::FaceOverlay overlay;
    if (g_tool.active && g_tool.faces) {
        overlay.placement = g_tool.placement;
        overlay.selected = g_tool.selected;
        overlay.hovered = g_tool.hovered;
    }
    s.renderer->set_face_overlay(std::move(overlay));
    g_tool.overlay_dirty = false;
    redraw_viewport(s);
}

void watch_document(Shell& s) {
    if (g_tool.subscribed == &s.controller) return;
    g_tool.subscribed = &s.controller;
    s.controller.subscribe([](std::span<const ui::SceneDelta> deltas) {
        for (const ui::SceneDelta& d : deltas) {
            if (d.kind != ui::DeltaKind::TransformChanged && d.kind != ui::DeltaKind::LightChanged) g_tool.stale = true;
        }
    });
}

void refresh_cache(Shell& s, ActorId shape_actor) {
    if (!g_tool.stale && g_tool.copies_actor == g_tool.actor && g_tool.shape_actor == shape_actor) return;
    g_tool.stale = false;
    g_tool.copies_actor = g_tool.actor;
    g_tool.copies = g_tool.actor != ActorId{} ? s.controller.split_copies(g_tool.actor) : 0;
    g_tool.shape_actor = shape_actor;
    g_tool.shape = shape_actor != ActorId{} ? s.controller.collision_shape(shape_actor) : std::nullopt;
}

// Why a placement cannot be face-edited, or empty when it can.
std::string refusal_of(const render::LiveScene& live, u32 placement) {
    if (live.layer_of(placement) != render::LiveScene::kNone) return "This is in another level, read-only.";
    if (!live.model_faces(placement)) return "Markers and the level backdrop have no faces to pick.";
    for (const render::MeshBatch& batch : live.group_batches(placement)) {
        if (batch.skinned) return "Skinned props can't be split.";
        if (batch.mesh_row == render::MeshBatch::kNoMeshRow) return "This prop's mesh has no model rows to split.";
    }
    return {};
}

// The target is still the placement it was picked as, with the same model geometry.
bool target_holds(const render::LiveScene& live) {
    if (g_tool.placement == kNone) return false;
    const render::SceneData& scene = live.scene();
    if (g_tool.placement >= scene.instances.size()) return false;
    const u32 actor = scene.placement_actor[g_tool.placement];
    if (actor >= scene.actor_ids.size() || scene.actor_ids[actor] != g_tool.actor) return false;
    return live.model_faces(g_tool.placement) == g_tool.faces;
}

bool take_target(Shell& s, const render::PickHit& hit) {
    const render::LiveScene& live = s.renderer->live_scene();
    g_tool.refusal = refusal_of(live, hit.placement);
    if (!g_tool.refusal.empty()) return false;
    drop_target();
    g_tool.actor = hit.actor;
    g_tool.placement = hit.placement;
    g_tool.faces = live.model_faces(hit.placement);
    g_tool.in_hovered.assign(g_tool.faces->triangle_count(), 0);
    g_tool.every_copy = false;
    s.controller.select(std::span<const ActorId>(&hit.actor, 1), ui::SelectMode::Replace);
    return true;
}

void click_face(u32 triangle, bool add, bool remove) {
    const std::vector<u32> face = g_tool.faces->face_at(triangle);
    std::vector<u32>       next;
    if (remove) {
        std::set_difference(g_tool.selected.begin(), g_tool.selected.end(), face.begin(), face.end(), std::back_inserter(next));
    } else if (add) {
        std::set_union(g_tool.selected.begin(), g_tool.selected.end(), face.begin(), face.end(), std::back_inserter(next));
        g_tool.anchor = triangle;
    } else {
        next = face;
        g_tool.anchor = triangle;
    }
    set_selected(std::move(next));
}

void click(Shell& s, const render::Ray& ray) {
    const ImGuiIO& io = ImGui::GetIO();
    const bool     add = io.KeyShift;
    const bool     remove = io.KeyCtrl;
    const render::LiveScene& live = s.renderer->live_scene();
    if (g_tool.faces) {
        if (const auto hit = live.pick_face(ray, g_tool.placement)) {
            click_face(hit->triangle, add, remove);
            return;
        }
    }
    if (add || remove) return;
    std::optional<render::PickHit> hit = s.renderer->pick(ray);
    if (hit && pick_blocked(s, hit->actor)) hit.reset();
    if (!hit) {
        if (g_tool.faces) set_selected({});
        return;
    }
    if (!take_target(s, *hit)) return;
    if (const auto face = live.pick_face(ray, g_tool.placement)) click_face(face->triangle, false, false);
}

void hover(const render::LiveScene& live, const render::Ray& ray) {
    const std::optional<render::LiveScene::FaceHit> hit = live.pick_face(ray, g_tool.placement);
    if (!hit) {
        clear_hover();
        return;
    }
    if (g_tool.in_hovered[hit->triangle] != 0) return;
    clear_hover();
    g_tool.hovered = g_tool.faces->face_at(hit->triangle);
    for (u32 t : g_tool.hovered) g_tool.in_hovered[t] = 1;
    g_tool.overlay_dirty = true;
}

void report(Shell& s, const Status& status) {
    g_tool.split_note.clear();
    for (const Diagnostic& d : status.diagnostics()) {
        log(s, log_level(d), d.message);
        if (!g_tool.split_note.empty()) g_tool.split_note += ' ';
        g_tool.split_note += d.message;
    }
}

void start_split(Shell& s, bool deleting) {
    ui::SplitRequest request{.actor = g_tool.actor, .faces = {}, .every_copy = g_tool.every_copy && g_tool.copies > 1, .delete_faces = deleting,
                             .cut_collision = g_tool.cut_collision, .cut_depth = g_tool.cut_depth};
    request.faces.reserve(g_tool.selected.size());
    for (u32 t : g_tool.selected) {
        const render::RowTriangle row = g_tool.faces->row_triangle(t);
        request.faces.push_back({row.mesh_row, row.triangle});
    }
    g_tool.deleting = deleting;
    const Status started = s.controller.start_split(std::move(request));
    if (started.ok()) {
        g_tool.split_note.clear();
    } else {
        report(s, started);
    }
}

// The job's result goes in on the frame it is ready; the target's model was just re-made, so it is picked again.
void finish_split(Shell& s) {
    report(s, s.controller.apply_split());
    drop_target();
}

std::string prop_label(Shell& s, ActorId id) {
    const model::Document& doc = s.controller.document();
    const model::Actor*    a = model::find_actor(doc, id);
    if (a == nullptr) return "(missing object)";
    const auto index = static_cast<std::size_t>(a - doc.actors.data());
    if (index < s.outline.size()) return s.outline[static_cast<u32>(index)].label;
    return ui::shown_object_name(*a);
}

void dim_text(const char* text) {
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(tok::text_dim));
    kit::TextWrapped(kit::format("%s", text));
    ImGui::PopStyleColor();
}

// Where a click lands on the last item, when it is not scrolled out of view.
std::optional<ImVec2> item_centre() {
    if (!ImGui::IsItemVisible()) return std::nullopt;
    const ImVec2 lo = ImGui::GetItemRectMin(), hi = ImGui::GetItemRectMax();
    return ImVec2((lo.x + hi.x) * 0.5f, (lo.y + hi.y) * 0.5f);
}

void note_status(const Status& status) {
    g_tool.material_note.clear();
    for (const Diagnostic& d : status.diagnostics()) g_tool.material_note += (g_tool.material_note.empty() ? "" : " ") + d.message;
}

// The selection as the imported model's own triangles: it draws one mesh row, so a row triangle is a body triangle.
std::optional<std::vector<u32>> import_row_triangles() {
    std::vector<u32> out;
    out.reserve(g_tool.selected.size());
    std::optional<u32> mesh_row;
    for (u32 t : g_tool.selected) {
        const render::RowTriangle row = g_tool.faces->row_triangle(t);
        if (mesh_row && *mesh_row != row.mesh_row) return std::nullopt;
        mesh_row = row.mesh_row;
        out.push_back(row.triangle);
    }
    return out;
}

void import_faces_action(Shell& s, ResourceId mesh, bool back_faces) {
    const std::optional<std::vector<u32>> rows = import_row_triangles();
    if (!rows) {
        g_tool.material_note = "These faces come from more than one mesh of the model; choose faces of one mesh.";
        return;
    }
    note_status(back_faces ? ui::add_back_row_faces(s.controller, mesh, *rows) : ui::assign_import_row_faces(s.controller, mesh, *rows, *g_tool.face_material));
}

// MATERIALS_DESIGN §5.6: a material on some faces of a stock prop splits them into a piece and assigns the piece's
// slots; on an imported model they become a part of its own mesh. One undo entry each. Both sides is never a material
// setting (F8): the game culls back faces, so an imported model gets reversed copies of the faces instead.
void draw_face_material(Shell& s, bool enabled) {
    if (g_tool.materials_revision != s.doc_revision) {
        g_tool.materials_revision = s.doc_revision;
        g_tool.materials = library_rows(s.controller);
        if (g_tool.face_material && std::ranges::none_of(g_tool.materials, [](const ui::MaterialSummary& m) { return m.id == *g_tool.face_material; })) {
            g_tool.face_material.reset();
        }
    }
    const std::optional<ResourceId> import = ui::import_mesh_of(s.controller, g_tool.actor);
    const auto chosen = std::ranges::find(g_tool.materials, g_tool.face_material, [](const ui::MaterialSummary& m) { return std::optional(m.id); });
    const std::string preview = chosen != g_tool.materials.end() ? display_label(s.controller, *chosen) : std::string("Choose a material");
    ImGui::SetNextItemWidth(px(180.0f));
    if (kit::BeginCombo(kit::label("##face_material"), kit::opt_text(preview.c_str()))) {
        for (const ui::MaterialSummary& m : g_tool.materials) {
            ImGui::PushID(static_cast<int>(m.id));
            if (kit::Selectable(kit::label(display_label(s.controller, m).c_str()), g_tool.face_material == m.id)) g_tool.face_material = m.id;
            ImGui::PopID();
        }
        if (g_tool.materials.empty()) kit::TextDisabled("No project materials yet: make one in Project materials.");
        ImGui::EndCombo();
    }
    ImGui::SameLine();
    kit::BeginDisabled(!enabled || !g_tool.face_material, "why.faces.no_material");
    if (kit::Button("Material for these faces")) {
        if (import) {
            import_faces_action(s, *import, false);
        } else {
            ui::SplitRequest request{.actor = g_tool.actor, .faces = {}, .every_copy = g_tool.every_copy && g_tool.copies > 1, .delete_faces = false,
                                     .cut_collision = false, .cut_depth = 0.0f};
            request.faces.reserve(g_tool.selected.size());
            for (u32 t : g_tool.selected) {
                const render::RowTriangle row = g_tool.faces->row_triangle(t);
                request.faces.push_back({row.mesh_row, row.triangle});
            }
            note_status(ui::assign_stock_faces(s.controller, g_tool.actor, std::move(request), *g_tool.face_material));
        }
    }
    kit::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        kit::SetTooltip(kit::format("%s", import ? "Puts the material on these faces of the model, as one undo step.\n"
                                         "The game draws only the front of every face, so a material can't make faces two-sided."
                                       : "Splits the faces into their own piece and puts the material on it, as one undo step.\n"
                                         "The game draws only the front of every face, so a material can't make faces two-sided."));
    }
    if (import) {
        ImGui::SameLine();
        kit::BeginDisabled(!enabled, "why.faces.not_ready");
        if (kit::Button("Add back faces")) import_faces_action(s, *import, true);
        kit::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            kit::SetTooltip("Adds a reversed copy of each face, so the game draws it from behind too. One undo step.");
        }
    }
    if (!g_tool.material_note.empty()) dim_text(g_tool.material_note.c_str());
}

void draw_split_buttons(Shell& s) {
    const bool any = !g_tool.selected.empty();
    const bool busy = s.controller.split_pending();
    if (g_tool.copies > 1) {
        char label[96];
        std::snprintf(label, sizeof label, "Apply to every copy of this model (%u props)", g_tool.copies);
        kit::BeginDisabled(busy, "why.faces.busy");
        kit::Checkbox(kit::gated_label(label), &g_tool.every_copy);
        g_tool.spots.every_copy = item_centre();
        kit::EndDisabled();
    }
    kit::BeginDisabled(busy, "why.faces.busy");
    kit::Checkbox(kit::label("Also cut collision in front/behind"), &g_tool.cut_collision);
    if (ImGui::IsItemHovered()) {
        kit::SetTooltip("Delete faces also cuts the faces' shape out of nearby collision that no prop owns,\n"
                          "such as the flat layer over a window. Other props' collision is never cut.");
    }
    if (g_tool.cut_collision) {
        ImGui::SetNextItemWidth(px(160.0f));
        kit::DragFloat(kit::label("Cut depth"), &g_tool.cut_depth, 0.005f, 0.0f, 2.0f, kit::opt_text(g_tool.cut_depth > 0.0f ? "%.3f m" : "auto"));
        g_tool.cut_depth = std::max(g_tool.cut_depth, 0.0f);
    }
    kit::EndDisabled();
    kit::BeginDisabled(!any || busy, "why.faces.none_picked");
    if (kit::Button("Split off")) start_split(s, false);
    g_tool.spots.split = item_centre();
    ImGui::SameLine();
    if (kit::Button("Delete faces")) start_split(s, true);
    g_tool.spots.remove = item_centre();
    ImGui::SameLine();
    if (kit::Button("Clear")) set_selected({});
    kit::EndDisabled();
    if (busy) dim_text(g_tool.deleting ? "Deleting the faces..." : "Splitting the faces off...");
    draw_face_material(s, any && !busy);
}

Vec3 to_world(const Trs& pose, Vec3 v) {
    const double x = pose.rot.x, y = pose.rot.y, z = pose.rot.z, w = pose.rot.w;
    const double r[3][3] = {{1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w)},
                            {2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w)},
                            {2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)}};
    const double s[3] = {double(v.x) * pose.scale.x, double(v.y) * pose.scale.y, double(v.z) * pose.scale.z};
    double out[3];
    for (int i = 0; i < 3; ++i) out[i] = r[i][0] * s[0] + r[i][1] * s[1] + r[i][2] * s[2];
    return {static_cast<f32>(out[0] + pose.pos.x), static_cast<f32>(out[1] + pose.pos.y), static_cast<f32>(out[2] + pose.pos.z)};
}

Quat quat_from_degrees(Vec3 turn) {
    const double k = std::numbers::pi / 360.0;
    const double cx = std::cos(turn.x * k), sx = std::sin(turn.x * k), cy = std::cos(turn.y * k), sy = std::sin(turn.y * k);
    const double cz = std::cos(turn.z * k), sz = std::sin(turn.z * k);
    return {static_cast<f32>(sx * cy * cz - cx * sy * sz), static_cast<f32>(cx * sy * cz + sx * cy * sz),
            static_cast<f32>(cx * cy * sz - sx * sy * cz), static_cast<f32>(cx * cy * cz + sx * sy * sz)};
}

// The inverse of quat_from_degrees: x is turned first, then y, then z.
Vec3 degrees_from_quat(const Quat& q) {
    const double x = q.x, y = q.y, z = q.z, w = q.w, k = 180.0 / std::numbers::pi;
    const double sin_y = std::clamp(2 * (w * y - z * x), -1.0, 1.0);
    return {static_cast<f32>(std::atan2(2 * (w * x + y * z), 1 - 2 * (x * x + y * y)) * k), static_cast<f32>(std::asin(sin_y) * k),
            static_cast<f32>(std::atan2(2 * (w * z + x * y), 1 - 2 * (y * y + z * z)) * k)};
}

// The cut box's eight corners in the prop's model space.
std::array<Vec3, 8> box_corners(const Obb& box) {
    std::array<Vec3, 8> out{};
    for (int i = 0; i < 8; ++i) {
        const Vec3 local{(i & 1 ? 1.f : -1.f) * box.half.x, (i & 2 ? 1.f : -1.f) * box.half.y, (i & 4 ? 1.f : -1.f) * box.half.z};
        const Vec3 r = to_world(Trs{box.rot, {}, {1, 1, 1}}, local);
        out[i] = {box.pos.x + r.x, box.pos.y + r.y, box.pos.z + r.z};
    }
    return out;
}

// The rotation whose columns are the orthonormal axes u, v, w.
Quat quat_from_axes(const std::array<double, 3>& u, const std::array<double, 3>& v, const std::array<double, 3>& w) {
    const double m00 = u[0], m11 = v[1], m22 = w[2], trace = m00 + m11 + m22;
    double x, y, z, q;
    if (trace > 0) {
        q = std::sqrt(trace + 1.0) * 2;
        x = (v[2] - w[1]) / q, y = (w[0] - u[2]) / q, z = (u[1] - v[0]) / q, q = 0.25 * q;
    } else if (m00 > m11 && m00 > m22) {
        const double s = std::sqrt(1.0 + m00 - m11 - m22) * 2;
        x = 0.25 * s, y = (v[0] + u[1]) / s, z = (w[0] + u[2]) / s, q = (v[2] - w[1]) / s;
    } else if (m11 > m22) {
        const double s = std::sqrt(1.0 + m11 - m00 - m22) * 2;
        x = (v[0] + u[1]) / s, y = 0.25 * s, z = (w[1] + v[2]) / s, q = (w[0] - u[2]) / s;
    } else {
        const double s = std::sqrt(1.0 + m22 - m00 - m11) * 2;
        x = (w[0] + u[2]) / s, y = (w[1] + v[2]) / s, z = 0.25 * s, q = (u[1] - v[0]) / s;
    }
    return {static_cast<f32>(x), static_cast<f32>(y), static_cast<f32>(z), static_cast<f32>(q)};
}

// The box starts round the selected faces, at least 5 cm deep each way, or at the model's origin. It lies in the
// faces' plane (its z along their area-weighted normal), turned to the edge direction that bounds them tightest, so
// a picked wall's box is square to the wall's sides rather than to the model's axes or a triangle's diagonal.
void fit_box_to_selection() {
    g_tool.cut_turn = {};
    g_tool.cut_box = {{0, 0, 0}, {}, {0.25f, 0.25f, 0.25f}};
    if (!g_tool.faces || g_tool.selected.empty()) return;
    using D3 = std::array<double, 3>;
    const auto sub = [](const D3& a, const D3& b) { return D3{a[0] - b[0], a[1] - b[1], a[2] - b[2]}; };
    const auto dot = [](const D3& a, const D3& b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; };
    const auto cross = [](const D3& a, const D3& b) { return D3{a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]}; };
    const auto unit = [&](const D3& a) {
        const double l = std::sqrt(dot(a, a));
        return l > 0 ? D3{a[0] / l, a[1] / l, a[2] / l} : D3{};
    };
    std::vector<D3> points;
    D3 normal{};
    for (u32 t : g_tool.selected) {
        const std::array<Vec3, 3> c = g_tool.faces->corners(t);
        const D3 a{c[0].x, c[0].y, c[0].z}, b{c[1].x, c[1].y, c[1].z}, d{c[2].x, c[2].y, c[2].z};
        const D3 w = cross(sub(b, a), sub(d, a));
        normal = {normal[0] + w[0], normal[1] + w[1], normal[2] + w[2]};
        points.insert(points.end(), {a, b, d});
    }
    D3 axis_w = unit(normal);
    D3 axis_u{}, axis_v{};
    if (dot(axis_w, axis_w) == 0) {
        axis_u = {1, 0, 0}, axis_v = {0, 1, 0}, axis_w = {0, 0, 1};
    } else {
        // Candidate directions: the selection's edges (a bounded sample of a big one), flattened into the plane.
        const std::size_t step = std::max<std::size_t>(1, points.size() / 96);   // each candidate scans every point
        double best = 1e300;
        for (std::size_t i = 0; i < points.size(); i += step) {
            const D3 edge = sub(points[i % 3 == 2 ? i - 2 : i + 1], points[i]);
            const D3 u = unit(sub(edge, D3{axis_w[0] * dot(edge, axis_w), axis_w[1] * dot(edge, axis_w), axis_w[2] * dot(edge, axis_w)}));
            if (dot(u, u) == 0) continue;
            const D3 v = cross(axis_w, u);
            double lo_u = 1e300, hi_u = -1e300, lo_v = 1e300, hi_v = -1e300;
            for (const D3& p : points) {
                lo_u = std::min(lo_u, dot(p, u)), hi_u = std::max(hi_u, dot(p, u));
                lo_v = std::min(lo_v, dot(p, v)), hi_v = std::max(hi_v, dot(p, v));
            }
            if (const double area = (hi_u - lo_u) * (hi_v - lo_v); area < best - 1e-9) best = area, axis_u = u, axis_v = v;
        }
        if (best == 1e300) axis_u = {1, 0, 0}, axis_v = {0, 1, 0}, axis_w = {0, 0, 1};
    }
    D3 lo{1e300, 1e300, 1e300}, hi{-1e300, -1e300, -1e300};
    for (const D3& p : points) {
        const D3 local{dot(p, axis_u), dot(p, axis_v), dot(p, axis_w)};
        for (int k = 0; k < 3; ++k) lo[k] = std::min(lo[k], local[k]), hi[k] = std::max(hi[k], local[k]);
    }
    const D3 mid{(lo[0] + hi[0]) * 0.5, (lo[1] + hi[1]) * 0.5, (lo[2] + hi[2]) * 0.5};
    g_tool.cut_box.pos = {static_cast<f32>(axis_u[0] * mid[0] + axis_v[0] * mid[1] + axis_w[0] * mid[2]),
                          static_cast<f32>(axis_u[1] * mid[0] + axis_v[1] * mid[1] + axis_w[1] * mid[2]),
                          static_cast<f32>(axis_u[2] * mid[0] + axis_v[2] * mid[1] + axis_w[2] * mid[2])};
    g_tool.cut_box.half = {std::max(static_cast<f32>((hi[0] - lo[0]) * 0.5), 0.05f), std::max(static_cast<f32>((hi[1] - lo[1]) * 0.5), 0.05f),
                           std::max(static_cast<f32>((hi[2] - lo[2]) * 0.5), 0.05f)};
    g_tool.cut_box.rot = quat_from_axes(axis_u, axis_v, axis_w);
    g_tool.cut_turn = degrees_from_quat(g_tool.cut_box.rot);
}

std::vector<Vec3> slice_points() {
    const u32 triangles = g_tool.faces->triangle_count();
    std::vector<Vec3> points;
    points.reserve(std::size_t{triangles} * 3);
    for (u32 t = 0; t < triangles; ++t) {
        const std::array<Vec3, 3> c = g_tool.faces->corners(t);
        points.insert(points.end(), c.begin(), c.end());
    }
    return points;
}

// A slice is a Box Cut whose box covers the model on the removed side of the plane.
Obb requested_cut_box() {
    if (!g_tool.slice || !g_tool.faces) return g_tool.cut_box;
    return codecs::slice_box(g_tool.cut_box, g_tool.slice_keep_front, slice_points());
}

// Keep both halves: the other half is the model cut by the opposite slice box.
std::optional<Obb> requested_piece_box() {
    if (!g_tool.slice || !g_tool.slice_keep_both || !g_tool.faces) return std::nullopt;
    return codecs::slice_box(g_tool.cut_box, !g_tool.slice_keep_front, slice_points());
}

void start_box_cut(Shell& s) {
    ui::SplitRequest request{.actor = g_tool.actor, .faces = {}, .every_copy = g_tool.every_copy && g_tool.copies > 1, .delete_faces = true,
                             .cut_collision = g_tool.cut_collision, .cut_depth = g_tool.cut_depth, .box = requested_cut_box(), .caps = g_tool.cut_caps,
                             .piece_box = requested_piece_box()};
    g_tool.deleting = true;
    const Status started = s.controller.start_split(std::move(request));
    if (started.ok()) {
        g_tool.split_note.clear();
    } else {
        report(s, started);
    }
}

// One row of the cut box. The box follows while a number is pulled, and Esc puts it back.
bool cut_box_row(const ui::UserLabel& label, Vec3& value, const NumberSpec& spec) {
    static struct {
        const Vec3* of{};
        Vec3        before;
    } pull;
    const Vec3 from = pull.of == &value ? pull.before : value;
    int        axis = 0;
    NumberEdit edit;
    xyz_field(label, {from.x, from.y, from.z}, spec, axis, edit);
    const FieldState state = field_state();
    if (state == FieldState::Idle) return false;
    pull = {state == FieldState::Preview ? &value : nullptr, from};
    value = from;
    if (state != FieldState::Cancelled) (&value.x)[axis] = static_cast<f32>(edit.on((&from.x)[axis]));
    return true;
}

// Box Cut (BOXCUT): a box in the prop's own space; Cut removes everything of the model inside it.
void draw_box_cut(Shell& s) {
    ImGui::Separator();
    kit::TextUnformatted("Box Cut");
    const bool busy = s.controller.split_pending();
    kit::BeginDisabled(busy || !g_tool.faces, "why.faces.no_faces");
    bool reveal = false;
    if (kit::Checkbox(kit::label("Cut box"), &g_tool.cut_box_on) && g_tool.cut_box_on) {
        fit_box_to_selection();
        reveal = true;
    }
    g_tool.spots.show_box = item_centre();
    if (ImGui::IsItemHovered()) kit::SetTooltip("A box in the prop's own space, drawn in orange. It starts round the selected faces, square to them.");
    if (g_tool.cut_box_on) {
        if (kit::RadioButton("Remove inside", !g_tool.slice)) g_tool.slice = false;
        ImGui::SameLine();
        if (kit::RadioButton("Slice on a plane", g_tool.slice)) g_tool.slice = true;
        if (ImGui::IsItemHovered()) {
            kit::SetTooltip("The plane is the box's middle, drawn in orange; the green arrow points into the half that is kept.\n"
                              "W/E/R moves and turns it like the box.");
        }
        cut_box_row(kit::label("Centre"), g_tool.cut_box.pos, {.unit = "m"});
        if (!g_tool.slice) cut_box_row(kit::label("Half size"), g_tool.cut_box.half, {.min = 0.001, .max = 100, .unit = "m"});
        if (cut_box_row(kit::label("Turn"), g_tool.cut_turn, {.unit = "\xC2\xB0", .decimals = 1})) g_tool.cut_box.rot = quat_from_degrees(g_tool.cut_turn);
        if (g_tool.slice) {
            if (kit::RadioButton("Keep the arrow's side", g_tool.slice_keep_front && !g_tool.slice_keep_both)) {
                g_tool.slice_keep_front = true;
                g_tool.slice_keep_both = false;
            }
            ImGui::SameLine();
            if (kit::RadioButton("Keep the other side", !g_tool.slice_keep_front && !g_tool.slice_keep_both)) {
                g_tool.slice_keep_front = false;
                g_tool.slice_keep_both = false;
            }
            ImGui::SameLine();
            if (kit::RadioButton("Slice - keep both halves", g_tool.slice_keep_both)) {
                g_tool.slice_keep_front = true;
                g_tool.slice_keep_both = true;
            }
            if (ImGui::IsItemHovered()) kit::SetTooltip("The arrow's side stays this prop; the other half becomes a new prop in the same place (one undo step).");
        }
        kit::Checkbox(kit::label("Close cut ends"), &g_tool.cut_caps);
        if (ImGui::IsItemHovered()) {
            kit::SetTooltip("Where the cut goes through a closed part, its cut end is filled in on the cut's face.\n"
                              "Open geometry (a single sheet) is left open, and the log says where.");
        }
        if (kit::Button(ui::shown_text(g_tool.slice ? "Slice" : "Cut"))) start_box_cut(s);
        if (reveal) ImGui::SetScrollHereY(1.0f);
        g_tool.spots.box_cut = item_centre();
        if (ImGui::IsItemHovered()) {
            kit::SetTooltip(kit::format(g_tool.slice && g_tool.slice_keep_both
                                  ? "Cuts this prop's model along the plane; the other half becomes a new prop (one undo step). The prop gets\n"
                                    "its own copy of the model unless \"Apply to every copy\" is ticked; each half's collision follows its faces."
                              : g_tool.slice ? "Cuts this prop's model along the plane and removes the other half (one undo step). The prop gets\n"
                                             "its own copy of the model unless \"Apply to every copy\" is ticked; its collision follows the cut."
                                           : "Removes everything of this prop's model inside the box (one undo step). The prop gets its own\n"
                                             "copy of the model unless \"Apply to every copy\" is ticked; its collision follows the cut."));
        }
    }
    kit::EndDisabled();
}

void draw_cut_box(Shell& s, ImVec2 origin, ImVec2 image) {
    if (!g_tool.cut_box_on || !g_tool.faces || image.x <= 0 || image.y <= 0) return;
    const model::Actor* a = model::find_actor(s.controller.document(), g_tool.actor);
    if (a == nullptr) return;
    const render::Mat4 view_proj = s.viewport.camera.view_proj(image.x / image.y);
    std::array<std::optional<ImVec2>, 8> at;
    Obb shown = g_tool.cut_box;
    if (g_tool.slice) shown.half.z = 0;
    const std::array<Vec3, 8> corners = box_corners(shown);
    for (int i = 0; i < 8; ++i) at[i] = to_screen(view_proj, to_world(a->transform, corners[i]), origin, image);
    ImDrawList* draw = ImGui::GetWindowDrawList();
    for (int i = 0; i < 8; ++i) {
        for (int bit : {1, 2, 4}) {
            const int j = i | bit;
            if (j != i && at[i] && at[j]) draw->AddLine(*at[i], *at[j], tok::warn, 2.0f);
        }
    }
    if (g_tool.slice) {
        const Vec3 n = codecs::box_face_normal(g_tool.cut_box, 5);
        const f32  reach = 0.5f * std::max(g_tool.cut_box.half.x, g_tool.cut_box.half.y) * (g_tool.slice_keep_front ? 1.f : -1.f);
        const Vec3 c = g_tool.cut_box.pos;
        const std::optional<ImVec2> from = to_screen(view_proj, to_world(a->transform, c), origin, image);
        const std::optional<ImVec2> to = to_screen(view_proj, to_world(a->transform, {c.x + n.x * reach, c.y + n.y * reach, c.z + n.z * reach}), origin, image);
        if (from && to) draw->AddLine(*from, *to, tok::ok, 3.0f);
    }
}

void draw_face_selection(Shell& s) {
    if (!g_tool.faces) {
        dim_text(g_tool.refusal.empty() ? "Click a prop in the viewport." : g_tool.refusal.c_str());
        return;
    }
    kit::TextWrapped(kit::format("%u faces (%zu triangles) selected on %s", g_tool.selected_faces, g_tool.selected.size(),
                       prop_label(s, g_tool.actor).c_str()));
    dim_text("Click selects a face, Shift+click adds, Ctrl+click removes.");
    if (!g_tool.refusal.empty()) dim_text(g_tool.refusal.c_str());

    const bool any = !g_tool.selected.empty();
    const u32  anchor = g_tool.anchor != kNone ? g_tool.anchor : any ? g_tool.selected.front() : kNone;
    kit::BeginDisabled(!any, "why.faces.none_picked");
    if (kit::Button("Grow (30\xc2\xb0)")) {
        std::vector<u32> grown;
        g_tool.faces->flood(g_tool.selected, g_tool.faces->normal(anchor), render::kGrowDegrees, grown);
        set_selected(std::move(grown));
    }
    ImGui::SameLine();
    if (kit::Button("Select connected")) {
        std::vector<u32> connected;
        g_tool.faces->flood(g_tool.selected, Vec3{}, -1.f, connected);
        set_selected(std::move(connected));
    }
    ImGui::SameLine();
    if (kit::Button("Select same material")) {
        std::vector<u32> same = g_tool.faces->same_material(anchor);
        std::vector<u32> merged;
        std::set_union(g_tool.selected.begin(), g_tool.selected.end(), same.begin(), same.end(), std::back_inserter(merged));
        set_selected(std::move(merged));
    }
    kit::EndDisabled();
    ImGui::Separator();
    draw_split_buttons(s);
    draw_box_cut(s);
}

// A split part's collision (Â§6.6): cut from the stock collision, or its own visible faces.
void draw_shape_choice(Shell& s) {
    if (!g_tool.shape) return;
    const ActorId part = g_tool.shape_actor;
    kit::TextWrapped(kit::format("Collision of %s", prop_label(s, part).c_str()));
    const bool visible = *g_tool.shape;
    std::optional<bool> chosen;
    if (kit::RadioButton("Stock collision, cut at the split", !visible) && visible) chosen = false;
    g_tool.spots.cut = item_centre();
    if (kit::RadioButton("Matches its visible faces", visible) && !visible) chosen = true;
    g_tool.spots.match = item_centre();
    if (chosen) report(s, s.controller.set_collision_shape(part, *chosen));
    ImGui::Separator();
}

// The Faces panel, and Details while cutting faces, where the tool is always on.
void draw_faces(Shell& s, bool with_switch) {
    g_tool.spots = {};
    if (!s.session().is_open() || !s.renderer) {
        empty_hint(ICON_LC_TRIANGLE, "Open a level to pick faces.");
        return;
    }
    watch_document(s);
    const std::span<const ActorId> chosen = s.controller.selection().actors();
    refresh_cache(s, chosen.size() == 1 ? chosen.front() : ActorId{});
    if (with_switch && kit::Button(ui::shown_text(g_tool.active ? ICON_LC_TRIANGLE "  Face mode on (T)" : ICON_LC_TRIANGLE "  Face mode (T)"))) {
        toggle_face_mode(s);
    }
    draw_shape_choice(s);
    if (!g_tool.active) {
        dim_text("Turn on face mode, then click a prop in the viewport to pick faces on it.");
    } else {
        if (in_game_view(s)) dim_text("The In-game view hides the face highlight; switch to Editor to see it.");
        draw_face_selection(s);
    }
    if (!g_tool.split_note.empty()) dim_text(g_tool.split_note.c_str());
    push_overlay(s);
}

void draw_faces_panel(Shell& s) { draw_faces(s, true); }

const PanelRegistration kFacesPanel{{
    .id = "Faces",
    .title = "Faces",
    .icon = ICON_LC_TRIANGLE,
    .slot = DockSlot::Right,
    .order = 20,
    .body = draw_faces_panel,
}};

}  // namespace

bool face_mode(const Shell&) { return g_tool.active; }

std::optional<std::pair<Trs, Obb>> shown_cut_box(const Shell& s) {
    if (!g_tool.active || !g_tool.cut_box_on || !g_tool.faces) return std::nullopt;
    const model::Actor* a = model::find_actor(s.controller.document(), g_tool.actor);
    if (a == nullptr) return std::nullopt;
    return std::pair{a->transform, g_tool.cut_box};
}

void set_cut_box(const Obb& box) {
    g_tool.cut_box = box;
    g_tool.cut_turn = degrees_from_quat(box.rot);
}

void toggle_face_mode(Shell& s) {
    g_tool.active = !g_tool.active;
    g_tool.refusal.clear();
    drop_target();
    push_overlay(s);
}

void draw_cut_faces(Shell& s) { draw_faces(s, false); }

void face_mode_viewport(Shell& s, ImVec2 image_origin, ImVec2 image_size, bool clicked) {
    if (!s.renderer || !s.session().is_open()) {
        if (g_tool.active) {
            g_tool.active = false;
            drop_target();
        }
        return;
    }
    g_tool.image_origin = image_origin;
    g_tool.image_size = image_size;
    if (s.controller.split_pending() && s.controller.split_ready()) finish_split(s);
    const ImGuiIO& io = ImGui::GetIO();
    if (!io.WantTextInput && tool_dock::map_has_keys()
        && ImGui::IsKeyPressed(ImGuiKey_T, false) && !io.KeyCtrl && !io.KeyAlt && !s.viewport.flying) {
        toggle_face_mode(s);
    }
    if (!g_tool.active) {
        push_overlay(s);
        return;
    }

    const render::LiveScene& live = s.renderer->live_scene();
    if (g_tool.faces && !target_holds(live)) drop_target();

    const ViewportView& v = s.viewport;
    const f32  x = io.MousePos.x - image_origin.x;
    const f32  y = io.MousePos.y - image_origin.y;
    const bool inside = x >= 0.f && y >= 0.f && x < image_size.x && y < image_size.y
                        && ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem);
    if (inside && !v.flying && v.texture_width != 0 && v.texture_height != 0) {
        const render::Ray ray = render::ray_through_pixel(v.camera, x, y, v.texture_width, v.texture_height);
        if (clicked) click(s, ray);
        if (g_tool.faces) hover(live, ray);
    } else if (g_tool.faces) {
        clear_hover();
    }
    push_overlay(s);
    draw_cut_box(s, image_origin, image_size);
}

// --selftest-faces (MATERIALS_SPLITTER S6) on mpl_arena_a, every step by real clicks and keys: T, a face picked,
// Split off (the piece is selected), the piece's collision shape, Delete faces on the source, Apply to every
// copy, then an export whose visibility and static-instance tables decode.
namespace {

// Mean luma of the viewport image within a window screenshot.
double viewport_luma(const render::CapturedFrame& shot) {
    const auto clamp_to = [](f32 v, u32 limit) { return static_cast<u32>(std::clamp(v, 0.f, static_cast<f32>(limit))); };
    const u32 x0 = clamp_to(g_tool.image_origin.x, shot.width), x1 = clamp_to(g_tool.image_origin.x + g_tool.image_size.x, shot.width);
    const u32 y0 = clamp_to(g_tool.image_origin.y, shot.height), y1 = clamp_to(g_tool.image_origin.y + g_tool.image_size.y, shot.height);
    if (shot.rgba.size() < std::size_t{shot.width} * shot.height * 4) return 0.0;
    double sum = 0;
    for (u32 y = y0; y < y1; ++y) {
        for (u32 x = x0; x < x1; ++x) {
            const u8* p = &shot.rgba[(std::size_t{y} * shot.width + x) * 4];
            sum += 0.2126 * p[0] + 0.7152 * p[1] + 0.0722 * p[2];
        }
    }
    const double pixels = static_cast<double>(x1 - x0) * static_cast<double>(y1 - y0);
    return pixels > 0 ? sum / pixels : 0.0;
}

}  // namespace

}  // namespace echo::shell
