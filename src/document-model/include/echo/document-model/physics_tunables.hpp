#pragma once

// PH1: the per-level physics values the Inspector edits by name. Each one is a field whose offset
// PH0 pinned with a stock value fact (our notes F4); every other physics field is
// shown only raw. The ranges come from the stock census or from what the value means, never from
// a guess about the engine, and the controller and the validator share one out-of-range sentence.

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::model::physics {

enum class Knob : u8 { Bounciness, MassOverride, Mass, GripBreak, GripBreakAngle, ReturnsWhenIdle, IdleReset };

struct KnobSpec {
    Knob             knob;
    std::string_view type_name;      // the table whose row carries the value
    std::string_view field;
    u32              flag_bit;       // non-zero: an on/off switch, this bit of `field`
    std::string_view label;
    std::string_view tooltip;
    f32              min;
    bool             min_exclusive;
    f32              max;            // +infinity when there is no upper bound
    const char*      format;         // printf format for the value, with its unit
    f32              step;           // the smallest change `format` shows
    std::optional<Knob> gate;        // the switch that must be on for this value to do anything
};

std::span<const KnobSpec> knob_specs() noexcept;
const KnobSpec&           spec(Knob) noexcept;

const ComponentInstance* knob_row(const Actor&, Knob) noexcept;
// The value as stored; a switch reads 0 or 1. nullopt when the actor has no row for it.
std::optional<f32> knob_value(const Actor&, Knob) noexcept;
// The field value that writes `value` into `row`: a switch sets or clears its bit and keeps the
// others. nullopt when the row does not hold the field.
std::optional<FieldValue> knob_field_value(const ComponentInstance& row, Knob, f32 value);

// nullopt when `value` is legal for `knob`; otherwise a plain sentence naming the allowed range.
std::optional<std::string> range_problem(Knob, f32 value);
// Whether `knob` takes effect on the actor: it has no gate, or the gate's switch is on.
bool gate_open(const Actor&, Knob) noexcept;
// Every out-of-range value the actor holds. A gated value is checked only while its switch is on,
// because the engine ignores it otherwise.
std::vector<std::pair<Knob, std::string>> range_problems(const Actor&);

bool is_disc(const Actor&) noexcept;   // carries CR15FrisbeeCR

}  // namespace echo::model::physics
