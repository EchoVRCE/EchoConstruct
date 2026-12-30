// FWR-11 for the assistant: origins.rebuild, the File menu's "Rebuild origin records" (origin_rebuild_commands.cpp).
// Both run ui::rebuild_origin_records. It lives in echo_agent so every exe that links the agent registers it.
#include <string>
#include <utility>

#include <ui/origin_rebuild.hpp>

#include "op_registry.hpp"

namespace echo::agent {
namespace {

Result<OpResult> run_origins_rebuild(OpContext& ctx, const Json&) {
    if (ctx.dry_run) return OpResult{};
    Result<ui::OriginRebuildReport> rebuilt = ui::rebuild_origin_records(ctx.shell);
    if (!rebuilt.has_value()) return failed_from(rebuilt);
    const ui::OriginRebuildReport& r = rebuilt.value();
    OpResult result;
    result.warnings.push_back("PRJ.ORIGINS.REBUILT: " + r.text);
    std::string recognised;
    for (const ui::RecognisedFeature& feature : r.recognised) {
        recognised += (recognised.empty() ? "\"" : ",\"") + feature.gate + "\":" + std::to_string(feature.count);
    }
    result.value_json = "{\"kept\":" + std::to_string(r.kept) + ",\"recognised\":{" + recognised + "},\"unproven\":{\"objects\":"
                        + std::to_string(r.objects) + ",\"assets\":" + std::to_string(r.assets) + ",\"graphs\":"
                        + std::to_string(r.graphs) + "}}";
    return result;
}

const bool kRebuildOp = [] {
    OpDef op;
    op.name      = "origins.rebuild";
    op.signature = "origins.rebuild";
    op.summary   = "Rebuild origin records of a map whose records are damaged (PRJ.ORIGINS.REFUSED): fail closed, one undo "
                   "step, add-only. value.kept counts records restored from the map and its history; value.recognised "
                   "counts, per feature key, what that feature's recogniser found; value.unproven counts the objects, "
                   "assets and graphs the damaged record names with no known feature. The warning names them. "
                   "PRJ.ORIGINS.NO_RECOGNIZER: the history is incomplete and a feature has "
                   "no recogniser yet; nothing changed.";
    op.examples  = {R"({"op":"origins.rebuild"})"};
    op.run       = run_origins_rebuild;
    register_op(std::move(op));
    return true;
}();

}  // namespace
}  // namespace echo::agent
