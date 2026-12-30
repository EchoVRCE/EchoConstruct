#pragma once
// The exact-light-values solver's CPU half. One source-tagged bake gives, at a sparse
// set of texels, each source's share of E(N): ambient, every light's direct term and its bounce, and each
// emissive material. Transport is linear, so stock's E(N) is fitted as a non-negative weighted sum of those
// channels, the weights being the scales the editable values take. The GPU half is ui/light_solver.hpp.
#include <array>
#include <span>
#include <string>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::bakes {

struct SolveSampling {
    u32 total{100000};    // texels tagged in the first pass
    u32 per_chart{4};     // at least this many in every chart (all of a smaller one), so no small face is skipped
    u32 per_source{200};  // texels each source must reach; a second pass adds texels from the charts it reached
    bool full{};          // tag every in-chart texel
};

// Every chart gets min(per_chart, its size) texels, the rest are drawn uniformly up to `total`; `full` takes all.
// Returns candidate indices, sorted. `chart_of` gives each candidate texel's chart.
std::vector<u32> pick_samples(std::span<const u32> chart_of, const SolveSampling&, u64 seed);

// The second pass. `reached[s]` lists the picked candidates source s reached; a source short of per_source
// gets more texels drawn from the charts it reached, in proportion to its hit rate there. Returns new
// candidate indices (none already picked), sorted.
std::vector<u32> densify_samples(std::span<const u32> chart_of, std::span<const u32> picked,
                                 const std::vector<std::vector<u32>>& reached, const SolveSampling&, u64 seed);

enum class SourceKind : u8 { Ambient, LightDirect, LightBounce, Emissive };
struct SolveSource {
    SourceKind kind{};
    u32 index{};          // the light (BakeInputs::lights) or material (BakeInputs::materials) it belongs to
    bool baked_now{};     // its channel is in the untagged bake as configured (a direct term only for InGi lights)
};
struct TagEntry { u32 source{}; f32 rgb[3]{}; };
struct SolveTexel {
    u32 set{}, texel{}, chart{};
    Vec3 pos{};
    f32 stock[3]{};
    u32 first{}, count{};   // its TagEntry range, E(N) per source (sums already divided by the sample count)
};
struct TagProblem {
    std::vector<SolveTexel> texels;
    std::vector<TagEntry> entries;
    std::vector<SolveSource> sources;
};

// Which fitted parameter each source's channel scales (kNoIndex: left out), and parameters held at a value.
struct ParamMap {
    std::vector<u32> param_of_source;
    u32 params{};
    std::vector<double> fixed;     // per param: NaN free, else held at this value
};

struct SolveOptions {
    u32 folds{4};                     // hold-out folds, by chart
    double reach_share{0.02};            // a texel counts toward a source when it carries this share of stock's E there
    u32 min_reach{200};               // fewer reached texels: too little signal, not written
    double max_spread{0.35};             // a weight whose fold-to-fold relative spread exceeds this is flagged
    u32 max_sweeps{4000};
    bool match_energy{true};          // hold each channel's summed fitted energy to stock's
};

struct ParamFit {
    std::array<double, 3> x{};           // per channel
    std::array<double, 3> spread{};      // relative jackknife spread over the folds
    u32 reach{};                      // texels where it carries reach_share of stock
    double share{};                      // its share of the fitted model's total luminance
    bool confident{};
    bool spread_wide{};               // fold spread above max_spread: reported, still written
};
// The scale an emitter too faint to fit alone is refit held at: its free fit's grey scale shrunk toward
// `prior` by reach / (reach + min_reach), so one just short of confident leans on its data and an unseen one
// takes the prior.
double regularised_emitter_scale(const ParamFit& free_fit, double prior, double min_reach);
// The median grey scale of the confident emitters' fits; 1 when there are none.
double emitter_scale_prior(std::span<const ParamFit> confident_emitters);

struct FitScore {
    double mad_ln{};          // mean |ln((model + e) / (stock + e))| of luminance, e = 1 % of the median
    double energy_ln{};       // ln(model sum / stock sum)
    u32 texels{};
};
struct SolveResult {
    std::vector<ParamFit> params;
    FitScore before, after;           // held out: every fold scored by the fit of the others
    FitScore train;                   // the full fit on every texel
};

// Per channel, weighted non-negative least squares (relative error: weight 1 / max(stock, 10 % of median)) on
// the Gram matrix by projected coordinate descent; a light ridge pulls each weight toward 1, the value it has.
// Each fold's complement is fitted for the spread and the held-out score; `before` scores every free weight 1.
SolveResult solve_tagged(const TagProblem&, const ParamMap&, const SolveOptions&);

// One param per source, every channel; the extra direct columns (baked_now false) included.
ParamMap free_params(const TagProblem&);
// The model at a texel for one channel with the given per-param weights.
double predict(const TagProblem&, const ParamMap&, std::span<const double> x, std::size_t texel, int channel);

// Mirrored sources share a weight: lights of one kind and identical fields whose positions mirror across the
// level's centre plane in x or z, or both. Returns, per light, its tie group's first light.
struct LightKey { u32 kind{}; Vec3 pos{}; f32 colour[3]{}; f32 intensity{}, range{}, cone{}; Vec3 axis{}; };   // axis: spots only
std::vector<u32> mirrored_ties(std::span<const LightKey>, f32 tolerance = 0.05f);

// Twins the mirror planes miss (copies turned about an axis, or repeated along one) share a weight too: point and
// spot lights of identical fields whose lightmapped surroundings within range are congruent. Surroundings are
// compared as counts of surface points by distance, incidence and, for a spot, side of its axis; two lights tie
// when the counts differ by at most `tolerance` of the larger total. A light with no surface in range ties with
// nothing. `group` is the tie so far (mirrored_ties' result); returns it with the congruent lights merged.
struct SurfacePoint { Vec3 pos{}, normal{}; };
std::vector<u32> congruent_ties(std::span<const LightKey>, std::span<const SurfacePoint>, std::vector<u32> group,
                                f32 tolerance = 0.05f);

// Per chart, the fitted model against stock: the regions a missing light would light.
struct ResidualRegion { u32 chart{}, set{}, texels{}; Vec3 centre{}; double mean_ln{}; };
std::vector<ResidualRegion> residual_regions(const TagProblem&, const ParamMap&, const std::array<std::vector<double>, 3>& x, std::size_t top);

}  // namespace echo::bakes
