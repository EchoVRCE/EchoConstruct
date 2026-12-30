#include "agent/space_bulk.hpp"

#include <algorithm>
#include <cmath>
#include <unordered_map>

#include "agent/placement.hpp"
#include "agent/spatial_math.hpp"
#include "agent/where.hpp"

namespace echo::agent {

namespace {

constexpr char     kAxisLetter[] = {'X', 'Y', 'Z'};
constexpr u32      kMaxListed = 512;    // miss cells and ray misses listed
constexpr u32      kMaxFindings = 100;
constexpr u32      kMaxCountedIds = 200;

Result<Json> fail(std::string code, std::string message, std::string fix) {
    return std::vector{agent_error(std::move(code), std::move(message), std::move(fix))};
}
template <class R>
Result<Json> forward(const R& failed) {
    return std::vector<Diagnostic>(failed.diagnostics().begin(), failed.diagnostics().end());
}

bool take(const BulkContext& ctx, u64 n) { return (ctx.rays_used += static_cast<u32>(std::min<u64>(n, kMaxBulkRays + 1))) <= kMaxBulkRays; }
Result<Json> over_budget() { return fail("E_LIMIT", "more than 65536 bulk rays in one read", "Coarsen the spacing or split the area over several reads."); }

Aabb intersection(const Aabb& a, const Aabb& b) {
    return {{std::max(a.lo.x, b.lo.x), std::max(a.lo.y, b.lo.y), std::max(a.lo.z, b.lo.z)},
            {std::min(a.hi.x, b.hi.x), std::min(a.hi.y, b.hi.y), std::min(a.hi.z, b.hi.z)}};
}

std::string owner_of(const SceneSnapshot& snap, const RayHit& hit) { return hit.row ? snap.row(*hit.row).handle : std::string("unowned"); }

void push_hit(Json& row, const SceneSnapshot& snap, const RayHit& hit) {
    if (hit.row) {
        row.push(Json(snap.row(*hit.row).handle));
        row.push(Json(std::string(row_kind_name(snap.row(*hit.row)))));
    } else {
        row.push(Json());
        row.push(Json());
    }
    row.push(num(hit.distance, 3));
    row.push(length(hit.normal) > 0.f ? vec_json(hit.normal, 3) : Json());
    row.push(hit.material ? id_json(HexKey(*hit.material, foundation::k0xHex16)) : Json());
}

// Ids by hit count, most first; `unowned` collects hits no object owns (collision, a read-only layer).
class HitCounts {
public:
    void add(const std::string& id) {
        auto [it, fresh] = index_.try_emplace(id, counts_.size());
        if (fresh) counts_.emplace_back(id, 0);
        ++counts_[it->second].second;
    }
    void write(Json& out) const {
        std::vector<std::pair<std::string, u32>> sorted = counts_;
        std::ranges::stable_sort(sorted, [](const auto& a, const auto& b) { return a.second > b.second; });
        Json o = Json::object();
        for (std::size_t i = 0; i < sorted.size() && i < kMaxCountedIds; ++i) o.set(sorted[i].first, Json(sorted[i].second));
        out.set("hits_by_id", o);
        if (sorted.size() > kMaxCountedIds) out.set("ids_total", Json(static_cast<u32>(sorted.size())));
    }

private:
    std::unordered_map<std::string, std::size_t> index_;
    std::vector<std::pair<std::string, u32>>     counts_;
};

Result<Vec3> direction(const Json& j) {
    Vec3 d;
    if (read_vec3(j, d) && length(d) > 0.f) return normalized(d);
    const std::string& s = j.as_string();
    if (s.size() == 2 && (s[0] == '+' || s[0] == '-') && s[1] >= 'X' && s[1] <= 'Z') {
        Vec3 v{};
        axis_ref(v, s[1] - 'X') = s[0] == '+' ? 1.f : -1.f;
        return v;
    }
    return std::vector{agent_error("E_ARGS", "a direction is [x,y,z] or one of +X -X +Y -Y +Z -Z", "Example: \"dir\":\"-Y\"")};
}

Result<Aabb> box_of(const SceneSnapshot& snap, const Json& q) {
    const Json& b = q["box"];
    Vec3 lo, hi, c, h;
    if (read_vec3(b["lo"], lo) && read_vec3(b["hi"], hi))
        return Aabb{{std::min(lo.x, hi.x), std::min(lo.y, hi.y), std::min(lo.z, hi.z)}, {std::max(lo.x, hi.x), std::max(lo.y, hi.y), std::max(lo.z, hi.z)}};
    if (read_vec3(b["center"], c) && read_vec3(b["half"], h)) return box_around(c, {std::fabs(h.x), std::fabs(h.y), std::fabs(h.z)});
    if (q["region"].is_string()) {
        if (const auto index = snap.regions().find(q["region"].as_string())) return snap.regions().list[*index].box;
        return std::vector{agent_error("E_ARGS", "unknown region '" + q["region"].as_string() + "'", "The regions query lists them.")};
    }
    return std::vector{agent_error("E_ARGS", "needs box {lo,hi} or {center,half}, or region",
                                   "Example: \"box\":{\"lo\":[-10,-1,-10],\"hi\":[10,2,10]}")};
}

// Rays along one axis from the box face they enter, one per cell centre of the other two axes.
struct Grid {
    int axis{1}, ua{0}, va{2};
    f32 sign{-1.f};
    f32 lo_u{}, lo_v{}, su{}, sv{}, start{}, max{};
    u32 nu{1}, nv{1};

    Vec3 origin(u32 i, u32 j) const {
        const f32 centre = g_mutant_grid_half_cell ? 0.f : 0.5f;
        Vec3 p{};
        axis_ref(p, ua) = lo_u + (static_cast<f32>(i) + centre) * su;
        axis_ref(p, va) = lo_v + (static_cast<f32>(j) + centre) * sv;
        axis_ref(p, axis) = start;
        return p;
    }
    Vec3 dir() const {
        Vec3 d{};
        axis_ref(d, axis) = sign;
        return d;
    }
    u32 cells() const { return nu * nv; }
};

Result<Grid> parse_grid(const SceneSnapshot& snap, const Json& q) {
    Result<Aabb> box = box_of(snap, q);
    if (!box.ok()) return std::vector<Diagnostic>(box.diagnostics().begin(), box.diagnostics().end());
    const std::string dir = q["dir"].is_string() ? q["dir"].as_string() : std::string("-Y");
    if (dir.size() != 2 || (dir[0] != '+' && dir[0] != '-') || dir[1] < 'X' || dir[1] > 'Z')
        return std::vector{agent_error("E_ARGS", "a grid casts along an axis: dir is +X -X +Y -Y +Z -Z",
                                       "For other directions list the rays: \"rays\":[{\"from\":[0,5,0],\"dir\":[1,-1,0]}]")};
    Grid g;
    g.axis = dir[1] - 'X';
    g.sign = dir[0] == '-' ? -1.f : 1.f;
    g.ua = g.axis == 0 ? 1 : 0;
    g.va = g.axis == 2 ? 1 : 2;
    const Aabb& b = box.value();
    const f32 eu = axis_of(b.hi, g.ua) - axis_of(b.lo, g.ua), ev = axis_of(b.hi, g.va) - axis_of(b.lo, g.va);
    const auto count = [](f32 extent, f32 spacing) { return spacing > 0.f ? std::max<u32>(1, static_cast<u32>(std::ceil(extent / spacing - 1e-4f))) : 1u; };
    if (q["spacing"].is_number()) {
        const f32 s = std::max(0.01f, static_cast<f32>(q["spacing"].as_number()));
        g.nu = count(eu, s), g.nv = count(ev, s);
    } else if (const Json& c = q["cells"]; c.is_array() && c.size() == 2) {
        g.nu = std::max<u32>(1, static_cast<u32>(c[std::size_t{0}].as_number(1))), g.nv = std::max<u32>(1, static_cast<u32>(c[1].as_number(1)));
    } else {
        const f32 s = std::max(eu, ev) / std::clamp(static_cast<f32>(c.as_number(32)), 1.f, 1024.f);
        g.nu = count(eu, s), g.nv = count(ev, s);
    }
    if (static_cast<u64>(g.nu) * g.nv > kMaxGridCells)
        return std::vector{agent_error("E_LIMIT", "a grid of " + std::to_string(g.nu) + "x" + std::to_string(g.nv) + " cells; at most 16384",
                                       "Raise spacing or shrink the box; split a big area over several queries.")};
    g.su = eu / static_cast<f32>(g.nu), g.sv = ev / static_cast<f32>(g.nv);
    g.lo_u = axis_of(b.lo, g.ua), g.lo_v = axis_of(b.lo, g.va);
    g.start = g.sign < 0.f ? axis_of(b.hi, g.axis) : axis_of(b.lo, g.axis);
    g.max = q["max"].is_number() ? static_cast<f32>(q["max"].as_number()) : std::max(axis_of(b.hi, g.axis) - axis_of(b.lo, g.axis), 0.01f);
    return g;
}

void write_grid(Json& out, const Grid& g) {
    out.set("nu", Json(g.nu));
    out.set("nv", Json(g.nv));
    out.set("axes", std::string{kAxisLetter[g.ua], kAxisLetter[g.va]});
    Json first = Json::array(), step = Json::array();
    first.push(num(g.lo_u + 0.5f * g.su, 5)), first.push(num(g.lo_v + 0.5f * g.sv, 5));
    step.push(num(g.su, 5)), step.push(num(g.sv, 5));
    out.set("first", first);
    out.set("step", step);
    out.set(std::string("from_") + kAxisLetter[g.axis], num(g.start, 5));
    out.set("dir", std::string{g.sign < 0.f ? '-' : '+', kAxisLetter[g.axis]});
    out.set("max", num(g.max, 5));
}

Result<Json> run_ray_list(const Json& q, const BulkContext& ctx) {
    const Json& rays = q["rays"];
    if (!rays.is_array() || rays.size() == 0 || rays.size() > kMaxGridCells)
        return fail("E_ARGS", "rays lists 1-16384 {from, dir?, max?}", "Example: \"rays\":[{\"from\":[0,5,0],\"dir\":\"-Y\"}]");
    if (!take(ctx, rays.size())) return over_budget();
    const bool summary = q["summary"].as_bool(false);
    Json       rows = Json::array(), misses = Json::array();
    HitCounts  counts;
    u32        missed = 0;
    for (std::size_t i = 0; i < rays.size(); ++i) {
        const Json& ray = rays[i];
        Vec3 from;
        if (!read_vec3(ray["from"], from)) return fail("E_ARGS", "ray " + std::to_string(i) + " needs from:[x,y,z]", "Example: {\"from\":[0,5,0],\"dir\":\"-Y\"}");
        Result<Vec3> dir = direction(ray.find("dir") ? ray["dir"] : q["dir"].is_null() ? Json("-Y") : q["dir"]);
        if (!dir.ok()) return forward(dir);
        const f32 max = static_cast<f32>(ray["max"].as_number(q["max"].as_number(200)));
        const auto hit = ctx.cast(from, dir.value(), max);
        if (!hit) {
            if (missed++ < kMaxListed) misses.push(Json(static_cast<u32>(i)));
            continue;
        }
        counts.add(owner_of(ctx.snap, *hit));
        if (summary) continue;
        Json r = Json::array();
        r.push(Json(static_cast<u32>(i)));
        push_hit(r, ctx.snap, *hit);
        rows.push(std::move(r));
    }
    Json out = Json::object();
    out.set("rays", Json(static_cast<u32>(rays.size())));
    out.set("misses", Json(missed));
    out.set("missed_rays", misses);
    if (missed > kMaxListed) out.set("missed_truncated", true);
    counts.write(out);
    if (!summary) {
        out.set("cols", Json::parse(R"(["i","h","kind","dist","normal","material"])").value());
        out.set("rows", rows);
    }
    out.set("against_used", ctx.against_used);
    return out;
}

Result<Json> run_grid(const Json& q, const BulkContext& ctx) {
    if (q.find("rays")) return run_ray_list(q, ctx);
    Result<Grid> parsed = parse_grid(ctx.snap, q);
    if (!parsed.ok()) return forward(parsed);
    const Grid& g = parsed.value();
    if (!take(ctx, g.cells())) return over_budget();
    const bool summary = q["summary"].as_bool(false);
    Json       rows = Json::array(), miss_cells = Json::array();
    HitCounts  counts;
    u32        missed = 0;
    f32        near = 1e30f, far = -1e30f;
    for (u32 j = 0; j < g.nv; ++j) {
        for (u32 i = 0; i < g.nu; ++i) {
            const auto hit = ctx.cast(g.origin(i, j), g.dir(), g.max);
            if (!hit) {
                if (missed++ < kMaxListed) {
                    Json cell = Json::array();
                    cell.push(Json(i)), cell.push(Json(j));
                    miss_cells.push(std::move(cell));
                }
                continue;
            }
            counts.add(owner_of(ctx.snap, *hit));
            near = std::min(near, hit->distance), far = std::max(far, hit->distance);
            if (summary) continue;
            Json r = Json::array();
            r.push(Json(i)), r.push(Json(j));
            push_hit(r, ctx.snap, *hit);
            rows.push(std::move(r));
        }
    }
    Json out = Json::object();
    write_grid(out, g);
    out.set("cells", Json(g.cells()));
    out.set("misses", Json(missed));
    out.set("miss_cells", miss_cells);
    if (missed > kMaxListed) out.set("miss_cells_truncated", true);
    counts.write(out);
    if (near <= far) {
        Json range = Json::array();
        range.push(num(near, 3)), range.push(num(far, 3));
        out.set("dist_range", range);
    }
    if (!summary) {
        out.set("cols", Json::parse(R"(["i","j","h","kind","dist","normal","material"])").value());
        out.set("rows", rows);
    }
    out.set("against_used", ctx.against_used);
    return out;
}

Result<Json> run_visible(const Json& q, const BulkContext& ctx) {
    Vec3 from;
    std::optional<u32> from_row;
    if (!read_vec3(q["from"], from)) {
        Result<u32> r = resolve_row(ctx.snap, q["from"]);
        if (!r.ok()) return forward(r);
        from_row = r.value();
        from = center_of(ctx.snap.row(r.value()).bounds);
    }
    Result<Vec3> dir = direction(q["dir"].is_null() ? Json("+Z") : q["dir"]);
    if (!dir.ok()) return forward(dir);
    const f32 fov = std::clamp(static_cast<f32>(q["fov"].as_number(60)), 1.f, 170.f);
    const f32 range = std::max(0.1f, static_cast<f32>(q["range"].as_number(200)));
    const u32 n = std::clamp<u32>(static_cast<u32>(q["samples"].as_number(48)), 4, 128);
    const u32 max_rows = std::clamp<u32>(static_cast<u32>(q["max"].as_number(100)), 1, 1000);
    if (!take(ctx, static_cast<u64>(n) * n)) return over_budget();

    const Vec3 forward_dir = dir.value();
    const Vec3 up_ref = std::fabs(forward_dir.y) > 0.99f ? Vec3{0.f, 0.f, 1.f} : Vec3{0.f, 1.f, 0.f};
    const Vec3 right = normalized(cross(forward_dir, up_ref)), up = cross(right, forward_dir);
    const f32  spread = std::tan(fov * 0.5f * 3.14159265f / 180.f);
    struct Seen {
        u32 rays{};
        f32 nearest{1e30f};
    };
    std::unordered_map<u32, Seen> seen;
    u32 cast = 0, sky = 0, unowned = 0;
    for (u32 j = 0; j < n; ++j) {
        for (u32 i = 0; i < n; ++i) {
            const f32 x = (2.f * (static_cast<f32>(i) + 0.5f) / static_cast<f32>(n) - 1.f) * spread;
            const f32 y = (2.f * (static_cast<f32>(j) + 0.5f) / static_cast<f32>(n) - 1.f) * spread;
            if (x * x + y * y > spread * spread) continue;   // a round cone
            ++cast;
            const Vec3 d = normalized(forward_dir + right * x + up * y);
            auto hit = ctx.cast(from, d, range);
            // Standing inside the viewpoint object: look past its own faces.
            f32 travelled = 0.f;
            for (int step = 0; hit && from_row && hit->row == from_row && step < 8; ++step) {
                travelled += hit->distance + 0.01f;
                hit = ctx.cast(from + d * travelled, d, range - travelled);
                if (hit) hit->distance += travelled;
            }
            if (!hit) ++sky;
            else if (!hit->row) ++unowned;
            else {
                Seen& s = seen[*hit->row];
                ++s.rays;
                s.nearest = std::min(s.nearest, hit->distance);
            }
        }
    }
    std::vector<std::pair<u32, Seen>> order(seen.begin(), seen.end());
    std::ranges::sort(order, [&](const auto& a, const auto& b) {
        return a.second.rays != b.second.rays ? a.second.rays > b.second.rays : ctx.snap.row(a.first).nodeid < ctx.snap.row(b.first).nodeid;
    });
    Json rows = Json::array();
    for (std::size_t k = 0; k < order.size() && k < max_rows; ++k) {
        const ActorRow& row = ctx.snap.row(order[k].first);
        Json r = Json::array();
        r.push(Json(row.handle));
        r.push(Json(std::string(row_kind_name(row))));
        r.push(Json(order[k].second.rays));
        r.push(num(static_cast<double>(order[k].second.rays) / std::max<u32>(cast, 1), 3));
        r.push(num(order[k].second.nearest, 2));
        rows.push(std::move(r));
    }
    Json out = Json::object();
    out.set("from", vec_json(from));
    out.set("rays", Json(cast));
    out.set("sky", Json(sky));
    out.set("unowned", Json(unowned));
    out.set("objects_total", Json(static_cast<u32>(order.size())));
    out.set("cols", Json::parse(R"(["h","kind","rays","share","nearest"])").value());
    out.set("rows", rows);
    if (order.size() > max_rows) out.set("truncated", true);
    out.set("against_used", ctx.against_used);
    return out;
}

Result<Json> run_holes(const Json& q, const BulkContext& ctx) {
    Result<Grid> parsed = parse_grid(ctx.snap, q);
    if (!parsed.ok()) return forward(parsed);
    const Grid& g = parsed.value();
    if (!take(ctx, g.cells())) return over_budget();
    std::vector<std::optional<RayHit>> hits(g.cells());
    u32 missed = 0;
    for (u32 j = 0; j < g.nv; ++j)
        for (u32 i = 0; i < g.nu; ++i)
            if (!(hits[j * g.nu + i] = ctx.cast(g.origin(i, j), g.dir(), g.max))) ++missed;

    // Each 4-connected run of missed cells is one finding.
    std::vector<u8> visited(g.cells());
    Json findings = Json::array();
    std::vector<std::pair<u32, Json>> found;
    std::vector<u32> stack, cells;
    for (u32 seed = 0; seed < g.cells(); ++seed) {
        if (hits[seed] || visited[seed]) continue;
        cells.clear();
        stack.assign(1, seed);
        visited[seed] = 1;
        HitCounts near;
        std::unordered_map<std::string, u32> near_count;
        f32 level_sum = 0.f;
        u32 level_n = 0;
        while (!stack.empty()) {
            const u32 c = stack.back();
            stack.pop_back();
            cells.push_back(c);
            const u32 i = c % g.nu, j = c / g.nu;
            const auto visit = [&](u32 ni, u32 nj) {
                const u32 nc = nj * g.nu + ni;
                if (const auto& h = hits[nc]) {
                    ++near_count[owner_of(ctx.snap, *h)];
                    level_sum += axis_of(h->point, g.axis), ++level_n;
                } else if (!visited[nc]) {
                    visited[nc] = 1;
                    stack.push_back(nc);
                }
            };
            if (i > 0) visit(i - 1, j);
            if (i + 1 < g.nu) visit(i + 1, j);
            if (j > 0) visit(i, j - 1);
            if (j + 1 < g.nv) visit(i, j + 1);
        }
        u32 i0 = g.nu, i1 = 0, j0 = g.nv, j1 = 0;
        f32 ci = 0.f, cj = 0.f;
        for (const u32 c : cells) {
            const u32 i = c % g.nu, j = c / g.nu;
            i0 = std::min(i0, i), i1 = std::max(i1, i), j0 = std::min(j0, j), j1 = std::max(j1, j);
            ci += static_cast<f32>(i) + 0.5f, cj += static_cast<f32>(j) + 0.5f;
        }
        const f32 level = level_n ? level_sum / static_cast<f32>(level_n) : g.start + g.sign * g.max;
        Vec3 at{}, lo{}, hi{};
        axis_ref(at, g.ua) = g.lo_u + ci / static_cast<f32>(cells.size()) * g.su;
        axis_ref(at, g.va) = g.lo_v + cj / static_cast<f32>(cells.size()) * g.sv;
        axis_ref(at, g.axis) = axis_ref(lo, g.axis) = axis_ref(hi, g.axis) = level;
        axis_ref(lo, g.ua) = g.lo_u + static_cast<f32>(i0) * g.su, axis_ref(hi, g.ua) = g.lo_u + static_cast<f32>(i1 + 1) * g.su;
        axis_ref(lo, g.va) = g.lo_v + static_cast<f32>(j0) * g.sv, axis_ref(hi, g.va) = g.lo_v + static_cast<f32>(j1 + 1) * g.sv;
        std::vector<std::pair<std::string, u32>> ranked(near_count.begin(), near_count.end());
        std::erase_if(ranked, [](const auto& p) { return p.first == "unowned"; });
        std::ranges::sort(ranked, [](const auto& a, const auto& b) { return a.second != b.second ? a.second > b.second : a.first < b.first; });
        Json near_ids = Json::array();
        for (std::size_t k = 0; k < ranked.size() && k < 4; ++k) near_ids.push(Json(ranked[k].first));
        Json f = Json::object();
        f.set("kind", "hole");
        f.set("at", vec_json(at));
        f.set("cells", Json(static_cast<u32>(cells.size())));
        f.set("area_m2", num(static_cast<f32>(cells.size()) * g.su * g.sv));
        f.set("lo", vec_json(lo));
        f.set("hi", vec_json(hi));
        f.set("near", near_ids);
        f.set("fix", ranked.empty() ? std::string("nothing borders this gap inside the box: widen the box, or check its height spans the surface")
                                    : "cover the gap: copy a neighbour into it (create {from:{copy_of:\"" + ranked[0].first +
                                          "\"}}), or undo the delete that opened it");
        if (!g_mutant_holes_no_findings) found.emplace_back(static_cast<u32>(cells.size()), std::move(f));
    }
    std::ranges::stable_sort(found, [](const auto& a, const auto& b) { return a.first > b.first; });
    for (std::size_t k = 0; k < found.size() && k < kMaxFindings; ++k) findings.push(std::move(found[k].second));
    Json out = Json::object();
    write_grid(out, g);
    out.set("cells", Json(g.cells()));
    out.set("misses", Json(missed));
    out.set("clean", missed == 0);
    out.set("findings_total", Json(static_cast<u32>(found.size())));
    out.set("findings", findings);
    out.set("against_used", ctx.against_used);
    return out;
}

f32 volume(const Aabb& b) {
    return std::max(0.f, b.hi.x - b.lo.x) * std::max(0.f, b.hi.y - b.lo.y) * std::max(0.f, b.hi.z - b.lo.z);
}
Aabb padded(const Aabb& b, f32 pad) { return {b.lo - Vec3{pad, pad, pad}, b.hi + Vec3{pad, pad, pad}}; }

Result<Json> run_overlaps(const Json& q, const BulkContext& ctx) {
    const SceneSnapshot& snap = ctx.snap;
    std::vector<u8> in_scope(snap.size());
    std::vector<u32> scope;
    if (q.find("box") || q.find("region")) {
        Result<Aabb> box = box_of(snap, q);
        if (!box.ok()) return forward(box);
        scope = ctx.sq.overlap(box.value());
    } else {
        for (u32 r = 0; r < snap.size(); ++r) scope.push_back(r);
    }
    std::erase_if(scope, [&](u32 r) { return (snap.row(r).tags & kTagBackdrop) || !(snap.row(r).tags & kTagHasMesh); });
    for (const u32 r : scope) in_scope[r] = 1;
    std::vector<u8> named(snap.size());
    bool by_ids = false;
    if (const Json* ids = q.find("ids")) {
        for (const Json& id : ids->items()) {
            Result<u32> r = resolve_row(snap, id);
            if (!r.ok()) return forward(r);
            named[r.value()] = 1, by_ids = true;
        }
    }
    const f32 min_iou = std::clamp(static_cast<f32>(q["min_iou"].as_number(0.9)), 0.5f, 1.f);
    std::vector<std::string> sources(ctx.drawn ? snap.size() : 0);
    std::vector<u8> source_known(sources.size());
    const auto source = [&](u32 r) -> const std::string& {
        if (!source_known[r]) sources[r] = ctx.drawn->source_key(snap.row(r)), source_known[r] = 1;
        return sources[r];
    };
    const auto same_source = [&](u32 a, u32 b) {
        if (g_mutant_overlap_no_dups) return false;
        if (ctx.drawn) return !source(a).empty() && source(a) == source(b);
        const ActorRow &x = snap.row(a), &y = snap.row(b);
        return x.mat_count == y.mat_count && x.mats == y.mats;
    };

    std::vector<Json> findings;
    std::unordered_map<std::string, u32> counts;
    u64 pairs = 0;
    const auto add = [&](Json f) {
        ++counts[f["kind"].as_string()];
        findings.push_back(std::move(f));
    };
    // A surface check alone skips the pair scan; level-wide scans list only duplicates, since stock maps stack
    // different meshes in one box all the time (a panel and its glow layer).
    const bool scan_pairs = !q.find("surface") || q["pairs"].as_bool(false);
    const bool same_space = q["same_space"].as_bool(q.find("ids") != nullptr || q.find("box") != nullptr);
    for (const u32 a : scan_pairs ? std::span<const u32>(scope) : std::span<const u32>()) {
        const Aabb& ba = snap.row(a).bounds;
        const f32 tol = std::max(0.02f, 0.01f * length(ba.hi - ba.lo));
        for (const u32 b : ctx.sq.overlap(ba)) {
            if (b <= a || !in_scope[b] || (by_ids && !named[a] && !named[b])) continue;
            ++pairs;
            const Aabb& bb = snap.row(b).bounds;
            const bool near_identical = std::fabs(ba.lo.x - bb.lo.x) <= tol && std::fabs(ba.lo.y - bb.lo.y) <= tol && std::fabs(ba.lo.z - bb.lo.z) <= tol &&
                                        std::fabs(ba.hi.x - bb.hi.x) <= tol && std::fabs(ba.hi.y - bb.hi.y) <= tol && std::fabs(ba.hi.z - bb.hi.z) <= tol;
            const Aabb pa = padded(ba, 0.01f), pb = padded(bb, 0.01f);
            const f32  shared = volume(intersection(pa, pb));
            const f32  iou = shared / std::max(volume(pa) + volume(pb) - shared, 1e-9f);
            if (!near_identical && iou < min_iou) continue;
            const bool duplicate = near_identical && same_source(a, b);
            if (!duplicate && !same_space) continue;
            const std::string &ha = snap.row(a).handle, &hb = snap.row(b).handle;
            Json f = Json::object();
            f.set("kind", duplicate ? "duplicate" : "same_space");
            f.set("at", vec_json(center_of(intersection(ba, bb))));
            Json ids = Json::array();
            ids.push(Json(ha)), ids.push(Json(hb));
            f.set("ids", ids);
            f.set("iou", num(iou, 3));
            f.set("fix", duplicate ? "delete " + hb + " if it is an accidental copy of " + ha + " (the same mesh in the same place)"
                                   : "two different meshes fill one box: keep the one you meant and delete the other (an old piece left under its replacement?)");
            add(std::move(f));
        }
    }

    u32 surface_checked = 0;
    if (const Json* surface_id = q.find("surface")) {
        if (!ctx.drawn) return fail("E_ARGS", "surface checks read the viewport's triangles", "Run the read on the open level (main thread).");
        Result<u32> sr = resolve_row(snap, *surface_id);
        if (!sr.ok()) return forward(sr);
        const ActorRow& s = snap.row(sr.value());
        const Vec3 se = s.bounds.hi - s.bounds.lo;
        const int  k = se.x <= se.y && se.x <= se.z ? 0 : se.y <= se.z ? 1 : 2;   // the surface's thin axis
        const int  ua = k == 0 ? 1 : 0, va = k == 2 ? 1 : 2;
        constexpr f32 kMargin = 0.02f;
        for (const u32 c : ctx.sq.overlap(s.bounds)) {
            const ActorRow& row = snap.row(c);
            if (c == sr.value() || (row.tags & kTagBackdrop) || !(row.tags & kTagHasMesh) || !in_scope[c]) continue;
            if (contains(row.bounds, s.bounds.lo) && contains(row.bounds, s.bounds.hi)) continue;   // an enclosing shell
            ++surface_checked;
            const Aabb   foot = intersection(row.bounds, s.bounds);
            const f32    below_start = axis_of(row.bounds.lo, k) - 0.05f;
            const f32    span = axis_of(row.bounds.hi, k) - axis_of(row.bounds.lo, k) + 0.1f;
            f32 level_sum = 0.f;
            u32 level_n = 0;
            for (int sj = 0; sj < 3; ++sj) {
                for (int si = 0; si < 3; ++si) {
                    Vec3 o{}, d{};
                    axis_ref(o, ua) = axis_of(foot.lo, ua) + (static_cast<f32>(si) + 0.5f) / 3.f * (axis_of(foot.hi, ua) - axis_of(foot.lo, ua));
                    axis_ref(o, va) = axis_of(foot.lo, va) + (static_cast<f32>(sj) + 0.5f) / 3.f * (axis_of(foot.hi, va) - axis_of(foot.lo, va));
                    axis_ref(o, k) = below_start;
                    axis_ref(d, k) = 1.f;
                    if (const auto t = ctx.drawn->crossing(s, o, d, span)) level_sum += below_start + *t, ++level_n;
                }
            }
            if (level_n == 0) continue;
            const f32 level = level_sum / static_cast<f32>(level_n);
            const f32 below = level - axis_of(row.bounds.lo, k), above = axis_of(row.bounds.hi, k) - level;
            if (std::min(below, above) <= kMargin) continue;
            Aabb low = row.bounds, high = row.bounds;
            axis_ref(low.hi, k) = level - kMargin;
            axis_ref(high.lo, k) = level + kMargin;
            if (!ctx.drawn->intersects_box(row, low) || !ctx.drawn->intersects_box(row, high)) continue;
            const f32 depth = std::min(below, above);
            Vec3 move{}, at = center_of(foot);
            axis_ref(move, k) = below < above ? below + 0.01f : -(above + 0.01f);
            axis_ref(at, k) = level;
            Json f = Json::object();
            f.set("kind", "pokes_through");
            f.set("at", vec_json(at));
            Json ids = Json::array();
            ids.push(Json(row.handle)), ids.push(Json(s.handle));
            f.set("ids", ids);
            f.set("depth_m", num(depth, 3));
            f.set("move", vec_json(move, 3));
            f.set("fix", "move " + row.handle + " by the `move` offset to clear " + s.handle + ", or delete it");
            add(std::move(f));
        }
    }

    Json list = Json::array();
    for (std::size_t i = 0; i < findings.size() && i < kMaxFindings; ++i) list.push(std::move(findings[i]));
    Json by_kind = Json::object();
    for (const char* kind : {"duplicate", "same_space", "pokes_through"}) by_kind.set(kind, Json(counts[kind]));
    Json out = Json::object();
    out.set("rows_checked", Json(static_cast<u32>(scope.size())));
    out.set("pairs_checked", Json(static_cast<u64>(pairs)));
    if (q.find("surface")) out.set("surface_candidates", Json(surface_checked));
    out.set("counts", by_kind);
    out.set("findings_total", Json(static_cast<u32>(findings.size())));
    out.set("findings", list);
    if (findings.size() > kMaxFindings) out.set("truncated", true);
    return out;
}

}  // namespace

bool is_bulk_query(std::string_view kind) noexcept {
    return kind == "grid" || kind == "visible" || kind == "holes" || kind == "overlaps";
}

Result<Json> run_bulk_query(const Json& q, const BulkContext& ctx) {
    const std::string& kind = q["q"].as_string();
    if (kind == "grid") return run_grid(q, ctx);
    if (kind == "visible") return run_visible(q, ctx);
    if (kind == "holes") return run_holes(q, ctx);
    return run_overlaps(q, ctx);
}

}  // namespace echo::agent
