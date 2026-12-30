// Agent parity for the Post-process card (Light & Bake, and Level & Rules in the classic layout): the same reads and
// the same one-undo-step edits, through post_process_edit.
#include "op_registry.hpp"
#include <cstdio>
#include <string>
#include <ui/post_process_edit.hpp>

namespace echo::agent {
namespace {

Result<OpResult> failed(const Status& status) {
    return Result<OpResult>(std::vector<Diagnostic>(status.diagnostics().begin(), status.diagnostics().end()));
}

std::string_view state_name(ui::PostState state) {
    switch (state) {
    case ui::PostState::NoLevel: return "no_level";
    case ui::PostState::GameDefaults: return "game_defaults";
    case ui::PostState::Unreadable: return "unreadable";
    case ui::PostState::Own: return "own";
    }
    return "no_level";
}

std::string_view group_name(ui::PostGroup group) {
    switch (group) {
    case ui::PostGroup::Exposure: return "exposure";
    case ui::PostGroup::ToneCurve: return "tone_curve";
    case ui::PostGroup::Bloom: return "bloom";
    case ui::PostGroup::Advanced: return "advanced";
    }
    return "advanced";
}

Result<OpResult> run_get(OpContext& ctx, const Json&) {
    const ui::PostLook& post = ui::post_look(ctx.shell);
    std::string json = "{\"state\":\"" + std::string(state_name(post.state)) + "\"";
    if (post.state == ui::PostState::Own || post.state == ui::PostState::GameDefaults) {
        json += ",\"tone_curve\":\"" + std::string(ui::tone_curve_name(post.look.tone_type)) + "\",\"fields\":[";
        bool first = true;
        for (const ui::PostField& field : ui::post_fields()) {
            char row[256];
            std::snprintf(row, sizeof row, "%s{\"field\":\"%.*s\",\"group\":\"%.*s\",\"value\":%.9g,\"min\":%g,\"max\":%g}", first ? "" : ",",
                          static_cast<int>(field.id.size()), field.id.data(), static_cast<int>(group_name(field.group).size()),
                          group_name(field.group).data(), static_cast<double>(ui::post_value(post.look, field)),
                          static_cast<double>(field.min), static_cast<double>(field.max));
            json += row;
            first = false;
        }
        json += "]";
    }
    OpResult result;
    result.value_json = json + "}";
    return result;
}

Status check_set(const OpContext&, const Json& args) {
    const ui::PostField* field = ui::find_post_field(args["field"].as_string());
    if (field == nullptr) {
        std::string names;
        for (const ui::PostField& f : ui::post_fields()) names += (names.empty() ? "" : ", ") + std::string(f.id);
        return Status({agent_error("E_ARGS", "post.set: `field` is one of " + names)});
    }
    if (!args["value"].is_number()) return Status({agent_error("E_ARGS", "post.set: `value` is a number")});
    return {};
}

Result<OpResult> run_set(OpContext& ctx, const Json& args) {
    const Status checked = check_set(ctx, args);
    if (!checked.ok()) return failed(checked);
    const Status set = ui::set_post_value(ctx.shell, args["field"].as_string(), static_cast<f32>(args["value"].as_number()));
    if (!set.ok()) return failed(set);
    OpResult result;
    result.value_json = "{\"set\":\"" + args["field"].as_string() + "\"}";
    return result;
}

Result<OpResult> run_customize(OpContext& ctx, const Json&) {
    const Status made = ui::customize_post(ctx.shell);
    if (!made.ok()) return failed(made);
    OpResult result;
    result.value_json = R"({"customized":true})";
    return result;
}

const bool registered = [] {
    OpDef get;
    get.name = "post.get";
    get.signature = "post.get {}";
    get.summary = "Reads the level's post-process: `state` (own, game_defaults, unreadable, no_level) and each exposure, tone-curve "
                  "and bloom value with its range. game_defaults lists the values the game uses; edit them after post.customize.";
    get.schema_json = R"({"type":"object","properties":{}})";
    get.examples = {R"({"op":"post.get"})"};
    get.undoable = false;
    get.check = [](const OpContext&, const Json&) { return Status{}; };
    get.run = run_get;
    register_op(std::move(get));

    OpDef set;
    set.name = "post.set";
    set.signature = "post.set {field, value}";
    set.summary = "Sets one post-process value, as one undo step: exposure, exposure_offset, tone_type (1 Custom, 2 Low contrast, "
                  "3 High contrast), curve_a..curve_w (used by Custom only), bloom_strength, bloom_exposure, bloom_spread, "
                  "bloom_passes, exposure_gate (raw). A value outside the field's range is refused. A level on the game's defaults "
                  "needs post.customize first.";
    set.schema_json = R"({"type":"object","required":["field","value"],"properties":{"field":{"type":"string"},"value":{"type":"number"}}})";
    set.examples = {R"({"op":"post.set","field":"exposure","value":-0.5})", R"({"op":"post.set","field":"bloom_strength","value":0.8})"};
    set.check = check_set;
    set.run = run_set;
    register_op(std::move(set));

    OpDef customize;
    customize.name = "post.customize";
    customize.signature = "post.customize {}";
    customize.summary = "Gives a level on the game's default post-process its own, starting from those defaults (the picture does not "
                        "change until a value is edited). Refused when the level already has one.";
    customize.schema_json = R"({"type":"object","properties":{}})";
    customize.examples = {R"({"op":"post.customize"})"};
    customize.check = [](const OpContext&, const Json&) { return Status{}; };
    customize.run = run_customize;
    register_op(std::move(customize));
    return true;
}();

}  // namespace
}  // namespace echo::agent
