#include <echo/document-model/physics_tunables.hpp>

#include <echo/document-model/physics.hpp>
#include <echo/spec-registry/physics_tables.hpp>
#include <echo/spec-registry/registry.hpp>

#include <array>
#include <cmath>
#include <cstdio>
#include <limits>
#include <variant>

namespace echo::model::physics {
namespace {

constexpr f32 kUnbounded = std::numeric_limits<f32>::infinity();

// Ranges: every stock restitution lies in [0.25, 1]; an angle between two orientations is at most
// 180 degrees; a mass and a wait must be above zero. Nothing stock overrides the mass and every
// stock row waits 300 s, so neither has an upper bound to derive.
constexpr KnobSpec kSpecs[] = {
    {Knob::Bounciness, registry::kBounceType, "parallelrestitution", 0, "Bounciness",
     "The bounce's restitution along the surface, from 0 to 1. The stock lobby balls use 0.25, 0.5 "
     "and 0.6 and the disc uses 0.5. Named from the game's code: how much it changes a bounce is not "
     "yet confirmed in game. Only objects that already bounce have this.",
     0.f, false, 1.f, "%.2f", 0.01f, std::nullopt},
    {Knob::MassOverride, registry::kPhysicsType, "component_flags", kUseInitMass, "Override mass",
     "Off: the object weighs what its model's physics body says, like every stock object. On: the "
     "mass below is used instead.",
     0.f, false, 1.f, "%.0f", 1.f, std::nullopt},
    {Knob::Mass, registry::kPhysicsType, "initmass", 0, "Mass",
     "The mass used while Override mass is on, in the physics body's own units. No stock object "
     "overrides its mass, so there is no stock range; it must be above 0.",
     0.f, true, kUnbounded, "%.3f", 0.001f, Knob::MassOverride},
    {Knob::GripBreak, registry::kTouchInteractType, "component_flags", kAngularGripBreak, "Angular grip break",
     "On: a held object twisted further than the angle below breaks out of the hand. Every stock "
     "object leaves this off. Named from the game's code; not yet confirmed in game.",
     0.f, false, 1.f, "%.0f", 1.f, std::nullopt},
    {Knob::GripBreakAngle, registry::kTouchInteractType, "gripbreakangle", 0, "Grip-break angle",
     "How far, in degrees, a held object may twist in the hand before the grip breaks, while Angular "
     "grip break is on. Every stock object stores 160. Not yet confirmed in game.",
     0.f, false, 180.f, "%.0f\xC2\xB0", 1.f, Knob::GripBreak},
    {Knob::ReturnsWhenIdle, registry::kNetTouchInteractType, "component_flags", kResetOnIdle, "Returns when idle",
     "On: an object nobody has touched for the seconds below returns to where it started. Some stock "
     "objects have this on; most leave it off.",
     0.f, false, 1.f, "%.0f", 1.f, std::nullopt},
    {Knob::IdleReset, registry::kNetTouchInteractType, "resetonidletime", 0, "Idle reset time",
     "Seconds an untouched object waits before it returns to where it started, while Returns when "
     "idle is on. Every stock object stores 300 (5 minutes).",
     0.f, true, kUnbounded, "%.0f s", 1.f, Knob::ReturnsWhenIdle},
};

const FieldValue* field_of(const ComponentInstance& row, FieldId id) noexcept {
    for (const auto& [fid, value] : row.fields) {
        if (fid == id) return &value;
    }
    return nullptr;
}

struct ResolvedKnob {
    std::optional<CsNameHash> system;
    std::optional<FieldId> field;
};

// cr_layout_for_type scans and hashes every layout, and the Validator asks for every knob of
// every actor on each commit. The registry's tables never change after load, so resolve once.
const ResolvedKnob& resolved(Knob knob) noexcept {
    static const std::array<ResolvedKnob, std::size(kSpecs)> table = [] {
        std::array<ResolvedKnob, std::size(kSpecs)> out{};
        for (std::size_t i = 0; i < out.size(); ++i) {
            const registry::CrLayout* layout =
                registry::cr_layout_for_type(registry::type_key_of_name(kSpecs[i].type_name));
            if (layout != nullptr) out[i].system = registry::system_key_of(*layout);
            out[i].field = field_id(kSpecs[i].type_name, kSpecs[i].field);
        }
        return out;
    }();
    return table[static_cast<std::size_t>(knob)];
}

std::string number(f32 v) {
    char text[32];
    std::snprintf(text, sizeof text, "%g", static_cast<double>(v));
    return text;
}

}  // namespace

std::span<const KnobSpec> knob_specs() noexcept { return kSpecs; }

const KnobSpec& spec(Knob knob) noexcept { return kSpecs[static_cast<std::size_t>(knob)]; }

const ComponentInstance* knob_row(const Actor& actor, Knob knob) noexcept {
    const std::optional<CsNameHash> system = resolved(knob).system;
    if (!system) return nullptr;
    for (const ComponentInstance& c : actor.components) {
        if (c.system == *system) return &c;
    }
    return nullptr;
}

std::optional<f32> knob_value(const Actor& actor, Knob knob) noexcept {
    const KnobSpec& s = spec(knob);
    const ComponentInstance* row = knob_row(actor, knob);
    const std::optional<FieldId> id = resolved(knob).field;
    const FieldValue* value = row != nullptr && id ? field_of(*row, *id) : nullptr;
    if (value == nullptr) return std::nullopt;
    if (s.flag_bit != 0) {
        const u32* flags = std::get_if<u32>(&value->v);
        return flags != nullptr ? std::optional<f32>((*flags & s.flag_bit) != 0 ? 1.f : 0.f) : std::nullopt;
    }
    const f32* f = std::get_if<f32>(&value->v);
    return f != nullptr ? std::optional<f32>(*f) : std::nullopt;
}

std::optional<FieldValue> knob_field_value(const ComponentInstance& row, Knob knob, f32 value) {
    const KnobSpec& s = spec(knob);
    const std::optional<FieldId> id = resolved(knob).field;
    const FieldValue* current = id ? field_of(row, *id) : nullptr;
    if (current == nullptr) return std::nullopt;
    FieldValue next = *current;
    if (s.flag_bit != 0) {
        const u32* flags = std::get_if<u32>(&current->v);
        if (flags == nullptr) return std::nullopt;
        next.v = value != 0.f ? (*flags | s.flag_bit) : (*flags & ~s.flag_bit);
    } else {
        if (!std::holds_alternative<f32>(current->v)) return std::nullopt;
        next.v = value;
    }
    return next;
}

std::optional<std::string> range_problem(Knob knob, f32 value) {
    const KnobSpec& s = spec(knob);
    if (s.flag_bit != 0) return std::nullopt;
    const bool below = s.min_exclusive ? !(value > s.min) : !(value >= s.min);
    const bool above = value > s.max;
    if (std::isfinite(value) && !below && !above) return std::nullopt;
    std::string allowed = s.min_exclusive ? "above " + number(s.min) : "at least " + number(s.min);
    if (std::isfinite(s.max)) {
        allowed = s.min_exclusive ? allowed + " and at most " + number(s.max)
                                  : "between " + number(s.min) + " and " + number(s.max);
    }
    return std::string(s.label) + " is " + number(value) + "; it must be " + allowed + ".";
}

bool gate_open(const Actor& actor, Knob knob) noexcept {
    const std::optional<Knob> gate = spec(knob).gate;
    return !gate || knob_value(actor, *gate).value_or(0.f) != 0.f;
}

std::vector<std::pair<Knob, std::string>> range_problems(const Actor& actor) {
    std::vector<std::pair<Knob, std::string>> out;
    for (const KnobSpec& s : kSpecs) {
        if (!gate_open(actor, s.knob)) continue;
        const std::optional<f32> value = knob_value(actor, s.knob);
        if (!value) continue;
        if (std::optional<std::string> problem = range_problem(s.knob, *value)) {
            out.emplace_back(s.knob, std::move(*problem));
        }
    }
    return out;
}

bool is_disc(const Actor& actor) noexcept {
    static const std::optional<CsNameHash> system = []() -> std::optional<CsNameHash> {
        const registry::CrLayout* layout =
            registry::cr_layout_for_type(registry::type_key_of_name(registry::kFrisbeeType));
        if (layout == nullptr) return std::nullopt;
        return registry::system_key_of(*layout);
    }();
    if (!system) return false;
    for (const ComponentInstance& c : actor.components) {
        if (c.system == *system) return true;
    }
    return false;
}

}  // namespace echo::model::physics
