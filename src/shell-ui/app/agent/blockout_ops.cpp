// Blockout shapes for the assistant: create {from:{blockout:{...}}} is Add > Blockout, and blockout.set is the
// Inspector's Blockout section. Both go through ui/blockout.hpp, so a shape is the same model either way.
#include <algorithm>
#include <cmath>
#include <optional>
#include <string>

#include <ui/blockout.hpp>
#include <ui/controller.hpp>

#include "json_util.hpp"
#include "op_registry.hpp"
#include "row_source.hpp"

namespace echo::agent {
namespace {

constexpr const char* kFields = "{shape, size?:[w,h,d], steps?, segments?, opening?:[w,h], snap?}";

// Applies the fields `j` gives over `p`. A message names the first bad field.
std::optional<std::string> read_blockout_fields(const Json& j, ui::BlockoutParams& p) {
    if (!j.is_object()) return std::string("blockout is an object ") + kFields;
    const Json& shape = j["shape"];
    if (!shape.is_null()) {
        const std::optional<ui::BlockoutShape> parsed = shape.is_string() ? ui::parse_blockout_shape(shape.as_string()) : std::nullopt;
        if (!parsed) return "shape is box, ramp, stairs, cylinder, wedge, floor or arch";
        p.shape = *parsed;
    }
    if (!j["size"].is_null() && !read_vec3(j["size"], p.size)) return "size is [width, height, depth] in metres";
    const auto count = [&j](const char* key, u32& out) {
        const Json& v = j[key];
        if (v.is_null()) return true;
        if (!v.is_number() || !(v.as_number() >= 1.0)) return false;
        out = static_cast<u32>(std::lround(std::min(v.as_number(), 1e6)));
        return true;
    };
    if (!count("steps", p.steps)) return "steps is a whole number from 1";
    if (!count("segments", p.segments)) return "segments is a whole number from 3";
    const Json& opening = j["opening"];
    if (!opening.is_null()) {
        if (!opening.is_array() || opening.size() != 2 || !opening[std::size_t{0}].is_number() || !opening[1].is_number()) {
            return "opening is [width, height] in metres";
        }
        p.opening_width = static_cast<f32>(opening[std::size_t{0}].as_number());
        p.opening_height = static_cast<f32>(opening[1].as_number());
    }
    const Json& snap = j["snap"];
    if (!snap.is_null()) {
        if (!snap.is_number() || !(snap.as_number() > 0.0)) return "snap is the grid step in metres";
        p = ui::snap_blockout(p, static_cast<f32>(snap.as_number()));
    }
    p = ui::clamp_blockout(p);
    return std::nullopt;
}

Json params_json(const std::string& name, const ui::BlockoutParams& p) {
    Json out = Json::object();
    out.set("model", name);
    out.set("shape", std::string(ui::blockout_shape_name(p.shape)));
    out.set("size", vec_json(p.size, 3));
    if (p.shape == ui::BlockoutShape::Stairs) out.set("steps", num(p.steps, 0));
    if (p.shape == ui::BlockoutShape::Cylinder || p.shape == ui::BlockoutShape::Arch) out.set("segments", num(p.segments, 0));
    if (p.shape == ui::BlockoutShape::Arch) {
        Json opening = Json::array();
        opening.push(num(p.opening_width, 3));
        opening.push(num(p.opening_height, 3));
        out.set("opening", std::move(opening));
    }
    return out;
}

Result<OpResult> run_blockout_source(OpContext& ctx, const Json& from, const Trs& at) {
    const Json& shape = from.is_object() ? from["shape"] : from;
    const std::optional<ui::BlockoutShape> parsed = shape.is_string() ? ui::parse_blockout_shape(shape.as_string()) : std::nullopt;
    if (!parsed) return failed("E_ARGS", "create: from.blockout needs shape: box, ramp, stairs, cylinder, wedge, floor or arch");
    ui::BlockoutParams p = ui::default_blockout(*parsed);
    if (from.is_object()) {
        if (const std::optional<std::string> bad = read_blockout_fields(from, p)) return failed("E_ARGS", "create: " + *bad);
    }
    const std::size_t before = ctx.shell.document().actors.size();
    const Status status = ui::add_blockout(ctx.shell, p, at);
    OpResult result;
    for (std::size_t i = before; i < ctx.shell.document().actors.size(); ++i) result.added.push_back(handle_of(ctx.shell.document().actors[i]));
    if (status.ok() && !result.added.empty()) {
        if (const std::optional<ui::PlacedBlockout> placed = ui::blockout_of(ctx.shell, ctx.shell.document().actors[before].id)) {
            result.value_json = params_json(placed->name, placed->params).dump();
        }
    }
    return settle(status, std::move(result));
}

Result<OpResult> run_blockout_set(OpContext& ctx, const Json& args) {
    Result<std::vector<std::string>> targets = resolve_targets(ctx, targets_of(args), 1);
    if (!targets.ok()) return failed_from(targets);
    if (targets.value().size() != 1) return failed("E_SELECTOR_NOT_SINGLE", "blockout.set: `id` names exactly one object");
    const Result<std::vector<ActorId>> live = live_actors(ctx, targets.value());
    if (!live.ok()) return failed_from(live);
    const std::optional<ui::PlacedBlockout> placed = ui::blockout_of(ctx.shell, live.value().front());
    if (!placed) return failed("E_ARGS", "blockout.set: " + targets.value().front() + " is not a blockout shape (create one with from:{blockout:{shape}})");
    ui::BlockoutParams p = placed->params;
    if (const std::optional<std::string> bad = read_blockout_fields(args, p)) return failed("E_ARGS", "blockout.set: " + *bad);
    OpResult result;
    result.changed.assign(targets.value().begin(), targets.value().end());
    result.value_json = params_json(placed->name, p).dump();
    return settle(ui::set_blockout(ctx.shell, placed->name, p), std::move(result));
}

const bool registered = [] {
    CreateSource source;
    source.key       = "blockout";
    source.signature = std::string("create {from:{blockout:") + kFields + "}, at}";
    source.summary   = "Add > Blockout: a box, ramp, stairs, cylinder, wedge, floor or arch the editor builds, standing on `at`. It "
                       "is an imported model with Block All collision, the default material and lightmap UVs, so it bakes and "
                       "exports like one. Omitted fields take the shape's defaults; snap rounds sizes to that grid.";
    source.examples  = {R"({"op":"create","from":{"blockout":{"shape":"stairs","size":[2,1.5,3],"steps":6}},"at":[0,0,4],"as":"$s"})",
                        R"({"op":"create","from":{"blockout":{"shape":"box"}},"at":[2,0,0]})"};
    source.run       = run_blockout_source;
    register_create_source(std::move(source));

    OpDef set;
    set.name      = "blockout.set";
    set.signature = std::string("blockout.set {id, ") + std::string(kFields).substr(1);
    set.summary   = "Details' Blockout section: changes a blockout shape's shape, size, steps, segments or arch opening. The "
                    "mesh is rebuilt for every copy as one undo step, keeping its material, collision and place. value holds the "
                    "parameters it now has; with no field given it changes nothing and reports them.";
    set.examples  = {R"({"op":"blockout.set","id":"$s","size":[2,2,4],"steps":10})", R"({"op":"blockout.set","id":"$b","shape":"ramp"})"};
    set.run       = run_blockout_set;
    register_op(std::move(set));
    return true;
}();

}  // namespace
}  // namespace echo::agent
