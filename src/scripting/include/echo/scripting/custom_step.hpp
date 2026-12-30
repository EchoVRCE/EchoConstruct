#pragma once
// A Custom step (FLOW_CUSTOMSTEP): a step no named node describes, as the list of what it does. Line i keeps
// its fields under `line.<i>.<field>`, in the graph's node and in the lowered NodeInstance alike.
//   op         a StepLineOp
//   type       the VarKind of `value`
//   target     SetVariable: the variable, held as a variable read; SetOutput: the parameter's name hash;
//              CallFunction, CallExternal: the function's name hash; StartThread, Leave: the exit's ordinal
//   value      input: what is stored; a vector's parts are value.x, value.y, ...
//   when       input: the line runs only while this is true; no such input, always. `negate` 1 turns it round
//   source     1: the value is the actor that sent the event, and `value` is not an input
//   delayinit  1: while the thread asks for a delayed init, the step leaves with -1 once the value is read
//   actor      input: CallExternal's target
//   arg.<16 hex digits>        input: a call's argument, by the parameter's name hash
//   arg.<16 hex digits>.type   its VarKind

#include <echo/scripting/graph.hpp>

#include <charconv>
#include <optional>
#include <string>
#include <string_view>

namespace echo::script {

inline constexpr std::string_view kCustomStepType = "CustomStep";
inline constexpr std::string_view kCustomStepClass = "FLOW_CUSTOMSTEP";

// The numbers are stored in projects: add at the end only.
enum class StepLineOp : u8 { SetVariable = 1, SetOutput, CallFunction, CallExternal, StartThread, WaitUntil, Leave };

struct StepLinePort {
    std::size_t      line{};
    std::string_view field;   // "op", "value", "value.x", "arg.<hash>", ...
};

inline std::string step_line_port(std::size_t line, std::string_view field) {
    return "line." + std::to_string(line) + "." + std::string(field);
}

inline std::optional<StepLinePort> parse_step_line_port(std::string_view port) {
    if (!port.starts_with("line.")) return std::nullopt;
    port.remove_prefix(5);
    StepLinePort p;
    const auto [end, error] = std::from_chars(port.data(), port.data() + port.size(), p.line);
    const std::size_t digits = static_cast<std::size_t>(end - port.data());
    if (error != std::errc{} || digits + 1 >= port.size() || port[digits] != '.' || (digits > 1 && port[0] == '0')) return std::nullopt;
    p.field = port.substr(digits + 1);
    return p;
}

// Whether `field` is set on the step rather than wired: its bits mean the same in the graph and the lowered node.
inline bool is_step_line_setting(std::string_view field) {
    return field == "op" || field == "type" || field == "target" || field == "negate" || field == "source" || field == "delayinit" ||
           (field.starts_with("arg.") && field.ends_with(".type"));
}

}  // namespace echo::script
