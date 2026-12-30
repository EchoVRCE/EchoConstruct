// VZ6 (VISZONES 5.13): visibility zones for the assistant. A zone's name, mode, box and sees list, and an object's
// visibility rule, are registry fields (vis_zone, actor) that set_fields writes. Adding and deleting a zone are the
// ops here, each the Visibility panel's own author call and one undo step. The `visibility` read lists every zone,
// stock zones nobody edited included, the rules and, for one zone, what it sees and why.
#include <algorithm>
#include "vis_preview_read.hpp"
#include <set>
#include <string>
#include <unordered_map>
#include <vector>
#include <echo/persistence/vis_zones.hpp>
#include <ui/controller.hpp>
#include <ui/vis_rooms.hpp>
#include <ui/vis_zone_gizmos.hpp>
#include <ui/vis_zone_panel.hpp>
#include "json_util.hpp"
#include "op_registry.hpp"
#include "row_source.hpp"
#include "vis_handles.hpp"

namespace echo::agent {
namespace {

constexpr f32 kAroundPadM = 4.f;   // the panel's Add zone around the selection

std::optional<Vec3> vec3_arg(const Json& v) {
    if (!v.is_array() || v.size() != 3) return std::nullopt;
    for (std::size_t i = 0; i < 3; ++i)
        if (!v[i].is_number()) return std::nullopt;
    return Vec3{static_cast<f32>(v[std::size_t{0}].as_number()), static_cast<f32>(v[std::size_t{1}].as_number()),
                static_cast<f32>(v[std::size_t{2}].as_number())};
}

Status submit(OpContext& ctx, Result<persist::AuthoredCommand> cmd, const char* label) {
    if (!cmd.has_value()) return Status(std::vector<Diagnostic>(cmd.diagnostics().begin(), cmd.diagnostics().end()));
    return ctx.shell.submit_command(std::move(cmd.value()), label);
}

// zone.add {box:{pos, half}} | {around, pad_m?, tie?}, name?
Result<OpResult> run_zone_add(OpContext& ctx, const Json& args) {
    if (!args["name"].is_null() && !args["name"].is_string()) return failed("E_ARGS", "zone.add: `name` is text");
    const bool tie = args["tie"].as_bool();
    Obb box;
    std::vector<ActorNameHash> tied;
    std::vector<std::string>   tied_handles;
    if (args.find("around")) {
        Result<std::vector<std::string>> targets = resolve_targets(ctx, args["around"]);
        if (!targets.ok()) return failed_from(targets);
        const Result<std::vector<ActorId>> live = live_actors(ctx, targets.value());
        if (!live.ok()) return failed_from(live);
        std::vector<Vec3> points;
        for (ActorId id : live.value()) {
            const model::Actor* actor = model::find_actor(ctx.shell.document(), id);
            if (actor == nullptr) continue;
            points.push_back(actor->transform.pos);
            tied.push_back(actor->nodeid);
            tied_handles.push_back(handle_of(*actor));
        }
        const f32 pad = args["pad_m"].is_number() ? static_cast<f32>(args["pad_m"].as_number()) : kAroundPadM;
        const std::optional<Obb> around = ui::vis_zone_box_around(points, pad);
        if (!around) return failed("E_TARGET_UNKNOWN", "zone.add: `around` names no live object");
        box = *around;
    } else if (args["box"].is_object()) {
        const std::optional<Vec3> pos = vec3_arg(args["box"]["pos"]), half = vec3_arg(args["box"]["half"]);
        if (!pos || !half) return failed("E_ARGS", "zone.add: `box` is {pos:[x,y,z], half:[x,y,z]} in metres");
        box.pos = *pos, box.half = *half;
    } else {
        return failed("E_ARGS", "zone.add takes {box:{pos, half}} or {around: ids, pad_m?, tie?}");
    }
    if (tie && tied.empty()) return failed("E_ARGS", "zone.add: `tie` ties the objects named by `around`");

    std::set<model::VisZoneId> before;
    for (const model::VisUserZone& z : ctx.shell.document().vis_zones.user) before.insert(z.id);
    const char* label = tie ? "Add area as zone and tie" : "Add visibility zone";
    Status status = submit(ctx, tie ? ui::author_tie_to_new_zone(ctx.shell.document(), tied, box)
                                    : ui::author_new_vis_zone(ctx.shell.document(), box, label),
                           label);
    if (!status.ok()) return settle(status, {});
    const std::vector<model::VisUserZone>& user = ctx.shell.document().vis_zones.user;
    const auto added = std::ranges::find_if(user, [&before](const model::VisUserZone& z) { return !before.contains(z.id); });
    if (added == user.end()) return failed("E_INTERNAL", "zone.add: the zone step left no new zone");
    const model::VisZoneId id = added->id;
    if (args["name"].is_string()) status = submit(ctx, ui::author_vis_zone_name(ctx.shell.document(), id, args["name"].as_string()), "Rename visibility zone");
    OpResult result;
    result.added = {vis_zone_handle(id)};
    if (tie) result.changed.assign(tied_handles.begin(), tied_handles.end());
    return settle(status, std::move(result));
}

Result<OpResult> run_zone_delete(OpContext& ctx, const Json& args) {
    const std::optional<model::VisZoneId> id = args["id"].is_string() ? parse_zone_id(args["id"].as_string()) : std::nullopt;
    if (!id) return failed("E_ARGS", "zone.delete: `id` is vz:<hex> or vz:stock:<volume>, as ec_read visibility lists them");
    OpResult result;
    result.removed = {vis_zone_handle(*id)};
    const Status status = submit(ctx, persist::author_delete_vis_zone(ctx.shell.document(), *id, "Delete visibility zone"), "Delete visibility zone");
    if (status.ok() && ui::selected_vis_zone() == id) ui::select_vis_zone(std::nullopt);
    return settle(status, std::move(result));
}

// zone.pair {pairs:[[a, b], ...], state}
Result<OpResult> run_zone_pair(OpContext& ctx, const Json& args) {
    const std::string state = args["state"].is_string() ? args["state"].as_string() : std::string();
    if (state != "see" && state != "hide" && state != "derived") return failed("E_ARGS", "zone.pair: `state` is see, hide or derived");
    std::vector<VisZonePair> pairs;
    std::set<model::VisZoneId> changed;
    const Json& given = args["pairs"];
    for (std::size_t i = 0; given.is_array() && i < given.size(); ++i) {
        std::optional<model::VisZoneId> zone[2];
        for (std::size_t k = 0; k < 2 && given[i].is_array() && given[i].size() == 2; ++k)
            if (given[i][k].is_string()) zone[k] = parse_zone_id(given[i][k].as_string());
        if (!zone[0] || !zone[1]) return failed("E_ARGS", "zone.pair: `pairs` is [[zone id, zone id], ...]");
        pairs.push_back({*zone[0], *zone[1]});
        changed.insert({*zone[0], *zone[1]});
    }
    const std::optional<model::VisSees> sees = state == "derived" ? std::nullopt : std::optional(state == "see" ? model::VisSees::See : model::VisSees::Hide);
    OpResult result;
    for (model::VisZoneId z : changed) result.changed.push_back(vis_zone_handle(z));
    return settle(submit(ctx, ui::author_vis_pairs(ctx.shell.document(), pairs, sees), "Set what zones see"), std::move(result));
}

Result<OpResult> run_zone_reset(OpContext& ctx, const Json& args) {
    const std::optional<model::VisZoneId> id = args["id"].is_string() ? parse_zone_id(args["id"].as_string()) : std::nullopt;
    if (!id) return failed("E_ARGS", "zone.reset: `id` is vz:<hex> or vz:stock:<volume>, as ec_read visibility lists them");
    OpResult result;
    result.changed = {vis_zone_handle(*id)};
    return settle(submit(ctx, ui::author_vis_zone_reset(ctx.shell.document(), *id), "Reset what a zone sees"), std::move(result));
}

KeyText rule_text(const model::VisObjectRule& rule) {
    if (rule.kind == model::VisRuleKind::Always) return "always";
    KeyText out;
    for (model::VisZoneId z : rule.zones) {
        if (!out.empty()) out.text(",");
        out.append(vis_zone_handle(z));
    }
    return out;
}

Result<std::string> read_visibility(const ReadContext& rc, const Json& args) {
    if (rc.shell == nullptr) return Result<std::string>(std::vector<Diagnostic>{agent_error("E_UNAVAILABLE", "visibility: runs on the main thread")});
    const model::Document& doc = rc.shell->document();
    std::optional<model::VisZoneId> from;
    if (args.find("zone")) {
        from = args["zone"].is_string() ? parse_zone_id(args["zone"].as_string()) : std::nullopt;
        if (!from) return Result<std::string>(std::vector<Diagnostic>{agent_error("E_ARGS", "visibility: `zone` is vz:<hex> or vz:stock:<volume>")});
    }
    const std::optional<std::vector<Obb>> carried = persist::vis_carried_volumes(doc);
    std::vector<ui::VisZoneShape> shapes;
    ui::vis_zone_shapes(doc.vis_zones, carried ? std::span<const Obb>(*carried) : std::span<const Obb>{}, shapes);
    const std::vector<ui::VisZoneRow> rows = ui::vis_zone_rows(doc, shapes);

    Json out = Json::object();
    out.set("carried_pvs", carried.has_value());
    Json zones = Json::array();
    for (const ui::VisZoneRow& row : rows) {
        Json z = Json::object();
        z.set("id", id_json(vis_zone_handle(row.id)));
        z.set("name", row.name);
        z.set("stock", row.stock);
        z.set("mode", std::string(kVisModes[std::min<std::size_t>(static_cast<std::size_t>(row.mode), 2)]));
        z.set("pos", vec_json(row.box.pos));
        z.set("half", vec_json(row.box.half));
        zones.push(std::move(z));
    }
    out.set("zones", std::move(zones));

    std::unordered_map<ActorNameHash, const model::Actor*> by_nodeid;
    by_nodeid.reserve(doc.actors.size());
    for (const model::Actor& a : doc.actors) by_nodeid.emplace(a.nodeid, &a);
    Json rules = Json::array();
    for (const model::VisObjectRule& rule : doc.vis_rules) {
        const auto actor = by_nodeid.find(rule.actor);
        if (actor == by_nodeid.end()) continue;
        Json r = Json::object();
        r.set("id", handle_of(*actor->second));
        r.set("visibility", id_json(rule_text(rule)));
        rules.push(std::move(r));
    }
    out.set("rules", std::move(rules));

    Json overrides = Json::array();
    for (const model::VisSeesOverride& o : doc.vis_zones.sees) {
        Json row = Json::object();
        row.set("from", id_json(vis_zone_handle(o.from)));
        row.set("to", id_json(vis_zone_handle(o.to)));
        row.set("state", std::string(o.state == model::VisSees::See ? "see" : "hide"));
        overrides.push(std::move(row));
    }
    out.set("sees_overrides", std::move(overrides));

    if (from) {
        if (std::ranges::find(rows, *from, &ui::VisZoneRow::id) == rows.end())
            return Result<std::string>(std::vector<Diagnostic>{agent_error("E_TARGET_UNKNOWN", "visibility: no live zone " + args["zone"].as_string())});
        const auto relations = ui::vis_relations_now(*rc.shell);
        Json sees = Json::array();
        if (relations) {
            for (const ui::VisSeesRow& s : ui::vis_sees_rows(doc, *relations, *from, rows)) {
                Json row = Json::object();
                row.set("to", id_json(vis_zone_handle(s.to)));
                row.set("sees", s.sees);
                row.set("source", std::string(ui::vis_sees_source_label(s.source)));
                sees.push(std::move(row));
            }
        }
        out.set("zone", args["zone"].as_string());
        out.set("sees", std::move(sees));
    }
    return out.dump();
}

Result<std::string> read_visibility_from(const ReadContext& rc, const Json& args) {
    if (rc.shell == nullptr) return Result<std::string>(std::vector<Diagnostic>{agent_error("E_UNAVAILABLE", "visibility_from: runs on the main thread")});
    return visibility_from_json(rc.shell->document(), *ui::vis_preview_plan_of(*rc.shell), args);
}

Result<OpResult> run_zone_preview(OpContext&, const Json& args) {
    ui::VisPreviewSettings settings = ui::vis_preview_settings();
    if (args.find("display")) {
        const std::optional<ui::VisPreviewDisplay> display =
            args["display"].is_string() ? ui::parse_vis_preview_display(args["display"].as_string()) : std::nullopt;
        if (!display) return failed("E_ARGS", "zone.preview: `display` is off, ghost or hide");
        settings.display = *display;
    }
    if (args.find("from")) {
        const std::string from = args["from"].is_string() ? args["from"].as_string() : std::string();
        const std::optional<model::VisZoneId> zone = from == "camera" ? std::nullopt : parse_zone_id(from);
        if (from != "camera" && !zone) return failed("E_ARGS", "zone.preview: `from` is camera, vz:<hex> or vz:stock:<volume>");
        settings.pinned = zone;
    }
    ui::set_vis_preview_settings(settings);
    Json value = Json::object();
    value.set("display", std::string(ui::vis_preview_display_name(settings.display)));
    value.set("from", settings.pinned ? id_json(vis_zone_handle(*settings.pinned)) : Json(std::string("camera")));
    OpResult result;
    result.value_json = value.dump();
    return result;
}

void add_op(std::string name, std::string signature, std::string summary, std::string example,
            Result<OpResult> (*run)(OpContext&, const Json&), bool deletes = false) {
    OpDef op;
    op.name      = std::move(name);
    op.signature = std::move(signature);
    op.summary   = std::move(summary);
    op.examples  = {std::move(example)};
    op.deletes   = deletes;
    op.run       = run;
    register_op(std::move(op));
}

const bool registered = [] {
    add_op("zone.add", "zone.add {box:{pos, half} | around, pad_m?, tie?, name?}",
           "Adds a visibility zone  over `box`, or around the `around` objects padded by pad_m (4 m); tie:true also ties those objects to it "
           "(Add area as zone and tie). One undo step; returns the zone's vz:<hex> id.",
           R"({"op":"zone.add","around":"$room_props","tie":true,"name":"Side room"})", run_zone_add);
    add_op("zone.delete", "zone.delete {id}",
           "Deletes a visibility zone (vz:<hex>, or vz:stock:<volume> for a stock zone); objects tied only to it become always visible.",
           R"({"op":"zone.delete","id":"vz:00000000000000ab"})", run_zone_delete, true);
    add_op("zone.pair", "zone.pair {pairs:[[a, b], ...], state}",
           "Sets what pairs of zones see of each other, both ways: hide, see, or derived (no choice). One undo step for all pairs. Hiding a zone the user "
           "drew hides the still objects wholly inside it; job vis_suggest proposes pairs.",
           R"({"op":"zone.pair","pairs":[["vz:00000000000000ab","vz:00000000000000ac"]],"state":"hide"})", run_zone_pair);
    add_op("zone.reset", "zone.reset {id}", "Drops every see and hide choice made from this zone. One undo step.",
           R"({"op":"zone.reset","id":"vz:00000000000000ab"})", run_zone_reset);

    ReadKindDef visibility;
    visibility.kind        = "visibility";
    visibility.signature   = "visibility {zone?}";
    visibility.summary     = "Every visibility zone (id, name, stock, mode, pos, half), every object's rule that is not auto, the sees overrides; "
                             "with `zone`, what that zone sees and why (stock, user, adjacent, default).";
    visibility.examples    = {R"({"k":"visibility","zone":"vz:stock:0"})"};
    visibility.main_thread = true;
    visibility.run         = read_visibility;
    register_read_kind(std::move(visibility));
    add_op("zone.preview", "zone.preview {display?, from?}",
           "The viewport's visibility preview: display off|ghost|hide, from camera or a zone id (as the game sees it from that zone). "
           "No arguments reads the setting. Not an edit: no undo step.",
           R"({"op":"zone.preview","display":"hide","from":"vz:stock:2"})", run_zone_preview);
    ReadKindDef from;
    from.kind        = "visibility_from";
    from.signature   = "visibility_from {point:[x,y,z] | zone}";
    from.summary     = "What the game draws from a point or from a zone, read from the culling the export ships: the zone(s) it is in, "
                       "drawn of gated objects, the culled objects (first 100) and a hash of the culled set.";
    from.examples    = {R"({"k":"visibility_from","point":[0,2,0]})"};
    from.main_thread = true;
    from.run         = read_visibility_from;
    register_read_kind(std::move(from));
    return true;
}();

}  // namespace

Result<std::string> visibility_from_json(const model::Document& doc, const ui::VisPreviewPlan& plan, const Json& args) {
    const auto refuse = [](const char* code, std::string text) { return Result<std::string>(std::vector<Diagnostic>{agent_error(code, std::move(text))}); };
    Json out = Json::object();
    std::vector<u64> cells;
    if (args.find("zone")) {
        const std::optional<model::VisZoneId> zone = args["zone"].is_string() ? parse_zone_id(args["zone"].as_string()) : std::nullopt;
        if (!zone) return refuse("E_ARGS", "visibility_from: `zone` is vz:<hex> or vz:stock:<volume>");
        std::optional<std::vector<u64>> of = ui::vis_preview_cells_of_zone(plan, *zone);
        if (!of) return refuse("E_TARGET_UNKNOWN", "visibility_from: " + args["zone"].as_string() + " is not a volume of the culling the export ships");
        cells = std::move(*of);
        out.set("zone", args["zone"].as_string());
    } else {
        const std::optional<Vec3> p = vec3_arg(args["point"]);
        if (!p) return refuse("E_ARGS", "visibility_from: give `point` [x,y,z] or `zone`");
        cells = ui::vis_preview_cells_at(plan, *p);
        out.set("point", vec_json(*p));
    }
    const ui::VisPreviewView view = ui::vis_preview_view(plan, std::move(cells));
    out.set("ships", std::string(ui::vis_ship_kind_name(plan.shipped ? plan.shipped->kind : VisShipKind{})));
    out.set("in", ui::vis_preview_zone_label(plan, view));
    out.set("outside", view.outside);
    out.set("all_visible", view.all_visible);
    out.set("drawn", Json(static_cast<u64>(view.drawn_actors)));
    out.set("of", Json(static_cast<u64>(view.gated_actors)));
    out.set("culled_count", Json(static_cast<u64>(view.culled.size())));
    u64 hash = 1469598103934665603ull;   // FNV-1a over the sorted culled ids
    Json culled = Json::array();
    for (ActorId id : view.culled) {
        hash = (hash ^ static_cast<u32>(id)) * 1099511628211ull;
        if (culled.size() >= 100) continue;
        if (const model::Actor* actor = model::find_actor(doc, id)) culled.push(Json(handle_of(*actor)));
    }
    out.set("culled_hash", std::to_string(hash));   // a digest to compare reads by, not an id
    out.set("culled", std::move(culled));
    return out.dump();
}

}  // namespace echo::agent
