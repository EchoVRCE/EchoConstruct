#include <echo/codecs/box_cut.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <unordered_map>
#include <utility>

namespace echo::codecs {
namespace {

using D3 = std::array<double, 3>;

// Distances this close to a box face count as on it, and on it counts as inside.
constexpr double kOnFace = 1e-6;
constexpr double kMinArea2 = 1e-18;   // squared doubled area below which a triangle is dropped as degenerate

D3 sub(const D3& a, const D3& b) { return {a[0] - b[0], a[1] - b[1], a[2] - b[2]}; }
double dot(const D3& a, const D3& b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
D3 cross(const D3& a, const D3& b) { return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]}; }

struct Frame {
    D3 centre{};
    std::array<D3, 3> axis{};
    D3 half{};

    Vec3 model(const D3& at) const {
        D3 p = centre;
        for (int a = 0; a < 3; ++a) {
            for (int k = 0; k < 3; ++k) p[k] += at[a] * axis[a][k];
        }
        return {static_cast<f32>(p[0]), static_cast<f32>(p[1]), static_cast<f32>(p[2])};
    }

    D3 local(const Vec3& p) const {
        const D3 d{double(p.x) - centre[0], double(p.y) - centre[1], double(p.z) - centre[2]};
        return {dot(axis[0], d), dot(axis[1], d), dot(axis[2], d)};
    }
};

Frame frame_of(const Obb& box) {
    const double x = box.rot.x, y = box.rot.y, z = box.rot.z, w = box.rot.w;
    const double n = std::sqrt(x * x + y * y + z * z + w * w);
    const double qx = x / n, qy = y / n, qz = z / n, qw = w / n;
    Frame f;
    f.centre = {box.pos.x, box.pos.y, box.pos.z};
    f.axis[0] = {1 - 2 * (qy * qy + qz * qz), 2 * (qx * qy + qz * qw), 2 * (qx * qz - qy * qw)};
    f.axis[1] = {2 * (qx * qy - qz * qw), 1 - 2 * (qx * qx + qz * qz), 2 * (qy * qz + qx * qw)};
    f.axis[2] = {2 * (qx * qz + qy * qw), 2 * (qy * qz - qx * qw), 1 - 2 * (qx * qx + qy * qy)};
    f.half = {std::abs(box.half.x), std::abs(box.half.y), std::abs(box.half.z)};
    return f;
}

// A clipping-polygon vertex: its position in box space and its weights over the source triangle's corners.
struct PolyVertex {
    D3 at{};
    D3 bary{};
};

double face_distance(const Frame& f, int face, const D3& at) {
    const int axis = face / 2;
    const double d = (face % 2 == 1 ? at[axis] : -at[axis]) - f.half[axis];
    return std::abs(d) < kOnFace ? 0.0 : d;
}

// Where edge ab crosses a face, computed from the edge's endpoints in a fixed order, so two triangles sharing the
// edge get the same bits.
PolyVertex crossing(const PolyVertex& a, double da, const PolyVertex& b, double db) {
    const bool swap = std::lexicographical_compare(b.at.begin(), b.at.end(), a.at.begin(), a.at.end());
    const PolyVertex& p = swap ? b : a;
    const PolyVertex& q = swap ? a : b;
    const double dp = swap ? db : da, dq = swap ? da : db;
    if (dp == 0.0) return p;
    if (dq == 0.0) return q;
    const double t = dp / (dp - dq);
    PolyVertex out;
    for (int k = 0; k < 3; ++k) {
        out.at[k] = p.at[k] + t * (q.at[k] - p.at[k]);
        out.bary[k] = p.bary[k] + t * (q.bary[k] - p.bary[k]);
    }
    return out;
}

// The part of a convex polygon outside face `face` meets the part inside along an edge on that face, and the inside
// part is cut again by the later faces. Those cuts are put on the outside part's edge too, so the two sides share
// every vertex along it (no T-junction).
void split_on_face_edges(const Frame& f, int face, std::vector<PolyVertex>& poly, std::vector<PolyVertex>& scratch) {
    scratch.clear();
    for (std::size_t i = 0; i < poly.size(); ++i) {
        const PolyVertex& p = poly[i];
        const PolyVertex& q = poly[(i + 1) % poly.size()];
        scratch.push_back(p);
        if (face_distance(f, face, p.at) != 0.0 || face_distance(f, face, q.at) != 0.0) continue;
        const std::size_t first = scratch.size();
        for (int later = face + 1; later < 6; ++later) {
            const double dp = face_distance(f, later, p.at), dq = face_distance(f, later, q.at);
            if ((dp > 0) == (dq > 0)) continue;
            const PolyVertex x = crossing(p, dp, q, dq);
            if (x.at != p.at && x.at != q.at) scratch.push_back(x);
        }
        const D3 along = sub(q.at, p.at);
        std::sort(scratch.begin() + static_cast<std::ptrdiff_t>(first), scratch.end(),
                  [&](const PolyVertex& a, const PolyVertex& b) { return dot(sub(a.at, p.at), along) < dot(sub(b.at, p.at), along); });
    }
    poly.swap(scratch);
}

// A convex polygon cut into triangles that keep every boundary vertex, collinear ones included. The fan starts at a
// corner whose two sides carry no collinear vertex (a fan triangle along such a side would be flat and drop it), or
// at the polygon's centroid, appended to `poly`, when no corner qualifies.
void triangulate_convex(std::vector<PolyVertex>& poly, const D3& normal, std::vector<std::array<std::size_t, 3>>& out) {
    out.clear();
    const std::size_t n = poly.size();
    if (n < 3) return;
    const double scale = std::max(dot(normal, normal), 1e-300);
    std::vector<u8> corner(n, 0);
    for (std::size_t i = 0; i < n; ++i) {
        const PolyVertex& a = poly[(i + n - 1) % n];
        const PolyVertex& b = poly[i];
        const PolyVertex& c = poly[(i + 1) % n];
        const double along = dot(cross(sub(b.at, a.at), sub(c.at, b.at)), normal);
        corner[i] = along > 0 && along * along > kMinArea2 * scale;
    }
    std::size_t apex = n;
    for (std::size_t i = 0; i < n && apex == n; ++i) {
        if (corner[i] && corner[(i + n - 1) % n] && corner[(i + 1) % n]) apex = i;
    }
    if (apex < n) {
        for (std::size_t k = 1; k + 1 < n; ++k) out.push_back({apex, (apex + k) % n, (apex + k + 1) % n});
        return;
    }
    PolyVertex centre;
    for (const PolyVertex& p : poly) {
        for (int k = 0; k < 3; ++k) {
            centre.at[k] += p.at[k] / double(n);
            centre.bary[k] += p.bary[k] / double(n);
        }
    }
    poly.push_back(centre);
    for (std::size_t i = 0; i < n; ++i) {
        const PolyVertex& a = poly[i];
        const PolyVertex& b = poly[(i + 1) % n];
        const double along = dot(cross(sub(a.at, centre.at), sub(b.at, centre.at)), normal);
        if (along > 0 && along * along > kMinArea2 * scale) out.push_back({n, i, (i + 1) % n});
    }
}

double area2(const D3& a, const D3& b, const D3& c) {
    const D3 n = cross(sub(b, a), sub(c, a));
    return dot(n, n);
}

struct VertexKey {
    std::array<u32, 3> corner{};
    std::array<u32, 3> weight_bits{};
    std::array<u32, 3> at_bits{};
    i32 cap_face{-1};
    bool operator==(const VertexKey&) const = default;
};

struct VertexKeyHash {
    std::size_t operator()(const VertexKey& k) const noexcept {
        std::size_t h = 1469598103934665603ull;
        const auto mix = [&h](u32 v) { h = (h ^ v) * 1099511628211ull; };
        for (int i = 0; i < 3; ++i) {
            mix(k.corner[i]);
            mix(k.weight_bits[i]);
            mix(k.at_bits[i]);
        }
        mix(static_cast<u32>(k.cap_face));
        return h;
    }
};

class Builder {
public:
    Builder(std::span<const Vec3> positions, const Frame& frame, BoxCutResult& out) : positions_(positions), frame_(frame), out_(out) {}

    // Zero weights are dropped and the rest sorted by corner, so the same blend made from two triangles that share
    // an edge is one vertex. A cap vertex is placed at `cap_at` (box space): a corner of a box face is no blend.
    u32 vertex(const std::array<u32, 3>& corners, const D3& bary, i32 cap_face, const D3* cap_at = nullptr) {
        std::array<std::pair<u32, float>, 3> parts{};
        int used = 0;
        for (int k = 0; k < 3; ++k) {
            const float w = static_cast<float>(std::clamp(bary[k], 0.0, 1.0));
            if (w <= 0.0f) continue;
            bool merged = false;
            for (int j = 0; j < used; ++j) {
                if (parts[j].first == corners[k]) {
                    parts[j].second += w;
                    merged = true;
                }
            }
            if (!merged) parts[used++] = {corners[k], w};
        }
        if (used == 0) parts[used++] = {corners[0], 1.0f};
        std::sort(parts.begin(), parts.begin() + used);
        float total = 0.0f;
        for (int j = 0; j < used; ++j) total += parts[j].second;
        VertexKey key;
        key.cap_face = cap_face;
        CutVertex v;
        v.cap_face = cap_face;
        double px = 0, py = 0, pz = 0;
        for (int j = 0; j < 3; ++j) {
            const bool real = j < used;
            v.corner[j] = real ? parts[j].first : parts[0].first;
            v.weight[j] = real ? (used == 1 ? 1.0f : parts[j].second / total) : 0.0f;
            key.corner[j] = v.corner[j];
            std::memcpy(&key.weight_bits[j], &v.weight[j], 4);
            const Vec3& p = positions_[v.corner[j]];
            px += double(v.weight[j]) * p.x;
            py += double(v.weight[j]) * p.y;
            pz += double(v.weight[j]) * p.z;
        }
        v.position = cap_at != nullptr ? frame_.model(*cap_at) : Vec3{static_cast<f32>(px), static_cast<f32>(py), static_cast<f32>(pz)};
        if (cap_at != nullptr) {
            std::memcpy(&key.at_bits[0], &v.position.x, 4);
            std::memcpy(&key.at_bits[1], &v.position.y, 4);
            std::memcpy(&key.at_bits[2], &v.position.z, 4);
        }
        const auto [it, added] = index_.try_emplace(key, static_cast<u32>(out_.vertices.size()));
        if (added) {
            out_.vertices.push_back(v);
        }
        return it->second;
    }

private:
    std::span<const Vec3> positions_;
    const Frame& frame_;
    BoxCutResult& out_;
    std::unordered_map<VertexKey, u32, VertexKeyHash> index_;
};

// A directed cap edge on one box face, from one triangle's crossing; the cap runs start -> end.
struct CapEdge {
    PolyVertex start, end;
    u32 source{};
};

struct D3Hash {
    std::size_t operator()(const D3& p) const noexcept {
        std::size_t h = 1469598103934665603ull;
        for (double c : p) {
            std::uint64_t bits;
            std::memcpy(&bits, &c, 8);
            h = (h ^ bits) * 1099511628211ull;
        }
        return h;
    }
};

struct LoopPoint {
    double x{}, y{};
    PolyVertex at;
    u32 source{};
};

double signed_area(const std::vector<LoopPoint>& loop) {
    double a = 0.0;
    for (std::size_t i = 0, j = loop.size() - 1; i < loop.size(); j = i++) a += loop[j].x * loop[i].y - loop[i].x * loop[j].y;
    return 0.5 * a;
}

bool inside_polygon(const std::vector<LoopPoint>& loop, double x, double y) {
    bool in = false;
    for (std::size_t i = 0, j = loop.size() - 1; i < loop.size(); j = i++) {
        const LoopPoint& a = loop[i];
        const LoopPoint& b = loop[j];
        if ((a.y > y) != (b.y > y) && x < (b.x - a.x) * (y - a.y) / (b.y - a.y) + a.x) in = !in;
    }
    return in;
}

double orient(const LoopPoint& a, const LoopPoint& b, const LoopPoint& c) { return (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x); }

bool in_triangle(const LoopPoint& a, const LoopPoint& b, const LoopPoint& c, const LoopPoint& p) {
    return orient(a, b, p) >= 0 && orient(b, c, p) >= 0 && orient(c, a, p) >= 0;
}

// Joins `hole` (clockwise) into `outer` (counter-clockwise) through a bridge from the hole's rightmost point to a
// visible outer point (Eberly, "Triangulation by Ear Clipping" 3).
bool bridge(std::vector<LoopPoint>& outer, const std::vector<LoopPoint>& hole) {
    std::size_t m = 0;
    for (std::size_t i = 1; i < hole.size(); ++i) {
        if (hole[i].x > hole[m].x) m = i;
    }
    const LoopPoint& h = hole[m];
    double best_x = std::numeric_limits<double>::infinity();
    std::size_t hit = outer.size();
    for (std::size_t i = 0; i < outer.size(); ++i) {
        const LoopPoint& a = outer[i];
        const LoopPoint& b = outer[(i + 1) % outer.size()];
        if ((a.y > h.y) == (b.y > h.y)) continue;
        const double x = a.x + (h.y - a.y) * (b.x - a.x) / (b.y - a.y);
        if (x < h.x || x >= best_x) continue;
        best_x = x;
        hit = a.x > b.x ? i : (i + 1) % outer.size();
    }
    if (hit == outer.size()) return false;
    LoopPoint ray_hit = h;
    ray_hit.x = best_x;
    std::size_t visible = hit;
    double best_angle = std::numeric_limits<double>::infinity();
    for (std::size_t i = 0; i < outer.size(); ++i) {
        if (i == hit) continue;
        const LoopPoint& p = outer[i];
        const bool inside = orient(h, ray_hit, outer[hit]) >= 0 ? in_triangle(h, ray_hit, outer[hit], p) : in_triangle(h, outer[hit], ray_hit, p);
        if (!inside || p.x < h.x) continue;
        const double angle = std::atan2(std::abs(p.y - h.y), p.x - h.x);
        if (angle < best_angle) {
            best_angle = angle;
            visible = i;
        }
    }
    std::vector<LoopPoint> joined;
    joined.reserve(outer.size() + hole.size() + 2);
    joined.insert(joined.end(), outer.begin(), outer.begin() + static_cast<std::ptrdiff_t>(visible) + 1);
    for (std::size_t k = 0; k <= hole.size(); ++k) joined.push_back(hole[(m + k) % hole.size()]);
    joined.push_back(outer[visible]);
    joined.insert(joined.end(), outer.begin() + static_cast<std::ptrdiff_t>(visible) + 1, outer.end());
    outer = std::move(joined);
    return true;
}

// Ear clipping of a counter-clockwise polygon; false when it finds no ear (a self-crossing loop).
bool ear_clip(const std::vector<LoopPoint>& poly, std::vector<std::array<std::size_t, 3>>& out) {
    std::vector<std::size_t> left(poly.size());
    for (std::size_t i = 0; i < left.size(); ++i) left[i] = i;
    while (left.size() > 3) {
        bool clipped = false;
        for (std::size_t i = 0; i < left.size(); ++i) {
            const std::size_t ia = left[(i + left.size() - 1) % left.size()], ib = left[i], ic = left[(i + 1) % left.size()];
            const LoopPoint &a = poly[ia], &b = poly[ib], &c = poly[ic];
            if (orient(a, b, c) <= 0) continue;
            bool blocked = false;
            for (std::size_t j : left) {
                if (j == ia || j == ib || j == ic) continue;
                const LoopPoint& p = poly[j];
                if ((p.x == a.x && p.y == a.y) || (p.x == b.x && p.y == b.y) || (p.x == c.x && p.y == c.y)) continue;
                if (in_triangle(a, b, c, p)) {
                    blocked = true;
                    break;
                }
            }
            if (blocked) continue;
            out.push_back({ia, ib, ic});
            left.erase(left.begin() + static_cast<std::ptrdiff_t>(i));
            clipped = true;
            break;
        }
        if (!clipped) return false;
    }
    if (orient(poly[left[0]], poly[left[1]], poly[left[2]]) > 0) out.push_back({left[0], left[1], left[2]});
    return true;
}

struct Chain {
    std::vector<LoopPoint> points;   // a closed loop does not repeat its first point; an open chain ends at its last
    bool closed{};
};

std::vector<Chain> chain_face(int face, const std::vector<CapEdge>& edges) {
    std::unordered_multimap<D3, std::size_t, D3Hash> starting;
    for (std::size_t e = 0; e < edges.size(); ++e) starting.emplace(edges[e].start.at, e);
    std::unordered_map<D3, u32, D3Hash> ending;
    for (const CapEdge& e : edges) ++ending[e.end.at];
    std::vector<u8> used(edges.size(), 0);
    const int axis = face / 2, u = (axis + 1) % 3, v = (axis + 2) % 3;
    const auto point = [&](const PolyVertex& p, u32 source) { return LoopPoint{p.at[u], p.at[v], p, source}; };
    std::vector<Chain> chains;
    // Open chains are walked first, each from an edge nothing leads into, so each comes out whole.
    for (int pass = 0; pass < 2; ++pass) {
        for (std::size_t first = 0; first < edges.size(); ++first) {
            if (used[first] || (pass == 0 && ending.contains(edges[first].start.at))) continue;
            Chain chain;
            std::size_t e = first;
            while (true) {
                used[e] = 1;
                chain.points.push_back(point(edges[e].start, edges[e].source));
                if (pass == 1 && edges[e].end.at == edges[first].start.at) {
                    chain.closed = true;
                    break;
                }
                std::size_t next = edges.size();
                const auto [lo, hi] = starting.equal_range(edges[e].end.at);
                for (auto it = lo; it != hi; ++it) {
                    if (!used[it->second]) {
                        next = it->second;
                        break;
                    }
                }
                if (next == edges.size()) {
                    chain.points.push_back(point(edges[e].end, edges[e].source));
                    break;
                }
                e = next;
            }
            if (chain.points.size() >= (chain.closed ? 3u : 2u)) chains.push_back(std::move(chain));
        }
    }
    return chains;
}

std::vector<u32> nesting_depth(const std::vector<std::vector<LoopPoint>>& loops) {
    std::vector<u32> depth(loops.size(), 0);
    for (std::size_t i = 0; i < loops.size(); ++i) {
        for (std::size_t j = 0; j < loops.size(); ++j) {
            if (i != j && inside_polygon(loops[j], loops[i][0].x, loops[i][0].y)) ++depth[i];
        }
    }
    return depth;
}

// Where a point on the face rectangle lies along its boundary, counter-clockwise from the (-u, -v) corner, one unit
// per side; negative when it is not on the boundary.
double perimeter_at(double x, double y, double hu, double hv) {
    const double tol = 1e-5 * std::max({hu, hv, 1.0});
    if (std::abs(y + hv) <= tol) return std::clamp((x + hu) / (2 * hu), 0.0, 1.0);
    if (std::abs(x - hu) <= tol) return 1 + std::clamp((y + hv) / (2 * hv), 0.0, 1.0);
    if (std::abs(y - hv) <= tol) return 2 + std::clamp((hu - x) / (2 * hu), 0.0, 1.0);
    if (std::abs(x + hu) <= tol) return 3 + std::clamp((hv - y) / (2 * hv), 0.0, 1.0);
    return -1.0;
}

// Open chains closed along the face rectangle: the cap boundary runs round the rectangle in the same sense as its
// loops (counter-clockwise when `ccw`), from each chain's end to the next chain's start. A chain that does not
// both start and end on the rectangle stays open.
std::vector<std::vector<LoopPoint>> close_on_rectangle(int face, const Frame& f, std::vector<Chain>& open, bool ccw, u32& unclosed) {
    const int axis = face / 2, u = (axis + 1) % 3, v = (axis + 2) % 3;
    const double hu = f.half[u], hv = f.half[v];
    std::vector<std::size_t> usable;
    std::vector<double> start_at(open.size()), end_at(open.size());
    for (std::size_t c = 0; c < open.size(); ++c) {
        start_at[c] = perimeter_at(open[c].points.front().x, open[c].points.front().y, hu, hv);
        end_at[c] = perimeter_at(open[c].points.back().x, open[c].points.back().y, hu, hv);
        if (start_at[c] >= 0 && end_at[c] >= 0) usable.push_back(c);
        else ++unclosed;
    }
    const auto ahead = [ccw](double from, double to) {
        const double d = ccw ? to - from : from - to;
        return d < 0 ? d + 4.0 : d;
    };
    std::vector<std::size_t> next(open.size(), open.size());
    for (std::size_t c : usable) {
        double best = 5.0;
        for (std::size_t d : usable) {
            const double gap = ahead(end_at[c], start_at[d]);
            if (gap < best) {
                best = gap;
                next[c] = d;
            }
        }
    }
    std::vector<u8> taken(open.size(), 0);
    std::vector<std::vector<LoopPoint>> loops;
    for (std::size_t first : usable) {
        if (taken[first]) continue;
        std::vector<LoopPoint> loop;
        std::size_t c = first;
        u32 members = 0;
        bool ok = true;
        do {
            if (taken[c]) {
                ok = false;
                break;
            }
            taken[c] = 1;
            ++members;
            loop.insert(loop.end(), open[c].points.begin(), open[c].points.end());
            const std::size_t n = next[c];
            const double gap = ahead(end_at[c], start_at[n]);
            // The rectangle corners passed on the way, each with the attributes of the point before it.
            for (int k = 0; k < 4; ++k) {
                const int corner = ccw ? (static_cast<int>(std::floor(end_at[c])) + 1 + k) % 4 : (static_cast<int>(std::ceil(end_at[c])) + 7 - k) % 4;
                const double to_corner = ahead(end_at[c], corner);
                if (to_corner <= 1e-12 || to_corner >= gap) continue;
                LoopPoint p = loop.back();
                p.x = corner == 0 || corner == 3 ? -hu : hu;
                p.y = corner <= 1 ? -hv : hv;
                p.at.at[axis] = (face % 2 == 1 ? 1.0 : -1.0) * f.half[axis];
                p.at.at[u] = p.x;
                p.at.at[v] = p.y;
                loop.push_back(p);
            }
            c = n;
        } while (c != first);
        if (!ok || loop.size() < 3) {
            unclosed += members;
            continue;
        }
        loops.push_back(std::move(loop));
    }
    return loops;
}

void triangulate_face(int face, const std::vector<std::vector<LoopPoint>>& loops, const std::vector<std::array<u32, 3>>& corners_of,
                      Builder& builder, BoxCutResult& out) {
    const std::vector<u32> depth = nesting_depth(loops);
    for (std::size_t i = 0; i < loops.size(); ++i) {
        if (depth[i] % 2 != 0) continue;
        std::vector<LoopPoint> outer = loops[i];
        const bool flipped = signed_area(outer) < 0;
        if (flipped) std::reverse(outer.begin(), outer.end());
        std::vector<std::vector<LoopPoint>> holes;
        for (std::size_t j = 0; j < loops.size(); ++j) {
            if (depth[j] != depth[i] + 1 || !inside_polygon(loops[i], loops[j][0].x, loops[j][0].y)) continue;
            std::vector<LoopPoint> hole = loops[j];
            if (signed_area(hole) > 0) std::reverse(hole.begin(), hole.end());
            holes.push_back(std::move(hole));
        }
        const auto rightmost = [](const std::vector<LoopPoint>& l) {
            return std::max_element(l.begin(), l.end(), [](const LoopPoint& p, const LoopPoint& q) { return p.x < q.x; })->x;
        };
        std::sort(holes.begin(), holes.end(), [&](const auto& a, const auto& b) { return rightmost(a) > rightmost(b); });
        bool ok = true;
        for (const auto& hole : holes) ok = ok && bridge(outer, hole);
        std::vector<std::array<std::size_t, 3>> triangles;
        if (!ok || !ear_clip(outer, triangles)) {
            out.open_chains += 1 + static_cast<u32>(holes.size());
            continue;
        }
        out.closed_loops += 1 + static_cast<u32>(holes.size());
        for (const auto& t : triangles) {
            CutTriangle cap;
            cap.source = outer[t[0]].source;
            for (int k = 0; k < 3; ++k) {
                const LoopPoint& p = outer[t[flipped ? 2 - k : k]];
                cap.vertex[k] = builder.vertex(corners_of[p.source], p.at.bary, face, &p.at.at);
            }
            if (cap.vertex[0] != cap.vertex[1] && cap.vertex[1] != cap.vertex[2] && cap.vertex[0] != cap.vertex[2]) out.caps.push_back(cap);
        }
    }
}

using EdgeKey = std::array<long long, 6>;

struct EdgeKeyHash {
    std::size_t operator()(const EdgeKey& k) const noexcept {
        std::size_t h = 1469598103934665603ull;
        for (long long v : k) h = (h ^ static_cast<std::size_t>(v)) * 1099511628211ull;
        return h;
    }
};

// A mesh edge named by its endpoints' positions (so a seam's split vertices name one edge), lower endpoint first.
// `flipped` says whether (a, b) runs against that order.
EdgeKey edge_key(const Vec3& a, const Vec3& b, bool& flipped) {
    const auto q = [](float v) { return std::llround(double(v) * 1e6); };
    const std::array<long long, 3> qa{q(a.x), q(a.y), q(a.z)}, qb{q(b.x), q(b.y), q(b.z)};
    flipped = qb < qa;
    return flipped ? EdgeKey{qb[0], qb[1], qb[2], qa[0], qa[1], qa[2]} : EdgeKey{qa[0], qa[1], qa[2], qb[0], qb[1], qb[2]};
}

// Where a cut vertex lies on an edge of its source triangle: the edge's two corners and how far along from the
// first; false for a vertex inside the triangle.
bool on_edge(const CutVertex& v, u32& from, u32& to, double& t) {
    int count = 0;
    for (int k = 0; k < 3; ++k) count += v.weight[k] > 0.0f;
    if (count != 2) return false;
    const int a = v.weight[0] > 0.0f ? 0 : 1;
    const int b = v.weight[2] > 0.0f ? 2 : 1;
    from = v.corner[a];
    to = v.corner[b];
    t = double(v.weight[b]) / (double(v.weight[a]) + double(v.weight[b]));
    return true;
}

// Pieces have vertices on their source triangle's edges wherever a face plane crosses them, also outside the box.
// The triangle across such an edge (untouched, or another piece) is split at the same points, so no T-junction is
// left for the rasteriser to crack open.
void mend_edges(std::span<const Vec3> positions, std::span<const u32> indices, Builder& builder, BoxCutResult& out) {
    std::unordered_map<EdgeKey, std::vector<double>, EdgeKeyHash> points;
    Vec3 lo{1e30f, 1e30f, 1e30f}, hi{-1e30f, -1e30f, -1e30f};
    for (const CutTriangle& piece : out.pieces) {
        for (u32 vi : piece.vertex) {
            const CutVertex& v = out.vertices[vi];
            u32 from, to;
            double t;
            if (!on_edge(v, from, to, t)) continue;
            bool flipped;
            points[edge_key(positions[from], positions[to], flipped)].push_back(flipped ? 1.0 - t : t);
            lo = {std::min(lo.x, v.position.x), std::min(lo.y, v.position.y), std::min(lo.z, v.position.z)};
            hi = {std::max(hi.x, v.position.x), std::max(hi.y, v.position.y), std::max(hi.z, v.position.z)};
        }
    }
    if (points.empty()) return;
    for (auto& [key, list] : points) {
        std::sort(list.begin(), list.end());
        list.erase(std::unique(list.begin(), list.end(), [](double a, double b) { return b - a < 1e-7; }), list.end());
    }

    // A triangle as a polygon over its source's corners, split where its edges carry other triangles' vertices.
    std::vector<PolyVertex> poly;
    std::vector<std::array<std::size_t, 3>> fan;
    const auto resplit = [&](u32 source, const std::array<D3, 3>& bary, std::vector<CutTriangle>& emitted) {
        const std::array<u32, 3> corners{indices[source * 3], indices[source * 3 + 1], indices[source * 3 + 2]};
        const auto at = [&](const D3& w) {
            D3 p{};
            for (int k = 0; k < 3; ++k) {
                const Vec3& c = positions[corners[k]];
                p[0] += w[k] * c.x;
                p[1] += w[k] * c.y;
                p[2] += w[k] * c.z;
            }
            return p;
        };
        poly.clear();
        bool split = false;
        for (int e = 0; e < 3; ++e) {
            const D3& p = bary[e];
            const D3& q = bary[(e + 1) % 3];
            poly.push_back({at(p), p});
            // The edge lies on source edge (i, j) when both ends weigh nothing on the third corner.
            int third = -1;
            for (int k = 0; k < 3; ++k) {
                if (p[k] <= 0.0 && q[k] <= 0.0) third = k;
            }
            if (third < 0) continue;
            const int i = (third + 1) % 3, j = (third + 2) % 3;
            bool flipped;
            const auto found = points.find(edge_key(positions[corners[i]], positions[corners[j]], flipped));
            if (found == points.end()) continue;
            // Positions along the edge from corner i to corner j, as `points` measures them.
            const auto along = [&](const D3& w) {
                const double s = w[j] / (w[i] + w[j]);
                return flipped ? 1.0 - s : s;
            };
            const double tp = along(p), tq = along(q);
            const std::size_t first = poly.size();
            for (double t : found->second) {
                if (t <= std::min(tp, tq) + 1e-7 || t >= std::max(tp, tq) - 1e-7) continue;
                D3 w{};
                const double s = flipped ? 1.0 - t : t;
                w[i] = 1.0 - s;
                w[j] = s;
                poly.push_back({at(w), w});
            }
            if (tq < tp) std::reverse(poly.begin() + static_cast<std::ptrdiff_t>(first), poly.end());
            split = split || poly.size() > first;
        }
        if (!split) return false;
        const D3 winding = cross(sub(poly[1].at, poly[0].at), sub(poly.back().at, poly[0].at));
        D3 normal = cross(sub(at(bary[1]), at(bary[0])), sub(at(bary[2]), at(bary[0])));
        if (dot(normal, normal) == 0.0) normal = winding;
        triangulate_convex(poly, normal, fan);
        for (const auto& [a, b, c] : fan) {
            emitted.push_back({source, {builder.vertex(corners, poly[a].bary, -1), builder.vertex(corners, poly[b].bary, -1),
                                        builder.vertex(corners, poly[c].bary, -1)}});
        }
        return true;
    };

    std::vector<CutTriangle> mended;
    mended.reserve(out.pieces.size());
    for (const CutTriangle& piece : out.pieces) {
        const std::array<u32, 3> corners{indices[piece.source * 3], indices[piece.source * 3 + 1], indices[piece.source * 3 + 2]};
        std::array<D3, 3> bary{};
        for (int k = 0; k < 3; ++k) {
            const CutVertex& v = out.vertices[piece.vertex[k]];
            for (int s = 0; s < 3; ++s) {
                for (int c = 0; c < 3; ++c) {
                    if (v.corner[s] == corners[c] && v.weight[s] > 0.0f) {
                        bary[k][c] += v.weight[s];
                        break;
                    }
                }
            }
        }
        if (!resplit(piece.source, bary, mended)) mended.push_back(piece);
    }
    const double slack = 1e-5;
    for (std::size_t t = 0; t < out.replaced.size(); ++t) {
        if (out.replaced[t]) continue;
        const Vec3 &a = positions[indices[t * 3]], &b = positions[indices[t * 3 + 1]], &c = positions[indices[t * 3 + 2]];
        if (std::max({a.x, b.x, c.x}) < lo.x - slack || std::min({a.x, b.x, c.x}) > hi.x + slack || std::max({a.y, b.y, c.y}) < lo.y - slack
            || std::min({a.y, b.y, c.y}) > hi.y + slack || std::max({a.z, b.z, c.z}) < lo.z - slack || std::min({a.z, b.z, c.z}) > hi.z + slack) {
            continue;
        }
        if (resplit(static_cast<u32>(t), {D3{1, 0, 0}, D3{0, 1, 0}, D3{0, 0, 1}}, mended)) {
            out.replaced[t] = 1;
            ++out.replaced_count;
        }
    }
    out.pieces = std::move(mended);
}

}  // namespace

Vec3 box_face_normal(const Obb& box, i32 face) {
    const Frame f = frame_of(box);
    const D3& a = f.axis[face / 2];
    const double s = face % 2 == 1 ? 1.0 : -1.0;
    return {static_cast<f32>(s * a[0]), static_cast<f32>(s * a[1]), static_cast<f32>(s * a[2])};
}

namespace {
bool g_slice_flipped = false;
}

void set_slice_box_flipped(bool on) noexcept { g_slice_flipped = on; }

Obb slice_box(const Obb& plane, bool keep_front, std::span<const Vec3> points) {
    if (g_slice_flipped) keep_front = !keep_front;
    const Frame f = frame_of({plane.pos, plane.rot, {1, 1, 1}});
    if (points.empty()) return {plane.pos, plane.rot, {}};
    const double removed = keep_front ? -1.0 : 1.0;
    constexpr double inf = std::numeric_limits<double>::infinity();
    double lo_u = inf, hi_u = -inf, lo_v = inf, hi_v = -inf, depth = 0;
    for (const Vec3& p : points) {
        const D3 l = f.local(p);
        lo_u = std::min(lo_u, l[0]), hi_u = std::max(hi_u, l[0]);
        lo_v = std::min(lo_v, l[1]), hi_v = std::max(hi_v, l[1]);
        depth = std::max(depth, removed * l[2]);
    }
    const double margin = 0.01 + 0.01 * std::max({hi_u - lo_u, hi_v - lo_v, depth});
    const double half_w = (depth + margin) / 2;
    const Vec3 centre = f.model({(lo_u + hi_u) / 2, (lo_v + hi_v) / 2, removed * half_w});
    return {centre, plane.rot,
            {static_cast<f32>((hi_u - lo_u) / 2 + margin), static_cast<f32>((hi_v - lo_v) / 2 + margin), static_cast<f32>(half_w)}};
}

BoxCutResult box_cut(std::span<const Vec3> positions, std::span<const u32> indices, const Obb& box, bool caps) {
    BoxCutResult out;
    const std::size_t triangles = indices.size() / 3;
    out.replaced.assign(triangles, 0);
    const Frame f = frame_of(box);
    Builder builder(positions, f, out);
    std::array<std::vector<CapEdge>, 6> cap_edges;
    std::vector<std::array<u32, 3>> corners_of(triangles);
    std::vector<PolyVertex> poly, outside, inside, scratch;
    std::vector<std::array<std::size_t, 3>> fan;

    for (std::size_t t = 0; t < triangles; ++t) {
        const std::array<u32, 3> corners{indices[t * 3], indices[t * 3 + 1], indices[t * 3 + 2]};
        if (corners[0] >= positions.size() || corners[1] >= positions.size() || corners[2] >= positions.size()) continue;
        corners_of[t] = corners;
        std::array<PolyVertex, 3> tri;
        for (int k = 0; k < 3; ++k) {
            tri[k].at = f.local(positions[corners[k]]);
            tri[k].bary = {k == 0 ? 1.0 : 0.0, k == 1 ? 1.0 : 0.0, k == 2 ? 1.0 : 0.0};
        }
        bool apart = false;
        for (int a = 0; a < 3 && !apart; ++a) {
            const double lo = std::min({tri[0].at[a], tri[1].at[a], tri[2].at[a]});
            const double hi = std::max({tri[0].at[a], tri[1].at[a], tri[2].at[a]});
            apart = lo >= f.half[a] - kOnFace || hi <= -f.half[a] + kOnFace;
        }
        if (apart) continue;

        // Peel off the part outside each face in turn; what survives all six is inside the box.
        const D3 winding = cross(sub(tri[1].at, tri[0].at), sub(tri[2].at, tri[0].at));
        const std::size_t pieces_before = out.pieces.size();
        poly.assign(tri.begin(), tri.end());
        for (int face = 0; face < 6 && poly.size() >= 3; ++face) {
            outside.clear();
            inside.clear();
            for (std::size_t i = 0; i < poly.size(); ++i) {
                const PolyVertex& a = poly[i];
                const PolyVertex& b = poly[(i + 1) % poly.size()];
                const double da = face_distance(f, face, a.at), db = face_distance(f, face, b.at);
                (da > 0 ? outside : inside).push_back(a);
                if ((da > 0) != (db > 0)) {
                    const PolyVertex x = crossing(a, da, b, db);
                    outside.push_back(x);
                    inside.push_back(x);
                }
            }
            if (outside.size() >= 3) {
                split_on_face_edges(f, face, outside, scratch);
                triangulate_convex(outside, winding, fan);
                for (const auto& [a, b, c] : fan) {
                    CutTriangle piece;
                    piece.source = static_cast<u32>(t);
                    piece.vertex = {builder.vertex(corners, outside[a].bary, -1), builder.vertex(corners, outside[b].bary, -1),
                                    builder.vertex(corners, outside[c].bary, -1)};
                    out.pieces.push_back(piece);
                }
            }
            poly.swap(inside);
        }
        double inside_area = 0.0;
        for (std::size_t i = 1; i + 1 < poly.size(); ++i) inside_area += std::sqrt(area2(poly[0].at, poly[i].at, poly[i + 1].at));
        if (inside_area * inside_area < kMinArea2) {
            out.pieces.resize(pieces_before);
            continue;
        }
        out.replaced[t] = 1;
        ++out.replaced_count;
        if (!caps) continue;

        // The triangle's crossing of each face, trimmed to the face's rectangle, directed so the cap runs against
        // the kept part's boundary (the triangle keeps the face's outer side on its left about its winding normal).
        for (int face = 0; face < 6; ++face) {
            std::array<double, 3> d{};
            for (int k = 0; k < 3; ++k) d[k] = face_distance(f, face, tri[k].at);
            PolyVertex ends[2];
            int found = 0;
            for (int k = 0; k < 3 && found < 2; ++k) {
                const int j = (k + 1) % 3;
                if ((d[k] > 0) != (d[j] > 0)) ends[found++] = crossing(tri[k], d[k], tri[j], d[j]);
            }
            if (found != 2 || ends[0].at == ends[1].at) continue;
            double t0 = 0.0, t1 = 1.0;
            for (int other = 0; other < 6 && t0 < t1; ++other) {
                if (other == face) continue;
                const double a = face_distance(f, other, ends[0].at), b = face_distance(f, other, ends[1].at);
                if (a > 0 && b > 0) t1 = -1.0;
                else if (a > 0) t0 = std::max(t0, a / (a - b));
                else if (b > 0) t1 = std::min(t1, a / (a - b));
            }
            if (t1 - t0 < 1e-9) continue;
            const auto at = [&](double s) {
                if (s == 0.0) return ends[0];
                if (s == 1.0) return ends[1];
                PolyVertex p;
                for (int k = 0; k < 3; ++k) {
                    p.at[k] = ends[0].at[k] + s * (ends[1].at[k] - ends[0].at[k]);
                    p.bary[k] = ends[0].bary[k] + s * (ends[1].bary[k] - ends[0].bary[k]);
                }
                return p;
            };
            PolyVertex p = at(t0), q = at(t1);
            D3 normal{};
            normal[face / 2] = face % 2 == 1 ? 1.0 : -1.0;
            if (dot(cross(winding, sub(q.at, p.at)), normal) < 0) std::swap(p, q);
            cap_edges[face].push_back({q, p, static_cast<u32>(t)});
        }
    }
    mend_edges(positions, indices, builder, out);
    if (!caps) return out;

    // Caps wind as the surface winds about the solid: the closed loops vote (an outer loop winds as its face's cap
    // must), else the sign of the mesh's volume decides; an open sheet has neither and its chains stay open.
    std::array<std::vector<Chain>, 6> chains;
    double vote = 0.0;
    for (int face = 0; face < 6; ++face) {
        chains[face] = chain_face(face, cap_edges[face]);
        std::vector<std::vector<LoopPoint>> closed;
        for (const Chain& c : chains[face]) {
            if (c.closed) closed.push_back(c.points);
        }
        const std::vector<u32> depth = nesting_depth(closed);
        for (std::size_t i = 0; i < closed.size(); ++i) {
            if (depth[i] % 2 == 0) vote += (signed_area(closed[i]) > 0 ? 1.0 : -1.0) * (face % 2 == 1 ? -1.0 : 1.0);
        }
    }
    if (vote == 0.0 && !positions.empty()) {
        const Vec3 o = positions[0];
        const auto rel = [&](u32 i) { return D3{double(positions[i].x) - o.x, double(positions[i].y) - o.y, double(positions[i].z) - o.z}; };
        for (std::size_t t = 0; t < triangles; ++t) {
            if (indices[t * 3] >= positions.size() || indices[t * 3 + 1] >= positions.size() || indices[t * 3 + 2] >= positions.size()) continue;
            vote += dot(rel(indices[t * 3]), cross(rel(indices[t * 3 + 1]), rel(indices[t * 3 + 2])));
        }
        if (std::abs(vote) < 1e-9) vote = 0.0;
    }
    for (int face = 0; face < 6; ++face) {
        std::vector<std::vector<LoopPoint>> loops;
        std::vector<Chain> open;
        for (Chain& c : chains[face]) {
            if (c.closed) loops.push_back(std::move(c.points));
            else open.push_back(std::move(c));
        }
        if (!open.empty() && vote == 0.0) {
            out.open_chains += static_cast<u32>(open.size());
        } else if (!open.empty()) {
            // vote > 0: the surface winds outward, so caps face into the box: counter-clockwise on a -axis face.
            const bool ccw = (vote > 0) == (face % 2 == 0);
            for (auto& l : close_on_rectangle(face, f, open, ccw, out.open_chains)) loops.push_back(std::move(l));
        }
        if (!loops.empty()) triangulate_face(face, loops, corners_of, builder, out);
    }
    return out;
}

}  // namespace echo::codecs
