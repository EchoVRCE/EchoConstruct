// EVR-Runtime for the assistant: it reads what Settings > Game shows, and can ask for an install, a repair, a removal or
// an undo. Asking opens the same question the user's own click opens; only the user's yes changes anything.
#include "op_registry.hpp"

#include <algorithm>
#include <array>
#include <string>

#include <ui/runtime_manager.hpp>

namespace echo::agent {
namespace {

std::string_view state_name(evr::State state) {
    switch (state) {
        case evr::State::None: return "none";
        case evr::State::Ready: return "installed";
        case evr::State::Damaged: return "damaged";
        case evr::State::OwnBuild: return "own_build";
        case evr::State::OldRuntime: return "nevr";
        case evr::State::Both: return "nevr_and_evr";
        case evr::State::ForeignHid: return "other_mod";
    }
    return "none";
}

// In the order of ui::RuntimeAction.
constexpr std::array<std::string_view, 4> kSteps{"install", "repair", "remove", "undo"};

Result<OpResult> run_status(OpContext&, const Json&) {
    const ui::RuntimeNow now = ui::runtime_manager().now();
    const auto           next = ui::runtime_offer(now);
    Json                 out = Json::object();
    out.set("line", now.installed.bin.empty() ? std::string("The game folder isn't chosen yet, or is still being looked at.") : ui::runtime_line(now.installed));
    out.set("state", std::string(state_name(now.installed.state)));
    out.set("version", now.installed.version);
    out.set("interrupted", now.interrupted);
    out.set("next", next ? Json(std::string(kSteps[static_cast<std::size_t>(*next)])) : Json());
    out.set("busy", ui::runtime_manager().busy() || now.step == ui::RuntimeNow::Step::Asking);
    out.set("last_result", now.said);
    out.set("last_failed", now.failed);
    OpResult result;
    result.value_json = out.dump();
    return result;
}

std::optional<ui::RuntimeAction> step_of(const Json& args) {
    const Json& step = args["step"];
    const auto  found = step.is_string() ? std::ranges::find(kSteps, step.as_string()) : kSteps.end();
    if (found == kSteps.end()) return std::nullopt;
    return static_cast<ui::RuntimeAction>(found - kSteps.begin());
}

Result<OpResult> run_change(OpContext& ctx, const Json& args) {
    const std::optional<ui::RuntimeAction> action = step_of(args);
    if (!action) return failed("E_ARGS", "runtime.change: `step` is install, repair, remove or undo");
    if (!ctx.dry_run) {
        if (const Status refused = ui::runtime_manager().prepare(*action, true); !refused.ok())
            return failed("E_UNAVAILABLE", "runtime.change: " + refused.diagnostics().front().message);
    }
    Json out = Json::object();
    out.set("asked", !ctx.dry_run);
    out.set("what", std::string(ui::runtime_action_text(*action)));
    out.set("awaiting", std::string("the user's yes in the editor; runtime.status tells how it ended"));
    OpResult result;
    result.value_json = out.dump();
    result.warnings.push_back("nothing changes until the user says yes in the editor");
    return result;
}

const bool registered = [] {
    OpDef status;
    status.name = "runtime.status";
    status.signature = "runtime.status {}";
    status.summary = "Reads whether EVR-Runtime is in the game folder, its version, what is wrong and the step that would help. Changes nothing.";
    status.schema_json = R"({"type":"object","properties":{}})";
    status.examples = {R"({"op":"runtime.status"})"};
    status.undoable = false;
    status.check = [](const OpContext&, const Json&) { return Status{}; };
    status.run = run_status;
    register_op(std::move(status));

    OpDef change;
    change.name = "runtime.change";
    change.signature = "runtime.change {step: \"install\"|\"repair\"|\"remove\"|\"undo\"}";
    change.summary = "Asks the user to install, repair or remove EVR-Runtime, or to undo the last of these. The editor asks its usual "
                     "question; nothing changes until the user says yes.";
    change.schema_json = R"({"type":"object","properties":{"step":{"enum":["install","repair","remove","undo"]}},"required":["step"]})";
    change.examples = {R"({"op":"runtime.change","step":"install"})"};
    change.undoable = false;
    change.batchable = false;
    change.check = [](const OpContext&, const Json& args) {
        return step_of(args) ? Status{} : Status({agent_error("E_ARGS", "runtime.change: `step` is install, repair, remove or undo")});
    };
    change.run = run_change;
    register_op(std::move(change));
    return true;
}();

}  // namespace
}  // namespace echo::agent
