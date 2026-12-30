#include <echo/visbuild/segment_oracle.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <random>
#include <string>
#include <utility>

namespace echo::visbuild {
namespace {

using P = OraclePoint;
P operator+(P a, P b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
P operator-(P a, P b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
P operator*(P a, double s) { return {a.x * s, a.y * s, a.z * s}; }
double dot(P a, P b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
P cross(P a, P b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
double at(P v, int a) { return a == 0 ? v.x : a == 1 ? v.y : v.z; }
P of(Vec3 v) { return {v.x, v.y, v.z}; }
P lo_of(P a, P b) { return {std::min(a.x, b.x), std::min(a.y, b.y), std::min(a.z, b.z)}; }
P hi_of(P a, P b) { return {std::max(a.x, b.x), std::max(a.y, b.y), std::max(a.z, b.z)}; }

constexpr double kHuge = std::numeric_limits<double>::max();

std::pair<P, P> bounds(const OracleTriangle& t) { return {lo_of(lo_of(t.a, t.b), t.c), hi_of(hi_of(t.a, t.b), t.c)}; }

bool finite(P p) { return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z); }

bool segment_hits_box(P o, P inv, P lo, P hi) {
    double t0 = 0, t1 = 1;
    for (int a = 0; a < 3; ++a) {
        double n = (at(lo, a) - at(o, a)) * at(inv, a), f = (at(hi, a) - at(o, a)) * at(inv, a);
        if (std::isnan(n) || std::isnan(f)) {
            if (at(o, a) < at(lo, a) || at(o, a) > at(hi, a)) return false;
            continue;
        }
        if (n > f) std::swap(n, f);
        t0 = std::max(t0, n);
        t1 = std::min(t1, f);
        if (t0 > t1 + 1e-12) return false;
    }
    return true;
}

// Moller-Trumbore on the open segment: a hit at either end point does not block.
bool blocks(const OracleTriangle& t, P o, P d, bool superset) {
    if (!superset && !t.occludes) return false;
    const P e1 = t.b - t.a, e2 = t.c - t.a;
    if (!superset && !t.two_sided && dot(d, cross(e1, e2)) >= 0) return false;   // only the front face draws
    const P pv = cross(d, e2);
    const double det = dot(e1, pv);
    if (det == 0) return false;
    const double inv = 1.0 / det;
    const P tv = o - t.a;
    const double u = dot(tv, pv) * inv;
    if (u < 0 || u > 1) return false;
    const P qv = cross(tv, e1);
    const double v = dot(d, qv) * inv;
    if (v < 0 || u + v > 1) return false;
    const double s = dot(e2, qv) * inv;
    return s > 1e-9 && s < 1 - 1e-9;
}

// The codecs' quaternion rotation, in double.
P rotate(const Quat& q, P v) {
    const P u{q.x, q.y, q.z};
    const P t = cross(u, v) * 2.0;
    return v + t * q.w + cross(u, t);
}

P local_of(const codecs::VisibilityBox& b, P p) { return rotate(Quat{-b.rotation.x, -b.rotation.y, -b.rotation.z, b.rotation.w}, p - of(b.centre)); }

bool sphere_meets(const codecs::VisibilityBox& b, const Sphere& s) {
    const P l = local_of(b, of(s.centre));
    const P h = of(b.half);
    const P d{std::fabs(l.x) - h.x, std::fabs(l.y) - h.y, std::fabs(l.z) - h.z};
    const P out{std::max(d.x, 0.0), std::max(d.y, 0.0), std::max(d.z, 0.0)};
    return dot(out, out) <= static_cast<double>(s.radius) * s.radius;
}

// The flag of object `index` of `category` as seen from `eye`: OR over the cells holding it.
bool flag_from(const codecs::VisibilityResource& pvs, const std::vector<u64>& cells, std::size_t category, u32 index) {
    if (pvs.volumes.empty()) return true;
    for (const u64 cell : cells)
        if (codecs::visibility_bit(pvs, cell, category, index)) return true;
    return false;
}

}  // namespace

Result<SegmentOracle> SegmentOracle::build(std::span<const Vec3> triangles) {
    if (triangles.size() % 3 != 0)
        return std::vector<Diagnostic>{{Severity::Blocking, "VIS.ORACLE_INPUT", "the triangle list is not a multiple of 3 vertices", "visibility", std::nullopt}};
    std::vector<OracleTriangle> tris;
    tris.reserve(triangles.size() / 3);
    for (std::size_t i = 0; i < triangles.size(); i += 3)
        tris.push_back({of(triangles[i]), of(triangles[i + 1]), of(triangles[i + 2]), true, true});
    return build(std::move(tris));
}

Result<SegmentOracle> SegmentOracle::build(std::vector<OracleTriangle> triangles) {
    for (std::size_t i = 0; i < triangles.size(); ++i)
        if (!finite(triangles[i].a) || !finite(triangles[i].b) || !finite(triangles[i].c))
            return std::vector<Diagnostic>{{Severity::Blocking, "VIS.ORACLE_INPUT", "triangle " + std::to_string(i) + " is not finite",
                                            "visibility", std::nullopt}};
    SegmentOracle o;
    o.triangles_ = std::move(triangles);
    const u32 n = static_cast<u32>(o.triangles_.size());
    o.order_.resize(n);
    for (u32 i = 0; i < n; ++i) o.order_[i] = i;
    if (n == 0) return o;
    std::vector<std::pair<P, P>> box(n);
    std::vector<P> centre(n);
    for (u32 i = 0; i < n; ++i) {
        box[i] = bounds(o.triangles_[i]);
        centre[i] = (box[i].first + box[i].second) * 0.5;
    }
    o.nodes_.push_back({});
    struct Work {
        u32 node, first, count;
    };
    std::vector<Work> work{{0, 0, n}};
    for (std::size_t w = 0; w < work.size(); ++w) {
        const Work job = work[w];
        P lo{kHuge, kHuge, kHuge}, hi{-kHuge, -kHuge, -kHuge}, clo = lo, chi = hi;
        for (u32 k = job.first; k < job.first + job.count; ++k) {
            const u32 t = o.order_[k];
            lo = lo_of(lo, box[t].first);
            hi = hi_of(hi, box[t].second);
            clo = lo_of(clo, centre[t]);
            chi = hi_of(chi, centre[t]);
        }
        o.nodes_[job.node].lo = lo;
        o.nodes_[job.node].hi = hi;
        if (job.count <= 4) {
            o.nodes_[job.node].first = job.first;
            o.nodes_[job.node].count = job.count;
            continue;
        }
        const P ext = chi - clo;
        const int ax = ext.x > ext.y && ext.x > ext.z ? 0 : ext.y > ext.z ? 1 : 2;
        const u32 half = job.count / 2;
        std::nth_element(o.order_.begin() + job.first, o.order_.begin() + job.first + half, o.order_.begin() + job.first + job.count,
                         [&](u32 l, u32 r) { return at(centre[l], ax) < at(centre[r], ax); });
        const u32 left = static_cast<u32>(o.nodes_.size());
        o.nodes_.push_back({});
        o.nodes_.push_back({});
        o.nodes_[job.node].first = left;
        o.nodes_[job.node].count = 0;
        work.push_back({left, job.first, half});
        work.push_back({left + 1, job.first + half, job.count - half});
    }
    return o;
}

bool SegmentOracle::clear(OraclePoint from, OraclePoint to, bool superset) const {
    if (nodes_.empty()) return true;
    const P d = to - from;
    const P inv{1.0 / d.x, 1.0 / d.y, 1.0 / d.z};
    // Median splits keep the tree at most 33 levels deep for a u32 count, so the walk never holds more than 34.
    u32 stack[64];
    std::size_t depth = 0;
    stack[depth++] = 0;
    while (depth > 0) {
        const Node& nd = nodes_[stack[--depth]];
        if (!segment_hits_box(from, inv, nd.lo, nd.hi)) continue;
        if (nd.count > 0) {
            for (u32 k = nd.first; k < nd.first + nd.count; ++k)
                if (blocks(triangles_[order_[k]], from, d, superset)) return false;
        } else {
            stack[depth++] = nd.first;
            stack[depth++] = nd.first + 1;
        }
    }
    return true;
}

std::optional<std::array<Vec3, 2>> SegmentOracle::clear_segment(const Obb& from, const Obb& to, u32 samples, u64 seed) const {
    std::mt19937_64 rng(seed);
    std::uniform_real_distribution<double> u(-1, 1);
    const auto sample = [&](const Obb& b) {
        const P local{b.half.x * u(rng), b.half.y * u(rng), b.half.z * u(rng)};
        return of(b.pos) + rotate(b.rot, local);
    };
    for (u32 i = 0; i < samples; ++i) {
        const P a = sample(from), b = sample(to);
        if (clear(a, b, true))
            return std::array<Vec3, 2>{Vec3{static_cast<f32>(a.x), static_cast<f32>(a.y), static_cast<f32>(a.z)},
                                       Vec3{static_cast<f32>(b.x), static_cast<f32>(b.y), static_cast<f32>(b.z)}};
    }
    return std::nullopt;
}

std::optional<u32> first_visible_region(const codecs::VisibilityResource& pvs, Vec3 eye, const Sphere& s) {
    const std::vector<u64> cells = pvs.volumes.empty() ? std::vector<u64>{} : codecs::visibility_cells_at(pvs, eye);
    if (!pvs.volumes.empty() && cells.empty()) return std::nullopt;
    for (u32 i = 0; i < pvs.regions.size(); ++i)
        if (flag_from(pvs, cells, codecs::kRegionCategory, i) && sphere_meets(pvs.regions[i], s)) return i;
    return std::nullopt;
}

bool region_meets(const codecs::VisibilityBox& region, const Sphere& s) { return sphere_meets(region, s); }

bool dynamic_drawn(const codecs::VisibilityResource& pvs, Vec3 eye, std::optional<u32> actor_index, const Sphere& s) {
    if (actor_index) {
        const std::vector<u64> cells = pvs.volumes.empty() ? std::vector<u64>{} : codecs::visibility_cells_at(pvs, eye);
        if (!flag_from(pvs, cells, codecs::kActorCategory, *actor_index)) return false;
    }
    return first_visible_region(pvs, eye, s).has_value();
}

}  // namespace echo::visbuild
