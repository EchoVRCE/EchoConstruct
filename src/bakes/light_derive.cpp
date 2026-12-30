#include <echo/bakes/light_derive.hpp>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <limits>
#include <map>
#include <numeric>
#include <tuple>
#include <type_traits>

namespace echo::bakes {
namespace {

constexpr double kLum[3] = {0.2126, 0.7152, 0.0722};
constexpr u32 kNone = 0xFFFFFFFFu;
constexpr u32 kMinFootprint = 20;     // held-out texels a light must reach to be judged at all
constexpr u32 kMinRegionTexels = 5;   // A2: a chart with fewer is not a region
constexpr double kAltShare = 0.05;    // an alternative joins the guard when it carries this share of stock there
constexpr int kSweeps = 300;
constexpr double kRefineFinest = 1.0 / 16;   // the position search stops below this share of refine_m
const double kNaN = std::numeric_limits<double>::quiet_NaN();

double lum(const double c[3]) { return kLum[0] * c[0] + kLum[1] * c[1] + kLum[2] * c[2]; }
double lum(const f32 c[3]) { return kLum[0] * c[0] + kLum[1] * c[1] + kLum[2] * c[2]; }
double lum(const std::array<double, 3>& c) { return lum(c.data()); }

std::string fmt(const char* f, auto... args) {
    char buf[512];
    std::snprintf(buf, sizeof buf, f, args...);
    return buf;
}

// min a'Ga - 2a'b over lo <= a <= hi by projected coordinate descent; G is n x n row-major.
std::vector<double> box_qp(const std::vector<double>& G, const std::vector<double>& b, const std::vector<double>& lo,
                           const std::vector<double>& hi) {
    const std::size_t n = b.size();
    std::vector<double> a(n, 0.0);
    for (std::size_t i = 0; i < n; ++i) a[i] = std::clamp(0.0, lo[i], hi[i]);
    for (int sweep = 0; sweep < kSweeps; ++sweep) {
        double moved = 0;
        for (std::size_t i = 0; i < n; ++i) {
            const double gii = G[i * n + i];
            if (!(gii > 0)) continue;
            double g = -b[i];
            for (std::size_t j = 0; j < n; ++j) g += G[i * n + j] * a[j];
            const double next = std::clamp(a[i] - g / gii, lo[i], hi[i]);
            moved = std::max(moved, std::abs(next - a[i]) * std::sqrt(gii));
            a[i] = next;
        }
        if (moved < 1e-12) break;
    }
    return a;
}

// The fit's rows: cells of texels (one texel each when cells are off), every quantity summed over the row's texels.
struct Problem {
    std::size_t R{}, J{};
    std::vector<u8> fold;
    std::vector<u32> chart, n;
    std::vector<double> w2, stock_lum;
    std::vector<std::array<double, 3>> resid;   // stock - fitted model
    std::vector<std::array<double, 3>> model;   // the fitted model
    std::vector<std::vector<std::pair<u32, std::array<double, 3>>>> params;   // each editable param's light at its fitted weight
    std::vector<f32> col;                       // R x J x 3, the candidates' unit columns at the current positions
    std::vector<double> var;                    // R x J, the noise variance of a column's luminance there (< 0: unknown)
    double eps{};                               // log floor per texel, 1 % of the median stock luminance
    double floor_lum{};                         // kLsFloor x the median: darker texels are never deficit

    const f32* c(std::size_t r, std::size_t j) const { return &col[(r * J + j) * 3]; }
    double eps_of(std::size_t r) const { return eps * n[r]; }
};

// A column's light on one texel, the mean of its twins when it has them.
struct Hit { u32 t{}; f32 direct[3]{}, bounce[3]{}; };
struct ColumnHits {
    std::vector<Hit> hits;
    double kappa{-1};        // a texel's noise variance is kappa x its luminance; < 0: no twin to measure it
    double twin_mad_ev{};    // median |log2| between the twins where both light the texel
};

// Gram of the given columns over the rows `in(r)`, per channel, against the residual.
struct Gram {
    std::size_t n{};
    std::array<std::vector<double>, 3> G, b;
    std::array<double, 3> c0{};
};
template <class In>
Gram gram(const Problem& P, const std::vector<u32>& cols, In in) {
    Gram g;
    g.n = cols.size();
    for (int k = 0; k < 3; ++k) g.G[k].assign(g.n * g.n, 0.0), g.b[k].assign(g.n, 0.0);
    for (std::size_t r = 0; r < P.R; ++r) {
        if (!in(r)) continue;
        const double w2 = P.w2[r];
        for (int k = 0; k < 3; ++k) {
            const double res = P.resid[r][k];
            g.c0[k] += w2 * res * res;
            for (std::size_t i = 0; i < g.n; ++i) {
                const double ci = P.c(r, cols[i])[k];
                if (ci == 0) continue;
                g.b[k][i] += w2 * ci * res;
                for (std::size_t j = 0; j < g.n; ++j) g.G[k][i * g.n + j] += w2 * ci * P.c(r, cols[j])[k];
            }
        }
    }
    return g;
}
std::array<std::vector<double>, 3> nnls(const Gram& g) {
    std::array<std::vector<double>, 3> a;
    const std::vector<double> lo(g.n, 0.0), hi(g.n, 1e30);
    for (int k = 0; k < 3; ++k) a[k] = box_qp(g.G[k], g.b[k], lo, hi);
    return a;
}
// A Gram over a subset of `all`'s columns (indices into it).
Gram sub(const Gram& all, const std::vector<std::size_t>& idx) {
    Gram g;
    g.n = idx.size();
    g.c0 = all.c0;
    for (int k = 0; k < 3; ++k) {
        g.G[k].resize(g.n * g.n);
        g.b[k].resize(g.n);
        for (std::size_t i = 0; i < g.n; ++i) {
            g.b[k][i] = all.b[k][idx[i]];
            for (std::size_t j = 0; j < g.n; ++j) g.G[k][i * g.n + j] = all.G[k][idx[i] * all.n + idx[j]];
        }
    }
    return g;
}

struct Verdict {
    bool pass{};
    LsReason reason{};
    std::string detail;
    LsFoldNumbers numbers;
    u32 footprint{};
    std::array<double, 3> rgb{};
    double amp_sigma{kNaN};   // the twin noise's sigma on lum(rgb)
    // The chromaticity error the base's local hue error puts on this light's colour: the hue error on the footprint
    // charts' rows the light does not reach, times the base's light over this light's on the footprint.
    double colour_err{};
    // Likewise the luminance error the base's local error puts on this light: the base's relative luminance error on
    // those rows, times the base's light over this light's on the footprint, times the light's luminance.
    double lum_err{};
};

// The larger of the r and g chromaticity gaps; 1 when either colour is black.
double chroma_apart(const std::array<double, 3>& a, const std::array<double, 3>& b) {
    const double sa = a[0] + a[1] + a[2], sb = b[0] + b[1] + b[2];
    if (!(sa > 0) || !(sb > 0)) return 1.0;
    return std::max(std::abs(a[0] / sa - b[0] / sb), std::abs(a[1] / sa - b[1] / sb));
}

LsReason suspect_of(LsAlternative::Kind kind) {
    switch (kind) {
        case LsAlternative::Light: return LsReason::LawSuspect;
        case LsAlternative::LocalAmbient: return LsReason::AmbientSuspect;
        default: return LsReason::EmitterSuspect;
    }
}

// A unit point light's direct irradiance factor at a surface, as the bake evaluates it (before visibility).
double direct_factor(Vec3 light, f32 range, Vec3 surface, Vec3 normal) {
    BakeLight l;
    l.kind = LightKind::Point;
    l.position = light;
    l.range = l.fade_range = range;
    l.atten_exponent = 2.f;
    const double dx = light.x - surface.x, dy = light.y - surface.y, dz = light.z - surface.z;
    const double d = std::sqrt(dx * dx + dy * dy + dz * dz);
    if (!(d > 0)) return 0;
    const double cosine = std::max(0.0, (normal.x * dx + normal.y * dy + normal.z * dz) / d);
    return punctual_factor(l, surface) * cosine;
}

}  // namespace

std::vector<std::optional<u32>> mirror_partners(std::span<const Vec3> positions) {
    std::vector<std::optional<u32>> out(positions.size());
    for (u32 i = 0; i < positions.size(); ++i) {
        double best = kLsPairTol;
        for (u32 j = 0; j < positions.size(); ++j) {
            if (j == i) continue;
            const Vec3 a = positions[i], b = positions[j];
            for (const auto [sx, sz] : {std::pair{1.f, -1.f}, std::pair{-1.f, 1.f}, std::pair{-1.f, -1.f}}) {
                const double d = std::hypot(a.x * sx - b.x, a.y - b.y, a.z * sz - b.z);
                if (d < best) best = d, out[i] = j;
            }
        }
    }
    // Only mutual partners pair.
    for (u32 i = 0; i < out.size(); ++i)
        if (out[i] && out[*out[i]] != i) out[i].reset();
    return out;
}

DeriveResult derive_lights(const TagProblem& p, const ParamMap& map, const std::array<std::vector<double>, 3>& x,
                           std::span<const DeriveAlternative> alternatives, std::span<const DeriveColumn> columns,
                           std::span<const Vec3> normals, const DeriveOptions& o) {
    DeriveResult out;
    const std::size_t T = p.texels.size();
    Problem P;
    P.J = columns.size();
    if (T == 0 || P.J == 0) return out;

    std::vector<double> texel_lum(T);
    for (std::size_t t = 0; t < T; ++t) texel_lum[t] = lum(p.texels[t].stock);
    std::vector<double> sorted = texel_lum;
    std::nth_element(sorted.begin(), sorted.begin() + sorted.size() / 2, sorted.end());
    const double median = std::max(1e-9, sorted[sorted.size() / 2]);
    const double weight_floor = 0.1 * median;   // the solver's relative-error floor
    P.eps = 0.01 * median;
    P.floor_lum = kLsFloor * median;

    const auto fold_of = [&](Vec3 q) { return ls_fold({q.x + o.fold_shift.x, q.y + o.fold_shift.y, q.z + o.fold_shift.z}); };
    // Rows: a cell per fold, chart and cell_m cube; per texel when cells are off.
    std::vector<u32> row_of(T);
    if (o.cell_m > 0) {
        std::map<std::tuple<u8, u32, long long, long long, long long>, u32> index;
        for (std::size_t t = 0; t < T; ++t) {
            const SolveTexel& s = p.texels[t];
            const auto cell = [&](f32 v) { return static_cast<long long>(std::floor(v / o.cell_m)); };
            const auto key = std::tuple{fold_of(s.pos), s.chart, cell(s.pos.x), cell(s.pos.y), cell(s.pos.z)};
            row_of[t] = index.try_emplace(key, static_cast<u32>(index.size())).first->second;
        }
        P.R = index.size();
    } else {
        std::iota(row_of.begin(), row_of.end(), 0u);
        P.R = T;
    }

    std::vector<u32> column_of_source(p.sources.size(), kNone);
    std::vector<u8> role_of_source(p.sources.size(), 0);   // 0 direct, 1 bounce, 2 twin direct, 3 twin bounce
    for (u32 j = 0; j < P.J; ++j) {
        const DeriveColumn& c = columns[j];
        column_of_source[c.direct] = j, role_of_source[c.direct] = 0;
        column_of_source[c.bounce] = j, role_of_source[c.bounce] = 1;
        if (c.twin) {
            column_of_source[(*c.twin)[0]] = j, role_of_source[(*c.twin)[0]] = 2;
            column_of_source[(*c.twin)[1]] = j, role_of_source[(*c.twin)[1]] = 3;
        }
    }

    P.fold.assign(P.R, kLsFoldGap);
    P.chart.assign(P.R, 0);
    P.n.assign(P.R, 0);
    P.stock_lum.assign(P.R, 0.0);
    P.resid.assign(P.R, {});
    P.model.assign(P.R, {});
    P.params.assign(P.R, {});
    P.w2.assign(P.R, 0.0);
    std::vector<std::array<double, 3>> stock(P.R);
    std::vector<ColumnHits> hits(P.J);
    std::vector<std::vector<double>> twin_ratios(P.J);
    std::vector<double> twin_d2(P.J, 0.0), twin_m(P.J, 0.0);
    std::vector<std::map<u32, std::array<double, 2>>> twin_rows(P.J);   // per column, per row: each twin's luminance
    std::vector<std::array<std::array<f32, 3>, 4>> scratch(P.J);   // per column: direct, bounce, twin direct, twin bounce
    std::vector<u32> touched;
    std::vector<std::array<double, 3>> param_light(map.params);
    std::vector<u32> params_touched;
    // Texels in row order, so each row's param lights merge in one pass.
    std::vector<u32> by_row(T);
    std::iota(by_row.begin(), by_row.end(), 0u);
    std::stable_sort(by_row.begin(), by_row.end(), [&](u32 a, u32 b) { return row_of[a] < row_of[b]; });
    for (std::size_t i = 0; i < T; ++i) {
        const u32 t = by_row[i];
        const u32 r = row_of[t];
        const SolveTexel& s = p.texels[t];
        P.fold[r] = fold_of(s.pos);
        P.chart[r] = s.chart;
        ++P.n[r];
        for (int k = 0; k < 3; ++k) stock[r][k] += s.stock[k];
        for (u32 e = s.first; e < s.first + s.count; ++e) {
            const TagEntry& en = p.entries[e];
            if (const u32 j = column_of_source[en.source]; j != kNone) {
                if (std::find(touched.begin(), touched.end(), j) == touched.end()) touched.push_back(j), scratch[j] = {};
                for (int k = 0; k < 3; ++k) scratch[j][role_of_source[en.source]][k] += en.rgb[k];
            } else if (const u32 q = map.param_of_source[en.source]; q != kNone) {
                if (std::find(params_touched.begin(), params_touched.end(), q) == params_touched.end())
                    params_touched.push_back(q), param_light[q] = {};
                for (int k = 0; k < 3; ++k) {
                    param_light[q][k] += x[k][q] * en.rgb[k];
                    P.model[r][k] += x[k][q] * en.rgb[k];
                }
            }
        }
        for (const u32 j : touched) {
            const auto& sc = scratch[j];
            const bool twin = columns[j].twin.has_value();
            Hit h{static_cast<u32>(t)};
            for (int k = 0; k < 3; ++k) {
                h.direct[k] = twin && o.average_twins ? 0.5f * (sc[0][k] + sc[2][k]) : sc[0][k];
                h.bounce[k] = twin && o.average_twins ? 0.5f * (sc[1][k] + sc[3][k]) : sc[1][k];
            }
            hits[j].hits.push_back(h);
            if (twin) {
                const double l1 = lum(sc[0].data()) + lum(sc[1].data()), l2 = lum(sc[2].data()) + lum(sc[3].data());
                twin_d2[j] += (l1 - l2) * (l1 - l2);
                twin_m[j] += 0.5 * (l1 + l2);
                if (l1 > 0 && l2 > 0) twin_ratios[j].push_back(std::abs(std::log2(l1 / l2)));
                auto& tr = twin_rows[j][r];
                tr[0] += l1, tr[1] += l2;
            }
        }
        touched.clear();
        const bool row_ends = i + 1 == T || row_of[by_row[i + 1]] != r;
        if (row_ends) {
            for (const u32 q : params_touched) P.params[r].push_back({q, param_light[q]});
            params_touched.clear();
        }
    }
    for (std::size_t r = 0; r < P.R; ++r) {
        for (int k = 0; k < 3; ++k) P.resid[r][k] = stock[r][k] - P.model[r][k];
        P.stock_lum[r] = lum(stock[r]);
        // By the larger of stock and model, the weighted residual stays within 1 on both sides like the gates' log
        // error; by stock alone an over-lit texel (model 7x stock weighs -6) outpulls every deficit texel. A cell
        // weighs as its texels would.
        const double w = 1.0 / std::max({P.stock_lum[r], o.weight_by_stock_only ? 0.0 : lum(P.model[r]), weight_floor * P.n[r]});
        P.w2[r] = P.n[r] * w * w;
    }
    // A single light's texel noise: var = kappa x luminance, kappa from the twins (E (l1 - l2)^2 = 2 var).
    const double var_scale = o.average_twins ? 0.5 : 1.0;
    for (u32 j = 0; j < P.J; ++j) {
        if (!columns[j].twin || !(twin_m[j] > 0)) continue;
        hits[j].kappa = twin_d2[j] / (2 * twin_m[j]);
        auto& v = twin_ratios[j];
        if (!v.empty()) {
            std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end());
            hits[j].twin_mad_ev = v[v.size() / 2];
        }
        // The noise the gates see: on each row the light reaches (its mean >= kLsReachShare of stock), the twins' log ratio.
        std::vector<double> row_ratios;
        for (const auto& [r, l] : twin_rows[j])
            if (l[0] > 0 && l[1] > 0 && 0.5 * (l[0] + l[1]) >= kLsReachShare * P.stock_lum[r]) row_ratios.push_back(std::abs(std::log2(l[0] / l[1])));
        double row_mad = kNaN;
        if (!row_ratios.empty()) {
            std::nth_element(row_ratios.begin(), row_ratios.begin() + row_ratios.size() / 2, row_ratios.end());
            row_mad = row_ratios[row_ratios.size() / 2];
        }
        out.trace.push_back(fmt("column %u twins: median |log2 ratio| %.3f EV over %zu texels; %.3f EV over the %zu rows it reaches at unit "
                                "intensity; kappa %.4g",
                                j, hits[j].twin_mad_ev, v.size(), row_mad, row_ratios.size(), hits[j].kappa));
    }
    out.trace.push_back(fmt("%zu texels in %zu rows (cells %.2f m), positions refined within %.2f m, noise z %.1f", T, P.R, o.cell_m,
                            normals.size() == T ? o.refine_m : 0.0, o.noise_z));

    const bool can_move = o.refine_m > 0 && normals.size() == T;
    // Fills `at_row(r, rgb, var)` with column j's light, its site moved to `at` (direct light re-weighted per texel by
    // the moved light's distance term and cosine; bounce kept).
    const auto column_at = [&](u32 j, Vec3 at, auto&& at_row) {
        const DeriveColumn& c = columns[j];
        const bool moved = at.x != c.pos.x || at.y != c.pos.y || at.z != c.pos.z;
        for (const Hit& h : hits[j].hits) {
            double ratio = 1;
            if (moved) {
                const Vec3 surface = p.texels[h.t].pos;
                const double from = direct_factor(c.pos, c.range, surface, normals[h.t]);
                if (from > 0) ratio = direct_factor(at, c.range, surface, normals[h.t]) / from;
            }
            double rgb[3];
            for (int k = 0; k < 3; ++k) rgb[k] = h.direct[k] * ratio + h.bounce[k];
            at_row(row_of[h.t], rgb, hits[j].kappa >= 0 ? hits[j].kappa * var_scale * lum(rgb) : -1.0);
        }
    };
    // How much of the residual on rows `in(r)` column j at `at` explains, at its best amplitude per channel.
    std::vector<std::array<double, 3>> acc(P.R);
    std::vector<u8> acc_used(P.R, 0);
    std::vector<u32> acc_rows;
    const auto explained = [&](u32 j, Vec3 at, auto&& in) {
        column_at(j, at, [&](u32 r, const double rgb[3], double) {
            if (!acc_used[r]) acc_used[r] = 1, acc[r] = {}, acc_rows.push_back(r);
            for (int k = 0; k < 3; ++k) acc[r][k] += rgb[k];
        });
        double b[3]{}, G[3]{};
        for (const u32 r : acc_rows) {
            acc_used[r] = 0;
            if (!in(r)) continue;
            for (int k = 0; k < 3; ++k) b[k] += P.w2[r] * acc[r][k] * P.resid[r][k], G[k] += P.w2[r] * acc[r][k] * acc[r][k];
        }
        acc_rows.clear();
        double gain = 0;
        for (int k = 0; k < 3; ++k)
            if (b[k] > 0 && G[k] > 0) gain += kLum[k] * b[k] * b[k] / G[k];
        return gain;
    };
    // Pattern search within refine_m of the site, axis steps halving down to kRefineFinest of it.
    const auto refine = [&](u32 j, auto&& in) {
        const Vec3 site = columns[j].pos;
        if (!can_move || !(columns[j].range > 0)) return site;
        Vec3 best = site;
        double best_gain = explained(j, site, in);
        for (double step = 0.5 * o.refine_m; step >= kRefineFinest * o.refine_m;) {
            Vec3 next = best;
            double next_gain = best_gain;
            for (int axis = 0; axis < 3; ++axis)
                for (const double sign : {-1.0, 1.0}) {
                    Vec3 q = best;
                    f32& v = axis == 0 ? q.x : axis == 1 ? q.y : q.z;
                    const f32 from = axis == 0 ? site.x : axis == 1 ? site.y : site.z;
                    v = static_cast<f32>(v + sign * step);
                    if (std::abs(v - from) > o.refine_m + 1e-6) continue;
                    if (const double g = explained(j, q, in); g > next_gain) next = q, next_gain = g;
                }
            if (next_gain > best_gain * (1 + 1e-9)) best = next, best_gain = next_gain;
            else step *= 0.5;
        }
        return best;
    };
    std::vector<Vec3> positions(P.J);
    const auto place = [&](auto&& in, const char* scope) {
        for (u32 j = 0; j < P.J; ++j) {
            positions[j] = refine(j, in);
            const Vec3 s = columns[j].pos, q = positions[j];
            if (const double d = std::hypot(q.x - s.x, q.y - s.y, q.z - s.z); d > 0)
                out.trace.push_back(fmt("%s: column %u moves %.2f m to (%.2f, %.2f, %.2f)", scope, j, d, q.x, q.y, q.z));
        }
        P.col.assign(P.R * P.J * 3, 0.f);
        P.var.assign(P.R * P.J, 0.0);
        for (u32 j = 0; j < P.J; ++j)
            column_at(j, positions[j], [&](u32 r, const double rgb[3], double v) {
                for (int k = 0; k < 3; ++k) P.col[(r * P.J + j) * 3 + k] += static_cast<f32>(rgb[k]);
                double& slot = P.var[r * P.J + j];
                slot = v < 0 || slot < 0 ? -1.0 : slot + v;
            });
    };

    const auto log_err = [&](std::size_t r, const std::array<double, 3>& m) {
        return std::log2(std::max(lum(m), P.eps_of(r)) / std::max(P.stock_lum[r], P.eps_of(r)));
    };
    const bool noise_on = o.noise_z > 0;

    std::array<std::map<u32, Verdict>, 2> verdicts;   // per held-out fold, per column
    std::vector<u32> chart_slot(P.R);                 // each row's chart, numbered densely
    std::size_t chart_count = 0;
    {
        std::map<u32, u32> slot;
        for (std::size_t r = 0; r < P.R; ++r) chart_slot[r] = slot.try_emplace(P.chart[r], static_cast<u32>(slot.size())).first->second;
        chart_count = slot.size();
    }
    for (u8 fit = kLsFoldA; fit <= kLsFoldB; ++fit) {
        const u8 held = o.hold_out ? static_cast<u8>(1 - fit) : fit;
        const char* name = held == kLsFoldA ? "A" : "B";
        place([&](std::size_t r) { return P.fold[r] == fit; }, held == kLsFoldA ? "fold A held out" : "fold B held out");
        std::vector<u32> all_cols(P.J);
        std::iota(all_cols.begin(), all_cols.end(), 0u);
        const Gram train = gram(P, all_cols, [&](std::size_t r) { return P.fold[r] == fit; });

        std::vector<std::size_t> held_rows;
        std::vector<double> deficit_e;   // per held row, its starting deficit energy (0 unless a deficit row)
        double deficit = 0;
        for (std::size_t r = 0; r < P.R; ++r) {
            if (P.fold[r] != held) continue;
            double e = 0;
            if (P.stock_lum[r] >= P.floor_lum * P.n[r] && std::log2(P.stock_lum[r] / std::max(lum(P.model[r]), P.eps_of(r))) >= kLsDeficitEv)
                for (int k = 0; k < 3; ++k) e += kLum[k] * P.w2[r] * P.resid[r][k] * P.resid[r][k];
            held_rows.push_back(r);
            deficit_e.push_back(e);
            deficit += e;
        }
        out.starting_deficit[held] = deficit;

        const auto row_sse = [&](std::size_t r, const std::vector<std::size_t>& cols, const std::array<std::vector<double>, 3>& a) {
            double e = 0;
            for (int k = 0; k < 3; ++k) {
                double res = P.resid[r][k];
                for (std::size_t i = 0; i < cols.size(); ++i) res -= a[k][i] * P.c(r, cols[i])[k];
                e += kLum[k] * P.w2[r] * res * res;
            }
            return e;
        };

        // Greedy by held-out gain. The stop rule is per candidate: inside its own held-out footprint the pick must
        // remove kLsStopGain of the deficit energy there, and outside it the held-out SSE may not rise by more.
        std::vector<std::size_t> chosen;
        std::array<std::vector<double>, 3> chosen_amp;
        std::vector<double> current_e(held_rows.size());
        for (std::size_t h = 0; h < held_rows.size(); ++h) current_e[h] = row_sse(held_rows[h], chosen, chosen_amp);
        double current = 0;
        for (const double e : current_e) current += e;
        out.trace.push_back(fmt("fold %s held out: starting deficit %.5g, SSE %.5g", name, deficit, current));

        // The stop rule's outside rise is taken against A2's local base: per chart, the model scaled by
        // min(1, stock / model) on the chart's rows none of the trial's lights reaches, in any fold. Lights only add, so
        // over-light there is the model's own error, and a true light is not charged for it.
        std::vector<double> chart_stock(chart_count), chart_model(chart_count), row_scale(P.R, 1.0);
        std::vector<u32> chart_n(chart_count);
        const auto reached = [&](std::size_t r, const std::vector<std::size_t>& cols, const std::array<std::vector<double>, 3>& a) {
            for (std::size_t i = 0; i < cols.size(); ++i) {
                const f32* c = P.c(r, cols[i]);
                const double l[3] = {a[0][i] * c[0], a[1][i] * c[1], a[2][i] * c[2]};
                if (lum(l) >= kLsReachShare * std::max(P.stock_lum[r], P.eps_of(r))) return true;
            }
            return false;
        };
        // Fits `cols` on the training fold and leaves each row's base scale in row_scale.
        const auto fit_and_scale = [&](const std::vector<std::size_t>& cols) {
            const std::array<std::vector<double>, 3> a = nnls(sub(train, cols));
            if (o.stop_fixed) return a;
            std::fill(chart_stock.begin(), chart_stock.end(), 0.0);
            std::fill(chart_model.begin(), chart_model.end(), 0.0);
            std::fill(chart_n.begin(), chart_n.end(), 0u);
            for (std::size_t r = 0; r < P.R; ++r) {
                if (reached(r, cols, a)) continue;
                const u32 s = chart_slot[r];
                chart_stock[s] += P.stock_lum[r], chart_model[s] += lum(P.model[r]), chart_n[s] += P.n[r];
            }
            for (std::size_t r = 0; r < P.R; ++r) {
                const u32 s = chart_slot[r];
                row_scale[r] = chart_n[s] >= kMinRegionTexels && chart_stock[s] > 0 ? std::min(1.0, chart_stock[s] / chart_model[s]) : 1.0;
            }
            return a;
        };
        // Row r's SSE with its model scaled by `scale`.
        const auto row_sse_based = [&](std::size_t r, const std::vector<std::size_t>& cols, const std::array<std::vector<double>, 3>& a, double scale) {
            double e = 0;
            for (int k = 0; k < 3; ++k) {
                double res = P.resid[r][k] + (1 - scale) * P.model[r][k];
                for (std::size_t i = 0; i < cols.size(); ++i) res -= a[k][i] * P.c(r, cols[i])[k];
                e += kLum[k] * P.w2[r] * res * res;
            }
            return e;
        };
        struct Trial { std::size_t column; double inside_gain, local_deficit, outside_rise, outside_rise_fixed, total_gain, amp_lum; u32 footprint; };
        while (true) {
            std::optional<Trial> best, nearest;   // nearest: the best total gain, passing or not, for the trace
            u32 unlit = 0;
            for (std::size_t j = 0; j < P.J; ++j) {
                if (std::find(chosen.begin(), chosen.end(), j) != chosen.end()) continue;
                std::vector<std::size_t> trial = chosen;
                trial.push_back(j);
                const std::array<std::vector<double>, 3> a = fit_and_scale(trial);
                const double aj[3] = {a[0].back(), a[1].back(), a[2].back()};
                if (!(lum(aj) > 0)) { ++unlit; continue; }
                Trial tr{j, 0, 0, 0, 0, 0, lum(aj), 0};
                for (std::size_t h = 0; h < held_rows.size(); ++h) {
                    const std::size_t r = held_rows[h];
                    const f32* cj = P.c(r, j);
                    const double l[3] = {aj[0] * cj[0], aj[1] * cj[1], aj[2] * cj[2]};
                    const bool inside = lum(l) >= kLsReachShare * std::max(P.stock_lum[r], P.eps_of(r));
                    const bool touched_row = inside || cj[0] != 0 || cj[1] != 0 || cj[2] != 0 || !chosen.empty();
                    if (!touched_row) continue;
                    const double change = current_e[h] - row_sse(r, trial, a), scale = row_scale[r];
                    if (inside) tr.inside_gain += change, tr.local_deficit += deficit_e[h], tr.footprint += P.n[r];
                    else {
                        tr.outside_rise_fixed -= change;
                        tr.outside_rise -= scale < 1 ? row_sse_based(r, chosen, chosen_amp, scale) - row_sse_based(r, trial, a, scale) : change;
                    }
                }
                tr.total_gain = tr.inside_gain - tr.outside_rise;
                if (!nearest || tr.total_gain > nearest->total_gain) nearest = tr;
                const bool passes = tr.local_deficit > 0 && tr.inside_gain >= kLsStopGain * tr.local_deficit &&
                                    tr.outside_rise <= kLsStopGain * tr.local_deficit && tr.total_gain > 0;
                if (passes && (!best || tr.total_gain > best->total_gain)) best = tr;
            }
            if (!best) {
                if (!nearest)
                    out.trace.push_back(fmt("fold %s: stop, every column gets no light on the training fold (%u)", name, unlit));
                else
                    out.trace.push_back(fmt("fold %s: stop, nothing passes; nearest column %zu: amplitude %.4g, footprint %u, inside gain %.4g "
                                            "of local deficit %.4g (needs %.0f %%), outside rise %.4g (%.4g on the model as is); %u columns unlit on the training fold",
                                            name, nearest->column, nearest->amp_lum, nearest->footprint, nearest->inside_gain,
                                            nearest->local_deficit, kLsStopGain * 100, nearest->outside_rise, nearest->outside_rise_fixed, unlit));
                break;
            }
            if (chosen.size() == kLsRunaway) {
                out.rejected.push_back({static_cast<u32>(best->column), LsReason::Runaway, "a 33rd pick"});
                out.trace.push_back(fmt("fold %s: LS.RUNAWAY", name));
                break;
            }
            chosen.push_back(best->column);
            chosen_amp = nnls(sub(train, chosen));
            double next = 0;
            for (std::size_t h = 0; h < held_rows.size(); ++h) next += current_e[h] = row_sse(held_rows[h], chosen, chosen_amp);
            out.trace.push_back(fmt("fold %s: pick column %zu, footprint %u, inside gain %.4g = %.1f %% of its local deficit %.4g, outside rise "
                                    "%.4g (%.4g on the model as is); held-out SSE %.5g -> %.5g",
                                    name, best->column, best->footprint, best->inside_gain, 100 * best->inside_gain / best->local_deficit,
                                    best->local_deficit, best->outside_rise, best->outside_rise_fixed, current, next));
            current = next;
        }
        const std::array<std::vector<double>, 3> amp = nnls(sub(train, chosen));
        std::vector<std::array<double, 3>> pick_rgb(chosen.size());
        for (std::size_t i = 0; i < chosen.size(); ++i)
            for (int k = 0; k < 3; ++k) pick_rgb[i][k] = amp[k][i];

        for (std::size_t i = 0; i < chosen.size(); ++i) {
            const std::size_t j = chosen[i];
            Verdict v;
            v.rgb = pick_rgb[i];
            const auto others = [&](std::size_t r, int k) {
                double s = 0;
                for (std::size_t q = 0; q < chosen.size(); ++q)
                    if (q != i) s += pick_rgb[q][k] * P.c(r, chosen[q])[k];
                return s;
            };
            const auto light = [&](std::size_t r, int k) { return pick_rgb[i][k] * P.c(r, j)[k]; };
            const auto light_lum = [&](std::size_t r) {
                const double l[3] = {light(r, 0), light(r, 1), light(r, 2)};
                return lum(l);
            };
            const auto lit = [&](std::size_t r) { return light_lum(r) >= kLsReachShare * std::max(P.stock_lum[r], P.eps_of(r)); };
            // The noise variance of this light's luminance on row r (< 0: unknown).
            const auto light_var = [&](std::size_t r) {
                const double unit = lum(P.c(r, j)), v_unit = P.var[r * P.J + j];
                if (v_unit < 0) return -1.0;
                return unit > 0 ? (light_lum(r) / unit) * (light_lum(r) / unit) * v_unit : 0.0;
            };
            {   // The amplitude's noise: lum(a) ~ sum w2 c res / sum w2 c^2, its column perturbed by the twin noise.
                double s = 0, s2 = 0;
                bool known = true;
                for (std::size_t r = 0; r < P.R && known; ++r) {
                    if (P.fold[r] != fit) continue;
                    const double c_lum = lum(P.c(r, j));
                    if (c_lum == 0) continue;
                    known = P.var[r * P.J + j] >= 0;
                    s += P.w2[r] * c_lum * c_lum;
                    s2 += P.w2[r] * P.w2[r] * c_lum * c_lum * P.var[r * P.J + j];
                }
                if (known && s > 0) v.amp_sigma = lum(v.rgb) * std::sqrt(s2) / s;
            }
            // Without it: the other picks refitted on the training fold.
            std::vector<std::size_t> rest;
            for (std::size_t q = 0; q < chosen.size(); ++q)
                if (q != i) rest.push_back(chosen[q]);
            const std::array<std::vector<double>, 3> rest_amp = nnls(sub(train, rest));
            const auto without = [&](std::size_t r) {
                std::array<double, 3> m = P.model[r];
                for (std::size_t q = 0; q < rest.size(); ++q)
                    for (int k = 0; k < 3; ++k) m[k] += rest_amp[k][q] * P.c(r, rest[q])[k];
                return m;
            };

            // The joint fits A2 and A4 share: the alternatives (the model's params carrying kAltShare of stock on the
            // light's footprint) free on its training footprint, without the light and with it.
            std::vector<double> carried(alternatives.size(), 0.0);
            double stock_there = 0;
            std::vector<std::size_t> fp_train;
            for (std::size_t r = 0; r < P.R; ++r) {
                if (!(P.fold[r] == fit || P.fold[r] == held) || !lit(r)) continue;
                if (P.fold[r] == fit) fp_train.push_back(r);
                stock_there += P.stock_lum[r];
                for (const auto& [q, rgb] : P.params[r])
                    if (q < carried.size()) carried[q] += lum(rgb);
            }
            std::vector<u32> alt;
            std::vector<u32> alt_slot(alternatives.size(), kNone);
            for (u32 q = 0; q < carried.size(); ++q)
                if (carried[q] >= kAltShare * stock_there) alt_slot[q] = static_cast<u32>(alt.size()), alt.push_back(q);
            const std::size_t na = alt.size();
            // Unknowns: d_q (scale - 1) per alternative, then the light's own amplitude.
            // `fixed_light`: the light at that amplitude, not an unknown.
            const auto fit_joint = [&](bool with_light, std::array<std::vector<double>, 3>& sol, const std::array<double, 3>* fixed_light = nullptr) {
                const std::size_t m = na + (with_light ? 1 : 0);
                for (int k = 0; k < 3; ++k) {
                    std::vector<double> G(m * m, 0.0), b(m, 0.0), lo(m), hi(m);
                    for (std::size_t q = 0; q < na; ++q) lo[q] = -1.0, hi[q] = alternatives[alt[q]].scale_max - 1.0;
                    if (with_light) lo[na] = 0.0, hi[na] = 1e30;
                    std::vector<double> vec(m);
                    for (const std::size_t r : fp_train) {
                        std::fill(vec.begin(), vec.end(), 0.0);
                        for (const auto& [q, rgb] : P.params[r])
                            if (q < alt_slot.size() && alt_slot[q] != kNone) vec[alt_slot[q]] += rgb[k];
                        if (with_light) vec[na] = P.c(r, j)[k];
                        const double res = P.resid[r][k] - others(r, k) - (fixed_light ? (*fixed_light)[k] * P.c(r, j)[k] : 0.0);
                        for (std::size_t a = 0; a < m; ++a) {
                            b[a] += P.w2[r] * vec[a] * res;
                            for (std::size_t c = 0; c < m; ++c) G[a * m + c] += P.w2[r] * vec[a] * vec[c];
                        }
                    }
                    sol[k] = box_qp(G, b, lo, hi);
                }
            };
            // Row r's model under a joint fit: the fitted model, the other picks, the alternatives' moves and the light.
            const auto joint_model = [&](std::size_t r, const std::array<std::vector<double>, 3>& sol, const std::array<double, 3>& light_amp) {
                std::array<double, 3> m = P.model[r];
                for (int k = 0; k < 3; ++k) m[k] += others(r, k) + light_amp[k] * P.c(r, j)[k];
                for (const auto& [q, rgb] : P.params[r])
                    if (q < alt_slot.size() && alt_slot[q] != kNone)
                        for (int k = 0; k < 3; ++k) m[k] += sol[k][alt_slot[q]] * rgb[k];
                return m;
            };
            std::array<std::vector<double>, 3> joint, joint_light;
            fit_joint(false, joint);
            fit_joint(true, joint_light);
            const std::array<double, 3> joint_amp{joint_light[0][na], joint_light[1][na], joint_light[2][na]}, no_light{};

            // Per footprint chart, the base on its rows the light does not reach, in any fold (the base is not fitted on
            // them): stock, model and texels. Lights only add, so over-light measured there is the base's own error,
            // never this light's or another missing light's.
            struct Neighbourhood { std::array<double, 3> stock{}, model{}; u32 n{}; };
            std::map<u32, Neighbourhood> neighbourhood;
            for (std::size_t r = 0; r < P.R; ++r)
                if (P.fold[r] == held && lit(r)) neighbourhood[P.chart[r]];
            for (std::size_t r = 0; r < P.R; ++r) {
                if (lit(r)) continue;
                const auto it = neighbourhood.find(P.chart[r]);
                if (it == neighbourhood.end()) continue;
                const std::array<double, 3> m = without(r);
                for (int k = 0; k < 3; ++k) it->second.stock[k] += P.resid[r][k] + P.model[r][k], it->second.model[k] += m[k];
                it->second.n += P.n[r];
            }
            double hue_err = 0, base_err = 0;
            {
                double hue_weighted = 0, lum_weighted = 0, weight = 0;
                for (const auto& [chart, nb] : neighbourhood) {
                    const double w = lum(nb.stock);
                    if (!(w > 0) || !(lum(nb.model) > 0)) continue;
                    hue_weighted += w * chroma_apart(nb.stock, nb.model), lum_weighted += std::abs(lum(nb.model) - w), weight += w;
                }
                hue_err = weight > 0 ? hue_weighted / weight : 0.0;
                base_err = weight > 0 ? lum_weighted / weight : 0.0;
            }
            // A2's base on a chart: the model scaled down by the over-light measured on the chart's unreached rows.
            const auto base_scale = [&](u32 chart) {
                if (o.a2 != A2Base::LocalBase) return 1.0;
                const Neighbourhood& nb = neighbourhood.at(chart);
                if (nb.n < kMinRegionTexels || !(lum(nb.stock) > 0)) return 1.0;
                return std::min(1.0, lum(nb.stock) / lum(nb.model));
            };

            struct Region { double before{}, after{}, var{}, fixed_worse{}, scale{1}; u32 n{}; bool known{true}; };
            std::map<u32, Region> region;   // chart -> texel-weighted sum |e| before and after, and the after-error's noise
            double mae_b = 0, mae_a = 0, ev_b = 0, ev_a = 0, base_lum = 0, light_sum = 0;
            u32 n = 0;
            for (std::size_t r = 0; r < P.R; ++r) {
                if (P.fold[r] != held || !lit(r)) continue;
                const std::array<double, 3> b = without(r);
                std::array<double, 3> a = P.model[r];
                for (int k = 0; k < 3; ++k) a[k] += others(r, k) + light(r, k);
                const double eb = log_err(r, b), ea = log_err(r, a), nr = P.n[r];
                mae_b += nr * std::abs(eb), mae_a += nr * std::abs(ea), ev_b += nr * eb, ev_a += nr * ea;
                base_lum += lum(b), light_sum += light_lum(r);
                Region& g = region[P.chart[r]];
                g.n += P.n[r];
                g.fixed_worse += nr * (std::abs(ea) - std::abs(eb));
                g.scale = base_scale(P.chart[r]);
                std::array<double, 3> sb = b, sa = a;
                for (int k = 0; k < 3; ++k) sb[k] *= g.scale, sa[k] = g.scale * (a[k] - light(r, k)) + light(r, k);
                g.before += nr * std::abs(log_err(r, sb)), g.after += nr * std::abs(log_err(r, sa));
                if (const double lv = light_var(r); lv < 0) g.known = false;
                else {
                    const double sigma_e = std::sqrt(lv) / (std::max(lum(sa), P.eps_of(r)) * std::log(2.0));
                    g.var += nr * nr * sigma_e * sigma_e;
                }
                n += P.n[r];
            }
            v.footprint = n;
            v.colour_err = light_sum > 0 ? hue_err * base_lum / light_sum : 0.0;
            v.lum_err = light_sum > 0 ? base_err * base_lum / light_sum * lum(v.rgb) : 0.0;
            if (n < kMinFootprint) {
                v.reason = LsReason::Energy;
                v.detail = fmt("fold %s: footprint %u held-out texels (< %u)", name, n, kMinFootprint);
                verdicts[held][static_cast<u32>(j)] = v;
                continue;
            }
            v.numbers.mae_before = static_cast<f32>(mae_b / n);
            v.numbers.mae_after = static_cast<f32>(mae_a / n);
            v.numbers.ev_before = static_cast<f32>(ev_b / n);
            v.numbers.ev_after = static_cast<f32>(ev_a / n);
            const double drop = (mae_b - mae_a) / n;
            // A2: a chart regresses past kLsNoRegressEv, and (with the twin noise known) past noise_z sigmas.
            double worst = -1e30, worst_sigma = kNaN, worst_fixed = kNaN;
            u32 worst_chart = 0;
            for (const auto& [chart, g] : region) {
                if (g.n < kMinRegionTexels || o.a2 == A2Base::Off) continue;
                const double worse = (g.after - g.before) / g.n, sigma = g.known ? std::sqrt(g.var) / g.n : kNaN;
                const bool regresses = worse > kLsNoRegressEv && !(noise_on && g.known && worse <= o.noise_z * sigma);
                if (regresses && worse > worst) worst = worse, worst_chart = chart, worst_sigma = sigma, worst_fixed = g.fixed_worse / g.n;
            }
            if (drop < kLsRegionGainStops) {
                v.reason = LsReason::RegionGain;
                v.detail = fmt("fold %s: MAE %.3f -> %.3f EV over %u texels (drop < %.2f)", name, mae_b / n, mae_a / n, n, kLsRegionGainStops);
            } else if (worst > -1e29) {
                v.reason = LsReason::Regression;
                v.detail = o.a2 == A2Base::LocalBase
                               ? fmt("fold %s: chart %u is %.3f EV worse past its base's local over-light (noise sigma %.3f; %.3f on the fixed model; "
                                     "unreached rows %u texels, model / stock %.3f there)",
                                     name, worst_chart, worst, worst_sigma, worst_fixed, neighbourhood.at(worst_chart).n,
                                     lum(neighbourhood.at(worst_chart).stock) > 0 ? lum(neighbourhood.at(worst_chart).model) / lum(neighbourhood.at(worst_chart).stock) : kNaN)
                               : fmt("fold %s: chart %u is %.3f EV worse (noise sigma %.3f)", name, worst_chart, worst, worst_sigma);
            } else if (o.joint_guard) {
                // A4: the light must beat the joint fit by kLsAltMargin on its held-out footprint.
                const auto score = [&](const std::array<std::vector<double>, 3>& sol, const std::array<double, 3>& light_amp) {
                    double total = 0;
                    for (std::size_t r = 0; r < P.R; ++r) {
                        if (P.fold[r] != held || !lit(r)) continue;
                        const std::array<double, 3> m = joint_model(r, sol, light_amp);
                        for (int k = 0; k < 3; ++k) {
                            const double res = P.resid[r][k] + P.model[r][k] - m[k];
                            total += kLum[k] * P.w2[r] * res * res;
                        }
                    }
                    return total;
                };
                const double s_joint = score(joint, no_light), s_light = score(joint_light, joint_amp);
                v.numbers.sse_ratio = static_cast<f32>(s_joint > 0 ? s_light / s_joint : 1.0);
                if (!(s_light <= kLsAltMargin * s_joint)) {
                    // Name the alternative that moved the most light on the footprint.
                    std::size_t top = 0;
                    double top_v = -1;
                    for (std::size_t q = 0; q < na; ++q) {
                        const double moved = std::abs(lum(std::array<double, 3>{joint[0][q], joint[1][q], joint[2][q]})) * carried[alt[q]];
                        if (moved > top_v) top_v = moved, top = q;
                    }
                    v.reason = na ? suspect_of(alternatives[alt[top]].kind) : LsReason::AmbientSuspect;
                    v.detail = na ? fmt("fold %s: SSE(joint + light) / SSE(joint) %.3f > %.2f; %s %u scale x%.2f", name, v.numbers.sse_ratio,
                                        kLsAltMargin, std::string(ls_reason_code(v.reason)).c_str(), alternatives[alt[top]].id,
                                        1 + lum(std::array<double, 3>{joint[0][top], joint[1][top], joint[2][top]}) /
                                                (kLum[0] + kLum[1] + kLum[2]))
                                  : fmt("fold %s: SSE ratio %.3f with no alternative there", name, v.numbers.sse_ratio);
                } else {
                    v.pass = true;
                }
            } else {
                v.pass = true;
            }
            if (v.pass)
                v.detail = fmt("fold %s: MAE %.3f -> %.3f EV over %u texels, SSE ratio %.3f, luminance %.4g +- %.3g, colour error from the base %.3f", name,
                               mae_b / n, mae_a / n, n, v.numbers.sse_ratio, lum(v.rgb), v.amp_sigma, v.colour_err);
            verdicts[held][static_cast<u32>(j)] = v;
        }
    }

    // Both folds must keep a light, with agreeing intensity (past noise_z twin-noise sigmas too) and chromaticity.
    std::vector<u32> pass_both;
    std::map<u32, std::pair<Verdict, Verdict>> both;
    for (u32 j = 0; j < P.J; ++j) {
        const auto a = verdicts[kLsFoldA].find(j), b = verdicts[kLsFoldB].find(j);
        const bool in_a = a != verdicts[kLsFoldA].end(), in_b = b != verdicts[kLsFoldB].end();
        if (!in_a && !in_b) continue;
        for (const Verdict* v : {in_a ? &a->second : nullptr, in_b ? &b->second : nullptr})
            if (v) out.trace.push_back(fmt("column %u %s: %s", j, v->pass ? "passes" : std::string(ls_reason_code(v->reason)).c_str(), v->detail.c_str()));
        if (in_a && !a->second.pass) { out.rejected.push_back({j, a->second.reason, a->second.detail}); continue; }
        if (in_b && !b->second.pass) { out.rejected.push_back({j, b->second.reason, b->second.detail}); continue; }
        if (!in_a || !in_b) {
            out.rejected.push_back({j, LsReason::FoldDisagree, fmt("picked on fold %s only", in_a ? "A" : "B")});
            continue;
        }
        const auto& ra = a->second.rgb;
        const auto& rb = b->second.rgb;
        const double la = lum(ra), lb = lum(rb);
        const double chroma = chroma_apart(ra, rb);
        double tolerance = kLsFoldAgreeIntensity * 0.5 * (la + lb);
        const double sigma = std::hypot(a->second.amp_sigma, b->second.amp_sigma);
        if (noise_on && std::isfinite(sigma)) tolerance = std::max(tolerance, o.noise_z * sigma);
        // Each fold's amplitude also absorbs the base's local luminance error on its own footprint (lum_err).
        if (o.fold_base) tolerance = std::max(tolerance, a->second.lum_err + b->second.lum_err);
        // The folds test the light's luminance. Its colour is fitted on both folds: each fold's colour absorbs the
        // base's hue error on its own footprint (colour_err), so their gap measures the base, not the light.
        const bool colour_split = o.fold_chroma && chroma > kLsFoldAgreeChroma;
        if (std::abs(la - lb) > tolerance || colour_split) {
            out.rejected.push_back({j, LsReason::FoldDisagree, fmt("folds give luminance %.4g vs %.4g (noise sigma %.3g; luminance error "
                                                                   "from the base %.3g + %.3g), chromaticity apart %.3f (colour error from the base "
                                                                   "%.3f + %.3f)", la, lb, sigma, a->second.lum_err, b->second.lum_err, chroma,
                                                                   a->second.colour_err, b->second.colour_err)});
            continue;
        }
        pass_both.push_back(j);
        both[j] = {a->second, b->second};
    }

    // R2-3: a triangulated mirror pair is kept as one, luminance tied, colour per side.
    std::vector<u32> kept_cols;
    for (const u32 j : pass_both) {
        const std::optional<u32> m = columns[j].mirror;
        if (!m) { kept_cols.push_back(j); continue; }
        if (std::find(pass_both.begin(), pass_both.end(), *m) == pass_both.end()) {
            out.rejected.push_back({j, LsReason::SymmetryUnpaired, fmt("its mirror column %u is not kept", *m)});
            continue;
        }
        kept_cols.push_back(j);
    }

    // Final positions and amplitudes on every non-gap row.
    const auto non_gap = [&](std::size_t r) { return P.fold[r] != kLsFoldGap; };
    place(non_gap, "both folds");
    const Gram all = gram(P, kept_cols, non_gap);
    std::array<std::vector<double>, 3> amp = nnls(all);
    std::vector<std::array<double, 3>> rgb(kept_cols.size());
    for (std::size_t i = 0; i < kept_cols.size(); ++i)
        for (int k = 0; k < 3; ++k) rgb[i][k] = amp[k][i];
    std::vector<bool> drop(kept_cols.size(), false);
    std::vector<std::optional<u32>> pair_of(kept_cols.size());
    for (std::size_t i = 0; i < kept_cols.size(); ++i) {
        const std::optional<u32> m = columns[kept_cols[i]].mirror;
        if (!m || drop[i]) continue;
        const auto it = std::find(kept_cols.begin(), kept_cols.end(), *m);
        if (it == kept_cols.end()) continue;
        const std::size_t q = static_cast<std::size_t>(it - kept_cols.begin());
        if (q < i) continue;
        const double li = lum(rgb[i]), lq = lum(rgb[q]), mean = 0.5 * (li + lq);
        if (!(mean > 0) || std::abs(li - lq) > kLsPairLuminanceTol * mean) {
            for (const std::size_t s : {i, q}) {
                drop[s] = true;
                out.rejected.push_back({kept_cols[s], LsReason::SymmetryUnpaired,
                                        fmt("pair luminances %.4g and %.4g differ by more than %.0f %%", li, lq, kLsPairLuminanceTol * 100)});
            }
            continue;
        }
        for (int k = 0; k < 3; ++k) rgb[i][k] *= mean / li, rgb[q][k] *= mean / lq;
        pair_of[i] = static_cast<u32>(q);
        pair_of[q] = static_cast<u32>(i);
    }
    std::vector<u32> index_in_kept(kept_cols.size(), kNone);
    for (std::size_t i = 0; i < kept_cols.size(); ++i) {
        if (drop[i]) continue;
        if (!(lum(rgb[i]) > 0)) {
            out.rejected.push_back({kept_cols[i], LsReason::Energy, "the joint fit on both folds gives it no light"});
            continue;
        }
        index_in_kept[i] = static_cast<u32>(out.kept.size());
        const auto& [va, vb] = both[kept_cols[i]];
        out.kept.push_back({kept_cols[i], rgb[i], va.numbers, vb.numbers, va.footprint + vb.footprint, positions[kept_cols[i]], std::nullopt});
    }
    for (std::size_t i = 0; i < kept_cols.size(); ++i)
        if (index_in_kept[i] != kNone && pair_of[i] && index_in_kept[*pair_of[i]] != kNone)
            out.kept[index_in_kept[i]].pair = index_in_kept[*pair_of[i]];
    return out;
}

namespace {
constexpr u32 kProblemMagic = 0x32464544;   // "DEF2": columns carry twins and range; texel normals follow them
template <class T>
void put_raw(std::ofstream& f, const T& v) { f.write(reinterpret_cast<const char*>(&v), sizeof v); }
template <class T>
bool get_raw(std::ifstream& f, T& v) { return static_cast<bool>(f.read(reinterpret_cast<char*>(&v), sizeof v)); }
template <class T>
void put_vec(std::ofstream& f, const std::vector<T>& v) {
    static_assert(std::is_trivially_copyable_v<T>);
    put_raw(f, static_cast<u64>(v.size()));
    f.write(reinterpret_cast<const char*>(v.data()), static_cast<std::streamsize>(v.size() * sizeof(T)));
}
template <class T>
bool get_vec(std::ifstream& f, std::vector<T>& v) {
    u64 n = 0;
    if (!get_raw(f, n) || n > (u64{1} << 34) / sizeof(T)) return false;
    v.resize(n);
    return static_cast<bool>(f.read(reinterpret_cast<char*>(v.data()), static_cast<std::streamsize>(n * sizeof(T))));
}
struct ColumnRecord { u32 direct, bounce; Vec3 pos; u32 mirror, twin_direct, twin_bounce; f32 range; };
}  // namespace

bool save_derive_problem(const std::string& path, const DeriveProblem& d) {
    std::ofstream f(path, std::ios::binary);
    std::vector<ColumnRecord> cols;
    for (const DeriveColumn& c : d.columns)
        cols.push_back({c.direct, c.bounce, c.pos, c.mirror ? *c.mirror : kNone, c.twin ? (*c.twin)[0] : kNone, c.twin ? (*c.twin)[1] : kNone,
                        c.range});
    put_raw(f, kProblemMagic);
    put_vec(f, d.p.texels);
    put_vec(f, d.p.entries);
    put_vec(f, d.p.sources);
    put_vec(f, d.map.param_of_source);
    put_vec(f, d.map.fixed);
    put_raw(f, d.map.params);
    for (int k = 0; k < 3; ++k) put_vec(f, d.x[k]);
    put_vec(f, d.alternatives);
    put_vec(f, cols);
    put_vec(f, d.normals);
    f.close();
    return static_cast<bool>(f);
}

std::optional<DeriveProblem> load_derive_problem(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    DeriveProblem d;
    u32 magic = 0;
    std::vector<ColumnRecord> cols;
    const bool ok = get_raw(f, magic) && magic == kProblemMagic && get_vec(f, d.p.texels) && get_vec(f, d.p.entries) && get_vec(f, d.p.sources) &&
                    get_vec(f, d.map.param_of_source) && get_vec(f, d.map.fixed) && get_raw(f, d.map.params) && get_vec(f, d.x[0]) &&
                    get_vec(f, d.x[1]) && get_vec(f, d.x[2]) && get_vec(f, d.alternatives) && get_vec(f, cols) && get_vec(f, d.normals);
    if (!ok) return std::nullopt;
    for (const ColumnRecord& c : cols) {
        DeriveColumn col{c.direct, c.bounce, c.pos, c.mirror == kNone ? std::nullopt : std::optional<u32>(c.mirror), std::nullopt, c.range};
        if (c.twin_direct != kNone) col.twin = std::array<u32, 2>{c.twin_direct, c.twin_bounce};
        d.columns.push_back(col);
    }
    return d;
}

}  // namespace echo::bakes
