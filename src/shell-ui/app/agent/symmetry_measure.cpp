#include "agent/symmetry_measure.hpp"

#include <cmath>
#include <optional>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <echo/renderer/live_scene.hpp>

#include "agent/scene_index.hpp"

namespace echo::agent {
namespace {

constexpr std::string_view kModelPrefix = "model of ";

struct PointGrid {
    f32                                        cell;
    std::unordered_map<u64, std::vector<Vec3>> cells;

    static u64 key(i64 x, i64 y, i64 z) {
        return (static_cast<u64>(x) & 0x1FFFFF) | (static_cast<u64>(y) & 0x1FFFFF) << 21 | (static_cast<u64>(z) & 0x1FFFFF) << 42;
    }
    i64 at(f32 v) const { return static_cast<i64>(std::floor(v / cell)); }
    void add(Vec3 p) { cells[key(at(p.x), at(p.y), at(p.z))].push_back(p); }
    bool near(Vec3 p) const {
        const i64 x = at(p.x), y = at(p.y), z = at(p.z);
        for (i64 dx = -1; dx <= 1; ++dx)
            for (i64 dy = -1; dy <= 1; ++dy)
                for (i64 dz = -1; dz <= 1; ++dz) {
                    const auto found = cells.find(key(x + dx, y + dy, z + dz));
                    if (found == cells.end()) continue;
                    for (const Vec3& q : found->second) {
                        const f32 ex = q.x - p.x, ey = q.y - p.y, ez = q.z - p.z;
                        if (ex * ex + ey * ey + ez * ez <= cell * cell) return true;
                    }
                }
        return false;
    }
};

}  // namespace

std::string drawn_model_key(const std::string& handle) { return std::string(kModelPrefix) + handle; }

std::optional<u8> measured_symmetry(const render::LiveScene& live, ActorId id) {
    const u32 actor = live.actor_index(id);
    if (actor == render::LiveScene::kNone) return std::nullopt;
    const render::MeshScene& mesh = live.mesh();
    std::vector<Vec3>        points;
    std::unordered_set<i64>  seen;
    Vec3                     lo{1e30f, 1e30f, 1e30f}, hi{-1e30f, -1e30f, -1e30f};
    for (const u32 placement : live.placements_of(actor)) {
        if (live.is_marker(placement)) continue;
        for (const render::MeshBatch& batch : live.group_batches(placement)) {
            for (u32 i = batch.first_index; i < batch.first_index + batch.index_count; ++i) {
                const i64 vertex = static_cast<i64>(batch.base_vertex) + mesh.indices[i];
                if (!seen.insert(vertex).second) continue;
                const f32* v = mesh.vertices[static_cast<std::size_t>(vertex)].pos;
                const Vec3 p{v[0], v[1], v[2]};
                points.push_back(p);
                lo = {std::fmin(lo.x, p.x), std::fmin(lo.y, p.y), std::fmin(lo.z, p.z)};
                hi = {std::fmax(hi.x, p.x), std::fmax(hi.y, p.y), std::fmax(hi.z, p.z)};
            }
        }
    }
    if (points.empty()) return std::nullopt;
    if (g_mutant_symmetry_unmeasured) return static_cast<u8>(kSymXZ);
    // 1 cm, or 0.2% of the model's size for large ones: export rounding and welded seams stay inside it.
    const f32 extent = std::fmax(hi.x - lo.x, std::fmax(hi.y - lo.y, hi.z - lo.z));
    PointGrid grid{std::fmax(0.01f, extent * 0.002f), {}};
    for (const Vec3& p : points) grid.add(p);
    bool x = true, z = true;
    for (const Vec3& p : points) {
        if (x && !grid.near({-p.x, p.y, p.z})) x = false;
        if (z && !grid.near({p.x, p.y, -p.z})) z = false;
        if (!x && !z) break;
    }
    return static_cast<u8>((x ? kSymX : 0) | (z ? kSymZ : 0));
}

namespace {

bool has_size(const Aabb& b) { return b.hi.x > b.lo.x || b.hi.y > b.lo.y || b.hi.z > b.lo.z; }

Vec3 centre_of(const Aabb& b) { return {(b.lo.x + b.hi.x) * 0.5f, (b.lo.y + b.hi.y) * 0.5f, (b.lo.z + b.hi.z) * 0.5f}; }

// `b` carried by the symmetry: the box its twin has.
Aabb carried(MapSymmetry kind, f32 cx, f32 cz, const Aabb& b) {
    Aabb out = b;
    if (kind != MapSymmetry::MirrorZ) {
        out.lo.x = 2.f * cx - b.hi.x;
        out.hi.x = 2.f * cx - b.lo.x;
    }
    if (kind != MapSymmetry::MirrorX) {
        out.lo.z = 2.f * cz - b.hi.z;
        out.hi.z = 2.f * cz - b.lo.z;
    }
    return out;
}

// The largest distance between a corner of `a` and the same corner of `b`, per axis.
f32 box_error(const Aabb& a, const Aabb& b) {
    const auto gap = [](Vec3 p, Vec3 q) { return std::fmax(std::fabs(p.x - q.x), std::fmax(std::fabs(p.y - q.y), std::fabs(p.z - q.z))); };
    return std::fmax(gap(a.lo, b.lo), gap(a.hi, b.hi));
}

// Where pairs of same-sized boxes at the same height say the middle is: votes per 5 cm cell, with the mean of the
// midpoints that voted for the cell.
struct MiddleVotes {
    struct Cell {
        u32 votes{};
        double x{}, z{};
    };
    std::unordered_map<u64, Cell> cells;
    void add(i64 kx, i64 kz, f32 x, f32 z) {
        Cell& c = cells[PointGrid::key(kx, 0, kz)];
        ++c.votes;
        c.x += x;
        c.z += z;
    }
    std::optional<std::pair<f32, f32>> best() const {
        const Cell* top = nullptr;
        u64         top_key = 0;
        for (const auto& [key, c] : cells)   // ties go to the smaller key, so the answer does not depend on hash order
            if (top == nullptr || c.votes > top->votes || (c.votes == top->votes && key < top_key)) {
                top = &c;
                top_key = key;
            }
        if (top == nullptr) return std::nullopt;
        return std::pair(static_cast<f32>(top->x / top->votes), static_cast<f32>(top->z / top->votes));
    }
};

struct TwinCount {
    u32                                      twins{};
    std::vector<std::pair<u32, std::optional<f32>>> marks;   // index into `judged`, and how far off its near twin is
};

TwinCount count_twins(const SceneSnapshot& snap, std::span<const u32> judged, MapSymmetry kind, f32 cx, f32 cz) {
    // Box centres on a 1 m grid: a box within 25 cm of the carried box has its centre within one cell of its centre.
    // A box over 5 m long gets more than 5 cm of slack, and still less than a cell.
    const auto cell = [](f32 v) { return static_cast<i64>(std::floor(v)); };
    std::unordered_map<u64, std::vector<u32>> grid;
    grid.reserve(judged.size());
    for (const u32 row : judged) {
        const Vec3 c = centre_of(snap.row(row).bounds);
        grid[PointGrid::key(cell(c.x), cell(c.y), cell(c.z))].push_back(row);
    }
    TwinCount out;
    for (u32 i = 0; i < judged.size(); ++i) {
        const Aabb& own = snap.row(judged[i]).bounds;
        const Aabb  wanted = carried(kind, cx, cz, own);
        const Vec3  c = centre_of(wanted);
        f32         nearest = 1e30f;
        for (i64 dx = -1; dx <= 1; ++dx)
            for (i64 dy = -1; dy <= 1; ++dy)
                for (i64 dz = -1; dz <= 1; ++dz) {
                    const auto found = grid.find(PointGrid::key(cell(c.x) + dx, cell(c.y) + dy, cell(c.z) + dz));
                    if (found == grid.end()) continue;
                    for (const u32 other : found->second) nearest = std::fmin(nearest, box_error(snap.row(other).bounds, wanted));
                }
        const f32 side = std::fmax(own.hi.x - own.lo.x, std::fmax(own.hi.y - own.lo.y, own.hi.z - own.lo.z));
        if (nearest <= std::fmax(kTwinExactSlack, side * 0.01f)) ++out.twins;
        else
            out.marks.emplace_back(i, nearest <= kTwinNearSlack ? std::optional<f32>(nearest) : std::nullopt);
    }
    return out;
}

}  // namespace

bool draws_mesh(const render::LiveScene& live, ActorId id) {
    const u32 actor = live.actor_index(id);
    if (actor == render::LiveScene::kNone) return false;
    for (const u32 placement : live.placements_of(actor))
        if (!live.is_marker(placement) && !live.group_batches(placement).empty()) return true;
    return false;
}

SymmetryOverlay symmetry_overlay(const SceneSnapshot& snap, const std::function<bool(ActorId)>& drawn) {
    SymmetryOverlay  out;
    std::vector<u32> judged;
    for (u32 i = 0; i < snap.size(); ++i)
        if (has_size(snap.row(i).bounds) && drawn(snap.row(i).id)) judged.push_back(i);
    out.judged = static_cast<u32>(judged.size());
    if (judged.size() < kFewestJudged) return out;

    // Twins have boxes of one size at one height (2 cm steps). A group of more than 40 such boxes is a repeated piece
    // (a tile, a light): its pairs say little about the middle and would cost the square of their number.
    constexpr f32 kStep = 0.02f, kVoteCell = 0.05f;
    const auto    step = [](f32 v, f32 size) { return static_cast<i64>(std::lround(v / size)); };
    std::unordered_map<u64, std::vector<u32>> same;
    for (const u32 row : judged) {
        const Aabb& b = snap.row(row).bounds;
        const u64   size_key = PointGrid::key(step(b.hi.x - b.lo.x, kStep), step(b.hi.y - b.lo.y, kStep), step(b.hi.z - b.lo.z, kStep));
        same[size_key * 0x9E3779B97F4A7C15ull ^ static_cast<u64>(step(b.lo.y, kStep))].push_back(row);
    }
    MiddleVotes turn, mirror_x, mirror_z;
    for (const auto& [key, group] : same) {
        if (group.size() > 40) continue;
        for (std::size_t a = 0; a < group.size(); ++a) {
            const Vec3 p = centre_of(snap.row(group[a]).bounds);
            for (std::size_t b = a + 1; b < group.size(); ++b) {
                const Vec3 q = centre_of(snap.row(group[b]).bounds);
                const f32  x = (p.x + q.x) * 0.5f, z = (p.z + q.z) * 0.5f;
                turn.add(step(x, kVoteCell), step(z, kVoteCell), x, z);
                if (std::fabs(p.z - q.z) < kStep) mirror_x.add(step(x, kVoteCell), 0, x, 0.f);
                if (std::fabs(p.x - q.x) < kStep) mirror_z.add(0, step(z, kVoteCell), 0.f, z);
            }
        }
    }

    TwinCount best;
    const auto consider = [&](MapSymmetry kind, const MiddleVotes& votes) {
        const std::optional<std::pair<f32, f32>> middle = votes.best();
        if (!middle) return;
        const f32 cx = middle->first + (g_mutant_symmetry_centre_off ? 0.036f : 0.f);
        TwinCount count = count_twins(snap, judged, kind, cx, middle->second);
        if (out.closest != MapSymmetry::None && count.twins <= best.twins) return;
        best = std::move(count);
        out.closest = kind;
        out.centre_x = cx;
        out.centre_z = middle->second;
    };
    consider(MapSymmetry::HalfTurn, turn);
    consider(MapSymmetry::MirrorX, mirror_x);
    consider(MapSymmetry::MirrorZ, mirror_z);
    out.twins = best.twins;
    out.found = out.closest != MapSymmetry::None && static_cast<u64>(out.twins) * 4 >= static_cast<u64>(out.judged) * 3;
    if (!out.found || g_mutant_twins_unmeasured) return out;
    out.unmatched.reserve(best.marks.size());
    for (const auto& [index, off] : best.marks) {
        const ActorRow& r = snap.row(judged[index]);
        out.unmatched.push_back({r.id, r.bounds, off});
    }
    return out;
}

SymmetryLookup measuring_lookup(const render::LiveScene& live, const SceneSnapshot& snap, std::map<std::string, SymmetryRecord, std::less<>>& records) {
    return [&live, &snap, &records](std::string_view model) -> const SymmetryRecord* {
        if (const auto known = records.find(model); known != records.end()) return &known->second;
        if (!model.starts_with(kModelPrefix)) return nullptr;
        const std::optional<u32> row = snap.find_handle(model.substr(kModelPrefix.size()));
        if (!row) return nullptr;
        const std::optional<u8> sym = measured_symmetry(live, snap.row(*row).id);
        if (!sym) return nullptr;
        return &records.emplace(std::string(model), SymmetryRecord{*sym, std::nullopt, Trs{}}).first->second;
    };
}

}  // namespace echo::agent
