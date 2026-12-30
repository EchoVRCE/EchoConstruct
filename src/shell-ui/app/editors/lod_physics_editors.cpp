#include <lucide_icons.h>
#include "media_editors.hpp"
#include "editor_kit.hpp"
#include <ui/inspect_setup.hpp>
#include <ui/lod_zone.hpp>
#include <echo/document-model/physics.hpp>
#include <imgui.h>
#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>
#include "../kit_imgui.hpp"

namespace echo::ui::inspect::lod_physics {
using namespace editor_kit;
namespace {

namespace phys = model::physics;

constexpr std::string_view kPhysicsAssetFields[] = {"assetname"};
constexpr std::string_view kLodSetFields[] = {"lodset"};

void physics_asset_symbols(const Scope& scope, u32, std::vector<SymbolItem>& out) {
    media::level_values(scope.document(), scope.names(), kPhysicsAssetFields, out);
}
void lod_set_symbols(const Scope& scope, u32, std::vector<SymbolItem>& out) {
    media::level_values(scope.document(), scope.names(), kLodSetFields, out);
}

const FieldSpec kPhysicsFields[] = {
    {.field = "assetname", .label = "Collision shape", .tooltip = "Physics resource that gives this object its collision body",
     .widget = Widget::ResourceRef, .source = physics_asset_symbols},
    {.field = "component_flags", .label = "Use start mass",
     .tooltip = "Starts the body with the mass below instead of the mass stored in the physics resource",
     .widget = Widget::Bool, .flag_bit = phys::kUseInitMass},
    {.field = "initmass", .label = "Mass", .tooltip = "Starting mass of the body; used when Use start mass is on",
     .widget = Widget::Float, .min = 0.f, .max = 2000.f, .speed = 0.1f, .unit = "kg"},
    {.field = "component_flags", .label = "Use this model's shape",
     .tooltip = "Builds the body from this object's own model instance rather than the shared model",
     .widget = Widget::Bool, .flag_bit = phys::kUseInstanceModel},
    {.field = "initpriority", .label = "Start priority", .tooltip = "Order in which the game creates this body at load",
     .widget = Widget::Float, .speed = 0.1f, .advanced = true},
};

// Stock far distances of 1e8 m mean "never hidden".
constexpr f32 kNoLimit = 1e7f;

void lod_row_label(const EditContext& ctx, u32 row, std::string& out) {
    const RowRef ref{"lods", row};
    const model::FieldValue* near_v = ctx.value(ref, "f30");
    const model::FieldValue* far_v = ctx.value(ref, "f34");
    const f32* near_m = near_v != nullptr ? std::get_if<f32>(&near_v->v) : nullptr;
    const f32* far_m = far_v != nullptr ? std::get_if<f32>(&far_v->v) : nullptr;
    char text[64];
    if (near_m != nullptr && far_m != nullptr && *far_m >= kNoLimit) {
        std::snprintf(text, sizeof text, "Level %u (from %g m, no limit)", row + 1, *near_m);
    } else if (near_m != nullptr && far_m != nullptr) {
        std::snprintf(text, sizeof text, "Level %u (%g to %g m)", row + 1, *near_m, *far_m);
    }
    else std::snprintf(text, sizeof text, "Level %u", row + 1);
    out = text;
}

const FieldSpec kLodColumns[] = {
    {.field = "f30", .label = "Shown from", .tooltip = "Camera distance at which this detail level starts to show",
     .widget = Widget::Float, .speed = 0.5f, .unit = "m"},
    {.field = "f34", .label = "Shown up to", .tooltip = "Camera distance past which this detail level is replaced or hidden; a huge value never hides it",
     .widget = Widget::Float, .speed = 0.5f, .unit = "m"},
    {.field = "component", .label = "Component", .tooltip = "Component this detail level switches",
     .widget = Widget::ReadOnly},
    {.field = "componenttype", .label = "Component type", .tooltip = "Kind of component this detail level switches",
     .widget = Widget::ReadOnly, .advanced = true},
};

const ListSpec kLodLists[] = {
    {.table = "lods", .label = "Detail levels", .item_label = "Level", .columns = kLodColumns, .row_label = lod_row_label},
};

const FieldSpec kLodFields[] = {
    {.field = "lodset", .label = "Detail set", .tooltip = "Shared set of detail levels this object follows",
     .widget = Widget::Symbol, .source = lod_set_symbols},
};

const FieldSpec kZoneTypeColumns[] = {
    {.field = "componenttype", .label = "Component type", .tooltip = "Kind of component whose detail this zone controls",
     .widget = Widget::ReadOnly},
};
const FieldSpec kZoneShapeColumns[] = {
    {.field = "name", .label = "Shape", .tooltip = "Named shape that bounds this zone", .widget = Widget::ReadOnly},
    {.field = "type", .label = "Shape type", .tooltip = "Kind of shape (box or sphere)", .widget = Widget::ReadOnly},
};
const ListSpec kZoneLists[] = {
    {.table = "affectedcomponenttypes", .label = "Affected components", .item_label = "Type", .columns = kZoneTypeColumns},
    {.table = "shapes", .label = "Shapes", .item_label = "Shape", .columns = kZoneShapeColumns},
};

// A zone shape the card and the handles edit: the key set_level_shape_row takes, its array and its stored row.
struct ZoneShapeRow {
    u64             key;
    u8              array;
    std::vector<u8> row;
};

std::vector<ZoneShapeRow> zone_shape_rows(EditContext& ctx) {
    std::vector<ZoneShapeRow> out;
    const codecs::ShapeSet*   set = ctx.level_shapes();
    if (set == nullptr) return out;
    for (u32 r = 0, n = ctx.row_count("shapes"); r < n; ++r) {
        const model::FieldValue* name = ctx.value(RowRef{"shapes", r}, "name");
        const Symbol64*          sym = name != nullptr ? std::get_if<Symbol64>(&name->v) : nullptr;
        const codecs::ShapeRef*  ref = sym != nullptr ? lod_zone_shape(*set, static_cast<u64>(*sym)) : nullptr;
        if (ref == nullptr || (ref->shapelists_array != kZoneBoxArray && ref->shapelists_array != kZoneSphereArray)) continue;
        out.push_back({ref->key, ref->shapelists_array, ref->geometry});
    }
    return out;
}

// The last refused shape write, kept with its shape so another zone's card does not show it.
struct ZoneRefusal {
    u64         shape_key = 0;
    std::string message;
};
ZoneRefusal g_zone_refusal;

void write_zone_shape(EditContext& ctx, const ZoneShapeRow& shape, const std::vector<u8>& next, std::string_view label) {
    if (next == shape.row) return;
    const Status status = ctx.set_level_shape_row(shape.key, next, label);
    const bool   refused = !status.ok() && !status.diagnostics().empty();
    g_zone_refusal = {shape.key, refused ? status.diagnostics().front().message : std::string()};
}

const std::string* zone_refusal(const std::vector<ZoneShapeRow>& shapes) {
    if (g_zone_refusal.message.empty()) return nullptr;
    const bool ours = std::any_of(shapes.begin(), shapes.end(), [](const ZoneShapeRow& s) { return s.key == g_zone_refusal.shape_key; });
    return ours ? &g_zone_refusal.message : nullptr;
}

void lod_zone_handles(HandleContext& ctx) {
    EditContext&     edit = ctx.edit();
    const HandleStyle style{.label = "LOD zone", .locked = edit.locked()};
    u32 id = 1;
    for (const ZoneShapeRow& shape : zone_shape_rows(edit)) {
        std::vector<u8> next;
        if (std::optional<Obb> box = zone_box_of(shape.array, shape.row)) {
            if (ctx.box(id, *box, style) == HandleState::Released) next = zone_box_row(shape.row, *box);
        } else if (std::optional<ZoneSphere> sphere = zone_sphere_of(shape.array, shape.row)) {
            if (ctx.sphere(id, sphere->centre, sphere->radius, style) == HandleState::Released) next = zone_sphere_row(shape.row, *sphere);
        }
        if (!next.empty() && lod_zone_handle_write_guard()) write_zone_shape(edit, shape, next, "Move LOD zone");
        ++id;
    }
}

const FieldSpec kZoneCentre = {.field = "zone_centre", .label = "Centre", .tooltip = "Middle of the zone's shape, in world space",
                               .widget = Widget::Position, .speed = 0.05f, .unit = "m"};
const FieldSpec kZoneSize = {.field = "zone_size", .label = "Size", .tooltip = "Full width, height and depth of the zone's box",
                             .widget = Widget::Scale, .min = 0.f, .max = 1e5f, .speed = 0.05f, .unit = "m"};
const FieldSpec kZoneTurn = {.field = "zone_turn", .label = "Rotation", .tooltip = "How the zone's box is turned",
                             .widget = Widget::Rotation, .unit = "deg"};
const FieldSpec kZoneRadius = {.field = "zone_radius", .label = "Radius", .tooltip = "Distance from the centre to the edge of the zone's sphere",
                               .widget = Widget::Float, .min = 0.f, .max = 1e5f, .speed = 0.05f, .unit = "m"};

// The field being dragged keeps its own value between frames; the stored row is written once, on release.
struct ZoneFieldDrag {
    u64               key = 0;
    const FieldSpec*  spec = nullptr;
    model::FieldValue value;
};
ZoneFieldDrag g_zone_drag;

bool zone_field(EditContext& ctx, const ZoneShapeRow& shape, const FieldSpec& spec, model::FieldValue& value) {
    const bool resumed = g_zone_drag.spec == &spec && g_zone_drag.key == shape.key;
    if (resumed) value = g_zone_drag.value;
    const bool committed = ctx.value_widget(spec, value);
    if (committed || !ImGui::IsItemActive()) {
        if (resumed) g_zone_drag = {};
    } else {
        g_zone_drag = {shape.key, &spec, value};
    }
    return committed && lod_zone_field_write_guard();
}

void zone_shape_fields(EditContext& ctx, const ZoneShapeRow& shape) {
    if (std::optional<Obb> box = zone_box_of(shape.array, shape.row)) {
        model::FieldValue centre{registry::ValueKind::Vec3, box->pos}, half{registry::ValueKind::Vec3, box->half}, turn{registry::ValueKind::Quat, box->rot};
        const bool moved = zone_field(ctx, shape, kZoneCentre, centre);
        const bool sized = zone_field(ctx, shape, kZoneSize, half);
        const bool turned = zone_field(ctx, shape, kZoneTurn, turn);
        if (!moved && !sized && !turned) return;
        if (moved) box->pos = std::get<Vec3>(centre.v);
        if (sized) box->half = std::get<Vec3>(half.v);
        if (turned) box->rot = std::get<Quat>(turn.v);
        write_zone_shape(ctx, shape, zone_box_row(shape.row, *box), "Edit LOD zone");
    } else if (std::optional<ZoneSphere> sphere = zone_sphere_of(shape.array, shape.row)) {
        model::FieldValue centre{registry::ValueKind::Vec3, sphere->centre}, radius{registry::ValueKind::F32, sphere->radius};
        const bool moved = zone_field(ctx, shape, kZoneCentre, centre);
        const bool sized = zone_field(ctx, shape, kZoneRadius, radius);
        if (!moved && !sized) return;
        if (moved) sphere->centre = std::get<Vec3>(centre.v);
        if (sized) sphere->radius = std::max(0.f, std::get<f32>(radius.v));
        write_zone_shape(ctx, shape, zone_sphere_row(shape.row, *sphere), "Edit LOD zone");
    }
}

void draw_lod_zone(EditContext& ctx) {
    const std::vector<ZoneShapeRow> shapes = zone_shape_rows(ctx);
    ::echo::shell::kit::BeginDisabled(ctx.locked(), "why.object.locked");
    if (shapes.empty()) kit::EmptyState(ICON_LC_BOX, "No zone shapes", "This detail zone has no box or sphere yet.");
    for (std::size_t i = 0; i < shapes.size(); ++i) {
        ImGui::PushID(static_cast<int>(i));
        kit::SubHeading(ui::shown_text(shapes[i].array == kZoneBoxArray ? "Zone box" : "Zone sphere"));
        zone_shape_fields(ctx, shapes[i]);
        ImGui::PopID();
    }
    ::echo::shell::kit::EndDisabled();
    if (const std::string* refusal = zone_refusal(shapes)) banner(kit::Tone::Error, ui::shown_text(refusal->c_str()));
    ImGui::PushTextWrapPos(0.f);
    if (shapes.empty()) ::echo::shell::kit::TextDisabled("This zone names no box or sphere the level stores, so there is nothing to move here.");
    else ::echo::shell::kit::TextDisabled("In the viewport: drag the white dot to move the zone, a side dot to resize it, a ring to turn it. "
                             "Moving the object does not move the zone. Undo works as usual.");
    ImGui::PopTextWrapPos();
}

const ComponentEditor kEditors[] = {
    {.type_name = "CPhysicsCR", .title = "Physics body", .fields = kPhysicsFields, .order = 40},
    {.type_name = "CComponentLODCR", .title = "Level of detail", .fields = kLodFields, .lists = kLodLists, .order = 41},
    {.type_name = "CComponentLODZoneCR", .title = "Detail zone", .lists = kZoneLists, .draw = draw_lod_zone,
     .handles = lod_zone_handles, .order = 42},
};

const ComponentEditorRegistration kRegistrations[] = {
    ComponentEditorRegistration{kEditors[0]}, ComponentEditorRegistration{kEditors[1]},
    ComponentEditorRegistration{kEditors[2]},
};

}  // namespace
}  // namespace echo::ui::inspect::lod_physics
