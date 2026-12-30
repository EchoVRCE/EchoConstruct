#include <echo/bakes/bake.hpp>
#include <echo/bakes/chart_plan.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdio>
#include <limits>
#include <map>
#include <numeric>
#include <span>
#include <string>
#include <thread>
#include <unordered_map>

namespace echo::bakes::detail {
bool g_lightmap_uv_refuses = false;   // bake6_tests' uv-refuse must-fail: unusable lightmap UVs refuse, not project
}  // namespace echo::bakes::detail

namespace echo::bakes {
namespace {

constexpr u32 kA = kAtlasSize;
constexpr u32 kEmpty = kNoIndex;
constexpr u32 kShared = kNoIndex - 1;

i64 signed_id(u64 v) noexcept { return static_cast<i64>(v); }

Diagnostic blocking(std::string code, std::string message, std::string subject = {}) {
    return {Severity::Blocking, std::move(code), std::move(message), std::move(subject), std::nullopt};
}

std::string actor_name(ActorId a) { return "actor " + std::to_string(static_cast<u32>(a)); }

Vec3 to_world(const Affine3x4& w, Vec3 p) noexcept {
    return {w.m[0][0] * p.x + w.m[0][1] * p.y + w.m[0][2] * p.z + w.m[0][3],
            w.m[1][0] * p.x + w.m[1][1] * p.y + w.m[1][2] * p.z + w.m[1][3],
            w.m[2][0] * p.x + w.m[2][1] * p.y + w.m[2][2] * p.z + w.m[2][3]};
}

double triangle_area(Vec3 a, Vec3 b, Vec3 c) noexcept {
    const double ux = b.x - a.x, uy = b.y - a.y, uz = b.z - a.z;
    const double vx = c.x - a.x, vy = c.y - a.y, vz = c.z - a.z;
    const double cx = uy * vz - uz * vy, cy = uz * vx - ux * vz, cz = ux * vy - uy * vx;
    return 0.5 * std::sqrt(cx * cx + cy * cy + cz * cz);
}

double uv_triangle_area(Vec2 a, Vec2 b, Vec2 c) noexcept {
    return 0.5 * std::abs(static_cast<double>(b.x - a.x) * (c.y - a.y) - static_cast<double>(b.y - a.y) * (c.x - a.x));
}

// Calls visit(x, y) for every texel whose square the triangle (in [0,1] UV) touches.
template <class Visit>
void raster_conservative(Vec2 a, Vec2 b, Vec2 c, Visit&& visit) {
    const f32 s = static_cast<f32>(kA);
    const f32 ax = a.x * s, ay = a.y * s, bx = b.x * s, by = b.y * s, cx = c.x * s, cy = c.y * s;
    const i32 x0 = std::max(0, static_cast<i32>(std::floor(std::min({ax, bx, cx}))));
    const i32 y0 = std::max(0, static_cast<i32>(std::floor(std::min({ay, by, cy}))));
    const i32 x1 = std::min(static_cast<i32>(kA) - 1, static_cast<i32>(std::floor(std::max({ax, bx, cx}))));
    const i32 y1 = std::min(static_cast<i32>(kA) - 1, static_cast<i32>(std::floor(std::max({ay, by, cy}))));
    if (x0 > x1 || y0 > y1) return;
    const f32 area2 = (bx - ax) * (cy - ay) - (by - ay) * (cx - ax);
    struct Edge { f32 nx, ny, c, reach; };
    Edge e[3]{};
    const u32 edges = area2 == 0.f ? 0u : 3u;   // a degenerate triangle keeps its bounding box
    if (edges) {
        const f32 sign = area2 > 0.f ? 1.f : -1.f;
        const f32 px[3] = {ax, bx, cx}, py[3] = {ay, by, cy};
        for (u32 i = 0; i < 3; ++i) {
            const u32 j = (i + 1) % 3;
            const f32 nx = -(py[j] - py[i]) * sign, ny = (px[j] - px[i]) * sign;
            e[i] = {nx, ny, -(nx * px[i] + ny * py[i]), 0.5f * (std::abs(nx) + std::abs(ny))};
        }
    }
    for (i32 y = y0; y <= y1; ++y) {
        for (i32 x = x0; x <= x1; ++x) {
            const f32 mx = static_cast<f32>(x) + 0.5f, my = static_cast<f32>(y) + 0.5f;
            bool touches = true;
            for (u32 i = 0; i < edges && touches; ++i) touches = e[i].nx * mx + e[i].ny * my + e[i].c + e[i].reach >= 0.f;
            if (touches) visit(static_cast<u32>(x), static_cast<u32>(y));
        }
    }
}

// Rasterises the triangles of `mesh` under per-vertex UVs from `uv_of(v)`.
template <class UvOf, class Visit>
void raster_mesh(const BakeMesh& mesh, u32 vertex_count, UvOf&& uv_of, Visit&& visit) {
    const auto& idx = mesh.indices;
    for (std::size_t t = 0; t + 2 < idx.size(); t += 3) {
        if (idx[t] >= vertex_count || idx[t + 1] >= vertex_count || idx[t + 2] >= vertex_count) continue;
        raster_conservative(uv_of(idx[t]), uv_of(idx[t + 1]), uv_of(idx[t + 2]), visit);
    }
}

// Runs fn(set) for every set on up to one thread per core; sets share nothing.
template <class Fn>
void for_each_set(u32 count, Fn&& fn) {
    const u32 workers = std::min(count, std::max(1u, std::thread::hardware_concurrency()));
    std::atomic<u32> next{0};
    const auto work = [&] {
        for (u32 s = next++; s < count; s = next++) fn(s);
    };
    std::vector<std::thread> pool;
    for (u32 t = 1; t < workers; ++t) pool.emplace_back(work);
    work();
    for (std::thread& t : pool) t.join();
}

// One lightmap set's free space for the packer. `run[y][x]` is the number of free texels from x
// rightwards in row y, so a WxH rectangle fits at (x, y) iff H consecutive rows have run >= W at x.
struct SetSpace {
    std::vector<u8> used = std::vector<u8>(static_cast<std::size_t>(kA) * kA);
    std::vector<u16> run = std::vector<u16>(static_cast<std::size_t>(kA) * kA);
    std::vector<u16> max_run = std::vector<u16>(kA);
    std::vector<std::pair<u32, u32>> failed;   // sizes that found no place in committed space
    // (w, h, last row) of earlier fits. Space only fills up, so a rectangle at least that large cannot
    // end above that row; the packer truncates entries a rolled-back attempt added.
    std::vector<std::array<u32, 3>> fitted;
    u32 free_texels{};

    void rebuild_row(u32 y) {
        const u8* u = &used[static_cast<std::size_t>(y) * kA];
        u16* r = &run[static_cast<std::size_t>(y) * kA];
        u16 free_run = 0, best = 0;
        for (u32 x = kA; x-- > 0;) {
            free_run = u[x] ? u16{0} : static_cast<u16>(free_run + 1);
            r[x] = free_run;
            best = std::max(best, free_run);
        }
        max_run[y] = best;
    }
    void rebuild() {
        for (u32 y = 0; y < kA; ++y) rebuild_row(y);
        free_texels = static_cast<u32>(std::count(used.begin(), used.end(), u8{0}));
    }
    // Callers only fill free texels and only clear what they filled.
    void fill(u32 x, u32 y, u32 w, u32 h, u8 value) {
        for (u32 row = y; row < y + h; ++row) {
            std::fill_n(&used[static_cast<std::size_t>(row) * kA + x], w, value);
            rebuild_row(row);
        }
        free_texels = value ? free_texels - w * h : free_texels + w * h;
    }
    bool known_to_fail(u32 w, u32 h) const {
        return std::any_of(failed.begin(), failed.end(), [&](const auto& f) { return w >= f.first && h >= f.second; });
    }
    // First fit in row-major order of the rectangle's last row, then x.
    bool find(u32 w, u32 h, u32& out_x, u32& out_y, std::vector<u16>& streak) {
        if (w == 0 || h == 0 || w > kA || h > kA) return false;
        u32 first_end = h - 1;
        for (const auto& f : fitted) {
            if (w >= f[0] && h >= f[1]) first_end = std::max(first_end, f[2]);
        }
        streak.assign(kA, 0);
        bool stale = false;
        for (u32 y = first_end + 1 - h; y < kA; ++y) {
            if (max_run[y] < w) {
                stale = true;
                continue;
            }
            if (stale) {
                std::fill(streak.begin(), streak.end(), u16{0});
                stale = false;
            }
            const u16* r = &run[static_cast<std::size_t>(y) * kA];
            for (u32 x = 0; x + w <= kA; ++x) {
                const u16 s = r[x] >= w ? static_cast<u16>(streak[x] + 1) : u16{0};
                streak[x] = s;
                if (s >= h) {
                    fitted.push_back({w, h, y});
                    out_x = x;
                    out_y = y + 1 - h;
                    return true;
                }
            }
        }
        return false;
    }
};

struct Island {
    u32 ref{};          // index into BakeInputs::refs
    u32 island{};
    Vec2 lo{}, hi{};
    double uv_area{}, world_area{};
    double chart_area{};   // world area when the source chart was made; 0 for chart-local (imported) UVs
    bool unfolded{};       // its UVs are metres
    u32 w{}, h{};
    f32 scale{};        // texels per UV unit; 0 = collapsed to one texel
    f32 wanted{};       // the scale before any shrink or clamp to the set
    u16 x{}, y{};
};

struct ChartJob {
    u32 instance{};
    std::vector<u32> refs;                  // refs that get a row, in ref order
    std::vector<std::vector<Vec2>> source;  // parallel to refs
    std::vector<UvIslands> islands;         // parallel to refs
    std::vector<u8> local;                  // parallel to refs: chart-local UVs (imported or unfolded), not atlas ones
    std::vector<u8> unfolded;               // parallel to refs
    std::vector<Island> parts;
    u64 area{};           // padded, for ordering
    u64 content_area{};   // unpadded, a lower bound on the free texels it needs
    i32 set{-1};
};

void size_islands(ChartJob& job, f32 density, f32 detail, u32 pad, f32 shrink) {
    const u32 limit = kA - 2 * pad;
    double largest = 0.0;
    for (const Island& is : job.parts) {
        if (!(is.chart_area > 0.0)) largest = std::max(largest, is.world_area);
    }
    const f32 side = std::max(static_cast<f32>(std::sqrt(largest)), 1e-6f);
    const f32 fitted_density = std::max(density, detail * std::min(kFittedTexelsPerMetre, kFittedSideTexels / side));
    for (Island& is : job.parts) {
        const f32 eu = is.hi.x - is.lo.x, ev = is.hi.y - is.lo.y;
        f32 s = 0.f;
        is.wanted = 0.f;
        if (is.uv_area > 0.0 && is.world_area > 0.0) {
            // A chart copied from the atlas keeps its own stock density, grown with the prop's area;
            // chart-local (imported or unfolded) UVs take the density that fits the prop's size.
            is.wanted = is.chart_area > 0.0 ? static_cast<f32>(kA * std::sqrt(is.world_area / is.chart_area))
                        : is.unfolded       ? fitted_density
                                            : static_cast<f32>(fitted_density * std::sqrt(is.world_area / is.uv_area));
            s = is.wanted * shrink;
            const f32 extent = std::max(eu, ev);
            if (extent > 0.f) s = std::min(s, static_cast<f32>(limit - 1) / extent);
        }
        is.scale = s;
        is.w = std::min(limit, static_cast<u32>(std::ceil(eu * s)) + 1);
        is.h = std::min(limit, static_cast<u32>(std::ceil(ev * s)) + 1);
    }
    std::stable_sort(job.parts.begin(), job.parts.end(), [](const Island& a, const Island& b) {
        const u64 aa = static_cast<u64>(a.w) * a.h, ba = static_cast<u64>(b.w) * b.h;
        if (aa != ba) return aa > ba;
        if (a.ref != b.ref) return a.ref < b.ref;
        return a.island < b.island;
    });
    job.area = 0;
    job.content_area = 0;
    for (const Island& is : job.parts) {
        job.area += static_cast<u64>(is.w + 2 * pad) * (is.h + 2 * pad);
        job.content_area += static_cast<u64>(is.w) * is.h;
    }
}

// The most texels the new charts may take together: what they take at the level's plain density and a little more, and
// no set beyond the ones that needs. An empty bake costs the time of about 2.4 sets, so a quarter set is a tenth of it.
u64 fitted_area_allowed(u64 plain_area, u64 texels, u64 free_texels) noexcept {
    constexpr u64 kSet = u64{kA} * kA;
    constexpr double kPacked = 0.85;   // the share of a set the packer fills
    const double missing = static_cast<double>(plain_area) / kPacked - static_cast<double>(free_texels);
    const u64 added = missing > 0.0 ? static_cast<u64>(std::ceil(missing / kSet)) : 0;
    const u64 room = static_cast<u64>(kPacked * static_cast<double>(free_texels + added * kSet));
    const u64 lit = texels - free_texels + plain_area;
    return std::max(plain_area, std::min(room, plain_area + lit / 10 + kSet / 4));
}

// The smallest share of its wanted texel density any island of the job was given; 1 when none shrank.
f32 density_kept(const ChartJob& job) {
    f32 kept = 1.f;
    for (const Island& is : job.parts) {
        if (is.wanted > 0.f) kept = std::min(kept, is.scale / is.wanted);
    }
    return kept;
}

// Places every island of the job in `space`, or none of them.
bool place_job(ChartJob& job, SetSpace& space, u32 pad, std::vector<u16>& streak, bool reserve_each_island) {
    if (job.content_area > space.free_texels) return false;
    const std::size_t fitted_before = space.fitted.size();
    std::size_t placed = 0;
    for (Island& is : job.parts) {
        const u32 w = is.w + 2 * pad, h = is.h + 2 * pad;
        u32 x = 0, y = 0;
        if (space.known_to_fail(w, h) || !space.find(w, h, x, y, streak)) {
            if (placed == 0 && !space.known_to_fail(w, h)) space.failed.emplace_back(w, h);
            for (std::size_t k = 0; k < placed && reserve_each_island; ++k) {
                const Island& undo = job.parts[k];
                space.fill(undo.x, undo.y, undo.w, undo.h, 0);
            }
            space.fitted.resize(fitted_before);
            return false;
        }
        is.x = static_cast<u16>(x + pad);
        is.y = static_cast<u16>(y + pad);
        if (reserve_each_island) space.fill(is.x, is.y, is.w, is.h, 1);
        ++placed;
    }
    if (!reserve_each_island) {
        for (const Island& is : job.parts) space.fill(is.x, is.y, is.w, is.h, 1);
    }
    return true;
}

// Places all of `jobs` in the set, or none.
bool place_together(std::span<ChartJob* const> jobs, SetSpace& space, u32 pad, std::vector<u16>& streak) {
    u64 needed = 0;
    for (const ChartJob* job : jobs) needed += job->content_area;
    if (needed > space.free_texels) return false;
    const std::size_t fitted = space.fitted.size(), failed = space.failed.size();
    for (std::size_t i = 0; i < jobs.size(); ++i) {
        if (place_job(*jobs[i], space, pad, streak, true)) continue;
        for (std::size_t k = 0; k < i; ++k)
            for (const Island& undo : jobs[k]->parts) space.fill(undo.x, undo.y, undo.w, undo.h, 0);
        space.fitted.resize(fitted);
        space.failed.resize(failed);   // what failed beside the ones taken out again may fit now
        return false;
    }
    return true;
}

u32 pack_uv(Vec2 uv) noexcept {
    const auto q = [](f32 c) { return static_cast<u32>(std::lround(std::clamp(c, 0.f, 1.f) * 65535.f)); };
    return q(uv.x) | (q(uv.y) << 16);
}


std::vector<Vec2> pool_uvs(const std::vector<u32>& pool, u32 first, u32 count) {
    std::vector<Vec2> out(count);
    for (u32 v = 0; v < count; ++v) out[v] = unpack_lightuv(pool[static_cast<std::size_t>(first) + v]);
    return out;
}

struct Label {
    std::vector<u32> owner = std::vector<u32>(static_cast<std::size_t>(kA) * kA, kEmpty);
    void clear() { std::fill(owner.begin(), owner.end(), kEmpty); }
    u32 at(u32 x, u32 y) const { return owner[static_cast<std::size_t>(y) * kA + x]; }
    // Nearest texel within `reach` (Chebyshev) owned by someone other than `self`; reach + 1 if none.
    u32 distance_to_other(u32 x, u32 y, u32 self, u32 reach) const {
        for (u32 r = 1; r <= reach; ++r) {
            const i32 lo_x = static_cast<i32>(x) - static_cast<i32>(r), hi_x = static_cast<i32>(x + r);
            const i32 lo_y = static_cast<i32>(y) - static_cast<i32>(r), hi_y = static_cast<i32>(y + r);
            for (i32 yy = lo_y; yy <= hi_y; ++yy) {
                if (yy < 0 || yy >= static_cast<i32>(kA)) continue;
                const bool edge_row = yy == lo_y || yy == hi_y;
                for (i32 xx = lo_x; xx <= hi_x; xx += edge_row ? 1 : (hi_x - lo_x)) {
                    if (xx >= 0 && xx < static_cast<i32>(kA)) {
                        const u32 o = at(static_cast<u32>(xx), static_cast<u32>(yy));
                        if (o != kEmpty && o != self) return r;
                    }
                }
            }
        }
        return reach + 1;
    }
};

}  // namespace

UvIslands uv_islands(std::span<const u32> indices, std::span<const Vec2> uv) {
    const u32 n = static_cast<u32>(uv.size());
    std::vector<u32> parent(n);
    std::iota(parent.begin(), parent.end(), 0u);
    const auto find = [&](u32 v) {
        while (parent[v] != v) v = parent[v] = parent[parent[v]];
        return v;
    };
    const auto unite = [&](u32 a, u32 b) {
        a = find(a);
        b = find(b);
        if (a != b) parent[std::max(a, b)] = std::min(a, b);
    };
    const std::size_t triangles = indices.size() / 3;
    std::vector<u8> referenced(n);
    for (std::size_t t = 0; t < triangles; ++t) {
        const u32 a = indices[3 * t], b = indices[3 * t + 1], c = indices[3 * t + 2];
        if (a >= n || b >= n || c >= n) continue;
        unite(a, b);
        unite(b, c);
        referenced[a] = referenced[b] = referenced[c] = 1;
    }
    std::unordered_map<u64, u32> first_at;
    first_at.reserve(n);
    for (u32 v = 0; v < n; ++v) {
        if (!referenced[v]) continue;
        const u64 key = std::bit_cast<u32>(uv[v].x) | (static_cast<u64>(std::bit_cast<u32>(uv[v].y)) << 32);
        const auto [it, fresh] = first_at.emplace(key, v);
        if (!fresh) unite(it->second, v);
    }
    UvIslands out;
    out.island_of_triangle.assign(triangles, kNoIndex);
    std::vector<u32> id_of_root(n, kNoIndex);
    for (std::size_t t = 0; t < triangles; ++t) {
        const u32 a = indices[3 * t], b = indices[3 * t + 1], c = indices[3 * t + 2];
        if (a >= n || b >= n || c >= n) continue;
        u32& id = id_of_root[find(a)];
        if (id == kNoIndex) id = out.count++;
        out.island_of_triangle[t] = id;
    }
    return out;
}

// Every 4x4 block holding a used texel, and the blocks around it, marked used whole.
std::vector<u8> blocks_and_ring(const std::vector<u8>& used) {
    constexpr u32 kBlocks = kA / 4;
    std::vector<u8> touched(std::size_t{kBlocks} * kBlocks);
    for (u32 y = 0; y < kA; ++y)
        for (u32 x = 0; x < kA; ++x)
            if (used[std::size_t{y} * kA + x] != 0) touched[std::size_t{y / 4} * kBlocks + x / 4] = 1;
    std::vector<u8> out(used.size());
    for (u32 by = 0; by < kBlocks; ++by) {
        for (u32 bx = 0; bx < kBlocks; ++bx) {
            bool near = false;
            for (u32 ny = by == 0 ? 0 : by - 1; ny <= std::min(by + 1, kBlocks - 1) && !near; ++ny)
                for (u32 nx = bx == 0 ? 0 : bx - 1; nx <= std::min(bx + 1, kBlocks - 1) && !near; ++nx)
                    near = touched[std::size_t{ny} * kBlocks + nx] != 0;
            if (!near) continue;
            for (u32 y = by * 4; y < by * 4 + 4; ++y) std::fill_n(out.begin() + std::size_t{y} * kA + bx * 4, 4, u8{1});
        }
    }
    return out;
}

bool chart_needs_realloc(const BakeInstance& inst, bool per_axis) {
    f32 now[3];
    for (u32 i = 0; i < 3; ++i) {
        now[i] = std::sqrt(inst.world.m[0][i] * inst.world.m[0][i] + inst.world.m[1][i] * inst.world.m[1][i]
                           + inst.world.m[2][i] * inst.world.m[2][i]);
    }
    const f32 then[3] = {inst.chart_scale.x, inst.chart_scale.y, inst.chart_scale.z};
    const auto ratio = [](f32 a, f32 b) {
        if (!(a > 0.f) || !(b > 0.f)) return std::numeric_limits<f32>::infinity();
        return std::max(a / b, b / a);
    };
    if (per_axis) return ratio(now[0], then[0]) > 2.f || ratio(now[1], then[1]) > 2.f || ratio(now[2], then[2]) > 2.f;
    return ratio(std::cbrt(now[0] * now[1] * now[2]), std::cbrt(then[0] * then[1] * then[2])) > 2.f;
}

Result<ChartPlan> plan_charts(const BakeInputs& in) { return plan_charts(in, ChartPlanOptions{}); }

Result<ChartPlan> plan_charts(const BakeInputs& in, const ChartPlanOptions& options) {
    const StockLayout& stock = in.stock;
    std::vector<Diagnostic> errors;
    std::unordered_map<u64, u32> stock_row_of;
    stock_row_of.reserve(stock.meshes.size());
    for (u32 r = 0; r < stock.meshes.size(); ++r) {
        const auto& row = stock.meshes[r];
        if (static_cast<u64>(row.first) + row.count > stock.pool.size()) {
            errors.push_back(blocking("BAKE.CHART.STOCK_SPAN", "a stock `meshes` row addresses past the LIGHTUV pool; "
                                      "the level's stock lightmap tables are damaged, re-import the level"));
        }
        if (!stock_row_of.emplace(row.bake_id, r).second) {
            errors.push_back(blocking("BAKE.CHART.STOCK_DUPLICATE", "the stock `meshes` table names one bake id twice; "
                                      "the level's stock lightmap tables are damaged, re-import the level"));
        }
    }
    if (!errors.empty()) return errors;

    ChartPlan plan;
    plan.instances.resize(in.instances.size());
    std::vector<u8> claimed(stock.meshes.size());
    std::vector<ChartJob> jobs;
    u32 set_floor = stock.set_count;
    const u8 level_k = gi_slices_of(in.encoding);
    u32 reprojected_nan = 0, reprojected_count = 0;
    ActorId first_nan{}, first_count{};

    for (u32 i = 0; i < in.instances.size(); ++i) {
        const BakeInstance& inst = in.instances[i];
        InstanceChart& chart = plan.instances[i];
        chart.actor = inst.actor;
        if (static_cast<u64>(inst.first_ref) + inst.ref_count > in.refs.size()) {
            errors.push_back(blocking("BAKE.CHART.REFS", "an instance names mesh refs past the gathered list", actor_name(inst.actor)));
            continue;
        }
        if ((inst.flags & kReceiver) == 0) {   // drawn without a lightmap: it shadows and emits, and owns no texels
            chart.set = inst.stock_set;
            continue;
        }
        bool backdrop = inst.ref_count > 0 && inst.stock_set >= 0;
        for (u32 k = 0; k < inst.ref_count; ++k) backdrop = backdrop && in.refs[inst.first_ref + k].uv == UvSource::Backdrop;
        if (backdrop) {
            chart.set = inst.stock_set;
            set_floor = std::max(set_floor, static_cast<u32>(inst.stock_set) + 1);
            continue;
        }
        bool all_stock = true;
        for (u32 k = 0; k < inst.ref_count; ++k) all_stock = all_stock && in.refs[inst.first_ref + k].uv == UvSource::StockSpan;
        const bool is_new = (inst.flags & kNewInstance) != 0;
        // A stock instance the stock baker left unlit (word8 -1) stays unlit however it is scaled.
        const bool rescaled = inst.ref_count > 0 && inst.stock_set >= 0 && chart_needs_realloc(inst, options.per_axis_scale_rule);
        // A prop whose shaders read the other k (a cross-level prop on a borrowed stock span) cannot keep a
        // level-k set: it is charted again, into a set of its own k.
        const bool other_k = instance_gi_slices(in, inst) != level_k;
        if (!is_new && all_stock && !rescaled && !other_k) {
            chart.set = inst.stock_set;
            for (u32 k = 0; k < inst.ref_count; ++k) {
                const auto it = stock_row_of.find(in.refs[inst.first_ref + k].bake_id);
                if (it == stock_row_of.end()) {
                    errors.push_back(blocking("BAKE.CHART.NO_STOCK_ROW", "a kept stock instance has no row in the stock `meshes` table",
                                              actor_name(inst.actor)));
                    continue;
                }
                claimed[it->second] = 1;
            }
            if (inst.stock_set >= 0) set_floor = std::max(set_floor, static_cast<u32>(inst.stock_set) + 1);
            continue;
        }

        ChartJob job;
        job.instance = i;
        bool unlit = false;
        for (u32 k = 0; k < inst.ref_count; ++k) {
            const u32 ref_index = inst.first_ref + k;
            const MeshRef& ref = in.refs[ref_index];
            if (ref.mesh >= in.meshes.size()) {
                errors.push_back(blocking("BAKE.CHART.MESH", "a mesh ref names a mesh past the gathered list", actor_name(inst.actor)));
                continue;
            }
            const BakeMesh& mesh = in.meshes[ref.mesh];
            std::vector<Vec2> source;
            if (ref.uv == UvSource::StockSpan) {
                const auto it = stock_row_of.find(ref.bake_id);
                if (it == stock_row_of.end()) {
                    errors.push_back(blocking("BAKE.CHART.NO_STOCK_ROW", "a re-charted stock mesh has no row in the stock `meshes` table",
                                              actor_name(inst.actor)));
                    continue;
                }
                const auto& row = stock.meshes[it->second];
                source = pool_uvs(stock.pool, row.first, row.count);
            } else if (ref.uv == UvSource::None) {
                unlit = unlit || mesh.reads_lightmap;
                continue;
            } else {
                source = ref.source_uv;
            }
            // A chart with no area (one point or a line) is stock's own way of lighting a mesh with one value,
            // and is baked as such (gpu_baker point texels). UVs that are not numbers, or not one per vertex, cannot
            // be packed: the mesh is unfolded instead, as a mesh with no lightmap UVs is.
            const auto finite = [](Vec2 uv) { return std::isfinite(uv.x) && std::isfinite(uv.y); };
            const bool count_wrong = source.size() != mesh.vertex_count;
            const bool not_numbers = !count_wrong && !std::all_of(source.begin(), source.end(), finite);
            if ((count_wrong || not_numbers) && (!options.heal || detail::g_lightmap_uv_refuses)) {
                if (count_wrong) {
                    errors.push_back(blocking("BAKE.CHART.UV_COUNT",
                                              "a mesh's lightmap UVs number " + std::to_string(source.size()) + " but the mesh has "
                                                  + std::to_string(mesh.vertex_count) + " vertices; re-import the mesh",
                                              actor_name(inst.actor)));
                } else {
                    char prop[24];
                    std::snprintf(prop, sizeof prop, "0x%016llX", static_cast<unsigned long long>(inst.nodeid));
                    errors.push_back(blocking("BAKE.CHART.DEGENERATE_UV",
                                              std::string("The prop ") + prop + " has lightmap UVs that are not numbers (NaN or infinite), "
                                                  "so no lightmap chart can be made for it. Re-export the model with valid lightmap UVs "
                                                  "(UV1), or with none so the importer generates them, and import it again.",
                                              actor_name(inst.actor)));
                }
                continue;
            }
            const bool reprojected = count_wrong || not_numbers;
            if (reprojected) {
                source = unfolded_lightmap_uvs(mesh, inst.world);
                if (count_wrong && reprojected_count++ == 0) first_count = inst.actor;
                if (not_numbers && reprojected_nan++ == 0) first_nan = inst.actor;
            }
            job.refs.push_back(ref_index);
            job.source.push_back(std::move(source));
            job.unfolded.push_back(reprojected || ref.uv == UvSource::Unfolded ? 1 : 0);
            job.local.push_back(job.unfolded.back() != 0 || ref.uv == UvSource::Imported ? 1 : 0);
        }
        plan.unlit_new += unlit ? 1u : 0u;
        if (!job.refs.empty()) jobs.push_back(std::move(job));
    }
    if (!errors.empty()) return errors;
    const auto reprojected_note = [&](const char* code, u32 count, ActorId first, const char* why) {
        if (count == 0) return;
        plan.warnings.push_back({Severity::Info, code,
                                 std::to_string(count) + (count == 1 ? " prop's" : " props'") + " lightmap UVs " + why
                                     + ", so their lightmap charts were made by projection instead.",
                                 actor_name(first), std::nullopt});
    };
    reprojected_note("BAKE.CHART.DEGENERATE_UV", reprojected_nan, first_nan, "were not numbers (NaN or infinite)");
    reprojected_note("BAKE.CHART.UV_COUNT", reprojected_count, first_count, "did not match their meshes' vertices");

    f32 detail = in.preset.new_chart_scale > 0.f ? in.preset.new_chart_scale : 1.f;
    f32 density = stock.texels_per_metre * in.preset.new_chart_scale;
    u32 pad = stock.pad_texels;
    if (!jobs.empty() && (!(density > 0.f) || 2 * pad + 1 >= kA)) {
        if (!options.heal) {
            return std::vector<Diagnostic>{blocking("BAKE.CHART.DENSITY", "New lightmap charts have no texel density to follow: the level keeps "
                                                    "none of its stock lightmap charts to measure, and no density was "
                                                    "recorded from the level it was made from")};
        }
        if (!(density > 0.f)) density = kTypicalStockTexelsPerMetre * detail;
        if (2 * pad + 1 >= kA) pad = kTypicalStockPadTexels;
        plan.warnings.push_back({Severity::Info, "BAKE.CHART.DENSITY",
                                 "New lightmap charts use the typical game level's detail (" + std::to_string(std::lround(density))
                                     + " texels per metre): this level has no lightmap charts of its own to follow.",
                                 {}, std::nullopt});
    }

    // Islands and their world/UV areas at the instance's current pose.
    for (ChartJob& job : jobs) {
        const BakeInstance& inst = in.instances[job.instance];
        for (u32 k = 0; k < job.refs.size(); ++k) {
            const BakeMesh& mesh = in.meshes[in.refs[job.refs[k]].mesh];
            const std::vector<Vec2>& uv = job.source[k];
            UvIslands islands = uv_islands(mesh.indices, uv);
            const std::size_t first = job.parts.size();
            for (u32 is = 0; is < islands.count; ++is) {
                job.parts.push_back({job.refs[k], is, {1e30f, 1e30f}, {-1e30f, -1e30f}});
                job.parts.back().unfolded = job.unfolded[k] != 0;
            }
            const bool has_positions = mesh.positions.size() >= mesh.vertex_count;
            const bool atlas_uv = job.local[k] == 0;
            const Vec3 cs = inst.chart_scale;
            const auto at_chart = [&](u32 v) { return Vec3{mesh.positions[v].x * cs.x, mesh.positions[v].y * cs.y, mesh.positions[v].z * cs.z}; };
            for (std::size_t t = 0; t < islands.island_of_triangle.size(); ++t) {
                const u32 is = islands.island_of_triangle[t];
                if (is == kNoIndex) continue;
                Island& part = job.parts[first + is];
                const u32 a = mesh.indices[3 * t], b = mesh.indices[3 * t + 1], c = mesh.indices[3 * t + 2];
                for (u32 v : {a, b, c}) {
                    part.lo = {std::min(part.lo.x, uv[v].x), std::min(part.lo.y, uv[v].y)};
                    part.hi = {std::max(part.hi.x, uv[v].x), std::max(part.hi.y, uv[v].y)};
                }
                part.uv_area += uv_triangle_area(uv[a], uv[b], uv[c]);
                if (has_positions) {
                    part.world_area += triangle_area(to_world(inst.world, mesh.positions[a]), to_world(inst.world, mesh.positions[b]),
                                                     to_world(inst.world, mesh.positions[c]));
                    if (atlas_uv) part.chart_area += triangle_area(at_chart(a), at_chart(b), at_chart(c));
                }
            }
            job.islands.push_back(std::move(islands));
        }
        size_islands(job, density, 0.f, pad, 1.f);
    }

    // Occupancy: every kept chart, rasterised.
    std::vector<SetSpace> sets(jobs.empty() ? 0 : set_floor);
    std::vector<std::vector<u32>> kept_in(sets.size());
    if (options.respect_occupancy) {
        for (u32 i = 0; i < in.instances.size() && !sets.empty(); ++i) {
            if (plan.instances[i].set >= 0) kept_in[static_cast<u32>(plan.instances[i].set)].push_back(i);   // new ones are still -1
        }
    }
    for_each_set(static_cast<u32>(sets.size()), [&](u32 s) {
        SetSpace& space = sets[s];
        for (u32 i : kept_in[s]) {
            const BakeInstance& inst = in.instances[i];
            for (u32 k = 0; k < inst.ref_count; ++k) {
                const MeshRef& ref = in.refs[inst.first_ref + k];
                const auto mark = [&](u32 x, u32 y) { space.used[static_cast<std::size_t>(y) * kA + x] = 1; };
                if (ref.uv == UvSource::Backdrop) {
                    raster_mesh(in.meshes[ref.mesh], static_cast<u32>(ref.source_uv.size()), [&](u32 v) { return ref.source_uv[v]; }, mark);
                    continue;
                }
                const auto& row = stock.meshes[stock_row_of.at(ref.bake_id)];
                const u32* uv = stock.pool.data() + row.first;
                raster_mesh(in.meshes[ref.mesh], row.count, [&](u32 v) { return unpack_lightuv(uv[v]); }, mark);
            }
        }
        // Over the game's own bake, a new chart may share no 4x4 block with a kept one, nor reach one with its
        // gutters: the stock blocks then ship byte for byte.
        if (in.stock_base) space.used = blocks_and_ring(space.used);
        space.rebuild();
    });

    u64 free_texels = 0, plain_area = 0;
    for (const SetSpace& space : sets) free_texels += space.free_texels;
    for (const ChartJob& job : jobs) plain_area += job.area;
    const u64 allowed = fitted_area_allowed(plain_area, static_cast<u64>(sets.size()) * kA * kA, free_texels);
    const f32 full_detail = detail;
    const auto fitted_area = [&] {
        u64 area = 0;
        for (ChartJob& job : jobs) {
            size_islands(job, density, detail, pad, 1.f);
            area += job.area;
        }
        return area;
    };
    // Someone who set the detail gets it, whatever it costs.
    while (fitted_area() > allowed && in.preset.new_chart_scale == 1.f && detail * kFittedTexelsPerMetre > density) detail *= 0.9f;
    if (detail < full_detail) {
        plan.warnings.push_back({Severity::Info, "BAKE.CHART.DETAIL",
                                 "To keep the lightmaps small, added objects are lit at up to "
                                     + std::to_string(std::lround(std::max(density, detail * kFittedTexelsPerMetre)))
                                     + " texels per metre instead of " + std::to_string(std::lround(kFittedTexelsPerMetre))
                                     + ". Lighting options > Shadow detail sets it by hand.",
                                 {}, std::nullopt});
    }
    std::stable_sort(jobs.begin(), jobs.end(), [&](const ChartJob& a, const ChartJob& b) {
        if (a.area != b.area) return a.area > b.area;
        return in.instances[a.instance].nodeid < in.instances[b.instance].nodeid;
    });

    // A set is fitted at one k and ships on the page of that k, so a prop only packs into sets of its
    // shaders' k; the level's stock sets are the level's k.
    std::vector<u8> set_k(sets.size(), level_k);
    std::vector<u16> streak;
    u32 unplaced = 0;
    ActorId first_unplaced{};
    std::vector<ChartJob*> overflow;   // left out when the sets ran out; packed again below at lower detail
    u32 island_drops = 0;
    ActorId first_island_drop{};
    // A Quest export joins objects into one draw only when they share a set, so copies of a model go together where a set has room.
    std::map<std::pair<u64, u8>, std::vector<ChartJob*>> copies;
    if (options.reserve_each_island)
        for (ChartJob& job : jobs) copies[{in.instances[job.instance].model, instance_gi_slices(in, in.instances[job.instance])}].push_back(&job);
    for (ChartJob& job : jobs) {
        const u8 job_k = instance_gi_slices(in, in.instances[job.instance]);
        if (const auto group = copies.find({in.instances[job.instance].model, job_k}); group != copies.end()) {
            const std::vector<ChartJob*> together = std::move(group->second);
            copies.erase(group);
            for (u32 s = 0; s < sets.size() && together.size() > 1; ++s) {
                if (set_k[s] != job_k || !place_together(together, sets[s], pad, streak)) continue;
                for (ChartJob* copy : together) copy->set = static_cast<i32>(s);
                break;
            }
        }
        if (job.set >= 0) continue;
        bool placed = false;
        for (u32 s = 0; s < sets.size() && !placed; ++s) {
            if (set_k[s] != job_k) continue;
            if (place_job(job, sets[s], pad, streak, options.reserve_each_island)) {
                job.set = static_cast<i32>(s);
                placed = true;
            }
        }
        if (!placed) {
            // Out of sets: keep packing the rest into the sets there are, to count every prop left out.
            if (sets.size() >= options.max_sets) {
                if (options.heal) overflow.push_back(&job);
                else if (unplaced++ == 0) first_unplaced = in.instances[job.instance].actor;
                continue;
            }
            sets.emplace_back();
            sets.back().rebuild();
            set_k.push_back(job_k);
            for (f32 shrink = 1.f; !placed && shrink >= 1e-6f; shrink *= 0.75f) {
                if (shrink != 1.f) size_islands(job, density, detail, pad, shrink);
                placed = place_job(job, sets.back(), pad, streak, options.reserve_each_island);
            }
            if (!placed) {
                if (!options.heal) {
                    return std::vector<Diagnostic>{blocking("BAKE.CHART.TOO_MANY_ISLANDS",
                                                            "one prop's lightmap islands do not fit an empty lightmap set",
                                                            actor_name(in.instances[job.instance].actor))};
                }
                sets.pop_back();
                set_k.pop_back();
                if (island_drops++ == 0) first_island_drop = in.instances[job.instance].actor;
                continue;
            }
            job.set = static_cast<i32>(sets.size() - 1);
        }
    }
    // Out of sets: each prop left out takes less detail in whatever room the sets still have.
    u32 left_out = 0;
    ActorId first_left_out{};
    for (ChartJob* job : overflow) {
        const u8 job_k = instance_gi_slices(in, in.instances[job->instance]);
        for (f32 shrink = 0.75f; job->set < 0 && shrink >= 1e-6f; shrink *= 0.75f) {
            size_islands(*job, density, detail, pad, shrink);
            for (u32 s = 0; s < sets.size() && job->set < 0; ++s) {
                if (set_k[s] == job_k && place_job(*job, sets[s], pad, streak, options.reserve_each_island)) job->set = static_cast<i32>(s);
            }
        }
        if (job->set < 0 && left_out++ == 0) first_left_out = in.instances[job->instance].actor;
    }
    if (left_out > 0) {
        plan.warnings.push_back({Severity::Warning, "BAKE.ATLAS_FULL",
                                 std::to_string(left_out) + (left_out == 1 ? " new object does" : " new objects do")
                                     + " not fit in the lightmap even at lower detail, so the game shows no baked lighting on "
                                     + (left_out == 1 ? "it" : "them") + ". Delete or shrink some objects and bake again.",
                                 actor_name(first_left_out), std::nullopt});
    }
    if (island_drops > 0) {
        plan.warnings.push_back({Severity::Warning, "BAKE.CHART.TOO_MANY_ISLANDS",
                                 std::to_string(island_drops) + (island_drops == 1 ? " object has" : " objects have")
                                     + " too many separate lightmap pieces to fit one lightmap, so the game shows no baked lighting on "
                                     + (island_drops == 1 ? "it" : "them") + ". Join its lightmap UV islands in your 3D tool, or import "
                                     "it without lightmap UVs so the importer makes them.",
                                 actor_name(first_island_drop), std::nullopt});
    }
    if (unplaced > 0) {
        return std::vector<Diagnostic>{blocking("BAKE.ATLAS_FULL",
                                                "There is no room left in the lightmap for " + std::to_string(unplaced)
                                                    + (unplaced == 1 ? " new object" : " new objects") + ". Delete some objects and bake again.",
                                                actor_name(first_unplaced))};
    }
    for (const ChartJob& job : jobs) {
        const f32 kept = density_kept(job);
        if (job.set < 0) continue;
        const std::string name = actor_name(in.instances[job.instance].actor);
        if (kept >= 1.f) {
            const auto capped = std::ranges::find_if(job.parts, [](const Island& is) { return is.unfolded && is.wanted > 0.f; });
            if (capped != job.parts.end() && capped->wanted < detail * kFittedTexelsPerMetre) {
                plan.warnings.push_back({Severity::Info, "BAKE.CHART.LARGE",
                                         name + " is large, so its lighting is baked at "
                                             + std::to_string(std::lround(capped->wanted)) + " texels per metre.",
                                         name, std::nullopt});
            }
            continue;
        }
        plan.warnings.push_back({Severity::Warning, "BAKE.CHART.SHRUNK",
                                 name + " is too big for one lightmap at the level's detail, so its lighting is baked at "
                                     + std::to_string(std::clamp(std::lround(kept * 100.f), 1L, 99L))
                                     + "% of the level's texel density. Split it into smaller objects for full detail.",
                                 name, std::nullopt});
    }
    // The level's page takes its sets first, so a level set's word8 is its set, and the other k's sets
    // follow in packing order (set_pages numbers them from 0 on their own page).
    std::vector<u32> renumbered(set_k.size());
    u32 next_set = 0;
    for (const bool level : {true, false}) {
        for (u32 set = 0; set < set_k.size(); ++set) {
            if ((set_k[set] == level_k) == level) renumbered[set] = next_set++;
        }
    }
    for (ChartJob& job : jobs) {
        if (job.set >= 0) job.set = static_cast<i32>(renumbered[static_cast<u32>(job.set)]);
    }
    std::stable_partition(set_k.begin(), set_k.end(), [level_k](u8 k) { return k == level_k; });
    plan.set_count = std::max(set_floor, static_cast<u32>(sets.size()));
    plan.level_slices = level_k;
    plan.set_slices.assign(plan.set_count, level_k);
    std::copy(set_k.begin(), set_k.end(), plan.set_slices.begin());

    // The pool: kept stock spans (compacted in stock order only when some were freed), then new rows.
    std::vector<u32> row_first(stock.meshes.size());
    const bool all_claimed = std::all_of(claimed.begin(), claimed.end(), [](u8 c) { return c != 0; });
    if (all_claimed) {
        plan.pool = stock.pool;
        for (u32 r = 0; r < stock.meshes.size(); ++r) row_first[r] = stock.meshes[r].first;
    } else {
        std::vector<u32> order(stock.meshes.size());
        std::iota(order.begin(), order.end(), 0u);
        std::stable_sort(order.begin(), order.end(), [&](u32 a, u32 b) { return stock.meshes[a].first < stock.meshes[b].first; });
        for (u32 r : order) {
            if (!claimed[r]) continue;
            row_first[r] = static_cast<u32>(plan.pool.size());
            const auto& row = stock.meshes[r];
            plan.pool.insert(plan.pool.end(), stock.pool.begin() + row.first, stock.pool.begin() + row.first + row.count);
        }
    }
    for (u32 r = 0; r < stock.meshes.size(); ++r) {
        if (claimed[r]) plan.meshes_rows.push_back({stock.meshes[r].bake_id, row_first[r], stock.meshes[r].count});
    }

    std::vector<u32> job_of(in.instances.size(), kNoIndex);
    std::vector<u8> left_unlit(in.instances.size(), 0);
    for (u32 j = 0; j < jobs.size(); ++j) {
        if (jobs[j].set >= 0) job_of[jobs[j].instance] = j;
        else left_unlit[jobs[j].instance] = 1;
    }
    // Backdrop rows' UVs ride after the shipped pool (the placement ships only rows the `meshes` table names).
    std::vector<u32> backdrop_pool;
    std::vector<u32> backdrop_spans;
    for (u32 i = 0; i < in.instances.size(); ++i) {
        const BakeInstance& inst = in.instances[i];
        InstanceChart& chart = plan.instances[i];
        chart.first_span = static_cast<u32>(plan.spans.size());
        if (left_unlit[i]) continue;   // in no set and on no row, as a prop with no lightmap UVs
        if (job_of[i] == kNoIndex) {
            if (chart.set != inst.stock_set || (inst.flags & (kNewInstance | kReceiver)) != kReceiver) continue;   // unlit or rowless
            if (inst.ref_count > 0 && in.refs[inst.first_ref].uv == UvSource::Backdrop) {
                for (u32 k = 0; k < inst.ref_count; ++k) {
                    const MeshRef& ref = in.refs[inst.first_ref + k];
                    backdrop_spans.push_back(static_cast<u32>(plan.spans.size()));
                    plan.spans.push_back({ref.bake_id, static_cast<u32>(backdrop_pool.size()), static_cast<u32>(ref.source_uv.size())});
                    for (const Vec2& uv : ref.source_uv) backdrop_pool.push_back(pack_uv(uv));
                }
                chart.span_count = static_cast<u32>(plan.spans.size()) - chart.first_span;
                continue;
            }
            for (u32 k = 0; k < inst.ref_count; ++k) {
                const u32 r = stock_row_of.at(in.refs[inst.first_ref + k].bake_id);
                plan.spans.push_back({stock.meshes[r].bake_id, row_first[r], stock.meshes[r].count});
            }
        } else {
            const ChartJob& job = jobs[job_of[i]];
            chart.set = static_cast<i16>(job.set);
            chart.new_chart = true;
            for (u32 k = 0; k < job.refs.size(); ++k) {
                const u32 ref_index = job.refs[k];
                const BakeMesh& mesh = in.meshes[in.refs[ref_index].mesh];
                const std::vector<Vec2>& src = job.source[k];
                std::vector<const Island*> rect_of(job.islands[k].count);
                for (const Island& is : job.parts) {
                    if (is.ref == ref_index) rect_of[is.island] = &is;
                }
                std::vector<Vec2> uv(mesh.vertex_count);
                std::vector<u8> done(mesh.vertex_count);
                const auto& island_of = job.islands[k].island_of_triangle;
                for (std::size_t t = 0; t < island_of.size(); ++t) {
                    if (island_of[t] == kNoIndex) continue;
                    const Island& is = *rect_of[island_of[t]];
                    for (u32 c = 0; c < 3; ++c) {
                        const u32 v = mesh.indices[3 * t + c];
                        if (done[v]) continue;
                        done[v] = 1;
                        uv[v] = {(static_cast<f32>(is.x) + 0.5f + (src[v].x - is.lo.x) * is.scale) / static_cast<f32>(kA),
                                 (static_cast<f32>(is.y) + 0.5f + (src[v].y - is.lo.y) * is.scale) / static_cast<f32>(kA)};
                    }
                }
                const u32 first = static_cast<u32>(plan.pool.size());
                for (const Vec2& p : uv) plan.pool.push_back(pack_uv(p));
                const MeshSpan span{in.refs[ref_index].bake_id, first, mesh.vertex_count};
                plan.spans.push_back(span);
                plan.meshes_rows.push_back(span);
            }
            for (const Island& is : job.parts) {
                plan.new_islands.push_back({inst.actor, is.ref, is.island, static_cast<u16>(job.set), is.x, is.y,
                                            static_cast<u16>(is.w), static_cast<u16>(is.h)});
            }
        }
        chart.span_count = static_cast<u32>(plan.spans.size()) - chart.first_span;
    }
    std::sort(plan.meshes_rows.begin(), plan.meshes_rows.end(),
              [](const MeshSpan& a, const MeshSpan& b) { return signed_id(a.bake_id) < signed_id(b.bake_id); });
    for (std::size_t r = 1; r < plan.meshes_rows.size(); ++r) {
        if (plan.meshes_rows[r].bake_id == plan.meshes_rows[r - 1].bake_id) {
            const u64 shared = plan.meshes_rows[r].bake_id;
            std::string props;
            for (const BakeInstance& inst : in.instances) {
                const u32 end = std::min<u32>(inst.first_ref + inst.ref_count, static_cast<u32>(in.refs.size()));
                for (u32 ref = inst.first_ref; ref < end; ++ref) {
                    if (in.refs[ref].bake_id != shared) continue;
                    char nodeid[24];
                    std::snprintf(nodeid, sizeof nodeid, "0x%016llX", static_cast<unsigned long long>(inst.nodeid));
                    props += (props.empty() ? "" : " and ") + std::string(nodeid);
                    break;
                }
            }
            return std::vector<Diagnostic>{blocking("BAKE.CHART.DUPLICATE_BAKE_ID",
                                                    "props " + props + " share one lightmap id, because their names hash alike; "
                                                    "rename the added one (its name sets its lightmap id), then bake again")};
        }
    }

    for (u32 i = 0; i < in.instances.size(); ++i) {
        const i16 set = plan.instances[i].set;
        if ((in.instances[i].flags & kReceiver) == 0 || set < 0 || static_cast<u32>(set) >= plan.set_count) continue;
        const u8 k = instance_gi_slices(in, in.instances[i]);
        if (k != plan.set_slices[static_cast<u32>(set)]) {
            return std::vector<Diagnostic>{blocking("BAKE.CHART.GI_SLICES",
                                                    "a prop whose shaders read the GI lightmap as " + std::to_string(k) + " slices per set "
                                                    "keeps its chart in a " + std::to_string(plan.set_slices[static_cast<u32>(set)])
                                                    + "-slice lightmap set; give it a material whose shader matches the level",
                                                    actor_name(in.instances[i].actor))};
        }
    }

    bool identity = jobs.empty() && plan.pool == stock.pool && plan.meshes_rows.size() == stock.meshes.size();
    for (std::size_t r = 0; identity && r < stock.meshes.size(); ++r) {
        const auto& a = plan.meshes_rows[r];
        const auto& b = stock.meshes[r];
        identity = a.bake_id == b.bake_id && a.first == b.first && a.count == b.count;
    }
    for (u32 i = 0; identity && i < in.instances.size(); ++i) identity = plan.instances[i].set == in.instances[i].stock_set;
    plan.identity = identity;
    const u32 backdrop_first = static_cast<u32>(plan.pool.size());
    for (const u32 s : backdrop_spans) plan.spans[s].first += backdrop_first;
    plan.pool.insert(plan.pool.end(), backdrop_pool.begin(), backdrop_pool.end());
    return plan;
}

StockChartMetrics measure_stock_charts(const BakeInputs& in) {
    const StockLayout& stock = in.stock;
    std::unordered_map<u64, u32> row_of;
    row_of.reserve(stock.meshes.size());
    for (u32 r = 0; r < stock.meshes.size(); ++r) row_of.emplace(stock.meshes[r].bake_id, r);
    const auto stock_row = [&](const MeshRef& ref) -> const StockLayout::Row* {
        if (ref.uv != UvSource::StockSpan || ref.mesh >= in.meshes.size()) return nullptr;
        const auto it = row_of.find(ref.bake_id);
        if (it == row_of.end()) return nullptr;
        const StockLayout::Row& row = stock.meshes[it->second];
        if (row.count != in.meshes[ref.mesh].vertex_count || static_cast<u64>(row.first) + row.count > stock.pool.size()) return nullptr;
        return &row;
    };

    StockChartMetrics out;
    std::vector<std::pair<f32, double>> samples;   // (density, world area)
    u32 set_count = stock.set_count;
    for (const BakeInstance& inst : in.instances) {
        if (inst.stock_set < 0) continue;
        set_count = std::max(set_count, static_cast<u32>(inst.stock_set) + 1);
        for (u32 k = 0; k < inst.ref_count && inst.first_ref + k < in.refs.size(); ++k) {
            const MeshRef& ref = in.refs[inst.first_ref + k];
            const StockLayout::Row* row = stock_row(ref);
            if (!row) continue;
            const BakeMesh& mesh = in.meshes[ref.mesh];
            if (mesh.positions.size() < mesh.vertex_count) continue;
            // Areas at the pose the chart was made for, so moving or scaling a prop does not move the measure.
            const Vec3 cs = inst.chart_scale;
            const auto at_chart = [&](u32 v) { return Vec3{mesh.positions[v].x * cs.x, mesh.positions[v].y * cs.y, mesh.positions[v].z * cs.z}; };
            double world = 0.0, texel = 0.0;
            for (std::size_t t = 0; t + 2 < mesh.indices.size(); t += 3) {
                const u32 a = mesh.indices[t], b = mesh.indices[t + 1], c = mesh.indices[t + 2];
                if (a >= row->count || b >= row->count || c >= row->count) continue;
                world += triangle_area(at_chart(a), at_chart(b), at_chart(c));
                texel += uv_triangle_area(unpack_lightuv(stock.pool[row->first + a]), unpack_lightuv(stock.pool[row->first + b]),
                                 unpack_lightuv(stock.pool[row->first + c]));
            }
            if (world > 0.0 && texel > 0.0) {
                samples.emplace_back(static_cast<f32>(std::sqrt(texel * kA * kA / world)), world);
            }
        }
    }
    out.rows_measured = static_cast<u32>(samples.size());
    if (!samples.empty()) {
        std::sort(samples.begin(), samples.end());
        double total = 0.0;
        for (const auto& s : samples) total += s.second;
        const auto quantile = [&](double q) {
            double acc = 0.0;
            for (const auto& s : samples) {
                acc += s.second;
                if (acc >= q * total) return s.first;
            }
            return samples.back().first;
        };
        out.texels_per_metre = quantile(0.5);
        out.texels_per_metre_p10 = quantile(0.1);
        out.texels_per_metre_p90 = quantile(0.9);
    }

    // Gaps: per set, label every texel with the instance whose chart touches it.
    out.gap_histogram.assign(kGapSearch + 1, 0);
    std::vector<u32> min_gap(in.instances.size(), kGapSearch + 1);
    std::vector<u8> overlapping(in.instances.size());   // written per set, and an instance is in one set
    for_each_set(set_count, [&](u32 set) {
        Label label;
        std::vector<u32> members;
        for (u32 i = 0; i < in.instances.size(); ++i) {
            if (in.instances[i].stock_set == static_cast<i16>(set)) members.push_back(i);
        }
        const auto for_each_texel = [&](u32 i, auto&& visit) {
            const BakeInstance& inst = in.instances[i];
            for (u32 k = 0; k < inst.ref_count && inst.first_ref + k < in.refs.size(); ++k) {
                const MeshRef& ref = in.refs[inst.first_ref + k];
                const StockLayout::Row* row = stock_row(ref);
                if (!row) continue;
                const u32* uv = stock.pool.data() + row->first;
                raster_mesh(in.meshes[ref.mesh], row->count, [&](u32 v) { return unpack_lightuv(uv[v]); }, visit);
            }
        };
        for (u32 i : members) {
            for_each_texel(i, [&](u32 x, u32 y) {
                u32& o = label.owner[static_cast<std::size_t>(y) * kA + x];
                if (o == kEmpty || o == i) {
                    o = i;
                } else {
                    if (o != kShared) overlapping[o] = 1;
                    overlapping[i] = 1;
                    o = kShared;
                }
            });
        }
        for (u32 i : members) {
            for_each_texel(i, [&](u32 x, u32 y) {
                if (min_gap[i] == 0) return;
                const u32 d = label.distance_to_other(x, y, i, std::min(min_gap[i], kGapSearch));
                if (d <= kGapSearch) min_gap[i] = std::min(min_gap[i], d - 1);
            });
        }
    });
    for (u32 i = 0; i < in.instances.size(); ++i) {
        if (in.instances[i].stock_set < 0 || in.instances[i].ref_count == 0) continue;
        if (overlapping[i]) {
            ++out.charts_overlapping;
            continue;
        }
        ++out.gap_histogram[std::min(min_gap[i], kGapSearch)];
    }
    u32 best = 0;
    for (u32 g = 1; g < kGapSearch; ++g) {
        if (out.gap_histogram[g] > out.gap_histogram[best]) best = g;
    }
    out.pad_texels = best;
    return out;
}

ChartPlanCheck check_chart_plan(const BakeInputs& in, const ChartPlan& plan) {
    ChartPlanCheck out;
    if (plan.instances.size() != in.instances.size()) {
        out.instances_mismatched = 1;
        return out;
    }
    std::unordered_map<u64, u32> row_of, stock_row_of;
    row_of.reserve(plan.meshes_rows.size());
    stock_row_of.reserve(in.stock.meshes.size());
    for (u32 r = 0; r < in.stock.meshes.size(); ++r) stock_row_of.emplace(in.stock.meshes[r].bake_id, r);
    for (u32 r = 0; r < plan.meshes_rows.size(); ++r) {
        if (r > 0 && signed_id(plan.meshes_rows[r - 1].bake_id) >= signed_id(plan.meshes_rows[r].bake_id)) ++out.rows_unsorted_or_duplicate;
        row_of.emplace(plan.meshes_rows[r].bake_id, r);
    }

    // Per instance, the (mesh, span) pairs it draws with; a new chart's spans also carry the island of
    // each triangle, from the source UVs, and a label per island unique within the level.
    struct Drawn { u32 mesh; u32 first; u32 count; UvIslands islands; u32 first_label; };
    u32 next_label = static_cast<u32>(in.instances.size());
    std::vector<std::vector<Drawn>> drawn(in.instances.size());
    for (u32 i = 0; i < in.instances.size(); ++i) {
        const InstanceChart& chart = plan.instances[i];
        const BakeInstance& inst = in.instances[i];
        if (static_cast<u64>(chart.first_span) + chart.span_count > plan.spans.size()) {
            ++out.spans_without_row;
            continue;
        }
        if (chart.new_chart && (chart.set < 0 || static_cast<u32>(chart.set) >= plan.set_count)) ++out.sets_out_of_range;
        for (u32 s = chart.first_span; s < chart.first_span + chart.span_count; ++s) {
            const MeshSpan& span = plan.spans[s];
            const auto it = row_of.find(span.bake_id);
            if (it == row_of.end() || plan.meshes_rows[it->second].first != span.first || plan.meshes_rows[it->second].count != span.count) {
                ++out.spans_without_row;
                continue;
            }
            if (static_cast<u64>(span.first) + span.count > plan.pool.size()) {
                ++out.spans_out_of_pool;
                continue;
            }
            const MeshRef* ref = nullptr;
            for (u32 k = 0; k < inst.ref_count && inst.first_ref + k < in.refs.size(); ++k) {
                if (in.refs[inst.first_ref + k].bake_id == span.bake_id) ref = &in.refs[inst.first_ref + k];
            }
            if (!ref || ref->mesh >= in.meshes.size()) {
                ++out.spans_without_row;
                continue;
            }
            const BakeMesh& mesh = in.meshes[ref->mesh];
            if (span.count != mesh.vertex_count) {
                ++(chart.new_chart ? out.rows_count_mismatch : out.stock_rows_count_mismatch);
            }
            Drawn d{ref->mesh, span.first, span.count, {}, kNoIndex};
            if (chart.new_chart) {
                std::vector<Vec2> source;
                if (ref->uv == UvSource::StockSpan) {
                    const auto stock_row = stock_row_of.find(ref->bake_id);
                    if (stock_row != stock_row_of.end()) {
                        const auto& row = in.stock.meshes[stock_row->second];
                        if (static_cast<u64>(row.first) + row.count <= in.stock.pool.size()) source = pool_uvs(in.stock.pool, row.first, row.count);
                    }
                } else {
                    source = ref->source_uv;
                }
                // The plan unfolds a mesh whose UVs it cannot pack (not numbers, or not one per vertex).
                const auto finite = [](Vec2 uv) { return std::isfinite(uv.x) && std::isfinite(uv.y); };
                if ((ref->uv != UvSource::StockSpan || !source.empty())
                    && (source.size() != mesh.vertex_count || !std::all_of(source.begin(), source.end(), finite)))
                    source = unfolded_lightmap_uvs(mesh, inst.world);
                if (source.size() != span.count) {
                    ++out.new_rows_without_source;
                    continue;
                }
                d.islands = uv_islands(mesh.indices, source);
                d.first_label = next_label;
                next_label += d.islands.count;
            }
            drawn[i].push_back(std::move(d));
        }
    }

    const u32 pad = in.stock.pad_texels;
    struct SetCounts { u32 stock_overlap{}, new_overlap{}, inside_pad{}; };
    std::vector<SetCounts> per_set(plan.set_count);
    for_each_set(plan.set_count, [&](u32 set) {
        std::vector<u32> kept, fresh;
        for (u32 i = 0; i < in.instances.size(); ++i) {
            if (plan.instances[i].set == static_cast<i16>(set) && !drawn[i].empty()) (plan.instances[i].new_chart ? fresh : kept).push_back(i);
        }
        if (fresh.empty() && kept.empty()) return;
        SetCounts& n = per_set[set];
        Label label;
        const auto for_each_texel = [&](u32 i, auto&& visit) {
            for (const Drawn& d : drawn[i]) {
                const u32* uv = plan.pool.data() + d.first;
                raster_mesh(in.meshes[d.mesh], d.count, [&](u32 v) { return unpack_lightuv(uv[v]); }, visit);
            }
        };
        for (u32 i : kept) {
            for_each_texel(i, [&](u32 x, u32 y) {
                u32& o = label.owner[static_cast<std::size_t>(y) * kA + x];
                if (o != kEmpty && o != i) ++n.stock_overlap;
                if (o == kEmpty) o = i;
            });
        }
        // visit(label, x, y) over every island texel of a new chart.
        const auto for_each_island_texel = [&](u32 i, auto&& visit) {
            for (const Drawn& d : drawn[i]) {
                const u32* uv = plan.pool.data() + d.first;
                const auto& idx = in.meshes[d.mesh].indices;
                for (std::size_t t = 0; t < d.islands.island_of_triangle.size(); ++t) {
                    const u32 is = d.islands.island_of_triangle[t];
                    if (is == kNoIndex) continue;
                    const u32 lab = d.first_label + is;
                    raster_conservative(unpack_lightuv(uv[idx[3 * t]]), unpack_lightuv(uv[idx[3 * t + 1]]), unpack_lightuv(uv[idx[3 * t + 2]]),
                                        [&](u32 x, u32 y) { visit(lab, x, y); });
                }
            }
        };
        for (u32 i : fresh) {
            for_each_island_texel(i, [&](u32 lab, u32 x, u32 y) {
                u32& o = label.owner[static_cast<std::size_t>(y) * kA + x];
                if (o != kEmpty && o != lab) ++n.new_overlap;
                if (o == kEmpty) o = lab;
            });
        }
        if (pad == 0) return;
        for (u32 i : fresh) {
            for_each_island_texel(i, [&](u32 lab, u32 x, u32 y) {
                if (label.at(x, y) == lab && label.distance_to_other(x, y, lab, pad) <= pad) ++n.inside_pad;
            });
        }
    });
    for (const SetCounts& n : per_set) {
        out.stock_texels_overlapping += n.stock_overlap;
        out.new_texels_overlapping += n.new_overlap;
        out.new_texels_inside_pad += n.inside_pad;
    }
    return out;
}

namespace {
constexpr std::string_view kShaderReasonLead = "its material ";
}  // namespace

std::vector<UnbakedObject> unbaked_in_game(const BakeInputs& in, const ChartPlan* plan) {
    std::vector<UnbakedObject> out;
    const bool plan_parallel = plan != nullptr && plan->instances.size() == in.instances.size();
    for (std::size_t i = 0; i < in.instances.size(); ++i) {
        const BakeInstance& inst = in.instances[i];
        if ((inst.flags & kReceiver) == 0) continue;
        u64 no_gi_material = 0;
        bool reads_gi = false, uvless = false;
        const u32 refs_end = std::min<u32>(inst.first_ref + inst.ref_count, static_cast<u32>(in.refs.size()));
        for (u32 r = inst.first_ref; r < refs_end; ++r) {
            const MeshRef& ref = in.refs[r];
            if (ref.mesh >= in.meshes.size()) continue;
            const BakeMesh& mesh = in.meshes[ref.mesh];
            uvless = uvless || (ref.uv == UvSource::None && mesh.reads_lightmap);
            for (const MaterialRange& range : mesh.ranges) {
                if (range.index_count == 0 || range.material >= in.materials.size()) continue;
                const BakeMaterial& m = in.materials[range.material];
                if (m.gi_slices != 0) reads_gi = true;
                // Glass and decals light nothing behind them either way, and a glowing element draws its emission.
                else if (m.shader_known && !m.shader_glows && !passes_light(m) && no_gi_material == 0) no_gi_material = m.resource;
            }
        }
        if (no_gi_material != 0 && (inst.flags & kNewInstance) == 0) no_gi_material = 0;
        if (no_gi_material != 0) out.push_back({inst.actor, inst.nodeid, UnbakedWhy::ShaderReadsNoGi, no_gi_material});
        else if (!reads_gi) continue;
        else if (uvless) out.push_back({inst.actor, inst.nodeid, UnbakedWhy::NoLightmapUv, 0});
        else if (plan_parallel && plan->instances[i].set < 0) out.push_back({inst.actor, inst.nodeid, UnbakedWhy::NotCharted, 0});
    }
    return out;
}

std::vector<Diagnostic> unbaked_in_game_warnings(const BakeInputs& in, const ChartPlan& plan) {
    std::vector<Diagnostic> out;
    for (const UnbakedObject& o : unbaked_in_game(in, &plan)) {
        char subject[24];
        std::snprintf(subject, sizeof subject, "0x%016llX", static_cast<unsigned long long>(o.nodeid));
        out.push_back({Severity::Warning, kUnbakedInGameCode, unbaked_reason(o), subject, {}});
    }
    return out;
}

bool unbaked_for_shader(std::string_view message) {
    return message.starts_with(kShaderReasonLead) || message.find(std::string(" because ").append(kShaderReasonLead)) != std::string_view::npos;
}

std::string unbaked_reason(const UnbakedObject& o) {
    switch (o.why) {
    case UnbakedWhy::ShaderReadsNoGi: {
        char name[24];
        std::snprintf(name, sizeof name, "0x%016llX", static_cast<unsigned long long>(o.material));
        return std::string(kShaderReasonLead) + name + " draws with a game shader that never reads the lightmap (the editor's bake "
               "lights it, the game does not); give it a Lit material";
    }
    case UnbakedWhy::NoLightmapUv:
        return "one of its meshes has no lightmap UVs, so the bake made no lightmap for it; re-import the model with a UV1 set, "
               "or with none so the importer generates one";
    case UnbakedWhy::NotCharted:
        return "there was no room for it in the lightmap; delete or shrink some objects and bake again";
    }
    return {};
}

}  // namespace echo::bakes
