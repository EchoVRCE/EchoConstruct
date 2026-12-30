#pragma once

// Import-time lighting derivation (F3). The bake-time ambient radiance and
// which light classes bounce are not in any shipped level setting, so a stock level's import fits them
// to the level's own stock lightmaps: one unit-source DXR bake per source, sampled at the stock
// lightmap's texels, then bakes::fit_row (echo/bakes/light_fit.hpp). Every other value (bounces, the
// emissive scale, the ambient model) is the one global law, the '*' row of data/bake_calibration.tsv.
// The result is stored with the project (<project>.lighting) and applied unchanged to edited geometry;
// it is cached per (stock lightmap sha256, method version, law) so a re-import does not refit.
//
// The lighting fit's types and entry points. Their definitions live in light_fit_stages.cpp; both are hashed into
// kFitCode (cmake/fit_sources.txt).

#include <atomic>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <echo/bakes/bake.hpp>
#include <echo/bakes/light_fit.hpp>
#include <echo/renderer/bake.hpp>
#include <ui/derived_lighting.hpp>
#include <ui/map_builder.hpp>

namespace echo::render::bake { class DxrBaker; }

namespace echo::shell {
struct Shell;
class UserIntent;
// bake_ui.cpp: the one product mint of ExplicitSolve, after intent_refusal (LIGHTING-FIT-SHIP 4.4).
std::string run_solve_lighting_command(Shell&, const UserIntent&);
}  // namespace echo::shell

namespace echo::ui {

class ExplicitSolve;
namespace testing {
ExplicitSolve explicit_solve_for_tests();   // tests/support/explicit_solve.cpp only
}  // namespace testing

// Permission to solve: each fit entry point takes one by value, so no call compiles without it, and only the
// explicit Solve lighting command (and the tests' mint) can make one.
class ExplicitSolve {
    ExplicitSolve() = default;
    friend std::string shell::run_solve_lighting_command(shell::Shell&, const shell::UserIntent&);
    friend ExplicitSolve testing::explicit_solve_for_tests();
};

// The fit's one deterministic refusal: the level's stock lightmap cannot calibrate it. The Diagnostic's spec_id
// carries bakes::UnusableFit::reason_id, which the batch compares between attempts (LIGHTING-FIT-SHIP 4.3).
inline constexpr std::string_view kUnusableStockCode = "BAKE.LIGHTING.UNUSABLE_STOCK";
// The other deterministic refusal: the level's stock lightmap names no texture for a map the fit reads (or none at
// all), so the game draws it with the engine default and there is nothing to fit to. spec_id names the map.
inline constexpr std::string_view kNoStockLightmapCode = "BAKE.LIGHTING.NO_STOCK_LIGHTMAP";

// The digest of the fit's CPU-side inputs for a level: bakes::gather_data_key(...) (64 lowercase hex) of what
// gather_fit_inputs produces from the unedited level under canonical_fit_law(law). It hashes every gathered table in
// a fixed order, with the quality preset and the corpus' game build, and no code identity (baker version or build
// fingerprint): a decoder or gather change that moves the fit's inputs moves it; a code-only edit and a cosmetic
// '*' row edit do not. Code is covered by kFitCode, the golden and kBakerVersion (4.7 (i) rev 3.4).
// sample_fit_level's samples need the GPU baker and are not in it.
Result<std::string> gather_digest(const ExportSnapshot& unedited, const bakes::LightAssignment& law);

enum class FitStage : u32 { Sampling, SunShadows, LightSources, RowFit, GroundSky, SkyRange, Done };

// Steps of one derivation: the sampling, every planned bake (fit_planned_bakes) and the row fit. Each stage
// plans its bakes as it begins; one that ends early credits the rest, so `done` only grows and finish() leaves
// it at `total`. Only the fit's thread writes; total is stored before done, so a reader loads done first.
// `cancel` stops the derivation at the next GPU tile or stage; it then refuses.
struct FitProgress {
    std::atomic<u32> done{0}, total{1};
    std::atomic<bool> cancel{false};
    std::atomic<FitStage> stage{FitStage::Sampling};
    std::atomic<u32> stage_done{0}, stage_total{0};
    render::BakeProgress bake;   // the running unit-source or probe bake

    void plan(u32 bakes) {
        total = bakes + 2;
        done = 1;
    }
    void begin(FitStage s, u32 steps) {
        stage_total = steps;
        stage_done = 0;
        stage = s;
    }
    void step() {
        if (stage_done >= stage_total) return;
        ++stage_done;
        ++done;
    }
    void end_stage() {
        done += stage_total - stage_done;
        stage_done = stage_total.load();
    }
    void finish() {
        stage = FitStage::Done;
        done = total.load();
    }
};

// Fits the unedited level `unedited` on a new DXR device. No cache.
Result<DerivedLighting> derive_level_lighting(const ExportSnapshot& unedited, const bakes::LightAssignment& law,
                                              FitProgress* progress, ExplicitSolve);

// ---- the GPU half, whole, so bake_calib_tests scores exactly what the product fits ----------------

inline constexpr u32 kFitSourceSamples = 256;                   // paths per texel of each unit-source bake
inline constexpr u32 kReflectanceTrialSamples = 64;             // the same, of the bakes that choose the reflectance
inline constexpr u32 kFitSunDirectInGi = bakes::kFitSources;    // the rejected sun-in-GI route (a must-fail)
inline constexpr u32 kFitVolumeCells = kFitSunDirectInGi + 1;   // add_volume_cells' lights: the fit's fixed term
inline constexpr u32 kFitLightStrips = kFitVolumeCells + 1;     // the level's light strips (FitProblem::strips)
inline constexpr u32 kFitLightSheets = kFitLightStrips + 1;     // its light sheets (FitProblem::sheets)
inline constexpr u32 kFitLiveLamps = kFitLightSheets + 1;       // its spots and points as baked lights (FitProblem::lamps)
inline constexpr u32 kFitGlows = kFitLiveLamps + 1;             // and up: each of LightFitLevel::glows alone (GlowSource)
inline constexpr u32 kMaxGlowsOfAKind = 4;

struct LightFitLevel {
    std::string name;
    bool five{};                                  // 5-slice GI (stock's layout; gather may say otherwise)
    bool gather_encoding_wrong{};
    bakes::BakeInputs in;
    bakes::ChartPlan plan;
    bakes::LightAssignment provisional;           // the row it was gathered with (the law)
    std::vector<bakes::BakeMaterial> pictured;    // as gathered
    std::vector<bakes::BakeMaterial> materials;   // the same with the fit's reflectance (set_fit_reflectance)
    std::vector<bakes::LightRule> rules;          // per light, as gathered
    std::vector<f32> intensities;                 // likewise
    std::vector<u32> classes;                     // per light, its FitSource
    u32 lights_of[kFitLiveLamps + 1]{};           // per source, kFitSunDirectInGi to kFitLiveLamps included
    std::vector<u32> glows;                       // the materials whose glow may get a strength of its own, at most
                                                  // kMaxGlowsOfAKind ordinary glows and as many dark sheets
    std::vector<u32> sets;                        // charted sets
    std::vector<bakes::FitSample> samples;        // every 4th in-chart texel
    std::vector<f32> stock_dir, stock_pun, stock_ao;             // per sample
    std::vector<std::vector<Vec3>> normals;       // per set, per texel (NaN x: out of chart); keep_images only
    std::vector<std::vector<f32>> stock_e;        // per set, 3 per texel; keep_images only
    std::map<std::pair<u32, u32>, std::vector<f32>> source_e;   // (bounces, source) -> 3 per sample
    double median{};                              // median stock luminance of the samples
    std::vector<u16> stock_probes;                // 12 fp16 per probe, in.volumes' probes in order; empty: none
};

// E at the normal from a texel's fitted slices (stock decode or ours): 4-slice evaluates the world lobe
// at n; 5-slice evaluates the tangent taps at the frame's normal.
void slices_irradiance(const f32 v[5][3], bool five, Vec3 n, f32 out[3]);

Result<bakes::BakeInputs> gather_fit_inputs(const ExportSnapshot& unedited, const bakes::LightAssignment& law);
// Plans (identity with stock required), reads each charted set's G-buffer, picks the samples and decodes
// stock's GI, AO0, DirOcc and PunOcc at them. Empty on success, else why the level cannot be fitted.
std::string sample_fit_level(render::bake::DxrBaker&, const ExportSnapshot& unedited, bakes::BakeInputs, LightFitLevel&,
                             bool keep_images);
void restore_fit_inputs(LightFitLevel&);
// Every later bake of L gives the game's materials this reflectance. What was baked under another one is forgotten.
void set_fit_reflectance(LightFitLevel&, bakes::Reflectance);
// Appends the document's volumetric-light cells (bakes::document_volume_emitters) as lights of class kFitVolumeCells:
// their unit-source bake is the fit's fixed term (FitProblem::fixed), at their own power, and every later bake of L
// carries them, as a bake with "Include volumetric lights in bake" on does.
void add_volume_cells(LightFitLevel&, const model::Document&);
// One source alone (a FitSource, or kFitSunDirectInGi to kFitLiveLamps) at `bounces`, into source_e. Empty on success.
std::string bake_fit_source(render::bake::DxrBaker&, LightFitLevel&, u32 source, u32 bounces, u32 samples,
                            FitProgress* progress = nullptr);
bakes::FitProblem fit_problem(const LightFitLevel&, u32 bounces);
void apply_fit_row(LightFitLevel&, const bakes::FitRow&, u32 bounces, bakes::DirOccOccluders);
Result<bakes::RawLighting> bake_fit_level(render::bake::DxrBaker&, LightFitLevel&, u32 samples, u32 seed = 1,
                                          FitProgress* progress = nullptr);
// Both probe fits below read only the fit half of the probes (bakes::probe_in_fit_half); the probe gates judge
// the held-out half, so a fitted value cannot pass its gate on the probes it was chosen for.
// The probes' ground sky (LightAssignment::ground_ratio) under `row`: per channel, the ratio at which the
// level's baked probes have its stock probes' median log(E facing down / E facing up). Nothing when the
// level has no probes or the row no sky. Down/up asymmetry rises with the ratio, so when stock's lies outside
// what ratios 0 to 10000 give, the nearer end is the best the ground sky can do and is kept: cargobay's stock
// probes are more up-lit than ours with no ground sky at all (VOL_PARITY Round 4), and 0 puts its probes'
// median at -0.04 stop where the uniform sky gives +0.74.
std::optional<bakes::Rgb> fit_ground_ratio(render::bake::DxrBaker&, const LightFitLevel&, const bakes::LightAssignment& row,
                                           FitProgress* progress = nullptr);
// The sky range of the probes outside the level's visibility volumes (LightAssignment::outside_sky_range)
// under `row`: of kOutsideSkyRanges, the one whose baked probes' log luminance correlates best with the
// stock probes'. Nothing when the level has no probes outside them, no stock probes or no ShortRangeSky.
// m; 0 (unlimited) first: a tie keeps it. Surfaces only last: it is the largest change of law.
inline constexpr f32 kOutsideSkyRanges[] = {0.f, 256.f, 64.f, 16.f, 4.f, 1.f, bakes::kOutsideSkySurfacesOnly};
std::optional<f32> fit_outside_sky_range(render::bake::DxrBaker&, const LightFitLevel&, const bakes::LightAssignment& row,
                                         FitProgress* progress = nullptr);

// The probe bakes of each stage at most; the stage credits those it does not run.
inline constexpr u32 kSunShadowBakes = 3;   // choose_dirocc_occluders' policies
inline constexpr u32 kGroundSkyBakes = 3;   // fit_ground_ratio: no ground sky, unit ground sky, the first ratio
inline constexpr u32 kSkyRangeBakes = static_cast<u32>(std::size(kOutsideSkyRanges)) + kGroundSkyBakes;   // then the ratio refit
// The bakes fit_level_lighting plans for L at `bounces`: FitProgress::plan's argument.
u32 fit_planned_bakes(const LightFitLevel& L, u32 bounces);

struct DirOccChoice {
    bakes::DirOccOccluders chosen{};
    std::vector<std::pair<bakes::DirOccOccluders, double>> mean_error;   // even charts, |ours - stock|
};
// The occluder policy whose DirOcc is nearest stock's on the even charts; the gathered one without a sun.
DirOccChoice choose_dirocc_occluders(render::bake::DxrBaker&, LightFitLevel&, FitProgress* progress = nullptr);

struct LevelFit {
    DerivedLighting derived;
    bakes::FitRow row;
    DirOccChoice dirocc;
};
// The derivation on a sampled level: the unit-source bakes at the law's bounces, the DirOcc policy, the
// row fit. Leaves the level's inputs restored.
Result<LevelFit> fit_level_lighting(render::bake::DxrBaker&, LightFitLevel&, const bakes::LightAssignment& law,
                                    const std::string& stock_sha256, FitProgress* progress, ExplicitSolve);

}  // namespace echo::ui
