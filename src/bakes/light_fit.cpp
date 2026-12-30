#include <echo/bakes/light_fit.hpp>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <functional>
#include <thread>
#include <vector>

namespace echo::bakes {
namespace {

// Each chunk sums in sample order and the chunks add in index order, so the result does not depend on
// the thread count or scheduling.
constexpr std::size_t kChunks = 64;
constexpr double kLuma[3] = {0.2126, 0.7152, 0.0722};

std::atomic<unsigned> g_fit_workers{0};

void parallel_chunks(const std::function<void(std::size_t)>& body) {
    const unsigned chosen = g_fit_workers.load();
    const std::size_t workers = std::max<std::size_t>(1, std::min<std::size_t>(chosen ? chosen : std::thread::hardware_concurrency(), 16));
    std::atomic<std::size_t> next{0};
    std::vector<std::thread> pool;
    for (std::size_t w = 0; w < workers; ++w)
        pool.emplace_back([&] {
            for (std::size_t c = next.fetch_add(1); c < kChunks; c = next.fetch_add(1)) body(c);
        });
    for (std::thread& t : pool) t.join();
}

void design_row(const FitColumns& cols, const FitProblem* level, std::size_t i, int c, double x[kFitParams]) {
    std::fill(x, x + kFitParams, 0.0);
    if (!cols[kFitAmbient].empty()) x[c] = cols[kFitAmbient][i * 3 + c];
    for (u32 k = kFitEmissive; k < kFitSources; ++k)
        if (!cols[k].empty()) x[2 + k] = cols[k][i * 3 + c];
    if (level == nullptr) return;
    if (!level->strips.empty()) x[kFitStripsParam] = level->strips[i * 3 + c];
    if (!level->sheets.empty()) x[kFitSheetsParam] = level->sheets[i * 3 + c];
    if (!level->lamps.empty()) x[kFitLampsParam] = level->lamps[i * 3 + c];
}

bool is_free(std::span<const u32> free, u32 a) { return std::find(free.begin(), free.end(), a) != free.end(); }

struct Normal {
    double g[kFitParams][kFitParams]{};
    double h[kFitParams]{};
    double yy{};
};

// One Gauss-Newton step of the log objective as weighted least squares: weight 1 / (p + e)^2, target
// p + (p + e) ln((s + e) / (p + e)). The first step has no p yet and uses relative least squares against
// stock (weight 1 / (s + median)^2, target s).
Normal irls_equations(const FitProblem& f, const FitWeights& w, double e, bool first) {
    std::vector<Normal> part(kChunks);
    const std::size_t n = f.samples.size();
    parallel_chunks([&](std::size_t chunk) {
        Normal& out = part[chunk];
        for (std::size_t i = chunk * n / kChunks; i < (chunk + 1) * n / kChunks; ++i) {
            if (f.samples[i].odd) continue;
            for (int c = 0; c < 3; ++c) {
                double x[kFitParams];
                design_row(f.columns, &f, i, c, x);
                const double s = std::max(0.0, static_cast<double>(f.samples[i].stock[c]));
                const double fixed = f.fixed.empty() ? 0.0 : f.fixed[i * 3 + c];
                double weight, y;
                if (first) {
                    weight = 1.0 / ((s + f.median) * (s + f.median));
                    y = s - fixed;
                } else {
                    double p = fixed;
                    for (u32 a = 0; a < kFitParams; ++a) p += w[a] * x[a];
                    p = std::max(p, 0.0);
                    weight = 1.0 / ((p + e) * (p + e));
                    y = p + (p + e) * std::log((s + e) / (p + e)) - fixed;
                }
                for (u32 a = 0; a < kFitParams; ++a) {
                    if (x[a] == 0) continue;
                    out.h[a] += weight * x[a] * y;
                    for (u32 b = 0; b < kFitParams; ++b) out.g[a][b] += weight * x[a] * x[b];
                }
                out.yy += weight * y * y;
            }
        }
    });
    Normal sum;
    for (const Normal& p : part) {
        sum.yy += p.yy;
        for (u32 a = 0; a < kFitParams; ++a) {
            sum.h[a] += p.h[a];
            for (u32 b = 0; b < kFitParams; ++b) sum.g[a][b] += p.g[a][b];
        }
    }
    return sum;
}

double log_objective(const FitProblem& f, const FitWeights& w, double e) {
    std::vector<double> part(kChunks, 0.0);
    const std::size_t n = f.samples.size();
    parallel_chunks([&](std::size_t chunk) {
        for (std::size_t i = chunk * n / kChunks; i < (chunk + 1) * n / kChunks; ++i) {
            if (f.samples[i].odd) continue;
            for (int c = 0; c < 3; ++c) {
                const double p = fit_predict(f, i, c, w);
                const double s = std::max(0.0, static_cast<double>(f.samples[i].stock[c]));
                const double r = std::log((std::max(p, 0.0) + e) / (s + e));
                part[chunk] += r * r;
            }
        }
    });
    double sum = 0;
    for (const double v : part) sum += v;
    return sum;
}

double quadratic(const Normal& n, const FitWeights& w) {
    double j = n.yy;
    for (u32 a = 0; a < kFitParams; ++a) {
        j -= 2 * n.h[a] * w[a];
        for (u32 b = 0; b < kFitParams; ++b) j += w[a] * n.g[a][b] * w[b];
    }
    return j;
}

bool solve(std::vector<std::vector<double>> m, std::vector<double>& x) {
    const std::size_t n = x.size();
    for (std::size_t c = 0; c < n; ++c) {
        std::size_t p = c;
        for (std::size_t r = c + 1; r < n; ++r)
            if (std::fabs(m[r][c]) > std::fabs(m[p][c])) p = r;
        if (std::fabs(m[p][c]) < 1e-300) return false;
        std::swap(m[p], m[c]);
        std::swap(x[p], x[c]);
        for (std::size_t r = 0; r < n; ++r) {
            if (r == c) continue;
            const double k = m[r][c] / m[c][c];
            for (std::size_t j = c; j < n; ++j) m[r][j] -= k * m[c][j];
            x[r] -= k * x[c];
        }
    }
    for (std::size_t c = 0; c < n; ++c) x[c] /= m[c][c];
    return true;
}

// NNLS over the free weights with the others held: every support's least-squares solve, the feasible one
// with the lowest objective wins (the Gram is positive definite on live columns, so this is the optimum).
void nnls(const Normal& n, std::span<const u32> free, FitWeights& w) {
    std::vector<u32> live;
    for (const u32 a : free) {
        if (n.g[a][a] > 0) live.push_back(a);
        else w[a] = 0;
    }
    double best = INFINITY;
    FitWeights best_w = w;
    for (u32 mask = 0; mask < (1u << live.size()); ++mask) {
        std::vector<u32> s;
        for (u32 i = 0; i < live.size(); ++i)
            if (mask & (1u << i)) s.push_back(live[i]);
        FitWeights trial = w;
        for (const u32 a : live) trial[a] = 0;
        if (!s.empty()) {
            std::vector<std::vector<double>> m(s.size(), std::vector<double>(s.size()));
            std::vector<double> rhs(s.size());
            for (std::size_t i = 0; i < s.size(); ++i) {
                rhs[i] = n.h[s[i]];
                for (u32 a = 0; a < kFitParams; ++a)
                    if (std::find(live.begin(), live.end(), a) == live.end()) rhs[i] -= n.g[s[i]][a] * trial[a];
                for (std::size_t j = 0; j < s.size(); ++j) m[i][j] = n.g[s[i]][s[j]];
            }
            if (!solve(m, rhs)) continue;
            bool feasible = true;
            for (std::size_t i = 0; i < s.size(); ++i) {
                feasible = feasible && rhs[i] >= 0;
                trial[s[i]] = rhs[i];
            }
            if (!feasible) continue;
        }
        const double j = quadratic(n, trial);
        if (j < best) {
            best = j;
            best_w = trial;
        }
    }
    w = best_w;
}

}  // namespace

double fit_luminance(const f32 rgb[3]) noexcept { return 0.2126 * rgb[0] + 0.7152 * rgb[1] + 0.0722 * rgb[2]; }

FitWeights weights_of(const FitRow& r) noexcept {
    FitWeights w{};
    for (int c = 0; c < 3; ++c) w[c] = r.ambient[c];
    w[3] = r.emissive;
    for (u32 k = 0; k < kFitClassCount; ++k) w[4 + k] = r.flag[k] ? 1.0 : 0.0;
    w[kFitStripsParam] = r.strips;
    w[kFitSheetsParam] = r.sheets;
    w[kFitLampsParam] = r.lamps;
    return w;
}

static double predict(const FitColumns& cols, const FitProblem* level, std::size_t i, int c, const FitWeights& w) noexcept {
    double x[kFitParams];
    design_row(cols, level, i, c, x);
    double p = 0;
    for (u32 a = 0; a < kFitParams; ++a) p += w[a] * x[a];
    return p;
}

double fit_predict(const FitColumns& cols, std::size_t i, int c, const FitWeights& w) noexcept { return predict(cols, nullptr, i, c, w); }

double fit_predict(const FitProblem& f, std::size_t i, int c, const FitWeights& w) noexcept {
    return predict(f.columns, &f, i, c, w) + (f.fixed.empty() ? 0.0 : f.fixed[i * 3 + c]);
}

double fit_log(const FitProblem& f, std::span<const u32> free, FitWeights& w) {
    const double e = 0.1 * f.median;
    nnls(irls_equations(f, w, e, true), free, w);
    double j = log_objective(f, w, e);
    for (int it = 0; it < 12; ++it) {
        FitWeights next = w;
        nnls(irls_equations(f, w, e, false), free, next);
        double step = 1.0, jn = INFINITY;
        FitWeights trial{};
        for (int halving = 0; halving < 5; ++halving, step *= 0.5) {
            for (u32 a = 0; a < kFitParams; ++a) trial[a] = w[a] + step * (next[a] - w[a]);
            jn = log_objective(f, trial, e);
            if (jn < j) break;
        }
        if (!(jn < j)) break;
        const bool converged = j - jn < 1e-6 * j;
        w = trial;
        j = jn;
        if (converged) break;
    }
    return j;
}

void energy_normalise(const FitProblem& f, std::span<const u32> free, FitWeights& w) {
    double stock = 0, fixed = 0, scaled = 0;
    for (std::size_t i = 0; i < f.samples.size(); ++i) {
        if (f.samples[i].odd) continue;
        for (int c = 0; c < 3; ++c) {
            const double weight = c == 0 ? 0.2126 : c == 1 ? 0.7152 : 0.0722;
            double x[kFitParams];
            design_row(f.columns, &f, i, c, x);
            for (u32 a = 0; a < kFitParams; ++a) (is_free(free, a) ? scaled : fixed) += weight * w[a] * x[a];
            if (!f.fixed.empty()) fixed += weight * f.fixed[i * 3 + c];
            stock += weight * f.samples[i].stock[c];
        }
    }
    if (!(scaled > 0)) return;
    const double k = std::max(0.0, (stock - fixed) / scaled);
    for (const u32 a : free) w[a] *= k;
}

double ambient_cap_scale(const FitProblem& f, const FitWeights& w) {
    std::vector<double> ratio;
    ratio.reserve(f.samples.size() / 2);
    for (std::size_t i = 0; i < f.samples.size(); ++i) {
        if (f.samples[i].odd || f.columns[kFitAmbient].empty()) continue;
        double ambient = 0;
        for (int c = 0; c < 3; ++c) ambient += kLuma[c] * w[c] * f.columns[kFitAmbient][i * 3 + c];
        if (ambient > 0) ratio.push_back(std::max(0.0, fit_luminance(f.samples[i].stock)) / ambient);
    }
    if (ratio.empty()) return 1.0;
    const auto at = ratio.begin() + static_cast<std::ptrdiff_t>(kAmbientCapQuantile * static_cast<double>(ratio.size() - 1));
    std::nth_element(ratio.begin(), at, ratio.end());
    return std::min(1.0, *at);
}

// The level's own sources a row may take, as bits.
enum OwnSource : u32 { kOwnStrips = 1, kOwnSheets = 2, kOwnLamps = 4, kOwnEnd = 8 };

static FitRow best_row(const FitProblem& f, u32 own, f32 lamps, bool fit_emissive, f32 emissive, AmbientCap ambient_cap) {
    std::vector<u32> present;
    for (u32 k = 0; k < kFitClassCount; ++k) {
        const u32 source = kFitFirstClass + k;
        const bool whole = (own & kOwnLamps) != 0 && (source == kFitSpot || source == kFitPoint);   // the lamps bring their bounce
        if (!f.columns[source].empty() && !whole) present.push_back(k);
    }
    std::vector<u32> fitted = {0, 1, 2};
    if (fit_emissive) fitted.push_back(3);
    if ((own & kOwnStrips) != 0) fitted.push_back(kFitStripsParam);
    if ((own & kOwnSheets) != 0) fitted.push_back(kFitSheetsParam);
    std::vector<u32> free_sources;
    if (fit_emissive) free_sources.push_back(3);
    FitRow best;
    best.objective = INFINITY;
    for (u32 mask = 0; mask < (1u << present.size()); ++mask) {
        FitRow r;
        for (u32 i = 0; i < present.size(); ++i) r.flag[present[i]] = (mask & (1u << i)) != 0;
        r.emissive = emissive;
        r.lamps = lamps;
        FitWeights w = weights_of(r);
        std::vector<u32> free = fitted;
        for (bool capped = true; capped;) {
            fit_log(f, free, w);
            energy_normalise(f, free, w);
            capped = false;
            for (const auto [param, most] : {std::pair{kFitStripsParam, kMaxStripScale}, std::pair{kFitSheetsParam, kMaxSheetScale}}) {
                if (!is_free(free, param) || w[param] <= most) continue;
                w[param] = most;
                std::erase(free, param);
                capped = true;
            }
        }
        if (const double cap = ambient_cap == AmbientCap::On ? ambient_cap_scale(f, w) : 1.0; cap < 1.0) {
            for (int c = 0; c < 3; ++c) w[c] *= cap;
            // The emitters, not the ambient, carry what the cap took; a held scale leaves the level short.
            if (!free_sources.empty()) {
                fit_log(f, free_sources, w);
                energy_normalise(f, free_sources, w);
            }
        }
        r.objective = texel_objective(f, w);
        for (int c = 0; c < 3; ++c) r.ambient[c] = static_cast<f32>(w[c]);
        r.emissive = static_cast<f32>(w[3]);
        r.strips = static_cast<f32>(w[kFitStripsParam]);
        r.sheets = static_cast<f32>(w[kFitSheetsParam]);
        if (r.objective < best.objective) best = r;
    }
    return best;
}

static double held_out_error(const FitProblem& f, const FitRow& row) {
    const FitWeights w = weights_of(row);
    double sum = 0;
    for (std::size_t i = 0; i < f.samples.size(); ++i) {
        if (!f.samples[i].odd) continue;
        double off = 0;
        for (int c = 0; c < 3; ++c) off += kLuma[c] * (fit_predict(f, i, c, w) - f.samples[i].stock[c]);
        sum += std::fabs(off);
    }
    return sum;
}

FitRow fit_row(const FitProblem& f, bool fit_emissive, f32 emissive, AmbientCap ambient_cap) {
    const u32 has = (f.strips.empty() ? 0u : kOwnStrips) | (f.sheets.empty() ? 0u : kOwnSheets) | (f.lamps.empty() ? 0u : kOwnLamps);
    FitRow best = best_row(f, 0, 0.f, fit_emissive, emissive, ambient_cap);
    if (has == 0) return best;
    double least = held_out_error(f, best);
    const auto take_if_nearer = [&](u32 own, f32 lamps) {
        if ((own & ~has) != 0) return;
        const FitRow row = best_row(f, own, lamps, fit_emissive, emissive, ambient_cap);
        if (const double error = held_out_error(f, row); error < least) {
            least = error;
            best = row;
        }
    };
    for (u32 own = 1; own < kOwnLamps; ++own) take_if_nearer(own, 0.f);
    least *= 1.0 - kMinLampGain;
    for (u32 own = kOwnLamps; own < kOwnEnd; ++own)
        for (const f32 lamps : kLampStrengths) take_if_nearer(own, lamps);
    return best;
}

namespace {
constexpr f32 kGlowStrengths[] = {0.f, 0.125f, 0.25f, 0.375f, 0.5f, 0.75f, 1.f, 1.5f, 2.f, 3.f, 4.f, 6.f, 8.f};
constexpr int kGlowTries = 6;

struct GlowStep { std::size_t source{}; f32 strength{}; double error{INFINITY}; };

// The one strength that brings `row` nearest stock on the even charts. The ambient gives way to it: it is what stood in
// for the missing light.
GlowStep nearest_glow_step(const FitProblem& f, const FitRow& row, std::span<const GlowSource> glows, const std::vector<f32>& strengths,
                           const std::vector<bool>& refused) {
    const auto luminance = [](std::span<const f32> light, std::size_t i, const f32 scale[3]) {
        f32 sum = 0;
        for (int c = 0; c < 3; ++c) sum += static_cast<f32>(kLuma[c]) * light[i * 3 + c] * scale[c];
        return sum;
    };
    constexpr f32 kOne[3] = {1, 1, 1};
    const FitWeights w = weights_of(row);
    std::vector<f32> off, sky;     // per even sample: the row's light less stock's, and its ambient
    std::vector<std::size_t> even;
    for (std::size_t i = 0; i < f.samples.size(); ++i) {
        if (f.samples[i].odd) continue;
        double d = 0;
        for (int c = 0; c < 3; ++c) d += kLuma[c] * (fit_predict(f, i, c, w) - f.samples[i].stock[c]);
        even.push_back(i);
        off.push_back(static_cast<f32>(d));
        sky.push_back(luminance(f.columns[kFitAmbient], i, row.ambient));
    }
    std::vector<GlowStep> best(glows.size());
    parallel_chunks([&](std::size_t chunk) {
        for (std::size_t g = chunk; g < glows.size(); g += kChunks) {
            if (refused[g]) continue;
            std::vector<f32> light(even.size());
            for (std::size_t k = 0; k < even.size(); ++k) light[k] = luminance(glows[g].light, even[k], kOne);
            for (const f32 strength : kGlowStrengths) {
                if (strength == strengths[g]) continue;
                for (const f32 less_sky : {0.f, 0.5f, 1.f}) {
                    double error = 0;
                    for (std::size_t k = 0; k < even.size(); ++k)
                        error += std::fabs(off[k] + (strength - strengths[g]) * light[k] - less_sky * sky[k]);
                    if (error < best[g].error) best[g] = {g, strength, error};
                }
            }
        }
    });
    return *std::ranges::min_element(best, {}, &GlowStep::error);
}
}  // namespace

GlowFit fit_row_and_glows(const FitProblem& f, std::span<const GlowSource> glows, f32 emissive) {
    GlowFit fit;
    fit.row = fit_row(f, false, emissive, AmbientCap::Off);
    fit.fixed.assign(f.fixed.begin(), f.fixed.end());
    for (const GlowSource& g : glows) fit.strengths.push_back(g.in_emissive ? 1.f : 0.f);
    if (glows.empty()) {
        fit.held_out_error = held_out_error(f, fit.row);
        return fit;
    }
    fit.fixed.resize(f.samples.size() * 3);
    FitProblem with = f;
    with.fixed = fit.fixed;
    double least = held_out_error(with, fit.row);
    std::vector<bool> refused(glows.size());
    for (int tries = 0; tries < kGlowTries; ++tries) {
        const GlowStep step = nearest_glow_step(with, fit.row, glows, fit.strengths, refused);
        if (!std::isfinite(step.error)) break;
        std::vector<f32> fixed = fit.fixed;
        for (std::size_t i = 0; i < fixed.size(); ++i) fixed[i] += (step.strength - fit.strengths[step.source]) * glows[step.source].light[i];
        with.fixed = fixed;
        // The level's own sources stay as fit_row chose them: choosing them again for every try takes minutes.
        const u32 own = (fit.row.strips > 0 ? kOwnStrips : 0u) | (fit.row.sheets > 0 ? kOwnSheets : 0u) | (fit.row.lamps > 0 ? kOwnLamps : 0u);
        const FitRow row = best_row(with, own, fit.row.lamps, false, emissive, AmbientCap::Off);
        if (const double error = held_out_error(with, row); error < least * (1.0 - kMinLampGain)) {
            least = error;
            fit.row = row;
            fit.strengths[step.source] = step.strength;
            fit.fixed = std::move(fixed);
        } else {
            refused[step.source] = true;
        }
        with.fixed = fit.fixed;
    }
    fit.held_out_error = least;
    return fit;
}

std::size_t nearest_trial(std::span<const double> held_out_errors, double min_gain) {
    const auto nearest = std::ranges::min_element(held_out_errors);
    if (nearest == held_out_errors.end() || !(*nearest < held_out_errors.front() * (1.0 - min_gain))) return 0;
    return static_cast<std::size_t>(nearest - held_out_errors.begin());
}

double texel_objective(const FitProblem& f, const FitWeights& w) {
    const double e = 0.1 * f.median;
    struct Part { double log{}, chroma{}; std::size_t texels{}, saturated{}; };
    std::vector<Part> part(kChunks);
    const std::size_t n = f.samples.size();
    parallel_chunks([&](std::size_t chunk) {
        Part& out = part[chunk];
        for (std::size_t i = chunk * n / kChunks; i < (chunk + 1) * n / kChunks; ++i) {
            if (f.samples[i].odd) continue;
            double lp[3], ls[3], hi = 0, lo = INFINITY;
            for (int c = 0; c < 3; ++c) {
                const double s = std::max(0.0, static_cast<double>(f.samples[i].stock[c]));
                lp[c] = std::log(std::max(fit_predict(f, i, c, w), 0.0) + e);
                ls[c] = std::log(s + e);
                out.log += (lp[c] - ls[c]) * (lp[c] - ls[c]) / 3;
                hi = std::max(hi, s);
                lo = std::min(lo, s);
            }
            ++out.texels;
            if (!(hi > 0) || (hi - lo) / hi <= kChromaSaturation) continue;
            const double rg = (lp[0] - lp[1]) - (ls[0] - ls[1]), bg = (lp[2] - lp[1]) - (ls[2] - ls[1]);
            out.chroma += rg * rg + bg * bg;
            ++out.saturated;
        }
    });
    Part sum;
    for (const Part& p : part) {
        sum.log += p.log;
        sum.chroma += p.chroma;
        sum.texels += p.texels;
        sum.saturated += p.saturated;
    }
    return (sum.texels ? sum.log / static_cast<double>(sum.texels) : 0.0)
           + (sum.saturated ? sum.chroma / static_cast<double>(sum.saturated) : 0.0);
}

FitWeights free_fit(const FitProblem& f) {
    FitWeights w{};
    std::vector<u32> all;
    for (u32 a = 0; a < kFitParams; ++a) all.push_back(a);
    fit_log(f, all, w);
    return w;
}

std::map<u32, double> fit_set_ev(const FitProblem& f, const FitWeights& w, bool odd) {
    std::map<u32, std::array<double, 2>> sums;
    for (std::size_t i = 0; i < f.samples.size(); ++i) {
        if (f.samples[i].odd != odd) continue;
        f32 p[3];
        for (int c = 0; c < 3; ++c) p[c] = static_cast<f32>(fit_predict(f, i, c, w));
        std::array<double, 2>& s = sums[f.samples[i].set];
        s[0] += std::max(0.0, fit_luminance(p));
        s[1] += std::max(0.0, fit_luminance(f.samples[i].stock));
    }
    const double eps = 0.01 * f.median;
    std::map<u32, double> ev;
    for (const auto& [set, s] : sums) ev[set] = std::log2((s[0] + eps) / (s[1] + eps));
    return ev;
}

double worst_set_ev(const std::map<u32, double>& ev) noexcept {
    double worst = 0;
    for (const auto& [set, v] : ev) worst = std::max(worst, std::fabs(v));
    return worst;
}

void set_fit_workers(unsigned workers) noexcept { g_fit_workers = workers; }

double joint_emissive_objective(std::span<const FitProblem> problems, f32 emissive, std::vector<JointEmissiveLevel>* levels) {
    // Levels fit independently, one thread each; the sum runs in level order, so the result does not depend on timing.
    std::vector<JointEmissiveLevel> fitted(problems.size());
    std::vector<std::thread> pool;
    for (std::size_t i = 0; i < problems.size(); ++i)
        pool.emplace_back([&, i] {
            JointEmissiveLevel& level = fitted[i];
            level.row = fit_row(problems[i], false, emissive, AmbientCap::On);
            const FitWeights w = weights_of(level.row);
            level.even_ev = fit_set_ev(problems[i], w, false);
            level.odd_ev = fit_set_ev(problems[i], w, true);
        });
    for (std::thread& t : pool) t.join();
    double sum = 0;
    for (std::size_t i = 0; i < fitted.size(); ++i) sum += texel_objective(problems[i], weights_of(fitted[i].row));
    if (levels) *levels = std::move(fitted);
    return problems.empty() ? 0.0 : sum / static_cast<double>(problems.size());
}

JointEmissiveFit fit_emissive_jointly(std::span<const FitProblem> problems, f32 lo, f32 hi) {
    const auto objective = [&](double stops) { return joint_emissive_objective(problems, static_cast<f32>(std::exp2(stops))); };
    const double a = std::log2(static_cast<double>(lo)), b = std::log2(static_cast<double>(hi)), step = 0.0625;
    double best_stops = a, best = INFINITY;
    for (double x = a; x <= b + 1e-9; x += step) {
        const double j = objective(x);
        if (j < best) {
            best = j;
            best_stops = x;
        }
    }
    constexpr double kGolden = 0.6180339887498949;
    double l = std::max(a, best_stops - step), r = std::min(b, best_stops + step);
    double x1 = r - kGolden * (r - l), x2 = l + kGolden * (r - l);
    double j1 = objective(x1), j2 = objective(x2);
    for (int i = 0; i < 24; ++i) {
        if (j1 < j2) {
            r = x2;
            x2 = x1;
            j2 = j1;
            x1 = r - kGolden * (r - l);
            j1 = objective(x1);
        } else {
            l = x1;
            x1 = x2;
            j1 = j2;
            x2 = l + kGolden * (r - l);
            j2 = objective(x2);
        }
    }
    const double refined = j1 < j2 ? x1 : x2;
    if (std::min(j1, j2) < best) best_stops = refined;
    JointEmissiveFit fit;
    fit.emissive = static_cast<f32>(std::exp2(best_stops));
    fit.objective = joint_emissive_objective(problems, fit.emissive, &fit.levels);
    return fit;
}

FitWeights level_weights(const FitProblem& f, const FitRow& row) noexcept {
    FitWeights w = weights_of(row);
    for (int c = 0; c < 3; ++c) w[c] = f.has_environment ? f.environment[c] : w[c] * f.ambient_basis[c];
    w[3] *= f.emissive_basis;
    return w;
}

GlobalLevelScore score_level(const FitProblem& f, const FitRow& row) {
    const FitWeights w = level_weights(f, row);
    return {texel_objective(f, w), fit_set_ev(f, w, false), fit_set_ev(f, w, true)};
}

namespace {

// Nelder-Mead over log2 of the four continuous constants (ambient r, g, b, emissive scale).
std::array<double, 4> minimise_log2(const std::function<double(const std::array<double, 4>&)>& cost, std::array<double, 4> start,
                                    double& best_cost) {
    constexpr int kN = 4;
    std::array<std::array<double, 4>, kN + 1> x{};
    std::array<double, kN + 1> fx{};
    for (int v = 0; v <= kN; ++v) {
        x[v] = start;
        if (v > 0) x[v][v - 1] += 1.0;
        fx[v] = cost(x[v]);
    }
    for (int it = 0; it < 600; ++it) {
        std::array<int, kN + 1> order{0, 1, 2, 3, 4};
        std::sort(order.begin(), order.end(), [&](int a, int b) { return fx[a] < fx[b]; });
        const int best = order[0], worst = order[kN], second = order[kN - 1];
        double spread = 0;
        for (int v = 0; v <= kN; ++v)
            for (int d = 0; d < kN; ++d) spread = std::max(spread, std::fabs(x[v][d] - x[best][d]));
        if (spread < 1e-3) break;
        std::array<double, 4> centre{};
        for (int v = 0; v <= kN; ++v)
            if (v != worst)
                for (int d = 0; d < kN; ++d) centre[d] += x[v][d] / kN;
        const auto along = [&](double t) {
            std::array<double, 4> p{};
            for (int d = 0; d < kN; ++d) p[d] = centre[d] + t * (x[worst][d] - centre[d]);
            return p;
        };
        const std::array<double, 4> reflected = along(-1.0);
        const double fr = cost(reflected);
        if (fr < fx[best]) {
            const std::array<double, 4> expanded = along(-2.0);
            const double fe = cost(expanded);
            if (fe < fr) x[worst] = expanded, fx[worst] = fe;
            else x[worst] = reflected, fx[worst] = fr;
        } else if (fr < fx[second]) {
            x[worst] = reflected, fx[worst] = fr;
        } else {
            const std::array<double, 4> contracted = fr < fx[worst] ? along(-0.5) : along(0.5);
            const double fc = cost(contracted);
            if (fc < std::min(fr, fx[worst])) {
                x[worst] = contracted, fx[worst] = fc;
            } else {
                for (int v = 0; v <= kN; ++v) {
                    if (v == best) continue;
                    for (int d = 0; d < kN; ++d) x[v][d] = x[best][d] + 0.5 * (x[v][d] - x[best][d]);
                    fx[v] = cost(x[v]);
                }
            }
        }
    }
    const int best = static_cast<int>(std::min_element(fx.begin(), fx.end()) - fx.begin());
    best_cost = fx[best];
    return x[best];
}

}  // namespace

GlobalFit fit_global_row(std::span<const FitProblem> problems, const FitRow* flags_from) {
    std::vector<u32> present;
    for (u32 k = 0; k < kFitClassCount; ++k)
        if (std::any_of(problems.begin(), problems.end(), [&](const FitProblem& f) { return !f.columns[kFitFirstClass + k].empty(); }))
            present.push_back(k);
    GlobalFit fit;
    fit.row.objective = INFINITY;
    for (u32 mask = 0; mask < (1u << present.size()); ++mask) {
        FitRow r;
        for (u32 i = 0; i < present.size(); ++i) r.flag[present[i]] = (mask & (1u << i)) != 0;
        if (flags_from != nullptr && !std::equal(std::begin(r.flag), std::end(r.flag), std::begin(flags_from->flag))) continue;
        const auto row_at = [&](const std::array<double, 4>& p) {
            FitRow at = r;
            for (int c = 0; c < 3; ++c) at.ambient[c] = static_cast<f32>(std::exp2(p[c]));
            at.emissive = static_cast<f32>(std::exp2(p[3]));
            return at;
        };
        const auto cost = [&](const std::array<double, 4>& p) {
            const FitRow at = row_at(p);
            double sum = 0;
            for (const FitProblem& f : problems) sum += texel_objective(f, level_weights(f, at));
            return problems.empty() ? 0.0 : sum / static_cast<double>(problems.size());
        };
        double j = INFINITY;
        const std::array<double, 4> p = minimise_log2(cost, {-5.0, -5.0, -5.0, 2.0}, j);
        if (j < fit.row.objective) {
            fit.row = row_at(p);
            fit.row.objective = j;
        }
    }
    for (const FitProblem& f : problems) fit.levels.push_back(score_level(f, fit.row));
    return fit;
}

UnusableFit unusable_fit_level(const FitProblem& f) {
    std::size_t even = 0, odd = 0, black = 0;
    for (const FitSample& s : f.samples) {
        (s.odd ? odd : even) += 1;
        for (const f32 v : s.stock)
            if (!std::isfinite(v)) return {"stock_not_finite", "a stock sample is not finite"};
        if (!(fit_luminance(s.stock) > kFitBlackStock)) ++black;
    }
    if (even == 0 || odd == 0)
        return {even == 0 ? "no_even_samples" : "no_odd_samples", "no " + std::string(even == 0 ? "even" : "odd") + "-chart samples"};
    // The log objective's floor is 0.1 x the median: on a mostly black page every black texel costs ~170 against
    // any light, so the level outweighs every other and drags the shared constants to 0 (FITCHECK).
    if (2 * black >= f.samples.size())
        return {"black_stock", std::to_string(100 * black / f.samples.size()) +
                                   " % of the samples read black stock (the stock page does not light the level)"};
    if (!(std::isfinite(f.median) && f.median > 0))
        return {"median_not_positive", "stock median " + std::to_string(f.median) + " is not positive"};
    if (f.columns[kFitAmbient].empty()) return {"no_ambient_bake", "no ambient unit bake"};
    for (u32 s = 0; s < kFitSources; ++s) {
        if (!f.columns[s].empty() && f.columns[s].size() != f.samples.size() * 3)
            return {"source_wrong_length", "source " + std::to_string(s) + " has the wrong length"};
        for (const f32 v : f.columns[s])
            if (!std::isfinite(v)) return {"source_not_finite", "source " + std::to_string(s) + " has a value that is not finite"};
    }
    for (const f32 v : f.fixed)
        if (!std::isfinite(v)) return {"fixed_not_finite", "the fixed term has a value that is not finite"};
    return {};
}

std::string collapsed_global_row(const FitRow& row, std::span<const FitProblem> problems) {
    if (!std::isfinite(row.objective)) return "the mean objective is not finite";
    // Judged on what the levels bake with (the row times each level's bases), the median over the levels it reaches.
    std::vector<double> ambient, emissive;
    for (const FitProblem& f : problems) {
        const FitWeights w = level_weights(f, row);
        if (!f.has_environment) ambient.push_back(kLuma[0] * w[0] + kLuma[1] * w[1] + kLuma[2] * w[2]);
        if (std::any_of(f.columns[kFitEmissive].begin(), f.columns[kFitEmissive].end(), [](f32 v) { return v > 0; })) emissive.push_back(w[3]);
    }
    const auto median = [](std::vector<double>& v) {
        std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(v.size() / 2), v.end());
        return v[v.size() / 2];
    };
    char why[160];
    if (!ambient.empty())
        if (const double a = median(ambient); !(a >= kGlobalAmbientRange[0] && a <= kGlobalAmbientRange[1])) {
            std::snprintf(why, sizeof why, "ambient luminance %.3g is outside [%g, %g]", a, kGlobalAmbientRange[0], kGlobalAmbientRange[1]);
            return why;
        }
    if (!emissive.empty())
        if (const double e = median(emissive); !(e >= kGlobalEmissiveRange[0] && e <= kGlobalEmissiveRange[1])) {
            std::snprintf(why, sizeof why, "emissive_scale %.3g is outside [%g, %g]", e, kGlobalEmissiveRange[0], kGlobalEmissiveRange[1]);
            return why;
        }
    return {};
}

}  // namespace echo::bakes
