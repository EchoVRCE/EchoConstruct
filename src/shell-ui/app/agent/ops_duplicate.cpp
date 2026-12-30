// CDN E5: resource.duplicate, the agent's route to Duplicate asset (the GUI's material list item maps to it).
#include <charconv>
#include <string>
#include <string_view>

#include <ui/duplicate_asset.hpp>

#include "op_registry.hpp"

namespace echo::agent {
namespace {

std::optional<model::ResourceKind> kind_of(std::string_view text) {
    if (text == "texture") return model::ResourceKind::Texture;
    if (text == "material") return model::ResourceKind::Material;
    if (text == "material_edit") return model::ResourceKind::MaterialEdit;
    return std::nullopt;
}

std::optional<u64> hex_of(std::string_view text) {
    if (text.starts_with("0x") || text.starts_with("0X")) text.remove_prefix(2);
    u64 value = 0;
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), value, 16);
    if (text.empty() || ec != std::errc{} || end != text.data() + text.size()) return std::nullopt;
    return value;
}

Result<OpResult> refused(std::string message) {
    return Result<OpResult>(std::vector<Diagnostic>{{Severity::Blocking, "OP.ARGS", std::move(message), "resource.duplicate", {}}});
}

Result<OpResult> run_duplicate(OpContext& ctx, const Json& args) {
    const std::optional<model::ResourceKind> kind = kind_of(args["kind"].as_string());
    const std::optional<u64>                 name = hex_of(args["name"].as_string());
    if (!kind) return refused("kind is texture, material or material_edit");
    if (!name) return refused("name is the asset's 16-digit hex key");
    const Result<ResourceId> copy = ui::duplicate_asset_by_key(ctx.shell, *kind, *name);
    if (!copy.has_value()) return failed_from(copy);
    OpResult result;
    result.value_json = "{\"resource\":" + std::to_string(static_cast<u32>(copy.value())) + "}";
    return result;
}

const bool registered = [] {
    OpDef duplicate;
    duplicate.name      = "resource.duplicate";
    duplicate.signature = "resource.duplicate {kind, name}";
    duplicate.summary   = "Duplicate asset: gives the map its own copy of a game texture or material it holds, under the map's own name, "
                          "re-points the map's uses and marks the copy derived_from the game's asset, one undo step. A second call "
                          "returns the existing copy. DUP.* codes name what it cannot re-point.";
    duplicate.examples  = {R"({"op":"resource.duplicate","kind":"material","name":"0123456789abcdef"})"};
    duplicate.run       = run_duplicate;
    register_op(std::move(duplicate));
    return true;
}();

}  // namespace
}  // namespace echo::agent
