#include <echo/codecs/collision_split.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace echo::codecs {

namespace {

struct V {
    double x{}, y{}, z{};
};
V operator+(V a, V b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
V operator-(V a, V b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
V operator*(V a, double s) { return {a.x * s, a.y * s, a.z * s}; }
double dot(V a, V b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
V cross(V a, V b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
double length(V a) { return std::sqrt(dot(a, a)); }
double axis(V a, int i) { return i == 0 ? a.x : i == 1 ? a.y : a.z; }
V of(Vec3 p) { return {p.x, p.y, p.z}; }
Vec3 to_vec3(V p) { return {static_cast<f32>(p.x), static_cast<f32>(p.y), static_cast<f32>(p.z)}; }

struct RenderTri {
    V    a, b, c;
    V    centroid;
    V    lo, hi;
    bool taken{};
};

double box_distance2(V p, const RenderTri& t) {
    double d2 = 0;
    for (int i = 0; i < 3; ++i) {
        const double v = axis(p, i), below = axis(t.lo, i) - v, above = v - axis(t.hi, i);
        const double out = std::max({below, above, 0.0});
        d2 += out * out;
    }
    return d2;
}

// Ericson, Real-Time Collision Detection 5.1.5.
V closest_on_triangle(V p, V a, V b, V c) {
    const V ab = b - a, ac = c - a, ap = p - a;
    const double d1 = dot(ab, ap), d2 = dot(ac, ap);
    if (d1 <= 0 && d2 <= 0) return a;
    const V bp = p - b;
    const double d3 = dot(ab, bp), d4 = dot(ac, bp);
    if (d3 >= 0 && d4 <= d3) return b;
    const double vc = d1 * d4 - d3 * d2;
    if (vc <= 0 && d1 >= 0 && d3 <= 0) return a + ab * (d1 / (d1 - d3));
    const V cp = p - c;
    const double d5 = dot(ab, cp), d6 = dot(ac, cp);
    if (d6 >= 0 && d5 <= d6) return c;
    const double vb = d5 * d2 - d1 * d6;
    if (vb <= 0 && d2 >= 0 && d6 <= 0) return a + ac * (d2 / (d2 - d6));
    const double va = d3 * d6 - d5 * d4;
    if (va <= 0 && d4 - d3 >= 0 && d5 - d6 >= 0) return b + (c - b) * ((d4 - d3) / ((d4 - d3) + (d5 - d6)));
    const double denom = 1.0 / (va + vb + vc);
    return a + ab * (vb * denom) + ac * (vc * denom);
}

// The signed distance along `dir` from `origin` to the triangle, both faces; nothing when the line misses it.
std::optional<double> line_hit(V origin, V dir, const RenderTri& t) {
    const V e1 = t.b - t.a, e2 = t.c - t.a;
    const V p = cross(dir, e2);
    const double det = dot(e1, p);
    if (std::fabs(det) < 1e-12) return std::nullopt;
    const double inv = 1.0 / det;
    const V s = origin - t.a;
    const double u = dot(s, p) * inv;
    if (u < 0 || u > 1) return std::nullopt;
    const V q = cross(s, e1);
    const double v = dot(dir, q) * inv;
    if (v < 0 || u + v > 1) return std::nullopt;
    return dot(e2, q) * inv;
}

// Render triangles bucketed in a uniform grid. A triangle is listed in every cell its plane crosses within
// its bounds, so a big flat face costs its area in cells, not its bounding volume.
class TriangleGrid {
public:
    TriangleGrid(const std::vector<RenderTri>& tris, double reach) : tris_(tris), stamp_(tris.size(), 0) {
        if (tris.empty()) return;
        V lo{std::numeric_limits<double>::max(), std::numeric_limits<double>::max(), std::numeric_limits<double>::max()};
        V hi = lo * -1.0;
        for (const RenderTri& t : tris) {
            for (V p : {t.a, t.b, t.c}) {
                lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)};
                hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
            }
        }
        const double extent = std::max({hi.x - lo.x, hi.y - lo.y, hi.z - lo.z});
        cell_ = std::max({static_cast<double>(reach), extent / kMaxCells, 1e-3});
        origin_ = lo;
        for (int i = 0; i < 3; ++i) dims_[i] = static_cast<i64>(std::floor((axis(hi, i) - axis(lo, i)) / cell_)) + 1;
        for (u32 i = 0; i < tris.size(); ++i) insert(i);
        std::sort(entries_.begin(), entries_.end());
        cells_.reserve(entries_.size());
        for (u32 i = 0; i < entries_.size();) {
            u32 end = i;
            while (end < entries_.size() && entries_[end].first == entries_[i].first) ++end;
            cells_.emplace(entries_[i].first, std::pair<u32, u32>{i, end});
            i = end;
        }
    }

    // Calls `visit` once for each triangle listed in a cell that overlaps [lo, hi].
    template <typename F>
    void each_in_box(V lo, V hi, F&& visit) {
        if (entries_.empty()) return;
        ++query_;
        i64 from[3], to[3];
        for (int i = 0; i < 3; ++i) {
            from[i] = std::max<i64>(0, cell_of(axis(lo, i), i));
            to[i] = std::min<i64>(dims_[i] - 1, cell_of(axis(hi, i), i));
            if (from[i] > to[i]) return;
        }
        for (i64 x = from[0]; x <= to[0]; ++x) {
            for (i64 y = from[1]; y <= to[1]; ++y) {
                for (i64 z = from[2]; z <= to[2]; ++z) {
                    const auto cell = cells_.find(key(x, y, z));
                    if (cell == cells_.end()) continue;
                    for (u32 e = cell->second.first; e < cell->second.second; ++e) {
                        const u32 tri = entries_[e].second;
                        if (stamp_[tri] == query_) continue;
                        stamp_[tri] = query_;
                        visit(tri);
                    }
                }
            }
        }
    }

private:
    static constexpr double kMaxCells = 1024.0;   // per axis: bounds the grid on a model hundreds of metres wide

    i64 cell_of(double v, int i) const { return static_cast<i64>(std::floor((v - axis(origin_, i)) / cell_)); }
    u64 key(i64 x, i64 y, i64 z) const {
        return (static_cast<u64>(x) * static_cast<u64>(dims_[1]) + static_cast<u64>(y)) * static_cast<u64>(dims_[2])
             + static_cast<u64>(z);
    }

    void insert(u32 index) {
        const RenderTri& t = tris_[index];
        const V n = cross(t.b - t.a, t.c - t.a);
        // Walk the cell columns along the axis the plane is least steep to, and list each column's cells
        // between the plane's lowest and highest point over the column's footprint.
        const int d = std::fabs(n.x) >= std::fabs(n.y) && std::fabs(n.x) >= std::fabs(n.z) ? 0
                    : std::fabs(n.y) >= std::fabs(n.z)                                      ? 1
                                                                                            : 2;
        const int e = (d + 1) % 3, f = (d + 2) % 3;
        double lo[3], hi[3];
        for (int i = 0; i < 3; ++i) {
            lo[i] = std::min({axis(t.a, i), axis(t.b, i), axis(t.c, i)});
            hi[i] = std::max({axis(t.a, i), axis(t.b, i), axis(t.c, i)});
        }
        const double nd = axis(n, d);
        for (i64 ce = cell_of(lo[e], e); ce <= cell_of(hi[e], e); ++ce) {
            for (i64 cf = cell_of(lo[f], f); cf <= cell_of(hi[f], f); ++cf) {
                double dlo = lo[d], dhi = hi[d];
                if (nd != 0.0) {
                    const double e0 = axis(origin_, e) + ce * cell_, f0 = axis(origin_, f) + cf * cell_;
                    double pmin = std::numeric_limits<double>::max(), pmax = -pmin;
                    for (const double pe : {e0, e0 + cell_}) {
                        for (const double pf : {f0, f0 + cell_}) {
                            const double pd = axis(t.a, d)
                                            - (axis(n, e) * (pe - axis(t.a, e)) + axis(n, f) * (pf - axis(t.a, f))) / nd;
                            pmin = std::min(pmin, pd);
                            pmax = std::max(pmax, pd);
                        }
                    }
                    dlo = std::max(dlo, pmin);
                    dhi = std::min(dhi, pmax);
                    if (dlo > dhi) continue;
                }
                for (i64 cd = cell_of(dlo, d); cd <= cell_of(dhi, d); ++cd) {
                    i64 c[3];
                    c[d] = cd;
                    c[e] = ce;
                    c[f] = cf;
                    entries_.emplace_back(key(c[0], c[1], c[2]), index);
                }
            }
        }
    }

    const std::vector<RenderTri>&    tris_;
    std::vector<std::pair<u64, u32>> entries_;   // (cell, triangle), sorted
    std::unordered_map<u64, std::pair<u32, u32>> cells_;   // cell -> its run in entries_
    std::vector<u32>                 stamp_;     // per triangle: the last query that visited it
    u32                              query_{};
    V                                origin_;
    double                           cell_{1};
    i64                              dims_[3]{1, 1, 1};
};

using P2 = std::array<double, 2>;
using Polygon = std::vector<P2>;   // convex, counter-clockwise

double cross2(P2 o, P2 a, P2 b) { return (a[0] - o[0]) * (b[1] - o[1]) - (a[1] - o[1]) * (b[0] - o[0]); }

double area(const Polygon& p) {
    double twice = 0;
    for (std::size_t i = 0; i < p.size(); ++i) {
        const P2& a = p[i];
        const P2& b = p[(i + 1) % p.size()];
        twice += a[0] * b[1] - a[1] * b[0];
    }
    return 0.5 * twice;
}

// The part of `poly` left of the line p0 -> p1 (`left`), or right of it.
Polygon clip_half(const Polygon& poly, P2 p0, P2 p1, bool left) {
    Polygon out;
    const auto side = [&](P2 q) { return left ? cross2(p0, p1, q) : -cross2(p0, p1, q); };
    for (std::size_t i = 0; i < poly.size(); ++i) {
        const P2& a = poly[i];
        const P2& b = poly[(i + 1) % poly.size()];
        const double sa = side(a), sb = side(b);
        if (sa >= 0) out.push_back(a);
        if ((sa >= 0) != (sb >= 0)) {
            const double t = sa / (sa - sb);
            out.push_back({a[0] + (b[0] - a[0]) * t, a[1] + (b[1] - a[1]) * t});
        }
    }
    return out;
}

Polygon intersect(Polygon p, const Polygon& q) {
    for (std::size_t i = 0; i < q.size() && p.size() >= 3; ++i) p = clip_half(p, q[i], q[(i + 1) % q.size()], true);
    return p;
}

constexpr double kSliver = 1e-9;   // square metres: a piece this small is numerical residue

// `pieces` minus the convex `q`: each piece is cut along q's edges and the part inside q dropped.
void subtract(std::vector<Polygon>& pieces, const Polygon& q) {
    std::vector<Polygon> out;
    out.reserve(pieces.size());
    const auto bounds = [](const Polygon& p) {
        std::array<double, 4> b{p[0][0], p[0][1], p[0][0], p[0][1]};
        for (const P2& v : p) b = {std::min(b[0], v[0]), std::min(b[1], v[1]), std::max(b[2], v[0]), std::max(b[3], v[1])};
        return b;
    };
    const std::array<double, 4> qb = bounds(q);
    for (Polygon& piece : pieces) {
        const std::array<double, 4> pb = bounds(piece);
        if (pb[2] <= qb[0] || qb[2] <= pb[0] || pb[3] <= qb[1] || qb[3] <= pb[1]) {
            out.push_back(std::move(piece));
            continue;
        }
        Polygon inside = std::move(piece);
        for (std::size_t i = 0; i < q.size() && inside.size() >= 3; ++i) {
            Polygon outside = clip_half(inside, q[i], q[(i + 1) % q.size()], false);
            if (outside.size() >= 3 && area(outside) > kSliver) out.push_back(std::move(outside));
            inside = clip_half(inside, q[i], q[(i + 1) % q.size()], true);
        }
    }
    pieces = std::move(out);
}

void emit(CarriedCollision& out, V a, V b, V c) {
    const u32 first = static_cast<u32>(out.positions.size());
    out.positions.push_back(to_vec3(a));
    out.positions.push_back(to_vec3(b));
    out.positions.push_back(to_vec3(c));
    out.indices.insert(out.indices.end(), {first, first + 1, first + 2});
}

CarriedCollision empty_like(const CarriedCollision& soup) {
    CarriedCollision out;
    out.asset = soup.asset;
    out.surface = soup.surface;
    return out;
}

std::vector<RenderTri> render_triangles(std::span<const Vec3> pos, std::span<const u32> idx, std::span<const u8> taken) {
    std::vector<RenderTri> tris;
    tris.reserve(idx.size() / 3);
    for (std::size_t i = 0; i + 2 < idx.size(); i += 3) {
        if (idx[i] >= pos.size() || idx[i + 1] >= pos.size() || idx[i + 2] >= pos.size()) continue;
        RenderTri t;
        t.a = of(pos[idx[i]]);
        t.b = of(pos[idx[i + 1]]);
        t.c = of(pos[idx[i + 2]]);
        t.centroid = (t.a + t.b + t.c) * (1.0 / 3.0);
        t.lo = {std::min({t.a.x, t.b.x, t.c.x}), std::min({t.a.y, t.b.y, t.c.y}), std::min({t.a.z, t.b.z, t.c.z})};
        t.hi = {std::max({t.a.x, t.b.x, t.c.x}), std::max({t.a.y, t.b.y, t.c.y}), std::max({t.a.z, t.b.z, t.c.z})};
        t.taken = i / 3 < taken.size() && taken[i / 3] != 0;
        tris.push_back(t);
    }
    return tris;
}

class Splitter {
public:
    Splitter(const std::vector<RenderTri>& tris, double step, double reach, SoupSplitMethod method)
        : tris_(tris), grid_(tris, reach), step_(step), reach_(reach), method_(method),
          emitted_{std::vector<u8>(tris.size(), 0), std::vector<u8>(tris.size(), 0)} {
        for (const RenderTri& t : tris) {
            if (!t.taken) continue;
            for (i64 x = coarse(t.lo.x) - 1; x <= coarse(t.hi.x) + 1; ++x) {
                for (i64 y = coarse(t.lo.y) - 1; y <= coarse(t.hi.y) + 1; ++y) {
                    for (i64 z = coarse(t.lo.z) - 1; z <= coarse(t.hi.z) + 1; ++z) near_taken_.insert(coarse_key(x, y, z));
                }
            }
        }
    }

    void split(V a, V b, V c, SoupSplit& out) {
        box_lo_ = {std::min({a.x, b.x, c.x}), std::min({a.y, b.y, c.y}), std::min({a.z, b.z, c.z})};
        box_hi_ = {std::max({a.x, b.x, c.x}), std::max({a.y, b.y, c.y}), std::max({a.z, b.z, c.z})};
        const V normal = cross(b - a, c - a);
        const double twice_area = length(normal);
        candidates_.clear();
        candidates_ready_ = false;
        if (twice_area < 2 * kSliver) {   // no area: no surface for the cut to cross
            emit(label((a + b + c) * (1.0 / 3.0), {}) ? out.taken : out.rest, a, b, c);
            return;
        }
        if (!near_taken(box_lo_, box_hi_)) {   // every sample would read the rest
            emit(out.rest, a, b, c);
            return;
        }
        const V n = normal * (1.0 / twice_area);
        const std::vector<V> samples = sample(a, b, c);
        int votes[2] = {0, 0};
        for (const V& p : samples) {
            ++votes[label(p, n) ? 1 : 0];
            if (votes[0] > 0 && votes[1] > 0 && method_ != SoupSplitMethod::VoteOnly) break;
        }
        if (votes[0] == 0 || votes[1] == 0) {
            emit(votes[1] > 0 ? out.taken : out.rest, a, b, c);
            return;
        }
        ++out.straddling;
        if (method_ == SoupSplitMethod::VoteOnly) {
            emit(votes[1] > votes[0] ? out.taken : out.rest, a, b, c);
            return;
        }
        rebuild(a, b, c, n, out);
    }

private:
    // A sample reads a taken face only within kProxyOffset of one, so a soup triangle whose bounds touch no
    // kProxyOffset cell next to a taken face's bounds lies wholly over the rest.
    static i64 coarse(double v) { return static_cast<i64>(std::floor(v / kProxyOffset)); }
    static u64 coarse_key(i64 x, i64 y, i64 z) {
        constexpr i64 kBias = 1 << 20;
        return static_cast<u64>(x + kBias) << 42 | static_cast<u64>(y + kBias) << 21 | static_cast<u64>(z + kBias);
    }
    bool near_taken(V lo, V hi) const {
        for (i64 x = coarse(lo.x); x <= coarse(hi.x); ++x) {
            for (i64 y = coarse(lo.y); y <= coarse(hi.y); ++y) {
                for (i64 z = coarse(lo.z); z <= coarse(hi.z); ++z) {
                    if (near_taken_.contains(coarse_key(x, y, z))) return true;
                }
            }
        }
        return false;
    }

    std::vector<V> sample(V a, V b, V c) const {
        const double edge = std::max({length(b - a), length(c - b), length(a - c)});
        const int steps = step_ > 0 ? std::clamp(static_cast<int>(std::ceil(edge / step_)), 1, 9) : 9;   // 9: 55 samples
        // Pulled 0.1 % toward the centroid, so a corner on a render edge is not a tie between two faces.
        constexpr double kInset = 1e-3;
        std::vector<V> out;
        out.reserve((steps + 1) * (steps + 2) / 2 + 1);
        for (int i = 0; i <= steps; ++i) {
            for (int j = 0; j <= steps - i; ++j) {
                const double w1 = (1 - kInset) * i / steps + kInset / 3, w2 = (1 - kInset) * j / steps + kInset / 3;
                out.push_back(a * (1 - w1 - w2) + b * w1 + c * w2);
            }
        }
        if (steps == 1) out.push_back((a + b + c) * (1.0 / 3.0));
        return out;
    }

    // True when `p` lies over a taken face.
    bool label(V p, std::optional<V> normal) {
        double best = reach_ * reach_;
        u32 nearest = ~0u;
        const auto consider = [&](u32 i) {
            const RenderTri& t = tris_[i];
            if (box_distance2(p, t) > best) return;
            const V d = closest_on_triangle(p, t.a, t.b, t.c) - p;
            const double d2 = dot(d, d);
            if (d2 < best || (d2 == best && i < nearest)) {
                best = d2;
                nearest = i;
            }
        };
        // The sample's own cell first: what it finds there shrinks the box the full search needs.
        grid_.each_in_box(p, p, consider);
        const double radius = std::sqrt(best);
        const V r{radius, radius, radius};
        grid_.each_in_box(p - r, p + r, consider);
        if (nearest != ~0u) return tris_[nearest].taken;
        if (!normal) return false;
        double first = kProxyOffset;
        u32 hit = ~0u;
        for (u32 i : candidates()) {
            const std::optional<double> t = line_hit(p, *normal, tris_[i]);
            if (!t || std::fabs(*t) > first || (std::fabs(*t) == first && i > hit)) continue;
            first = std::fabs(*t);
            hit = i;
        }
        return hit != ~0u && tris_[hit].taken;
    }

    // Render triangles near the current soup triangle: its bounds grown by kProxyOffset.
    const std::vector<u32>& candidates() {
        if (!candidates_ready_) {
            candidates_ready_ = true;
            const V g{kProxyOffset, kProxyOffset, kProxyOffset};
            grid_.each_in_box(box_lo_ - g, box_hi_ + g, [&](u32 i) { candidates_.push_back(i); });
            std::sort(candidates_.begin(), candidates_.end());
        }
        return candidates_;
    }

    void rebuild(V a, V b, V c, V n, SoupSplit& out) {
        const V u = (b - a) * (1.0 / length(b - a));
        const V v = cross(n, u);
        const auto flat = [&](V p) { return P2{dot(p - a, u), dot(p - a, v)}; };
        const auto lift = [&](P2 p) { return a + u * p[0] + v * p[1]; };
        const Polygon whole{flat(a), flat(b), flat(c)};
        const double whole_area = area(whole);

        std::vector<u32> replacement[2];
        double covered[2] = {0, 0};
        std::vector<Polygon> taken_shadows;
        for (u32 i : candidates()) {
            const RenderTri& t = tris_[i];
            const double offset = dot(t.centroid - a, n);
            if (std::fabs(offset) > kProxyOffset) continue;
            Polygon shadow{flat(t.a), flat(t.b), flat(t.c)};
            const double shadow_area = area(shadow);
            if (shadow_area < 0) std::reverse(shadow.begin(), shadow.end());
            const bool has_shadow = std::fabs(shadow_area) > kSliver;
            const P2 centre = flat(t.centroid);
            const bool centre_inside = cross2(whole[0], whole[1], centre) >= 0 && cross2(whole[1], whole[2], centre) >= 0
                                    && cross2(whole[2], whole[0], centre) >= 0;
            if (std::fabs(offset) <= reach_ && centre_inside) {
                replacement[t.taken].push_back(i);
                if (has_shadow) covered[t.taken] += std::fabs(area(intersect(whole, shadow)));
            }
            if (t.taken && has_shadow) taken_shadows.push_back(std::move(shadow));
        }

        std::vector<Polygon> rest_pieces{whole};
        for (const Polygon& q : taken_shadows) {
            if (rest_pieces.empty()) break;
            subtract(rest_pieces, q);
        }
        double share[2] = {0, 0};
        for (const Polygon& p : rest_pieces) share[0] += area(p);
        share[1] = std::max(0.0, whole_area - share[0]);

        for (int side = 0; side < 2; ++side) {
            CarriedCollision& to = side ? out.taken : out.rest;
            if (share[side] <= whole_area * 1e-4) continue;
            if (method_ == SoupSplitMethod::ReplaceOnly || covered[side] >= 0.95 * share[side]) {
                for (u32 i : replacement[side]) {
                    if (emitted_[side][i]) continue;
                    emitted_[side][i] = 1;
                    emit(to, tris_[i].a, tris_[i].b, tris_[i].c);
                }
                continue;
            }
            ++out.clipped;
            const auto fan = [&](const Polygon& p) {
                for (std::size_t k = 1; k + 1 < p.size(); ++k) {
                    if (cross2(p[0], p[k], p[k + 1]) > 2 * kSliver) emit(to, lift(p[0]), lift(p[k]), lift(p[k + 1]));
                }
            };
            if (side == 0) {
                for (const Polygon& p : rest_pieces) fan(p);
            } else {
                for (const Polygon& q : taken_shadows) {
                    const Polygon inside = intersect(whole, q);
                    if (inside.size() >= 3) fan(inside);
                }
            }
        }
    }

    const std::vector<RenderTri>& tris_;
    TriangleGrid                  grid_;
    double                        step_, reach_;
    SoupSplitMethod               method_;
    std::vector<u8>               emitted_[2];   // per side, per render triangle: already used as a replacement
    std::unordered_set<u64>       near_taken_;   // kProxyOffset cells within one cell of a taken face's bounds
    std::vector<u32>              candidates_;
    bool                          candidates_ready_{};
    V                             box_lo_, box_hi_;
};

}  // namespace

SoupSplit split_soup(const CarriedCollision& soup, std::span<const Vec3> render_pos, std::span<const u32> render_idx,
                     std::span<const u8> render_taken, f32 sample_step, f32 reach, SoupSplitMethod method) {
    SoupSplit out;
    out.rest = empty_like(soup);
    out.taken = empty_like(soup);
    const std::vector<RenderTri> tris = render_triangles(render_pos, render_idx, render_taken);
    const bool any_taken = std::any_of(tris.begin(), tris.end(), [](const RenderTri& t) { return t.taken; });
    const bool all_taken = !tris.empty() && std::all_of(tris.begin(), tris.end(), [](const RenderTri& t) { return t.taken; });
    if (!any_taken || all_taken) {
        (all_taken ? out.taken : out.rest) = soup;
        return out;
    }
    Splitter splitter(tris, sample_step, reach, method);
    for (std::size_t i = 0; i + 2 < soup.indices.size(); i += 3) {
        const u32 ia = soup.indices[i], ib = soup.indices[i + 1], ic = soup.indices[i + 2];
        if (ia >= soup.positions.size() || ib >= soup.positions.size() || ic >= soup.positions.size()) continue;
        const V a = of(soup.positions[ia]), b = of(soup.positions[ib]), c = of(soup.positions[ic]);
        splitter.split(a, b, c, out);
    }
    return out;
}

CarriedCollision match_visible_faces(const CarriedCollision& soup, std::span<const Vec3> render_pos,
                                     std::span<const u32> render_idx, std::span<const u8> render_taken, bool taken_side) {
    CarriedCollision out = empty_like(soup);
    for (const RenderTri& t : render_triangles(render_pos, render_idx, render_taken)) {
        if (t.taken == taken_side) emit(out, t.a, t.b, t.c);
    }
    return out;
}

SoupSplit rebuild_soup(const CarriedCollision& soup, std::span<const Vec3> render_pos, std::span<const u32> render_idx,
                       std::span<const u8> render_taken) {
    SoupSplit out;
    out.rest = match_visible_faces(soup, render_pos, render_idx, render_taken, false);
    out.taken = match_visible_faces(soup, render_pos, render_idx, render_taken, true);
    out.rest.visible_faces = out.taken.visible_faces = true;
    return out;
}

}  // namespace echo::codecs
