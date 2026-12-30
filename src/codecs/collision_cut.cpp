#include <echo/codecs/collision_cut.hpp>

#include <algorithm>
#include <cmath>
#include <iterator>
#include <unordered_map>

namespace echo::codecs {
namespace {

struct D3 {
    double x, y, z;
};
D3 d3(Vec3 v) { return {v.x, v.y, v.z}; }
Vec3 f3(D3 v) { return {static_cast<f32>(v.x), static_cast<f32>(v.y), static_cast<f32>(v.z)}; }
D3 operator-(D3 a, D3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
D3 operator+(D3 a, D3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
D3 operator*(D3 a, double s) { return {a.x * s, a.y * s, a.z * s}; }
double dot(D3 a, D3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
D3 cross(D3 a, D3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
double length(D3 a) { return std::sqrt(dot(a, a)); }

CollisionCutFault g_fault = CollisionCutFault::None;

constexpr double kOnPlane = 1e-5;       // metres: a vertex this close to a clip plane lies on it
constexpr double kNoArea = 1e-6;        // square metres: a cut taking less leaves the triangle whole
constexpr double kSliverArea = 1e-8;

std::optional<D3> unit_normal(const std::array<D3, 3>& t) {
    const D3 n = cross(t[1] - t[0], t[2] - t[0]);
    const double len = length(n);
    if (len < 1e-12) return std::nullopt;
    return n * (1.0 / len);
}

double polygon_area(const std::vector<D3>& p) {
    D3 sum{0, 0, 0};
    for (std::size_t i = 1; i + 1 < p.size(); ++i) sum = sum + cross(p[i] - p[0], p[i + 1] - p[0]);
    return 0.5 * length(sum);
}

// The part of convex `poly` where dot(n, x) <= d, in the same vertex order.
std::vector<D3> clip(const std::vector<D3>& poly, D3 n, double d) {
    std::vector<D3> out;
    for (std::size_t i = 0; i < poly.size(); ++i) {
        const D3 a = poly[i], b = poly[(i + 1) % poly.size()];
        double sa = dot(n, a) - d, sb = dot(n, b) - d;
        if (std::fabs(sa) < kOnPlane) sa = 0;
        if (std::fabs(sb) < kOnPlane) sb = 0;
        if (sa <= 0) out.push_back(a);
        if ((sa < 0 && sb > 0) || (sa > 0 && sb < 0)) out.push_back(a + (b - a) * (sa / (sa - sb)));
    }
    return out.size() >= 3 ? out : std::vector<D3>{};
}

struct Plane {
    D3     n;
    double d;   // inside: dot(n, x) <= d
};

struct Prism {
    D3                   normal;
    std::array<Plane, 5> planes;
    D3                   lo, hi;
};

std::optional<Prism> prism_of(const CollisionCut& cut) {
    const std::array<D3, 3> f{d3(cut.face[0]), d3(cut.face[1]), d3(cut.face[2])};
    const std::optional<D3> n = unit_normal(f);
    if (!n) return std::nullopt;
    Prism p;
    p.normal = *n;
    for (int k = 0; k < 3; ++k) {
        const D3 a = f[k], b = f[(k + 1) % 3], opposite = f[(k + 2) % 3];
        D3 m = cross(b - a, *n);
        m = m * (1.0 / length(m));
        if (dot(m, opposite - a) > 0) m = m * -1.0;
        p.planes[k] = {m, dot(m, a)};
    }
    p.planes[3] = {*n, dot(*n, f[0]) + cut.ahead};
    p.planes[4] = {*n * -1.0, -dot(*n, f[0]) + cut.behind};
    p.lo = p.hi = f[0];
    for (const D3& v : f) {
        for (const double side : {double(cut.ahead), -double(cut.behind)}) {
            const D3 q = v + *n * side;
            p.lo = {std::min(p.lo.x, q.x), std::min(p.lo.y, q.y), std::min(p.lo.z, q.z)};
            p.hi = {std::max(p.hi.x, q.x), std::max(p.hi.y, q.y), std::max(p.hi.z, q.z)};
        }
    }
    return p;
}

double point_triangle_distance(D3 p, const std::array<D3, 3>& t) {
    const std::optional<D3> n = unit_normal(t);
    if (n) {
        const D3 q = p - *n * dot(p - t[0], *n);
        bool inside = true;
        for (int k = 0; k < 3; ++k) inside = inside && dot(cross(t[(k + 1) % 3] - t[k], q - t[k]), *n) >= 0;
        if (inside) return std::fabs(dot(p - t[0], *n));
    }
    double best = 1e300;
    for (int k = 0; k < 3; ++k) {
        const D3 a = t[k], e = t[(k + 1) % 3] - a;
        const double ee = dot(e, e);
        const double s = ee > 0 ? std::clamp(dot(p - a, e) / ee, 0.0, 1.0) : 0.0;
        best = std::min(best, length(p - (a + e * s)));
    }
    return best;
}

}  // namespace

CollisionCut face_cut(const std::array<Vec3, 3>& face, std::span<const Vec3> prop_vertices, f32 depth_override) {
    CollisionCut cut{face, depth_override, depth_override};
    if (depth_override > 0) return cut;
    const std::array<D3, 3> f{d3(face[0]), d3(face[1]), d3(face[2])};
    const std::optional<D3> n = unit_normal(f);
    double lo = 0, hi = 0;
    if (n) {
        for (const Vec3& v : prop_vertices) {
            const D3 p = d3(v);
            if (point_triangle_distance(p, f) > kCutReach) continue;
            const double along = dot(p - f[0], *n);
            lo = std::min(lo, along);
            hi = std::max(hi, along);
        }
    }
    cut.behind = static_cast<f32>(-lo) + kCutDepthMargin;
    cut.ahead = static_cast<f32>(hi) + kCutDepthMargin;
    return cut;
}

namespace {

// Items bucketed by their bounds on a uniform grid; an item spanning too many cells is tested by every query.
class BoxGrid {
public:
    void add(u32 item, D3 lo, D3 hi) {
        count_ = std::max(count_, item + 1);
        const Cell clo = cell_of(lo), chi = cell_of(hi);
        if (cell_count(clo, chi) > kMaxCells) {
            everywhere_.push_back(item);
            return;
        }
        for (i64 x = clo.x; x <= chi.x; ++x)
            for (i64 y = clo.y; y <= chi.y; ++y)
                for (i64 z = clo.z; z <= chi.z; ++z) cells_[{x, y, z}].push_back(item);
    }

    // The items whose bounds may come within `pad` of lo..hi, ascending.
    std::vector<u32> near(D3 lo, D3 hi, double pad) const {
        const Cell clo = cell_of({lo.x - pad, lo.y - pad, lo.z - pad}), chi = cell_of({hi.x + pad, hi.y + pad, hi.z + pad});
        std::vector<u32> out;
        if (cell_count(clo, chi) > kMaxCells) {
            out.resize(count_);
            for (u32 i = 0; i < count_; ++i) out[i] = i;
            return out;
        }
        out = everywhere_;
        for (i64 x = clo.x; x <= chi.x; ++x)
            for (i64 y = clo.y; y <= chi.y; ++y)
                for (i64 z = clo.z; z <= chi.z; ++z) {
                    if (const auto it = cells_.find({x, y, z}); it != cells_.end()) out.insert(out.end(), it->second.begin(), it->second.end());
                }
        std::sort(out.begin(), out.end());
        out.erase(std::unique(out.begin(), out.end()), out.end());
        return out;
    }

private:
    static constexpr double kCellSize = 1.0;
    static constexpr i64    kMaxCells = 4096;

    struct Cell {
        i64 x{}, y{}, z{};
        friend bool operator==(const Cell&, const Cell&) = default;
    };
    struct CellHash {
        std::size_t operator()(const Cell& c) const noexcept {
            return static_cast<std::size_t>((static_cast<u64>(c.x) * 0x9E3779B97F4A7C15ull) ^ (static_cast<u64>(c.y) * 0xC2B2AE3D27D4EB4Full)
                                            ^ (static_cast<u64>(c.z) * 0x165667B19E3779F9ull));
        }
    };
    static Cell cell_of(D3 p) {
        return {static_cast<i64>(std::floor(p.x / kCellSize)), static_cast<i64>(std::floor(p.y / kCellSize)),
                static_cast<i64>(std::floor(p.z / kCellSize))};
    }
    static i64 cell_count(Cell lo, Cell hi) { return (hi.x - lo.x + 1) * (hi.y - lo.y + 1) * (hi.z - lo.z + 1); }

    std::unordered_map<Cell, std::vector<u32>, CellHash> cells_;
    std::vector<u32>                                     everywhere_;
    u32                                                  count_ = 0;
};

D3 lower(const std::array<D3, 3>& t) {
    return {std::min({t[0].x, t[1].x, t[2].x}), std::min({t[0].y, t[1].y, t[2].y}), std::min({t[0].z, t[1].z, t[2].z})};
}
D3 upper(const std::array<D3, 3>& t) {
    return {std::max({t[0].x, t[1].x, t[2].x}), std::max({t[0].y, t[1].y, t[2].y}), std::max({t[0].z, t[1].z, t[2].z})};
}

}  // namespace

struct CutIndex::Impl {
    std::vector<std::optional<Prism>> prisms;
    BoxGrid                           grid;

    explicit Impl(std::span<const CollisionCut> cuts) {
        prisms.reserve(cuts.size());
        for (u32 i = 0; i < cuts.size(); ++i) {
            const std::optional<Prism>& prism = prisms.emplace_back(prism_of(cuts[i]));
            if (prism) grid.add(i, prism->lo, prism->hi);
        }
    }

    // In the cuts' own order, skipping those whose prism bounds stay farther than `pad` off lo..hi: those take
    // nothing, so this gives what testing every cut would.
    std::vector<u32> near(D3 lo, D3 hi, double pad) const {
        std::vector<u32> out = grid.near(lo, hi, pad);
        std::erase_if(out, [&](u32 i) { return !prisms[i]; });
        return out;
    }
};

struct RenderIndex::Impl {
    std::vector<std::array<Vec3, 3>> render;
    BoxGrid                          grid;
};

RenderIndex::RenderIndex(std::span<const std::array<Vec3, 3>> render) : impl_(std::make_unique<Impl>()) {
    impl_->render.assign(render.begin(), render.end());
    for (u32 i = 0; i < render.size(); ++i) {
        const std::array<D3, 3> t{d3(render[i][0]), d3(render[i][1]), d3(render[i][2])};
        impl_->grid.add(i, lower(t), upper(t));
    }
}
RenderIndex::~RenderIndex() = default;

bool RenderIndex::owns(const std::array<Vec3, 3>& tri) const {
    // A render triangle within kOwnTolerance of every corner has bounds within kOwnTolerance of the triangle's.
    const std::array<D3, 3> t{d3(tri[0]), d3(tri[1]), d3(tri[2])};
    std::vector<std::array<Vec3, 3>> near;
    for (const u32 i : impl_->grid.near(lower(t), upper(t), kOwnTolerance)) near.push_back(impl_->render[i]);
    return owned_by_a_prop(tri, near);
}

CutIndex::CutIndex(std::span<const CollisionCut> cuts) : impl_(std::make_unique<Impl>(cuts)) {}
CutIndex::~CutIndex() = default;
bool CutIndex::empty() const { return impl_->prisms.empty(); }

std::optional<std::vector<std::array<Vec3, 3>>> cut_triangle(const std::array<Vec3, 3>& tri, const CutIndex& cuts) {
    const std::array<D3, 3> t{d3(tri[0]), d3(tri[1]), d3(tri[2])};
    const std::optional<D3> n = unit_normal(t);
    if (!n || g_fault == CollisionCutFault::NoCut) return std::nullopt;
    const D3 lo{std::min({t[0].x, t[1].x, t[2].x}), std::min({t[0].y, t[1].y, t[2].y}), std::min({t[0].z, t[1].z, t[2].z})};
    const D3 hi{std::max({t[0].x, t[1].x, t[2].x}), std::max({t[0].y, t[1].y, t[2].y}), std::max({t[0].z, t[1].z, t[2].z})};

    std::vector<std::vector<D3>> pieces{{t[0], t[1], t[2]}};
    bool touched = false;
    for (const u32 i : cuts.impl_->near(lo, hi, 0.0)) {
        const Prism& prism = *cuts.impl_->prisms[i];
        if (g_fault != CollisionCutFault::AnyAngle && std::fabs(dot(prism.normal, *n)) < kCutParallelCos) continue;
        if (hi.x < prism.lo.x || hi.y < prism.lo.y || hi.z < prism.lo.z || lo.x > prism.hi.x || lo.y > prism.hi.y
            || lo.z > prism.hi.z) {
            continue;
        }
        // Convex subtraction: what lies outside each plane in turn is kept; what is inside all five is removed.
        std::vector<std::vector<D3>> next;
        for (std::vector<D3>& piece : pieces) {
            std::vector<std::vector<D3>> outside;
            std::vector<D3> rest = piece;
            for (const Plane& plane : prism.planes) {
                if (std::vector<D3> out = clip(rest, plane.n * -1.0, -plane.d); !out.empty()) outside.push_back(std::move(out));
                rest = clip(rest, plane.n, plane.d);
                if (rest.empty()) break;
            }
            if (rest.empty() || polygon_area(rest) < kNoArea) {
                next.push_back(std::move(piece));   // untouched: whole, not re-assembled from its slices
                continue;
            }
            touched = true;
            next.insert(next.end(), std::make_move_iterator(outside.begin()), std::make_move_iterator(outside.end()));
        }
        pieces = std::move(next);
    }
    if (!touched) return std::nullopt;
    if (g_fault == CollisionCutFault::WholeTriangle) return std::vector<std::array<Vec3, 3>>{};

    std::vector<std::array<Vec3, 3>> out;
    for (const std::vector<D3>& p : pieces) {
        for (std::size_t i = 1; i + 1 < p.size(); ++i) {
            const std::array<D3, 3> f{p[0], p[i], p[i + 1]};
            if (0.5 * length(cross(f[1] - f[0], f[2] - f[0])) < kSliverArea) continue;
            out.push_back({f3(f[0]), f3(f[1]), f3(f[2])});
        }
    }
    return out;
}

std::optional<std::vector<std::array<Vec3, 3>>> cut_triangle(const std::array<Vec3, 3>& tri,
                                                             std::span<const CollisionCut> cuts) {
    return cut_triangle(tri, CutIndex(cuts));
}

bool reaches_cuts(const std::array<Vec3, 3>& tri, const CutIndex& cuts) {
    const std::array<D3, 3> t{d3(tri[0]), d3(tri[1]), d3(tri[2])};
    const D3 lo{std::min({t[0].x, t[1].x, t[2].x}), std::min({t[0].y, t[1].y, t[2].y}), std::min({t[0].z, t[1].z, t[2].z})};
    const D3 hi{std::max({t[0].x, t[1].x, t[2].x}), std::max({t[0].y, t[1].y, t[2].y}), std::max({t[0].z, t[1].z, t[2].z})};
    for (const u32 i : cuts.impl_->near(lo, hi, kOwnTolerance)) {
        const Prism& prism = *cuts.impl_->prisms[i];
        if (hi.x >= prism.lo.x - kOwnTolerance && lo.x <= prism.hi.x + kOwnTolerance && hi.y >= prism.lo.y - kOwnTolerance
            && lo.y <= prism.hi.y + kOwnTolerance && hi.z >= prism.lo.z - kOwnTolerance && lo.z <= prism.hi.z + kOwnTolerance) {
            return true;
        }
    }
    return false;
}

bool reaches_cuts(const std::array<Vec3, 3>& tri, std::span<const CollisionCut> cuts) {
    return reaches_cuts(tri, CutIndex(cuts));
}

bool owned_by_a_prop(const std::array<Vec3, 3>& tri, std::span<const std::array<Vec3, 3>> prop_render) {
    const std::array<D3, 3> t{d3(tri[0]), d3(tri[1]), d3(tri[2])};
    const std::optional<D3> n = unit_normal(t);
    if (!n) return false;
    for (const std::array<Vec3, 3>& r : prop_render) {
        const std::array<D3, 3> render{d3(r[0]), d3(r[1]), d3(r[2])};
        const std::optional<D3> rn = unit_normal(render);
        if (!rn || std::fabs(dot(*rn, *n)) < kCutParallelCos) continue;
        // Distance to a triangle is convex, so corners within reach put the whole triangle within reach.
        const auto within = [&](D3 p) {
            if (g_fault == CollisionCutFault::OwnByPlane) return std::fabs(dot(p - render[0], *rn)) <= kOwnTolerance;
            return point_triangle_distance(p, render) <= kOwnTolerance;
        };
        if (std::all_of(t.begin(), t.end(), within)) return true;
    }
    return false;
}

f32 surface_cover(const std::array<Vec3, 3>& tri, std::span<const std::array<Vec3, 3>> surface, f32 gap) {
    const std::array<D3, 3> t{d3(tri[0]), d3(tri[1]), d3(tri[2])};
    const std::optional<D3> n = unit_normal(t);
    if (!n) return 0.f;
    std::vector<std::array<D3, 3>> parallel;
    for (const std::array<Vec3, 3>& r : surface) {
        const std::array<D3, 3> candidate{d3(r[0]), d3(r[1]), d3(r[2])};
        const std::optional<D3> rn = unit_normal(candidate);
        if (rn && std::fabs(dot(*rn, *n)) >= kCutParallelCos) parallel.push_back(candidate);
    }
    if (parallel.empty()) return 0.f;
    const D3 centre = (t[0] + t[1] + t[2]) * (1.0 / 3.0);
    const std::array<D3, 10> samples{t[0], t[1], t[2], (t[0] + t[1]) * 0.5, (t[1] + t[2]) * 0.5, (t[2] + t[0]) * 0.5, centre,
                                     (centre + t[0]) * 0.5, (centre + t[1]) * 0.5, (centre + t[2]) * 0.5};
    int covered = 0;
    for (const D3& p : samples) {
        covered += std::any_of(parallel.begin(), parallel.end(), [&](const std::array<D3, 3>& r) { return point_triangle_distance(p, r) <= gap; });
    }
    return static_cast<f32>(covered) / static_cast<f32>(samples.size());
}

std::optional<std::vector<std::array<Vec3, 3>>> cut_unowned(const std::array<Vec3, 3>& tri, const RenderIndex& owners,
                                                            const CutIndex& cuts) {
    if (cuts.empty()) return std::nullopt;
    std::optional<std::vector<std::array<Vec3, 3>>> pieces = cut_triangle(tri, cuts);
    if (pieces && g_fault != CollisionCutFault::IgnoreOwner && owners.owns(tri)) return std::nullopt;
    return pieces;
}

std::optional<std::vector<std::array<Vec3, 3>>> cut_unowned(const std::array<Vec3, 3>& tri,
                                                            std::span<const std::array<Vec3, 3>> prop_render,
                                                            std::span<const CollisionCut> cuts) {
    return cut_unowned(tri, RenderIndex(prop_render), CutIndex(cuts));
}

void set_collision_cut_fault(CollisionCutFault fault) noexcept { g_fault = fault; }

}  // namespace echo::codecs
