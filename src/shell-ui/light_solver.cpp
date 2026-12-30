#include <ui/light_solver.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <iomanip>
#include <limits>
#include <map>
#include <numeric>
#include <set>
#include <thread>
#include <unordered_map>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <echo/bakes/bake.hpp>
#include <echo/bakes/bake_inputs.hpp>
#include <echo/bakes/light_triangulate.hpp>
#include <echo/document-model/scene_lights.hpp>
#include <echo/foundation/gpu_guard.hpp>
#include <echo/foundation/hex_key.hpp>
#include <echo/foundation/id_name.hpp>
#include <ui/bake_job.hpp>
#include <ui/controller.hpp>
#include <ui/derived_light_set.hpp>
#include <ui/lighting_derivation.hpp>

#include "bake/dxr_baker.hpp"
#include "bake_device.hpp"

namespace echo::ui {
namespace {

namespace rb = render::bake;
namespace gpu = bakes::gpu;
using bakes::SourceKind;

constexpr u32 kNone = 0xFFFFFFFFu;
constexpr double kLum[3] = {0.2126, 0.7152, 0.0722};
constexpr u64 kTagBudgetBytes = u64{256} << 20;   // tag channels per GPU run
// The nonlinear grid: range (with fade_range) scales, falloff exponents, spot cone scales.
constexpr double kRangeScales[] = {0.6, 0.8, 1.0, 1.25, 1.6};
constexpr u32 kExponents[] = {1, 2, 3};
constexpr double kConeScales[] = {0.8, 1.0, 1.25};

std::string first_error(std::span<const Diagnostic> ds) { return ds.empty() ? std::string("no diagnostic") : ds.front().message; }

f32 sh9_irradiance(const f32* sh, int c, Vec3 n) {
    constexpr f32 kPi = 3.14159265f;
    const auto s = [&](int k) { return sh[k * 3 + c]; };
    const f32 band1 = 0.488603f * (s(1) * n.y + s(2) * n.z + s(3) * n.x);
    const f32 band2 = 1.092548f * (s(4) * n.x * n.y + s(5) * n.y * n.z + s(7) * n.x * n.z) +
                      0.315392f * s(6) * (3.f * n.z * n.z - 1.f) + 0.546274f * s(8) * (n.x * n.x - n.y * n.y);
    return kPi * 0.282095f * s(0) + 2.f * kPi / 3.f * band1 + kPi / 4.f * band2;
}

double lum3(const double c[3]) { return kLum[0] * c[0] + kLum[1] * c[1] + kLum[2] * c[2]; }
double lum3(const f32 c[3]) { return kLum[0] * c[0] + kLum[1] * c[1] + kLum[2] * c[2]; }
double lum_x(const std::array<double, 3>& x) { return kLum[0] * x[0] + kLum[1] * x[1] + kLum[2] * x[2]; }

struct Candidate { u32 set{}, texel{}, chart{}; Vec3 pos{}, nrm{}; };

// The machine GPU lock, held by the solver itself (LightSolveOptions::gpu_slice_minutes) so a long tagged bake lets
// other jobs in: yield() hands it over between GPU runs once it has been held a slice. Waits never time out.
class GpuSlice {
public:
    using Clock = std::chrono::steady_clock;
    explicit GpuSlice(u32 minutes) : slice_(std::chrono::minutes(minutes)) {}
    ~GpuSlice() { release(); }
    GpuSlice(const GpuSlice&) = delete;
    GpuSlice& operator=(const GpuSlice&) = delete;

    void take() {
        if (slice_.count() == 0) return;
        const auto asked = Clock::now();
        gpusafe::MachineLock::instance().acquire([] { return false; }, [] {
            std::printf("gpu lock: held by another job, waiting\n");
            std::fflush(stdout);
        });
        held_ = true;
        since_ = Clock::now();
        waited_ += since_ - asked;
    }
    void yield() {
        if (!held_ || Clock::now() - since_ < slice_) return;
        release();
        take();
        ++yields_;
    }
    void release() {
        if (!held_) return;
        gpusafe::MachineLock::instance().release();
        held_ = false;
    }
    u32 yields() const { return yields_; }
    double waited_minutes() const { return std::chrono::duration<double, std::ratio<60>>(waited_).count(); }

private:
    Clock::duration slice_, waited_{};
    Clock::time_point since_{};
    bool held_{};
    u32 yields_{};
};

// The twin-light noise of each traced site (one light and its identical twin) as the paths accumulate: per
// checkpoint and twin, |log2(a / b)| on each texel both reach, and the texels only one of them reaches.
struct TwinCurve {
    struct Twin { std::array<u32, 4> sources; std::string label; };   // GPU sources: a direct, a bounce, b direct, b bounce
    std::vector<Twin> twins;
    std::vector<u32> checkpoints;                       // cumulative paths per texel, ascending; the last is the total
    std::vector<std::vector<std::vector<float>>> err;   // [checkpoint][twin]
    std::vector<std::vector<u32>> one_sided;            // [checkpoint][twin]
    double reach_share{};

    void start(u32 samples, u32 batch) {
        checkpoints.clear();
        for (u64 n = batch; n < samples; n *= 2) checkpoints.push_back(static_cast<u32>(n));
        checkpoints.push_back(samples);
        err.assign(checkpoints.size(), std::vector<std::vector<float>>(twins.size()));
        one_sided.assign(checkpoints.size(), std::vector<u32>(twins.size(), 0));
    }
};

// The tagged configuration: every light in the tree with its bounce (a Runtime only light too, as a runtime
// route), emission traced, and the sky under the model being fitted (unit radiance where the law has none).
struct TagConfig {
    std::vector<bakes::LightRule> rules;    // as gathered
    std::vector<bool> baked;                // BakeLight::baked as gathered
    bakes::LightAssignment assignment;      // as gathered
    bakes::AmbientModel sky{bakes::AmbientModel::ShortRangeSky};
};

void configure_tag(bakes::BakeInputs& in, const TagConfig& base) {
    in.assignment = base.assignment;
    in.assignment.ambient = base.sky;
    const bakes::Rgb& a = in.assignment.ambient_radiance;
    if (!(a.r > 0 || a.g > 0 || a.b > 0)) in.assignment.ambient_radiance = {1, 1, 1};
    in.assignment.emissive.route = bakes::LightRoute::InGi;
    for (std::size_t i = 0; i < in.lights.size(); ++i) {
        bakes::LightRule rule = base.rules[i];
        if (rule.route == bakes::LightRoute::Ignored) rule.route = bakes::LightRoute::RuntimeOnly;
        rule.bounce_in_gi = true;
        in.lights[i].rule = rule;
    }
}

// Only `lights` (as given), nothing else: the grid's runs.
void configure_isolated(bakes::BakeInputs& in, const TagConfig& base, std::span<const u32> lights) {
    configure_tag(in, base);
    in.assignment.ambient = bakes::AmbientModel::None;
    in.assignment.emissive.route = bakes::LightRoute::Ignored;
    for (bakes::BakeLight& l : in.lights) l.rule = {bakes::LightRoute::Ignored, false};
    for (const u32 i : lights) {
        bakes::LightRule rule = base.rules[i];
        if (rule.route == bakes::LightRoute::Ignored) rule.route = bakes::LightRoute::RuntimeOnly;
        rule.bounce_in_gi = true;
        in.lights[i].rule = rule;
    }
}

// LightTree::lights is the non-Ignored lights in row order, less any whose mask meets no surface: match by
// position and radiance in order.
std::vector<u32> tree_to_inputs(const bakes::LightTree& tree, const bakes::BakeInputs& in) {
    std::vector<u32> out;
    std::size_t next = 0;
    for (const gpu::Light& g : tree.lights) {
        u32 found = kNone;
        for (std::size_t i = next; i < in.lights.size(); ++i) {
            const bakes::BakeLight& l = in.lights[i];
            if (l.rule.route == bakes::LightRoute::Ignored) continue;
            const bool same_pos = l.kind == bakes::LightKind::Directional ||
                                  (std::abs(g.pos[0] - l.position.x) < 1e-3f && std::abs(g.pos[1] - l.position.y) < 1e-3f &&
                                   std::abs(g.pos[2] - l.position.z) < 1e-3f);
            if (same_pos) {
                found = static_cast<u32>(i);
                next = i + 1;
                break;
            }
        }
        out.push_back(found);
    }
    return out;
}

struct Tagger {
    rb::DxrBaker& dxr;
    LightFitLevel& L;
    const std::vector<Candidate>& cands;
    u32 samples{};
    u64 seed{};
    u32 batch{};                   // paths per GPU run; 0 = all in one
    GpuSlice* slice{};
    TwinCurve* curve{};
    std::vector<u32> tree_light;   // tree index -> BakeInputs::lights index
    u32 sources{}, material_base{};
    bool firefly_clamp{};

    std::string prepare() {
        const bakes::LightTree tree = bakes::build_light_tree(L.in);
        tree_light = tree_to_inputs(tree, L.in);
        if (std::find(tree_light.begin(), tree_light.end(), kNone) != tree_light.end())
            return "a light tree entry matches no gathered light";
        material_base = 1 + 2 * static_cast<u32>(tree.lights.size());
        sources = material_base + static_cast<u32>(L.in.materials.size()) + 1;
        dxr.set_firefly_clamp(firefly_clamp);
        if (Status s = dxr.set_lights(tree.lights); !s.ok()) return first_error(s.diagnostics());
        if (Status s = dxr.prepare_gi(L.in, tree); !s.ok()) return first_error(s.diagnostics());
        if (Result<rb::RayRates> r = dxr.measure(1u << 21); !r.ok()) return first_error(r.diagnostics());
        return {};
    }

    // Tags `picked` (candidate indices) and appends them to `p`: one SolveTexel each, entries keyed by the
    // GPU's source index (decoded by the caller). `in_accum(source)` says which channels the untagged SH holds.
    template <class InAccum>
    std::string run(std::span<const u32> picked, bakes::TagProblem& p, std::vector<u32>& cand_of_texel, InAccum in_accum,
                    double* lin_max, double* lin_sum, u32* lin_n) {
        std::map<u32, std::vector<u32>> by_set;
        for (const u32 c : picked) by_set[cands[c].set].push_back(c);
        const u32 chunk = static_cast<u32>(std::max<u64>(1, kTagBudgetBytes / (u64{sources} * 12)));
        render::BakeProgress progress;
        const std::atomic<bool> never{false};
        const f32 inv = 1.f / static_cast<f32>(samples);
        const u32 per_run = batch == 0 ? samples : std::min(batch, samples);
        for (const auto& [set, list] : by_set) {
            if (Result<std::vector<gpu::Texel>> g = dxr.build_gbuffer(L.in, L.plan, set, false); !g.ok())
                return "build_gbuffer: " + first_error(g.diagnostics());
            for (std::size_t first = 0; first < list.size(); first += chunk) {
                const std::size_t count = std::min<std::size_t>(chunk, list.size() - first);
                std::vector<u32> slots(std::size_t{rb::kSetSize} * rb::kSetSize, kNone);
                for (std::size_t j = 0; j < count; ++j) slots[cands[list[first + j]].texel] = static_cast<u32>(j);
                // Each run is an independent estimate (its own seed); the sums add up to `samples` paths.
                std::vector<f32> tag_sum;
                std::vector<f32> sh_sum(lin_n ? count * 27 : 0, 0.f);
                u32 done = 0, checkpoint = 0;
                for (u32 run_index = 0; done < samples; ++run_index) {
                    const u32 n = std::min(per_run, samples - done);
                    Result<std::vector<f32>> tags = dxr.run_gi_tag(set, slots, static_cast<u32>(count), sources, material_base, n,
                                                                   static_cast<u32>(seed + run_index), progress, never);
                    if (!tags.ok()) return "run_gi_tag: " + first_error(tags.diagnostics());
                    if (tag_sum.empty()) tag_sum = std::move(tags.value());
                    else
                        for (std::size_t i = 0; i < tag_sum.size(); ++i) tag_sum[i] += tags.value()[i];
                    if (lin_n) {
                        Result<std::vector<gpu::Accum>> accum = dxr.read_accumulators();
                        if (!accum.ok()) return first_error(accum.diagnostics());
                        for (std::size_t j = 0; j < count; ++j)
                            for (int k = 0; k < 27; ++k) sh_sum[j * 27 + k] += accum.value()[cands[list[first + j]].texel].sh[k];
                    }
                    done += n;
                    if (curve && checkpoint < curve->checkpoints.size() && done == curve->checkpoints[checkpoint])
                        record_twins(checkpoint++, tag_sum, std::span<const u32>(list).subspan(first, count), done);
                    if (slice) slice->yield();
                }
                for (std::size_t j = 0; j < count; ++j) {
                    const Candidate& c = cands[list[first + j]];
                    bakes::SolveTexel t;
                    t.set = c.set;
                    t.texel = c.texel;
                    t.chart = c.chart;
                    t.pos = c.pos;
                    std::copy(&L.stock_e[c.set][u64{c.texel} * 3], &L.stock_e[c.set][u64{c.texel} * 3] + 3, t.stock);
                    t.first = static_cast<u32>(p.entries.size());
                    double sum[3]{};
                    const f32* row = &tag_sum[j * u64{sources} * 3];
                    for (u32 s = 0; s < sources; ++s) {
                        const f32* v = row + u64{s} * 3;
                        if (v[0] == 0.f && v[1] == 0.f && v[2] == 0.f) continue;
                        bakes::TagEntry e{s, {v[0] * inv, v[1] * inv, v[2] * inv}};
                        if (in_accum(s))
                            for (int k = 0; k < 3; ++k) sum[k] += e.rgb[k];
                        p.entries.push_back(e);
                    }
                    t.count = static_cast<u32>(p.entries.size()) - t.first;
                    p.texels.push_back(t);
                    cand_of_texel.push_back(list[first + j]);
                    if (lin_n) {
                        f32 sh[27];
                        for (int k = 0; k < 27; ++k) sh[k] = sh_sum[j * 27 + k] * inv;
                        double ref[3];
                        for (int k = 0; k < 3; ++k) ref[k] = sh9_irradiance(sh, k, c.nrm);
                        const double scale = std::max(std::abs(lum3(ref)), 0.01 * L.median);
                        double diff[3];
                        for (int k = 0; k < 3; ++k) diff[k] = std::abs(sum[k] - ref[k]);
                        const double rel = lum3(diff) / scale;
                        *lin_max = std::max(*lin_max, rel);
                        *lin_sum += rel;
                        ++*lin_n;
                    }
                }
            }
        }
        return {};
    }

    // `sums` holds `paths` paths per texel of `texels` (candidate indices), `sources` x rgb each.
    void record_twins(std::size_t checkpoint, const std::vector<f32>& sums, std::span<const u32> texels, u32 paths) {
        const double floor = 0.1 * L.median;
        for (std::size_t w = 0; w < curve->twins.size(); ++w) {
            const std::array<u32, 4>& s = curve->twins[w].sources;
            for (std::size_t j = 0; j < texels.size(); ++j) {
                const f32* row = &sums[j * u64{sources} * 3];
                double a[3], b[3];
                for (int k = 0; k < 3; ++k) {
                    a[k] = (row[u64{s[0]} * 3 + k] + row[u64{s[1]} * 3 + k]) / paths;
                    b[k] = (row[u64{s[2]} * 3 + k] + row[u64{s[3]} * 3 + k]) / paths;
                }
                const Candidate& c = cands[texels[j]];
                const double stock = std::max(lum3(&L.stock_e[c.set][u64{c.texel} * 3]), floor);
                const double la = lum3(a), lb = lum3(b);
                if (0.5 * (la + lb) <= curve->reach_share * stock) continue;
                if (la > 0 && lb > 0) curve->err[checkpoint][w].push_back(static_cast<f32>(std::abs(std::log2(la / lb))));
                else ++curve->one_sided[checkpoint][w];
            }
        }
    }
};

// Weighted local least squares for one group's channel scale on `texels`, the rest of the model held.
double local_sse(const bakes::TagProblem& p, const std::vector<u32>& texels, const std::vector<std::array<double, 3>>& other,
              const std::vector<std::array<double, 3>>& col, double floor) {
    double sse = 0.0;
    for (int c = 0; c < 3; ++c) {
        double num = 0, den = 0;
        for (std::size_t j = 0; j < texels.size(); ++j) {
            const double w = 1.0 / std::max(lum3(p.texels[texels[j]].stock), floor);
            num += w * w * col[j][c] * (p.texels[texels[j]].stock[c] - other[j][c]);
            den += w * w * col[j][c] * col[j][c];
        }
        const double a = den > 0 ? std::max(0.0, num / den) : 0.0;
        for (std::size_t j = 0; j < texels.size(); ++j) {
            const double w = 1.0 / std::max(lum3(p.texels[texels[j]].stock), floor);
            const double r = w * (other[j][c] + a * col[j][c] - p.texels[texels[j]].stock[c]);
            sse += kLum[c] * r * r;
        }
    }
    return sse;
}

// ── Derived lights ──

bool derive_on_solved_row(const LightSolveOptions& o) {
    return (!o.derive.empty() || !o.plants.empty() || !o.control_sites.empty()) && !o.derive_universal;
}

// Per checkpoint: the median twin |log2| over every twin's texels, and per twin into <dump>/noise_curve.tsv.
template <class Say>
void report_twin_curve(TwinCurve& curve, const std::string& dump, Say say) {
    if (curve.twins.empty()) return;
    const auto median = [](std::vector<float> v) {
        if (v.empty()) return std::nan("");
        std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end());
        return static_cast<double>(v[v.size() / 2]);
    };
    std::FILE* tsv = dump.empty() ? nullptr : std::fopen((dump + "/noise_curve.tsv").c_str(), "w");
    if (tsv) std::fprintf(tsv, "paths\ttwin\ttexels\tmedian_abs_log2\tone_sided\n");
    for (std::size_t c = 0; c < curve.checkpoints.size(); ++c) {
        std::vector<float> all;
        u32 one_sided = 0;
        for (std::size_t w = 0; w < curve.twins.size(); ++w) {
            const std::vector<float>& e = curve.err[c][w];
            all.insert(all.end(), e.begin(), e.end());
            one_sided += curve.one_sided[c][w];
            if (tsv)
                std::fprintf(tsv, "%u\t%s\t%zu\t%.4f\t%u\n", curve.checkpoints[c], curve.twins[w].label.c_str(), e.size(), median(e),
                             curve.one_sided[c][w]);
        }
        say("noise: %u paths: twin |log2| median %.3f EV over %zu reached texels of %zu twins, %u reached by one twin only\n",
            curve.checkpoints[c], median(all), all.size(), curve.twins.size(), one_sided);
    }
    if (tsv) std::fclose(tsv);
}

std::array<std::vector<double>, 3> weights_of(const bakes::SolveResult& r) {
    std::array<std::vector<double>, 3> x;
    for (int c = 0; c < 3; ++c)
        for (const bakes::ParamFit& f : r.params) x[c].push_back(f.x[c]);
    return x;
}

double distance(Vec3 a, Vec3 b) { return std::hypot(a.x - b.x, a.y - b.y, a.z - b.z); }

constexpr u32 kMinPlantReach = 50;   // T-A2: texels per fold a plant must light to be a fair control

// One column per traced site light (a site whose light reached no texel has none), mirror pairs among them. With
// `twins`, light k + 1 is light k's twin (add_site).
struct SiteColumns { std::vector<bakes::DeriveColumn> cols; std::vector<u32> site; };
SiteColumns site_columns(const bakes::TagProblem& p, const std::vector<u32>& lights, const std::vector<DeriveSite>& sites, bool twins) {
    SiteColumns out;
    std::vector<Vec3> positions;
    const auto sources_of = [&](u32 light) {
        std::array<u32, 2> found{kNone, kNone};
        for (u32 s = 0; s < p.sources.size(); ++s) {
            if (p.sources[s].index != light) continue;
            if (p.sources[s].kind == SourceKind::LightDirect) found[0] = s;
            if (p.sources[s].kind == SourceKind::LightBounce) found[1] = s;
        }
        return found;
    };
    for (u32 k = 0; k < lights.size(); ++k) {
        const auto [direct, bounce] = sources_of(lights[k]);
        if (direct == kNone || bounce == kNone) continue;
        out.cols.push_back({direct, bounce, sites[k].pos, std::nullopt, std::nullopt, sites[k].range});
        if (const std::array<u32, 2> twin = sources_of(lights[k] + 1); twins && twin[0] != kNone && twin[1] != kNone) out.cols.back().twin = twin;
        out.site.push_back(k);
        positions.push_back(sites[k].pos);
    }
    const std::vector<std::optional<u32>> partners = bakes::mirror_partners(positions);
    for (std::size_t j = 0; j < out.cols.size(); ++j) out.cols[j].mirror = partners[j];
    return out;
}

// `extra(t, k)` added to every texel's stock.
template <class Extra>
bakes::TagProblem planted(const bakes::TagProblem& p, Extra extra) {
    bakes::TagProblem q = p;
    for (std::size_t t = 0; t < q.texels.size(); ++t)
        for (int k = 0; k < 3; ++k) q.texels[t].stock[k] += static_cast<f32>(extra(t, k));
    return q;
}

template <class Say>
std::string derive_lights_step(const bakes::TagProblem& p, const bakes::ParamMap& fit_map, const std::array<std::vector<double>, 3>& x,
                               const LightSolveOptions& o, const std::vector<u32>& derive_light, const std::vector<u32>& control_light,
                               const std::vector<u32>& plant_light, const std::vector<u32>& bug_light, const std::vector<DeriveSite>& bug_sites,
                               const std::vector<Vec3>& normals, LightSolveResult& out, Say say) {
    // A4's alternatives: every editable param, named by the first source it scales.
    std::vector<bakes::DeriveAlternative> alts(fit_map.params);
    std::vector<bool> named(fit_map.params, false);
    for (u32 s = 0; s < p.sources.size(); ++s) {
        const u32 k = fit_map.param_of_source[s];
        if (k == kNone || named[k]) continue;
        named[k] = true;
        const bakes::SolveSource& src = p.sources[s];
        if (src.kind == SourceKind::Ambient) alts[k] = {bakes::LsAlternative::LocalAmbient, 0, bakes::kLsAltScaleMaxAmbientEmitter};
        else if (src.kind == SourceKind::Emissive) alts[k] = {bakes::LsAlternative::Emitter, src.index, bakes::kLsAltScaleMaxAmbientEmitter};
        else alts[k] = {bakes::LsAlternative::Light, src.index, bakes::kLsAltScaleMaxLight};
    }
    const auto dump = [&](const char* name, const bakes::TagProblem& q, const std::array<std::vector<double>, 3>& xq,
                          const std::vector<bakes::DeriveColumn>& cols) {
        if (o.derive_dump.empty()) return;
        const std::string path = o.derive_dump + "/" + name + ".derive";
        const bool saved = bakes::save_derive_problem(path, {q, fit_map, xq, alts, cols, normals});
        say("derive: %s %s\n", saved ? "saved" : "could not save", path.c_str());
    };
    const auto print = [&](const bakes::DeriveResult& r, const SiteColumns& sc, const std::vector<DeriveSite>& sites, const char* what) {
        for (const std::string& line : r.trace) say("derive %s: %s\n", what, line.c_str());
        for (const bakes::DerivedFit& f : r.kept) {
            const DeriveSite& site = sites[sc.site[f.column]];
            say("derive %s: KEPT column %u %s at (%.2f, %.2f, %.2f), moved %.2f m from its site: rgb %.4g %.4g %.4g; held-out MAE A %.3f -> %.3f, "
                "B %.3f -> %.3f EV; EV A %+.3f -> %+.3f, B %+.3f -> %+.3f; SSE ratio %.3f / %.3f; footprint %u\n",
                what, f.column, site.label.c_str(), f.pos.x, f.pos.y, f.pos.z, distance(f.pos, site.pos), f.rgb[0], f.rgb[1], f.rgb[2], f.fold_a.mae_before,
                f.fold_a.mae_after, f.fold_b.mae_before, f.fold_b.mae_after, f.fold_a.ev_before, f.fold_a.ev_after, f.fold_b.ev_before,
                f.fold_b.ev_after, f.fold_a.sse_ratio, f.fold_b.sse_ratio, f.footprint);
        }
        for (const bakes::DeriveRejection& j : r.rejected) {
            const DeriveSite& site = sites[sc.site[j.column]];
            say("derive %s: REJECTED column %u %s at (%.2f, %.2f, %.2f): %s: %s\n", what, j.column, site.label.c_str(), site.pos.x,
                site.pos.y, site.pos.z, std::string(bakes::ls_reason_code(j.reason)).c_str(), j.detail.c_str());
        }
    };

    if (!derive_light.empty()) {
        const SiteColumns sc = site_columns(p, derive_light, o.derive, true);
        say("derive: %zu candidates, %zu traced, %zu mirror-paired\n", o.derive.size(), sc.cols.size(),
            static_cast<std::size_t>(std::count_if(sc.cols.begin(), sc.cols.end(), [](const auto& c) { return c.mirror.has_value(); })));
        dump("level", p, x, sc.cols);
        const bakes::DeriveResult r = bakes::derive_lights(p, fit_map, x, alts, sc.cols, normals);
        print(r, sc, o.derive, "level");
        for (const bakes::DerivedFit& f : r.kept) {
            DerivedLightFit d;
            d.site = o.derive[sc.site[f.column]];
            d.site.pos = f.pos;
            const double peak = std::max({f.rgb[0], f.rgb[1], f.rgb[2]});
            d.colour = {static_cast<f32>(f.rgb[0] / peak), static_cast<f32>(f.rgb[1] / peak), static_cast<f32>(f.rgb[2] / peak)};
            d.intensity = static_cast<f32>(peak);
            d.fold_a = f.fold_a;
            d.fold_b = f.fold_b;
            d.pair = f.pair;
            out.derived.push_back(d);
        }
        for (const bakes::DeriveRejection& j : r.rejected)
            out.derive_rejected.push_back(o.derive[sc.site[j.column]].label + ": " + std::string(bakes::ls_reason_code(j.reason)) + ": " + j.detail);
    }
    if (o.plants.empty() && o.control_sites.empty()) return {};

    const SiteColumns control = site_columns(p, control_light, o.control_sites, true);
    const auto check = [&](bool ok, std::string what) {
        say("%s derive control: %s\n", ok ? "PASS" : "FAIL", what.c_str());
        out.derive_checks.emplace_back(ok, std::move(what));
    };
    // Must-fail: stock as it is keeps no control site.
    {
        dump("no_plant", p, x, control.cols);
        const bakes::DeriveResult r = bakes::derive_lights(p, fit_map, x, alts, control.cols, normals);
        print(r, control, o.control_sites, "no-plant");
        check(r.kept.empty(), "no plant: no control site is kept (" + std::to_string(r.kept.size()) + " kept)");
    }
    // T-A2: each plant at its given intensity (DERIVE_TRI section 3's), else sized so its light within 5 m equals
    // stock's there (summed over the texels it reaches).
    {
        const SiteColumns plants = site_columns(p, plant_light, o.plants, false);
        std::vector<std::vector<std::array<double, 3>>> col(plants.cols.size(), std::vector<std::array<double, 3>>(p.texels.size()));
        std::vector<double> scale(plants.cols.size(), 0.0);
        for (std::size_t j = 0; j < plants.cols.size(); ++j) {
            double stock_near = 0, plant_near = 0;
            for (std::size_t t = 0; t < p.texels.size(); ++t) {
                const bakes::SolveTexel& tx = p.texels[t];
                for (u32 e = tx.first; e < tx.first + tx.count; ++e)
                    if (p.entries[e].source == plants.cols[j].direct || p.entries[e].source == plants.cols[j].bounce)
                        for (int k = 0; k < 3; ++k) col[j][t][k] += p.entries[e].rgb[k];
                if (distance(tx.pos, plants.cols[j].pos) <= 5.f && lum3(col[j][t].data()) > 0) {
                    stock_near += lum3(tx.stock);
                    plant_near += lum3(col[j][t].data());
                }
            }
            const f32 given = o.plants[plants.site[j]].intensity;
            if (given > 0) scale[j] = given;
            else if (plant_near > 0) scale[j] = stock_near / plant_near;
        }
        const bakes::TagProblem q = planted(p, [&](std::size_t t, int k) {
            double v = 0;
            for (std::size_t j = 0; j < col.size(); ++j) v += scale[j] * col[j][t][k];
            return v;
        });
        const std::array<std::vector<double>, 3> xq = derive_on_solved_row(o) ? x : weights_of(bakes::solve_tagged(q, fit_map, o.solve));
        dump("planted", q, xq, control.cols);
        const bakes::DeriveResult r = bakes::derive_lights(q, fit_map, xq, alts, control.cols, normals);
        print(r, control, o.control_sites, "planted");
        // The must-fail arm: the seventh shift's rules, the greedy stop rule's outside rise and fold agreement against
        // the model as is, which charge a true light for the base's own local error (DERIVE_FIT.md, eighth shift).
        bakes::DeriveOptions stop_fixed;
        stop_fixed.stop_fixed = true;
        stop_fixed.fold_base = false;
        const bakes::DeriveResult legacy = bakes::derive_lights(q, fit_map, xq, alts, control.cols, normals, stop_fixed);
        print(legacy, control, o.control_sites, "planted-stop-fixed");
        // Section 3's plant tolerances: within 1 m, intensity within 30 % (the plant is white).
        const auto recovered = [&](const bakes::DeriveResult& fit, std::size_t j, double& best, double& got) {
            best = 1e30, got = 0;
            for (const bakes::DerivedFit& f : fit.kept)
                if (const double d = distance(f.pos, plants.cols[j].pos); d < best) best = d, got = lum3(f.rgb.data());
            return best <= 1.0 && std::abs(got - scale[j]) <= 0.3 * scale[j];
        };
        u32 fair = 0, recovered_now = 0, recovered_legacy = 0;
        for (std::size_t j = 0; j < plants.cols.size(); ++j) {
            const DeriveSite& plant = o.plants[plants.site[j]];
            // A fair control lights kMinPlantReach texels in each fold; a plant the lightmaps barely see cannot come back.
            u32 reach[2]{};
            for (std::size_t t = 0; t < q.texels.size(); ++t) {
                const u8 fold = bakes::ls_fold(q.texels[t].pos);
                if (fold != bakes::kLsFoldA && fold != bakes::kLsFoldB) continue;
                const double light[3] = {scale[j] * col[j][t][0], scale[j] * col[j][t][1], scale[j] * col[j][t][2]};
                reach[fold] += lum3(light) > 0 && lum3(light) >= bakes::kLsReachShare * lum3(q.texels[t].stock);
            }
            const bool is_fair = reach[bakes::kLsFoldA] >= kMinPlantReach && reach[bakes::kLsFoldB] >= kMinPlantReach;
            fair += is_fair;
            check(is_fair, "T-A2 plant " + plant.label + " is a fair control: it lights " + std::to_string(reach[bakes::kLsFoldA]) + " / " +
                               std::to_string(reach[bakes::kLsFoldB]) + " texels in folds A / B (>= " + std::to_string(kMinPlantReach) + " each)");
            double best, got, best_legacy, got_legacy;
            const bool now = recovered(r, j, best, got);
            recovered_now += now && is_fair;
            recovered_legacy += recovered(legacy, j, best_legacy, got_legacy) && is_fair;
            check(now, "T-A2 plant " + plant.label + " (intensity " + std::to_string(scale[j]) + ") comes back within 1 m and 30 %" +
                           (best < 1e29 ? " (nearest kept " + std::to_string(best) + " m, intensity " + std::to_string(got) + ")" : " (nothing kept)"));
        }
        check(recovered_legacy < recovered_now, "T-A2 must-fail arm: with the stop rule and fold agreement against the model as is, fewer fair plants come back (" +
                                                    std::to_string(recovered_legacy) + " vs " + std::to_string(recovered_now) + " of " +
                                                    std::to_string(fair) + ")");
        u32 stray = 0;
        for (const bakes::DerivedFit& f : r.kept) {
            bool close_to = false;
            for (const DeriveSite& plant : o.plants) close_to = close_to || distance(f.pos, plant.pos) <= 1.0;
            stray += !close_to;
        }
        check(plants.cols.size() == o.plants.size() && stray == 0,
              "T-A2: every plant traced (" + std::to_string(plants.cols.size()) + "/" + std::to_string(o.plants.size()) + "), no stray kept (" +
                  std::to_string(stray) + ")");
    }
    // T-A6: stock that one existing light or emitter explains brighter must not raise a light at it.
    const SiteColumns bugs = site_columns(p, bug_light, bug_sites, true);
    for (std::size_t j = 0; j < bugs.cols.size(); ++j) {
        const DeriveSite& site = bug_sites[bugs.site[j]];
        const bool law = site.label.starts_with("law");
        // The param the bug doubles: the light (or emissive) param carrying the most light within 3 m of the site.
        std::vector<double> carried(fit_map.params, 0.0);
        for (const bakes::SolveTexel& tx : p.texels) {
            if (distance(tx.pos, site.pos) > 3.f) continue;
            for (u32 e = tx.first; e < tx.first + tx.count; ++e) {
                const SourceKind kind = p.sources[p.entries[e].source].kind;
                const u32 k = fit_map.param_of_source[p.entries[e].source];
                const bool wanted = law ? kind == SourceKind::LightDirect || kind == SourceKind::LightBounce : kind == SourceKind::Emissive;
                if (k == kNone || !wanted) continue;
                const double c[3] = {x[0][k] * p.entries[e].rgb[0], x[1][k] * p.entries[e].rgb[1], x[2][k] * p.entries[e].rgb[2]};
                carried[k] += lum3(c);
            }
        }
        u32 param = kNone;
        for (u32 k = 0; k < fit_map.params; ++k)
            if (carried[k] > 0 && (param == kNone || carried[k] > carried[param])) param = k;
        if (param == kNone) {
            check(false, "T-A6 " + site.label + ": no editable source carries light at the site");
            continue;
        }
        const bakes::TagProblem q = planted(p, [&](std::size_t t, int k) {
            double v = 0;
            const bakes::SolveTexel& tx = p.texels[t];
            for (u32 e = tx.first; e < tx.first + tx.count; ++e)
                if (fit_map.param_of_source[p.entries[e].source] == param) v += x[k][param] * p.entries[e].rgb[k];
            return v;
        });
        const std::array<std::vector<double>, 3> xq = derive_on_solved_row(o) ? x : weights_of(bakes::solve_tagged(q, fit_map, o.solve));
        const SiteColumns one{{bugs.cols[j]}, {bugs.site[j]}};
        dump(law ? "law_bug" : "emitter_bug", q, xq, one.cols);
        const bakes::DeriveResult r = bakes::derive_lights(q, fit_map, xq, alts, one.cols, normals);
        print(r, one, bug_sites, law ? "law-bug" : "emitter-bug");
        const std::string why = r.rejected.empty() ? "not picked" : std::string(bakes::ls_reason_code(r.rejected.front().reason));
        check(r.kept.empty(), "T-A6 " + site.label + " (param " + std::to_string(param) + " doubled): no light kept (" + why + ")");
        // The arm that must fail: with the joint guard off the bug passes as a light, or the guard is untested here.
        bakes::DeriveOptions off;
        off.joint_guard = false;
        const bakes::DeriveResult m = bakes::derive_lights(q, fit_map, xq, alts, one.cols, normals, off);
        print(m, one, bug_sites, law ? "law-bug-guard-off" : "emitter-bug-guard-off");
        check(!m.kept.empty(), "T-A6 " + site.label + " must-fail arm: with the joint guard off it is kept (" +
                                   (m.rejected.empty() ? std::string("not picked") : std::string(bakes::ls_reason_code(m.rejected.front().reason))) + ")");
    }
    return {};
}

}  // namespace

namespace {

std::string solve_with_sky(const ExportSnapshot& unedited, const LightSolveOptions& o, bakes::AmbientModel sky, LightSolveResult& out,
                           std::FILE* report) {
    const auto say = [report](const char* fmt, auto... args) {
        if (report) std::fprintf(report, fmt, args...);
        std::printf(fmt, args...);
        std::fflush(stdout);
    };
    GpuSlice gpu(o.gpu_slice_minutes);
    gpu.take();
    Result<Microsoft::WRL::ComPtr<ID3D12Device>> device = bake_device();
    if (!device.ok()) return first_error(device.diagnostics());
    Result<std::unique_ptr<rb::DxrBaker>> made = rb::DxrBaker::create(device.value().Get());
    if (!made.ok()) return first_error(made.diagnostics());
    rb::DxrBaker& dxr = *made.value();
    // Derived lights are fitted over the level's solved row, the lighting a stock import bakes. A refit of the global
    // law leaves whole charts up to 2 EV off, which swamps a missing light.
    const bool solved_base = derive_on_solved_row(o);
    Result<bakes::LightAssignment> law = solved_base ? bake_law(unedited.document) : global_light_law();
    if (!law.ok()) return (solved_base ? "the solved row: " : "the global law: ") + first_error(law.diagnostics());
    if (solved_base && !bakes::is_fitted_row(law.value()))
        return "derived lights fit over the solved row, and " + unedited.level + " carries none (law source '" + law.value().source +
               "'); --solve-derive-universal fits over the global law";
    if (solved_base) say("derive base: the solved row (%s), every value as solved\n", law.value().source.c_str());
    Result<bakes::BakeInputs> gathered = gather_fit_inputs(unedited, law.value());
    if (!gathered.ok()) return "gather: " + first_error(gathered.diagnostics());
    LightFitLevel L;
    if (std::string why = sample_fit_level(dxr, unedited, std::move(gathered.value()), L, true); !why.empty()) return why;

    // Derived-light candidates, control sites, plants and the T-A6 bug sites ride the tagged bake as extra lights
    // after the level's own; the editable fit leaves them out.
    const u32 n_stock = static_cast<u32>(L.in.lights.size());
    const bool controls = !o.plants.empty() || !o.control_sites.empty();
    std::vector<DeriveSite> bug_sites;
    if (controls) {
        u32 strongest = kNone;
        for (u32 i = 0; i < n_stock; ++i) {
            const bakes::BakeLight& l = L.in.lights[i];
            if (l.kind == bakes::LightKind::Directional || l.rule.route != bakes::LightRoute::InGi) continue;
            const auto power = [](const bakes::BakeLight& b) { return (b.colour.r + b.colour.g + b.colour.b) * b.intensity * b.range * b.range; };
            if (strongest == kNone || power(l) > power(L.in.lights[strongest])) strongest = i;
        }
        if (strongest != kNone)
            bug_sites.push_back({L.in.lights[strongest].position, std::max(2.f, L.in.lights[strongest].range), "law bug (light row " + std::to_string(L.in.lights[strongest].row) + ")"});
        const std::vector<bakes::TriEmitter> lumps = bakes::emitter_lumps(L.in);
        const auto lump_lum = [](const bakes::TriEmitter& e) { return 0.2126 * e.power.r + 0.7152 * e.power.g + 0.0722 * e.power.b; };
        const auto top = std::max_element(lumps.begin(), lumps.end(), [&](const auto& a, const auto& b) { return lump_lum(a) < lump_lum(b); });
        if (top != lumps.end()) bug_sites.push_back({Vec3{top->pos.x + 0.5f * top->normal.x, top->pos.y + 0.5f * top->normal.y, top->pos.z + 0.5f * top->normal.z}, 6.f, "emitter bug"});
    }
    // A site's light, and (with `twin`) an identical second light right after it: their difference is the bake noise.
    const auto add_site = [&](const DeriveSite& site, bool twin) {
        bakes::BakeLight l;
        l.row = static_cast<u32>(L.in.lights.size());
        l.kind = bakes::LightKind::Point;
        l.flags = model::kLightFlagActive;
        l.usage = model::use_encoding(model::LightUse::BakedOnly).usage;
        l.position = site.pos;
        l.colour = {1, 1, 1};
        l.intensity = 1.f;
        l.range = l.fade_range = site.range;
        l.atten_exponent = 2.f;
        l.rule = {bakes::LightRoute::InGi, true};
        L.in.lights.push_back(l);
        const u32 first = static_cast<u32>(L.in.lights.size() - 1);
        if (twin) {
            l.row = static_cast<u32>(L.in.lights.size());
            L.in.lights.push_back(l);
        }
        return first;
    };
    std::vector<u32> derive_light, control_light, plant_light, bug_light;
    for (const DeriveSite& site : o.derive) derive_light.push_back(add_site(site, true));
    for (const DeriveSite& site : o.control_sites) control_light.push_back(add_site(site, true));
    for (const DeriveSite& site : o.plants) plant_light.push_back(add_site(site, false));
    for (const DeriveSite& site : bug_sites) bug_light.push_back(add_site(site, true));

    TagConfig base;
    base.assignment = L.in.assignment;
    base.sky = sky;
    for (const bakes::BakeLight& l : L.in.lights) {
        base.rules.push_back(l.rule);
        base.baked.push_back(l.baked);
    }
    configure_tag(L.in, base);
    out.ambient_basis = L.in.assignment.ambient_radiance;

    // Candidates: every in-chart texel of the charted sets; a chart is one TLAS row (instance, mesh ref).
    std::vector<Candidate> cands;
    for (const u32 set : L.sets) {
        Result<std::vector<gpu::Texel>> texels = dxr.build_gbuffer(L.in, L.plan, set, true);
        if (!texels.ok()) return "build_gbuffer: " + first_error(texels.diagnostics());
        for (u32 t = 0; t < texels.value().size(); ++t) {
            const gpu::Texel& x = texels.value()[t];
            if (x.instance == bakes::kNoIndex || std::isnan(L.normals[set][t].x)) continue;
            cands.push_back({set, t, x.instance, {x.pos[0], x.pos[1], x.pos[2]}, {x.nrm[0], x.nrm[1], x.nrm[2]}});
        }
    }
    std::vector<u32> chart_of(cands.size());
    for (std::size_t i = 0; i < cands.size(); ++i) chart_of[i] = cands[i].chart;

    Tagger tagger{dxr, L, cands, o.samples, o.seed, o.batch_samples, &gpu};
    tagger.firefly_clamp = o.firefly_clamp;
    if (std::string why = tagger.prepare(); !why.empty()) return "tagged pass: " + why;
    const std::vector<u32> tree_light = tagger.tree_light;
    const u32 T = static_cast<u32>(tree_light.size());

    TwinCurve curve;
    curve.reach_share = o.solve.reach_share;
    {
        std::vector<u32> tree_of(L.in.lights.size(), kNone);
        for (u32 k = 0; k < T; ++k) tree_of[tree_light[k]] = k;
        const auto add_twins = [&](const std::vector<u32>& lights, const std::vector<DeriveSite>& sites) {
            for (std::size_t j = 0; j < lights.size(); ++j) {
                const u32 a = tree_of[lights[j]], b = tree_of[lights[j] + 1];
                if (a != kNone && b != kNone) curve.twins.push_back({{1 + 2 * a, 2 + 2 * a, 1 + 2 * b, 2 + 2 * b}, sites[j].label});
            }
        };
        add_twins(derive_light, o.derive);
        add_twins(control_light, o.control_sites);
        add_twins(bug_light, bug_sites);
    }
    if (!curve.twins.empty()) {
        curve.start(o.samples, o.batch_samples == 0 ? o.samples : std::min(o.batch_samples, o.samples));
        tagger.curve = &curve;
    }
    const auto tag_started = std::chrono::steady_clock::now();

    // Decode GPU sources: 0 ambient, 1 + 2k / 2 + 2k tree light k, material_base + m.
    bakes::TagProblem p;
    p.sources.push_back({SourceKind::Ambient, 0, true});
    for (u32 k = 0; k < T; ++k) {
        const u32 i = tree_light[k];
        const bakes::LightRule r = base.rules[i];
        p.sources.push_back({SourceKind::LightDirect, i, r.route == bakes::LightRoute::InGi});
        p.sources.push_back({SourceKind::LightBounce, i, r.route != bakes::LightRoute::Ignored && r.bounce_in_gi});
    }
    for (u32 m = 0; m <= L.in.materials.size(); ++m)
        p.sources.push_back({SourceKind::Emissive, m, base.assignment.emissive.route == bakes::LightRoute::InGi});
    const auto in_accum = [&](u32 s) {
        return !(p.sources[s].kind == SourceKind::LightDirect && base.rules[p.sources[s].index].route != bakes::LightRoute::InGi);
    };

    const std::vector<u32> picked = bakes::pick_samples(chart_of, o.sampling, o.seed);
    std::vector<u32> cand_of_texel;
    double lin_max = 0, lin_sum = 0;
    u32 lin_n = 0;
    if (std::string why = tagger.run(picked, p, cand_of_texel, in_accum, &lin_max, &lin_sum, &lin_n); !why.empty()) return why;

    std::vector<double> stock_lums;
    for (const bakes::SolveTexel& t : p.texels) stock_lums.push_back(lum3(t.stock));
    std::nth_element(stock_lums.begin(), stock_lums.begin() + stock_lums.size() / 2, stock_lums.end());
    const double floor = 0.1 * std::max(1e-6, stock_lums.empty() ? 0.0 : stock_lums[stock_lums.size() / 2]);
    const auto reached_by_source = [&]() {
        std::vector<std::vector<u32>> reached(p.sources.size());
        for (std::size_t t = 0; t < p.texels.size(); ++t) {
            const bakes::SolveTexel& x = p.texels[t];
            for (u32 e = x.first; e < x.first + x.count; ++e)
                if (lum3(p.entries[e].rgb) > o.solve.reach_share * std::max(lum3(x.stock), floor))
                    reached[p.entries[e].source].push_back(cand_of_texel[t]);
        }
        return reached;
    };
    if (!o.sampling.full) {
        const std::vector<u32> extra = bakes::densify_samples(chart_of, picked, reached_by_source(), o.sampling, o.seed);
        if (!extra.empty()) {
            say("second pass: %zu texels for the sources short of %u\n", extra.size(), o.sampling.per_source);
            if (std::string why = tagger.run(extra, p, cand_of_texel, in_accum, &lin_max, &lin_sum, &lin_n); !why.empty()) return why;
        }
    }
    say("tagged: %zu texels x %u paths in %.1f min (gpu lock handed over %u times, %.1f min waited)\n", p.texels.size(), o.samples,
        std::chrono::duration<double, std::ratio<60>>(std::chrono::steady_clock::now() - tag_started).count(), gpu.yields(), gpu.waited_minutes());
    report_twin_curve(curve, o.derive_dump, say);
    out.linearity_max_rel = lin_max;
    out.linearity_mean_rel = lin_n ? lin_sum / lin_n : 0.0;
    out.linearity_texels = lin_n;
    out.texels_tagged = static_cast<u32>(p.texels.size());
    out.sources = static_cast<u32>(p.sources.size());

    // Coverage: every chart with a lit stock texel must hold a sample.
    std::map<u32, std::pair<u32, bool>> charts;   // chart -> (samples, lit)
    for (const Candidate& c : cands) {
        auto& [n, lit] = charts[c.chart];
        lit = lit || lum3(&L.stock_e[c.set][u64{c.texel} * 3]) > 0;
        (void)n;
    }
    for (const bakes::SolveTexel& t : p.texels) ++charts[t.chart].first;
    out.charts = static_cast<u32>(charts.size());
    for (const auto& [chart, v] : charts) {
        out.charts_sampled += v.first > 0;
        out.lit_charts_unsampled += v.first == 0 && v.second;
    }
    say("coverage: %u charts, %u sampled, %u lit charts unsampled; %u texels tagged (%zu candidates), %u sources\n",
        out.charts, out.charts_sampled, out.lit_charts_unsampled, out.texels_tagged, cands.size(), out.sources);
    say("linearity: %u texels, channel sum vs the untagged SH: mean %.2e, max %.2e (relative)\n", lin_n, out.linearity_mean_rel,
        out.linearity_max_rel);
    if (out.lit_charts_unsampled > 0) return std::to_string(out.lit_charts_unsampled) + " lit charts hold no sample";

    // Ties: mirrored lights share a weight.
    std::vector<bakes::LightKey> keys;
    for (const bakes::BakeLight& l : std::span(L.in.lights).first(n_stock))
        keys.push_back({static_cast<u32>(l.kind), l.position, {l.colour.r, l.colour.g, l.colour.b}, l.intensity, l.range, l.cone,
                        l.kind == bakes::LightKind::Spot ? l.direction : Vec3{}});
    std::vector<bakes::SurfacePoint> surface;
    surface.reserve(cands.size());
    for (const Candidate& c : cands) surface.push_back({c.pos, c.nrm});
    std::vector<u32> group = bakes::congruent_ties(keys, surface, bakes::mirrored_ties(keys));
    surface = {};
    if (!o.tie_mirrored) std::iota(group.begin(), group.end(), 0u);

    // Free fit: a weight per source (tie groups shared), the direct channels of runtime lights included.
    const u32 n_mat = static_cast<u32>(L.in.materials.size()) + 1;
    const u32 n_light = n_stock;
    const auto build_map = [&](auto&& param_key) {
        bakes::ParamMap m;
        std::map<u64, u32> ids;
        for (const bakes::SolveSource& s : p.sources) {
            const u64 key = param_key(s);
            if (key == ~u64{0}) {
                m.param_of_source.push_back(kNone);
                continue;
            }
            auto [it, fresh] = ids.emplace(key, static_cast<u32>(ids.size()));
            m.param_of_source.push_back(it->second);
        }
        m.params = static_cast<u32>(ids.size());
        m.fixed.assign(m.params, std::numeric_limits<double>::quiet_NaN());
        return m;
    };
    // Keys: ambient 0; light group g direct 1 + 2g, bounce 2 + 2g; material 1 + 2 n_light + m.
    const bakes::ParamMap free_map = build_map([&](const bakes::SolveSource& s) -> u64 {
        if (s.kind == SourceKind::Ambient) return 0;
        if (s.kind == SourceKind::Emissive) return 1 + 2ull * n_light + s.index;
        if (s.index >= n_light) return ~u64{0};
        return (s.kind == SourceKind::LightDirect ? 1 : 2) + 2ull * group[s.index];
    });
    out.free_fit = bakes::solve_tagged(p, free_map, o.solve);
    const auto param_of = [&](const bakes::ParamMap& m, SourceKind kind, u32 index) {
        for (std::size_t s = 0; s < p.sources.size(); ++s)
            if (p.sources[s].kind == kind && p.sources[s].index == index) return m.param_of_source[s];
        return kNone;
    };

    // Per light: does stock hold its direct term, its bounce?
    out.lights.resize(n_light);
    for (u32 i = 0; i < n_light; ++i) {
        FittedLight& f = out.lights[i];
        const bakes::BakeLight& l = L.in.lights[i];
        f.light = i;
        f.row = l.row;
        f.was_baked = base.baked[i];
        f.colour[0] = l.colour.r, f.colour[1] = l.colour.g, f.colour[2] = l.colour.b;
        f.intensity = l.intensity;
        const u32 pd = param_of(free_map, SourceKind::LightDirect, i), pb = param_of(free_map, SourceKind::LightBounce, i);
        const bool in_tree = pd != kNone;
        const bakes::ParamFit none{};
        const bakes::ParamFit& d = in_tree ? out.free_fit.params[pd] : none;
        const bakes::ParamFit& b = in_tree ? out.free_fit.params[pb] : none;
        f.direct = lum_x(d.x);
        f.bounce = lum_x(b.x);
        const bool d_signal = d.reach >= o.solve.min_reach, b_signal = b.reach >= o.solve.min_reach;
        if (!d_signal && !b_signal) {
            f.direct_baked = base.rules[i].route == bakes::LightRoute::InGi;
            f.bounce_baked = base.rules[i].route != bakes::LightRoute::Ignored && base.rules[i].bounce_in_gi;
            f.note = in_tree ? "too little signal" : "not in the light tree";
            continue;
        }
        f.direct_baked = d_signal && f.direct > 0.05 && f.direct >= 0.3 * (b_signal ? f.bounce : 0.0);
        f.bounce_baked = f.direct_baked || (b_signal && f.bounce > 0.05);
    }

    // The editable fit: one weight per light group over the channels stock holds, per material, the ambient.
    const auto editable_key = [&](const bakes::SolveSource& s) -> u64 {
        if (s.kind == SourceKind::Ambient) return 0;
        if (s.kind == SourceKind::Emissive) return 1 + 2ull * n_light + s.index;
        if (s.index >= n_light) return ~u64{0};
        const FittedLight& f = out.lights[s.index];
        if (s.kind == SourceKind::LightDirect ? !f.direct_baked : !f.bounce_baked) return ~u64{0};
        return 2 + 2ull * group[s.index];
    };
    bakes::ParamMap fit_map = build_map(editable_key);
    const auto light_param = [&](const bakes::ParamMap& m, u32 i) {
        const u32 b = param_of(m, SourceKind::LightBounce, i);
        return b != kNone ? b : param_of(m, SourceKind::LightDirect, i);
    };
    // Lights with too little signal keep their values.
    for (u32 i = 0; i < n_light; ++i)
        if (!out.lights[i].note.empty())
            if (const u32 k = light_param(fit_map, i); k != kNone) fit_map.fixed[k] = 1.0;
    out.fit = bakes::solve_tagged(p, fit_map, o.solve);

    // The nonlinear grid for the lights the linear fit leaves poor.
    if (o.grid) {
        std::array<std::vector<double>, 3> x;
        for (int c = 0; c < 3; ++c)
            for (const bakes::ParamFit& f : out.fit.params) x[c].push_back(f.x[c]);
        std::vector<std::pair<double, u32>> poor;   // (score, group leader)
        std::map<u32, std::vector<u32>> members;
        for (u32 i = 0; i < n_light; ++i) members[group[i]].push_back(i);
        for (const auto& [leader, list] : members) {
            const bakes::BakeLight& l = L.in.lights[leader];
            if (l.kind == bakes::LightKind::Directional || !out.lights[leader].note.empty()) continue;
            const u32 k = light_param(fit_map, leader);
            if (k == kNone || !out.fit.params[k].confident) continue;
            double err = 0;
            u32 n = 0;
            for (std::size_t t = 0; t < p.texels.size(); ++t) {
                const bakes::SolveTexel& s = p.texels[t];
                double own = 0, all = 0;
                for (u32 e = s.first; e < s.first + s.count; ++e) {
                    const u32 q = fit_map.param_of_source[p.entries[e].source];
                    if (q == kNone) continue;
                    double v = 0;
                    for (int c = 0; c < 3; ++c) v += kLum[c] * x[c][q] * p.entries[e].rgb[c];
                    all += v;
                    if (q == k) own += v;
                }
                if (all > 0 && own >= 0.5 * all) {
                    err += std::abs(std::log((all + 0.1 * floor) / (lum3(s.stock) + 0.1 * floor)));
                    ++n;
                }
            }
            if (n >= 50 && err / n > o.grid_threshold) poor.emplace_back(err / n * std::sqrt(static_cast<double>(n)), leader);
        }
        std::sort(poor.rbegin(), poor.rend());
        if (poor.size() > o.grid_lights) poor.resize(o.grid_lights);
        say("grid: %zu lights the linear fit leaves poor (re-tagged bakes of each light alone)\n", poor.size());
        for (const auto& [score, leader] : poor) {
            const std::vector<u32>& list = members[leader];
            const std::vector<bakes::BakeLight> original(L.in.lights.begin(), L.in.lights.end());
            const bakes::BakeLight& l0 = original[leader];
            const f32 reach = std::max(l0.range, l0.fade_range) * static_cast<f32>(kRangeScales[std::size(kRangeScales) - 1]);
            std::vector<u32> texels, cand_list;
            for (std::size_t t = 0; t < p.texels.size(); ++t) {
                for (const u32 i : list) {
                    const Vec3 d{p.texels[t].pos.x - original[i].position.x, p.texels[t].pos.y - original[i].position.y,
                                 p.texels[t].pos.z - original[i].position.z};
                    if (d.x * d.x + d.y * d.y + d.z * d.z <= reach * reach) {
                        texels.push_back(static_cast<u32>(t));
                        cand_list.push_back(cand_of_texel[t]);
                        break;
                    }
                }
            }
            if (texels.size() < 50) continue;
            std::vector<std::array<double, 3>> other(texels.size());
            const u32 k = light_param(fit_map, leader);
            for (std::size_t j = 0; j < texels.size(); ++j) {
                const bakes::SolveTexel& s = p.texels[texels[j]];
                for (u32 e = s.first; e < s.first + s.count; ++e) {
                    const u32 q = fit_map.param_of_source[p.entries[e].source];
                    if (q == kNone || q == k) continue;
                    for (int c = 0; c < 3; ++c) other[j][c] += x[c][q] * p.entries[e].rgb[c];
                }
            }
            struct Variant { double range{1}, cone{1}; u32 exponent{}; };
            std::vector<Variant> variants;
            const u32 exp0 = static_cast<u32>(std::lround(l0.atten_exponent));
            for (const double r : kRangeScales)
                for (const u32 e : kExponents) variants.push_back({r, 1.0, e});
            if (l0.kind == bakes::LightKind::Spot)
                for (const double cs : kConeScales)
                    if (cs != 1.0) variants.push_back({1.0, cs, exp0});
            double best_sse = std::numeric_limits<double>::infinity(), base_sse = best_sse;
            Variant best;
            bakes::TagProblem best_p;
            for (const Variant& v : variants) {
                for (const u32 i : list) {
                    bakes::BakeLight& l = L.in.lights[i];
                    l = original[i];
                    l.range = original[i].range * static_cast<f32>(v.range);
                    l.fade_range = original[i].fade_range * static_cast<f32>(v.range);
                    l.atten_exponent = static_cast<f32>(v.exponent);
                    if (l.kind == bakes::LightKind::Spot && v.cone != 1.0) {
                        l.cone = std::min(1.55f, original[i].cone * static_cast<f32>(v.cone));
                        l.cone_cos_outer = std::cos(l.cone);
                        l.cone_cos_inner = std::cos(std::min(l.cone, std::acos(std::clamp(original[i].cone_cos_inner, -1.f, 1.f)) *
                                                                       static_cast<f32>(v.cone)));
                    }
                }
                configure_isolated(L.in, base, list);
                Tagger iso{dxr, L, cands, o.samples, o.seed, o.batch_samples, &gpu};
                if (std::string why = iso.prepare(); !why.empty()) return "grid: " + why;
                bakes::TagProblem q;
                std::vector<u32> q_cand;
                if (std::string why = iso.run(cand_list, q, q_cand, [](u32) { return true; }, nullptr, nullptr, nullptr); !why.empty())
                    return "grid: " + why;
                // The run orders texels by set: put them back in this light's order.
                std::unordered_map<u32, u32> q_of_cand;
                for (u32 j = 0; j < q_cand.size(); ++j) q_of_cand[q_cand[j]] = j;
                bakes::TagProblem ordered;
                ordered.sources = q.sources;
                for (const u32 cand : cand_list) {
                    bakes::SolveTexel s = q.texels[q_of_cand.at(cand)];
                    const u32 first = static_cast<u32>(ordered.entries.size());
                    ordered.entries.insert(ordered.entries.end(), q.entries.begin() + s.first, q.entries.begin() + s.first + s.count);
                    s.first = first;
                    ordered.texels.push_back(s);
                }
                q = std::move(ordered);
                std::vector<std::array<double, 3>> col(texels.size());
                for (std::size_t j = 0; j < texels.size(); ++j) {
                    const bakes::SolveTexel& s = q.texels[j];
                    for (u32 e = s.first; e < s.first + s.count; ++e) {
                        const u32 src = q.entries[e].source;
                        if (src == 0 || src >= iso.material_base) continue;
                        const bool direct = (src - 1) % 2 == 0;
                        const FittedLight& f = out.lights[iso.tree_light[(src - 1) / 2]];
                        if (direct ? !f.direct_baked : !f.bounce_baked) continue;
                        for (int c = 0; c < 3; ++c) col[j][c] += q.entries[e].rgb[c];
                    }
                }
                const double sse = local_sse(p, texels, other, col, floor);
                const bool identity = v.range == 1.0 && v.cone == 1.0 && v.exponent == exp0;
                if (identity) base_sse = sse;
                if (sse < best_sse) {
                    best_sse = sse;
                    best = v;
                    best_p = std::move(q);
                }
            }
            const bool take = best_sse < 0.9 * base_sse && !(best.range == 1.0 && best.cone == 1.0 && best.exponent == exp0);
            if (!take) {
                for (const u32 i : list) L.in.lights[i] = original[i];
                continue;
            }
            for (const u32 i : list) {
                L.in.lights[i] = original[i];
                bakes::BakeLight& l = L.in.lights[i];
                l.range *= static_cast<f32>(best.range);
                l.fade_range *= static_cast<f32>(best.range);
                l.atten_exponent = static_cast<f32>(best.exponent);
                if (l.kind == bakes::LightKind::Spot && best.cone != 1.0) {
                    l.cone = std::min(1.55f, original[i].cone * static_cast<f32>(best.cone));
                    l.cone_cos_outer = std::cos(l.cone);
                    l.cone_cos_inner = std::cos(std::min(l.cone, std::acos(std::clamp(original[i].cone_cos_inner, -1.f, 1.f)) *
                                                                   static_cast<f32>(best.cone)));
                }
                out.lights[i].range_scale = best.range;
                out.lights[i].cone_scale = best.cone;
                out.lights[i].atten_exponent = best.exponent;
            }
            // Swap the group's channels on those texels for the variant's: rebuild the problem's entries.
            std::vector<std::vector<bakes::TagEntry>> replaced(p.texels.size());
            for (std::size_t j = 0; j < texels.size(); ++j) {
                const bakes::SolveTexel& s = best_p.texels[j];
                for (u32 e = s.first; e < s.first + s.count; ++e) {
                    const u32 src = best_p.entries[e].source;
                    if (src == 0 || src >= 1 + 2 * static_cast<u32>(list.size())) continue;
                    replaced[texels[j]].push_back(best_p.entries[e]);
                }
            }
            // Map the isolated run's sources (its tree: the group alone) onto the full problem's.
            std::map<u32, u32> full_src;
            {
                configure_isolated(L.in, base, list);
                const std::vector<u32> iso_tree = tree_to_inputs(bakes::build_light_tree(L.in), L.in);
                for (u32 kk = 0; kk < iso_tree.size(); ++kk)
                    for (u32 s = 0; s < p.sources.size(); ++s)
                        if (p.sources[s].index == iso_tree[kk] &&
                            (p.sources[s].kind == SourceKind::LightDirect || p.sources[s].kind == SourceKind::LightBounce)) {
                            full_src[1 + 2 * kk + (p.sources[s].kind == SourceKind::LightBounce ? 1 : 0)] = s;
                        }
            }
            const std::set<u32> group_sources = [&] {
                std::set<u32> g;
                for (const auto& [from, to] : full_src) g.insert(to);
                return g;
            }();
            bakes::TagProblem next;
            next.sources = p.sources;
            for (std::size_t t = 0; t < p.texels.size(); ++t) {
                bakes::SolveTexel s = p.texels[t];
                const u32 first = static_cast<u32>(next.entries.size());
                const bool swapped = std::binary_search(texels.begin(), texels.end(), static_cast<u32>(t));
                for (u32 e = s.first; e < s.first + s.count; ++e)
                    if (!swapped || !group_sources.count(p.entries[e].source)) next.entries.push_back(p.entries[e]);
                for (const bakes::TagEntry& e : replaced[t]) {
                    bakes::TagEntry m = e;
                    m.source = full_src.at(e.source);
                    next.entries.push_back(m);
                }
                s.first = first;
                s.count = static_cast<u32>(next.entries.size()) - first;
                next.texels.push_back(s);
            }
            p = std::move(next);
            say("grid: light row %u (+%zu tied): range x%.2f, exponent %u, cone x%.2f; local SSE %.4g -> %.4g\n", l0.row,
                list.size() - 1, best.range, best.exponent, best.cone, base_sse, best_sse);
        }
        configure_tag(L.in, base);
        fit_map = build_map(editable_key);
        for (u32 i = 0; i < n_light; ++i)
            if (!out.lights[i].note.empty())
                if (const u32 k = light_param(fit_map, i); k != kNone) fit_map.fixed[k] = 1.0;
        out.fit = bakes::solve_tagged(p, fit_map, o.solve);
    }

    // Unconfident lights keep the values they have; unconfident emitters take their free fit shrunk toward the
    // confident emitters' median. Both are refit held there.
    std::vector<char> emitter_param(fit_map.params, 0), regularised(fit_map.params, 0);
    std::vector<bakes::ParamFit> confident_emitters;
    for (u32 m = 0; m < n_mat; ++m)
        if (const u32 k = param_of(fit_map, SourceKind::Emissive, m); k != kNone) {
            emitter_param[k] = 1;
            if (out.fit.params[k].confident) confident_emitters.push_back(out.fit.params[k]);
        }
    const double emitter_prior = bakes::emitter_scale_prior(confident_emitters);
    bool held = false;
    for (u32 k = 0; k < fit_map.params; ++k) {
        if (out.fit.params[k].confident || !std::isnan(fit_map.fixed[k])) continue;
        held = true;
        regularised[k] = emitter_param[k] && out.fit.params[k].reach > 0;
        fit_map.fixed[k] = regularised[k] ? bakes::regularised_emitter_scale(out.fit.params[k], emitter_prior, o.solve.min_reach) : 1.0;
    }
    if (held) {
        const std::vector<bakes::ParamFit> judged = out.fit.params;
        out.fit = bakes::solve_tagged(p, fit_map, o.solve);
        for (u32 k = 0; k < fit_map.params; ++k) out.fit.params[k].confident = judged[k].confident;
    }

    if (const u32 k = param_of(fit_map, SourceKind::Ambient, 0); o.grey_sky && k != kNone && out.fit.params[k].confident) {
        double grey = 0, lum = 0;
        for (int c = 0; c < 3; ++c) grey += kLum[c] * out.fit.params[k].x[c], lum += kLum[c];
        fit_map.fixed[k] = grey / lum;
        const std::vector<bakes::ParamFit> judged = out.fit.params;
        out.fit = bakes::solve_tagged(p, fit_map, o.solve);
        for (u32 q = 0; q < fit_map.params; ++q) out.fit.params[q].confident = judged[q].confident;
        say("grey sky: ambient held at x%.4f in every channel\n", grey / lum);
    }

    std::array<std::vector<double>, 3> x;
    for (int c = 0; c < 3; ++c)
        for (const bakes::ParamFit& f : out.fit.params) x[c].push_back(f.x[c]);
    if (o.grey_lights)
        for (u32 k = 0; k < fit_map.params; ++k) {
            const double grey = (kLum[0] * x[0][k] + kLum[1] * x[1][k] + kLum[2] * x[2][k]) / (kLum[0] + kLum[1] + kLum[2]);
            for (int c = 0; c < 3; ++c) x[c][k] = grey;
        }
    for (u32 i = 0; i < n_light; ++i) {
        FittedLight& f = out.lights[i];
        const u32 k = light_param(fit_map, i);
        if (k == kNone) {
            f.confident = f.note.empty();
            f.scale[0] = f.scale[1] = f.scale[2] = 1.0;
            continue;
        }
        f.confident = f.note.empty() && out.fit.params[k].confident;
        f.reach = out.fit.params[k].reach;
        for (int c = 0; c < 3; ++c) f.scale[c] = f.confident ? x[c][k] : 1.0;
        if (!f.confident && f.note.empty()) f.note = "too little signal";
        if (f.confident && out.fit.params[k].spread_wide) f.note = "folds disagree (spread)";
    }
    for (u32 m = 0; m < n_mat; ++m) {
        const u32 k = param_of(fit_map, SourceKind::Emissive, m);
        if (k == kNone) continue;
        FittedMaterial f;
        f.material = m;
        f.key = m < L.in.materials.size() ? L.in.materials[m].key : 0;
        f.confident = out.fit.params[k].confident && m < L.in.materials.size();
        f.regularised = !f.confident && regularised[k] && m < L.in.materials.size();
        f.reach = out.fit.params[k].reach;
        for (int c = 0; c < 3; ++c) f.scale[c] = f.confident || f.regularised ? x[c][k] : 1.0;
        out.materials.push_back(f);
    }
    if (const u32 k = param_of(fit_map, SourceKind::Ambient, 0); k != kNone) {
        out.ambient_confident = out.fit.params[k].confident;
        for (int c = 0; c < 3; ++c) out.ambient_scale[c] = out.ambient_confident ? x[c][k] : 1.0;
    }
    out.residual = bakes::residual_regions(p, fit_map, x, 20);
    if (!o.derive.empty() || controls) {
        std::vector<Vec3> normals(p.texels.size());
        for (std::size_t t = 0; t < p.texels.size(); ++t) normals[t] = cands[cand_of_texel[t]].nrm;
        // On the solved row every value stays as solved: the model is the level's own bake.
        std::array<std::vector<double>, 3> as_solved;
        for (std::vector<double>& c : as_solved) c.assign(fit_map.params, 1.0);
        if (std::string why = derive_lights_step(p, fit_map, solved_base ? as_solved : x, o, derive_light, control_light, plant_light, bug_light,
                                                 bug_sites, normals, out, say);
            !why.empty())
            return why;
    }

    // The map's own row: the law's, with the routing the fit found and the materials' scales.
    bakes::LightAssignment row = law.value();
    row.ambient = sky;
    row.source = "fitted|" + unedited.level;
    row.status = bakes::CalibrationStatus::Calibrated;
    for (u32 i = 0; i < n_light; ++i) {
        const FittedLight& f = out.lights[i];
        const bakes::LightRule was = base.rules[i];
        bakes::LightRule want = was;
        if (f.direct_baked) {
            want = {bakes::LightRoute::InGi, true};
        } else {
            if (want.route == bakes::LightRoute::InGi || want.route == bakes::LightRoute::Ignored) want.route = bakes::LightRoute::RuntimeOnly;
            want.bounce_in_gi = f.bounce_baked;
        }
        const bool same = want.route == was.route && want.bounce_in_gi == was.bounce_in_gi;
        // A Runtime only light (baked false) is Ignored whatever the row says: apply sets its use instead.
        if (!same && (f.was_baked || f.bounce_baked)) row.overrides.emplace_back(f.row, want);
    }
    std::sort(row.overrides.begin(), row.overrides.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    for (const FittedMaterial& m : out.materials)
        if ((m.confident || m.regularised) && m.key != 0) row.emissive_scales.emplace_back(m.key, bakes::Rgb{static_cast<f32>(m.scale[0]),
                                                                                         static_cast<f32>(m.scale[1]),
                                                                                         static_cast<f32>(m.scale[2])});
    std::sort(row.emissive_scales.begin(), row.emissive_scales.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    row.emissive_scales.erase(std::unique(row.emissive_scales.begin(), row.emissive_scales.end(),
                                          [](const auto& a, const auto& b) { return a.first == b.first; }),
                              row.emissive_scales.end());
    out.law_row = bakes::serialise(row);

    // The table.
    const auto score_line = [&](const char* name, const bakes::FitScore& s) {
        say("%s: held-out mean |ln| %.4f, energy ln %+.4f over %u texels\n", name, s.mad_ln, s.energy_ln, s.texels);
    };
    score_line("before (values as they are)", out.fit.before);
    score_line("free fit (direct and bounce apart)", out.free_fit.after);
    score_line("fitted (editable values)", out.fit.after);
    say("ambient x %.4f %.4f %.4f%s (basis %.5f %.5f %.5f)\n", out.ambient_scale[0], out.ambient_scale[1], out.ambient_scale[2],
        out.ambient_confident ? "" : " [held: too little signal]", out.ambient_basis.r, out.ambient_basis.g, out.ambient_basis.b);
    u32 short_sources = 0;
    for (const FittedLight& f : out.lights) {
        short_sources += !f.confident;
        say("light row %u: direct %.3f bounce %.3f -> %s%s, scale %.4f %.4f %.4f, reach %u, range x%.2f exp %u cone x%.2f%s%s\n", f.row,
            f.direct, f.bounce, f.direct_baked ? "direct+bounce" : f.bounce_baked ? "bounce" : "not baked",
            f.was_baked ? "" : " (Runtime only)", f.scale[0], f.scale[1], f.scale[2], f.reach, f.range_scale, f.atten_exponent,
            f.cone_scale, f.note.empty() ? "" : " | ", f.note.c_str());
    }
    u32 emitters_confident = 0, emitters_regularised = 0, emitters_unreached = 0;
    for (const FittedMaterial& m : out.materials) {
        short_sources += !m.confident && !m.regularised;
        emitters_confident += m.confident;
        emitters_regularised += m.regularised;
        emitters_unreached += m.reach == 0;
        say("material %u %s: emissive scale %.4f %.4f %.4f, reach %u%s\n", m.material, foundation::id_name(m.key, foundation::IdKind::Material).c_str(),
            m.scale[0], m.scale[1], m.scale[2], m.reach,
            m.confident ? "" : m.regularised ? " | regularised: too little signal alone"
            : m.reach == 0 ? " | unreached: kept at x1" : " | held: too little signal");
    }
    say("emitter coverage: %u of %zu fitted (%u confident, %u regularised toward x%.4f, %u unreached kept at x1)\n",
        emitters_confident + emitters_regularised, out.materials.size(), emitters_confident, emitters_regularised, emitter_prior,
        emitters_unreached);
    out.sources_short = short_sources;
    for (const bakes::ResidualRegion& r : out.residual)
        say("residual chart %u (set %u): %u texels at (%.1f, %.1f, %.1f), mean ln(fit / stock) %+.3f\n", r.chart, r.set, r.texels,
            r.centre.x, r.centre.y, r.centre.z, r.mean_ln);
    return {};
}

}  // namespace

std::string solve_level_lights(const ExportSnapshot& unedited, const LightSolveOptions& o, LightSolveResult& out, std::FILE* report) {
    if (!o.sky_choice) return solve_with_sky(unedited, o, bakes::AmbientModel::ShortRangeSky, out, report);
    // Stock's sky reaches some levels' enclosed rooms (blocked only within about 1 m) and leaves others' black
    // (only rays that leave the level see it); a near-uniform sky column on the black kind pushed the sun's
    // bounce up tenfold to stand in for sky visibility. Both models are fitted, the better held-out one kept.
    const bakes::AmbientModel skies[2] = {bakes::AmbientModel::ShortRangeSky, bakes::AmbientModel::ConstantSky};
    LightSolveResult results[2];
    std::string tables[2];
    for (int k = 0; k < 2; ++k) {
        std::FILE* table = std::tmpfile();
        if (std::string why = solve_with_sky(unedited, o, skies[k], results[k], table); !why.empty()) {
            if (table) std::fclose(table);
            return why;
        }
        if (table) {
            std::rewind(table);
            char chunk[4096];
            for (std::size_t n; (n = std::fread(chunk, 1, sizeof chunk, table)) > 0;) tables[k].append(chunk, n);
            std::fclose(table);
        }
    }
    const int best = results[1].fit.after.mad_ln < results[0].fit.after.mad_ln ? 1 : 0;
    out = std::move(results[best]);
    if (report) {
        std::fprintf(report, "sky: ShortRangeSky held-out mean |ln| %.4f, ConstantSky %.4f -> %s\n", results[0].fit.after.mad_ln,
                     results[1].fit.after.mad_ln, best ? "ConstantSky" : "ShortRangeSky");
        std::fputs(tables[best].c_str(), report);
    }
    std::printf("sky: ShortRangeSky held-out mean |ln| %.4f, ConstantSky %.4f -> %s\n", results[0].fit.after.mad_ln,
                results[1].fit.after.mad_ln, best ? "ConstantSky" : "ShortRangeSky");
    return {};
}

Status add_derived_lights(EditorController& c, const std::vector<DerivedLightFit>& derived) {
    Status out;
    const auto refuse = [&out](std::string why) { out.add({Severity::Blocking, "SOLVER.APPLY", std::move(why), "light solver", {}}); };
    // Derived lights: Baked-only points, tagged so the Lights panel marks them; each stays an ordinary editable light.
    std::vector<DerivedLightTag> tags;
    std::vector<std::size_t> tag_of(derived.size(), SIZE_MAX);
    for (std::size_t di = 0; di < derived.size(); ++di) {
        const DerivedLightFit& d = derived[di];
        Trs at;
        at.pos = d.site.pos;
        const Result<LightId> added = c.add_light(LightKind::Point, model::LightUse::BakedOnly, at);
        if (!added.has_value()) {
            for (const Diagnostic& diag : added.diagnostics()) out.add(diag);
            continue;
        }
        const std::string name = next_derived_light_name(c.document());
        if (Status s = c.rename_light(added.value(), name); !s.ok()) out.add(s.diagnostics().front());
        const model::SceneLight* light = nullptr;
        for (const model::SceneLight& l : c.document().lights)
            if (l.id == added.value()) light = &l;
        if (!light) {
            refuse("the derived light " + name + " was not added");
            continue;
        }
        model::LightFields fields = model::read_fields(*light);
        fields.colour_linear = d.colour;
        fields.intensity = d.intensity;
        fields.range = fields.fade_range = d.site.range;
        fields.atten_exponent = 2;
        c.end_light_edit();
        if (Status s = c.set_light_fields(added.value(), fields); !s.ok()) {
            for (const Diagnostic& diag : s.diagnostics()) out.add(diag);
            continue;
        }
        DerivedLightTag tag;
        tag.engine_id = model::light_engine_id(*light);
        tag.set_key = "solved|" + c.session().settings().level_name;
        tag.region_ev_before = 0.5f * (d.fold_a.ev_before + d.fold_b.ev_before);
        tag.region_ev_after = 0.5f * (d.fold_a.ev_after + d.fold_b.ev_after);
        tag.region_label = d.site.label;
        tag_of[di] = tags.size();
        tags.push_back(tag);
    }
    c.end_light_edit();
    for (std::size_t i = 0; i < derived.size(); ++i)
        if (tag_of[i] != SIZE_MAX && derived[i].pair && tag_of[*derived[i].pair] != SIZE_MAX)
            tags[tag_of[i]].pair_engine_id = tags[tag_of[*derived[i].pair]].engine_id;
    if (!tags.empty()) c.session().add_derived_light_tags(std::move(tags));
    return out;
}

Status apply_light_solve(EditorController& c, const LightSolveResult& r) {
    Status out;
    const auto refuse = [&out](std::string why) { out.add({Severity::Blocking, "SOLVER.APPLY", std::move(why), "light solver", {}}); };
    const model::Document& doc = c.document();
    if (doc.lights.size() != r.lights.size()) {
        refuse("the level has " + std::to_string(doc.lights.size()) + " lights; the fit has " + std::to_string(r.lights.size()));
        return out;
    }
    for (const FittedLight& f : r.lights) {
        const model::SceneLight& light = doc.lights[f.light];
        model::LightFields fields = model::read_fields(light);
        if (std::abs(fields.intensity - f.intensity) > 1e-4f * std::max(1.f, std::abs(f.intensity))) {
            refuse("light " + std::to_string(f.light) + " is not the light the fit measured (intensity " + std::to_string(fields.intensity) +
                   ", fitted " + std::to_string(f.intensity) + ")");
            return out;
        }
        if (!f.confident) continue;
        const LightId id = light.id;
        if (!f.was_baked && f.bounce_baked) {
            // Stock's lightmap holds a light the map marks live only: it joins the bake, still live.
            if (Status s = c.set_light_use(id, model::LightUse::Both); !s.ok()) out.add(s.diagnostics().front());
        }
        double radiance[3], new_radiance[3];
        for (int k = 0; k < 3; ++k) {
            radiance[k] = double{fields.colour_linear.r * (k == 0) + fields.colour_linear.g * (k == 1) + fields.colour_linear.b * (k == 2)};
            new_radiance[k] = radiance[k] * f.scale[k];
        }
        const double was = lum3(radiance), now = lum3(new_radiance);
        if (was > 0 && now > 0) {
            fields.intensity = static_cast<f32>(fields.intensity * now / was);
            fields.colour_linear = {static_cast<f32>(new_radiance[0] * was / now), static_cast<f32>(new_radiance[1] * was / now),
                                    static_cast<f32>(new_radiance[2] * was / now)};
        } else if (was > 0) {
            fields.intensity = 0.f;
        }
        fields.range *= static_cast<f32>(f.range_scale);
        fields.fade_range *= static_cast<f32>(f.range_scale);
        if (f.atten_exponent != 0) fields.atten_exponent = f.atten_exponent;
        if (f.cone_scale != 1.0 && fields.kind == LightKind::Spot) {
            fields.cone_outer_deg = std::min(178.f, fields.cone_outer_deg * static_cast<f32>(f.cone_scale));
            fields.cone_inner_deg = std::min(fields.cone_outer_deg, fields.cone_inner_deg * static_cast<f32>(f.cone_scale));
        }
        c.end_light_edit();
        if (Status s = c.set_light_fields(id, fields); !s.ok()) {
            for (const Diagnostic& d : s.diagnostics()) out.add(d);
        }
    }
    c.end_light_edit();
    for (const Diagnostic& d : add_derived_lights(c, r.derived).diagnostics()) out.add(d);
    persist::LevelSettings next = c.session().level_settings();
    next.facts.law = r.law_row;
    if (r.ambient_confident) {
        const double rgb[3] = {r.ambient_basis.r * r.ambient_scale[0], r.ambient_basis.g * r.ambient_scale[1],
                            r.ambient_basis.b * r.ambient_scale[2]};
        const double peak = std::max({rgb[0], rgb[1], rgb[2]});
        if (peak > 0)
            next.facts.sky = {{static_cast<f32>(rgb[0] / peak), static_cast<f32>(rgb[1] / peak), static_cast<f32>(rgb[2] / peak)},
                              static_cast<f32>(peak)};
    }
    if (!c.session().set_level_settings(next, "Fitted lighting")) refuse("the level settings refused the fitted row");
    return out;
}

std::string dump_bake_charts(const bakes::BakeInputs& in, const std::string& dir) {
    Result<Microsoft::WRL::ComPtr<ID3D12Device>> device = bake_device();
    if (!device.ok()) return first_error(device.diagnostics());
    Result<std::unique_ptr<rb::DxrBaker>> made = rb::DxrBaker::create(device.value().Get());
    if (!made.ok()) return first_error(made.diagnostics());
    rb::DxrBaker& dxr = *made.value();
    Result<bakes::ChartPlan> plan = bakes::plan_charts(in);
    if (!plan.ok()) return "plan_charts: " + first_error(plan.diagnostics());
    Result<rb::SceneStats> scene = dxr.prepare_scene(in, rb::shell_instances(in));
    if (!scene.ok()) return "prepare_scene: " + first_error(scene.diagnostics());
    const std::vector<rb::TlasRow> rows(dxr.tlas_rows().begin(), dxr.tlas_rows().end());
    const std::vector<f32> gains = bakes::lod_emission_gains(in);
    const auto open = [&](const char* name) { return std::fopen((dir + "/" + name).c_str(), "w"); };
    const auto point = [](const bakes::Affine3x4& w, Vec3 p) {
        return Vec3{w.m[0][0] * p.x + w.m[0][1] * p.y + w.m[0][2] * p.z + w.m[0][3], w.m[1][0] * p.x + w.m[1][1] * p.y + w.m[1][2] * p.z + w.m[1][3],
                    w.m[2][0] * p.x + w.m[2][1] * p.y + w.m[2][2] * p.z + w.m[2][3]};
    };

    {
        // Text mode, like the "w" fopen of the other dumps: score7 reads these bytes.
        std::ofstream out(dir + "/rows.tsv");
        if (!out) return "cannot write " + dir + "/rows.tsv";
        out << "row\tinst\tref\tmesh\tmesh_key\tnodeid\tmodel\tflags\toccluder\tlight_mask\tstock_set\temission_gain\tmats\n";
        out << std::fixed << std::setprecision(5);
        for (u32 r = 0; r < rows.size(); ++r) {
            const bakes::BakeInstance& inst = in.instances[rows[r].instance];
            const bakes::BakeMesh& mesh = in.meshes[rows[r].mesh];
            out << r << '\t' << rows[r].instance << '\t' << rows[r].ref << '\t' << rows[r].mesh << '\t'
                << foundation::HexKey(mesh.key, foundation::kHex16) << '\t' << foundation::HexKey(inst.nodeid, foundation::kHex16) << '\t'
                << foundation::HexKey(inst.model, foundation::kHex16) << '\t' << unsigned(inst.flags) << '\t'
                << (in.refs[inst.first_ref + rows[r].ref].occluder ? 1 : 0) << '\t' << unsigned(inst.light_mask) << '\t'
                << int(inst.stock_set) << '\t' << double(gains[rows[r].instance]) << '\t';
            const char* separator = "";
            for (const bakes::MaterialRange& range : mesh.ranges) {
                const u64 key = range.material < in.materials.size() ? in.materials[range.material].key : 0;
                out << separator << foundation::HexKey(key, foundation::kHex16);
                separator = ",";
            }
            out << '\n';
        }
    }

    // Area-weighted centre and normal of each emissive range: the emitter classes score7's distance bands use.
    std::FILE* f = open("emitters.tsv");
    if (!f) return "cannot write " + dir + "/emitters.tsv";
    std::fprintf(f, "row\tmat\tkey\talpha\tpasses_light\ttwo_sided\tvertex_colour\tno_emission\truntime_surface\toccluder\temissive_lum\tgain\tarea\tx\ty\tz\tnx\tny\tnz\n");
    for (u32 r = 0; r < rows.size(); ++r) {
        const bakes::BakeInstance& inst = in.instances[rows[r].instance];
        const bakes::BakeMesh& mesh = in.meshes[rows[r].mesh];
        for (const bakes::MaterialRange& range : mesh.ranges) {
            if (range.material >= in.materials.size()) continue;
            const bakes::BakeMaterial& m = in.materials[range.material];
            const f32 lum = 0.2126f * m.emissive_factor.r + 0.7152f * m.emissive_factor.g + 0.0722f * m.emissive_factor.b;
            if (lum == 0.f) continue;
            double area = 0, centre[3] = {}, normal[3] = {};
            for (u32 i = range.first_index; i + 2 < range.first_index + range.index_count; i += 3) {
                const Vec3 p[3] = {point(inst.world, mesh.positions[mesh.indices[i]]), point(inst.world, mesh.positions[mesh.indices[i + 1]]),
                                   point(inst.world, mesh.positions[mesh.indices[i + 2]])};
                const double e1[3] = {p[1].x - p[0].x, p[1].y - p[0].y, p[1].z - p[0].z}, e2[3] = {p[2].x - p[0].x, p[2].y - p[0].y, p[2].z - p[0].z};
                const double x[3] = {e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0]};
                const double a = 0.5 * std::sqrt(x[0] * x[0] + x[1] * x[1] + x[2] * x[2]);
                area += a;
                centre[0] += a * (p[0].x + p[1].x + p[2].x) / 3;
                centre[1] += a * (p[0].y + p[1].y + p[2].y) / 3;
                centre[2] += a * (p[0].z + p[1].z + p[2].z) / 3;
                for (int k = 0; k < 3; ++k) normal[k] += 0.5 * x[k];
            }
            if (!(area > 0)) continue;
            const std::optional<bakes::AlphaMode> alpha = bakes::alpha_class(m.blend_mode, m.material_type);
            std::fprintf(f, "%u\t%u\t%016llx\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%.5f\t%.5f\t%.6f\t%.4f\t%.4f\t%.4f\t%.4f\t%.4f\t%.4f\n", r, range.material,
                         static_cast<unsigned long long>(m.key), alpha ? static_cast<int>(*alpha) : -1, bakes::passes_light(m) ? 1 : 0,
                         m.two_sided ? 1 : 0, m.emissive_vertex_colour ? 1 : 0, (inst.flags & bakes::kNoEmission) != 0 ? 1 : 0, (inst.flags & bakes::kRuntimeSurface) != 0 ? 1 : 0,
                         in.refs[inst.first_ref + rows[r].ref].occluder ? 1 : 0, lum, gains[rows[r].instance], area, centre[0] / area,
                         centre[1] / area, centre[2] / area, normal[0] / area, normal[1] / area, normal[2] / area);
        }
    }
    std::fclose(f);

    // The punctual lights whose bounce the lightmap carries: score7's distance bands treat them as a class too.
    f = open("lights.tsv");
    if (!f) return "cannot write " + dir + "/lights.tsv";
    std::fprintf(f, "row\tkind\troute\tbounce_in_gi\tintensity\trange\tx\ty\tz\n");
    for (const bakes::BakeLight& l : in.lights)
        std::fprintf(f, "%u\t%d\t%d\t%d\t%.4f\t%.4f\t%.4f\t%.4f\t%.4f\n", l.row, static_cast<int>(l.kind), static_cast<int>(l.rule.route),
                     l.rule.bounce_in_gi ? 1 : 0, l.intensity, l.range, l.position.x, l.position.y, l.position.z);
    std::fclose(f);

    std::vector<bool> charted(plan.value().set_count, false);
    for (const bakes::InstanceChart& c : plan.value().instances)
        if (c.set >= 0 && static_cast<u32>(c.set) < plan.value().set_count) charted[static_cast<u32>(c.set)] = true;
    for (u32 set = 0; set < plan.value().set_count; ++set) {
        if (!charted[set]) continue;
        Result<std::vector<gpu::Texel>> texels = dxr.build_gbuffer(in, plan.value(), set, true);
        if (!texels.ok()) return "build_gbuffer: " + first_error(texels.diagnostics());
        const std::vector<gpu::Texel>& t = texels.value();
        std::vector<u32> row(t.size());
        std::vector<std::int8_t> normal(t.size() * 3);
        std::vector<f32> where(t.size() * 4);
        for (std::size_t i = 0; i < t.size(); ++i) {
            row[i] = t[i].instance;
            for (int k = 0; k < 3; ++k) {
                normal[i * 3 + k] = static_cast<std::int8_t>(std::lround(std::clamp(t[i].nrm[k], -1.f, 1.f) * 127.f));
                where[i * 4 + k] = t[i].pos[k];
            }
            where[i * 4 + 3] = t[i].world_size;
        }
        const std::string charts = dir + "/charts_" + std::to_string(set) + ".bin", places = dir + "/texels_" + std::to_string(set) + ".bin";
        std::FILE* b = std::fopen(charts.c_str(), "wb");
        if (!b) return "cannot write " + charts;
        const bool charts_ok = std::fwrite(row.data(), 4, row.size(), b) == row.size() && std::fwrite(normal.data(), 1, normal.size(), b) == normal.size();
        if (std::fclose(b) != 0 || !charts_ok) return "cannot write " + charts;
        b = std::fopen(places.c_str(), "wb");
        if (!b) return "cannot write " + places;
        const bool places_ok = std::fwrite(where.data(), 4, where.size(), b) == where.size();
        if (std::fclose(b) != 0 || !places_ok) return "cannot write " + places;
    }
    return {};
}

}  // namespace echo::ui
