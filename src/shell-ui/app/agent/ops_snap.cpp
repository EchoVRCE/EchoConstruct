// snap.options: the Placement options (random turn and size, align to surface) for the assistant. They are view
// state, never in the document, so the op is not an undo step.
#include <algorithm>
#include <string>
#include <utility>

#include "../placement_vary.hpp"
#include "json_util.hpp"
#include "op_registry.hpp"

namespace echo::agent {
namespace {

Json options_json(const shell::PlacementVary& v) {
    Json out = Json::object();
    out.set("random_turn", v.random_turn);
    out.set("turn_step_deg", static_cast<double>(v.turn_step_deg));
    out.set("random_size", v.random_size);
    out.set("size_min", static_cast<double>(v.size_min));
    out.set("size_max", static_cast<double>(v.size_max));
    out.set("align_to_surface", v.align_to_surface);
    return out;
}

Result<OpResult> run_snap_options(OpContext& ctx, const Json& args) {
    shell::PlacementVary next = shell::placement_vary_state();
    const auto flag = [&](const char* key, bool& field) -> bool {
        const Json* value = args.find(key);
        if (value == nullptr) return true;
        if (!value->is_bool()) return false;
        field = value->as_bool();
        return true;
    };
    const auto number = [&](const char* key, float& field, float lo, float hi) -> bool {
        const Json* value = args.find(key);
        if (value == nullptr) return true;
        if (!value->is_number()) return false;
        field = std::clamp(static_cast<float>(value->as_number()), lo, hi);
        return true;
    };
    if (!flag("random_turn", next.random_turn) || !flag("random_size", next.random_size) || !flag("align_to_surface", next.align_to_surface)) {
        return failed("E_ARGS", "snap.options: random_turn, random_size and align_to_surface are true or false");
    }
    if (!number("turn_step_deg", next.turn_step_deg, 0.f, 180.f) || !number("size_min", next.size_min, 0.01f, 100.f)
        || !number("size_max", next.size_max, 0.01f, 100.f)) {
        return failed("E_ARGS", "snap.options: turn_step_deg, size_min and size_max are numbers");
    }
    OpResult result;
    if (next.size_min > next.size_max) {
        std::swap(next.size_min, next.size_max);
        result.warnings.push_back("snap.options: size_min was larger than size_max, so the two were swapped");
    }
    if (!ctx.dry_run) shell::placement_vary_state() = next;
    result.value_json = options_json(next).dump();
    return result;
}

const bool registered = [] {
    OpDef options;
    options.name      = "snap.options";
    options.signature = "snap.options {random_turn?, turn_step_deg?, random_size?, size_min?, size_max?, align_to_surface?}";
    options.summary   = "Sets the Placement options props are dropped with: a random turn (in turn_step_deg steps, 0 = any angle), "
                        "a random size between size_min and size_max, and their up axis on the surface. Returns all of them.";
    options.examples  = {R"({"op":"snap.options","random_turn":true,"turn_step_deg":90})",
                         R"({"op":"snap.options","random_size":true,"size_min":0.8,"size_max":1.2,"align_to_surface":true})"};
    options.undoable  = false;
    options.run       = run_snap_options;
    register_op(std::move(options));
    return true;
}();

}  // namespace
}  // namespace echo::agent
