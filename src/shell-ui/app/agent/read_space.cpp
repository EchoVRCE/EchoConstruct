#include <algorithm>
#include <echo/persistence/minted_name.hpp>
#include <chrono>
#include <cmath>

#include "agent/collision_index.hpp"
#include "agent/read_kinds.hpp"
#include "agent/space_bulk.hpp"
#include "agent/symmetry_measure.hpp"
#include "agent/spatial_math.hpp"
#include "agent/where.hpp"

namespace echo::agent {

namespace {

using Clock = std::chrono::steady_clock;

Result<Json> fail(std::string code, std::string message, std::string fix) {
    return std::vector{agent_error(std::move(code), std::move(message), std::move(fix))};
}
template <class R>
Result<Json> forward(const R& failed) {
    return std::vector<Diagnostic>(failed.diagnostics().begin(), failed.diagnostics().end());
}

// A point, or an id's bounds centre; `row` receives the id's row.
Result<Vec3> point_or_id(const SceneSnapshot& snap, const Json& j, std::optional<u32>* row = nullptr) {
    Vec3 p;
    if (read_vec3(j, p)) return p;
    Result<u32> r = resolve_row(snap, j);
    if (!r.ok()) return std::vector<Diagnostic>(r.diagnostics().begin(), r.diagnostics().end());
    if (row) *row = r.value();
    return center_of(snap.row(r.value()).bounds);
}

Result<std::vector<u32>> rows_of(const SceneSnapshot& snap, const Json& ids) {
    std::vector<u32> rows;
    for (const Json& id : ids.items()) {
        Result<u32> r = resolve_row(snap, id);
        if (!r.ok()) return std::vector<Diagnostic>(r.diagnostics().begin(), r.diagnostics().end());
        rows.push_back(r.value());
    }
    return rows;
}

Result<Vec3> direction_of(const Json& j) {
    Vec3 d;
    if (read_vec3(j, d) && length(d) > 0.f) return normalized(d);
    const std::string& s = j.as_string();
    if (s.size() == 2 && (s[0] == '+' || s[0] == '-') && (s[1] == 'X' || s[1] == 'Y' || s[1] == 'Z')) {
        Vec3 v{};
        axis_ref(v, s[1] - 'X') = s[0] == '+' ? 1.f : -1.f;
        return v;
    }
    return std::vector{agent_error("E_ARGS", "a direction is [x,y,z] or one of +X -X +Y -Y +Z -Z", "Example: \"dir\":\"-Y\"")};
}

Json hit_json(const SceneSnapshot& snap, const std::optional<RayHit>& hit) {
    Json o = Json::object();
    o.set("hit", hit.has_value());
    if (!hit) return o;
    if (hit->row) o.set("h", snap.row(*hit->row).handle), o.set("name", persistence::shown_actor_name(snap.row(*hit->row).name));
    o.set("point", vec_json(hit->point));
    o.set("dist", num(hit->distance));
    if (hit->row) o.set("kind", std::string(row_kind_name(snap.row(*hit->row))));
    if (length(hit->normal) > 0.f) o.set("normal", vec_json(hit->normal, hit->material ? 3 : 0));
    if (hit->material) set_id(o, "material", HexKey(*hit->material, foundation::k0xHex16), IdKind::Material);
    return o;
}

Json rows_json(const SceneSnapshot& snap, std::span<const u32> rows) {
    Json a = Json::array();
    for (const u32 r : rows) a.push(Json(snap.row(r).handle));
    return a;
}

Json pose_json(const SceneSnapshot& snap, const PlacedPose& p) {
    Json o = Json::object();
    if (p.source_row) o.set("h", snap.row(*p.source_row).handle);
    o.set("pos", vec_json(p.pos));
    o.set("yaw", num(p.yaw, 0));
    Json q = Json::array();
    for (f32 v : {p.rot.x, p.rot.y, p.rot.z, p.rot.w}) q.push(num(v, 4));
    o.set("quat", q);
    if (!p.model.empty()) o.set("model", p.model);
    if (p.residual.moved_m > 0.005f || !p.residual.unmet.empty()) {
        Json r = Json::object();
        r.set("moved_m", num(p.residual.moved_m));
        Json unmet = Json::array();
        for (const std::string& u : p.residual.unmet) unmet.push(Json(u));
        r.set("unmet", unmet);
        o.set("residual", r);
    }
    return o;
}

Footprint footprint_of(const Json& q) {
    Footprint fp;
    Vec3 size;
    if (read_vec3(q["footprint"], size)) fp.half = {std::max(size.x, 0.01f) * 0.5f, std::max(size.y, 0.01f) * 0.5f, std::max(size.z, 0.01f) * 0.5f};
    read_vec3(q["pivot"], fp.pivot);
    return fp;
}

const Region* region_of(const SceneSnapshot& snap, const Json& q) {
    const std::string& name = q["region"].is_string() ? q["region"].as_string() : std::string("level");
    const auto index = snap.regions().find(name.empty() ? "level" : name);
    return index ? &snap.regions().list[*index] : nullptr;
}

struct Rays {
    u32 used{};
    u32 bulk{};   // grid, visible and holes rays: their own budget (kMaxBulkRays)
    bool take(u32 n) { return (used += n) <= kMaxRays; }
};

Result<Json> run_query(const SceneSnapshot& snap, const SpatialQueries& sq, const Json& q, const VisualRaycast& visual,
                       const SymmetryLookup& symmetry, const CollisionIndex* collision, const DrawnGeometry* drawn, Rays& rays) {
    const std::string& kind = q["q"].as_string();
    const std::string  against = q["against"].is_string() ? q["against"].as_string()
                                 : std::string(is_bulk_query(kind) && visual ? "visual" : "collision");
    if (against != "collision" && against != "visual" && against != "bounds")
        return fail("E_ARGS", "against is collision, visual or bounds", "Example: \"against\":\"bounds\"");
    // Without a collision index (off the main thread, or while one builds) collision falls back to visual triangles
    // when the caller runs on the main thread, else to bounds. against_used says which answered.
    const bool        use_collision = against == "collision" && collision != nullptr;
    const bool        use_visual = !use_collision && against != "bounds" && static_cast<bool>(visual);
    const std::string against_used = use_collision ? "collision" : use_visual ? "visual" : "bounds";
    const bool        explicit_collision = q["against"].is_string() && against == "collision";
    std::vector<u32>  exclude;
    if (const Json* ex = q.find("exclude")) {
        Result<std::vector<u32>> rows = rows_of(snap, *ex);
        if (!rows.ok()) return forward(rows);
        exclude = std::move(rows.value());
    }
    const auto cast = [&](Vec3 from, Vec3 dir, f32 max) -> std::optional<RayHit> {
        if (use_collision) return collision->raycast(from, dir, max);
        if (use_visual) {
            auto hit = visual(from, dir, max);
            if (hit && hit->row && std::find(exclude.begin(), exclude.end(), *hit->row) != exclude.end()) {
                // The visual pick has no exclusion: step past the excluded actor and cast again.
                const Vec3 next = from + normalized(dir) * (hit->distance + 0.01f);
                auto again = visual(next, dir, max - hit->distance - 0.01f);
                if (again) again->distance += hit->distance + 0.01f;
                return again;
            }
            return hit;
        }
        return sq.raycast(from, dir, max, exclude);
    };
    if (is_bulk_query(kind)) {
        const CastFn bulk_cast = cast;
        return run_bulk_query(q, BulkContext{snap, sq, bulk_cast, against_used, drawn, rays.bulk});
    }
    Json out = Json::object();
    if (kind == "raycast" || kind == "find_surface") {
        if (!rays.take(1)) return fail("E_LIMIT", "more than 4096 rays in one read", "Split the queries over several reads.");
        Vec3 from;
        if (!read_vec3(q[kind == "raycast" ? "from" : "at"], from)) return fail("E_ARGS", kind + " needs a point", "Example: \"from\":[0,5,0]");
        Result<Vec3> dir = direction_of(q["dir"].is_null() ? Json("-Y") : q["dir"]);
        if (!dir.ok()) return forward(dir);
        out = hit_json(snap, cast(from, dir.value(), static_cast<f32>(q["max"].as_number(200))));
        out.set("against_used", against_used);
        if (use_collision && !collision->basis().empty()) out.set("collision_basis", collision->basis());
    } else if (kind == "line_of_sight") {
        if (!rays.take(1)) return fail("E_LIMIT", "more than 4096 rays in one read", "Split the queries over several reads.");
        std::optional<u32> ra, rb;
        Result<Vec3> a = point_or_id(snap, q["a"], &ra), b = point_or_id(snap, q["b"], &rb);
        if (!a.ok()) return forward(a);
        if (!b.ok()) return forward(b);
        if (ra) exclude.push_back(*ra);
        if (rb) exclude.push_back(*rb);
        const f32 span = length(b.value() - a.value());
        const auto blocker = span > 1e-4f ? cast(a.value(), b.value() - a.value(), span) : std::nullopt;
        out.set("clear", !blocker.has_value());
        if (blocker) out.set("blocked_by", hit_json(snap, blocker));
        out.set("against_used", against_used);
        if (use_collision && !collision->basis().empty()) out.set("collision_basis", collision->basis());
    } else if (kind == "overlap") {
        const Json& box = q["box"];
        Vec3 c, h;
        Aabb query;
        if (read_vec3(box["center"], c) && read_vec3(box["half"], h)) {
            Footprint fp{h, {0.f, h.y, 0.f}};   // pivot h.y above the base: the box is centred on `center`
            query = footprint_box(c, static_cast<f32>(box["yaw"].as_number(0)), fp);
        } else if (read_vec3(q["sphere"]["center"], c) && q["sphere"]["radius"].is_number()) {
            const f32 r = static_cast<f32>(q["sphere"]["radius"].as_number());
            query = box_around(c, {r, r, r});
        } else {
            return fail("E_ARGS", "overlap needs box{center,half,yaw?} or sphere{center,radius}", "Example: \"box\":{\"center\":[3,1,8],\"half\":[1,1,1]}");
        }
        std::vector<u32> hits = sq.overlap(query, exclude);
        if (q["sphere"].is_object()) {
            const f32 r = static_cast<f32>(q["sphere"]["radius"].as_number());
            std::erase_if(hits, [&](u32 i) { return distance_sq_to(snap.row(i).bounds, c) > r * r; });
        }
        out.set("count", Json(static_cast<u32>(hits.size())));
        if (hits.size() > 200) hits.resize(200), out.set("truncated", true);
        out.set("hits", rows_json(snap, hits));
        if (explicit_collision && use_collision) {
            const u32 tris = q["sphere"].is_object() ? collision->touching_sphere(c, static_cast<f32>(q["sphere"]["radius"].as_number()))
                                                     : collision->touching(query);
            out.set("tris", Json(tris));
            out.set("against_used", against_used);
            if (use_collision && !collision->basis().empty()) out.set("collision_basis", collision->basis());
        }
    } else if (kind == "nearest") {
        Result<Vec3> p = point_or_id(snap, q["point"]);
        if (!p.ok()) return forward(p);
        std::optional<Where> where;
        if (const Json* w = q.find("where")) {
            Result<Where> parsed = parse_where(*w);
            if (!parsed.ok()) return forward(parsed);
            where = std::move(parsed.value());
        }
        const u32 k = std::clamp<u32>(static_cast<u32>(q["k"].as_number(3)), 1, 200);
        Json rows = Json::array();
        for (const auto& [row, d] : sq.nearest(p.value(), k, where ? &*where : nullptr)) {
            Json r = Json::array();
            r.push(Json(snap.row(row).handle));
            r.push(Json(snap.row(row).name));
            r.push(num(d));
            rows.push(std::move(r));
        }
        out.set("cols", Json::parse(R"(["h","name","dist"])").value());
        out.set("rows", rows);
        if (explicit_collision && use_collision) {
            if (const auto on = collision->nearest(p.value(), static_cast<f32>(std::clamp(q["max"].as_number(50), 0.1, 500.0)))) {
                Json surface = Json::object();
                surface.set("point", vec_json(on->first));
                surface.set("dist", num(on->second));
                out.set("surface", surface);
            }
            out.set("against_used", against_used);
            if (use_collision && !collision->basis().empty()) out.set("collision_basis", collision->basis());
        }
    } else if (kind == "check_placement") {
        Vec3 at;
        if (!read_vec3(q["at"], at)) return fail("E_ARGS", "check_placement needs at", "Example: \"at\":[3,1,8]");
        const PlacementCheck c = check_placement(sq, at, static_cast<f32>(q["yaw"].as_number(0)), footprint_of(q), exclude,
                                                 static_cast<f32>(q["clearance"].as_number(0)));
        out.set("fits", c.fits);
        Json collisions = Json::array();
        for (const auto& [row, pen] : c.collisions) {
            Json r = Json::array();
            r.push(Json(snap.row(row).handle));
            r.push(num(pen));
            collisions.push(std::move(r));
        }
        out.set("collisions", collisions);
        if (c.support) {
            Json s = Json::object();
            s.set("h", snap.row(c.support->first).handle);
            s.set("gap_m", num(c.support->second));
            out.set("support", s);
        }
        if (c.clearance_up) out.set("clearance_up_m", num(*c.clearance_up));
    } else if (kind == "free_space") {
        const Region* region = region_of(snap, q);
        if (!region) return fail("E_ARGS", "unknown region", "The regions query lists them.");
        const u32 n = std::clamp<u32>(static_cast<u32>(q["n"].as_number(5)), 1, 200);
        Json points = Json::array();
        for (const Vec3& p : free_space(sq, *region, footprint_of(q), n, static_cast<f32>(q["min_spacing"].as_number(2)),
                                        static_cast<u32>(q["seed"].as_number(0))))
            points.push(vec_json(p));
        out.set("points", points);
    } else if (kind == "measure") {
        std::optional<u32> ra, rb;
        Result<Vec3> a = point_or_id(snap, q["a"], &ra), b = point_or_id(snap, q["b"], &rb);
        if (!a.ok()) return forward(a);
        if (!b.ok()) return forward(b);
        const Vec3 d = b.value() - a.value();
        out.set("centre_dist", num(length(d)));
        out.set("horizontal", num(std::sqrt(d.x * d.x + d.z * d.z)));
        out.set("dy", num(d.y));
        if (ra && rb) {
            const Aabb &x = snap.row(*ra).bounds, &y = snap.row(*rb).bounds;
            const Vec3 gap{std::max({0.f, x.lo.x - y.hi.x, y.lo.x - x.hi.x}), std::max({0.f, x.lo.y - y.hi.y, y.lo.y - x.hi.y}),
                           std::max({0.f, x.lo.z - y.hi.z, y.lo.z - x.hi.z})};
            out.set("gap", num(length(gap)));
        }
    } else if (kind == "ascii_map") {
        const Region* region = region_of(snap, q);
        if (!region) return fail("E_ARGS", "unknown region", "The regions query lists them.");
        AsciiMapOptions o;
        if (q["plane"].is_string()) o.plane = q["plane"].as_string();
        o.cells = static_cast<u32>(q["cells"].as_number(48));
        if (const Json& r = q[o.plane == "XZ" ? "y_range" : "range"]; r.is_array() && r.size() == 2)
            o.range = std::pair{static_cast<f32>(r[std::size_t{0}].as_number()), static_cast<f32>(r[1].as_number())};
        o.legend = q["legend"].as_bool(true);
        Result<Json> map = ascii_map(snap, *region, o);
        if (!map.ok()) return map;
        out = std::move(map.value());
    } else if (kind == "regions") {
        const Regions& regions = snap.regions();
        Json rows = Json::array();
        for (const Region& r : regions.list) {
            Json row = Json::array();
            row.push(Json(r.name));
            row.push(vec_json(r.box.lo, 1));
            row.push(vec_json(r.box.hi, 1));
            row.push(r.has_plane ? Json(r.slab_half > 0.f ? "slab" : "half") : Json());
            rows.push(std::move(row));
        }
        out.set("cols", Json::parse(R"(["name","lo","hi","cut"])").value());
        out.set("rows", rows);
        if (regions.team_axis) {
            Json a = Json::object();
            a.set("center", vec_json(regions.team_axis->center));
            a.set("to_orange", vec_json(regions.team_axis->normal));
            out.set("team_axis", a);
        } else {
            out.set("team_axis", Json());
            out.set("why", regions.why);
        }
    } else if (kind == "place") {
        Result<Relation> rel = parse_relation(snap, q);
        if (!rel.ok()) return forward(rel);
        Result<PlacedPose> pose = solve_placement(snap, sq, rel.value(), footprint_of(q));
        if (!pose.ok()) return forward(pose);
        out = pose_json(snap, pose.value());
        if (!pose.value().residual.satisfied) {
            out.set("code", "E_PLACEMENT_UNSATISFIED");
            out.set("fix", "Loosen a constraint (avoid_overlap, region, clearance) or move the anchor.");
        }
    } else if (kind == "align" || kind == "distribute") {
        Result<std::vector<u32>> rows = rows_of(snap, q["ids"]);
        if (!rows.ok()) return forward(rows);
        const std::string& axis_name = q["axis"].is_string() ? q["axis"].as_string() : std::string("x");
        const int axis = axis_name == "x" || axis_name == "X" ? 0 : axis_name == "y" || axis_name == "Y" ? 1 : axis_name == "z" || axis_name == "Z" ? 2 : -1;
        if (axis < 0 || rows.value().size() < 2) return fail("E_ARGS", kind + " needs 2+ ids and axis x, y or z", "Example: {\"q\":\"align\",\"ids\":[\"<handle>\",\"<handle 2>\"],\"axis\":\"x\",\"to\":\"min\"}");
        const std::string& to = q["to"].as_string();
        const std::vector<PlacedPose> poses = kind == "align" ? align_rows(snap, rows.value(), axis, to == "min" ? -1 : to == "max" ? 1 : 0)
                                                              : distribute_rows(snap, rows.value(), axis);
        Json list = Json::array();
        for (const PlacedPose& p : poses) list.push(pose_json(snap, p));
        out.set("poses", list);
        out.set("pos_is", "the new bounds bottom-centre");
    } else if (kind == "mirror") {
        Result<std::vector<u32>> rows = rows_of(snap, q["ids"]);
        if (!rows.ok()) return forward(rows);
        const auto& axis = snap.regions().team_axis;
        TeamAxis use{};
        Vec3 center;
        if (read_vec3(q["center"], center)) use = {center, axis ? axis->normal : Vec3{0.f, 0.f, 1.f}, 0.f};
        else if (axis) use = *axis;
        else return fail("E_NO_TEAM_AXIS", "the level has no team axis (" + snap.regions().why + ")", "Pass center:[x,y,z].");
        const std::string& mode = q["mode"].is_string() ? q["mode"].as_string() : std::string("rotate_180");
        if (mode != "rotate_180" && mode != "mirror") return fail("E_ARGS", "mode is rotate_180 or mirror", "Example: \"mode\":\"rotate_180\"");
        std::vector<PlacedPose> poses;
        for (const u32 r : rows.value()) {
            const ActorRow& row = snap.row(r);
            PlacedPose p;
            p.pos = bottom_centre(row.bounds);
            p.yaw = row.yaw;
            p.rot = quat_from_yaw_deg(row.yaw);
            p.source_row = r;
            if (row.tags & kTagHasMesh) p.model = drawn_model_key(row.handle);
            poses.push_back(std::move(p));
        }
        Result<std::vector<SymmetricPose>> sym = symmetric_poses(snap, poses, use, mode == "mirror" ? SymmetryMode::Mirror : SymmetryMode::Rotate180,
                                                                 symmetry, q["strict"].as_bool(false));
        if (!sym.ok()) return forward(sym);
        Json list = Json::array();
        for (const SymmetricPose& s : sym.value()) {
            Json p = pose_json(snap, s.pose);
            if (s.warning) p.set("warning", *s.warning);
            list.push(std::move(p));
        }
        out.set("poses", list);
        out.set("pos_is", "the copy's bounds bottom-centre");
        for (const u32 r : rows.value())
            if (snap.row(r).tilted) out.set("note", "tilted actors keep only their yaw here; the mirror op uses full transforms");
    } else {
        return fail("E_ARGS", "unknown query '" + kind + "'",
                    "Queries are raycast, find_surface, overlap, nearest, check_placement, free_space, line_of_sight, measure, "
                    "ascii_map, regions, place, align, distribute, mirror, grid, visible, holes, overlaps.");
    }
    return out;
}

}  // namespace

Result<Json> ascii_map(const SceneSnapshot& snap, const Region& region, const AsciiMapOptions& o) {
    int a = 0, b = 2, depth = 1;   // XZ
    if (o.plane == "XY") a = 0, b = 1, depth = 2;
    else if (o.plane == "ZY") a = 2, b = 1, depth = 0;
    else if (o.plane != "XZ") return fail("E_ARGS", "plane is XZ, XY or ZY", "Example: \"plane\":\"XZ\"");
    const u32 cells = std::clamp<u32>(o.cells, 8, kMaxMapCells);
    const Aabb& box = region.box;
    const f32 ea = axis_of(box.hi, a) - axis_of(box.lo, a), eb = axis_of(box.hi, b) - axis_of(box.lo, b);
    const f32 cell = std::max({ea, eb, 0.5f}) / static_cast<f32>(cells);
    const u32 w = std::clamp<u32>(static_cast<u32>(std::ceil(ea / cell)), 1, cells);
    const u32 h = std::clamp<u32>(static_cast<u32>(std::ceil(eb / cell)), 1, cells);
    // Higher wins: the rarer, more meaningful kinds over plain geometry.
    const auto glyph = [](const ActorRow& r) -> std::pair<int, char> {
        if (r.tags & kTagSpawn) return {7, r.team == kTeamOrange ? 's' : 'S'};
        if (r.tags & kTagGoal) return {6, r.team == kTeamOrange ? 'g' : 'G'};
        if (r.tags & kTagTrigger) return {5, 'T'};
        if (r.tags & kTagTeleport) return {4, 'P'};
        if (r.tags & kTagLight) return {3, 'L'};
        if (r.tags & kTagHasMesh) return {2, '#'};
        return {1, '?'};
    };
    std::vector<std::pair<int, char>> grid(static_cast<std::size_t>(w) * h, {0, '.'});
    const f32 lo_a = axis_of(box.lo, a), lo_b = axis_of(box.lo, b);
    for (const ActorRow& r : snap.rows()) {
        if (r.tags & kTagBackdrop) continue;
        if (o.range && (axis_of(r.bounds.hi, depth) < o.range->first || axis_of(r.bounds.lo, depth) > o.range->second)) continue;
        if (!overlaps(r.bounds, box)) continue;
        // A huge enclosing shell would paint every cell; it is drawn only along its outline.
        const auto g = glyph(r);
        const int a0 = std::max(0, static_cast<int>(std::floor((axis_of(r.bounds.lo, a) - lo_a) / cell)));
        const int a1 = std::min(static_cast<int>(w) - 1, static_cast<int>(std::floor((axis_of(r.bounds.hi, a) - lo_a) / cell)));
        const int b0 = std::max(0, static_cast<int>(std::floor((axis_of(r.bounds.lo, b) - lo_b) / cell)));
        const int b1 = std::min(static_cast<int>(h) - 1, static_cast<int>(std::floor((axis_of(r.bounds.hi, b) - lo_b) / cell)));
        const bool shell = g.second == '#' && (a1 - a0 + 1) * (b1 - b0 + 1) > static_cast<int>(w * h) / 2;
        for (int y = b0; y <= b1; ++y)
            for (int x = a0; x <= a1; ++x) {
                if (shell && x != a0 && x != a1 && y != b0 && y != b1) continue;
                auto& c = grid[static_cast<std::size_t>(y) * w + static_cast<std::size_t>(x)];
                if (g.first > c.first) c = g;
            }
    }
    const char axis_letter[] = {'X', 'Y', 'Z'};
    Json lines = Json::array();
    for (u32 row = 0; row < h; ++row) {   // the first line is the high end of the vertical axis
        std::string line(w, '.');
        const u32 y = h - 1 - row;
        for (u32 x = 0; x < w; ++x) line[x] = grid[static_cast<std::size_t>(y) * w + x].second;
        lines.push(Json(line));
    }
    Json out = Json::object();
    out.set("plane", o.plane);
    out.set("cell_m", num(cell));
    out.set("cols", Json(w));
    out.set("rows", Json(h));
    out.set("lines", lines);
    const auto labels = [&](f32 lo, u32 count, bool reversed) {
        Json l = Json::array();
        for (u32 i = 0; i < count; i += 8) {
            const u32 index = reversed ? count - 1 - i : i;
            Json pair = Json::array();
            pair.push(Json(i));
            pair.push(num(lo + (static_cast<f32>(index) + 0.5f) * cell, 1));
            l.push(std::move(pair));
        }
        return l;
    };
    Json axes = Json::object();
    axes.set(std::string("columns_") + axis_letter[a], labels(lo_a, w, false));
    axes.set(std::string("lines_") + axis_letter[b], labels(lo_b, h, true));
    out.set("axis_labels", axes);
    if (o.legend) {
        out.set("legend", "S/s blue/orange spawn, G/g goals, T trigger, P teleport, L light, # solid, ? other marker, . empty; "
                          "an enclosing shell is drawn as its outline");
    }
    return out;
}

Result<std::string> read_space(const SceneSnapshot& snap, const Json& args, const VisualRaycast& visual, const SymmetryLookup& symmetry,
                               const CollisionIndex* collision, bool collision_building, const DrawnGeometry* drawn) {
    const Json& queries = args["queries"];
    if (!queries.is_array() || queries.size() == 0 || queries.size() > kMaxQueries)
        return std::vector{agent_error("E_ARGS", "space needs 1-64 queries", "Example: {\"k\":\"space\",\"queries\":[{\"q\":\"regions\"}]}")};
    const SpatialQueries sq(snap);
    Rays                 rays;
    Json                 results = Json::array();
    for (const Json& q : queries.items()) {
        const auto   started = Clock::now();
        Result<Json> r = run_query(snap, sq, q, visual, symmetry, collision, drawn, rays);
        Json         item = r.ok() ? std::move(r.value()) : Json::object();
        item.set("ok", r.ok());
        if (!r.ok()) item.set("error", error_json(r));
        if (const Json* as = q.find("as")) item.set("as", *as);
        if (collision_building && item.find("against_used") && item["against_used"].as_string() != "collision" &&
            (!q["against"].is_string() || q["against"].as_string() == "collision"))
            item.set("hint", "collision index building; retry for collision");
        item.set("ms", num(std::chrono::duration<double, std::milli>(Clock::now() - started).count(), 2));
        results.push(std::move(item));
    }
    Json out = Json::object();
    Json doc = Json::object();
    doc.set("gen", Json(snap.ver.gen));
    doc.set("ver", Json(snap.ver.ver));
    out.set("doc", doc);
    out.set("results", results);
    return out.dump();
}

}  // namespace echo::agent
