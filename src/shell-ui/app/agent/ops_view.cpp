// W2 SCENE: the Scene list's filters, Select similar, groups and camera bookmarks for the assistant. Groups and
// bookmarks are editor-side project state (ui/scene_groups.hpp), not level edits: these ops make no undo step,
// and a dry run reports what it would do without doing it.
#include <algorithm>
#include <charconv>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <echo/foundation/id_name.hpp>
#include <echo/foundation/work_counters.hpp>
#include <echo/renderer/camera.hpp>
#include <ui/rulers.hpp>
#include <ui/scene_groups.hpp>

#include "framed_view.hpp"
#include "json_util.hpp"
#include "op_registry.hpp"
#include "row_source.hpp"

namespace echo::agent {
namespace {

Result<OpResult> refused_from(const Status& status) {
    for (const Diagnostic& d : status.diagnostics()) {
        if (d.severity == Severity::Blocking) return failed(d.code, d.message);
    }
    return failed("E_ARGS", "refused");
}

Json handles_json(const ui::EditorController& c, const std::vector<ActorId>& ids, std::size_t max = 200) {
    Json out = Json::array();
    for (ActorId id : ids) {
        if (out.size() >= max) break;
        if (const model::Actor* actor = model::find_actor(c.document(), id)) out.push(Json(handle_of(*actor)));
    }
    return out;
}

Result<std::vector<ActorId>> targets(OpContext& ctx, const Json& args, const char* key) {
    const Json ids = args.find(key) ? args[key] : Json(std::string("$sel"));
    Result<std::vector<std::string>> resolved = resolve_targets(ctx, ids);
    if (!resolved.ok()) return std::vector<Diagnostic>(resolved.diagnostics().begin(), resolved.diagnostics().end());
    return live_actors(ctx, resolved.value());
}

void select(OpContext& ctx, const std::vector<ActorId>& ids) {
    if (ctx.dry_run) return;
    ctx.shell.select(ids, ui::SelectMode::Replace);
    ctx.scope.keep_selection();
}

std::optional<std::size_t> slot_arg(const Json& args) {
    if (!args["slot"].is_number()) return std::nullopt;
    const double slot = args["slot"].as_number();
    if (slot < 1 || slot > static_cast<double>(ui::kBookmarkSlots) || slot != static_cast<double>(static_cast<int>(slot))) return std::nullopt;
    return static_cast<std::size_t>(slot) - 1;
}

std::string text_arg(const Json& args, const char* key) { return args[key].is_string() ? args[key].as_string() : std::string(); }

Result<OpResult> run_group(OpContext& ctx, const Json& args) {
    Result<std::vector<ActorId>> ids = targets(ctx, args, "ids");
    if (!ids.ok()) return failed_from(ids);
    OpResult result;
    result.resolved = static_cast<u32>(ids.value().size());
    std::string name = text_arg(args, "name");
    if (!ctx.dry_run) {
        Result<std::string> made = ui::make_group(ctx.shell, ids.value(), name);
        if (!made.ok()) return failed_from(made);
        for (const Diagnostic& d : made.diagnostics()) result.warnings.push_back(d.message);
        name = made.value();
    }
    Json value = Json::object();
    value.set("name", name);
    value.set("members", Json(static_cast<u64>(ids.value().size())));
    result.value_json = value.dump();
    return result;
}

Result<OpResult> run_ungroup(OpContext& ctx, const Json& args) {
    const std::string name = text_arg(args, "name");
    if (name.empty()) return failed("E_ARGS", "scene.ungroup: give the group's `name` (scene.list lists them)");
    if (!ctx.dry_run) {
        const Status removed = ui::remove_group(ctx.shell, name);
        if (!removed.ok()) return refused_from(removed);
    }
    return OpResult{};
}

Result<OpResult> run_select_group(OpContext& ctx, const Json& args) {
    const std::string name = text_arg(args, "name");
    const auto&       groups = ui::scene_data(ctx.shell).groups;
    if (std::ranges::find(groups, name, &ui::SceneGroup::name) == groups.end()) {
        return failed("E_TARGET_UNKNOWN", "scene.select_group: no group is named \"" + name + "\" (scene.list lists them)");
    }
    const std::vector<ActorId> ids = ui::group_members(ctx.shell, name);
    select(ctx, ids);
    OpResult result;
    result.resolved = static_cast<u32>(ids.size());
    return result;
}

Result<OpResult> run_similar(OpContext& ctx, const Json& args) {
    const std::string by = args.find("by") ? text_arg(args, "by") : std::string("type");
    if (by != "type" && by != "material") return failed("E_ARGS", "scene.similar: `by` is type or material");
    Result<std::vector<ActorId>> of = targets(ctx, args, "ids");
    if (!of.ok()) return failed_from(of);
    const std::vector<ActorId> ids = ui::similar_actors(ctx.shell, of.value(), by == "material" ? ui::SimilarBy::Material : ui::SimilarBy::Type);
    select(ctx, ids);
    OpResult result;
    result.resolved = static_cast<u32>(ids.size());
    Json value = Json::object();
    value.set("count", Json(static_cast<u64>(ids.size())));
    value.set("ids", handles_json(ctx.shell, ids));
    result.value_json = value.dump();
    return result;
}

Result<OpResult> run_find(OpContext& ctx, const Json& args) {
    ui::SceneQuery query;
    if (args.find("preset")) {
        const std::string preset = text_arg(args, "preset");
        if (preset == "gameplay") query.roles = ui::kRoleGameplay;
        else if (preset == "lights") query.roles = ui::kRoleLight;
        else if (preset == "sounds") query.roles = ui::kRoleSound;
        else if (preset != "all") return failed("E_ARGS", "scene.find: `preset` is all, gameplay, lights or sounds");
    }
    if (args.find("material")) {
        const std::string text = text_arg(args, "material");
        u64               material = 0;
        const char*       begin = text.data() + (text.starts_with("0x") ? 2 : 0);
        if (std::from_chars(begin, text.data() + text.size(), material, 16).ec != std::errc{} || material == 0) {
            return failed("E_ARGS", "scene.find: `material` is the material's 0x<hex> name (ec_read scene rows list it)");
        }
        query.material = material;
    }
    if (args.find("kind")) {
        const std::string kind = text_arg(args, "kind");
        for (std::size_t k = 0; k < ui::kActorKindCount; ++k) {
            if (ui::actor_kind_key(static_cast<ui::ActorKind>(k)) == kind) query.kind = static_cast<ui::ActorKind>(k);
        }
        if (!query.kind) return failed("E_ARGS", "scene.find: `kind` is a kind key such as static_mesh, prop or gameplay");
    }
    const std::vector<ActorId> ids = ui::find_actors(ctx.shell, query);
    if (args["select"].as_bool(false)) select(ctx, ids);
    OpResult result;
    result.resolved = static_cast<u32>(ids.size());
    Json value = Json::object();
    value.set("count", Json(static_cast<u64>(ids.size())));
    value.set("ids", handles_json(ctx.shell, ids));
    result.value_json = value.dump();
    return result;
}

Result<OpResult> run_bookmark(OpContext& ctx, const Json& args) {
    const std::optional<std::size_t> slot = slot_arg(args);
    if (!slot) return failed("E_ARGS", "scene.bookmark: `slot` is 1 to 9");
    std::optional<ui::CameraPose> pose = ui::viewport_camera(ctx.shell);
    if (args.find("at")) {
        Vec3 eye{};
        if (!read_vec3(args["at"], eye)) return failed("E_ARGS", "scene.bookmark: `at` is [x,y,z]");
        pose = ui::CameraPose{eye, pose ? pose->yaw : 0.f, pose ? pose->pitch : 0.f, pose ? pose->speed : 8.f};
    }
    if (!pose) return failed("E_ARGS", "scene.bookmark: the viewport has not drawn yet; give `at` [x,y,z]");
    if (args["yaw"].is_number()) pose->yaw = static_cast<f32>(args["yaw"].as_number());
    if (args["pitch"].is_number()) pose->pitch = static_cast<f32>(args["pitch"].as_number());
    if (args["speed"].is_number()) pose->speed = static_cast<f32>(args["speed"].as_number());
    if (!ctx.dry_run) {
        const Status saved = ui::set_bookmark(ctx.shell, *slot, *pose, text_arg(args, "name"));
        if (!saved.ok()) return refused_from(saved);
    }
    return OpResult{};
}

Result<OpResult> run_go(OpContext& ctx, const Json& args) {
    const std::optional<std::size_t> slot = slot_arg(args);
    if (!slot) return failed("E_ARGS", "scene.go: `slot` is 1 to 9");
    if (!ui::scene_data(ctx.shell).bookmarks[*slot].set) return failed("E_TARGET_UNKNOWN", "scene.go: that bookmark is empty (scene.list lists them)");
    if (!ctx.dry_run) {
        const Status jumped = ui::request_bookmark_jump(ctx.shell, *slot);
        if (!jumped.ok()) return refused_from(jumped);
    }
    return OpResult{};
}

Result<OpResult> run_eyes(OpContext& ctx, const Json& args) {
    if (args.find("on") && !args["on"].is_bool()) return failed("E_ARGS", "view.eyes: `on` is true or false");
    if (args["on"].is_bool() && !args["on"].as_bool()) {
        if (!ctx.dry_run) ui::request_player_eyes({.leave = true});
        return OpResult{};
    }
    std::optional<ActorId> chosen;
    if (args.find("id")) {
        const Result<std::vector<ActorId>> ids = targets(ctx, args, "id");
        if (!ids.ok()) return failed_from(ids);
        if (ids.value().size() != 1) return failed("E_ARGS", "view.eyes: `id` names one spawn point");
        chosen = ids.value().front();
    }
    const ui::PlayerEyesChoice choice = ui::player_eyes_at(ctx.shell, chosen, !ctx.dry_run);
    if (!choice.eyes) return failed("E_TARGET_UNKNOWN", "view.eyes: " + choice.refusal);
    if (!ctx.dry_run) ui::request_player_eyes({.leave = false, .eyes = *choice.eyes});
    Json value = Json::object();
    if (const model::Actor* spawn = model::find_actor(ctx.shell.document(), choice.eyes->spawn)) value.set("spawn", Json(handle_of(*spawn)));
    value.set("eye", vec_json(choice.eyes->eye));
    value.set("yaw_deg", num(choice.eyes->yaw * 57.29578));
    value.set("fov_deg", num(choice.eyes->fovy * 57.29578));
    value.set("approximate", Json(true));
    OpResult result;
    result.value_json = value.dump();
    return result;
}

Result<OpResult> run_rename_bookmark(OpContext& ctx, const Json& args) {
    const std::optional<std::size_t> slot = slot_arg(args);
    if (!slot) return failed("E_ARGS", "scene.rename_bookmark: `slot` is 1 to 9");
    if (!ctx.dry_run) {
        const Status renamed = ui::rename_bookmark(ctx.shell, *slot, text_arg(args, "name"));
        if (!renamed.ok()) return refused_from(renamed);
    }
    return OpResult{};
}

Result<OpResult> run_list(OpContext& ctx, const Json&) {
    const ui::SceneProjectData& data = ui::scene_data(ctx.shell);
    Json groups = Json::array();
    for (const ui::SceneGroup& group : data.groups) {
        Json g = Json::object();
        g.set("name", group.name);
        g.set("ids", handles_json(ctx.shell, ui::group_members(ctx.shell, group.name)));
        groups.push(std::move(g));
    }
    Json bookmarks = Json::array();
    for (std::size_t slot = 0; slot < data.bookmarks.size(); ++slot) {
        const ui::CameraBookmark& b = data.bookmarks[slot];
        if (!b.set) continue;
        Json j = Json::object();
        j.set("slot", Json(static_cast<u64>(slot + 1)));
        j.set("name", b.name);
        j.set("at", vec_json(b.pose.eye));
        j.set("yaw", num(b.pose.yaw, 3));
        j.set("pitch", num(b.pose.pitch, 3));
        bookmarks.push(std::move(j));
    }
    Json value = Json::object();
    value.set("groups", std::move(groups));
    value.set("bookmarks", std::move(bookmarks));
    OpResult result;
    result.value_json = value.dump();
    return result;
}

std::optional<FramedView> g_framed_view;

// The names the chip shows: the first three, then a count.
std::string framed_names(const std::vector<std::string>& names) {
    std::string out;
    for (std::size_t i = 0; i < names.size() && i < 3; ++i) out += (i == 0 ? "" : ", ") + names[i];
    if (names.size() > 3) out += " +" + std::to_string(names.size() - 3) + " more";
    return out;
}

// The batch's own post-state gives the boxes, so an object moved earlier in the batch is framed where it ends up.
Result<OpResult> run_frame(OpContext& ctx, const Json& args) {
    Result<std::vector<ActorId>> ids = targets(ctx, args, "ids");
    if (!ids.ok()) return failed_from(ids);
    const SceneSnapshot&       snap = ctx.current();
    const ui::ActorVisibility& seen = ctx.shell.visibility();
    std::optional<Aabb>        box;
    std::vector<std::string>   names;
    Json                       framed = Json::array();
    for (ActorId id : ids.value()) {
        const model::Actor*      actor = model::find_actor(ctx.shell.document(), id);
        const std::optional<u32> at    = actor ? snap.find_handle(handle_of(*actor)) : std::nullopt;
        if (!at) continue;
        const ActorRow& row = snap.row(*at);
        box = box ? Aabb{{std::min(box->lo.x, row.bounds.lo.x), std::min(box->lo.y, row.bounds.lo.y), std::min(box->lo.z, row.bounds.lo.z)},
                         {std::max(box->hi.x, row.bounds.hi.x), std::max(box->hi.y, row.bounds.hi.y), std::max(box->hi.z, row.bounds.hi.z)}}
                  : row.bounds;
        const bool  unnamed = row.name.empty();
        std::string name    = unnamed && perf::mutant("f6a1-frame-handle") ? row.handle
                              : unnamed                                ? foundation::id_name(row.nodeid, foundation::IdKind::Actor)
                                                                       : row.name;
        if (seen.hidden_tree.contains(static_cast<u32>(id))) name += " (hidden)";
        names.push_back(std::move(name));
        framed.push(Json(row.handle));
    }
    if (!box) return failed("E_TARGET_UNKNOWN", "view.frame: none of the ids is an object in the level");
    const std::optional<ui::CameraPose> back = ui::viewport_camera(ctx.shell);
    render::FlyCamera                   camera;
    camera.frame(*box, 16.f / 9.f);   // the aspect frame_selection falls back to before the viewport has a size
    const ui::CameraPose pose{camera.eye, camera.yaw, camera.pitch, back ? back->speed : camera.speed};
    const std::string    what = framed_names(names);
    if (!ctx.dry_run) {
        if (const Status jumped = ui::request_camera_pose(ctx.shell, pose); !jumped.ok()) return refused_from(jumped);
        if (!g_mutant_ops6_frame_no_chip) g_framed_view = FramedView{what, back};
    }
    OpResult result;
    result.resolved = static_cast<u32>(framed.size());
    Json value = Json::object();
    value.set("framed", std::move(framed));
    value.set("names", what);
    value.set("at", vec_json(pose.eye));
    result.value_json = value.dump();
    return result;
}

void add_op(std::string name, std::string signature, std::string summary, std::string example,
            Result<OpResult> (*run)(OpContext&, const Json&)) {
    OpDef op;
    op.name      = std::move(name);
    op.signature = std::move(signature);
    op.summary   = std::move(summary);
    op.examples  = {std::move(example)};
    op.undoable  = false;
    op.run       = run;
    register_op(std::move(op));
}

const bool registered = [] {
    add_op("scene.group", "scene.group {ids?, name?}",
           "Groups the objects (default the selection) under a name (default Group N), as More > Put in a new folder does. "
           "An object is in one group at most. Kept with the project, never exported; no undo step.",
           R"({"op":"scene.group","ids":"$sel","name":"Blue base"})", run_group);
    add_op("scene.ungroup", "scene.ungroup {name}", "Forgets a group; its objects stay where they are.",
           R"({"op":"scene.ungroup","name":"Blue base"})", run_ungroup);
    add_op("scene.select_group", "scene.select_group {name}", "Selects a group's objects, as clicking it under Groups in the Scene does.",
           R"({"op":"scene.select_group","name":"Blue base"})", run_select_group);
    add_op("scene.similar", "scene.similar {ids?, by?:\"type\"|\"material\"}",
           "Selects every object like the targets (default the selection): the same kind and model, or sharing a material. Returns the ids.",
           R"({"op":"scene.similar","by":"material"})", run_similar);
    add_op("scene.find", "scene.find {preset?:\"gameplay\"|\"lights\"|\"sounds\", material?:\"0x<hex>\", kind?, select?}",
           "The Scene list's filters: objects with the preset's role, drawing the material and of the kind. Returns the count and up to 200 "
           "ids; select:true selects them.",
           R"({"op":"scene.find","preset":"gameplay","select":true})", run_find);
    add_op("scene.bookmark", "scene.bookmark {slot:1-9, name?, at?:[x,y,z], yaw?, pitch?, speed?}",
           "Saves a camera bookmark (Ctrl+1..9 over the viewport): the viewport's view, or `at` with yaw and pitch in radians. Kept with the "
           "project.",
           R"({"op":"scene.bookmark","slot":1,"name":"Blue goal"})", run_bookmark);
    add_op("scene.go", "scene.go {slot:1-9}", "Moves the viewport camera to a bookmark on its next frame, as pressing 1..9 does.",
           R"({"op":"scene.go","slot":1})", run_go);
    add_op("view.frame", "view.frame {ids?}",
           "Moves the viewport camera to fit the objects (default the selection) on its next frame, as F does, and shows the chip "
           "\"The assistant framed: <names>\" with Back to the view before. Hidden objects are framed too and named \"(hidden)\".",
           R"({"op":"view.frame","ids":["<handle>","<handle 2>"]})", run_frame);
    add_op("view.eyes", "view.eyes {id?, on?}",
           "Moves the viewport camera to a spawn point at a standing player's eye height (about 1.6 m), looking the way the spawn "
           "faces, with a headset's field of view (about 90 degrees), as Camera > Player's eyes does. Both numbers are approximate: estimates, not read from the game. `id` is the spawn point; without "
           "it each call visits the next spawn point in level order. on:false goes back to the view and field of view from "
           "before. Returns the spawn, eye, yaw_deg and fov_deg. Editor view only.",
           R"({"op":"view.eyes","id":"<handle>"})", run_eyes);
    add_op("scene.rename_bookmark", "scene.rename_bookmark {slot:1-9, name}", "Renames a camera bookmark.",
           R"({"op":"scene.rename_bookmark","slot":1,"name":"Blue goal"})", run_rename_bookmark);
    add_op("scene.list", "scene.list {}", "The project's groups (name, ids) and camera bookmarks (slot, name, at, yaw, pitch).",
           R"({"op":"scene.list"})", run_list);
    return true;
}();

}  // namespace

void note_framed_view(FramedView framed) { g_framed_view = std::move(framed); }
std::optional<FramedView> take_framed_view() { return std::exchange(g_framed_view, std::nullopt); }

}  // namespace echo::agent
