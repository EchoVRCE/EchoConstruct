// B4b: CEventCR, CCheckpointCR and CR15KillVolCR share SEventCD's enter/exit events and a list of boxes (COBB).
#include "interact_editors.hpp"
#include "volume_shape_editor.hpp"
#include "editor_kit.hpp"
#include <ui/volume_kinds.hpp>
#include <algorithm>
#include <cstring>
#include <ui/volume_shapes.hpp>
#include <ui/box_volume.hpp>
#include <ui/event_xref.hpp>
#include <ui/inspect.hpp>
#include <ui/inspect_setup.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/codecs/zone_frames.hpp>
#include <echo/document-model/nested_edit.hpp>
#include <ui/controller.hpp>
#include <echo/persistence/minted_name.hpp>

#include <cmath>
#include <cstdio>
#include <ui/handle_math.hpp>
#include <ui/names.hpp>
#include <ui/object_names.hpp>
#include <string>
#include <string_view>

namespace echo::ui::inspect {
namespace {

using VK = registry::ValueKind;

bool g_row_guard = true;

constexpr std::string_view kBoxes = "boxes", kCentre = "Position", kOrientation = "Orientation", kHalf = "HalfSize";

constexpr FieldSpec kBoxColumns[] = {
    {.field = kCentre, .label = "Position", .tooltip = "Centre of the box: relative to the object in a zone you added, a place in the map in one of the game's.", .widget = Widget::Position,
     .speed = 0.05f, .unit = "m"},
    {.field = kOrientation, .label = "Rotation", .tooltip = "Turn of the box about its centre.", .widget = Widget::Rotation,
     .unit = "deg"},
    {.field = kHalf, .label = "Size", .tooltip = "Full width, height and depth of the box.", .widget = Widget::Scale,
     .min = 0.f, .max = 100000.f, .speed = 0.05f, .unit = "m"},
};

Trs reference_of(const Scope& scope, const model::ComponentInstance& zone) {
    const model::Actor& actor = scope.actor();
    return codecs::zone_view_reference(scope.controller().import_pose(static_cast<u64>(actor.nodeid)), actor, zone);
}

// A new box stands on its object, whatever the zone's numbers count from.
void unit_box(const Scope& scope, model::NestedRow& row) {
    const model::ComponentInstance* zone = scope.edited_component();
    const Trs reference = zone != nullptr ? reference_of(scope, *zone) : Trs{};
    model::FieldValue centre, orientation, half;
    centre.kind = registry::ValueKind::Vec3;
    centre.v = reference.pos;
    orientation.kind = registry::ValueKind::Quat;
    orientation.v = reference.rot;
    half.kind = registry::ValueKind::Vec3;
    half.v = Vec3{0.5f, 0.5f, 0.5f};
    row.leaves = {{std::string(kCentre), centre}, {std::string(kOrientation), orientation}, {std::string(kHalf), half}};
}

void box_label(const EditContext& edit, u32 row, std::string& out) {
    out = "Box " + std::to_string(row + 1);
    const model::FieldValue* half = edit.value(RowRef{kBoxes, row}, kHalf);
    const Vec3* h = half != nullptr ? std::get_if<Vec3>(&half->v) : nullptr;
    if (h == nullptr) return;
    char size[64];
    std::snprintf(size, sizeof size, " (%g x %g x %g m)", 2.f * h->x, 2.f * h->y, 2.f * h->z);
    out += size;
    const model::FieldValue* turn = edit.value(RowRef{kBoxes, row}, kOrientation);
    const Quat* q = turn != nullptr ? std::get_if<Quat>(&turn->v) : nullptr;
    bool exact = true;
    if (q != nullptr) (void)codecs::zone_box_world(reference_of(edit, edit.component()), edit.actor().transform, {{}, *q, *h}, &exact);
    if (!exact) out += ", larger in the game: the object's uneven scale would slant it";
}

constexpr ListSpec kBoxList[] = {{.table = kBoxes, .label = "Boxes", .item_label = "Box", .columns = kBoxColumns,
                                  .min_rows = 1, .init_row = unit_box, .row_label = box_label}};

constexpr FieldSpec kEnter = interact::event_spec("enterevent", "Enter event", "Sent when a player enters any of the boxes.");
constexpr FieldSpec kExit = interact::event_spec("exitevent", "Exit event", "Sent when a player leaves the boxes.");
constexpr FieldSpec kFlags = {.field = "component_flags", .label = "Component flags",
                              .tooltip = "Engine bits for this component. Keep the imported value unless a level needs a specific flag.",
                              .advanced = true};

constexpr FieldSpec kSphereColumns[] = {
    {.field = "Position", .label = "Centre", .tooltip = "Centre of the sphere.", .widget = Widget::Position,
     .speed = 0.01f, .unit = "m"},
    {.field = "Radius", .label = "Radius", .tooltip = "Radius of the sphere.", .widget = Widget::Float, .min = 0.f,
     .max = 1000.f, .speed = 0.01f, .unit = "m"},
};
constexpr FieldSpec kRangeColumns[] = {
    {.field = "radius", .label = "Radius", .tooltip = "Distance from the named transform that counts as inside.",
     .widget = Widget::Float, .min = 0.f, .max = 1000.f, .speed = 0.01f, .unit = "m"},
};
// CEventCR alone also carries spheres and ranges.
constexpr ListSpec kTriggerLists[] = {
    kBoxList[0],
    {.table = "spheres", .label = "Spheres", .item_label = "Sphere", .columns = kSphereColumns},
    {.table = "ranges", .label = "Ranges", .item_label = "Range", .columns = kRangeColumns},
};

constexpr FieldSpec kVolumeFields[] = {kEnter, kExit, kFlags};
constexpr FieldSpec kKillFields[] = {
    {.field = "dps", .label = "Damage per second", .tooltip = "Damage dealt each second to a player inside the boxes.",
     .min = 0.f, .max = 100000.f, .speed = 1.f},
    kEnter, kExit, kFlags};

constexpr std::string_view kHidden[] = {"actorid", "numpooled", "lookup_flags", "props_pad28"};

// Whom a trigger zone notices, two bits of its component flags. kNoticesAll takes players too, whatever the other says.
constexpr u32 kNoticesPlayers = 0x10, kNoticesAll = 0x40;

void notices_row(EditContext& ctx) {
    const std::optional<FieldId> id = field_id(ctx.component().system, kFlags.field);
    const model::FieldValue*     stored = ctx.value(kFlags.field);
    const u32*                   flags = stored != nullptr ? std::get_if<u32>(&stored->v) : nullptr;
    if (!id || flags == nullptr) return;
    const bool all = (*flags & kNoticesAll) != 0, players = !all && (*flags & kNoticesPlayers) != 0;
    ::echo::shell::kit::BeginDisabled(ctx.locked(), "why.object.locked");
    const char* shown = all ? "Players and discs" : players ? "Players" : "Set by the component flags";
    if (::echo::shell::kit::BeginCombo(::echo::shell::kit::label("Notices"), ::echo::shell::kit::opt_text(shown))) {
        const auto choice = [&](const char* label, bool held, bool with_discs) {
            if (!::echo::shell::kit::Selectable(::echo::shell::kit::label(label), held) || held) return;
            ctx.stage_bit(*id, kNoticesPlayers, true);
            ctx.stage_bit(*id, kNoticesAll, with_discs);
            (void)ctx.commit("Set whom the zone notices");
        };
        choice("Players", players, false);
        choice("Players and discs", all, true);
        ImGui::EndCombo();
    }
    if (ImGui::IsItemHovered())
        ::echo::shell::kit::SetTooltip(::echo::shell::kit::format("%s", "Who sets off the enter and exit events. With \"Players and discs\" a disc counts as soon as its middle is in the zone, "
                                                                         "thrown or carried. Other loose objects are never noticed."));
    ::echo::shell::kit::EndDisabled();
}

// 0xAABBGGRR
constexpr u32 kTriggerColour = kTriggerVolumeColour, kCheckpointColour = kCheckpointVolumeColour, kKillColour = kKillVolumeColour;

// The kind the volume was placed as (its origin record), "Volume (kind not known)" with the kinds it could be when
// its records name several, else the card's own title.
std::string handle_label(const HandleContext& h, std::string_view title) {
    if (const std::optional<volumes::PlacedKind> placed = volumes::volume_kind_of(h.document(), h.actor()))
        if (!placed->candidates.empty() || volumes::volume_kind(placed->key) != nullptr) return volumes::placed_label(*placed);
    return std::string(title);
}

template <class T>
bool same_bits(const T& a, const T& b) { return std::memcmp(&a, &b, sizeof(T)) == 0; }

constexpr u32 kSphereIds = 1u << 16, kRangeIds = 1u << 17;   // clear of the box rows' ids

// A trigger's spheres: dragging moves the centre or the radius. A release that moved nothing writes nothing.
void sphere_handles(HandleContext& h, const HandleStyle& style) {
    EditContext& edit = h.edit();
    const model::Actor& actor = h.actor();
    const Trs reference = reference_of(edit, edit.component());
    const u32 rows = edit.row_count("spheres");
    for (u32 r = 0; r < rows; ++r) {
        const RowRef row{"spheres", r};
        const model::FieldValue* centre = edit.value(row, "Position");
        const model::FieldValue* radius = edit.value(row, "Radius");
        const Vec3* local = centre != nullptr ? std::get_if<Vec3>(&centre->v) : nullptr;
        const f32*  size = radius != nullptr ? std::get_if<f32>(&radius->v) : nullptr;
        if (local == nullptr || size == nullptr) continue;
        const f32 scale = codecs::zone_radius_world(reference, actor.transform, 1.f);
        if (scale <= 0.f) continue;
        const Vec3 shown = codecs::carry_point(reference, actor.transform, *local);
        const f32  shown_radius = *size * scale;
        Vec3 world = shown;
        f32  dragged = shown_radius;
        if (h.sphere(kSphereIds + r, world, dragged, style) != HandleState::Released) continue;
        if (same_bits(world, shown) && same_bits(dragged, shown_radius)) continue;
        edit.stage(row, "Position", model::FieldValue{VK::Vec3, codecs::carry_point(actor.transform, reference, world)});
        edit.stage(row, "Radius", model::FieldValue{VK::F32, std::max(dragged / scale, 0.f)});
        (void)edit.commit("Resize trigger sphere");
    }
}

// A range counts a player inside within `radius` of its named transform `xf`. The ring is drawn about the object on
// the map that `xf` names; a name no object carries is drawn about this actor in the warning colour, saying so.
// Only the radius is written.
constexpr u32 kRangeUnresolvedColour = 0xFF20B0FFu;   // 0xAABBGGRR amber

void range_handles(HandleContext& h, const HandleStyle& style) {
    EditContext& edit = h.edit();
    const model::Actor& actor = h.actor();
    const u32 rows = edit.row_count("ranges");
    for (u32 r = 0; r < rows; ++r) {
        const RowRef row{"ranges", r};
        const model::FieldValue* radius = edit.value(row, "radius");
        const model::FieldValue* named = edit.value(row, "xf");
        const f32* size = radius != nullptr ? std::get_if<f32>(&radius->v) : nullptr;
        if (size == nullptr) continue;
        const Symbol64* xf = named != nullptr ? std::get_if<Symbol64>(&named->v) : nullptr;
        const u64 xf_hash = xf != nullptr ? static_cast<u64>(*xf) : 0;
        const auto& actors = h.document().actors;
        const auto about = std::ranges::find_if(actors, [&](const model::Actor& a) { return static_cast<u64>(a.nodeid) == xf_hash; });
        HandleStyle ring = style;
        std::string label;
        Vec3        centre = actor.transform.pos;
        if (about == actors.end()) {
            label = "Radius only: its centre is " + display_symbol(edit.names(), xf_hash) + ", which is no object on this map";
            ring.colour_rgba = kRangeUnresolvedColour;
            ring.dashed = true;
        } else if (about->id != actor.id) {
            centre = about->transform.pos;
            label = "Range about " + ui::shown_object_name(*about);
            ring.link_to = about->id;
        }
        if (!label.empty()) ring.label = label;
        f32  dragged = *size;
        if (h.sphere(kRangeIds + r, centre, dragged, ring) != HandleState::Released || same_bits(dragged, *size)) continue;
        edit.stage(row, "radius", model::FieldValue{VK::F32, std::max(dragged, 0.f)});
        (void)edit.commit("Resize trigger range");
    }
}

void box_handles(HandleContext& h, u32 colour, std::string_view title) {
    auto& edit = static_cast<EditContextHost&>(h.edit());   // handle contexts wrap a host (inspect_handles.cpp)
    const std::string label = handle_label(h, title);
    const HandleStyle style{.colour_rgba = h.show_all() ? (colour & 0x00FFFFFFu) | 0x80000000u : colour, .label = label};
    const u32 rows = edit.row_count(kBoxes);
    for (u32 r = 0; r < rows; ++r) {
        h.box(r, BoxBinding{RowRef{kBoxes, g_row_guard ? r : 0}, kCentre, kOrientation, kHalf}, style);
        switch (h.action(r)) {
            case HandleAction::Delete:
                (void)edit.erase_row(RowRef{kBoxes, r}, "Remove box");
                return;
            case HandleAction::Duplicate:
                if (const model::NestedTable* table = edit.table_view(kBoxes); table != nullptr && r < table->rows.size()) {
                    model::NestedRow copy = table->rows[r];
                    (void)edit.insert_row(RowRef{kBoxes, r + 1}, std::move(copy), "Duplicate box");
                }
                return;
            case HandleAction::None: break;
        }
    }
    if (edit.table_view("spheres") != nullptr) {
        sphere_handles(h, style);
        range_handles(h, style);
    }
    owned_shape_handles(h, colour, label);
}

void summary_KillFields(const EditContext& c, char* buf, std::size_t cap) { summarize_fields(c, kKillFields, 2, buf, cap); }
void summary_VolumeFields(const EditContext& c, char* buf, std::size_t cap) { summarize_fields(c, kVolumeFields, 2, buf, cap); }

const ComponentEditorRegistration kTrigger{{.type_name = "CEventCR", .title = "Trigger zone", .fields = kVolumeFields,
                                            .lists = kTriggerLists, .hidden = kHidden, .draw = notices_row,
                                            .handles = [](HandleContext& h) { box_handles(h, kTriggerColour, "Trigger zone"); },
                                            .handles_when_unselected = true, .summary = summary_VolumeFields}};
const ComponentEditorRegistration kCheckpoint{{.type_name = "CCheckpointCR", .title = "Checkpoint", .fields = kVolumeFields,
                                               .lists = kBoxList, .hidden = kHidden,
                                               .handles = [](HandleContext& h) { box_handles(h, kCheckpointColour, "Checkpoint"); },
                                               .handles_when_unselected = true, .summary = summary_VolumeFields}};
const ComponentEditorRegistration kKill{{.type_name = "CR15KillVolCR", .title = "Kill zone", .fields = kKillFields,
                                         .lists = kBoxList, .hidden = kHidden,
                                         .handles = [](HandleContext& h) { box_handles(h, kKillColour, "Kill zone"); },
                                         .handles_when_unselected = true, .summary = summary_KillFields}};

}  // namespace

void set_box_volume_row_guard(bool on) { g_row_guard = on; }

}  // namespace echo::ui::inspect
