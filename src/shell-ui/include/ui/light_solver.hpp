#pragma once
// The exact-light-values solver's GPU half and its write-back. One source-tagged bake
// of a stock level at a stratified sample of its texels gives each source's share of E(N); bakes::solve_tagged
// fits stock's E(N) with them; the fitted values go back into the map's own editable data: each light's fields
// (and its use, when stock baked a light the map marks live only), the law row's per-light routing overrides and
// per-material emissive scales, and the level's sky. The map then bakes on that row (bakes::is_fitted_row).
#include <cstdio>
#include <optional>
#include <string>
#include <vector>

#include <echo/bakes/light_derive.hpp>
#include <echo/bakes/light_solve.hpp>
#include <ui/map_builder.hpp>

namespace echo::ui {

class EditorController;

// A derived-light candidate: traced as a white, intensity-1 Baked-only point
// light with attenuation 2 and this range.
struct DeriveSite { Vec3 pos{}; f32 range{}; std::string label; f32 intensity{}; };   // intensity: a T-A2 plant's, 0 = sized to stock

struct LightSolveOptions {
    bakes::SolveSampling sampling;
    bakes::SolveOptions solve;
    u32 samples{8192};            // paths per tagged texel (light_solve.ps1 -FitSamples; 1024 left derived-light columns too noisy)
    bool grid{true};              // search range, falloff exponent and cone for the lights the linear fit leaves poor
    u32 grid_lights{12};          // at most this many, the worst first
    double grid_threshold{0.25};     // a light's own texels' mean |ln| error above which it is searched
    bool tie_mirrored{true};      // mirrored lights with identical fields share one weight
    bool firefly_clamp{};         // the retired clamp: a must-fail only
    bool sky_choice{};            // also fit the sky as ConstantSky and keep the better held-out (hue)
    bool grey_sky{};              // one ambient scale for all channels: the probes set the sky's colour
    bool grey_lights{};           // every light and material keeps its stock colour: one scale, luminance-weighted
    u32 batch_samples{8192};      // paths per GPU run: `samples` accumulates over runs of at most this many
    u32 gpu_slice_minutes{};      // > 0: the solver takes the machine GPU lock itself and lets other jobs in between runs
    bool derive_universal{};      // derived lights fitted over this run's refit of the global law, not the level's solved row
    u64 seed{1};
    std::vector<DeriveSite> derive;           // candidates fitted as derived lights after the editable fit
    // The GPU controls (DERIVE_FIT): T-A2 lights planted into stock at `plants`, found from `control_sites`; with no
    // plant, no control site may be kept; T-A6 law and emitter bugs planted at the strongest light and emitter.
    std::vector<DeriveSite> plants, control_sites;
    std::string derive_dump;                  // a folder: each derive_lights input saved as <name>.derive (light_derive_tests --problem)
};

// A derived light the fit kept: a Baked-only point light of `colour` (peak 1) x `intensity`, attenuation 2.
struct DerivedLightFit {
    DeriveSite site;
    Rgb colour{};
    f32 intensity{};
    bakes::LsFoldNumbers fold_a, fold_b;
    std::optional<u32> pair;                  // index into LightSolveResult::derived
};

struct FittedLight {
    u32 light{};                  // BakeInputs::lights index (the document's light order)
    u32 row{};                    // its scene row
    double scale[3]{1, 1, 1};        // on colour x intensity, per channel
    double direct{}, bounce{};       // the free fit's luminance weights on its direct and bounce channels
    bool direct_baked{}, bounce_baked{};
    bool confident{};
    u32 reach{};
    double range_scale{1}, cone_scale{1};
    u32 atten_exponent{};         // 0: unchanged
    bool was_baked{};             // model::SceneLight::baked as fitted (false: a Runtime only light)
    f32 colour[3]{}, intensity{}; // as fitted, to check the write-back lands on the light it was fitted for
    std::string note;
};
// regularised: too faint to fit alone, so refit at its free fit shrunk toward the confident emitters' median; reach 0 keeps x1.
struct FittedMaterial { u32 material{}; u64 key{}; double scale[3]{1, 1, 1}; bool confident{}; bool regularised{}; u32 reach{}; };

struct LightSolveResult {
    std::vector<FittedLight> lights;
    std::vector<FittedMaterial> materials;   // emissive ones
    double ambient_scale[3]{1, 1, 1};
    bakes::Rgb ambient_basis{};              // the ambient radiance the tagged bake used
    bool ambient_confident{};
    bakes::SolveResult free_fit, fit;
    double linearity_max_rel{}, linearity_mean_rel{};
    u32 linearity_texels{};
    u32 charts{}, charts_sampled{}, lit_charts_unsampled{};
    u32 texels_tagged{}, sources{}, sources_short{};
    std::vector<bakes::ResidualRegion> residual;
    std::string law_row;                     // the fitted row (serialised), source "fitted|<level>"
    std::vector<DerivedLightFit> derived;
    std::vector<std::string> derive_rejected;            // one line per rejected candidate, with its code
    std::vector<std::pair<bool, std::string>> derive_checks;   // the GPU controls' verdicts
};

// Samples, tags, fits. Empty on success, else why not. `report` (may be null) gets the per-source table.
std::string solve_level_lights(const ExportSnapshot& unedited, const LightSolveOptions&, LightSolveResult&, std::FILE* report);

// The bake's charts for scoring (tools/score7 --charts): rows.tsv (one line per TLAS row, the unit a chart is),
// emitters.tsv (one line per emissive material range), and per charted set charts_<set>.bin (u32 TLAS row per
// texel, kNoIndex outside every chart, then the int8 x3 normal) and texels_<set>.bin (f32 x4: world position and
// world size). Empty on success, else why not.
std::string dump_bake_charts(const bakes::BakeInputs&, const std::string& dir);

// Writes the confident values into the open level through the editor's own edits (each one undoable), and adds
// each derived light as a Baked-only light tagged derived.
Status apply_light_solve(EditorController&, const LightSolveResult&);
// Only the derived lights: each a Baked-only light tagged derived (a derive over the solved row, whose values stay).
Status add_derived_lights(EditorController&, const std::vector<DerivedLightFit>&);

}  // namespace echo::ui
