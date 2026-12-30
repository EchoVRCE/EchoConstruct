#include <algorithm>
#include <map>

#include <echo/renderer/camera.hpp>
#include <ui/views.hpp>

#include "agent/read_kinds.hpp"
#include "agent/spatial_math.hpp"
#include "agent/where.hpp"

namespace echo::agent {

namespace {

constexpr u32 kDefaultLimit = 25;
constexpr u32 kMaxLimit = 200;
constexpr std::string_view kAllFields[] = {"h", "name", "kind", "region", "c", "size", "yaw", "up", "team", "facing", "nodeid", "mats"};
constexpr std::string_view kReachNames[] = {"this_level", "other_levels", "not_indexed"};   // ui::BaseReach

Result<std::string> fail(std::string code, std::string message, std::string fix) {
    return std::vector{agent_error(std::move(code), std::move(message), std::move(fix))};
}

Json doc_json(const SceneSnapshot& snap) {
    Json d = Json::object();
    d.set("gen", Json(snap.ver.gen));
    d.set("ver", Json(snap.ver.ver));
    return d;
}

std::string region_name(const SceneSnapshot& snap, u16 region) {
    return region < snap.regions().list.size() ? snap.regions().list[region].name : std::string("none");
}

Json field_value(const SceneSnapshot& snap, const ActorRow& r, std::string_view field) {
    if (field == "h") return Json(r.handle);
    if (field == "name") return Json(r.name);
    if (field == "kind") return Json(row_kind_name(r));
    if (field == "region") return Json(region_name(snap, r.region));
    if (field == "c") return vec_json(center_of(r.bounds));
    if (field == "size") return vec_json(r.bounds.hi - r.bounds.lo);
    if (field == "yaw") return num(r.yaw, 0);
    if (field == "up") return r.tilted ? Json(up_axis_name(r.up_axis)) : Json();
    if (field == "team") return Json(team_name(r.team));
    if (field == "facing") return Json(facing_name(r.facing));
    if (field == "nodeid") return id_json(HexKey(r.nodeid, foundation::k0xHex16));
    if (field == "mats") {
        Json mats = Json::array();
        for (const u64 m : r.mats) mats.push(id_json(HexKey(m), "mat:"));
        return mats;
    }
    return Json();
}

// The custom materials the given rows' slots draw, once each: label, base and the gate's reach and sentence.
template <typename Rows>
Json materials_legend(const SceneSnapshot& snap, const Rows& rows) {
    std::map<u64, const MaterialNote*> drawn;
    for (const ActorRow* r : rows)
        for (std::size_t s = 0; s < r->mats.size(); ++s)
            if (const MaterialNote* m = snap.material(r->mats[s])) drawn.emplace(m->key, m);
    Json legend = Json::object();
    for (const auto& [key, m] : drawn) {
        Json e = Json::object();
        e.set("label", m->label);
        set_id(e, "base", HexKey(m->base), IdKind::Material, "mat:");
        e.set("reach", std::string(m->reach < std::size(kReachNames) ? kReachNames[m->reach] : "unknown"));
        if (!m->note.empty()) e.set("note", m->note);
        set_keyed(legend, KeyText("mat:", HexKey(key), IdKind::Material), e);
    }
    return legend;
}

std::string group_key(const SceneSnapshot& snap, const ActorRow& r, std::string_view by) {
    if (by == "kind") return std::string(row_kind_name(r));
    if (by == "region") return region_name(snap, r.region);
    if (by == "facing") return std::string(facing_name(r.facing));
    if (by == "team") return std::string(team_name(r.team));
    return {};
}

Json counts_json(const std::map<std::string, u32>& counts) {
    Json o = Json::object();
    for (const auto& [k, n] : counts) o.set(k, Json(n));
    return o;
}

// group_by material: the "mat:<key>" members in key order, then "none", the order the spelled keys sorted in.
Json material_counts_json(const SceneSnapshot& snap, std::span<const u32> hits) {
    std::map<u64, u32> by_key;
    u32                none = 0;
    for (const u32 i : hits) {
        const ActorRow& r = snap.row(i);
        if (r.mat_count) ++by_key[r.mats[0]];
        else ++none;
    }
    Json o = Json::object();
    for (const auto& [key, n] : by_key) set_keyed(o, KeyText("mat:", HexKey(key), IdKind::Material), Json(n));
    if (none != 0) o.set("none", Json(none));
    return o;
}

bool important(const ActorRow& r) {
    return (r.tags & (kTagSpawn | kTagGoal | kTagTrigger | kTagTeleport | kTagLight | kTagScript)) != 0;
}

Result<std::string> summary(const SceneSnapshot& snap, const Json& args) {
    const int level = static_cast<int>(args["level"].as_number(0));
    if (level == 2) {
        Json find = Json::object();
        find.set("op", "find");
        if (const Json* region = args.find("region")) {
            Json where = Json::object();
            where.set("region", *region);
            find.set("where", where);
        }
        if (const Json* cursor = args.find("cursor")) find.set("cursor", *cursor);
        find.set("limit", Json(kMaxLimit));
        return read_scene(snap, find);
    }
    const Regions& regions = snap.regions();
    Json out = Json::object();
    out.set("doc", doc_json(snap));
    out.set("actors", Json(snap.size()));
    const Aabb level_box = regions.list.empty() ? Aabb{} : regions.list[0].box;
    Json bounds = Json::object();
    bounds.set("lo", vec_json(level_box.lo, 1));
    bounds.set("hi", vec_json(level_box.hi, 1));
    out.set("bounds", bounds);
    if (regions.team_axis) {
        Json axis = Json::object();
        axis.set("center", vec_json(regions.team_axis->center, 1));
        axis.set("to_orange", vec_json(regions.team_axis->normal));
        out.set("team_axis", axis);
    } else {
        out.set("team_axis", Json());
        out.set("why", regions.why);
    }
    std::map<std::string, u32> kinds;
    std::vector<u32>           per_region(regions.list.size(), 0);
    for (const ActorRow& r : snap.rows()) {
        ++kinds[std::string(row_kind_name(r))];
        const Vec3 c = center_of(r.bounds);
        for (std::size_t i = 0; i < regions.list.size(); ++i) per_region[i] += regions.list[i].contains(c) ? 1u : 0u;
    }
    out.set("kinds", counts_json(kinds));
    // Level 0 lists the derived regions and at most 8 trigger regions, busiest first.
    std::vector<std::size_t> order(regions.list.size());
    for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
    const auto is_trigger = [&](std::size_t i) {
        constexpr std::string_view derived[] = {"level", "blue_half", "orange_half", "mid", "blue_base", "orange_base", "goal_blue", "goal_orange"};
        return std::find(std::begin(derived), std::end(derived), regions.list[i].name) == std::end(derived);
    };
    std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
        if (is_trigger(a) != is_trigger(b)) return !is_trigger(a);
        return is_trigger(a) && per_region[a] > per_region[b];
    });
    const std::size_t shown = std::min<std::size_t>(order.size(), level == 0 ? 16 : 64);
    Json table = Json::object();
    Json cols = Json::array();
    cols.push("name");
    cols.push("actors");
    table.set("cols", cols);
    Json rows = Json::array();
    for (std::size_t i = 0; i < shown; ++i) {
        Json row = Json::array();
        row.push(regions.list[order[i]].name);
        row.push(Json(per_region[order[i]]));
        rows.push(std::move(row));
    }
    table.set("rows", rows);
    if (shown < order.size()) table.set("more", Json(static_cast<u32>(order.size() - shown)));
    out.set("regions", table);
    if (level >= 1) {
        // The important kinds as find rows, per primary region; everything else as counts.
        // At most kImportantPerRegion rows per region (the rest counted), so level 1 stays near 1.5k tokens.
        constexpr u32 kImportantPerRegion = 8;
        std::map<std::string, Json>                       important_rows;
        std::map<std::string, u32>                        important_more;
        std::map<std::string, std::map<std::string, u32>> other_counts;
        for (const ActorRow& r : snap.rows()) {
            const std::string region = region_name(snap, r.region);
            if (!important(r)) {
                ++other_counts[region][std::string(row_kind_name(r))];
                continue;
            }
            if (important_rows[region].size() >= kImportantPerRegion) {
                ++important_more[region];
                ++other_counts[region][std::string(row_kind_name(r))];
                continue;
            }
            Json row = Json::array();
            for (std::string_view f : {"h", "name", "kind", "c"}) row.push(field_value(snap, r, f));
            important_rows[region].push(std::move(row));
        }
        Json by_region = Json::object();
        for (const auto& [name, list] : important_rows) by_region.set(name, list);
        out.set("important", by_region);
        if (!important_more.empty()) out.set("important_more", counts_json(important_more));
        out.set("important_cols", Json::parse(R"(["h","name","kind","c"])").value());
        Json others = Json::object();
        for (const auto& [name, counts] : other_counts) others.set(name, counts_json(counts));
        out.set("others", others);
    }
    return out.dump();
}

Result<std::string> find(const SceneSnapshot& snap, const Json& args) {
    Where where;
    if (const Json* w = args.find("where")) {
        Result<Where> parsed = parse_where(*w);
        if (!parsed.ok()) return std::vector<Diagnostic>(parsed.diagnostics().begin(), parsed.diagnostics().end());
        where = std::move(parsed.value());
        if (std::string problem = where_problem(snap, where); !problem.empty())
            return fail("E_WHERE", problem, "read {\"k\":\"space\",\"queries\":[{\"q\":\"regions\"}]} lists the regions.");
    }
    const std::vector<u32> hits = match_where(snap, where);
    Json out = Json::object();
    out.set("doc", doc_json(snap));
    if (args["count_only"].as_bool()) {
        out.set("count", Json(static_cast<u32>(hits.size())));
        if (const std::string& by = args["group_by"].as_string(); !by.empty()) {
            if (by != "kind" && by != "region" && by != "facing" && by != "team" && by != "material")
                return fail("E_ARGS", "group_by '" + by + "' is not kind, region, facing, team or material", "Use group_by kind.");
            if (by == "material") {
                out.set("groups", material_counts_json(snap, hits));
            } else {
                std::map<std::string, u32> groups;
                for (const u32 i : hits) ++groups[group_key(snap, snap.row(i), by)];
                out.set("groups", counts_json(groups));
            }
        }
        return out.dump();
    }
    std::vector<std::string_view> fields;
    if (const Json* f = args.find("fields"); f && f->is_array()) {
        for (const Json& name : f->items()) {
            const auto known = std::find(std::begin(kAllFields), std::end(kAllFields), name.as_string());
            if (known == std::end(kAllFields)) return fail("E_ARGS", "unknown field '" + name.as_string() + "'", "Fields are h, name, kind, region, c, size, yaw, up, team, facing, nodeid, mats.");
            fields.push_back(*known);
        }
    } else {
        fields = {"h", "name", "kind", "region", "c", "size", "yaw"};
        if (std::any_of(hits.begin(), hits.end(), [&](u32 i) { return snap.row(i).tilted; })) fields.push_back("up");
    }
    const u32 limit = std::clamp<u32>(static_cast<u32>(args["limit"].as_number(kDefaultLimit)), 1, kMaxLimit);
    const u32 start = static_cast<u32>(std::max(0.0, std::atof(args["cursor"].as_string().c_str())));
    Json cols = Json::array();
    for (std::string_view f : fields) cols.push(Json(f));
    Json rows = Json::array();
    std::size_t bytes = 0;
    u32 next = start;
    bool truncated = false;
    for (; next < hits.size() && next < start + limit; ++next) {
        Json row = Json::array();
        for (std::string_view f : fields) row.push(field_value(snap, snap.row(hits[next]), f));
        const std::string text = row.dump();
        if (estimate_tokens(std::string_view(text)) + bytes / 4 > kFindTokenCap) {
            truncated = true;
            break;
        }
        bytes += text.size();
        rows.push(std::move(row));
    }
    out.set("count", Json(static_cast<u32>(hits.size())));
    out.set("cols", cols);
    out.set("rows", rows);
    if (std::find(fields.begin(), fields.end(), "mats") != fields.end()) {
        std::vector<const ActorRow*> shown;
        for (u32 k = start; k < next && k < hits.size(); ++k) shown.push_back(&snap.row(hits[k]));
        if (Json legend = materials_legend(snap, shown); legend.size()) out.set("materials", legend);
    }
    if (next < hits.size()) {
        out.set("next_cursor", std::to_string(next));
        if (truncated) out.set("truncated", true);
    }
    return out.dump();
}

Result<std::string> get(const SceneSnapshot& snap, const Json& args) {
    const Json& ids = args["ids"];
    if (!ids.is_array() || ids.size() == 0 || ids.size() > kMaxLimit) return fail("E_ARGS", "get needs 1-200 ids", "Example: {\"k\":\"scene\",\"op\":\"get\",\"ids\":[\"<handle>\"]}");
    Json out = Json::object();
    out.set("doc", doc_json(snap));
    Json actors = Json::array();
    std::vector<const ActorRow*> shown;
    std::unordered_map<u32, u32> row_of_actor;   // filled when the first row with a parent is shown
    for (const Json& id : ids.items()) {
        Result<u32> row = resolve_row(snap, id);
        if (!row.ok()) return std::vector<Diagnostic>(row.diagnostics().begin(), row.diagnostics().end());
        const ActorRow& r = snap.row(row.value());
        Json a = Json::object();
        for (std::string_view f : {"h", "name", "kind", "region", "c", "size", "yaw", "team", "facing"}) a.set(f, field_value(snap, r, f));
        Json bounds = Json::object();
        bounds.set("lo", vec_json(r.bounds.lo));
        bounds.set("hi", vec_json(r.bounds.hi));
        a.set("bounds", bounds);
        a.set("up", Json(up_axis_name(r.up_axis)));
        a.set("tilted", r.tilted);
        if (r.facing_estimated) a.set("facing_estimated", true);
        a.set("scripts", Json(static_cast<u32>(r.scripts)));
        a.set("created_by", r.created_by == kCreatedByAgent ? "agent" : "user");
        if (r.parent) {
            if (row_of_actor.empty())
                for (u32 i = 0; i < snap.size(); ++i) row_of_actor.emplace(static_cast<u32>(snap.row(i).id), i);
            if (const auto it = row_of_actor.find(*r.parent); it != row_of_actor.end()) a.set("parent", Json(snap.row(it->second).handle));
        }
        Json tags = Json::array();
        for (const RowTagName& t : kRowTagNames)
            if (r.tags & t.bit) tags.push(Json(t.name));
        a.set("tags", tags);
        a.set("mats", field_value(snap, r, "mats"));
        shown.push_back(&r);
        if (args["detail"].as_string() == "full") set_id(a, "nodeid", HexKey(r.nodeid, foundation::k0xHex16), IdKind::Actor);
        actors.push(std::move(a));
    }
    out.set("actors", actors);
    if (Json legend = materials_legend(snap, shown); legend.size()) out.set("materials", legend);
    if (const Json* include = args.find("include"); include && include->size()) {
        // Components, fields, material slots and scripts read the document, which a worker cannot touch.
        out.set("unavailable", *include);
        out.set("why", "include reads the document on the main thread; this read answered from the snapshot");
    }
    return out.dump();
}

Result<std::string> diff_since(const SceneSnapshot& snap, const Json& args) {
    if (!args["ver"].is_number()) return fail("E_ARGS", "diff_since needs ver", "Example: {\"k\":\"scene\",\"op\":\"diff_since\",\"ver\":101}");
    const u64 since = static_cast<u64>(args["ver"].as_number());
    std::vector<std::string> added, removed, changed;
    const auto log = snap.changes();
    const bool other_gen = args["gen"].is_number() && static_cast<u64>(args["gen"].as_number()) != snap.ver.gen;
    const bool complete = !other_gen && (log.empty() || log.front()->ver.ver <= since + 1 || since >= snap.ver.ver);
    bool       reset = !complete;
    for (const auto& e : log) {
        if (e->ver.ver <= since || e->ver.gen != snap.ver.gen) continue;
        if (!e->changed.empty() && e->changed.front() == "*") reset = true;
        for (const std::string& h : e->added) added.push_back(h);
        for (const std::string& h : e->removed) {
            if (const auto it = std::find(added.begin(), added.end(), h); it != added.end()) added.erase(it);
            else removed.push_back(h);
        }
        for (const std::string& h : e->changed) changed.push_back(h);
    }
    const auto unique = [](std::vector<std::string>& v) {
        std::sort(v.begin(), v.end());
        v.erase(std::unique(v.begin(), v.end()), v.end());
    };
    unique(added), unique(removed), unique(changed);
    std::erase_if(changed, [&](const std::string& h) { return std::binary_search(added.begin(), added.end(), h) || std::binary_search(removed.begin(), removed.end(), h); });
    Json out = Json::object();
    out.set("doc", doc_json(snap));
    const auto list = [](const std::vector<std::string>& v) {
        Json a = Json::array();
        for (const std::string& h : v) a.push(Json(h));
        return a;
    };
    out.set("added", list(added));
    out.set("removed", list(removed));
    out.set("changed", list(changed));
    if (!complete) out.set("truncated", true);
    if (reset) {
        out.set("reset", true);
        out.set("fix", "The scene was reopened, switched or changed past the log: drop cached rows and re-read the summary.");
    }
    return out.dump();
}

}  // namespace

Json conventions_json() {
    render::FlyCamera cam;
    const auto axis_name = [](Vec3 v) -> std::string {
        const f32 ax = std::fabs(v.x), ay = std::fabs(v.y), az = std::fabs(v.z);
        if (ax >= ay && ax >= az) return v.x > 0 ? "+X" : "-X";
        if (ay >= az) return v.y > 0 ? "+Y" : "-Y";
        return v.z > 0 ? "+Z" : "-Z";
    };
    cam.yaw = 0.f;
    const std::string yaw0 = axis_name(cam.forward());
    const bool right_handed = cam.right().x < 0.f;   // looking down +Z with +Y up, +X lies to the left
    cam.yaw = 90.f * kDegToRad;
    const std::string yaw90 = axis_name(cam.forward());
    const Vec3 euler = ui::euler_degrees_of(ui::quat_from_euler_degrees({0.f, 90.f, 0.f}));
    const f32  rotated_yaw = yaw_deg_of(ui::quat_from_euler_degrees({0.f, 90.f, 0.f}));
    Json c = Json::object();
    c.set("up", axis_name(render::kWorldUp));
    c.set("units", "metres");
    c.set("handedness", right_handed ? "right" : "left");
    c.set("yaw_0_looks", yaw0);
    c.set("positive_yaw_turns_toward", yaw90);
    c.set("euler", "[pitch,yaw,roll] degrees, applied Y then X then Z");
    c.set("euler_yaw_roundtrip", std::fabs(euler.y - 90.f) < 0.01f && std::fabs(rotated_yaw - 90.f) < 0.01f);
    c.set("transforms", "world-space; reparenting moves nothing");
    c.set("pivot", "reported as the offset from the AABB bottom-centre");
    c.set("zero_g", "floor, wall and ceiling are surface orientations relative to +Y");
    return c;
}

Result<std::string> read_scene(const SceneSnapshot& snap, const Json& args) {
    const std::string& op = args["op"].as_string();
    if (op == "summary") return summary(snap, args);
    if (op == "find") return find(snap, args);
    if (op == "get") return get(snap, args);
    if (op == "diff_since") return diff_since(snap, args);
    if (op == "selection") return fail("E_NOT_IMPLEMENTED", "selection reads the editor, which the snapshot does not carry", "Use find with a where.");
    return fail("E_ARGS", "unknown scene op '" + op + "'", "Ops are summary, find, get, diff_since.");
}

}  // namespace echo::agent
