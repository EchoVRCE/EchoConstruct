#include <echo/codecs/collision_slabs.hpp>

#include <algorithm>
#include <atomic>
#include <limits>
#include <thread>
#include <cmath>
#include <cstring>
#include <numeric>
#include <unordered_map>
#include <unordered_set>

namespace echo::codecs {
namespace {

SmoothingFault g_fault = SmoothingFault::None;

constexpr u32 kVerticesArray = 0, kTrianglesArray = 16, kTriangleMaterialArray = 616;

Vec3 sub(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec3 add(Vec3 a, Vec3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Vec3 scale(Vec3 a, f32 s) { return {a.x * s, a.y * s, a.z * s}; }
Vec3 cross(Vec3 a, Vec3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
f32 dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
f32 length(Vec3 a) { return std::sqrt(dot(a, a)); }
Vec3 unit(Vec3 a) {
    const f32 l = length(a);
    return l > 0.f ? scale(a, 1.f / l) : Vec3{};
}
Quat conjugate(const Quat& q) { return {-q.x, -q.y, -q.z, q.w}; }

// The rotation taking the x, y, z axes to the orthonormal right-handed basis u, v, n.
Quat quat_from_basis(Vec3 u, Vec3 v, Vec3 n) {
    const f32 trace = u.x + v.y + n.z;
    Quat q;
    if (trace > 0.f) {
        const f32 s = std::sqrt(trace + 1.f) * 2.f;
        q = {(v.z - n.y) / s, (n.x - u.z) / s, (u.y - v.x) / s, 0.25f * s};
    } else if (u.x > v.y && u.x > n.z) {
        const f32 s = std::sqrt(1.f + u.x - v.y - n.z) * 2.f;
        q = {0.25f * s, (v.x + u.y) / s, (n.x + u.z) / s, (v.z - n.y) / s};
    } else if (v.y > n.z) {
        const f32 s = std::sqrt(1.f + v.y - u.x - n.z) * 2.f;
        q = {(v.x + u.y) / s, 0.25f * s, (n.y + v.z) / s, (n.x - u.z) / s};
    } else {
        const f32 s = std::sqrt(1.f + n.z - u.x - v.y) * 2.f;
        q = {(n.x + u.z) / s, (n.y + v.z) / s, 0.25f * s, (u.y - v.x) / s};
    }
    const f32 l = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    return {q.x / l, q.y / l, q.z / l, q.w / l};
}

Vec3 area_normal(const Triangle& t) { return cross(sub(t[1], t[0]), sub(t[2], t[0])); }
Vec3 centroid(const Triangle& t) { return scale(add(add(t[0], t[1]), t[2]), 1.f / 3.f); }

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

Cell quantise(Vec3 p, f32 size) {
    return {static_cast<i64>(std::floor(p.x / size)), static_cast<i64>(std::floor(p.y / size)), static_cast<i64>(std::floor(p.z / size))};
}

// Render triangles bucketed on a coarse grid, so the ownership test over ~100k solver triangles only meets the
// render triangles near each one.
class RenderGrid {
public:
    explicit RenderGrid(std::span<const Triangle> render, f32 reach = kOwnTolerance)
        : render_(render), reach_(reach), boxes_(render.size()), stamp_(render.size(), 0) {
        for (u32 r = 0; r < render.size(); ++r) {
            boxes_[r] = bounds(render[r]);
            const auto [lo, hi] = cells_of(render[r], reach);
            const i64 count = (hi.x - lo.x + 1) * (hi.y - lo.y + 1) * (hi.z - lo.z + 1);
            if (count > kMaxCellsPerTriangle) {
                everywhere_.push_back(r);
                continue;
            }
            for (i64 x = lo.x; x <= hi.x; ++x)
                for (i64 y = lo.y; y <= hi.y; ++y)
                    for (i64 z = lo.z; z <= hi.z; ++z) cells_[{x, y, z}].push_back(r);
        }
    }

    bool owns(const Triangle& tri) { return owned_by_a_prop(tri, near(tri)); }

    // The render triangles whose bounds come within the grid's reach of `tri`'s: no triangle farther away can lie
    // within reach of any of its points.
    std::span<const Triangle> near(const Triangle& tri) {
        ++query_;
        near_.clear();
        const Box query = bounds(tri);
        const auto close = [&](u32 r) {
            const Box& b = boxes_[r];
            return b.lo.x <= query.hi.x + reach_ && b.hi.x >= query.lo.x - reach_ && b.lo.y <= query.hi.y + reach_
                && b.hi.y >= query.lo.y - reach_ && b.lo.z <= query.hi.z + reach_ && b.hi.z >= query.lo.z - reach_;
        };
        for (u32 r : everywhere_) {
            if (close(r)) near_.push_back(render_[r]);
        }
        const auto [lo, hi] = cells_of(tri, 0.f);
        for (i64 x = lo.x; x <= hi.x; ++x)
            for (i64 y = lo.y; y <= hi.y; ++y)
                for (i64 z = lo.z; z <= hi.z; ++z) {
                    const auto it = cells_.find({x, y, z});
                    if (it == cells_.end()) continue;
                    for (u32 r : it->second) {
                        if (stamp_[r] == query_) continue;
                        stamp_[r] = query_;
                        if (close(r)) near_.push_back(render_[r]);
                    }
                }
        return near_;
    }

    static constexpr f32 kCellSize = 2.f;
    static constexpr i64 kMaxCellsPerTriangle = 4096;

    struct Box {
        Vec3 lo, hi;
    };
    static Box bounds(const Triangle& t) {
        Box b{t[0], t[0]};
        for (const Vec3& p : t) {
            b.lo = {std::min(b.lo.x, p.x), std::min(b.lo.y, p.y), std::min(b.lo.z, p.z)};
            b.hi = {std::max(b.hi.x, p.x), std::max(b.hi.y, p.y), std::max(b.hi.z, p.z)};
        }
        return b;
    }

    static std::pair<Cell, Cell> cells_of(const Triangle& t, f32 grow) {
        Vec3 lo = t[0], hi = t[0];
        for (const Vec3& p : t) {
            lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)};
            hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
        }
        return {quantise({lo.x - grow, lo.y - grow, lo.z - grow}, kCellSize), quantise({hi.x + grow, hi.y + grow, hi.z + grow}, kCellSize)};
    }

private:
    std::span<const Triangle>                          render_;
    f32                                                reach_;
    std::vector<Box>                                   boxes_;
    std::unordered_map<Cell, std::vector<u32>, CellHash> cells_;
    std::vector<u32>                                   everywhere_;
    std::vector<u32>                                   stamp_;
    u32                                                query_{};
    std::vector<Triangle>                              near_;
};

u32 find_root(std::vector<u32>& parent, u32 i) {
    while (parent[i] != i) {
        parent[i] = parent[parent[i]];
        i = parent[i];
    }
    return i;
}

Obb plane_box(std::span<const Triangle> triangles) {
    Vec3 normal{};
    Vec3 longest{};
    f32 longest_length = 0.f;
    for (const Triangle& t : triangles) {
        normal = add(normal, area_normal(t));
        for (int k = 0; k < 3; ++k) {
            const Vec3 edge = sub(t[(k + 1) % 3], t[k]);
            if (const f32 l = length(edge); l > longest_length) {
                longest_length = l;
                longest = edge;
            }
        }
    }
    const Vec3 n = unit(normal);
    const Vec3 u = unit(sub(longest, scale(n, dot(longest, n))));
    const Vec3 v = cross(n, u);
    Vec3 lo{1e30f, 1e30f, 1e30f}, hi{-1e30f, -1e30f, -1e30f};
    for (const Triangle& t : triangles) {
        for (const Vec3& p : t) {
            const Vec3 q{dot(p, u), dot(p, v), dot(p, n)};
            lo = {std::min(lo.x, q.x), std::min(lo.y, q.y), std::min(lo.z, q.z)};
            hi = {std::max(hi.x, q.x), std::max(hi.y, q.y), std::max(hi.z, q.z)};
        }
    }
    Obb box;
    box.pos = add(add(scale(u, (lo.x + hi.x) * 0.5f), scale(v, (lo.y + hi.y) * 0.5f)), scale(n, (lo.z + hi.z) * 0.5f));
    box.rot = quat_from_basis(u, v, n);
    box.half = {(hi.x - lo.x) * 0.5f, (hi.y - lo.y) * 0.5f, std::max((hi.z - lo.z) * 0.5f, kSlabThickness)};
    return box;
}

u64 slab_key(u32 body, std::span<const Triangle> triangles) {
    std::vector<std::array<i64, 3>> centres;
    centres.reserve(triangles.size());
    for (const Triangle& t : triangles) {
        const Vec3 c = centroid(t);
        centres.push_back({std::llround(c.x * 1000.0), std::llround(c.y * 1000.0), std::llround(c.z * 1000.0)});
    }
    std::sort(centres.begin(), centres.end());
    u64 h = 0xCBF29CE484222325ull ^ body;
    for (const auto& c : centres) {
        for (i64 v : c) {
            h ^= static_cast<u64>(v);
            h *= 0x100000001B3ull;
        }
    }
    return h;
}

bool same_box(const Obb& a, const Obb& b) { return std::memcmp(&a, &b, sizeof(Obb)) == 0; }

f32 axis_ratio(f32 to, f32 from) { return from > 0.f ? to / from : 1.f; }

u64 splitmix(u64 x) {
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

// slab_key gives some slabs of one body the same key (the stock arena's mirrored twins at its two ends). One key for
// two pieces makes them one id: a delete takes one and the other ships, hidden. Each slab sharing a key gets a key of
// its own from its corners; a slab with a key to itself keeps it, so records saved against it still find it.
void give_each_slab_its_own_key(std::vector<CollisionSlab>& slabs) {
    std::unordered_map<u64, u32> uses;
    for (const CollisionSlab& s : slabs) ++uses[s.key];
    std::unordered_set<u64> taken;
    std::vector<std::pair<u64, CollisionSlab*>> sharing;
    for (CollisionSlab& s : slabs) {
        taken.insert(s.key);
        if (uses[s.key] == 1) continue;
        u64 k = s.key;
        for (const Triangle& t : s.triangles) {
            for (const Vec3& p : t) {
                for (const f32 v : {p.x, p.y, p.z}) {
                    u32 bits = 0;
                    std::memcpy(&bits, &v, sizeof bits);
                    k = splitmix(k ^ bits);
                }
            }
        }
        sharing.emplace_back(k, &s);
    }
    // Content order, so which twin wins a second clash never depends on the region walk.
    std::sort(sharing.begin(), sharing.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    for (auto& [k, s] : sharing) {
        while (!taken.insert(k).second) k = splitmix(k);
        s->shared_key = s->key;
        s->key = k;
    }
}

}  // namespace

Vec3 apply_rotation(const Quat& q, const Vec3& v) {
    const Vec3 axis{q.x, q.y, q.z};
    const Vec3 t = scale(cross(axis, v), 2.f);
    return add(add(v, scale(t, q.w)), cross(axis, t));
}

std::vector<SolverTriangle> solver_triangles(const PhysicsResource& file) {
    std::vector<SolverTriangle> out;
    for (u32 b = 0; b < file.bodies.size(); ++b) {
        const PhysicsBody& body = file.bodies[b];
        if (!body.at_origin()) continue;
        const PhysicsArray *vertices = nullptr, *faces = nullptr, *materials = nullptr;
        for (const PhysicsArray& a : body.arrays) {
            if (a.desc_offset == kVerticesArray) vertices = &a;
            if (a.desc_offset == kTrianglesArray) faces = &a;
            if (a.desc_offset == kTriangleMaterialArray) materials = &a;
        }
        if (vertices == nullptr || faces == nullptr || vertices->stride < 12 || faces->stride < 12) continue;
        const BodyFilter filter = body.filter();
        for (u64 f = 0; f < faces->count; ++f) {
            SolverTriangle t;
            t.body = b;
            t.index = static_cast<u32>(f);
            t.filter = filter;
            bool in_range = true;
            for (int k = 0; k < 3; ++k) {
                u32 vi = 0;
                std::memcpy(&vi, faces->bytes.data() + f * faces->stride + 4 * k, 4);
                if (vi >= vertices->count) {
                    in_range = false;
                    break;
                }
                std::memcpy(&t.corners[k], vertices->bytes.data() + static_cast<u64>(vi) * vertices->stride, 12);
            }
            if (!in_range) continue;
            if (materials != nullptr && materials->stride >= 8 && f < materials->count) {
                std::memcpy(&t.surface, materials->bytes.data() + f * materials->stride, 8);
            }
            out.push_back(t);
        }
    }
    return out;
}

std::vector<CollisionSlab> find_slabs(std::span<const SolverTriangle> solver, std::span<const Triangle> prop_render) {
    RenderGrid grid(prop_render);
    struct Unowned {
        u32  solver;
        Vec3 normal;
        Vec3 centre;
    };
    std::vector<Unowned> unowned;
    for (u32 i = 0; i < solver.size(); ++i) {
        const Triangle& t = solver[i].corners;
        const Vec3 n = area_normal(t);
        if (length(n) < 1e-8f || grid.owns(t)) continue;
        unowned.push_back({i, unit(n), centroid(t)});
    }

    std::vector<u32> parent(unowned.size());
    std::iota(parent.begin(), parent.end(), 0u);
    const auto coplanar = [&](const Unowned& a, const Unowned& b) {
        return solver[a.solver].filter == solver[b.solver].filter && dot(a.normal, b.normal) >= kSlabPlaneCos
            && std::fabs(dot(a.normal, sub(b.centre, a.centre))) <= kSlabPlaneGap;
    };
    if (g_fault != SmoothingFault::NoMerge) {
        std::unordered_map<Cell, std::vector<u32>, CellHash> by_corner;   // millimetre corners
        for (u32 i = 0; i < unowned.size(); ++i) {
            for (const Vec3& p : solver[unowned[i].solver].corners) by_corner[quantise(p, 0.001f)].push_back(i);
        }
        for (const auto& [corner, sharing] : by_corner) {
            for (std::size_t a = 0; a < sharing.size(); ++a) {
                for (std::size_t b = a + 1; b < sharing.size(); ++b) {
                    if (!coplanar(unowned[sharing[a]], unowned[sharing[b]])) continue;
                    parent[find_root(parent, sharing[a])] = find_root(parent, sharing[b]);
                }
            }
        }
    }

    std::unordered_map<u32, std::vector<u32>> groups;
    for (u32 i = 0; i < unowned.size(); ++i) groups[find_root(parent, i)].push_back(i);
    std::vector<CollisionSlab> slabs;
    slabs.reserve(groups.size());
    for (auto& [root, members] : groups) {
        std::sort(members.begin(), members.end());
        CollisionSlab slab;
        const SolverTriangle& first = solver[unowned[members.front()].solver];
        slab.filter = first.filter;
        slab.surface = first.surface;
        for (u32 m : members) {
            const Triangle& t = solver[unowned[m].solver].corners;
            slab.triangles.push_back(t);
            slab.area += 0.5f * length(area_normal(t));
        }
        slab.box = plane_box(slab.triangles);
        slab.key = slab_key(first.body, slab.triangles);
        slabs.push_back(std::move(slab));
    }
    give_each_slab_its_own_key(slabs);
    std::sort(slabs.begin(), slabs.end(), [](const CollisionSlab& a, const CollisionSlab& b) { return a.key < b.key; });
    return slabs;
}

void adopt_unique_slab_keys(std::vector<SmoothingCollision>& records, std::span<const CollisionSlab> slabs) {
    std::unordered_map<u64, std::vector<const CollisionSlab*>> sharing;
    for (const CollisionSlab& s : slabs)
        if (s.shared_key != 0) sharing[s.shared_key].push_back(&s);
    if (sharing.empty() || g_fault == SmoothingFault::KeepSharedKeys) return;
    for (SmoothingCollision& record : records) {
        const auto group = sharing.find(record.key);
        if (record.kind != SmoothingKind::Slab || group == sharing.end()) continue;
        for (const CollisionSlab* s : group->second) {
            if (s->triangles.size() != record.stock.size()) continue;
            const CoincidentTriangles mine(s->triangles, 1e-4f);
            if (std::ranges::all_of(record.stock, [&](const Triangle& t) { return mine.contains(t); })) {
                record.key = s->key;
                break;
            }
        }
    }
}

// render_cover of the slabs `which` names, in that order. The grid holds the slab triangles and each drawn triangle
// visits the cells it reaches: a drawn scene of millions of triangles is read once and never indexed. Each slab
// triangle meets exactly the drawn triangles RenderGrid::near gives it (bounds within `gap`), so a slab's cover does
// not depend on which other slabs are measured with it.
static std::vector<f32> cover_of(std::span<const CollisionSlab> slabs, std::span<const u32> which, std::span<const Triangle> render, f32 gap) {
    using Box = RenderGrid::Box;
    std::vector<const Triangle*> queries;
    for (const u32 s : which)
        for (const Triangle& t : slabs[s].triangles) queries.push_back(&t);
    const u32 query_count = static_cast<u32>(queries.size());
    std::vector<Box> query_boxes(query_count);
    constexpr f32 kInf = std::numeric_limits<f32>::infinity();
    Box reach{{kInf, kInf, kInf}, {-kInf, -kInf, -kInf}};
    std::unordered_map<Cell, std::vector<u32>, CellHash> cells;
    std::vector<u32> everywhere;
    const auto cell_count = [](Cell lo, Cell hi) { return (hi.x - lo.x + 1) * (hi.y - lo.y + 1) * (hi.z - lo.z + 1); };
    for (u32 q = 0; q < query_count; ++q) {
        query_boxes[q] = RenderGrid::bounds(*queries[q]);
        const Box& qb = query_boxes[q];
        reach = {{std::min(reach.lo.x, qb.lo.x), std::min(reach.lo.y, qb.lo.y), std::min(reach.lo.z, qb.lo.z)},
                 {std::max(reach.hi.x, qb.hi.x), std::max(reach.hi.y, qb.hi.y), std::max(reach.hi.z, qb.hi.z)}};
        const auto [lo, hi] = RenderGrid::cells_of(*queries[q], 0.f);
        if (cell_count(lo, hi) > RenderGrid::kMaxCellsPerTriangle) {
            everywhere.push_back(q);
            continue;
        }
        for (i64 x = lo.x; x <= hi.x; ++x)
            for (i64 y = lo.y; y <= hi.y; ++y)
                for (i64 z = lo.z; z <= hi.z; ++z) cells[{x, y, z}].push_back(q);
    }

    // Each thread streams its own run of drawn triangles. A query's near triangles are the runs' lists in run order,
    // the same triangles in the same order as one pass gives.
    const std::size_t runs = std::clamp<std::size_t>(std::thread::hardware_concurrency(), 1, 8);
    const std::size_t run_size = (render.size() + runs - 1) / runs;
    std::vector<std::vector<std::vector<u32>>> near(runs, std::vector<std::vector<u32>>(query_count));
    const auto stream = [&](std::size_t run) {
        std::vector<std::vector<u32>>& mine = near[run];
        std::vector<u32>               stamp(query_count, ~u32{0});
        const auto&                    grid = cells;   // read only: shared by the runs
        const u32 end = static_cast<u32>(std::min(render.size(), (run + 1) * run_size));
        for (u32 r = static_cast<u32>(run * run_size); r < end; ++r) {
            const Box b = RenderGrid::bounds(render[r]);
            if (b.lo.x > reach.hi.x + gap || b.hi.x < reach.lo.x - gap || b.lo.y > reach.hi.y + gap || b.hi.y < reach.lo.y - gap
                || b.lo.z > reach.hi.z + gap || b.hi.z < reach.lo.z - gap)
                continue;   // meets no query
            const auto meet = [&](u32 q) {
                if (stamp[q] == r) return;
                stamp[q] = r;
                const Box& qb = query_boxes[q];
                if (b.lo.x <= qb.hi.x + gap && b.hi.x >= qb.lo.x - gap && b.lo.y <= qb.hi.y + gap && b.hi.y >= qb.lo.y - gap
                    && b.lo.z <= qb.hi.z + gap && b.hi.z >= qb.lo.z - gap)
                    mine[q].push_back(r);
            };
            for (const u32 q : everywhere) meet(q);
            const auto [lo, hi] = RenderGrid::cells_of(render[r], gap);
            if (cell_count(lo, hi) > RenderGrid::kMaxCellsPerTriangle) {
                for (u32 q = 0; q < query_count; ++q) meet(q);
                continue;
            }
            for (i64 x = lo.x; x <= hi.x; ++x)
                for (i64 y = lo.y; y <= hi.y; ++y)
                    for (i64 z = lo.z; z <= hi.z; ++z) {
                        const auto it = grid.find({x, y, z});
                        if (it == grid.end()) continue;
                        for (const u32 q : it->second) meet(q);
                    }
        }
    };
    {
        std::vector<std::thread> threads;
        for (std::size_t run = 1; run < runs; ++run) threads.emplace_back(stream, run);
        stream(0);
        for (std::thread& t : threads) t.join();
    }

    std::vector<u32> first_query(which.size() + 1, 0);
    for (std::size_t k = 0; k < which.size(); ++k) first_query[k + 1] = first_query[k] + static_cast<u32>(slabs[which[k]].triangles.size());
    std::vector<f32> cover(which.size());
    // Each slab is measured alone, so spreading them over threads gives the same values.
    constexpr std::size_t    kSlabsPerTake = 64;
    std::atomic<std::size_t> next{0};
    const auto measure = [&] {
        std::vector<Triangle> gathered;
        for (std::size_t begin = next.fetch_add(kSlabsPerTake); begin < which.size(); begin = next.fetch_add(kSlabsPerTake)) {
            for (std::size_t k = begin; k < std::min(which.size(), begin + kSlabsPerTake); ++k) {
                f32 covered = 0.f, area = 0.f;
                u32 q = first_query[k];
                for (const Triangle& t : slabs[which[k]].triangles) {
                    gathered.clear();
                    for (const std::vector<std::vector<u32>>& run : near)
                        for (const u32 r : run[q]) gathered.push_back(render[r]);
                    ++q;
                    const f32 a = 0.5f * length(area_normal(t));
                    covered += a * surface_cover(t, gathered, gap);
                    area += a;
                }
                cover[k] = area > 0.f ? covered / area : 0.f;
            }
        }
    };
    const std::size_t helpers = std::min<std::size_t>(std::max(1u, std::thread::hardware_concurrency()) - 1, which.size() / kSlabsPerTake);
    std::vector<std::thread> threads;
    for (std::size_t i = 0; i < helpers; ++i) threads.emplace_back(measure);
    measure();
    for (std::thread& t : threads) t.join();
    return cover;
}

std::vector<f32> render_cover(std::span<const CollisionSlab> slabs, std::span<const Triangle> render, f32 gap) {
    std::vector<u32> all(slabs.size());
    for (u32 s = 0; s < all.size(); ++s) all[s] = s;
    return cover_of(slabs, all, render, gap);
}

std::vector<f32> update_render_cover(std::span<const CollisionSlab> slabs, std::span<const Triangle> render,
                                     std::span<const Triangle> changed, f32 gap, std::vector<f32> cover) {
    if (changed.empty()) return cover;
    if (changed.size() >= render.size()) return render_cover(slabs, render, gap);   // most of the surface: measure all
    if (g_fault == SmoothingFault::FrozenPartialCover) return cover;
    RenderGrid near_changed(changed, gap);
    std::vector<u32> touched;
    for (u32 s = 0; s < slabs.size(); ++s)
        if (std::ranges::any_of(slabs[s].triangles, [&](const Triangle& t) { return !near_changed.near(t).empty(); })) touched.push_back(s);
    if (touched.empty()) return cover;
    const std::vector<f32> measured = cover_of(slabs, touched, render, gap);
    for (std::size_t k = 0; k < touched.size(); ++k) cover[touched[k]] = measured[k];
    return cover;
}

bool operator==(const SmoothingCollision& a, const SmoothingCollision& b) {
    return a.key == b.key && a.kind == b.kind && a.deleted == b.deleted && same_box(a.box, b.box) && same_box(a.stock_box, b.stock_box)
        && a.filter == b.filter && a.surface == b.surface && a.stock.size() == b.stock.size()
        && (a.stock.empty() || std::memcmp(a.stock.data(), b.stock.data(), a.stock.size() * sizeof(Triangle)) == 0);
}

SmoothingCollision slab_edit(const CollisionSlab& slab) {
    SmoothingCollision s;
    s.key = slab.key;
    s.kind = SmoothingKind::Slab;
    s.box = slab.box;
    s.stock_box = slab.box;
    s.stock = slab.triangles;
    s.filter = slab.filter;
    s.surface = slab.surface;
    return s;
}

SmoothingCollision smoothing_shape(SmoothingKind kind, const Obb& box, const BodyFilter& filter, u64 key) {
    SmoothingCollision s;
    s.key = key;
    s.kind = kind;
    s.box = box;
    if (kind == SmoothingKind::Panel) s.box.half.z = kPanelHalfThickness;
    s.stock_box = s.box;
    s.filter = filter;
    return s;
}

bool untouched(const SmoothingCollision& s) {
    return s.kind == SmoothingKind::Slab && !s.deleted && same_box(s.box, s.stock_box);
}

std::vector<Triangle> smoothing_triangles(const SmoothingCollision& s) {
    std::vector<Triangle> out;
    if (s.deleted || g_fault == SmoothingFault::DropShapes) return out;
    const auto place = [&](Vec3 local) { return add(s.box.pos, apply_rotation(s.box.rot, local)); };
    if (s.kind == SmoothingKind::Slab) {
        const Quat back = conjugate(s.stock_box.rot);
        const Vec3 ratio{axis_ratio(s.box.half.x, s.stock_box.half.x), axis_ratio(s.box.half.y, s.stock_box.half.y),
                         axis_ratio(s.box.half.z, s.stock_box.half.z)};
        out.reserve(s.stock.size());
        for (const Triangle& t : s.stock) {
            Triangle& moved = out.emplace_back();
            for (int k = 0; k < 3; ++k) {
                const Vec3 local = apply_rotation(back, sub(t[k], s.stock_box.pos));
                moved[k] = place({local.x * ratio.x, local.y * ratio.y, local.z * ratio.z});
            }
        }
        return out;
    }
    std::array<Vec3, 8> corner;
    for (int i = 0; i < 8; ++i) {
        corner[i] = place({(i & 1) ? s.box.half.x : -s.box.half.x, (i & 2) ? s.box.half.y : -s.box.half.y,
                           (i & 4) ? s.box.half.z : -s.box.half.z});
    }
    // Counter-clockwise seen from outside.
    static constexpr int kFaces[6][4] = {{0, 4, 6, 2}, {1, 3, 7, 5}, {0, 1, 5, 4}, {2, 6, 7, 3}, {0, 2, 3, 1}, {4, 5, 7, 6}};
    for (const auto& f : kFaces) {
        out.push_back({corner[f[0]], corner[f[1]], corner[f[2]]});
        out.push_back({corner[f[0]], corner[f[2]], corner[f[3]]});
    }
    return out;
}

std::vector<CollisionCut> smoothing_cuts(const SmoothingCollision& s) {
    std::vector<CollisionCut> out;
    if (s.kind != SmoothingKind::Slab || untouched(s) || g_fault == SmoothingFault::DropCuts) return out;
    constexpr f32 kReach = 0.005f;   // the slab's own plane only: the glass it smooths stands 8 mm off
    for (const Triangle& t : s.stock) out.push_back({t, kReach, kReach});
    return out;
}

struct CoincidentTriangles::Index {
    static constexpr f32 kCellSize = 0.05f;

    std::vector<Triangle>                                  set;
    f32                                                    tolerance;
    std::unordered_map<Cell, std::vector<u32>, CellHash>   cells;

    Index(std::span<const Triangle> s, f32 tol) : set(s.begin(), s.end()), tolerance(tol) {
        cells.reserve(set.size());
        for (u32 i = 0; i < set.size(); ++i) cells[quantise(centroid(set[i]), kCellSize)].push_back(i);
    }

    bool same(const Triangle& a, const Triangle& b) const {
        const auto close = [&](const Vec3& p, const Vec3& q) {
            return std::fabs(p.x - q.x) <= tolerance && std::fabs(p.y - q.y) <= tolerance && std::fabs(p.z - q.z) <= tolerance;
        };
        std::array<bool, 3> taken{};
        for (const Vec3& p : a) {
            int k = 0;
            while (k < 3 && (taken[k] || !close(p, b[k]))) ++k;
            if (k == 3) return false;
            taken[k] = true;
        }
        return true;
    }
};

CoincidentTriangles::CoincidentTriangles(std::span<const Triangle> set, f32 tolerance)
    : index_(std::make_unique<Index>(set, tolerance)) {}
CoincidentTriangles::~CoincidentTriangles() = default;

bool CoincidentTriangles::contains(const Triangle& tri) const {
    if (index_->set.empty()) return false;
    // Corners within the tolerance put the centroids within it too, so a match sits in a cell the slack box touches.
    const Vec3 c = centroid(tri);
    const f32 slack = index_->tolerance;
    const Cell lo = quantise({c.x - slack, c.y - slack, c.z - slack}, Index::kCellSize);
    const Cell hi = quantise({c.x + slack, c.y + slack, c.z + slack}, Index::kCellSize);
    for (i64 x = lo.x; x <= hi.x; ++x)
        for (i64 y = lo.y; y <= hi.y; ++y)
            for (i64 z = lo.z; z <= hi.z; ++z) {
                const auto it = index_->cells.find({x, y, z});
                if (it == index_->cells.end()) continue;
                for (const u32 i : it->second) {
                    if (index_->same(tri, index_->set[i])) return true;
                }
            }
    return false;
}

std::vector<std::size_t> covered_triangles(std::span<const Triangle> collision, std::span<const Triangle> surface, f32 gap) {
    std::vector<std::size_t> out;
    if (surface.empty()) return out;
    RenderGrid grid(surface, gap);
    for (std::size_t i = 0; i < collision.size(); ++i) {
        const std::span<const Triangle> near = grid.near(collision[i]);
        if (!near.empty() && surface_cover(collision[i], near, gap) >= 1.f) out.push_back(i);
    }
    return out;
}

void set_smoothing_fault(SmoothingFault f) noexcept { g_fault = f; }
SmoothingFault smoothing_fault() noexcept { return g_fault; }

}  // namespace echo::codecs
