#include <echo/codecs/coplanar_merge.hpp>

#include <algorithm>
#include <cmath>
#include <utility>

namespace echo::codecs {
namespace {

constexpr u32    kNone = ~0u;
constexpr double kStraightDistance = 1e-5;   // metres a dropped outline vertex may sit off its neighbours' line
constexpr double kStraightSin = 1e-4;
constexpr double kAreaTolerance = 1e-4;      // relative; a wrong triangulation is off by a whole triangle

struct D3 {
    double x, y, z;
};
D3     d3(const Vec3& v) { return {v.x, v.y, v.z}; }
D3     operator-(D3 a, D3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
D3     cross(D3 a, D3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
double dot(D3 a, D3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
double length(D3 a) { return std::sqrt(dot(a, a)); }

u64 edge_key(u32 from, u32 to) { return (u64{from} << 32) | to; }

bool same_position(const Vec3& p, const Vec3& q) { return p.x == q.x && p.y == q.y && p.z == q.z; }

// One index per distinct position among the referenced vertices, so faces split at UV seams stay neighbours.
std::vector<u32> weld(std::span<const Vec3> positions, std::span<const std::array<u32, 3>> triangles) {
    std::vector<u32> canon(positions.size(), kNone);
    std::vector<u32> used;
    used.reserve(triangles.size() * 3);
    for (const auto& t : triangles) {
        for (u32 v : t) {
            if (canon[v] == kNone) {
                canon[v] = v;
                used.push_back(v);
            }
        }
    }
    std::sort(used.begin(), used.end(), [&](u32 a, u32 b) {
        const Vec3& p = positions[a];
        const Vec3& q = positions[b];
        if (p.x != q.x) return p.x < q.x;
        if (p.y != q.y) return p.y < q.y;
        if (p.z != q.z) return p.z < q.z;
        return a < b;
    });
    for (std::size_t k = 1; k < used.size(); ++k) {
        if (same_position(positions[used[k]], positions[used[k - 1]])) canon[used[k]] = canon[used[k - 1]];
    }
    return canon;
}

bool straight(D3 a, D3 v, D3 b) {
    const D3     in = v - a, out = b - v, chord = b - a;
    const double chord_length = length(chord);
    if (dot(in, out) <= 0.0 || chord_length == 0.0) return false;
    if (length(cross(in, out)) > kStraightSin * length(in) * length(out)) return false;
    return length(cross(in, chord)) <= kStraightDistance * chord_length;
}

// Ear clipping with holes bridged in, after earcut (mapbox, ISC): outer rings counter-clockwise, holes clockwise.
struct Node {
    u32    vertex;
    double x, y;
    int    prev, next;
};

double area(const Node& p, const Node& q, const Node& r) { return (q.y - p.y) * (r.x - q.x) - (q.x - p.x) * (r.y - q.y); }

bool point_in_triangle(const Node& a, const Node& b, const Node& c, const Node& p) {
    return (c.x - p.x) * (a.y - p.y) >= (a.x - p.x) * (c.y - p.y) && (a.x - p.x) * (b.y - p.y) >= (b.x - p.x) * (a.y - p.y)
        && (b.x - p.x) * (c.y - p.y) >= (c.x - p.x) * (b.y - p.y);
}

struct Polygon {
    std::vector<Node> nodes;

    int ring(std::span<const u32> loop, std::span<const std::array<double, 2>> uv) {
        const int first = static_cast<int>(nodes.size());
        const int count = static_cast<int>(loop.size());
        for (int k = 0; k < count; ++k) {
            nodes.push_back({loop[k], uv[k][0], uv[k][1], first + (k + count - 1) % count, first + (k + 1) % count});
        }
        return first;
    }

    void remove(int i) {
        nodes[nodes[i].prev].next = nodes[i].next;
        nodes[nodes[i].next].prev = nodes[i].prev;
    }

    int leftmost(int start) const {
        int best = start;
        for (int p = nodes[start].next; p != start; p = nodes[p].next) {
            if (nodes[p].x < nodes[best].x || (nodes[p].x == nodes[best].x && nodes[p].y < nodes[best].y)) best = p;
        }
        return best;
    }

    bool locally_inside(int ai, int bi) const {
        const Node& a = nodes[ai];
        const Node& b = nodes[bi];
        const Node& prev = nodes[a.prev];
        const Node& next = nodes[a.next];
        return area(prev, a, next) < 0 ? area(a, b, next) >= 0 && area(a, prev, b) >= 0
                                       : area(a, b, prev) < 0 || area(a, next, b) < 0;
    }

    bool sector_contains_sector(int m, int p) const {
        return area(nodes[nodes[m].prev], nodes[m], nodes[nodes[p].prev]) < 0
            && area(nodes[nodes[p].next], nodes[m], nodes[nodes[m].next]) < 0;
    }

    // The outer node a hole's leftmost node can join by a segment crossing nothing, or -1.
    int hole_bridge(int hole, int outer) const {
        const double hx = nodes[hole].x, hy = nodes[hole].y;
        double       qx = -HUGE_VAL;
        int          m = -1;
        int          p = outer;
        do {
            const Node& a = nodes[p];
            const Node& b = nodes[a.next];
            if (hy <= a.y && hy >= b.y && b.y != a.y) {
                const double x = a.x + (hy - a.y) * (b.x - a.x) / (b.y - a.y);
                if (x <= hx && x > qx) {
                    qx = x;
                    m = a.x < b.x ? p : a.next;
                    if (x == hx) return m;
                }
            }
            p = a.next;
        } while (p != outer);
        if (m < 0) return -1;

        const int    stop = m;
        const double mx = nodes[m].x, my = nodes[m].y;
        double       tan_min = HUGE_VAL;
        const Node   ray_left{0, hy < my ? hx : qx, hy, 0, 0}, ray_right{0, hy < my ? qx : hx, hy, 0, 0};
        const Node   corner{0, mx, my, 0, 0};
        p = m;
        do {
            const Node& c = nodes[p];
            if (hx >= c.x && c.x >= mx && hx != c.x && point_in_triangle(ray_left, corner, ray_right, c)) {
                const double tan = std::abs(hy - c.y) / (hx - c.x);
                if (locally_inside(p, hole)
                    && (tan < tan_min || (tan == tan_min && (c.x > nodes[m].x || (c.x == nodes[m].x && sector_contains_sector(m, p)))))) {
                    m = p;
                    tan_min = tan;
                }
            }
            p = c.next;
        } while (p != stop);
        return m;
    }

    // Joins b's ring into a's by the segment a-b, walked both ways.
    void split(int a, int b) {
        const int a2 = static_cast<int>(nodes.size());
        const int b2 = a2 + 1;
        const int an = nodes[a].next, bp = nodes[b].prev;
        nodes.push_back({nodes[a].vertex, nodes[a].x, nodes[a].y, b2, an});
        nodes.push_back({nodes[b].vertex, nodes[b].x, nodes[b].y, bp, a2});
        nodes[a].next = b;
        nodes[b].prev = a;
        nodes[an].prev = a2;
        nodes[bp].next = b2;
    }

    bool is_ear(int ear) const {
        const Node& a = nodes[nodes[ear].prev];
        const Node& b = nodes[ear];
        const Node& c = nodes[b.next];
        if (area(a, b, c) >= 0) return false;
        const double x0 = std::min({a.x, b.x, c.x}), x1 = std::max({a.x, b.x, c.x});
        const double y0 = std::min({a.y, b.y, c.y}), y1 = std::max({a.y, b.y, c.y});
        for (int p = c.next; p != b.prev; p = nodes[p].next) {
            const Node& q = nodes[p];
            if (q.vertex == a.vertex || q.vertex == b.vertex || q.vertex == c.vertex) continue;
            if (q.x < x0 || q.x > x1 || q.y < y0 || q.y > y1) continue;
            if (point_in_triangle(a, b, c, q) && area(nodes[q.prev], q, nodes[q.next]) >= 0) return false;
        }
        return true;
    }

    bool clip(int ear, std::vector<std::array<u32, 3>>& out) {
        int stop = ear;
        while (nodes[ear].prev != nodes[ear].next) {
            const int prev = nodes[ear].prev, next = nodes[ear].next;
            if (is_ear(ear)) {
                out.push_back({nodes[prev].vertex, nodes[ear].vertex, nodes[next].vertex});
                remove(ear);
                ear = nodes[next].next;
                stop = ear;
                continue;
            }
            ear = next;
            if (ear == stop) return false;
        }
        return true;
    }
};

class Merger {
public:
    Merger(std::span<const Vec3> positions, std::span<const std::array<u32, 3>> input, std::span<const u64> keys,
           const CoplanarMergeOptions& options)
        : positions_(positions), keys_(keys), options_(options) {
        const std::vector<u32> canon = weld(positions, input);
        tris_.reserve(input.size());
        for (const auto& t : input) tris_.push_back({canon[t[0]], canon[t[1]], canon[t[2]]});
        normal_.resize(tris_.size());
        offset_.resize(tris_.size());
        for (std::size_t t = 0; t < tris_.size(); ++t) {
            const D3     a = point(tris_[t][0]);
            const D3     n = cross(point(tris_[t][1]) - a, point(tris_[t][2]) - a);
            const double len = length(n);
            normal_[t] = len > 0.0 ? D3{n.x / len, n.y / len, n.z / len} : D3{0, 0, 0};
            offset_[t] = dot(normal_[t], a);
        }
    }

    MergedTriangles run() {
        grow_regions();
        analyse_regions();
        std::vector<std::vector<std::array<u32, 3>>> rebuilt(regions_.size());
        for (bool changed = true; changed;) {
            changed = false;
            pin_vertices();
            for (std::size_t r = 0; r < regions_.size(); ++r) {
                if (regions_[r].kept) continue;
                rebuilt[r].clear();
                if (!triangulate(regions_[r], rebuilt[r])) {
                    regions_[r].kept = true;   // its vertices are pinned now; neighbours must keep them too
                    changed = true;
                }
            }
        }
        MergedTriangles out;
        for (std::size_t r = 0; r < regions_.size(); ++r) {
            const Region& region = regions_[r];
            const u64     key = key_of(members_[region.first]);
            if (region.kept) {
                for (u32 i = 0; i < region.count; ++i) out.triangles.push_back(tris_[members_[region.first + i]]);
            } else {
                out.triangles.insert(out.triangles.end(), rebuilt[r].begin(), rebuilt[r].end());
            }
            out.keys.resize(out.triangles.size(), key);
        }
        return out;
    }

private:
    struct Region {
        u32                            first{}, count{};
        bool                           kept{};
        std::vector<std::vector<u32>> loops;
    };

    D3  point(u32 v) const { return d3(positions_[v]); }
    u64 key_of(u32 t) const { return keys_.empty() ? 0 : keys_[t]; }

    bool joins(u32 seed, u32 t) const {
        if (key_of(t) != key_of(seed) || dot(normal_[seed], normal_[t]) < options_.normal_cos) return false;
        for (u32 v : tris_[t]) {
            if (std::abs(dot(normal_[seed], point(v)) - offset_[seed]) > options_.plane_distance) return false;
        }
        return true;
    }

    // Each region is measured against its first triangle's plane, so a gentle curve never chains into one region.
    void grow_regions() {
        const u32 n = static_cast<u32>(tris_.size());
        std::vector<std::pair<u64, u32>> edges;
        edges.reserve(std::size_t{n} * 3);
        for (u32 t = 0; t < n; ++t) {
            for (int k = 0; k < 3; ++k) edges.emplace_back(edge_key(tris_[t][k], tris_[t][(k + 1) % 3]), t);
        }
        std::sort(edges.begin(), edges.end());

        std::vector<u32> region_of(n, kNone);
        std::vector<u32> order;
        order.reserve(n);
        std::vector<u32> sizes;
        for (u32 seed = 0; seed < n; ++seed) {
            if (region_of[seed] != kNone) continue;
            const u32         r = static_cast<u32>(sizes.size());
            const std::size_t start = order.size();
            region_of[seed] = r;
            order.push_back(seed);
            for (std::size_t q = start; q < order.size(); ++q) {
                const auto& t = tris_[order[q]];
                for (int k = 0; k < 3; ++k) {
                    const u64 twin = edge_key(t[(k + 1) % 3], t[k]);
                    auto      it = std::lower_bound(edges.begin(), edges.end(), std::pair<u64, u32>{twin, 0});
                    for (; it != edges.end() && it->first == twin; ++it) {
                        if (region_of[it->second] == kNone && joins(seed, it->second)) {
                            region_of[it->second] = r;
                            order.push_back(it->second);
                        }
                    }
                }
            }
            sizes.push_back(static_cast<u32>(order.size() - start));
        }
        members_ = std::move(order);
        regions_.resize(sizes.size());
        u32 first = 0;
        for (std::size_t r = 0; r < sizes.size(); ++r) {
            regions_[r].first = first;
            regions_[r].count = sizes[r];
            first += sizes[r];
        }
    }

    // Finds each region's outline loops, or keeps the region as it is when the outline is not a set of
    // vertex-disjoint loops or an inner vertex is shared with another region.
    void analyse_regions() {
        std::vector<u32>  last_region(positions_.size(), kNone);
        std::vector<char> shared(positions_.size(), 0);
        for (std::size_t r = 0; r < regions_.size(); ++r) {
            for (u32 i = 0; i < regions_[r].count; ++i) {
                for (u32 v : tris_[members_[regions_[r].first + i]]) {
                    if (last_region[v] == r) continue;
                    if (last_region[v] != kNone) shared[v] = 1;
                    last_region[v] = static_cast<u32>(r);
                }
            }
        }
        std::vector<u32> on_outline(positions_.size(), kNone);
        std::vector<u64> edges;
        std::vector<std::pair<u32, u32>> outline;
        for (std::size_t r = 0; r < regions_.size(); ++r) {
            Region& region = regions_[r];
            region.kept = region.count < 2 || !outline_loops(region, edges, outline);
            if (region.kept) continue;
            for (const auto& loop : region.loops) {
                for (u32 v : loop) on_outline[v] = static_cast<u32>(r);
            }
            for (u32 i = 0; i < region.count && !region.kept; ++i) {
                for (u32 v : tris_[members_[region.first + i]]) {
                    if (on_outline[v] != r && shared[v]) region.kept = true;
                }
            }
        }
    }

    bool outline_loops(Region& region, std::vector<u64>& edges, std::vector<std::pair<u32, u32>>& outline) const {
        edges.clear();
        for (u32 i = 0; i < region.count; ++i) {
            const auto& t = tris_[members_[region.first + i]];
            if (t[0] == t[1] || t[1] == t[2] || t[2] == t[0]) return false;
            for (int k = 0; k < 3; ++k) edges.push_back(edge_key(t[k], t[(k + 1) % 3]));
        }
        std::sort(edges.begin(), edges.end());
        if (std::adjacent_find(edges.begin(), edges.end()) != edges.end()) return false;
        outline.clear();
        for (u64 e : edges) {
            const u32 from = static_cast<u32>(e >> 32), to = static_cast<u32>(e);
            if (!std::binary_search(edges.begin(), edges.end(), edge_key(to, from))) outline.emplace_back(from, to);
        }
        // `edges` is sorted by its high word, so `outline` is sorted by start vertex.
        for (std::size_t k = 1; k < outline.size(); ++k) {
            if (outline[k].first == outline[k - 1].first) return false;
        }
        std::vector<char> walked(outline.size(), 0);
        for (std::size_t start = 0; start < outline.size(); ++start) {
            if (walked[start]) continue;
            std::vector<u32>& loop = region.loops.emplace_back();
            std::size_t       at = start;
            do {
                if (walked[at]) return false;
                walked[at] = 1;
                loop.push_back(outline[at].first);
                const u32 to = outline[at].second;
                auto      it = std::lower_bound(outline.begin(), outline.end(), std::pair<u32, u32>{to, 0});
                if (it == outline.end() || it->first != to) return false;
                at = static_cast<std::size_t>(it - outline.begin());
            } while (at != start);
        }
        return true;
    }

    void pin_vertices() {
        pinned_.assign(positions_.size(), 0);
        for (const Region& region : regions_) {
            if (region.kept) {
                for (u32 i = 0; i < region.count; ++i) {
                    for (u32 v : tris_[members_[region.first + i]]) pinned_[v] = 1;
                }
                continue;
            }
            for (const auto& loop : region.loops) {
                const std::size_t n = loop.size();
                for (std::size_t k = 0; k < n; ++k) {
                    if (!straight(point(loop[(k + n - 1) % n]), point(loop[k]), point(loop[(k + 1) % n]))) pinned_[loop[k]] = 1;
                }
            }
        }
    }

    bool triangulate(const Region& region, std::vector<std::array<u32, 3>>& out) const {
        const D3     n = normal_[members_[region.first]];
        const D3     axis = std::abs(n.x) < 0.6 ? D3{1, 0, 0} : std::abs(n.y) < 0.6 ? D3{0, 1, 0} : D3{0, 0, 1};
        const D3     u0 = cross(axis, n);
        const double ul = length(u0);
        const D3     u{u0.x / ul, u0.y / ul, u0.z / ul};
        const D3     v = cross(n, u);   // u x v = n: counter-clockwise in (u, v) faces along n
        auto         flat = [&](u32 vertex) {
            const D3 p = point(vertex);
            return std::array<double, 2>{dot(p, u), dot(p, v)};
        };
        auto twice_area = [](const std::array<double, 2>& a, const std::array<double, 2>& b, const std::array<double, 2>& c) {
            return (b[0] - a[0]) * (c[1] - a[1]) - (b[1] - a[1]) * (c[0] - a[0]);
        };

        double input_area = 0.0;
        for (u32 i = 0; i < region.count; ++i) {
            const auto& t = tris_[members_[region.first + i]];
            input_area += twice_area(flat(t[0]), flat(t[1]), flat(t[2]));
        }

        Polygon                 polygon;
        int                     outer = -1;
        std::vector<int>        holes;
        std::size_t             corners = 0;
        std::vector<u32>        kept;
        std::vector<std::array<double, 2>> uv;
        for (const auto& loop : region.loops) {
            kept.clear();
            for (u32 vertex : loop) {
                if (pinned_[vertex]) kept.push_back(vertex);
            }
            if (kept.size() < 3) return false;
            uv.clear();
            double signed_area = 0.0;
            for (u32 vertex : kept) uv.push_back(flat(vertex));
            for (std::size_t k = 0; k < uv.size(); ++k) {
                const auto& a = uv[k];
                const auto& b = uv[(k + 1) % uv.size()];
                signed_area += a[0] * b[1] - b[0] * a[1];
            }
            const int ring = polygon.ring(kept, uv);
            corners += kept.size();
            if (signed_area > 0.0) {
                if (outer >= 0) return false;
                outer = ring;
            } else {
                holes.push_back(polygon.leftmost(ring));
            }
        }
        if (outer < 0) return false;
        std::sort(holes.begin(), holes.end(), [&](int a, int b) { return polygon.nodes[a].x < polygon.nodes[b].x; });
        for (int hole : holes) {
            const int bridge = polygon.hole_bridge(hole, outer);
            if (bridge < 0) return false;
            polygon.split(bridge, hole);
        }
        if (!polygon.clip(outer, out)) return false;
        if (out.size() != corners + 2 * holes.size() - 2) return false;

        double output_area = 0.0;
        for (const auto& t : out) output_area += twice_area(flat(t[0]), flat(t[1]), flat(t[2]));
        return std::abs(output_area - input_area) <= kAreaTolerance * input_area;
    }

    std::span<const Vec3>           positions_;
    std::span<const u64>            keys_;
    CoplanarMergeOptions            options_;
    std::vector<std::array<u32, 3>> tris_;
    std::vector<D3>                 normal_;
    std::vector<double>             offset_;
    std::vector<u32>                members_;   // triangle indices, grouped by region
    std::vector<Region>             regions_;
    std::vector<char>               pinned_;
};

}  // namespace

MergedTriangles merge_coplanar(std::span<const Vec3> positions, std::span<const std::array<u32, 3>> triangles,
                               std::span<const u64> keys, const CoplanarMergeOptions& options) {
    return Merger(positions, triangles, keys, options).run();
}

}  // namespace echo::codecs
