// The agent's side of FW design 2.4: mode.own_value.add / .remove and the `values` read, the same functions the
// Gamemode page's Own values table and the Screens page's value list call.
#include <ui/controller.hpp>
#include <ui/session.hpp>
#include <ui/value_sources.hpp>

#include "json_util.hpp"
#include "op_registry.hpp"
#include "script_graphs.hpp"

#include <string>

namespace echo::agent {

Json values_json(const model::mode::ModeSpec&);

namespace {

namespace values = ui::values;

std::string_view format_name(values::Format f) noexcept {
    switch (f) {
        case values::Format::MinSec: return "mmss";
        case values::Format::Seconds: return "seconds";
        case values::Format::Flag: return "flag";
        case values::Format::Int: break;
    }
    return "int";
}

Result<OpResult> run_own_add(OpContext& ctx, const Json& args) {
    if (!args["name"].is_string()) return failed("E_ARGS", "mode.own_value.add: name is a string, 1 to 40 lower-case letters, digits or _");
    const Json& kind = args["kind"];
    const std::string kind_text = kind.is_string() ? kind.as_string() : std::string();
    if (kind_text != "int" && kind_text != "real") return failed("E_ARGS", "mode.own_value.add: kind is \"int\" (a whole number) or \"real\" (a decimal)");
    const std::string name = args["name"].as_string();
    const Status done = values::declare_own_value(ctx.shell, name, kind_text == "real" ? "R15NetReal" : "R15NetInt");
    Json v = Json::object();
    v.set("key", "own:" + name);
    OpResult result;
    result.value_json = v.dump();
    return settle(done, std::move(result));
}

Result<OpResult> run_own_remove(OpContext& ctx, const Json& args) {
    if (!args["name"].is_string()) return failed("E_ARGS", "mode.own_value.remove: name is the own value's name");
    return settle(values::remove_own_value(ctx.shell, args["name"].as_string()), OpResult{});
}

const bool registered = [] {
    OpDef add;
    add.name      = "mode.own_value.add";
    add.signature = "mode.own_value.add {name,kind:\"int\"|\"real\"}";
    add.summary   = "Declares one of the mode's own values (Gamemode > Own values > Add value...); screens show it as own:<name>. "
                    "GM.OWN.NAME for a bad or the game's own name, GM.OWN.DUPLICATE when declared already.";
    add.examples  = {R"({"op":"mode.own_value.add","name":"hold_time","kind":"real"})"};
    add.run       = run_own_add;
    register_op(std::move(add));

    OpDef remove;
    remove.name      = "mode.own_value.remove";
    remove.signature = "mode.own_value.remove {name}";
    remove.summary   = "Removes an own value; GM.OWN.IN_USE names the parts that still use it.";
    remove.examples  = {R"({"op":"mode.own_value.remove","name":"hold_time"})"};
    remove.run       = run_own_remove;
    remove.deletes   = true;
    register_op(std::move(remove));

    ReadKindDef read;
    read.kind        = "values";
    read.signature   = "values {}";
    read.summary     = "Every value a screen may show on this mode's family: published rows, offered or not with why (L4), then own values; "
                       "each with key, label, origin, class, format, hash, offered and the pattern that shows it.";
    read.examples    = {R"({"k":"values"})"};
    read.main_thread = true;
    read.run         = [](const ReadContext& rc, const Json&) -> Result<std::string> {
        if (rc.shell == nullptr) return Result<std::string>(std::vector{Diagnostic{Severity::Blocking, "E_MAIN_THREAD", "values reads on the main thread", {}, {}}});
        return values_json(rc.shell->mode()).dump();
    };
    register_read_kind(std::move(read));
    return true;
}();

}  // namespace

Json values_json(const model::mode::ModeSpec& spec) {
    Json rows = Json::array();
    for (const values::ValueSource& src : values::value_sources(spec)) {
        Json row = Json::object();
        row.set("key", src.key);
        row.set("label", src.label);
        row.set("origin", src.origin == values::Origin::Own ? "own" : "published");
        row.set("class", src.node_class);
        row.set("format", std::string(format_name(src.format)));
        set_id(row, "hash", HexKey(src.hash, foundation::k0xHex16), IdKind::Asset);
        row.set("offered", src.offered);
        if (!src.offered) row.set("why", src.why);
        row.set("pattern", std::string(values::value_pattern(src)));
        rows.push(std::move(row));
    }
    return rows;
}

}  // namespace echo::agent
