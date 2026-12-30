#pragma once
// Derived lights from the light solver's source-tagged bake. Each
// triangulated candidate was traced as a white, intensity-1 Baked-only point light: its direct and bounce
// columns ride in the TagProblem beside the fitted model's sources. derive_lights picks the candidates whose
// light stock holds and the fitted model lacks, on the 2-fold checkerboard (ls_fold), and gates each pick on
// its held-out footprint and against the alternatives already in the model (A4's joint guard).
#include <array>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include <echo/bakes/light_set_fit.hpp>
#include <echo/bakes/light_solve.hpp>

namespace echo::bakes {

struct DeriveColumn {
    u32  direct{}, bounce{};          // its two sources in the TagProblem
    Vec3 pos{};
    std::optional<u32> mirror;        // its mirror candidate's column, when both were triangulated (R2-3)
    // A second identical light at the same site (its direct and bounce): the column is the pair's mean, and the pair's
    // difference is the bake's own noise for this light.
    std::optional<std::array<u32, 2>> twin;
    f32  range{};                     // the traced light's range, to move it (DeriveOptions::refine_m)
};

// A4's alternatives: one per editable param of the fitted model, scaled in [0, scale_max] about its value.
struct DeriveAlternative {
    LsAlternative::Kind kind{LsAlternative::LocalAmbient};
    u32 id{};                         // the light (BakeInputs::lights) or material it scales
    f32 scale_max{};
};

// What A2 judges a pick's charts against: the fitted model scaled down, per chart, by the over-light it shows on the
// chart's rows the light does not reach; the fitted model as is (the rule before; a must-fail arm only); or nothing
// (a must-fail arm only).
enum class A2Base : u8 { LocalBase, Fixed, Off };

struct DeriveOptions {
    bool joint_guard{true};           // false: a must-fail arm only
    bool hold_out{true};              // false: score on the fitted fold (a must-fail arm only)
    bool weight_by_stock_only{false}; // true: the old 1 / stock weight that over-lit texels dominate (a must-fail arm only)
    double cell_m{1.0};               // texels pool into cells this size (per fold and chart) for the fit and gates; 0: per texel
    // Each light may move this far per axis from its site, fitted on the training fold; 0: fixed. Off by default: on
    // arena's T-A2 dump the search drifted exact-site controls 0.5 to 0.9 m (the moved direct light keeps the site's
    // visibility, which tunnels and walls break; DERIVE_FIT.md).
    double refine_m{0.0};
    double noise_z{2.0};              // A2 and fold agreement reject only past this many twin-noise sigmas; 0: raw thresholds
    bool average_twins{true};         // false: a column is its first light alone
    A2Base a2{A2Base::LocalBase};
    // true: the greedy stop rule's outside rise is taken against the model as is, not A2's local base (a must-fail arm only)
    bool stop_fixed{false};
    // false: the folds must agree on luminance within kLsFoldAgreeIntensity and the noise alone, not also within the
    // luminance error the base's local error puts on each fold's amplitude (a must-fail arm only)
    bool fold_base{true};
    bool fold_chroma{false};          // true: the folds' colours must also agree within kLsFoldAgreeChroma (a must-fail arm only)
    Vec3 fold_shift{};                // the fold checkerboard is read at position + fold_shift (half a block moves its gaps)
};
// Per texel, fixed sites, raw thresholds, no twin: the fit before DERIVE_FIT's noise pass (a must-fail arm only).
inline DeriveOptions per_texel_fixed_sites() {
    DeriveOptions o;
    o.cell_m = 0;
    o.refine_m = 0;
    o.noise_z = 0;
    o.average_twins = false;
    return o;
}

struct DerivedFit {
    u32 column{};
    std::array<double, 3> rgb{};      // linear radiance on the unit white column, fitted on both folds
    LsFoldNumbers fold_a, fold_b;     // held out on A (fitted on B) and on B (fitted on A)
    u32 footprint{};                  // held-out texels it lights, both folds
    Vec3 pos{};                       // where the light goes: its site moved by the fit on both folds
    std::optional<u32> pair;          // index into DeriveResult::kept of its tied mirror
};
struct DeriveRejection {
    u32 column{};
    LsReason reason{};
    std::string detail;
};
struct DeriveResult {
    std::vector<DerivedFit> kept;
    std::vector<DeriveRejection> rejected;
    std::vector<std::string> trace;   // the greedy picks and every gate, one line each
    double starting_deficit[2]{};     // per fold, the held-out deficit SSE before any pick
};

// `x` is the fitted model's weights (per channel, per param of `map`); `alternatives[k]` names param k.
// Columns' sources (twins too) must be left out of `map`. `normals` (per texel, or empty: no light moves) let a
// column's direct light be re-weighted for a moved light.
DeriveResult derive_lights(const TagProblem&, const ParamMap& map, const std::array<std::vector<double>, 3>& x,
                           std::span<const DeriveAlternative> alternatives, std::span<const DeriveColumn> columns,
                           std::span<const Vec3> normals, const DeriveOptions& = {});

// One derive_lights input, saved so the fit can be re-run on the CPU without the tagged bake (light_derive_tests
// --problem <file>).
struct DeriveProblem {
    TagProblem p;
    ParamMap map;
    std::array<std::vector<double>, 3> x;
    std::vector<DeriveAlternative> alternatives;
    std::vector<DeriveColumn> columns;
    std::vector<Vec3> normals;
};
bool save_derive_problem(const std::string& path, const DeriveProblem&);
std::optional<DeriveProblem> load_derive_problem(const std::string& path);

// Mirror pairs among candidate positions: the image across the x = 0 or z = 0 plane, or both, within kLsPairTol.
std::vector<std::optional<u32>> mirror_partners(std::span<const Vec3> positions);

}  // namespace echo::bakes
