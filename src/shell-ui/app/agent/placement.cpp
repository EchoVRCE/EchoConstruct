#include "agent/placement.hpp"
#include "agent/row_source.hpp"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <random>

#include "agent/drawn_geometry.hpp"
#include "agent/spatial_math.hpp"

namespace echo::agent {

namespace {

constexpr f32 kRestingTolerance = 0.005f;   // boxes touching within 5 mm rest on each other, they do not collide
constexpr u32 kMaxCandidates = 256;
constexpr f32 kSpiralStep = 0.25f;

Result<u32> not_found(std::string what) {
    return std::vector{agent_error("E_NOT_FOUND", "no actor matches " + what, "Use a handle from scene find, nodeid:0x<hex> or an exact label.")};
}

std::vector<u32> rows_containing(const SpatialQueries& q, Vec3 p) {
    std::vector<u32> inside = q.overlap(box_around(p, {1e-4f, 1e-4f, 1e-4f}));
    std::erase_if(inside, [&](u32 r) { return !contains(q.snapshot().row(r).bounds, p); });
    return inside;
}

// AABB overlap is the broad phase only: a row the viewport draws where it stands blocks where its triangles cross
// the box shrunk by the resting tolerance. A row moved earlier in the batch (not redrawn yet) keeps its box.
bool blocks(const SpatialQueries& q, const ActorRow& row, const Aabb& box) {
    const DrawnGeometry* drawn = q.drawn();
    if (!drawn || !drawn->current(row)) return true;
    if (g_mutant_placement_misses_triangles) return false;
    const Vec3 in{kRestingTolerance, kRestingTolerance, kRestingTolerance};
    return drawn->intersects_box(row, {box.lo + in, box.hi - in});
}

Result<Vec3> point_of(const SceneSnapshot& snap, const Json& j, std::optional<u32>* row = nullptr) {
    Vec3 p;
    if (read_vec3(j, p)) return p;
    Result<u32> r = resolve_row(snap, j);
    if (!r.ok()) return std::vector<Diagnostic>(r.diagnostics().begin(), r.diagnostics().end());
    if (row) *row = r.value();
    return center_of(snap.row(r.value()).bounds);
}

Result<Relation> bad(std::string message) {
    return std::vector{agent_error("E_PLACEMENT_ARGS", std::move(message),
                                   "Give an anchor (at, near, between or on) and optional facing, yaw, offset, grid_snap, avoid_overlap.")};
}

Quat quat_from_to(Vec3 from, Vec3 to) noexcept {
    const Vec3 c = cross(from, to);
    const f32  d = dot(from, to);
    if (d < -0.9999f) return {1.f, 0.f, 0.f, 0.f};
    const f32 s = std::sqrt((1.f + d) * 2.f);
    return {c.x / s, c.y / s, c.z / s, s * 0.5f};
}

std::string fmt(const char* f, double a, double b) {
    char buf[96];
    std::snprintf(buf, sizeof buf, f, a, b);
    return buf;
}

f32 wrap_yaw(f32 yaw) noexcept {
    while (yaw > 180.f) yaw -= 360.f;
    while (yaw <= -180.f) yaw += 360.f;
    return yaw;
}

}  // namespace

std::optional<RayHit> surface_below(const SpatialQueries& q, Vec3 p, std::span<const u32> exclude, f32 max) {
    const Vec3           start = p + Vec3{0.f, 0.5f, 0.f};
    const Vec3           down{0.f, -1.f, 0.f};
    const SceneSnapshot& snap  = q.snapshot();
    const DrawnGeometry* drawn = q.drawn();
    std::vector<u32>      skip(exclude.begin(), exclude.end());
    std::optional<RayHit> best;
    const auto            reach = [&] { return best ? best->distance : max; };
    const auto            take  = [&](u32 row, f32 d) { best = RayHit{row, d, start + down * d, {}}; };
    for (const u32 r : rows_containing(q, start)) {
        if (std::find(exclude.begin(), exclude.end(), r) != exclude.end()) continue;
        skip.push_back(r);
        if (drawn && drawn->current(snap.row(r)))
            if (const auto d = drawn->crossing(snap.row(r), start, down, reach())) take(r, *d);
    }
    for (u32 looked = 0; looked < 64; ++looked) {
        const auto hit = q.raycast(start, down, reach(), skip);
        if (!hit) break;
        if (!hit->row || !drawn || !drawn->current(snap.row(*hit->row))) {
            best = hit;
            break;
        }
        skip.push_back(*hit->row);   // its box is entered; its triangles may lie lower, or miss the ray
        if (const auto d = drawn->crossing(snap.row(*hit->row), start, down, reach())) take(*hit->row, *d);
    }
    return best;
}

Vec3 bottom_centre(const Aabb& b) noexcept { return {(b.lo.x + b.hi.x) * 0.5f, b.lo.y, (b.lo.z + b.hi.z) * 0.5f}; }

Result<u32> resolve_row(const SceneSnapshot& snap, const Json& id) {
    if (!id.is_string()) return not_found("a non-string id");
    const std::string& s = id.as_string();
    if (handle_kind(s) == HandleKind::Actor) {
        if (const auto r = snap.find_handle(s)) return *r;
        return not_found("handle " + s);
    }
    // A nodeid, like a label, may be shared: twins are refused as ambiguous rather than one picked at random.
    std::vector<u32> hits;
    std::string      what;
    if (s.starts_with("nodeid:")) {
        const auto [first, end] = snap.nodeid_rows(std::strtoull(s.c_str() + 7, nullptr, 16));
        for (u32 i = first; i < end; ++i) hits.push_back(i);
        what = s;
    } else {
        u32 index = 0;
        for (const ActorRow& r : snap.rows()) {
            if (r.name == s) hits.push_back(index);
            ++index;
        }
        what = "label '" + s + "'";
    }
    if (hits.size() == 1) return hits.front();
    if (hits.empty()) return not_found(what);
    std::string candidates;
    for (std::size_t i = 0; i < hits.size() && i < 5; ++i) candidates += (i ? ", " : "") + snap.row(hits[i]).handle;
    return std::vector{agent_error("E_AMBIGUOUS", what + " names " + std::to_string(hits.size()) + " actors: " + candidates,
                                   "Use one of the handles.")};
}

Result<Relation> parse_relation(const SceneSnapshot& snap, const Json& j) {
    if (!j.is_object()) return bad("a relation must be an object");
    Relation rel;
    const auto fail_from = [](const auto& r) { return Result<Relation>(std::vector<Diagnostic>(r.diagnostics().begin(), r.diagnostics().end())); };
    if (const Json* v = j.find("at")) {
        Vec3 p;
        if (!read_vec3(*v, p)) return bad("at expects [x,y,z]");
        rel.at = p;
    }
    if (const Json* v = j.find("near")) {
        Result<Vec3> p = point_of(snap, *v, &rel.near_row);
        if (!p.ok()) return fail_from(p);
        rel.near = p.value();
        rel.dist = static_cast<f32>(j["dist"].as_number(0));
    }
    if (const Json* v = j.find("between")) {
        if (!v->is_array() || v->size() != 2) return bad("between expects two ids or points");
        Result<Vec3> a = point_of(snap, (*v)[std::size_t{0}]), b = point_of(snap, (*v)[1]);
        if (!a.ok()) return fail_from(a);
        if (!b.ok()) return fail_from(b);
        rel.between = std::pair{a.value(), b.value()};
        rel.t = static_cast<f32>(std::clamp(j["t"].as_number(0.5), 0.0, 1.0));
    }
    if (const Json* v = j.find("on")) {
        if (v->as_string() == "floor") {
            rel.on = Relation::On::Floor;
        } else {
            Result<u32> r = resolve_row(snap, v->is_object() ? (*v)["surface_of"] : *v);
            if (!r.ok()) return fail_from(r);
            rel.on = Relation::On::Row;
            rel.on_row = r.value();
        }
    }
    if (const Json* v = j.find("align")) rel.align = v->as_string();
    if (const Json* v = j.find("facing")) {
        const std::string& dir = v->as_string();
        if (dir == "+Z") rel.yaw = 0.f;
        else if (dir == "+X") rel.yaw = 90.f;
        else if (dir == "-Z") rel.yaw = 180.f;
        else if (dir == "-X") rel.yaw = -90.f;
        else {
            Result<Vec3> p = point_of(snap, *v);
            if (!p.ok()) return fail_from(p);
            rel.facing = p.value();
        }
    }
    if (const Json* v = j.find("yaw")) rel.yaw = static_cast<f32>(v->as_number());
    if (const Json* v = j.find("offset"); v && !read_vec3(*v, rel.offset)) return bad("offset expects [x,y,z]");
    rel.grid_snap = static_cast<f32>(std::max(0.0, j["grid_snap"].as_number(0)));
    rel.snap_surface = j["snap"].as_string() == "surface";
    rel.keep_upright = j["keep_upright"].as_bool(true);
    rel.avoid_overlap = j["avoid_overlap"].as_bool(false);
    rel.clearance = static_cast<f32>(std::max(0.0, j["clearance"].as_number(0)));
    if (const Json* v = j.find("drop_max")) {
        if (!v->is_number() || v->as_number() < 0) return bad("drop_max expects metres, 0 or more");
        rel.drop_max = static_cast<f32>(v->as_number());
    }
    if (const Json* v = j.find("region")) {
        rel.region = snap.regions().find(v->as_string());
        if (!rel.region) return bad("unknown region '" + v->as_string() + "'; read space regions lists them");
    }
    if (const Json* v = j.find("exclude")) {
        for (const Json& id : v->items()) {
            Result<u32> r = resolve_row(snap, id);
            if (!r.ok()) return fail_from(r);
            rel.exclude.push_back(r.value());
        }
    }
    if (!rel.at && !rel.near && !rel.between && rel.on != Relation::On::Row) return bad("no anchor: give at, near, between or on:<id>");
    return rel;
}

Aabb footprint_box(Vec3 pivot, f32 yaw_deg, const Footprint& fp) noexcept {
    const Quat yaw = quat_from_yaw_deg(yaw_deg);
    const Vec3 bc = pivot - quat_rotate(yaw, fp.pivot);
    const f32  c = std::fabs(std::cos(yaw_deg * kDegToRad)), s = std::fabs(std::sin(yaw_deg * kDegToRad));
    const f32  hx = c * fp.half.x + s * fp.half.z, hz = s * fp.half.x + c * fp.half.z;
    return {{bc.x - hx, bc.y, bc.z - hz}, {bc.x + hx, bc.y + 2.f * fp.half.y, bc.z + hz}};
}

PlacementCheck check_placement(const SpatialQueries& q, Vec3 pivot, f32 yaw_deg, const Footprint& fp, std::span<const u32> exclude,
                               f32 clearance) {
    PlacementCheck out;
    Aabb box = footprint_box(pivot, yaw_deg, fp);
    box.lo = box.lo - Vec3{clearance, clearance, clearance};
    box.hi = box.hi + Vec3{clearance, clearance, clearance};
    for (const u32 r : q.overlap(box, exclude)) {
        const ActorRow& row = q.snapshot().row(r);
        const f32       pen = penetration(box, row.bounds);
        if (pen > kRestingTolerance && blocks(q, row, box)) out.collisions.push_back({r, pen});
    }
    out.fits = out.collisions.empty();
    const Aabb tight = footprint_box(pivot, yaw_deg, fp);
    const Vec3 bc = bottom_centre(tight);
    if (const auto below = q.raycast(bc + Vec3{0.f, 0.01f, 0.f}, {0.f, -1.f, 0.f}, 200.f, exclude); below && below->row)
        out.support = std::pair{*below->row, std::max(0.f, below->distance - 0.01f)};
    const Vec3 top{bc.x, tight.hi.y - 0.01f, bc.z};
    if (const auto above = q.raycast(top, {0.f, 1.f, 0.f}, 200.f, exclude)) out.clearance_up = std::max(0.f, above->distance - 0.01f);
    return out;
}

Result<PlacedPose> solve_placement(const SceneSnapshot& snap, const SpatialQueries& q, const Relation& rel, const Footprint& fp) {
    std::vector<u32> exclude = rel.exclude;
    Vec3 anchor{};
    if (rel.between) {
        anchor = rel.between->first + (rel.between->second - rel.between->first) * rel.t;
    } else if (rel.near) {
        anchor = *rel.near;
        if (rel.dist > 0.f) {
            Vec3 away = rel.facing ? *rel.facing - *rel.near
                        : snap.regions().team_axis ? snap.regions().team_axis->center - *rel.near
                                                    : Vec3{1.f, 0.f, 0.f};
            away.y = 0.f;
            if (length(away) < 1e-4f) away = {1.f, 0.f, 0.f};
            anchor = anchor + normalized(away) * rel.dist;
        }
    } else if (rel.at) {
        anchor = *rel.at;
    }
    f32 yaw = rel.yaw.value_or(0.f);
    std::vector<u32> anchor_rows = rel.on_tree;
    if (anchor_rows.empty() && rel.on_row) anchor_rows.push_back(*rel.on_row);
    // The anchor's surface under the footprint: the highest point its rows offer below the footprint's centre and
    // corners (their triangles where the viewport drew them, else their box tops).
    const auto footprint_probes = [](Vec3 at, Vec3 h, f32 y) {
        const f32 ix = h.x * 0.9f, iz = h.z * 0.9f;
        return std::array<Vec3, 5>{{{at.x, y, at.z}, {at.x - ix, y, at.z - iz}, {at.x + ix, y, at.z - iz}, {at.x - ix, y, at.z + iz}, {at.x + ix, y, at.z + iz}}};
    };
    const auto surface_top = [&](const Aabb& b, Vec3 at, Vec3 h) {
        const f32  from = b.hi.y + 0.5f, reach = b.hi.y - b.lo.y + 1.f;
        const std::array<Vec3, 5> probes = footprint_probes(at, h, from);
        const DrawnGeometry* drawn = q.drawn();
        std::optional<f32>   top;
        for (const u32 r : anchor_rows) {
            const ActorRow& row  = snap.row(r);
            const bool      mesh = drawn && drawn->current(row);
            for (const Vec3& o : probes) {
                if (mesh) {
                    if (const auto d = drawn->crossing(row, o, {0.f, -1.f, 0.f}, reach)) top = std::max(top.value_or(-INFINITY), from - *d);
                } else if (o.x >= row.bounds.lo.x && o.x <= row.bounds.hi.x && o.z >= row.bounds.lo.z && o.z <= row.bounds.hi.z) {
                    top = std::max(top.value_or(-INFINITY), row.bounds.hi.y);
                }
            }
        }
        return top.value_or(b.hi.y);
    };
    // A piece the anchor is set into (a pad sunk in a floor) can be drawn above the anchor's drawn top under the
    // footprint. The object stands on that piece instead, never higher than the anchor's box top.
    const auto surroundings_top = [&](Vec3 at, Vec3 h, f32 top, f32 ceiling, std::optional<u32>& support) {
        const DrawnGeometry* drawn = q.drawn();
        const f32            from = ceiling + kRestingTolerance;
        if (!drawn || from <= top) return top;
        const std::array<Vec3, 5> probes = footprint_probes(at, h, from);
        for (const u32 r : q.overlap({{at.x - h.x, top, at.z - h.z}, {at.x + h.x, from, at.z + h.z}}, exclude)) {
            const ActorRow& row = snap.row(r);
            if (!drawn->current(row)) continue;
            for (const Vec3& o : probes) {
                if (const auto d = drawn->crossing(row, o, {0.f, -1.f, 0.f}, from - top); d && from - *d > top) {
                    top = from - *d;
                    support = r;
                }
            }
        }
        return top;
    };
    const auto support_top = [&](Vec3 p, std::optional<u32>& support) -> Vec3 {
        Aabb b = snap.row(anchor_rows.front()).bounds;
        for (const u32 r : anchor_rows) b = merged(b, snap.row(r).bounds);
        const Aabb  probe = footprint_box({}, yaw, fp);
        const Vec3  h = half_of(probe);
        Vec3 out{p.x, b.hi.y, p.z};
        if (rel.align == "top-center" && !rel.at && !rel.near && !rel.between) out = {center_of(b).x, b.hi.y, center_of(b).z};
        if (rel.align == "edge:+X") out.x = b.hi.x - h.x;
        if (rel.align == "edge:-X") out.x = b.lo.x + h.x;
        if (rel.align == "edge:+Z") out.z = b.hi.z - h.z;
        if (rel.align == "edge:-Z") out.z = b.lo.z + h.z;
        out.x = std::clamp(out.x, std::min(b.lo.x + h.x, center_of(b).x), std::max(b.hi.x - h.x, center_of(b).x));
        out.z = std::clamp(out.z, std::min(b.lo.z + h.z, center_of(b).z), std::max(b.hi.z - h.z, center_of(b).z));
        out.y = surroundings_top(out, h, surface_top(b, out, h), b.hi.y, support);
        return out;
    };
    std::vector<std::string> unmet;
    const bool snapping = rel.on == Relation::On::Floor || rel.snap_surface;
    // Where the footprint's bottom-centre lands for a requested bottom-centre `p`, and the row it stands on.
    const auto settle = [&](Vec3 p, bool& ok, std::optional<u32>& support) -> Vec3 {
        ok = true;
        support.reset();
        if (rel.on == Relation::On::Row) return support_top(p, support);
        if (!snapping) return p;
        const auto hit = surface_below(q, p, exclude, rel.drop_max ? *rel.drop_max + 0.5f : 200.f);
        if (!hit) {
            ok = rel.drop_max.has_value();   // nothing within the drop: the anchor's height stands
            return p;
        }
        support = hit->row;
        return {p.x, hit->point.y, p.z};
    };
    anchor = anchor + rel.offset;
    if (rel.on == Relation::On::Row) exclude.insert(exclude.end(), anchor_rows.begin(), anchor_rows.end());
    bool               supported = true;
    std::optional<u32> base_support;
    Vec3               base = settle(anchor, supported, base_support);
    if (!supported) unmet.push_back("on: no surface below the anchor");
    if (rel.facing) yaw = yaw_deg_toward(base, *rel.facing);

    const auto snapped = [&](Vec3 p) {
        if (rel.grid_snap > 0.f) {
            p.x = std::round(p.x / rel.grid_snap) * rel.grid_snap;
            p.z = std::round(p.z / rel.grid_snap) * rel.grid_snap;
            if (!snapping && rel.on != Relation::On::Row) p.y = std::round(p.y / rel.grid_snap) * rel.grid_snap;
        }
        return p;
    };
    const Quat yaw_q = quat_from_yaw_deg(yaw);
    const auto pivot_of = [&](Vec3 bc) { return bc + quat_rotate(yaw_q, fp.pivot); };
    const auto in_region = [&](Vec3 bc) { return !rel.region || snap.regions().list[*rel.region].contains(bc + Vec3{0.f, fp.half.y, 0.f}); };

    // What the object stands on, or is placed inside, is not an obstacle: the anchor's whole tree, or the support.
    const auto check_at = [&](Vec3 c, const std::optional<u32>& support) {
        if (!support) return check_placement(q, pivot_of(c), yaw, fp, exclude, rel.clearance);
        std::vector<u32> with = exclude;
        with.push_back(*support);
        return check_placement(q, pivot_of(c), yaw, fp, with, rel.clearance);
    };
    Vec3               chosen = snapped(base);
    std::optional<u32> chosen_support = base_support;
    PlacementCheck     check = check_at(chosen, chosen_support);
    if (rel.avoid_overlap && (!check.fits || !in_region(chosen))) {
        f32  best_pen = INFINITY;
        Vec3 best = chosen;
        std::optional<u32> best_support = chosen_support;
        bool found = false;
        u32  tried = 0;
        for (u32 ring = 1; tried < kMaxCandidates && !found; ++ring) {
            const u32 around = 8 * ring;
            for (u32 i = 0; i < around && tried < kMaxCandidates; ++i, ++tried) {
                const f32 a = 2.f * kPi * static_cast<f32>(i) / static_cast<f32>(around);
                const f32 r = kSpiralStep * static_cast<f32>(ring);
                bool               ok = true;
                std::optional<u32> support;
                const Vec3 c = snapped(settle(base + Vec3{r * std::cos(a), 0.f, r * std::sin(a)}, ok, support));
                if (!ok || !in_region(c)) continue;
                const PlacementCheck cc = check_at(c, support);
                if (cc.fits) {
                    chosen = c, chosen_support = support, check = cc, found = true;
                    break;
                }
                f32 pen = 0.f;
                for (const auto& [row, p] : cc.collisions) pen += p;
                if (pen < best_pen) best_pen = pen, best = c, best_support = support;
            }
        }
        if (!found) {
            chosen = best;
            check = check_at(chosen, best_support);
        }
    }
    for (const auto& [row, pen] : check.collisions)
        if (unmet.size() < 6) unmet.push_back("overlap: " + snap.row(row).handle + fmt(" by %.2f m", pen, 0));
    if (!in_region(chosen)) unmet.push_back("region: outside " + snap.regions().list[*rel.region].name);
    if (rel.near && rel.dist > 0.f) {
        Vec3 d = chosen - *rel.near;
        d.y = 0.f;
        if (std::fabs(length(d) - rel.dist) > 0.1f) unmet.push_back(fmt("dist: wanted %.2f, got %.2f", rel.dist, length(d)));
    }

    PlacedPose pose;
    pose.pos = pivot_of(chosen);
    pose.yaw = wrap_yaw(yaw);
    pose.rot = yaw_q;
    pose.residual.moved_m = length(chosen - anchor);
    pose.residual.satisfied = check.fits && in_region(chosen) && supported;
    pose.residual.unmet = std::move(unmet);
    return pose;
}

std::vector<Vec3> free_space(const SpatialQueries& q, const Region& region, const Footprint& fp, u32 n, f32 min_spacing, u32 seed) {
    std::vector<Vec3> candidates;
    const Aabb& b = region.box;
    f32 step = 0.5f;
    while (((b.hi.x - b.lo.x) / step) * ((b.hi.z - b.lo.z) / step) > 16384.f) step *= 2.f;
    const f32 top = b.hi.y + 1.f;
    for (f32 x = b.lo.x + step * 0.5f; x < b.hi.x; x += step) {
        for (f32 z = b.lo.z + step * 0.5f; z < b.hi.z; z += step) {
            const auto hit = surface_below(q, {x, top - 0.5f, z}, {}, top - b.lo.y + 1.f);
            if (!hit || !region.contains(hit->point + Vec3{0.f, 0.01f, 0.f})) continue;
            const Vec3 pivot = hit->point + fp.pivot;
            const u32  support[1] = {hit->row.value_or(0)};
            const std::span<const u32> stands_on = hit->row ? std::span<const u32>(support) : std::span<const u32>{};
            if (check_placement(q, pivot, 0.f, fp, stands_on).fits) candidates.push_back(pivot);
        }
    }
    std::mt19937 rng(seed);
    for (std::size_t i = candidates.size(); i > 1; --i) std::swap(candidates[i - 1], candidates[rng() % i]);
    std::vector<Vec3> picked;
    for (const Vec3& c : candidates) {
        if (picked.size() >= n) break;
        const bool spaced = std::all_of(picked.begin(), picked.end(), [&](const Vec3& p) { return length(p - c) >= min_spacing; });
        if (spaced) picked.push_back(c);
    }
    return picked;
}

std::vector<PlacedPose> align_rows(const SceneSnapshot& snap, std::span<const u32> rows, int axis, int mode) {
    std::vector<PlacedPose> out;
    if (rows.empty()) return out;
    const auto key = [&](const Aabb& b) {
        return mode < 0 ? axis_of(b.lo, axis) : mode > 0 ? axis_of(b.hi, axis) : axis_of(center_of(b), axis);
    };
    f32 target = mode < 0 ? INFINITY : mode > 0 ? -INFINITY : 0.f;
    for (const u32 r : rows) {
        const f32 k = key(snap.row(r).bounds);
        target = mode < 0 ? std::min(target, k) : mode > 0 ? std::max(target, k) : target + k / static_cast<f32>(rows.size());
    }
    for (const u32 r : rows) {
        const ActorRow& row = snap.row(r);
        Vec3 move{};
        axis_ref(move, axis) = target - key(row.bounds);
        PlacedPose p;
        p.pos = bottom_centre(row.bounds) + move;
        p.yaw = row.yaw;
        p.rot = quat_from_yaw_deg(row.yaw);
        p.source_row = r;
        p.residual.moved_m = length(move);
        out.push_back(std::move(p));
    }
    return out;
}

std::vector<PlacedPose> distribute_rows(const SceneSnapshot& snap, std::span<const u32> rows, int axis) {
    std::vector<u32> sorted(rows.begin(), rows.end());
    std::sort(sorted.begin(), sorted.end(), [&](u32 a, u32 b) {
        return axis_of(center_of(snap.row(a).bounds), axis) < axis_of(center_of(snap.row(b).bounds), axis);
    });
    std::vector<PlacedPose> out;
    if (sorted.empty()) return out;
    const f32 first = axis_of(center_of(snap.row(sorted.front()).bounds), axis);
    const f32 last = axis_of(center_of(snap.row(sorted.back()).bounds), axis);
    const f32 gap = sorted.size() > 1 ? (last - first) / static_cast<f32>(sorted.size() - 1) : 0.f;
    for (std::size_t i = 0; i < sorted.size(); ++i) {
        const ActorRow& row = snap.row(sorted[i]);
        Vec3 move{};
        axis_ref(move, axis) = first + gap * static_cast<f32>(i) - axis_of(center_of(row.bounds), axis);
        PlacedPose p;
        p.pos = bottom_centre(row.bounds) + move;
        p.yaw = row.yaw;
        p.rot = quat_from_yaw_deg(row.yaw);
        p.source_row = sorted[i];
        p.residual.moved_m = length(move);
        out.push_back(std::move(p));
    }
    return out;
}

Vec3 symmetric_point(const TeamAxis& axis, SymmetryMode mode, Vec3 p) noexcept {
    if (mode == SymmetryMode::Rotate180) return {2.f * axis.center.x - p.x, p.y, 2.f * axis.center.z - p.z};
    return p - axis.normal * (2.f * dot(p - axis.center, axis.normal));
}

Result<std::vector<SymmetricPose>> symmetric_poses(const SceneSnapshot&, std::span<const PlacedPose> poses, const TeamAxis& axis,
                                                   SymmetryMode mode, const SymmetryLookup& lookup, bool strict) {
    std::vector<SymmetricPose> out;
    out.reserve(poses.size());
    const Quat half_turn{0.f, 1.f, 0.f, 0.f};
    Mat3       reflect;   // M = I - 2nn^T
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) reflect.m[i][j] = (i == j ? 1.f : 0.f) - 2.f * axis_of(axis.normal, i) * axis_of(axis.normal, j);
    const auto rotated = [&](const PlacedPose& p) {
        SymmetricPose s{p, std::nullopt, std::nullopt};
        s.pose.pos = symmetric_point(axis, SymmetryMode::Rotate180, p.pos);
        s.pose.rot = quat_mul(half_turn, p.rot);
        s.pose.yaw = wrap_yaw(yaw_deg_of(s.pose.rot));
        return s;
    };
    for (const PlacedPose& p : poses) {
        if (mode == SymmetryMode::Rotate180) {
            out.push_back(rotated(p));
            continue;
        }
        const SymmetryRecord  marker{kSymXZ, std::nullopt, Trs{}};
        const SymmetryRecord  unmeasured{kSymNone, std::nullopt, Trs{}};
        // No record (no scene to measure, or nothing drawn for the actor) is final: the model counts as chiral.
        const SymmetryRecord* rec = p.model.empty() ? &marker : lookup ? lookup(p.model) : nullptr;
        if (!rec && g_mutant_symmetry_busy) {
            return std::vector{agent_error("E_BUSY", "measuring symmetry of " + p.model, "Retry in a moment.")};
        }
        if (!rec) rec = &unmeasured;
        const Mat3 r = mat3_of(p.rot);
        // The local axis the reflection normal is closest to decides which local plane L reflects across.
        const Vec3 local_n = mat3_apply(Mat3{{{r.m[0][0], r.m[1][0], r.m[2][0]}, {r.m[0][1], r.m[1][1], r.m[2][1]}, {r.m[0][2], r.m[1][2], r.m[2][2]}}},
                                        axis.normal);
        int flip = -1;
        if (rec->sym == kSymX) flip = 0;
        else if (rec->sym == kSymZ) flip = 2;
        else if (rec->sym == kSymXZ || rec->sym == kSymRadial) flip = std::fabs(local_n.x) >= std::fabs(local_n.z) ? 0 : 2;
        SymmetricPose s{p, std::nullopt, std::nullopt};
        s.pose.pos = symmetric_point(axis, SymmetryMode::Mirror, p.pos);
        if (flip >= 0) {
            Mat3 l;
            l.m[flip][flip] = -1.f;
            s.pose.rot = quat_of(mat3_mul(mat3_mul(reflect, r), l));
        } else if (rec->twin) {
            Mat3 l;
            l.m[0][0] = -1.f;
            const Mat3 mrl = mat3_mul(mat3_mul(reflect, r), l);
            s.pose.rot = quat_of(mat3_mul(mrl, mat3_of(rec->twin_xf.rot)));
            s.pose.pos = s.pose.pos + mat3_apply(mrl, rec->twin_xf.pos);
            s.pose.model = *rec->twin;
            s.twin_model = rec->twin;
        } else if (strict) {
            return std::vector{agent_error("E_CHIRAL_NO_TWIN", p.model + " is not mirror-symmetric and has no mirrored twin",
                                           "Use mode rotate_180, or drop strict to accept the rotate fallback.")};
        } else {
            s = rotated(p);
            s.warning = "W_CHIRAL_FALLBACK " + p.model + ": no mirror symmetry and no twin, so the copy is rotated 180 degrees";
        }
        s.pose.yaw = wrap_yaw(yaw_deg_of(s.pose.rot));
        out.push_back(std::move(s));
    }
    return out;
}

}  // namespace echo::agent
