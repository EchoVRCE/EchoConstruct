#include <lucide_icons.h>
#include "volume_shape_editor.hpp"
#include "editor_kit.hpp"
#include <ui/inspect_setup.hpp>
#include <ui/volume_shapes.hpp>
#include <imgui.h>
#include <algorithm>
#include <string>
#include <vector>
#include "../kit_imgui.hpp"

namespace echo::ui::inspect {
using namespace editor_kit;
namespace {

// Handle ids above any a volume card uses for its own rows and markers.
constexpr u32 kFirstShapeHandle = 1000;

const FieldSpec kCentre = {.field = "shape_centre", .label = "Centre", .tooltip = "Middle of the shape, in world space.",
                           .widget = Widget::Position, .speed = 0.05f, .unit = "m"};
const FieldSpec kSize = {.field = "shape_size", .label = "Size", .tooltip = "Full width, height and depth of the box.",
                         .widget = Widget::Scale, .min = 0.f, .max = 1e5f, .speed = 0.05f, .unit = "m"};
const FieldSpec kTurn = {.field = "shape_turn", .label = "Rotation", .tooltip = "How the box is turned.", .widget = Widget::Rotation,
                         .unit = "deg"};
const FieldSpec kRadius = {.field = "shape_radius", .label = "Radius", .tooltip = "Distance from the centre to the edge of the sphere.",
                           .widget = Widget::Float, .min = 0.f, .max = 1e5f, .speed = 0.05f, .unit = "m"};

std::vector<OwnedShape> g_shapes;   // reused every frame

// The last refused write, kept with its actor and shape so another object's card does not show it.
struct ShapeRefusal {
    u32         actor = 0;
    u64         key = 0;
    std::string message;
};
ShapeRefusal g_refusal;

void write_shape(Scope& scope, const OwnedShape& next, std::string_view label) {
    const model::Actor& actor = scope.actor();
    Result<persist::AuthoredCommand> authored = author_owned_shape(actor, next, std::string(label));
    Status status;
    if (authored.has_value()) {
        status = scope.submit(std::move(authored.value()), label);
    } else {
        for (const Diagnostic& d : authored.diagnostics()) status.add(d);
    }
    const bool refused = !status.ok() && !status.diagnostics().empty();
    g_refusal = {static_cast<u32>(actor.id), next.key, refused ? status.diagnostics().front().message : std::string()};
}

// The value being dragged keeps its own copy between frames; the shape is written once, on release.
struct FieldDrag {
    u32               actor = 0;
    u64               key = 0;
    const FieldSpec*  spec = nullptr;
    model::FieldValue value;
};
FieldDrag g_drag;

bool shape_field(ActorContext& ctx, const OwnedShape& shape, const FieldSpec& spec, model::FieldValue& value) {
    const u32  actor = static_cast<u32>(ctx.actor().id);
    const bool resumed = g_drag.spec == &spec && g_drag.key == shape.key && g_drag.actor == actor;
    if (resumed) value = g_drag.value;
    const bool committed = ctx.value_widget(spec, value);
    if (committed || !ImGui::IsItemActive()) {
        if (resumed) g_drag = {};
    } else {
        g_drag = {actor, shape.key, &spec, value};
    }
    return committed;
}

// True when the shape was written: the document changed and the caller's list is stale.
bool shape_fields(ActorContext& ctx, const OwnedShape& shape) {
    OwnedShape next = shape;
    if (shape.array == kZoneBoxArray) {
        model::FieldValue centre{registry::ValueKind::Vec3, shape.box.pos}, half{registry::ValueKind::Vec3, shape.box.half},
            turn{registry::ValueKind::Quat, shape.box.rot};
        const bool moved = shape_field(ctx, shape, kCentre, centre);
        const bool sized = shape_field(ctx, shape, kSize, half);
        const bool turned = shape_field(ctx, shape, kTurn, turn);
        if (!moved && !sized && !turned) return false;
        if (moved) next.box.pos = std::get<Vec3>(centre.v);
        if (sized) next.box.half = std::get<Vec3>(half.v);
        if (turned) next.box.rot = std::get<Quat>(turn.v);
    } else {
        model::FieldValue centre{registry::ValueKind::Vec3, shape.sphere.centre}, radius{registry::ValueKind::F32, shape.sphere.radius};
        const bool moved = shape_field(ctx, shape, kCentre, centre);
        const bool sized = shape_field(ctx, shape, kRadius, radius);
        if (!moved && !sized) return false;
        if (moved) next.sphere.centre = std::get<Vec3>(centre.v);
        if (sized) next.sphere.radius = std::max(0.f, std::get<f32>(radius.v));
    }
    write_shape(ctx, next, "Edit volume shape");
    return true;
}

bool owns_volume_shape(const model::Actor& actor) {
    owned_volume_shapes(actor, g_shapes);
    return !g_shapes.empty();
}

void draw_volume_shapes(ActorContext& ctx) {
    owned_volume_shapes(ctx.actor(), g_shapes);
    ::echo::shell::kit::BeginDisabled(ctx.locked(), "why.object.locked");
    int boxes = 0, spheres = 0;
    if (g_shapes.empty()) kit::EmptyState(ICON_LC_BOX, "No shapes", "This volume has no box or sphere yet.");
    for (std::size_t i = 0; i < g_shapes.size(); ++i) {
        ImGui::PushID(static_cast<int>(i));
        const bool box = g_shapes[i].array == kZoneBoxArray;
        char title[32];
        std::snprintf(title, sizeof title, box ? "Box %d" : "Sphere %d", box ? ++boxes : ++spheres);
        kit::SubHeading(ui::shown_text(title));
        const bool written = shape_fields(ctx, g_shapes[i]);
        ImGui::PopID();
        if (written) break;
    }
    ::echo::shell::kit::EndDisabled();
    const bool ours = g_refusal.actor == static_cast<u32>(ctx.actor().id)
                      && std::any_of(g_shapes.begin(), g_shapes.end(), [](const OwnedShape& s) { return s.key == g_refusal.key; });
    if (ours && !g_refusal.message.empty()) banner(kit::Tone::Error, ui::shown_text(g_refusal.message.c_str()));
    ImGui::PushTextWrapPos(0.f);
    ::echo::shell::kit::TextDisabled("The shapes this object owns. They move and turn with it, but do not scale with it. In the viewport, drag "
                        "the dots to move or resize a shape and the rings to turn a box. Undo works as usual.");
    ImGui::PopTextWrapPos();
}

const ActorSectionRegistration kVolumeShapes{
    {.title = "Volume shape", .applies = owns_volume_shape, .draw = draw_volume_shapes, .order = 30}};

}  // namespace

void owned_shape_handles(HandleContext& h, u32 colour_rgba, std::string_view label) {
    owned_volume_shapes(h.actor(), g_shapes);
    const u32         colour = h.show_all() ? (colour_rgba & 0x00FFFFFFu) | 0x80000000u : colour_rgba;
    const HandleStyle style{.colour_rgba = colour, .label = label, .locked = h.edit().locked()};
    for (std::size_t i = 0; i < g_shapes.size(); ++i) {
        const u32  id = kFirstShapeHandle + static_cast<u32>(i);
        OwnedShape next = g_shapes[i];
        const bool released = next.array == kZoneBoxArray ? h.box(id, next.box, style) == HandleState::Released
                                                            : h.sphere(id, next.sphere.centre, next.sphere.radius, style) == HandleState::Released;
        if (!released) continue;
        write_shape(h.edit(), next, "Move volume shape");
        return;   // the document changed: the list is stale
    }
}

}  // namespace echo::ui::inspect
