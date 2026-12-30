#include "interact_editors.hpp"
#include <ui/event_xref.hpp>
#include <ui/controller.hpp>
#include <ui/inspect_setup.hpp>
#include <ui/names.hpp>
#include <echo/spec-registry/registry.hpp>
#include <imgui.h>
#include <algorithm>
#include <numbers>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include "../kit_imgui.hpp"

namespace echo::ui::inspect::interact {
namespace {

using VK = registry::ValueKind;

constexpr f32 kRadToDeg = 180.f / std::numbers::pi_v<f32>;

f32 stored_float(const EditContext& ctx, std::string_view field) {
    const model::FieldValue* v = ctx.value(field);
    const f32*               f = v != nullptr ? std::get_if<f32>(&v->v) : nullptr;
    return f != nullptr ? *f : 0.f;
}

}  // namespace

void vector_row(EditContext& ctx, const SplitVec3& row) {
    model::FieldValue shown{VK::Vec3, Vec3{stored_float(ctx, row.leaves[0]), stored_float(ctx, row.leaves[1]),
                                           stored_float(ctx, row.leaves[2])}};
    if (ctx.value_widget(row.spec, shown)) write_split_vec3(ctx, row, std::get<Vec3>(shown.v));
}

void degrees_row(EditContext& ctx, const FieldSpec& spec) {
    model::FieldValue shown{VK::F32, stored_float(ctx, spec.field) * kRadToDeg};
    if (ctx.value_widget(spec, shown)) write_degrees(ctx, spec.field, std::get<f32>(shown.v), spec.label);
}

namespace {

// ── Touch, net touch, grab ──

const FieldSpec kTouchFields[] = {
    event_spec("attachhandevent", "When grabbed", "Event sent when a hand grabs this object."),
    event_spec("detachhandevent", "Let go event", "Event sent when the hand lets go of this object."),
    {.field = "distancequery", .label = "Reach distance",
     .tooltip = "How close a hand must be to interact with this object.", .widget = Widget::Float, .min = 0.f,
     .max = 4.f, .speed = 0.005f, .unit = "m"},
    {.field = "playertoobjectmassratio", .label = "Mass ratio",
     .tooltip = "How heavy the player counts compared with this object when pushing it around.",
     .widget = Widget::Float, .min = 0.f, .max = 100.f, .speed = 0.01f, .unit = "x"},
    {.field = "gripbreakangle", .widget = Widget::Hidden},
    {.field = "moveablepriority", .label = "Move priority",
     .tooltip = "Priority this object has when it and another movable object push each other.", .widget = Widget::Int,
     .advanced = true},
};

const FieldSpec kGripBreakAngle{.field = "gripbreakangle", .label = "Grip break angle",
                                .tooltip = "How far the hand may twist away before the grip breaks.",
                                .widget = Widget::Float, .min = 0.f, .max = 360.f, .speed = 0.5f, .unit = "deg"};

void draw_touch(EditContext& ctx) { degrees_row(ctx, kGripBreakAngle); }

const FieldSpec kNetTouchFields[] = {
    {.field = "resetonidletime", .label = "Reset after idle",
     .tooltip = "Seconds untouched before the object goes back to its idle state (when reset on idle is on).",
     .widget = Widget::Float, .min = 0.f, .max = 3600.f, .speed = 0.1f, .unit = "s"},
};

const FieldSpec kSyncGrabFields[] = {
    {.field = "synctime", .label = "Grip blend time", .tooltip = "Seconds the hand takes to blend into the grip pose.",
     .widget = Widget::Float, .min = 0.f, .max = 10.f, .speed = 0.01f, .unit = "s"},
    {.field = "socketsynctime", .label = "Socket blend time",
     .tooltip = "Seconds the object takes to blend into its socket.", .widget = Widget::Float, .min = 0.f,
     .max = 10.f, .speed = 0.01f, .unit = "s"},
    {.field = "desynctime", .label = "Release blend time",
     .tooltip = "Seconds the hand takes to blend out of the grip after letting go.", .widget = Widget::Float,
     .min = 0.f, .max = 10.f, .speed = 0.01f, .unit = "s"},
};
constexpr std::string_view kSyncGrabRuntime[] = {"runtimedata.runtime_at0", "runtimedata.runtime_at8",
                                                 "runtimedata.runtime_at800", "runtimedata.runtime_at808",
                                                 "runtimedata.runtime_at816"};

// ── Constraints ──

void draw_parented(EditContext&) {
    ::echo::shell::kit::TextDisabled("Keeps this object attached to its parent. It has no settings of its own.");
}

const FieldSpec kRigidAttachFields[] = {
    {.field = "overridepriorityrelationship", .label = "Priority override",
     .tooltip = "Engine value that overrides which attached body leads; most objects leave it at 0.",
     .widget = Widget::Int64, .advanced = true},
};

void draw_rigid(EditContext&) { ::echo::shell::kit::TextDisabled("Holds this object rigidly to the object it is attached to."); }

const ComponentEditor kEditors[] = {
    {.type_name = "CR15TouchInteractCR", .title = "Touch interaction", .fields = kTouchFields, .draw = draw_touch,
     .order = 41},
    {.type_name = "CR15NetTouchInteractCR", .title = "Networked touch", .fields = kNetTouchFields, .order = 42},
    {.type_name = "CR15SyncGrabCR", .title = "Synced grab", .fields = kSyncGrabFields, .hidden = kSyncGrabRuntime,
     .order = 43},
    {.type_name = "CR15ParentedConstraintCR", .title = "Parent constraint", .draw = draw_parented, .order = 44},
    {.type_name = "CR15RigidAttachConstraintCR", .title = "Rigid attachment", .fields = kRigidAttachFields,
     .draw = draw_rigid, .order = 45},
};

const ComponentEditorRegistration kRegistrations[] = {
    ComponentEditorRegistration{kEditors[0]}, ComponentEditorRegistration{kEditors[1]},
    ComponentEditorRegistration{kEditors[2]}, ComponentEditorRegistration{kEditors[3]},
    ComponentEditorRegistration{kEditors[4]},
};

}  // namespace

bool write_split_vec3(EditContext& ctx, const SplitVec3& row, Vec3 value) {
    const f32 parts[3] = {value.x, value.y, value.z};
    const CsNameHash system = ctx.component().system;
    for (int i = 0; i < 3; ++i) {
        const std::optional<FieldId> id = field_id(system, row.leaves[i]);
        if (!id) {
            ctx.cancel();
            return false;
        }
        ctx.stage(*id, model::FieldValue{VK::F32, parts[i]});
    }
    return ctx.commit(row.spec.label).ok();
}

bool write_degrees(EditContext& ctx, std::string_view field, f32 degrees, std::string_view label) {
    const std::optional<FieldId> id = field_id(ctx.component().system, field);
    if (!id) return false;
    ctx.stage(*id, model::FieldValue{VK::F32, degrees / kRadToDeg});
    return ctx.commit(label).ok();
}

bool write_event(EditContext& ctx, std::string_view field, u64 event, std::string_view label, std::string* why) {
    const std::optional<FieldId> id = field_id(ctx.component().system, field);
    const model::FieldValue* stored = ctx.value(field);
    if (!id || stored == nullptr || !std::holds_alternative<Symbol64>(stored->v)) {
        if (why) *why = "this component has no event field " + std::string(field);
        return false;
    }
    model::FieldValue value = *stored;
    value.v = Symbol64{event};
    ctx.stage(*id, value);
    const Status committed = ctx.commit(label);
    if (!committed.ok() && why) {
        *why = committed.diagnostics().empty() ? "the edit was refused" : committed.diagnostics().front().message;
    }
    return committed.ok();
}

}  // namespace echo::ui::inspect::interact
