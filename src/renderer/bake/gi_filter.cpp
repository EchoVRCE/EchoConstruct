#include "gi_filter.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <string>
#include <thread>

namespace echo::render::bake {
namespace {

namespace gpu = bakes::gpu;
constexpr u32 kSh = 27;
constexpr u32 kRefillRings = 16;
constexpr u32 kBounceLevels = 1;      // one a-trous step (B3 5x5, sigma ~1 texel): more levels cut no in-chart HF but cost dyson its edges (BAKEINT)
constexpr f32 kMinNormalCos = 0.9f;
constexpr u32 kDirectLevels = 2;
constexpr f32 kStitchReach = 1.5f;    // texel sizes apart two edge texels may be and still meet across a seam
constexpr f32 kStitchPlane = 0.5f;    // texel sizes off its plane: a surface lying on another is not its seam
constexpr u32 kStitchEaseRings = 4;   // rings inside a stitched edge easing toward it, ring k by (n - k) / (n + 1): fewer kink the ramp
constexpr i32 kMaxStitchCells = 4;

bool surface(const gpu::Texel& t) { return t.instance != bakes::kNoIndex && t.world_size > 0.f; }
f32 dot3(const f32* a, const f32* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
f32 dist2(const f32* a, const f32* b) {
    const f32 x = a[0] - b[0], y = a[1] - b[1], z = a[2] - b[2];
    return x * x + y * y + z * z;
}
f32 luminance(const f32* rgb) { return 0.2126f * rgb[0] + 0.7152f * rgb[1] + 0.0722f * rgb[2]; }

std::string chart_dump_folder() {
    char* dir = nullptr;
    std::size_t length = 0;
    if (_dupenv_s(&dir, &length, "ECHO_BAKE_CHART_DUMP") != 0 || dir == nullptr) return {};
    std::string folder = dir;
    std::free(dir);
    return folder;
}

// bake_bind's arena plants ECHO_BAKE_MUTANT=no-inside-test: no texel is called inside geometry.
bool no_inside_test() {
    char* value = nullptr;
    std::size_t length = 0;
    if (_dupenv_s(&value, &length, "ECHO_BAKE_MUTANT") != 0 || value == nullptr) return false;
    const bool on = std::string(value) == "no-inside-test";
    std::free(value);
    return on;
}

// t continues c's surface `apart` texels away: same TLAS row, same facing, no jump in the world.
bool joins(const gpu::Texel& c, const gpu::Texel& t, f32 apart) {
    if (!surface(t) || t.instance != c.instance || dot3(c.nrm, t.nrm) < kMinNormalCos) return false;
    const f32 reach = (apart + 1.f) * 2.f * std::max(c.world_size, t.world_size);
    return dist2(c.pos, t.pos) <= reach * reach;
}

// Rows split over half the cores: the user keeps using the PC while a bake runs.
template <typename RowFn>
void for_rows(u32 size, RowFn&& row_fn) {
    const u32 workers = std::max(1u, std::thread::hardware_concurrency() / 2);
    std::vector<std::thread> pool;
    pool.reserve(workers);
    for (u32 w = 0; w < workers; ++w)
        pool.emplace_back([&row_fn, w, workers, size] {
            for (u32 y = w; y < size; y += workers) row_fn(y);
        });
    for (std::thread& t : pool) t.join();
}

// Ring by ring, each `pending` texel takes fill(texel, sources) from its joined 8-neighbours that are
// not pending; it stops pending after the whole ring, so a ring reads only the rings before it.
template <typename Fill>
u32 refill_rings(std::span<const gpu::Texel> texels, std::vector<u8>& pending, u32 size, Fill&& fill) {
    std::vector<u32> waiting;
    for (u32 t = 0; t < texels.size(); ++t)
        if (pending[t]) waiting.push_back(t);
    u32 filled = 0;
    std::vector<u32> sources, done;
    for (u32 ring = 0; ring < kRefillRings && !waiting.empty(); ++ring) {
        done.clear();
        for (const u32 t : waiting) {
            const i32 x = static_cast<i32>(t % size), y = static_cast<i32>(t / size);
            sources.clear();
            for (i32 dy = -1; dy <= 1; ++dy) {
                for (i32 dx = -1; dx <= 1; ++dx) {
                    const i32 nx = x + dx, ny = y + dy;
                    if ((dx == 0 && dy == 0) || nx < 0 || ny < 0 || nx >= static_cast<i32>(size) || ny >= static_cast<i32>(size)) continue;
                    const u32 q = static_cast<u32>(ny) * size + static_cast<u32>(nx);
                    if (!pending[q] && joins(texels[t], texels[q], dx != 0 && dy != 0 ? 1.4142f : 1.f)) sources.push_back(q);
                }
            }
            if (sources.empty()) continue;
            fill(t, sources);
            done.push_back(t);
        }
        if (done.empty()) break;
        for (const u32 t : done) pending[t] = 0;
        std::erase_if(waiting, [&pending](u32 t) { return pending[t] == 0; });
        filled += static_cast<u32>(done.size());
    }
    return filled;
}

// The bounce share: a-trous (B3 spline) stopped only by the G-buffer, so noise cannot pass for an edge.
constexpr f32 kB3[5] = {1.f / 16, 4.f / 16, 6.f / 16, 4.f / 16, 1.f / 16};

void filter_bounce(std::span<const gpu::Texel> texels, const std::vector<u8>& invalid, u32 size, std::vector<f32>& bounce) {
    std::vector<f32> next(bounce.size());
    for (u32 level = 0; level < kBounceLevels; ++level) {
        const i32 step = 1 << level;
        for_rows(size, [&](u32 y) {
            for (u32 x = 0; x < size; ++x) {
                const u32 c = y * size + x;
                f32* out = &next[u64{c} * kSh];
                if (!surface(texels[c]) || invalid[c]) {
                    std::copy_n(&bounce[u64{c} * kSh], kSh, out);
                    continue;
                }
                f32 sum[kSh] = {};
                f32 total = 0.f;
                for (i32 dy = -2; dy <= 2; ++dy) {
                    const i32 ny = static_cast<i32>(y) + dy * step;
                    if (ny < 0 || ny >= static_cast<i32>(size)) continue;
                    for (i32 dx = -2; dx <= 2; ++dx) {
                        const i32 nx = static_cast<i32>(x) + dx * step;
                        if (nx < 0 || nx >= static_cast<i32>(size)) continue;
                        const u32 q = static_cast<u32>(ny) * size + static_cast<u32>(nx);
                        if (invalid[q]) continue;
                        const f32 apart = static_cast<f32>(step) * std::sqrt(static_cast<f32>(dx * dx + dy * dy));
                        if (!joins(texels[c], texels[q], apart)) continue;
                        const f32 w = kB3[dx + 2] * kB3[dy + 2];
                        const f32* in = &bounce[u64{q} * kSh];
                        for (u32 k = 0; k < kSh; ++k) sum[k] += in[k] * w;
                        total += w;
                    }
                }
                for (u32 k = 0; k < kSh; ++k) out[k] = sum[k] / total;
            }
        });
        bounce.swap(next);
    }
}

// The emitter share: a-trous (B3 spline) over kDirectLevels, stopped by the G-buffer and by a luminance
// step measured against the two texels' own sample noise, so an emitter's sharp edge (a step of many
// sigmas) stops it while noise (a step of about one sigma) does not. `variance` is each texel's variance
// of its DC luminance; each level carries it through the squared weights, as SVGF does.
void filter_direct(std::span<const gpu::Texel> texels, const std::vector<u8>& invalid, u32 size, std::vector<f32>& direct,
                   std::vector<f32>& variance, f32 stops_scale) {
    const f32 kStops2 = kEmitterNoiseStops * kEmitterNoiseStops * stops_scale * stops_scale;
    std::vector<f32> next(direct.size()), next_variance(variance.size());
    for (u32 level = 0; level < kDirectLevels; ++level) {
        const i32 step = 1 << level;
        for_rows(size, [&](u32 y) {
            for (u32 x = 0; x < size; ++x) {
                const u32 c = y * size + x;
                f32* out = &next[u64{c} * kSh];
                if (!surface(texels[c]) || invalid[c]) {
                    std::copy_n(&direct[u64{c} * kSh], kSh, out);
                    next_variance[c] = variance[c];
                    continue;
                }
                const f32 lc = luminance(&direct[u64{c} * kSh]);
                f32 sum[kSh] = {};
                f32 total = 0.f, total_variance = 0.f;
                for (i32 dy = -2; dy <= 2; ++dy) {
                    const i32 ny = static_cast<i32>(y) + dy * step;
                    if (ny < 0 || ny >= static_cast<i32>(size)) continue;
                    for (i32 dx = -2; dx <= 2; ++dx) {
                        const i32 nx = static_cast<i32>(x) + dx * step;
                        if (nx < 0 || nx >= static_cast<i32>(size)) continue;
                        const u32 q = static_cast<u32>(ny) * size + static_cast<u32>(nx);
                        if (invalid[q]) continue;
                        const f32 apart = static_cast<f32>(step) * std::sqrt(static_cast<f32>(dx * dx + dy * dy));
                        if (!joins(texels[c], texels[q], apart)) continue;
                        const f32* in = &direct[u64{q} * kSh];
                        const f32 dl = luminance(in) - lc;
                        const f32 noise = std::max(kStops2 * (variance[c] + variance[q]), std::numeric_limits<f32>::min());
                        const f32 w = kB3[dx + 2] * kB3[dy + 2] * std::exp(-dl * dl / noise);
                        for (u32 k = 0; k < kSh; ++k) sum[k] += in[k] * w;
                        total += w;
                        total_variance += w * w * variance[q];
                    }
                }
                for (u32 k = 0; k < kSh; ++k) out[k] = sum[k] / total;
                next_variance[c] = total_variance / (total * total);
            }
        });
        direct.swap(next);
        variance.swap(next_variance);
    }
}

// Charts as the filters see them: 8-connected texels that join (same row, same facing, no jump in the world).
std::vector<u32> chart_ids(std::span<const gpu::Texel> texels, u32 size) {
    std::vector<u32> parent(texels.size());
    for (u32 t = 0; t < parent.size(); ++t) parent[t] = t;
    const auto find = [&parent](u32 t) {
        while (parent[t] != t) t = parent[t] = parent[parent[t]];
        return t;
    };
    constexpr i32 kForward[4][2] = {{1, 0}, {-1, 1}, {0, 1}, {1, 1}};
    for (u32 y = 0; y < size; ++y) {
        for (u32 x = 0; x < size; ++x) {
            const u32 c = y * size + x;
            if (!surface(texels[c])) continue;
            for (const auto& d : kForward) {
                const i32 nx = static_cast<i32>(x) + d[0], ny = static_cast<i32>(y) + d[1];
                if (nx < 0 || nx >= static_cast<i32>(size) || ny >= static_cast<i32>(size)) continue;
                const u32 q = static_cast<u32>(ny) * size + static_cast<u32>(nx);
                if (!joins(texels[c], texels[q], d[0] != 0 && d[1] != 0 ? 1.4142f : 1.f)) continue;
                const u32 a = find(c), b = find(q);
                if (a != b) parent[std::max(a, b)] = std::min(a, b);
            }
        }
    }
    for (u32 t = 0; t < parent.size(); ++t) parent[t] = find(t);
    return parent;
}

// A surface texel some 8-neighbour (or the set's border) does not join: the last texel of its chart.
bool chart_edge(std::span<const gpu::Texel> texels, u32 size, u32 c) {
    const i32 x = static_cast<i32>(c % size), y = static_cast<i32>(c / size), n = static_cast<i32>(size);
    for (i32 dy = -1; dy <= 1; ++dy) {
        for (i32 dx = -1; dx <= 1; ++dx) {
            if (dx == 0 && dy == 0) continue;
            const i32 nx = x + dx, ny = y + dy;
            if (nx < 0 || ny < 0 || nx >= n || ny >= n) return true;
            if (!joins(texels[c], texels[static_cast<u32>(ny * n + nx)], dx != 0 && dy != 0 ? 1.4142f : 1.f)) return true;
        }
    }
    return false;
}

// Texels hashed by world cell, for gathers by world position.
class WorldGrid {
public:
    WorldGrid(std::span<const gpu::Texel> texels, const std::vector<u32>& members) {
        std::vector<f32> sizes;
        sizes.reserve(members.size());
        for (const u32 t : members) sizes.push_back(texels[t].world_size);
        if (sizes.empty()) return;
        std::nth_element(sizes.begin(), sizes.begin() + sizes.size() / 2, sizes.end());
        cell_ = 2.f * sizes[sizes.size() / 2];
        entries_.reserve(members.size());
        for (const u32 t : members) entries_.push_back({key(texels[t].pos), t});
        std::sort(entries_.begin(), entries_.end(),
                  [](const Entry& a, const Entry& b) { return a.key != b.key ? a.key < b.key : a.texel < b.texel; });
    }

    // fn(texel) for every member in the cells within `reach` of `pos`; callers test the distance.
    template <typename Fn>
    void near(const f32* pos, f32 reach, Fn&& fn) const {
        if (entries_.empty()) return;
        const i64 cells = std::min<i64>(kMaxStitchCells, static_cast<i64>(std::ceil(reach / cell_)));
        const i64 cx = cell_of(pos[0]), cy = cell_of(pos[1]), cz = cell_of(pos[2]);
        for (i64 gz = cz - cells; gz <= cz + cells; ++gz) {
            for (i64 gy = cy - cells; gy <= cy + cells; ++gy) {
                for (i64 gx = cx - cells; gx <= cx + cells; ++gx) {
                    const u64 k = pack(gx, gy, gz);
                    auto it = std::lower_bound(entries_.begin(), entries_.end(), k, [](const Entry& e, u64 v) { return e.key < v; });
                    for (; it != entries_.end() && it->key == k; ++it) fn(it->texel);
                }
            }
        }
    }

private:
    struct Entry { u64 key; u32 texel; };
    i64 cell_of(f32 v) const { return static_cast<i64>(std::floor(v / cell_)); }
    static u64 pack(i64 x, i64 y, i64 z) {
        return (static_cast<u64>(x & 0x1FFFFF) << 42) | (static_cast<u64>(y & 0x1FFFFF) << 21) | static_cast<u64>(z & 0x1FFFFF);
    }
    u64 key(const f32* p) const { return pack(cell_of(p[0]), cell_of(p[1]), cell_of(p[2])); }

    std::vector<Entry> entries_;
    f32 cell_{1.f};
};

}  // namespace

GiFilterRun filter_gi(std::span<const gpu::Texel> texels, std::span<gpu::Accum> accum,
                      std::span<const gpu::DirectAccum> direct, u32 samples, u32 size, bool filter, f32 stops_scale) {
    GiFilterRun run;
    const u64 n = texels.size();
    run.invalid.assign(n, 0);
    const f32 limit = no_inside_test() ? std::numeric_limits<f32>::infinity() : kInsideShare * static_cast<f32>(samples);
    std::atomic<u32> inside{0}, rims{0};
    run.sided.assign(texels.begin(), texels.end());
    parallel_spans(n, [&](u64 begin, u64 end) {
        u32 found = 0, rim = 0;
        for (u64 t = begin; t < end; ++t) {
            if (!surface(texels[t])) continue;
            if (centre_outside(texels[t])) {
                run.invalid[t] = 1;
                ++rim;
            } else if (direct[t].back_hits > limit) {
                run.sided[t].instance |= 0x80000000u;
                ++found;
            }
        }
        inside += found;
        rims += rim;
    });
    run.inside = inside.load();
    run.rims = rims.load();
    if (run.rims == 0 && !filter) return run;

    std::vector<f32> emitted(n * kSh), bounce(n * kSh), emitted_variance(n);
    parallel_spans(n, [&](u64 begin, u64 end) {
        for (u64 t = begin; t < end; ++t) {
            if (!surface(texels[t])) continue;
            // The variance of a sum of `samples` draws: n (E[v^2] - E[v]^2).
            const double lum = direct[t].dc_lum;
            emitted_variance[t] = static_cast<f32>(std::max(0.0, direct[t].dc_lum_sq - lum * lum / static_cast<double>(samples)));
            for (u32 k = 0; k < kSh; ++k) {
                emitted[t * kSh + k] = direct[t].sh[k];
                bounce[t * kSh + k] = accum[t].sh[k] - direct[t].sh[k];
            }
        }
    });
    std::vector<u8> refill = run.invalid;
    run.refilled = refill_rings(texels, refill, size, [&](u32 t, const std::vector<u32>& from) {
        const f32 share = 1.f / static_cast<f32>(from.size());
        f32 v = 0.f;
        for (const u32 q : from) v += emitted_variance[q];
        emitted_variance[t] = v * share;
        for (u32 k = 0; k < kSh; ++k) {
            f32 e = 0.f, b = 0.f;
            for (const u32 q : from) {
                e += emitted[u64{q} * kSh + k];
                b += bounce[u64{q} * kSh + k];
            }
            emitted[u64{t} * kSh + k] = e * share;
            bounce[u64{t} * kSh + k] = b * share;
        }
    });
    if (filter) {
        filter_bounce(run.sided, refill, size, bounce);
        filter_direct(run.sided, refill, size, emitted, emitted_variance, stops_scale);
        run.emitter_variance = emitted_variance;
        run.emitter_lum.resize(n);
        parallel_spans(n, [&](u64 begin, u64 end) {
            for (u64 t = begin; t < end; ++t) run.emitter_lum[t] = luminance(&emitted[t * kSh]);
        });
    }
    parallel_spans(n, [&](u64 begin, u64 end) {
        for (u64 t = begin; t < end; ++t) {
            // Unfiltered, only refilled texels change, so the rest keep their bytes.
            if (!surface(texels[t]) || refill[t] || (!filter && !run.invalid[t])) continue;
            for (u32 k = 0; k < kSh; ++k) accum[t].sh[k] = emitted[t * kSh + k] + bounce[t * kSh + k];
        }
    });
    return run;
}

std::vector<f32> gi_dump_luminance(std::span<const gpu::Accum> accum) {
    std::vector<f32> lum;
    if (chart_dump_folder().empty()) return lum;
    lum.resize(accum.size());
    for (u64 t = 0; t < accum.size(); ++t) lum[t] = luminance(accum[t].sh);
    return lum;
}

void dump_gi_filter(u32 set, std::span<const f32> before, std::span<const gpu::Accum> after, std::span<const gpu::DirectAccum> direct,
                    const GiFilterRun& run, u32 samples) {
    const std::string folder = chart_dump_folder();
    if (folder.empty() || before.size() != after.size() || direct.size() != after.size() || run.invalid.size() != after.size()) return;
    std::vector<f32> rows(after.size() * 5);
    for (u64 t = 0; t < after.size(); ++t) {
        rows[t * 5] = direct[t].back_hits / static_cast<f32>(std::max(samples, 1u));
        rows[t * 5 + 1] = before[t];
        rows[t * 5 + 2] = luminance(after[t].sh);
        rows[t * 5 + 3] = run.invalid[t] ? 1.f : 0.f;
        rows[t * 5 + 4] = luminance(direct[t].sh);
    }
    std::ofstream(folder + "/gi_" + std::to_string(set) + ".bin", std::ios::binary)
        .write(reinterpret_cast<const char*>(rows.data()), static_cast<std::streamsize>(rows.size() * sizeof(f32)));
}

void dump_chart_labels(u32 set, std::span<const gpu::Texel> texels) {
    const std::string folder = chart_dump_folder(), name = std::to_string(set) + ".bin";
    if (folder.empty()) return;
    std::vector<u32> rows(texels.size());
    std::vector<std::int8_t> normals(texels.size() * 3);
    for (u64 t = 0; t < texels.size(); ++t) {
        rows[t] = texels[t].instance;
        for (u32 k = 0; k < 3; ++k) normals[t * 3 + k] = static_cast<std::int8_t>(std::lround(std::clamp(texels[t].nrm[k], -1.f, 1.f) * 127.f));
    }
    std::ofstream out(folder + "/charts_" + name, std::ios::binary);
    out.write(reinterpret_cast<const char*>(rows.data()), static_cast<std::streamsize>(rows.size() * sizeof(u32)));
    out.write(reinterpret_cast<const char*>(normals.data()), static_cast<std::streamsize>(normals.size()));
    std::vector<f32> where(texels.size() * 4);
    for (u64 t = 0; t < texels.size(); ++t) {
        std::copy_n(texels[t].pos, 3, &where[t * 4]);
        where[t * 4 + 3] = texels[t].world_size;
    }
    std::ofstream(folder + "/texels_" + name, std::ios::binary)
        .write(reinterpret_cast<const char*>(where.data()), static_cast<std::streamsize>(where.size() * sizeof(f32)));
}

void refill_u8(std::span<const gpu::Texel> texels, std::span<const u8> invalid, u32 size, std::span<u8> plane, u32 stride) {
    std::vector<u8> pending(invalid.begin(), invalid.end());
    refill_rings(texels, pending, size, [&](u32 t, const std::vector<u32>& from) {
        for (u32 c = 0; c < stride; ++c) {
            u32 sum = 0;
            for (const u32 q : from) sum += plane[u64{q} * stride + c];
            plane[u64{t} * stride + c] = static_cast<u8>((sum + from.size() / 2) / from.size());
        }
    });
}

void smooth_shadow_edges(std::span<const gpu::Texel> texels, u32 size, std::span<u8> plane) {
    const std::vector<u8> src(plane.begin(), plane.end());
    const i32 n = static_cast<i32>(size);
    for_rows(size, [&](u32 y) {
        for (i32 x = 0; x < n; ++x) {
            const u32 c = y * size + static_cast<u32>(x);
            if (!surface(texels[c])) continue;
            u32 sum = 0, weight = 0;
            for (i32 dy = -1; dy <= 1; ++dy) {
                for (i32 dx = -1; dx <= 1; ++dx) {
                    const i32 nx = x + dx, ny = static_cast<i32>(y) + dy;
                    if (nx < 0 || ny < 0 || nx >= n || ny >= n) continue;
                    const u32 q = static_cast<u32>(ny) * size + static_cast<u32>(nx);
                    if (!surface(texels[q]) || texels[q].instance != texels[c].instance) continue;
                    const u32 w = (dx == 0 ? 2u : 1u) * (dy == 0 ? 2u : 1u);
                    sum += w * src[q];
                    weight += w;
                }
            }
            plane[c] = static_cast<u8>((sum + weight / 2) / weight);
        }
    });
}

SeamStitchRun stitch_seams(std::span<const gpu::Texel> texels, u32 size, std::span<f32> values, u32 planes) {
    SeamStitchRun run;
    const u64 n = u64{size} * size, plane = n * 4;
    if (texels.size() != n || values.size() != plane * planes) return run;
    const std::vector<u32> chart = chart_ids(texels, size);
    std::vector<u8> edge(n);
    parallel_spans(n, [&](u64 begin, u64 end) {
        for (u64 t = begin; t < end; ++t) edge[t] = surface(texels[t]) && chart_edge(texels, size, static_cast<u32>(t));
    });
    std::vector<u32> edges;
    for (u32 t = 0; t < n; ++t)
        if (edge[t]) edges.push_back(t);
    run.edge_texels = static_cast<u32>(edges.size());
    const WorldGrid grid(texels, edges);

    // ring[t]: 1 for a stitched edge texel, k + 2 for the k-th ring eased toward it.
    std::vector<u8> ring(n);
    std::vector<f32> out(values.begin(), values.end());
    const u32 channels = planes * 4;

    // Each side of the seam (each chart met) is one estimate, its edge texels weighted by distance; the texel
    // takes the plain mean of the sides, so the texels facing each other across the seam take the same value.
    struct Side { u32 chart; f32 total; std::vector<f32> sum; };
    for_rows(size, [&](u32 y) {
        std::vector<Side> sides;
        for (u32 x = 0; x < size; ++x) {
            const u32 c = y * size + x;
            if (!edge[c]) continue;
            const gpu::Texel& ct = texels[c];
            u32 met = 0;
            grid.near(ct.pos, 2.f * kStitchReach * ct.world_size, [&](u32 q) {   // 2x: a coarser partner reaches farther
                const gpu::Texel& qt = texels[q];
                const f32 size_cq = std::max(ct.world_size, qt.world_size), reach = kStitchReach * size_cq;
                const f32 d2 = dist2(ct.pos, qt.pos);
                if (d2 > reach * reach || dot3(ct.nrm, qt.nrm) < kMinNormalCos) return;
                const f32 off[3] = {qt.pos[0] - ct.pos[0], qt.pos[1] - ct.pos[1], qt.pos[2] - ct.pos[2]};
                if (std::abs(dot3(off, ct.nrm)) > kStitchPlane * size_cq) return;
                auto side = std::find_if(sides.begin(), sides.begin() + met, [&](const Side& s) { return s.chart == chart[q]; });
                if (side == sides.begin() + met) {
                    if (met == sides.size()) sides.push_back({0, 0.f, std::vector<f32>(channels)});
                    side = sides.begin() + met++;
                    side->chart = chart[q];
                    side->total = 0.f;
                    std::fill(side->sum.begin(), side->sum.end(), 0.f);
                }
                const f32 sigma = 0.5f * reach, w = std::exp(-d2 / (2.f * sigma * sigma));
                for (u32 p = 0; p < planes; ++p)
                    for (u32 ch = 0; ch < 4; ++ch) side->sum[p * 4 + ch] += w * values[p * plane + u64{q} * 4 + ch];
                side->total += w;
            });
            if (met < 2) continue;
            for (u32 p = 0; p < planes; ++p) {
                for (u32 ch = 0; ch < 4; ++ch) {
                    f32 v = 0.f;
                    for (u32 k = 0; k < met; ++k) v += sides[k].sum[p * 4 + ch] / sides[k].total;
                    out[p * plane + u64{c} * 4 + ch] = v / static_cast<f32>(met);
                }
            }
            ring[c] = 1;
        }
    });
    for (const u32 t : edges) run.stitched += ring[t];

    std::vector<std::vector<u32>> done_rows(size);
    for (u32 step = 0; step < kStitchEaseRings; ++step) {
        const f32 ease = static_cast<f32>(kStitchEaseRings - step) / static_cast<f32>(kStitchEaseRings + 1);
        for_rows(size, [&](u32 y) {
            std::vector<u32>& done = done_rows[y];
            done.clear();
            std::vector<u32> sources;
            for (u32 x = 0; x < size; ++x) {
                const u32 t = y * size + x;
                if (ring[t] || !surface(texels[t])) continue;
                sources.clear();
                for (i32 dy = -1; dy <= 1; ++dy) {
                    for (i32 dx = -1; dx <= 1; ++dx) {
                        const i32 nx = static_cast<i32>(x) + dx, ny = static_cast<i32>(y) + dy;
                        if ((dx == 0 && dy == 0) || nx < 0 || ny < 0 || nx >= static_cast<i32>(size) || ny >= static_cast<i32>(size)) continue;
                        const u32 q = static_cast<u32>(ny) * size + static_cast<u32>(nx);
                        if (ring[q] == step + 1 && joins(texels[t], texels[q], dx != 0 && dy != 0 ? 1.4142f : 1.f)) sources.push_back(q);
                    }
                }
                if (sources.empty()) continue;
                const f32 share = 1.f / static_cast<f32>(sources.size());
                for (u32 p = 0; p < planes; ++p) {
                    for (u32 ch = 0; ch < 4; ++ch) {
                        f32 toward = 0.f;
                        for (const u32 q : sources) toward += out[p * plane + u64{q} * 4 + ch];
                        f32& v = out[p * plane + u64{t} * 4 + ch];
                        v += ease * (toward * share - v);
                    }
                }
                done.push_back(t);
            }
        });
        for (const std::vector<u32>& done : done_rows)
            for (const u32 t : done) ring[t] = static_cast<u8>(step + 2);
    }
    std::copy(out.begin(), out.end(), values.begin());
    return run;
}

}  // namespace echo::render::bake
