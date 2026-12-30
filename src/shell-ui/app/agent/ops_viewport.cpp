// The viewport's View > Top / Front / Side / Perspective and Edit > Select similar, for the assistant. Neither
// changes the level, so neither is an undo step.
#include "ops_viewport.hpp"

#include <string>
#include <ui/controller.hpp>
#include "../select_similar.hpp"
#include "json_util.hpp"
#include "op_registry.hpp"

namespace echo::agent {
namespace {

CameraViewRequest g_camera_view_request = CameraViewRequest::None;

Result<OpResult> run_camera_view(OpContext&, const Json& args) {
    const std::string view = args["view"].is_string() ? args["view"].as_string() : std::string();
    CameraViewRequest request = CameraViewRequest::None;
    if (view == "top") request = CameraViewRequest::Top;
    else if (view == "front") request = CameraViewRequest::Front;
    else if (view == "side") request = CameraViewRequest::Side;
    else if (view == "perspective") request = CameraViewRequest::Perspective;
    else return failed("E_ARGS", "camera.view: `view` is top, front, side or perspective");
    g_camera_view_request = request;
    return OpResult{};
}

Result<OpResult> run_select_similar(OpContext& ctx, const Json& args) {
    std::vector<ActorId> from;
    if (args.find("id") || args.find("ids")) {
        Result<std::vector<std::string>> targets = resolve_targets(ctx, targets_of(args));
        if (!targets.ok()) return failed_from(targets);
        Result<std::vector<ActorId>> live = live_actors(ctx, targets.value());
        if (!live.ok()) return failed_from(live);
        from = std::move(live.value());
    } else {
        const std::span<const ActorId> selected = ctx.shell.selection().actors();
        from.assign(selected.begin(), selected.end());
    }
    if (from.empty()) return failed("E_ARGS", "select.similar: nothing is selected; give `id` or `ids`, or select first");
    std::vector<const model::Document*> other_levels;
    for (const ui::LevelLayer& layer : ctx.shell.session().layers()) other_levels.push_back(layer.doc.get());
    const shell::SimilarObjects found = shell::similar_objects(ctx.shell.document(), from, other_levels);
    ctx.shell.select(found.own, ui::SelectMode::Replace);
    ctx.scope.keep_selection();
    OpResult result;
    result.resolved = static_cast<u32>(found.own.size());
    if (found.in_other_levels != 0) {
        result.warnings.push_back("select.similar: " + std::to_string(found.in_other_levels) + " more in the other loaded levels, which are read-only");
    }
    return result;
}

const bool registered = [] {
    OpDef view;
    view.name      = "camera.view";
    view.signature = "camera.view {view: \"top\"|\"front\"|\"side\"|\"perspective\"}";
    view.summary   = "Switches the viewport to a flat top, front or side view of the selection (or the level), or back to perspective.";
    view.examples  = {R"({"op":"camera.view","view":"top"})"};
    view.undoable  = false;
    view.run       = run_camera_view;
    register_op(std::move(view));

    OpDef similar;
    similar.name      = "select.similar";
    similar.signature = "select.similar {id|ids?}";
    similar.summary   = "Selects every object of the open level that uses the same model (or, without one, the same parts) as the targets or the selection.";
    similar.examples  = {R"({"op":"select.similar","id":"<handle>"})"};
    similar.undoable  = false;
    similar.run       = run_select_similar;
    register_op(std::move(similar));
    return true;
}();

}  // namespace

CameraViewRequest take_camera_view_request() noexcept {
    const CameraViewRequest request = g_camera_view_request;
    g_camera_view_request = CameraViewRequest::None;
    return request;
}

}  // namespace echo::agent
