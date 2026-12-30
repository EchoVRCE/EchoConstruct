#include <echo/assembler/vis_rooms.hpp>

#include <echo/assembler/vis_walls.hpp>
#include <echo/document-model/document.hpp>
#include <echo/visbuild/coverage.hpp>
#include <echo/visbuild/segment_oracle.hpp>
#include <echo/visbuild/sight_lines.hpp>

#include <algorithm>
#include <cmath>
#include <map>
#include <optional>
#include <random>

namespace echo {
namespace {

constexpr int kSightLines = 2000;
constexpr int kClearlyOpen = 6;   // of them; a 1 x 2 m door between 16 m rooms lets about 28 through, a crack none

bool chosen(const model::VisZoneModel& m, model::VisZoneId from, model::VisZoneId to) {
    return std::ranges::any_of(m.sees, [&](const model::VisSeesOverride& s) { return s.from == from && s.to == to; });
}

// Straight lines between random points of the two boxes, counted until enough are clear.
bool looks_into(const visbuild::SegmentOracle& oracle, const Obb& from, const Obb& to) {
    std::mt19937 random(0x5eed);
    const auto point = [&random](const Obb& box) {
        const auto along = [&random](f32 half) { return (static_cast<f32>(random()) / 4294967296.f * 2 - 1) * half; };
        const Vec3 v{along(box.half.x), along(box.half.y), along(box.half.z)};
        const Quat& q = box.rot;
        const Vec3 t{2 * (q.y * v.z - q.z * v.y), 2 * (q.z * v.x - q.x * v.z), 2 * (q.x * v.y - q.y * v.x)};
        return visbuild::OraclePoint{box.pos.x + v.x + q.w * t.x + q.y * t.z - q.z * t.y, box.pos.y + v.y + q.w * t.y + q.z * t.x - q.x * t.z,
                                     box.pos.z + v.z + q.w * t.z + q.x * t.y - q.y * t.x};
    };
    int clear = 0;
    for (int i = 0; i < kSightLines && clear < kClearlyOpen; ++i) {
        const visbuild::OraclePoint a = point(from), b = point(to);
        clear += oracle.clear(a, b);
    }
    return clear >= kClearlyOpen;
}

// The pairs the user hid although the level's collision and `walls` leave a clear view.
std::vector<VisZonePair> open_pairs(const model::VisZoneModel& zones, const std::vector<visbuild::OracleTriangle>& walls, std::span<const Vec3> collision,
                                    const std::atomic<bool>* cancel) {
    std::vector<VisZonePair>              out;
    std::vector<visbuild::OracleTriangle> solid = walls;
    const auto                            corner = [&](std::size_t i) { return visbuild::OraclePoint{collision[i].x, collision[i].y, collision[i].z}; };
    for (std::size_t i = 0; i + 2 < collision.size(); i += 3) solid.push_back({corner(i), corner(i + 1), corner(i + 2), true, false});
    if (solid.empty()) return out;
    const Result<visbuild::SegmentOracle> oracle = visbuild::SegmentOracle::build(std::move(solid));
    if (!oracle.has_value()) return out;
    for (const model::VisSeesOverride& s : zones.sees) {
        if (cancel != nullptr && cancel->load()) return out;
        const auto from = std::ranges::find(zones.user, s.from, &model::VisUserZone::id), to = std::ranges::find(zones.user, s.to, &model::VisUserZone::id);
        if (s.state != model::VisSees::Hide || from == zones.user.end() || to == zones.user.end()) continue;
        if (looks_into(oracle.value(), from->box, to->box)) out.push_back({s.from, s.to});
    }
    return out;
}

using Boxes = std::vector<codecs::VisibilityBox>;

f32& axis_of(Vec3& v, int axis) { return axis == 0 ? v.x : axis == 1 ? v.y : v.z; }
f32  axis_of(const Vec3& v, int axis) { return axis == 0 ? v.x : axis == 1 ? v.y : v.z; }

codecs::VisibilityBox between(const Vec3& lo, const Vec3& hi) {
    return {{(lo.x + hi.x) / 2, (lo.y + hi.y) / 2, (lo.z + hi.z) / 2}, {}, {(hi.x - lo.x) / 2, (hi.y - lo.y) / 2, (hi.z - lo.z) / 2}};
}

// Zones drawn flush with a wall or with each other differ by rounding; an eye does not stand in the wall's face.
constexpr f32 kOffTheWall = 0.005f;
codecs::VisibilityBox shrunk(codecs::VisibilityBox b, f32 by) {
    for (f32 Vec3::*side : {&Vec3::x, &Vec3::y, &Vec3::z}) b.half.*side = std::max(b.half.*side - by, b.half.*side / 2);
    return b;
}

bool in_triangle(const visbuild::WallTriangle& t, double u, double v) {
    int left = 0, right = 0;
    for (int i = 0; i < 3; ++i) {
        const auto & a = t.p[i], &b = t.p[(i + 1) % 3];
        const double side = (b[0] - a[0]) * (v - a[1]) - (b[1] - a[1]) * (u - a[0]);
        left += side >= 0;
        right += side <= 0;
    }
    return left == 3 || right == 3;
}

// How far one can look from the middle of a zone along +axis or -axis before most of the view meets the same wall.
// Unset when no wall inside the zone closes most of it.
std::optional<double> wall_ahead(const std::vector<visbuild::WallPlane>& planes, const Vec3& lo, const Vec3& hi, int axis, bool forward) {
    constexpr int kSide = 9;
    const int     u = (axis + 1) % 3, v = (axis + 2) % 3;
    const double  middle = (double(axis_of(lo, axis)) + axis_of(hi, axis)) / 2, end = axis_of(forward ? hi : lo, axis);
    std::map<double, int> stops;
    for (int i = 0; i < kSide * kSide; ++i) {
        // The middle half of the zone: its edges may lie past the side walls.
        const auto along = [&](int k, int step) { return axis_of(lo, k) + (axis_of(hi, k) - axis_of(lo, k)) * (0.25 + 0.5 * (step + 0.5) / kSide); };
        const double pu = along(u, i % kSide), pv = along(v, i / kSide);
        std::optional<double> nearest;
        for (const visbuild::WallPlane& plane : planes) {
            const bool ahead = forward ? plane.at > middle && plane.at < end : plane.at < middle && plane.at > end;
            if (plane.axis != axis || !ahead || (nearest && std::fabs(plane.at - middle) >= std::fabs(*nearest - middle))) continue;
            if (std::ranges::any_of(plane.walls, [&](const visbuild::WallTriangle& t) { return t.blocks[forward ? 0 : 1] && in_triangle(t, pu, pv); }))
                nearest = plane.at;
        }
        if (nearest) ++stops[*nearest];
    }
    const auto most = std::ranges::max_element(stops, {}, &std::pair<const double, int>::second);
    if (most == stops.end() || most->second * 2 <= kSide * kSide) return std::nullopt;
    return most->first;
}

// A zone cut back to the inner faces of the walls around it, and the parts of it that lie past them.
struct TrimmedZone {
    codecs::VisibilityBox inside;
    Boxes                 past;
};
TrimmedZone trim_to_walls(const Obb& zone, const std::vector<visbuild::WallPlane>& planes) {
    TrimmedZone out{{zone.pos, zone.rot, zone.half}, {}};
    if (std::fabs(std::fabs(zone.rot.w) - 1) > 1.0e-5f) return out;   // only walls along the axes are known
    Vec3 lo{zone.pos.x - zone.half.x, zone.pos.y - zone.half.y, zone.pos.z - zone.half.z};
    Vec3 hi{zone.pos.x + zone.half.x, zone.pos.y + zone.half.y, zone.pos.z + zone.half.z};
    const Vec3 zone_lo = lo, zone_hi = hi;
    for (int axis = 0; axis < 3; ++axis) {
        for (const bool forward : {false, true}) {
            const std::optional<double> wall = wall_ahead(planes, zone_lo, zone_hi, axis, forward);
            if (!wall) continue;
            Vec3 past_lo = lo, past_hi = hi;
            axis_of(forward ? past_lo : past_hi, axis) = static_cast<f32>(*wall);
            axis_of(forward ? hi : lo, axis) = static_cast<f32>(*wall);
            if (axis_of(past_hi, axis) - axis_of(past_lo, axis) > 2 * kOffTheWall) out.past.push_back(shrunk(between(past_lo, past_hi), kOffTheWall));
        }
    }
    out.inside = shrunk(between(lo, hi), kOffTheWall);
    return out;
}

// Which zones can look into which: [from * n + to]. Sight from a part past a zone's own walls counts, unless other zones
// that see the target hold that part: there they decide what is drawn.
std::vector<u8> rooms_sees(const model::VisZoneModel& zones, const std::vector<visbuild::OracleTriangle>& walls, const visbuild::SightOptions& options) {
    const std::vector<visbuild::WallPlane> planes = visbuild::wall_planes(walls);
    const std::size_t                      n = zones.user.size();
    Boxes                                  boxes, past;
    std::vector<std::size_t>               owner;
    for (std::size_t i = 0; i < n; ++i) {
        TrimmedZone t = trim_to_walls(zones.user[i].box, planes);
        boxes.push_back(t.inside);
        owner.insert(owner.end(), t.past.size(), i);
        std::ranges::move(t.past, std::back_inserter(past));
    }
    boxes.insert(boxes.end(), past.begin(), past.end());
    const std::size_t     all = boxes.size();
    const std::vector<u8> sees = visbuild::compute_sees(boxes, walls, planes, options);
    std::vector<u8>       out(n * n);
    for (std::size_t a = 0; a < n; ++a)
        for (std::size_t b = 0; b < n; ++b) out[a * n + b] = sees[a * all + b];
    for (std::size_t i = 0; i < past.size(); ++i) {
        const Vec3 &c = past[i].centre, &h = past[i].half;
        const Aabb  part{{c.x - h.x, c.y - h.y, c.z - h.z}, {c.x + h.x, c.y + h.y, c.z + h.z}};
        for (std::size_t b = 0; b < n; ++b) {
            if (b == owner[i] || !sees[(n + i) * all + b] || out[owner[i] * n + b]) continue;
            Boxes decide;
            for (std::size_t c2 = 0; c2 < n; ++c2) {
                const model::VisUserZone& other = zones.user[c2];
                const bool hides = std::ranges::any_of(zones.sees, [&](const model::VisSeesOverride& s) {
                    return s.from == other.id && s.to == zones.user[b].id && s.state == model::VisSees::Hide;
                });
                if (c2 != owner[i] && !hides) decide.push_back({other.box.pos, other.box.rot, other.box.half});
            }
            if (!visbuild::box_inside_union(part, decide)) out[owner[i] * n + b] = 1;
        }
    }
    return out;
}

}  // namespace

VisRoomsReport vis_rooms_report(const model::Document& doc, const StockFileFetch* files, const ScriptReach& scripts,
                                std::span<const Vec3> triangles, const std::atomic<bool>* cancel) {
    VisRoomsReport                         out;
    const model::VisZoneModel&             zones = doc.vis_zones;
    const std::vector<model::VisUserZone>& rooms = zones.user;
    const std::size_t                      n = rooms.size();

    const VisScenery scenery = vis_scenery(doc, files, &scripts, VisWallSource::AllObjects);
    if (!scenery.why_none.empty()) {
        out.note = scenery.why_none;
    } else {
        visbuild::SightOptions options;
        options.cancel = cancel;
        const std::vector<u8> sees = rooms_sees(zones, scenery.walls, options);
        for (std::size_t a = 0; a < n; ++a)
            for (std::size_t b = a + 1; b < n; ++b)
                if (!sees[a * n + b] && !sees[b * n + a] && !chosen(zones, rooms[a].id, rooms[b].id) && !chosen(zones, rooms[b].id, rooms[a].id))
                    out.hideable.push_back({rooms[a].id, rooms[b].id});
        if (out.hideable.empty())
            out.note = "No walls were found that close off one zone from another. Only solid walls along the map's axes are read, and any gap counts as open.";
    }

    if (scenery.why_none.empty()) out.open = open_pairs(zones, scenery.walls, triangles, cancel);
    return out;
}

std::vector<VisZonePair> vis_open_pairs(const model::Document& doc, const StockFileFetch* files, const ScriptReach& scripts,
                                        std::span<const Vec3> triangles) {
    const VisScenery scenery = vis_scenery(doc, files, &scripts, VisWallSource::UsersObjects);
    return scenery.why_none.empty() ? open_pairs(doc.vis_zones, scenery.walls, triangles, nullptr) : std::vector<VisZonePair>{};
}

}  // namespace echo
