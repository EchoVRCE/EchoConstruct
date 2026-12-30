#include <echo/bakes/light_solve.hpp>

#include <algorithm>
#include <cmath>
#include <functional>
#include <limits>
#include <map>
#include <numeric>
#include <random>
#include <unordered_map>

namespace echo::bakes {
namespace {

constexpr double kLum[3] = {0.2126, 0.7152, 0.0722};
constexpr u32 kNone = 0xFFFFFFFFu;

double lum(const f32 c[3]) { return kLum[0] * c[0] + kLum[1] * c[1] + kLum[2] * c[2]; }
double grey(const std::array<double, 3>& x) { return (kLum[0] * x[0] + kLum[1] * x[1] + kLum[2] * x[2]) / (kLum[0] + kLum[1] + kLum[2]); }

u32 fold_of(u32 chart, u32 folds) {
    u64 h = (u64{chart} + 0x9E3779B97F4A7C15ull) * 0xBF58476D1CE4E5B9ull;
    h ^= h >> 31;
    return static_cast<u32>(h % folds);
}

// Charts in candidate order: chart -> its candidates.
std::unordered_map<u32, std::vector<u32>> by_chart(std::span<const u32> chart_of) {
    std::unordered_map<u32, std::vector<u32>> out;
    for (u32 i = 0; i < chart_of.size(); ++i) out[chart_of[i]].push_back(i);
    return out;
}

struct Normal {
    std::vector<double> g;   // n x n
    std::vector<double> c;   // n
    std::vector<double> diag_scale;
    std::vector<double> a;   // n: unweighted sum of each param's channel (its energy at weight 1)
    double s{};              // unweighted sum of stock's channel
};

// sum over `use`d texels of w^2 a a^T and w^2 a b, for channel ch.
Normal normal_equations(const TagProblem& p, const ParamMap& m, int ch, const std::vector<u8>& use, const std::vector<double>& weight) {
    const u32 n = m.params;
    Normal out{std::vector<double>(u64{n} * n, 0.0), std::vector<double>(n, 0.0), {}, std::vector<double>(n, 0.0), 0.0};
    std::vector<double> row(n, 0.0);
    std::vector<u8> marked(n, 0);
    std::vector<u32> touched;
    for (std::size_t t = 0; t < p.texels.size(); ++t) {
        if (!use[t]) continue;
        const SolveTexel& x = p.texels[t];
        const double w = weight[t];
        touched.clear();
        for (u32 e = x.first; e < x.first + x.count; ++e) {
            const u32 k = m.param_of_source[p.entries[e].source];
            if (k == kNone) continue;
            if (!marked[k]) {
                marked[k] = 1;
                touched.push_back(k);
            }
            row[k] += p.entries[e].rgb[ch] * w;
            out.a[k] += p.entries[e].rgb[ch];
        }
        out.s += x.stock[ch];
        const double b = x.stock[ch] * w;
        for (const u32 i : touched) {
            out.c[i] += row[i] * b;
            for (const u32 j : touched) out.g[u64{i} * n + j] += row[i] * row[j];
        }
        for (const u32 i : touched) row[i] = 0.0, marked[i] = 0;
    }
    return out;
}

// min x'Gx - 2c'x + ridge |x - 1|^2 over x >= 0, the fixed entries held, by projected coordinate descent.
std::vector<double> nnls_gram(const Normal& ne, const std::vector<double>& fixed, u32 sweeps,
                              const std::vector<double>* start = nullptr) {
    const std::size_t n = ne.c.size();
    std::vector<double> x = start ? *start : std::vector<double>(n, 1.0);
    double trace = 0.0;
    for (std::size_t i = 0; i < n; ++i) trace += ne.g[i * n + i];
    const double ridge = 1e-7 * trace / std::max<std::size_t>(n, 1);
    for (std::size_t i = 0; i < n; ++i)
        if (!std::isnan(fixed[i])) x[i] = fixed[i];
    // Params no texel sees keep 1 (the ridge's pull) and couple to nothing: sweep only the seen ones.
    std::vector<std::size_t> seen;
    for (std::size_t i = 0; i < n; ++i)
        if (ne.g[i * n + i] > 0.0) seen.push_back(i);
    for (u32 sweep = 0; sweep < sweeps; ++sweep) {
        double moved = 0.0, size = 0.0;
        for (const std::size_t i : seen) {
            if (!std::isnan(fixed[i])) continue;
            const double gii = ne.g[i * n + i] + ridge;
            double grad = ne.c[i] + ridge;
            const double* gi = &ne.g[i * n];
            for (const std::size_t j : seen) grad -= gi[j] * x[j];
            grad -= ridge * x[i];
            const double next = std::max(0.0, x[i] + grad / gii);
            moved = std::max(moved, std::abs(next - x[i]));
            size = std::max(size, std::abs(next));
            x[i] = next;
        }
        if (moved <= 1e-7 * std::max(size, 1e-12)) break;
    }
    return x;
}

// The relative-error fit alone sits low in total energy (bright texels give way to the many dim ones), so the
// channel's summed energy is held to stock's: a'x = s by a Lagrange shift of c, solved for its multiplier by
// regula falsi (a'x falls monotonically as the shift grows).
std::vector<double> nnls_energy(const Normal& ne, const std::vector<double>& fixed, u32 sweeps) {
    std::vector<double> x = nnls_gram(ne, fixed, sweeps);
    const auto energy = [&](const std::vector<double>& v) {
        double e = 0.0;
        for (std::size_t i = 0; i < v.size(); ++i) e += ne.a[i] * v[i];
        return e;
    };
    double a_max = 0.0, c_max = 0.0;
    for (std::size_t i = 0; i < ne.a.size(); ++i)
        if (std::isnan(fixed[i])) a_max = std::max(a_max, ne.a[i]), c_max = std::max(c_max, std::abs(ne.c[i]));
    if (ne.s <= 0.0 || a_max <= 0.0) return x;
    const double tol = 1e-4 * ne.s;
    Normal shifted = ne;
    const auto solve_at = [&](double mu, const std::vector<double>& from) {
        for (std::size_t i = 0; i < ne.c.size(); ++i) shifted.c[i] = ne.c[i] - mu * ne.a[i];
        return nnls_gram(shifted, fixed, sweeps, &from);
    };
    double lo = 0.0, f_lo = energy(x) - ne.s;   // f falls as mu grows
    if (std::abs(f_lo) <= tol) return x;
    double step = (f_lo < 0 ? -1.0 : 1.0) * std::max(c_max, 1e-30) / a_max;
    double hi = step;
    std::vector<double> x_hi = solve_at(hi, x);
    double f_hi = energy(x_hi) - ne.s;
    for (int grow = 0; grow < 60 && (f_hi > 0) == (f_lo > 0); ++grow) {
        lo = hi, f_lo = f_hi, x = x_hi;
        step *= 2.0;
        hi += step;
        x_hi = solve_at(hi, x);
        f_hi = energy(x_hi) - ne.s;
    }
    if ((f_hi > 0) == (f_lo > 0)) return x_hi;   // unreachable (held entries alone exceed stock): closest end
    int side = 0;
    for (int it = 0; it < 60; ++it) {
        const double mu = (lo * f_hi - hi * f_lo) / (f_hi - f_lo);
        std::vector<double> xm = solve_at(mu, std::abs(f_lo) < std::abs(f_hi) ? x : x_hi);
        const double fm = energy(xm) - ne.s;
        if (std::abs(fm) <= tol) return xm;
        if ((fm > 0) == (f_lo > 0)) {
            lo = mu, f_lo = fm, x = std::move(xm);
            if (side == -1) f_hi *= 0.5;
            side = -1;
        } else {
            hi = mu, f_hi = fm, x_hi = std::move(xm);
            if (side == 1) f_lo *= 0.5;
            side = 1;
        }
    }
    return std::abs(f_lo) < std::abs(f_hi) ? x : x_hi;
}

FitScore score(const TagProblem& p, const ParamMap& m, const std::array<std::vector<double>, 3>* per_fold_x,
               const std::vector<std::array<std::vector<double>, 3>>& folds_x, u32 folds, double eps, bool held_out) {
    FitScore s;
    double model_sum = 0.0, stock_sum = 0.0, mad = 0.0;
    for (std::size_t t = 0; t < p.texels.size(); ++t) {
        const SolveTexel& x = p.texels[t];
        const std::array<std::vector<double>, 3>& w = held_out ? folds_x[fold_of(x.chart, folds)] : *per_fold_x;
        f32 model[3];
        for (int c = 0; c < 3; ++c) model[c] = static_cast<f32>(predict(p, m, w[c], t, c));
        const double lm = lum(model), ls = lum(x.stock);
        model_sum += lm;
        stock_sum += ls;
        mad += std::abs(std::log((std::max(lm, 0.0) + eps) / (ls + eps)));   // negative light (fade_range < range) counts as dark
        ++s.texels;
    }
    s.mad_ln = s.texels ? mad / s.texels : 0.0;
    s.energy_ln = stock_sum > 0 && model_sum > 0 ? std::log(model_sum / stock_sum) : 0.0;
    return s;
}

}  // namespace

std::vector<u32> pick_samples(std::span<const u32> chart_of, const SolveSampling& o, u64 seed) {
    std::vector<u32> out;
    if (o.full) {
        out.resize(chart_of.size());
        std::iota(out.begin(), out.end(), 0u);
        return out;
    }
    std::mt19937_64 rng(seed);
    std::vector<u8> picked(chart_of.size(), 0);
    std::vector<std::pair<u32, std::vector<u32>>> charts;
    for (auto& [chart, list] : by_chart(chart_of)) charts.emplace_back(chart, std::move(list));
    std::sort(charts.begin(), charts.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    for (auto& [chart, list] : charts) {
        const std::size_t take = std::min<std::size_t>(o.per_chart, list.size());
        for (std::size_t i = 0; i < take; ++i) {
            std::swap(list[i], list[i + rng() % (list.size() - i)]);
            picked[list[i]] = 1;
        }
    }
    std::size_t count = std::count(picked.begin(), picked.end(), u8{1});
    std::vector<u32> rest;
    for (u32 i = 0; i < chart_of.size(); ++i)
        if (!picked[i]) rest.push_back(i);
    for (std::size_t i = 0; i < rest.size() && count < o.total; ++i, ++count) {
        std::swap(rest[i], rest[i + rng() % (rest.size() - i)]);
        picked[rest[i]] = 1;
    }
    for (u32 i = 0; i < chart_of.size(); ++i)
        if (picked[i]) out.push_back(i);
    return out;
}

std::vector<u32> densify_samples(std::span<const u32> chart_of, std::span<const u32> picked,
                                 const std::vector<std::vector<u32>>& reached, const SolveSampling& o, u64 seed) {
    std::mt19937_64 rng(seed ^ 0xD1B54A32D192ED03ull);
    std::vector<u8> taken(chart_of.size(), 0);
    for (const u32 i : picked) taken[i] = 1;
    std::unordered_map<u32, u32> picked_in_chart;
    for (const u32 i : picked) ++picked_in_chart[chart_of[i]];
    const std::unordered_map<u32, std::vector<u32>> charts = by_chart(chart_of);
    std::vector<u32> out;
    for (const std::vector<u32>& hits : reached) {
        if (hits.empty() || hits.size() >= o.per_source) continue;
        std::vector<u32> pool;
        u64 tried = 0;
        std::vector<u32> seen;
        for (const u32 i : hits) seen.push_back(chart_of[i]);
        std::sort(seen.begin(), seen.end());
        seen.erase(std::unique(seen.begin(), seen.end()), seen.end());
        for (const u32 chart : seen) {
            tried += picked_in_chart[chart];
            for (const u32 i : charts.at(chart))
                if (!taken[i]) pool.push_back(i);
        }
        const double rate = std::max(0.05, static_cast<double>(hits.size()) / std::max<u64>(tried, 1));
        const std::size_t want = std::min<std::size_t>(
            pool.size(), static_cast<std::size_t>(std::ceil((o.per_source - hits.size()) / rate)));
        for (std::size_t i = 0; i < want; ++i) {
            std::swap(pool[i], pool[i + rng() % (pool.size() - i)]);
            taken[pool[i]] = 1;
            out.push_back(pool[i]);
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

ParamMap free_params(const TagProblem& p) {
    ParamMap m;
    m.param_of_source.resize(p.sources.size());
    std::iota(m.param_of_source.begin(), m.param_of_source.end(), 0u);
    m.params = static_cast<u32>(p.sources.size());
    m.fixed.assign(m.params, std::numeric_limits<double>::quiet_NaN());
    return m;
}

double predict(const TagProblem& p, const ParamMap& m, std::span<const double> x, std::size_t texel, int channel) {
    const SolveTexel& t = p.texels[texel];
    double sum = 0.0;
    for (u32 e = t.first; e < t.first + t.count; ++e) {
        const u32 k = m.param_of_source[p.entries[e].source];
        if (k != kNone) sum += x[k] * p.entries[e].rgb[channel];
    }
    return sum;
}

SolveResult solve_tagged(const TagProblem& p, const ParamMap& m, const SolveOptions& o) {
    SolveResult r;
    const u32 folds = std::max<u32>(o.folds, 2);
    std::vector<double> lums;
    for (const SolveTexel& t : p.texels) lums.push_back(lum(t.stock));
    double median = 1e-6;
    if (!lums.empty()) {
        std::nth_element(lums.begin(), lums.begin() + lums.size() / 2, lums.end());
        median = std::max(1e-6, lums[lums.size() / 2]);
    }
    const double floor = 0.1 * median, eps = 0.01 * median;

    std::array<std::vector<double>, 3> full;
    std::vector<std::array<std::vector<double>, 3>> per_fold(folds);
    // Relative error, symmetric in over- and under-shoot: each texel weighs 1 / max(stock, model, floor), the model
    // from the previous pass (first: every weight 1), so a texel stock leaves dark does not drag every source to 0
    // as a plain 1 / stock weight would. Texels stock leaves exactly black (unlit in stock) are not fitted.
    std::vector<double> weight(p.texels.size());
    std::array<std::vector<double>, 3> current;
    for (int c = 0; c < 3; ++c) {
        current[c].assign(m.params, 1.0);
        for (u32 k = 0; k < m.params; ++k)
            if (!std::isnan(m.fixed[k])) current[c][k] = m.fixed[k];
    }
    const auto reweight = [&] {
        for (std::size_t t = 0; t < p.texels.size(); ++t) {
            f32 model[3];
            for (int c = 0; c < 3; ++c) model[c] = static_cast<f32>(predict(p, m, current[c], t, c));
            weight[t] = 1.0 / std::max({lum(p.texels[t].stock), lum(model), floor});
        }
    };
    constexpr int kPasses = 3;
    for (int pass = 0; pass < kPasses; ++pass) {
        reweight();
        const bool last = pass == kPasses - 1;
        for (int c = 0; c < 3; ++c) {
            // Per fold the complement's equations: the full sum minus that fold's.
            std::vector<Normal> fold_ne;
            for (u32 f = 0; f < folds; ++f) {
                std::vector<u8> in_fold(p.texels.size(), 0);
                for (std::size_t t = 0; t < p.texels.size(); ++t)
                    in_fold[t] = fold_of(p.texels[t].chart, folds) == f && lum(p.texels[t].stock) > 0;
                fold_ne.push_back(normal_equations(p, m, c, in_fold, weight));
            }
        Normal total = fold_ne[0];
        for (u32 f = 1; f < folds; ++f) {
            for (std::size_t i = 0; i < total.g.size(); ++i) total.g[i] += fold_ne[f].g[i];
            for (std::size_t i = 0; i < total.c.size(); ++i) total.c[i] += fold_ne[f].c[i];
            for (std::size_t i = 0; i < total.a.size(); ++i) total.a[i] += fold_ne[f].a[i];
            total.s += fold_ne[f].s;
        }
        const auto fit = [&](const Normal& ne) {
            return o.match_energy ? nnls_energy(ne, m.fixed, o.max_sweeps) : nnls_gram(ne, m.fixed, o.max_sweeps);
        };
        full[c] = fit(total);
        current[c] = full[c];
        if (!last) continue;
        for (u32 f = 0; f < folds; ++f) {
            Normal rest = total;
            for (std::size_t i = 0; i < rest.g.size(); ++i) rest.g[i] -= fold_ne[f].g[i];
            for (std::size_t i = 0; i < rest.c.size(); ++i) rest.c[i] -= fold_ne[f].c[i];
            for (std::size_t i = 0; i < rest.a.size(); ++i) rest.a[i] -= fold_ne[f].a[i];
            rest.s -= fold_ne[f].s;
            per_fold[f][c] = fit(rest);
        }
        }
    }

    r.params.resize(m.params);
    std::vector<double> energy(m.params, 0.0);
    double energy_total = 0.0;
    for (std::size_t t = 0; t < p.texels.size(); ++t) {
        const SolveTexel& x = p.texels[t];
        const double stock = lum(x.stock);
        std::vector<std::pair<u32, double>> parts;
        for (u32 e = x.first; e < x.first + x.count; ++e) {
            const u32 k = m.param_of_source[p.entries[e].source];
            if (k == kNone) continue;
            double v = 0.0;
            for (int c = 0; c < 3; ++c) v += kLum[c] * full[c][k] * p.entries[e].rgb[c];
            double raw = 0.0;
            for (int c = 0; c < 3; ++c) raw += kLum[c] * p.entries[e].rgb[c];
            energy[k] += v;
            energy_total += v;
            parts.emplace_back(k, raw);
        }
        // Reach is judged on the channel as baked now (weight 1), so a source the fit zeroes still counts its texels.
        std::sort(parts.begin(), parts.end());
        for (std::size_t i = 0; i < parts.size();) {
            double raw = 0.0;
            const u32 k = parts[i].first;
            for (; i < parts.size() && parts[i].first == k; ++i) raw += parts[i].second;
            if (raw > o.reach_share * std::max(stock, floor)) ++r.params[k].reach;
        }
    }
    for (u32 k = 0; k < m.params; ++k) {
        ParamFit& f = r.params[k];
        f.share = energy_total > 0 ? energy[k] / energy_total : 0.0;
        double worst = 0.0;
        for (int c = 0; c < 3; ++c) {
            f.x[c] = full[c][k];
            double mean = 0.0;
            for (u32 j = 0; j < folds; ++j) mean += per_fold[j][c][k];
            mean /= folds;
            double var = 0.0;
            for (u32 j = 0; j < folds; ++j) var += (per_fold[j][c][k] - mean) * (per_fold[j][c][k] - mean);
            const double jack = std::sqrt(var * (folds - 1) / folds);
            f.spread[c] = jack / std::max(std::abs(f.x[c]), 1e-3);
            worst = std::max(worst, kLum[c] > 0.1 || f.x[c] > 0 ? f.spread[c] : 0.0);
        }
        // Signal decides: a well-reached weight whose folds disagree (collinear sources) is still the best value
        // the data gives, and holding it at its old value would leave its texels as wrong as before.
        f.confident = !std::isnan(m.fixed[k]) || f.reach >= o.min_reach;
        f.spread_wide = worst > o.max_spread;
    }
    std::array<std::vector<double>, 3> ones;
    for (int c = 0; c < 3; ++c) {
        ones[c].assign(m.params, 1.0);
        for (u32 k = 0; k < m.params; ++k)
            if (!std::isnan(m.fixed[k])) ones[c][k] = m.fixed[k];
    }
    r.before = score(p, m, &ones, {}, folds, eps, false);
    r.after = score(p, m, nullptr, per_fold, folds, eps, true);
    r.train = score(p, m, &full, {}, folds, eps, false);
    return r;
}

std::vector<u32> mirrored_ties(std::span<const LightKey> lights, f32 tol) {
    std::vector<u32> group(lights.size());
    std::iota(group.begin(), group.end(), 0u);
    if (lights.empty()) return group;
    Vec3 lo = lights[0].pos, hi = lights[0].pos;
    for (const LightKey& l : lights) {
        lo = {std::min(lo.x, l.pos.x), std::min(lo.y, l.pos.y), std::min(lo.z, l.pos.z)};
        hi = {std::max(hi.x, l.pos.x), std::max(hi.y, l.pos.y), std::max(hi.z, l.pos.z)};
    }
    const f32 cx = 0.5f * (lo.x + hi.x), cz = 0.5f * (lo.z + hi.z);
    const auto same_fields = [&](const LightKey& a, const LightKey& b) {
        return a.kind == b.kind && std::abs(a.intensity - b.intensity) <= 1e-4f * std::max(1.f, std::abs(a.intensity)) &&
               std::abs(a.range - b.range) <= 1e-3f && std::abs(a.cone - b.cone) <= 1e-4f &&
               std::abs(a.colour[0] - b.colour[0]) <= 1e-4f && std::abs(a.colour[1] - b.colour[1]) <= 1e-4f &&
               std::abs(a.colour[2] - b.colour[2]) <= 1e-4f;
    };
    const auto near = [tol](f32 a, f32 b) { return std::abs(a - b) <= tol; };
    const std::function<u32(u32)> root = [&](u32 i) { return group[i] == i ? i : group[i] = root(group[i]); };
    for (u32 i = 0; i < lights.size(); ++i) {
        for (u32 j = i + 1; j < lights.size(); ++j) {
            const LightKey &a = lights[i], &b = lights[j];
            if (!same_fields(a, b) || !near(a.pos.y, b.pos.y)) continue;
            const bool mx = near(a.pos.x + b.pos.x, 2 * cx), mz = near(a.pos.z + b.pos.z, 2 * cz);
            const bool ex = near(a.pos.x, b.pos.x), ez = near(a.pos.z, b.pos.z);
            if ((mx && ez) || (mz && ex) || (mx && mz)) {
                const u32 ri = root(i), rj = root(j);
                group[std::max(ri, rj)] = std::min(ri, rj);
            }
        }
    }
    for (u32 i = 0; i < lights.size(); ++i) group[i] = root(i);
    return group;
}

std::vector<u32> congruent_ties(std::span<const LightKey> lights, std::span<const SurfacePoint> surface, std::vector<u32> group,
                                f32 tolerance) {
    constexpr u32 kDistanceBins = 8, kIncidenceBins = 4, kSides = 2;
    using Signature = std::array<u32, kDistanceBins * kIncidenceBins * kSides>;
    const u32 directional = static_cast<u32>(LightKind::Directional), spot = static_cast<u32>(LightKind::Spot);
    std::vector<Signature> signature(lights.size(), Signature{});
    std::vector<u32> total(lights.size(), 0);
    for (u32 i = 0; i < lights.size(); ++i) {
        const LightKey& l = lights[i];
        if (l.kind == directional || !(l.range > 0)) continue;
        for (const SurfacePoint& s : surface) {
            const Vec3 to{l.pos.x - s.pos.x, l.pos.y - s.pos.y, l.pos.z - s.pos.z};
            if (std::abs(to.x) > l.range || std::abs(to.y) > l.range || std::abs(to.z) > l.range) continue;
            const f32 d = std::sqrt(to.x * to.x + to.y * to.y + to.z * to.z);
            if (d > l.range) continue;
            const f32 cosine = d > 0 ? (s.normal.x * to.x + s.normal.y * to.y + s.normal.z * to.z) / d : 1.f;
            const u32 distance_bin = std::min(static_cast<u32>(d / l.range * kDistanceBins), kDistanceBins - 1);
            const u32 incidence_bin = std::min(static_cast<u32>(std::max(0.f, (cosine + 1.f) * 0.5f * kIncidenceBins)), kIncidenceBins - 1);
            const u32 side = l.kind == spot && to.x * l.axis.x + to.y * l.axis.y + to.z * l.axis.z < 0 ? 1u : 0u;   // ahead of the spot
            ++signature[i][(distance_bin * kIncidenceBins + incidence_bin) * kSides + side];
            ++total[i];
        }
    }
    const auto same_fields = [](const LightKey& a, const LightKey& b) {
        return a.kind == b.kind && std::abs(a.intensity - b.intensity) <= 1e-4f * std::max(1.f, std::abs(a.intensity)) &&
               std::abs(a.range - b.range) <= 1e-3f && std::abs(a.cone - b.cone) <= 1e-4f &&
               std::abs(a.colour[0] - b.colour[0]) <= 1e-4f && std::abs(a.colour[1] - b.colour[1]) <= 1e-4f &&
               std::abs(a.colour[2] - b.colour[2]) <= 1e-4f;
    };
    const std::function<u32(u32)> root = [&](u32 i) { return group[i] == i ? i : group[i] = root(group[i]); };
    for (u32 i = 0; i < lights.size(); ++i) {
        if (total[i] == 0) continue;
        for (u32 j = i + 1; j < lights.size(); ++j) {
            if (total[j] == 0 || !same_fields(lights[i], lights[j])) continue;
            u64 differing = 0;
            for (std::size_t b = 0; b < signature[i].size(); ++b)
                differing += signature[i][b] > signature[j][b] ? signature[i][b] - signature[j][b] : signature[j][b] - signature[i][b];
            if (static_cast<double>(differing) > static_cast<double>(tolerance) * std::max(total[i], total[j])) continue;
            const u32 ri = root(i), rj = root(j);
            group[std::max(ri, rj)] = std::min(ri, rj);
        }
    }
    for (u32 i = 0; i < lights.size(); ++i) group[i] = root(i);
    return group;
}

std::vector<ResidualRegion> residual_regions(const TagProblem& p, const ParamMap& m, const std::array<std::vector<double>, 3>& x,
                                             std::size_t top) {
    std::map<u32, ResidualRegion> charts;
    std::vector<double> lums;
    for (const SolveTexel& t : p.texels) lums.push_back(lum(t.stock));
    double eps = 1e-6;
    if (!lums.empty()) {
        std::nth_element(lums.begin(), lums.begin() + lums.size() / 2, lums.end());
        eps = std::max(1e-6, 0.01 * lums[lums.size() / 2]);
    }
    for (std::size_t t = 0; t < p.texels.size(); ++t) {
        const SolveTexel& s = p.texels[t];
        f32 model[3];
        for (int c = 0; c < 3; ++c) model[c] = static_cast<f32>(predict(p, m, x[c], t, c));
        ResidualRegion& r = charts[s.chart];
        r.chart = s.chart;
        r.set = s.set;
        ++r.texels;
        r.centre = {r.centre.x + s.pos.x, r.centre.y + s.pos.y, r.centre.z + s.pos.z};
        r.mean_ln += std::log((std::max(lum(model), 0.0) + eps) / (std::max(lum(s.stock), 0.0) + eps));
    }
    std::vector<ResidualRegion> out;
    for (auto& [chart, r] : charts) {
        const f32 n = static_cast<f32>(r.texels);
        r.centre = {r.centre.x / n, r.centre.y / n, r.centre.z / n};
        r.mean_ln /= r.texels;
        out.push_back(r);
    }
    std::sort(out.begin(), out.end(), [](const ResidualRegion& a, const ResidualRegion& b) {
        return std::abs(a.mean_ln) * std::sqrt(static_cast<double>(a.texels)) > std::abs(b.mean_ln) * std::sqrt(static_cast<double>(b.texels));
    });
    if (out.size() > top) out.resize(top);
    return out;
}

double regularised_emitter_scale(const ParamFit& free_fit, double prior, double min_reach) {
    // No sampled texel saw it: there is no evidence to move it, and the prior alone cost arena logMAD (EMITSTR round 2).
    if (free_fit.reach == 0) return 1.0;
    const double weight = free_fit.reach / (free_fit.reach + std::max(min_reach, 1.0));
    return weight * std::max(grey(free_fit.x), 0.0) + (1.0 - weight) * prior;
}

double emitter_scale_prior(std::span<const ParamFit> confident_emitters) {
    std::vector<double> greys;
    for (const ParamFit& f : confident_emitters) greys.push_back(std::max(grey(f.x), 0.0));
    if (greys.empty()) return 1.0;
    const auto mid = greys.begin() + greys.size() / 2;
    std::nth_element(greys.begin(), mid, greys.end());
    if (greys.size() % 2 == 1) return *mid;
    return 0.5 * (*mid + *std::max_element(greys.begin(), mid));
}

}  // namespace echo::bakes
