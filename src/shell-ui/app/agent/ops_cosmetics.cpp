// cosmetics.remove_copy (FW-COSMETICS 3.6): the Cosmetics panel's Remove copy. One undo step removes the copy, every
// display pick that shows it and its record, the same body the 0.2 copy's remover runs (design 2.7 rule 3).
#include <string>
#include <string_view>

#include <ui/controller.hpp>
#include <ui/cosmetic_display.hpp>

#include "agent/json_util.hpp"
#include "agent/op_registry.hpp"

namespace echo::agent {
namespace {

constexpr std::string_view kPrefix = "reward:";

Result<OpResult> run_remove_copy(OpContext& ctx, const Json& args) {
    if (!args["item"].is_string()) return failed("E_ARGS", R"(cosmetics.remove_copy: {"item":"reward:<copy name>"})");
    std::string_view name = args["item"].as_string();
    if (name.starts_with(kPrefix)) name.remove_prefix(kPrefix.size());
    for (const ui::RewardCopy& copy : ui::reward_copies(ctx.shell.document())) {
        if (copy.name != name) continue;
        OpResult result;
        result.removed = {std::string(kPrefix) + copy.name};
        return settle(ui::remove_reward_copy(ctx.shell, copy.key), std::move(result));
    }
    return failed("E_TARGET_UNKNOWN", "cosmetics.remove_copy: \"" + std::string(name) +
                                          "\" is none of this map's copies; find {kinds:[\"reward_item\"], where:{copy:true}} lists them");
}

const bool registered = [] {
    OpDef remove;
    remove.name      = "cosmetics.remove_copy";
    remove.signature = "cosmetics.remove_copy {item}";
    remove.summary   = "Map settings > Players, Remove copy: removes one of this map's copied cosmetics, takes it off every display "
                       "that shows it (those slots go back to the game's item) and drops its record, as one undo step.";
    remove.examples  = {R"({"op":"cosmetics.remove_copy","item":"reward:mymap/fw_cosmetics/1"})"};
    remove.deletes   = true;
    remove.run       = run_remove_copy;
    register_op(std::move(remove));
    return true;
}();

}  // namespace
}  // namespace echo::agent
