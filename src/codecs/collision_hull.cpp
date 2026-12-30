#include <echo/codecs/collision_hull.hpp>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <numbers>
#include <limits>
#include <queue>
#include <unordered_map>
#include <utility>

namespace echo::codecs {
namespace {

struct D3 {
    double x{}, y{}, z{};
};

D3     to_d3(const Vec3& v) { return {v.x, v.y, v.z}; }
D3     sub(const D3& a, const D3& b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
D3     cross(const D3& a, const D3& b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
double dot(const D3& a, const D3& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
double length(const D3& a) { return std::sqrt(dot(a, a)); }

constexpr u32 kNone = std::numeric_limits<u32>::max();

u64 edge_key(u32 from, u32 to) { return (static_cast<u64>(from) << 32) | to; }

bool has_area(const D3& a, const D3& b, const D3& c) {
    const D3 n = cross(sub(b, a), sub(c, a));
    return dot(n, n) > 1e-12;   // the threshold the exact path uses: about half a square millimetre
}

// The triangles' vertices renumbered densely, in first-use order.
CollisionMesh compacted(std::span<const D3> positions, std::span<const std::array<u32, 3>> triangles) {
    CollisionMesh out;
    std::vector<u32> renumber(positions.size(), kNone);
    out.triangles.reserve(triangles.size());
    for (const std::array<u32, 3>& t : triangles) {
        std::array<u32, 3>& placed = out.triangles.emplace_back();
        for (int k = 0; k < 3; ++k) {
            if (renumber[t[k]] == kNone) {
                renumber[t[k]] = static_cast<u32>(out.positions.size());
                const D3& p = positions[t[k]];
                out.positions.push_back({static_cast<f32>(p.x), static_cast<f32>(p.y), static_cast<f32>(p.z)});
            }
            placed[k] = renumber[t[k]];
        }
    }
    return out;
}

struct Face {
    std::array<u32, 3> v{};
    D3                 normal{};
    double             offset{};
    std::vector<u32>   outside;   // points above this face and no earlier one
    u32                farthest{kNone};
    double             farthest_distance{};
    u32                visited{kNone};   // the step that last tested it against an eye
    bool               visible{};
    bool               alive{true};

    double distance(const D3& p) const { return dot(normal, p) - offset; }
};

class Quickhull {
public:
    Quickhull(std::vector<D3> points, double eps) : pts_(std::move(points)), eps_(eps) {}

    bool build(u32 max_vertices) {
        if (pts_.size() < 4 || !simplex()) return false;
        u32 vertices = 4;
        for (u32 step = 0; !queue_.empty() && vertices < max_vertices; ++step) {
            const u32 f = queue_.top().second;
            queue_.pop();
            if (!faces_[f].alive) continue;
            if (!expand(f, step)) return false;
            ++vertices;
        }
        return true;
    }

    std::vector<std::array<u32, 3>> triangles() const {
        std::vector<std::array<u32, 3>> out;
        for (const Face& f : faces_) {
            if (f.alive) out.push_back(f.v);
        }
        return out;
    }

    const std::vector<D3>& points() const { return pts_; }

private:
    bool simplex() {
        std::array<u32, 6> extreme{};
        for (u32 i = 0; i < pts_.size(); ++i) {
            const D3& p = pts_[i];
            if (p.x < pts_[extreme[0]].x) extreme[0] = i;
            if (p.x > pts_[extreme[1]].x) extreme[1] = i;
            if (p.y < pts_[extreme[2]].y) extreme[2] = i;
            if (p.y > pts_[extreme[3]].y) extreme[3] = i;
            if (p.z < pts_[extreme[4]].z) extreme[4] = i;
            if (p.z > pts_[extreme[5]].z) extreme[5] = i;
        }
        u32 a = extreme[0], b = extreme[1];
        double widest = -1.0;
        for (u32 i = 0; i < 6; ++i) {
            for (u32 j = i + 1; j < 6; ++j) {
                const D3 d = sub(pts_[extreme[i]], pts_[extreme[j]]);
                if (dot(d, d) > widest) {
                    widest = dot(d, d);
                    a = extreme[i];
                    b = extreme[j];
                }
            }
        }
        if (std::sqrt(widest) <= eps_) return false;

        const D3 ab = sub(pts_[b], pts_[a]);
        const double ab_length = length(ab);
        u32 c = kNone;
        double off_line = eps_;
        for (u32 i = 0; i < pts_.size(); ++i) {
            const double d = length(cross(sub(pts_[i], pts_[a]), ab)) / ab_length;
            if (d > off_line) {
                off_line = d;
                c = i;
            }
        }
        if (c == kNone) return false;

        D3 n = cross(ab, sub(pts_[c], pts_[a]));
        const double n_length = length(n);
        n = {n.x / n_length, n.y / n_length, n.z / n_length};
        u32 d = kNone;
        double off_plane = eps_;
        for (u32 i = 0; i < pts_.size(); ++i) {
            const double h = std::abs(dot(n, sub(pts_[i], pts_[a])));
            if (h > off_plane) {
                off_plane = h;
                d = i;
            }
        }
        if (d == kNone) return false;
        if (dot(n, sub(pts_[d], pts_[a])) > 0.0) std::swap(b, c);   // d below the base, so every face points out

        const std::array<std::array<u32, 3>, 4> tetra{{{a, b, c}, {b, a, d}, {c, b, d}, {a, c, d}}};
        for (const auto& t : tetra) {
            if (!add_face(t[0], t[1], t[2], {})) return false;
        }
        std::vector<u32> rest;
        rest.reserve(pts_.size());
        for (u32 i = 0; i < pts_.size(); ++i) {
            if (i != a && i != b && i != c && i != d) rest.push_back(i);
        }
        distribute(rest, 0);
        return true;
    }

    // A face wound v0 v1 v2. `fallback` is the normal it takes when its corners are too close to a line to give one.
    bool add_face(u32 v0, u32 v1, u32 v2, const D3& fallback) {
        const u32 id = static_cast<u32>(faces_.size());
        const std::array<u32, 3> v{v0, v1, v2};
        for (int k = 0; k < 3; ++k) {
            // An edge already held in this direction means the new faces fold over the old: rounding broke the hull.
            if (!edge_face_.emplace(edge_key(v[k], v[(k + 1) % 3]), id).second) return false;
        }
        Face& face = faces_.emplace_back();
        face.v = v;
        const D3 e1 = sub(pts_[v1], pts_[v0]);
        const D3 e2 = sub(pts_[v2], pts_[v0]);
        const D3 n = cross(e1, e2);
        const double n_length = length(n);
        face.normal = n_length > 1e-9 * (dot(e1, e1) + dot(e2, e2)) ? D3{n.x / n_length, n.y / n_length, n.z / n_length}
                                                                    : fallback;
        face.offset = dot(face.normal, pts_[v0]);
        return true;
    }

    // Hands each point to the first face from `first_face` on that it lies above; points above none are inside.
    void distribute(std::span<const u32> candidates, std::size_t first_face) {
        for (u32 p : candidates) {
            for (std::size_t f = first_face; f < faces_.size(); ++f) {
                Face& face = faces_[f];
                const double h = face.distance(pts_[p]);
                if (h <= eps_) continue;
                face.outside.push_back(p);
                if (h > face.farthest_distance) {
                    face.farthest_distance = h;
                    face.farthest = p;
                }
                break;
            }
        }
        for (std::size_t f = first_face; f < faces_.size(); ++f) {
            if (!faces_[f].outside.empty()) queue_.emplace(faces_[f].farthest_distance, static_cast<u32>(f));
        }
    }

    struct HorizonEdge {
        u32 from, to, visible_face;
    };

    // Adds face `seed`'s farthest point to the hull: removes every face it sees and fans new faces from the horizon.
    bool expand(u32 seed, u32 step) {
        const u32 eye = faces_[seed].farthest;
        const D3 at = pts_[eye];
        visible_.assign(1, seed);
        horizon_.clear();
        faces_[seed].visited = step;
        faces_[seed].visible = true;
        for (std::size_t i = 0; i < visible_.size(); ++i) {
            const u32 f = visible_[i];
            for (int k = 0; k < 3; ++k) {
                const u32 from = faces_[f].v[k], to = faces_[f].v[(k + 1) % 3];
                const auto across = edge_face_.find(edge_key(to, from));
                if (across == edge_face_.end()) return false;
                Face& neighbour = faces_[across->second];
                if (neighbour.visited != step) {
                    neighbour.visited = step;
                    neighbour.visible = neighbour.distance(at) > eps_;
                    if (neighbour.visible) visible_.push_back(across->second);
                }
                if (!neighbour.visible) horizon_.push_back({from, to, f});
            }
        }
        if (horizon_.size() < 3) return false;

        orphans_.clear();
        for (u32 f : visible_) {
            Face& face = faces_[f];
            for (u32 p : face.outside) {
                if (p != eye) orphans_.push_back(p);
            }
            face.outside = {};
            face.alive = false;
            for (int k = 0; k < 3; ++k) edge_face_.erase(edge_key(face.v[k], face.v[(k + 1) % 3]));
        }
        const std::size_t first_new = faces_.size();
        for (const HorizonEdge& e : horizon_) {
            const D3 fallback = faces_[e.visible_face].normal;
            if (!add_face(e.from, e.to, eye, fallback)) return false;
        }
        distribute(orphans_, first_new);
        return true;
    }

    std::vector<D3>                        pts_;
    double                                 eps_;
    std::vector<Face>                      faces_;
    std::unordered_map<u64, u32>           edge_face_;   // directed edge -> the live face holding it
    std::priority_queue<std::pair<double, u32>> queue_;  // farthest outside point first, so a capped hull keeps the big shape
    std::vector<u32>                       visible_;
    std::vector<HorizonEdge>               horizon_;
    std::vector<u32>                       orphans_;
};

std::atomic<bool> g_open_capsule{false};

struct Bounds {
    D3 lo, hi;
};

Bounds bounds_of(std::span<const Vec3> points) {
    Bounds b{to_d3(points[0]), to_d3(points[0])};
    for (const Vec3& p : points) {
        b.lo = {std::min(b.lo.x, double{p.x}), std::min(b.lo.y, double{p.y}), std::min(b.lo.z, double{p.z})};
        b.hi = {std::max(b.hi.x, double{p.x}), std::max(b.hi.y, double{p.y}), std::max(b.hi.z, double{p.z})};
    }
    return b;
}

Vec3 to_vec3(const D3& d) { return {static_cast<f32>(d.x), static_cast<f32>(d.y), static_cast<f32>(d.z)}; }
D3   add(const D3& a, const D3& b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
D3   scaled(const D3& a, double s) { return {a.x * s, a.y * s, a.z * s}; }

struct Ring {
    double axial, radius;   // radius 0: a pole, one vertex
};

constexpr u32 kLatheSegments = 16;
constexpr u32 kCapRings = 4;

// A closed surface of revolution about `axis` through `centre`, from the first ring (a pole) to the last (a pole),
// wound outwards: frame (u, v, axis) is right-handed and the rings run from +axis to -axis.
CollisionMesh lathe(const D3& centre, const D3& axis, const D3& u, const D3& v, std::span<const Ring> rings) {
    CollisionMesh out;
    std::vector<u32> first;   // each ring's first vertex
    for (const Ring& ring : rings) {
        first.push_back(static_cast<u32>(out.positions.size()));
        const D3 at = add(centre, scaled(axis, ring.axial));
        const u32 count = ring.radius > 0.0 ? kLatheSegments : 1;
        for (u32 k = 0; k < count; ++k) {
            const double angle = 2.0 * std::numbers::pi * k / kLatheSegments;
            const D3 radial = add(scaled(u, std::cos(angle)), scaled(v, std::sin(angle)));
            out.positions.push_back(to_vec3(add(at, scaled(radial, ring.radius))));
        }
    }
    for (std::size_t r = 0; r + 1 < rings.size(); ++r) {
        const bool upper_pole = rings[r].radius <= 0.0, lower_pole = rings[r + 1].radius <= 0.0;
        for (u32 k = 0; k < kLatheSegments; ++k) {
            const u32 k1 = (k + 1) % kLatheSegments;
            const u32 uk = first[r] + (upper_pole ? 0 : k), uk1 = first[r] + (upper_pole ? 0 : k1);
            const u32 lk = first[r + 1] + (lower_pole ? 0 : k), lk1 = first[r + 1] + (lower_pole ? 0 : k1);
            if (!upper_pole) out.triangles.push_back({uk, lk, uk1});
            if (!lower_pole) out.triangles.push_back({uk1, lk, lk1});
        }
    }
    return out;
}

// The rings of a capsule whose cylinder runs from -half to +half along the axis (a sphere when half is 0).
std::vector<Ring> capsule_rings(double radius, double half, bool caps) {
    std::vector<Ring> rings;
    const double step = std::numbers::pi / 2.0 / kCapRings;
    if (caps) rings.push_back({half + radius, 0.0});
    for (u32 i = caps ? 1 : kCapRings; i <= kCapRings; ++i) {
        rings.push_back({half + radius * std::cos(i * step), radius * std::sin(i * step)});
    }
    for (u32 i = half > 0.0 ? 0 : 1; i < (caps ? kCapRings : 1); ++i) {
        const double angle = std::numbers::pi / 2.0 + i * step;
        rings.push_back({-half + radius * std::cos(angle), radius * std::sin(angle)});
    }
    if (caps) rings.push_back({-half - radius, 0.0});
    return rings;
}

}  // namespace

void detail::set_open_capsule_mutant(bool on) noexcept { g_open_capsule.store(on); }

CollisionMesh collision_box(std::span<const Vec3> points) {
    if (points.empty()) return {};
    const Bounds b = bounds_of(points);
    if (b.hi.x - b.lo.x <= 0.0 || b.hi.y - b.lo.y <= 0.0 || b.hi.z - b.lo.z <= 0.0) return {};
    CollisionMesh out;
    for (u32 corner = 0; corner < 8; ++corner) {
        out.positions.push_back(to_vec3({(corner & 1) ? b.hi.x : b.lo.x, (corner & 2) ? b.hi.y : b.lo.y,
                                         (corner & 4) ? b.hi.z : b.lo.z}));
    }
    // Corner bit 0 is +x, bit 1 +y, bit 2 +z; each face's corners run anticlockwise seen from outside.
    constexpr std::array<std::array<u32, 4>, 6> kFaces{{{0, 4, 6, 2}, {1, 3, 7, 5}, {0, 1, 5, 4},
                                                       {2, 6, 7, 3}, {0, 2, 3, 1}, {4, 5, 7, 6}}};
    for (const std::array<u32, 4>& f : kFaces) {
        out.triangles.push_back({f[0], f[1], f[2]});
        out.triangles.push_back({f[0], f[2], f[3]});
    }
    return out;
}

CollisionMesh collision_sphere(std::span<const Vec3> points) {
    if (points.empty()) return {};
    const Bounds b = bounds_of(points);
    const D3 centre = scaled(add(b.lo, b.hi), 0.5);
    double radius = 0.0;
    for (const Vec3& p : points) radius = std::max(radius, length(sub(to_d3(p), centre)));
    if (radius <= 0.0) return {};
    const std::vector<Ring> rings = capsule_rings(radius, 0.0, true);
    return lathe(centre, {0, 0, 1}, {1, 0, 0}, {0, 1, 0}, rings);
}

CollisionMesh collision_capsule(std::span<const Vec3> points) {
    if (points.empty()) return {};
    const Bounds b = bounds_of(points);
    const D3 centre = scaled(add(b.lo, b.hi), 0.5);
    const D3 size = sub(b.hi, b.lo);
    // The frame (u, v, axis) is right-handed for each choice of axis.
    D3 axis{0, 0, 1}, u{1, 0, 0}, v{0, 1, 0};
    if (size.x >= size.y && size.x >= size.z) {
        axis = {1, 0, 0}, u = {0, 1, 0}, v = {0, 0, 1};
    } else if (size.y >= size.z) {
        axis = {0, 1, 0}, u = {0, 0, 1}, v = {1, 0, 0};
    }
    double radius = 0.0;
    for (const Vec3& p : points) {
        const D3 d = sub(to_d3(p), centre);
        radius = std::max(radius, length(sub(d, scaled(axis, dot(d, axis)))));
    }
    if (radius <= 0.0) return {};
    // A point at axial t and distance d from the axis is inside when (|t| - half)^2 + d^2 <= radius^2.
    double half = 0.0;
    for (const Vec3& p : points) {
        const D3 d = sub(to_d3(p), centre);
        const double t = std::abs(dot(d, axis));
        const double off = length(sub(d, scaled(axis, dot(d, axis))));
        half = std::max(half, t - std::sqrt(std::max(0.0, radius * radius - off * off)));
    }
    const std::vector<Ring> rings = capsule_rings(radius, half, !g_open_capsule.load());
    return lathe(centre, axis, u, v, rings);
}

CollisionMesh shaped_collision(CollisionShape shape, std::span<const Vec3> positions,
                               std::span<const std::array<u32, 3>> triangles) {
    CollisionMesh out;
    switch (shape) {
        case CollisionShape::Exact: return {};
        case CollisionShape::ConvexHull: return convex_hull(positions, triangles);
        case CollisionShape::Simplified: return simplify_by_clustering(positions, triangles);
        case CollisionShape::Box: out = collision_box(positions); break;
        case CollisionShape::Sphere: out = collision_sphere(positions); break;
        case CollisionShape::Capsule: out = collision_capsule(positions); break;
    }
    // Built outward, as convex_hull and simplify_by_clustering return theirs. The source's signed volume never sets
    // it: for an open mesh that sign depends on where the pivot is.
    return out;
}

std::optional<CollisionShape> collision_shape_from_word(std::string_view word) {
    if (word == "exact") return CollisionShape::Exact;
    if (word == "convex") return CollisionShape::ConvexHull;
    if (word == "simplified") return CollisionShape::Simplified;
    if (word == "box") return CollisionShape::Box;
    if (word == "sphere") return CollisionShape::Sphere;
    if (word == "capsule") return CollisionShape::Capsule;
    return std::nullopt;
}

bool collision_mesh_closed(const CollisionMesh& mesh) {
    if (mesh.triangles.empty()) return false;
    std::unordered_map<u64, u32> uses;
    uses.reserve(mesh.triangles.size() * 3);
    for (const std::array<u32, 3>& t : mesh.triangles) {
        for (int k = 0; k < 3; ++k) {
            const u32 a = t[k], b = t[(k + 1) % 3];
            ++uses[edge_key(std::min(a, b), std::max(a, b))];
        }
    }
    return std::ranges::all_of(uses, [](const auto& entry) { return entry.second == 2; });
}

CollisionMesh convex_hull(std::span<const Vec3> points, std::span<const std::array<u32, 3>> reference, u32 max_vertices) {
    if (points.size() < 4 || max_vertices < 4) return {};
    std::vector<D3> pts;
    pts.reserve(points.size());
    D3 lo{std::numeric_limits<double>::max(), std::numeric_limits<double>::max(), std::numeric_limits<double>::max()};
    D3 hi{-lo.x, -lo.y, -lo.z};
    double farthest_coordinate = 0.0;
    for (const Vec3& v : points) {
        const D3 p = to_d3(v);
        if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z)) return {};
        pts.push_back(p);
        lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)};
        hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
        farthest_coordinate = std::max({farthest_coordinate, std::abs(p.x), std::abs(p.y), std::abs(p.z)});
    }
    // Wide enough to swallow float noise in a flat face exported from a modeller, and a hundredth of a millimetre
    // per metre of model.
    const double eps = std::max({length(sub(hi, lo)) * 1e-5, farthest_coordinate * 1e-6, 1e-9});

    Quickhull hull(std::move(pts), eps);
    if (!hull.build(max_vertices)) return {};
    std::vector<std::array<u32, 3>> faces = hull.triangles();
    const std::vector<D3>& at = hull.points();

    // The hull winds outward (positive volume). Follow the model's own convention, read from the signed volume
    // its triangles enclose about the box centre.
    const D3 centre{(lo.x + hi.x) / 2, (lo.y + hi.y) / 2, (lo.z + hi.z) / 2};
    double volume = 0.0;
    for (const std::array<u32, 3>& t : reference) {
        if (t[0] >= at.size() || t[1] >= at.size() || t[2] >= at.size()) continue;
        volume += dot(sub(at[t[0]], centre), cross(sub(at[t[1]], centre), sub(at[t[2]], centre)));
    }
    if (volume < 0.0) {
        for (std::array<u32, 3>& t : faces) std::swap(t[1], t[2]);
    }
    return compacted(at, faces);
}

CollisionMesh simplify_by_clustering(std::span<const Vec3> positions, std::span<const std::array<u32, 3>> triangles) {
    D3 lo{std::numeric_limits<double>::max(), std::numeric_limits<double>::max(), std::numeric_limits<double>::max()};
    D3 hi{-lo.x, -lo.y, -lo.z};
    for (const std::array<u32, 3>& t : triangles) {
        for (u32 i : t) {
            if (i >= positions.size()) return {};
            const D3 p = to_d3(positions[i]);
            lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)};
            hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
        }
    }
    if (triangles.empty()) return {};
    const double longest = std::max({hi.x - lo.x, hi.y - lo.y, hi.z - lo.z});
    const double cell = std::clamp(longest / kSimplifyCellsPerAxis, static_cast<double>(kSimplifyMinCell),
                                   static_cast<double>(kSimplifyMaxCell));
    constexpr u64 kAxisCells = (1ull << 21) - 1;
    const auto axis_cell = [&](double v, double from) {
        return static_cast<u64>(std::clamp((v - from) / cell, 0.0, static_cast<double>(kAxisCells)));
    };

    std::unordered_map<u64, u32> cluster_of_cell;
    std::vector<u32> cluster_of(positions.size(), kNone);
    std::vector<D3>  sums;
    std::vector<u32> counts;
    std::vector<std::array<u32, 3>> kept;
    kept.reserve(triangles.size());
    for (const std::array<u32, 3>& t : triangles) {
        std::array<u32, 3> c{};
        for (int k = 0; k < 3; ++k) {
            u32& cluster = cluster_of[t[k]];
            if (cluster == kNone) {
                const D3 p = to_d3(positions[t[k]]);
                const u64 key = axis_cell(p.x, lo.x) | axis_cell(p.y, lo.y) << 21 | axis_cell(p.z, lo.z) << 42;
                const auto [it, added] = cluster_of_cell.emplace(key, static_cast<u32>(sums.size()));
                if (added) {
                    sums.emplace_back();
                    counts.push_back(0);
                }
                cluster = it->second;
                D3& sum = sums[cluster];
                sum = {sum.x + p.x, sum.y + p.y, sum.z + p.z};
                ++counts[cluster];
            }
            c[k] = cluster;
        }
        if (c[0] == c[1] || c[1] == c[2] || c[2] == c[0]) continue;
        std::rotate(c.begin(), std::min_element(c.begin(), c.end()), c.end());   // one spelling per face, winding kept
        kept.push_back(c);
    }
    std::sort(kept.begin(), kept.end());
    kept.erase(std::unique(kept.begin(), kept.end()), kept.end());

    std::vector<D3> means(sums.size());
    for (std::size_t i = 0; i < sums.size(); ++i) {
        const double n = counts[i];
        means[i] = {sums[i].x / n, sums[i].y / n, sums[i].z / n};
    }
    std::erase_if(kept, [&](const std::array<u32, 3>& t) { return !has_area(means[t[0]], means[t[1]], means[t[2]]); });
    if (kept.empty()) return {};
    return compacted(means, kept);
}

}  // namespace echo::codecs
