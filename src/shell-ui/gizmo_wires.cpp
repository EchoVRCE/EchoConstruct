#include <ui/gizmo_wires.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <numbers>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

#include <echo/assembler/placement.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/document-model/gameplay.hpp>
#include <echo/document-model/scene_lights.hpp>
#include <ui/gizmo_style.hpp>
#include <ui/light_gizmos.hpp>

namespace echo::ui {
namespace {

using render::GizmoWireVertex;
using Vertices = std::vector<GizmoWireVertex>;

constexpr u32 kShapeSegments = 32;
constexpr u32 kSpawnSegments = 24;
constexpr f32 kPointCrossMetres = 0.25f;
constexpr u32 kFaintVolumeFlags = render::kWireFades | render::kWireXray;
constexpr u32 kHighlightFlags = render::kWireSelected | render::kWireXray;

Vec3 add(Vec3 a, Vec3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Vec3 sub(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec3 scale(Vec3 a, f32 s) { return {a.x * s, a.y * s, a.z * s}; }
Vec3 cross(Vec3 a, Vec3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
bool finite(Vec3 v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }

Vec3 rotate(const Quat& q, Vec3 v) {
    const Vec3 u{q.x, q.y, q.z};
    const Vec3 t = scale(cross(u, v), 2.f);
    return add(add(v, scale(t, q.w)), cross(u, t));
}

template <class T>
T read_at(std::span<const u8> bytes, std::size_t at) {
    T value;
    std::memcpy(&value, bytes.data() + at, sizeof value);
    return value;
}

u32 with_alpha(u32 rgba, f32 alpha) {
    const u32 a = static_cast<u32>(std::lround(std::clamp(alpha, 0.f, 1.f) * 255.f));
    return (rgba & 0x00FFFFFFu) | (a << 24);
}

u32 pack(const Rgb& c, f32 alpha) {
    const auto q = [](f32 v) { return static_cast<u32>(std::lround(std::clamp(v, 0.f, 1.f) * 255.f)); };
    return q(c.r) | (q(c.g) << 8) | (q(c.b) << 16) | (q(alpha) << 24);
}

void segment(Vec3 a, Vec3 b, u32 rgba, u32 flags, Vertices& out) {
    out.push_back({{a.x, a.y, a.z}, rgba, flags});
    out.push_back({{b.x, b.y, b.z}, rgba, flags});
}

void polyline(std::span<const Vec3> points, bool dashed, u32 rgba, u32 flags, Vertices& out) {
    for (std::size_t i = 1; i < points.size(); ++i) {
        if (dashed && (i % 2) == 0) continue;
        segment(points[i - 1], points[i], rgba, flags, out);
    }
}

void circle(Vec3 centre, Vec3 u, Vec3 v, f32 radius, u32 segments, u32 rgba, u32 flags, Vertices& out) {
    Vec3 previous = add(centre, scale(u, radius));
    for (u32 i = 1; i <= segments; ++i) {
        const f32  a = 2.f * std::numbers::pi_v<f32> * static_cast<f32>(i) / static_cast<f32>(segments);
        const Vec3 next = add(centre, add(scale(u, radius * std::cos(a)), scale(v, radius * std::sin(a))));
        segment(previous, next, rgba, flags, out);
        previous = next;
    }
}

bool is_shown(const GizmoItem& item, u32 categories) {
    return item.owner_placed || ((categories >> static_cast<u32>(item.category)) & 1u) != 0;
}

bool volumes_shown(const GizmoWireState& state) {
    return state.show_faint_volumes && ((state.categories >> static_cast<u32>(GizmoCategory::Volumes)) & 1u) != 0;
}

// An actor's own item: the one that is not one of its lights.
std::unordered_map<u32, u32> item_of_actor(std::span<const GizmoItem> items) {
    std::unordered_map<u32, u32> of;
    for (u32 i = 0; i < items.size(); ++i) {
        if (items[i].ref.type != GizmoRef::Type::Actor || items[i].component != GizmoItem::kNone) continue;
        const auto [at, added] = of.try_emplace(items[i].ref.value, i);
        if (!added && items[at->second].light != GizmoItem::kNone && items[i].light == GizmoItem::kNone) at->second = i;
    }
    return of;
}

void spawn_wire(const GizmoItem& item, f32 alpha, u32 flags, Vertices& out) {
    const u32 rgba = with_alpha(item.tint, alpha);
    circle(item.position, {1.f, 0.f, 0.f}, {0.f, 0.f, 1.f}, kSpawnDiscMetres, kSpawnSegments, rgba, flags, out);
    Vec3 facing{item.forward.x, 0.f, item.forward.z};
    const f32 length = std::sqrt(facing.x * facing.x + facing.z * facing.z);
    if (!(length > 1e-4f) || !std::isfinite(length)) return;
    facing = scale(facing, 1.f / length);
    const Vec3 side{-facing.z, 0.f, facing.x};
    const Vec3 tip = add(item.position, scale(facing, kSpawnArrowMetres));
    const Vec3 back = add(item.position, scale(facing, kSpawnArrowMetres * 0.7f));
    segment(item.position, tip, rgba, flags, out);
    segment(tip, add(back, scale(side, kSpawnArrowMetres * 0.2f)), rgba, flags, out);
    segment(tip, add(back, scale(side, -kSpawnArrowMetres * 0.2f)), rgba, flags, out);
}

u32 shape_tint(const GizmoShape& shape, std::span<const GizmoItem> items, const std::unordered_map<u32, u32>& of) {
    if (shape.owner) {
        if (const auto it = of.find(static_cast<u32>(*shape.owner)); it != of.end()) return items[it->second].tint;
    }
    return gizmo_style(GizmoKind::ShapeGroup).base_tint;
}

LightView view_of(const GizmoLight& light) {
    model::SceneLight row;
    std::memcpy(row.row.data(), &light.row_data, sizeof light.row_data);
    const model::LightFields fields = model::read_fields(row);
    LightView view;
    view.row = light.row;
    view.kind = fields.kind;
    view.world.pos = light.row_data.position;
    view.world.rot = {light.row_data.orientation.x, light.row_data.orientation.y, light.row_data.orientation.z,
                      light.row_data.orientation.w};
    view.direction = light.row_data.direction;
    view.colour_linear = fields.colour_linear;
    view.intensity = fields.intensity;
    view.range = fields.range;
    view.cone_outer_deg = fields.cone_outer_deg;
    view.cone_inner_deg = fields.cone_inner_deg;
    view.sun = fields.sun;
    view.attached = light.owner.has_value();
    return view;
}

void append_light_wires(const LightView& view, bool all_dashed, u32 rgba, Vertices& out) {
    for (const LightWire& wire : light_wires(view)) polyline(wire.points, all_dashed || wire.dashed, rgba, kHighlightFlags, out);
}

CsNameHash system_named(std::string_view type_name) {
    for (const codecs::CrEmitter& e : codecs::cr_emitters()) {
        if (e.type_name == type_name) return e.system;
    }
    return CsNameHash{};
}

template <class T>
const T* value_of(const std::vector<std::pair<FieldId, model::FieldValue>>& fields, std::optional<FieldId> id) {
    if (!id) return nullptr;
    for (const auto& [field, value] : fields) {
        if (field == *id) return std::get_if<T>(&value.v);
    }
    return nullptr;
}

}  // namespace

GizmoWireSources gizmo_wire_sources(const model::Document& doc) {
    static const CsNameHash              kFlagBase = system_named("CR15FlagBaseCRWin10");
    static const CsNameHash              kAabb = system_named("CLevelAABBCRWin10");
    static const std::optional<FieldId> kGoalPos = codecs::record_field_id(kFlagBase, "goalbox.pos");
    static const std::optional<FieldId> kGoalRot = codecs::record_field_id(kFlagBase, "goalbox.rot");
    static const std::optional<FieldId> kGoalHalf = codecs::record_field_id(kFlagBase, "goalbox.half");
    static const std::optional<FieldId> kBoxLo = codecs::record_field_id(kAabb, "box.b");
    static const std::optional<FieldId> kBoxHi = codecs::record_field_id(kAabb, "box.t");

    GizmoWireSources sources;
    std::unordered_map<u32, u32> team_tint;
    for (const model::gameplay::Goal& goal : model::gameplay::read_gameplay(doc).goals) {
        const bool blue = goal.team == model::gameplay::Team::Blue, orange = goal.team == model::gameplay::Team::Orange;
        team_tint[static_cast<u32>(goal.actor)] = blue ? kGizmoTintTeamBlue : orange ? kGizmoTintTeamOrange : kGizmoTintTeamNeutral;
    }
    const PlacementPoses poses(doc);
    std::vector<std::pair<FieldId, model::FieldValue>> fields;
    for (const model::Actor& actor : doc.actors) {
        for (const model::ComponentInstance& comp : actor.components) {
            if (comp.system != kFlagBase && comp.system != kAabb) continue;
            fields = comp.fields;
            poses.derive_record(comp.system, actor, fields);
            if (comp.system == kFlagBase) {
                const Vec3* pos = value_of<Vec3>(fields, kGoalPos);
                const Quat* rot = value_of<Quat>(fields, kGoalRot);
                const Vec3* half = value_of<Vec3>(fields, kGoalHalf);
                if (pos && rot && half && finite(*pos) && finite(*half)) {
                    const auto tint = team_tint.find(static_cast<u32>(actor.id));
                    sources.goals.push_back({actor.id, Obb{*pos, *rot, *half}, tint != team_tint.end() ? tint->second : kGizmoTintTeamNeutral});
                }
            } else {
                const Vec3* lo = value_of<Vec3>(fields, kBoxLo);
                const Vec3* hi = value_of<Vec3>(fields, kBoxHi);
                if (lo && hi && finite(*lo) && finite(*hi)) {
                    sources.level_bounds.push_back({actor.id, Obb{scale(add(*lo, *hi), 0.5f), Quat{}, scale(sub(*hi, *lo), 0.5f)},
                                                    gizmo_style(GizmoKind::LevelBounds).base_tint});
                }
            }
        }
    }
    return sources;
}

void append_box_wire(const Obb& box, u32 rgba, u32 flags, Vertices& out) {
    Vec3 corner[8];
    for (int c = 0; c < 8; ++c) {
        const Vec3 local{(c & 1) ? box.half.x : -box.half.x, (c & 2) ? box.half.y : -box.half.y, (c & 4) ? box.half.z : -box.half.z};
        corner[c] = add(box.pos, rotate(box.rot, local));
    }
    for (int c = 0; c < 8; ++c) {
        for (const int bit : {1, 2, 4}) {
            if ((c & bit) == 0) segment(corner[c], corner[c | bit], rgba, flags, out);
        }
    }
}

bool append_shape_wire(u8 array, std::span<const u8> geometry, u32 rgba, u32 flags, Vertices& out) {
    switch (array) {
    case 0: {
        if (geometry.size() < 12) return false;
        const Vec3 p = read_at<Vec3>(geometry, 0);
        if (!finite(p)) return false;
        const f32 h = kPointCrossMetres * 0.5f;
        segment(add(p, {-h, 0.f, 0.f}), add(p, {h, 0.f, 0.f}), rgba, flags, out);
        segment(add(p, {0.f, -h, 0.f}), add(p, {0.f, h, 0.f}), rgba, flags, out);
        segment(add(p, {0.f, 0.f, -h}), add(p, {0.f, 0.f, h}), rgba, flags, out);
        return true;
    }
    case 1: {
        const std::optional<GizmoLine> line = gizmo_line(geometry);
        if (!line) return false;
        segment(line->start, line->end, rgba, flags, out);
        return true;
    }
    case 2: {
        if (geometry.size() < 16) return false;
        const Vec3 c = read_at<Vec3>(geometry, 0);
        const f32  r = read_at<f32>(geometry, 12);
        if (!finite(c) || !(r > 0.f) || !std::isfinite(r)) return false;
        circle(c, {1.f, 0.f, 0.f}, {0.f, 1.f, 0.f}, r, kShapeSegments, rgba, flags, out);
        circle(c, {0.f, 1.f, 0.f}, {0.f, 0.f, 1.f}, r, kShapeSegments, rgba, flags, out);
        circle(c, {0.f, 0.f, 1.f}, {1.f, 0.f, 0.f}, r, kShapeSegments, rgba, flags, out);
        return true;
    }
    case 3: {
        if (geometry.size() < 40) return false;
        const Obb box{read_at<Vec3>(geometry, 0), read_at<Quat>(geometry, 12), read_at<Vec3>(geometry, 28)};
        if (!finite(box.pos) || !finite(box.half)) return false;
        append_box_wire(box, rgba, flags, out);
        return true;
    }
    case 4: {
        // {u32 degree, knots, control points, u32 form, samples, derivatives}; each table a u32 count, then rows.
        constexpr std::size_t kStride[4] = {4, 12, 12, 12};
        std::size_t           at = 4;
        std::size_t           table_at[4]{};
        u32                   count[4]{};
        for (std::size_t t = 0; t < 4; ++t) {
            if (t == 2) at += 4;
            if (at + 4 > geometry.size()) return false;
            count[t] = read_at<u32>(geometry, at);
            at += 4;
            if (count[t] > (geometry.size() - at) / kStride[t]) return false;
            table_at[t] = at;
            at += std::size_t{count[t]} * kStride[t];
        }
        const std::size_t t = count[2] >= 2 ? 2 : 1;
        if (count[t] < 2) return false;
        std::vector<Vec3> points(count[t]);
        for (u32 i = 0; i < count[t]; ++i) {
            points[i] = read_at<Vec3>(geometry, table_at[t] + std::size_t{i} * 12);
            if (!finite(points[i])) return false;
        }
        polyline(points, false, rgba, flags, out);
        return true;
    }
    default: return false;
    }
}

void append_light_wire(const GizmoLight& light, f32 alpha, Vertices& out) {
    const LightView view = view_of(light);
    const u32       tint = pack(light_icon_style(view).tint, alpha);
    model::SceneLight row;
    std::memcpy(row.row.data(), &light.row_data, sizeof light.row_data);
    const model::LightFields fields = model::read_fields(row);
    // In game volumetric fog fills the light's range; the preview draws no fog, so the range outline goes dashed.
    append_light_wires(view, fields.volumetric_fog && view.kind != LightKind::Directional, tint, out);
    if (view.kind == LightKind::Directional) return;
    const f32 fade_range = fields.fade_range;
    if (!(fade_range > 0.f) || !std::isfinite(fade_range) || std::fabs(fade_range - view.range) <= 0.01f * view.range) return;
    LightView fade = view;
    fade.range = fade_range;
    append_light_wires(fade, true, pack(light_icon_style(view).tint, kWireLightFadeRangeAlpha), out);
}

void build_faint_wires(const GizmoModel& model, const GizmoWireSources& sources, const GizmoWireState& state, Vertices& out) {
    out.clear();
    const std::span<const GizmoItem> items = model.items();
    const auto                       of = item_of_actor(items);
    const bool                       volumes = volumes_shown(state);
    for (const GizmoShape& shape : model.shapes()) {
        bool owner_placed = false;
        if (shape.owner) {
            if (const auto it = of.find(static_cast<u32>(*shape.owner)); it != of.end()) owner_placed = items[it->second].owner_placed;
        }
        if (!volumes && !owner_placed) continue;
        append_shape_wire(shape.array, shape.geometry, with_alpha(shape_tint(shape, items, of), kWireFaintVolumeAlpha),
                          kFaintVolumeFlags, out);
    }
    const bool gameplay = ((state.categories >> static_cast<u32>(GizmoCategory::Gameplay)) & 1u) != 0;
    for (const GizmoWireBox& goal : sources.goals) {
        const auto it = of.find(static_cast<u32>(goal.actor));
        if (it != of.end() ? !is_shown(items[it->second], state.categories) : !gameplay) continue;
        append_box_wire(goal.box, with_alpha(goal.tint, kWireFaintVolumeAlpha), kFaintVolumeFlags, out);
    }
    for (const GizmoItem& item : items) {
        if (item.kind == GizmoKind::SpawnPoint && is_shown(item, state.categories)) {
            spawn_wire(item, kWireFaintSpawnAlpha, render::kWireFades, out);
        }
    }
}

void build_highlight_wires(const GizmoModel& model, const GizmoWireSources& sources, const GizmoWireState& state,
                           Vertices& out) {
    out.clear();
    std::vector<u32>        actors;
    std::unordered_set<u32> actor_set;
    std::vector<u32>        groups;
    const auto take = [&](const GizmoRef& ref) {
        if (ref.type == GizmoRef::Type::Actor && actor_set.insert(ref.value).second) actors.push_back(ref.value);
        if (ref.type == GizmoRef::Type::ShapeGroup && ref.value < model.shape_groups().size()
            && std::find(groups.begin(), groups.end(), ref.value) == groups.end()) {
            groups.push_back(ref.value);
        }
    };
    for (const ActorId id : state.selected_actors) take({GizmoRef::Type::Actor, static_cast<u32>(id), 0});
    for (const GizmoRef& ref : state.selected) take(ref);
    if (state.hovered) take(*state.hovered);
    if (actors.empty() && groups.empty()) return;

    const std::span<const GizmoItem>  items = model.items();
    const auto                        of = item_of_actor(items);
    const std::span<const GizmoShape> shapes = model.shapes();
    for (const GizmoShape& shape : shapes) {
        if (!shape.owner || !actor_set.contains(static_cast<u32>(*shape.owner))) continue;
        append_shape_wire(shape.array, shape.geometry, with_alpha(shape_tint(shape, items, of), kWireHighlightAlpha), kHighlightFlags, out);
    }
    for (const u32 group : groups) {
        for (const u32 s : model.shape_groups()[group].shapes) {
            if (s >= shapes.size()) continue;
            append_shape_wire(shapes[s].array, shapes[s].geometry, with_alpha(shape_tint(shapes[s], items, of), kWireHighlightAlpha),
                              kHighlightFlags, out);
        }
    }
    const auto boxes = [&](std::span<const GizmoWireBox> list, f32 alpha) {
        for (const GizmoWireBox& b : list) {
            if (!actor_set.contains(static_cast<u32>(b.actor))) continue;
            append_box_wire(b.box, with_alpha(b.tint, alpha), kHighlightFlags, out);
        }
    };
    boxes(sources.goals, kWireHighlightAlpha);
    boxes(sources.level_bounds, kWireLightAlpha);
    for (const u32 actor : actors) {
        if (const auto it = of.find(actor); it != of.end() && items[it->second].kind == GizmoKind::SpawnPoint) {
            spawn_wire(items[it->second], 1.f, kHighlightFlags, out);
        }
        const std::span<const GizmoLight> lights = model.lights();
        for (const u32 l : model.lights_of(static_cast<ActorId>(actor))) {
            if (l < lights.size()) append_light_wire(lights[l], kWireLightAlpha, out);
        }
    }
}

void build_faint_wires(const GizmoModel& model, const GizmoWireState& state, Vertices& out) {
    build_faint_wires(model, GizmoWireSources{}, state, out);
}

void build_highlight_wires(const GizmoModel& model, const GizmoWireState& state, Vertices& out) {
    build_highlight_wires(model, GizmoWireSources{}, state, out);
}

}  // namespace echo::ui
