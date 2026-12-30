#pragma once

// The import-time lighting derivation's fit (F3). Light transport is linear
// in its sources, so each source (ambient of unit radiance, emissive at scale 1, the bounce of each
// light class) is baked alone and the level's stock E(N_geom) is fitted as their non-negative sum on
// the even-hash charts; the odd-hash charts are held out. The GPU half (the unit-source bakes and the
// samples) is the shell's (ui/lighting_derivation.hpp); this is the CPU half.

#include <array>
#include <map>
#include <span>
#include <string>
#include <vector>

#include <echo_contracts.hpp>
#include <echo/bakes/bake.hpp>

namespace echo::bakes {

// Bumped whenever the fit or its sampling changes what a level derives: cached derivations of an
// older method are refitted. 2: F2's layered and additive emission (942bb8f) changed every emissive column.
// 3: the probes' ground sky (ground_ratio, fitted to the stock probes). 4: the out-of-PVS probes' sky range
// (outside_sky_range), and the ground ratio refitted under it. 5: both probe fits read only the fit half of
// the probes (bakes::probe_in_fit_half), and the out-of-PVS candidates gain surfaces only. 6: the emissive
// scale is fitted with the ambient, the ambient is capped by stock's dim texels (ambient_cap_scale), and rows
// are chosen on the per-texel and chroma objective (texel_objective), not on per-set energy. 7: a level's
// derived row holds the law's emissive scale and fits its ambient uncapped, as method 5 did (EMITFIX: the
// capped arena ambient, 0.002 against 0.032, left the tunnels without the arena's light field).
// 8: the level's light strips are a source of their own (fit_row). Without them the ambient stood in for their light
// and lay as an even grey over the dark parts of the gauss sections.
// 9: so are its light sheets and its live lamps. The stock lightmap holds next to nothing of climax's hologram sheets,
// which gave our bake nearly all its light, and about half of the blue celebration room's one spot, which the game
// also adds live.
// 10: the live lamps have a strength (kLampStrengths), as whole or not at all left that spot out, and must be worth it
// (kMinLampGain).
// 11: a level's strongest glows have strengths of their own, and its dark sheets may glow.
// 12: the surfaces may throw back more light than their pictures show (kReflectances).
// Bump rule: bump it with any change that can alter a fit's answer, in light_fit.hpp/.cpp, the fit stages of
// src/shell-ui/light_fit_stages.cpp, kFitSourceSamples, kOutsideSkyRanges, sample_fit_level or gather_fit_inputs.
// It is part of law_fit_key, so a bump re-keys every shipped fit and needs the batch (tools/ship_lighting_fits.ps1);
// lighting_ship_tests' fit-code check (kFitCode) catches an edit there that forgot it.
inline constexpr u32 kLightFitMethodVersion = 12;
// The ambient alone may not outshine stock on more than this fraction of the even samples: stock's dim
// texels bound the pedestal, so missing emission cannot be refilled as a flat grey floor (DIAG_BAKE_COLOR).
inline constexpr double kAmbientCapQuantile = 0.1;
// The most the fit may brighten the light strips over the level's other glow.
inline constexpr double kMaxStripScale = 4;
// The light sheets glow at most as their material does.
inline constexpr double kMaxSheetScale = 1;
// What the fit may give the live lamps. They are held at each in turn: free, the log objective drives them to full
// strength in the dark texels, against the held-out charts.
inline constexpr f32 kLampStrengths[] = {0.25f, 0.5f, 0.75f, 1.f};
// The share of the held-out error the live lamps must take away before a law bakes them. Each strength is one more try
// at the held-out charts, so one of them comes out a hair nearer by chance.
inline constexpr double kMinLampGain = 0.01;
// What the fit may take for the game's materials beside their pictures, and the share of the held-out error it must take
// away for that. Where only thrown-back light falls, ten of the game's lightmaps hold 2 to 6 times what the pictures
// throw back, nearly without colour: as grey surfaces of 0.5 to 0.8 would.
inline constexpr Reflectance kReflectances[] = {{0.4f, 0.f}, {0.55f, 0.f}, {0.3f, 0.5f}};
inline constexpr double kMinReflectanceGain = 0.01;
// Which trial to take by its held-out error: the nearest, or the first where none takes min_gain of its error away.
std::size_t nearest_trial(std::span<const double> held_out_errors, double min_gain);
// Stock samples whose (max - min) / max exceeds this count toward the chroma term.
inline constexpr double kChromaSaturation = 0.3;
// The lightmap parity gate's per-set tolerance: a derived row whose held-out sets all fit within it is
// Calibrated, any other is Approximate.
inline constexpr double kLightingGateEv = 0.5;

enum FitSource : u32 { kFitAmbient, kFitEmissive, kFitSun, kFitSecondaryDirectional, kFitPunOccPunctual, kFitSpot, kFitPoint,
                       kFitSources };
inline constexpr u32 kFitFirstClass = kFitSun, kFitClassCount = kFitSources - kFitFirstClass;
// Weights: ambient r, g, b (each only in its channel), the emissive scale, one per light class, then the level's own.
inline constexpr u32 kFitStripsParam = 4 + kFitClassCount, kFitSheetsParam = kFitStripsParam + 1, kFitLampsParam = kFitSheetsParam + 1,
                     kFitParams = kFitLampsParam + 1;
using FitWeights = std::array<double, kFitParams>;

struct FitSample {
    u32 set{}, texel{}, chart{};
    bool odd{};                 // the chart's hold-out half
    Vec3 n{};                   // geometric normal
    f32 stock[3]{};             // stock E at n
};

// Per source, E at each sample's normal (3 per sample); empty when the source was not baked (the level
// has no light of that class).
using FitColumns = std::array<std::span<const f32>, kFitSources>;

struct FitProblem {
    std::span<const FitSample> samples;
    FitColumns columns;
    double median{};            // median stock luminance over the samples
    // 3 per sample: light no weight scales, added to every prediction (a level's volume cells at their own
    // power, so the fitted terms make room for them); empty: none.
    std::span<const f32> fixed;
    std::span<const f32> strips;   // 3 per sample: the level's light strips at scale 1; empty: it has none
    std::span<const f32> sheets;   // likewise its light sheets
    std::span<const f32> lamps;    // likewise its spots and points without a shadow channel, direct light and bounce
    // The map's own factors on the global row's constants, from its authored inputs (SKYLAW): the sky law's
    // scale per ambient channel, and one on the emissive scale. A per-level fit (fit_row) ignores them.
    f32 ambient_basis[3]{1.f, 1.f, 1.f};
    f32 emissive_basis{1.f};
    // The map's authored environment light (bakes::environment_radiance): when set, the ambient weights are
    // this radiance and the global row's ambient does not reach the level.
    bool has_environment{};
    f32 environment[3]{};
};

struct FitRow {
    f32 ambient[3]{};
    f32 emissive{};
    f32 strips{};                  // light_strip_scale; 0: none
    f32 sheets{};                  // light_sheet_scale
    f32 lamps{};                   // live_lamp_scale; 0: the lamps' own light is not in GI, only what `flag` says
    bool flag[kFitClassCount]{};   // the class's bounce is in GI
    double objective{};            // even-chart texel_objective
};

double fit_luminance(const f32 rgb[3]) noexcept;
FitWeights weights_of(const FitRow&) noexcept;
double fit_predict(const FitColumns&, std::size_t sample, int channel, const FitWeights&) noexcept;
double fit_predict(const FitProblem&, std::size_t sample, int channel, const FitWeights&) noexcept;   // with its fixed term

// Minimises the even-chart objective sum (ln(p + e) - ln(s + e))^2 over the `free` weights (the rest held)
// by damped Gauss-Newton, each step a non-negative least squares. Returns the objective.
double fit_log(const FitProblem&, std::span<const u32> free, FitWeights&);
// Scales the free weights so the even-chart luminance sum of the model equals stock's: the log objective
// sets the row's shape but sits low in energy, and the parity gate measures energy per set.
void energy_normalise(const FitProblem&, std::span<const u32> free, FitWeights&);
// The factor (at most 1) that brings the ambient down to stock at the kAmbientCapQuantile of the even
// samples' stock / ambient-alone luminance ratio.
double ambient_cap_scale(const FitProblem&, const FitWeights&);
// The row with class flags in {0, 1} (every pattern over the baked classes) whose ambient (and emissive
// when `fit_emissive`, else held at `emissive`) fit has the lowest texel_objective. With AmbientCap::On the
// ambient is capped by ambient_cap_scale; a free emissive scale is then refitted and carries what the cap removed.
// The level's own sources, where it has any: its light strips and light sheets are fitted together with the ambient, up
// to kMaxStripScale and kMaxSheetScale, and its lamps are in at one of kLampStrengths. Of every choice of them the
// one whose light lies nearest stock's on the held-out charts is taken; a source left out gives no light. The ambient
// stands in for sources we do not know, and strips that cannot carry the level would leave it black.
enum class AmbientCap : u8 { Off, On };
FitRow fit_row(const FitProblem&, bool fit_emissive, f32 emissive, AmbientCap);
// One glowing material's light alone, 3 per sample. `in_emissive`: the emissive column holds it too, at strength 1.
struct GlowSource {
    std::span<const f32> light;
    bool in_emissive{};
};
struct GlowFit {
    FitRow row;
    std::vector<f32> strengths;    // per source; 1 (in_emissive) or 0 where the level's light asks for no other
    std::vector<f32> fixed;        // the problem's fixed term with what those strengths add
    double held_out_error{};       // luminance off stock's, summed over the held-out samples
};
// fit_row with the emissive scale held, and a strength for each glowing material that needs its own. A strength is found
// on the even charts and kept only where the row fitted with it lies at least kMinLampGain nearer stock on the held-out ones.
GlowFit fit_row_and_glows(const FitProblem&, std::span<const GlowSource>, f32 emissive);
// Mean over even samples of the per-channel squared log error / 3, plus the mean squared log2-chroma
// error (R/G and B/G, natural log) over even samples whose stock saturation exceeds kChromaSaturation.
double texel_objective(const FitProblem&, const FitWeights&);
// Every weight continuous (the measured per-class scale of the bounce); for reports.
FitWeights free_fit(const FitProblem&);
// Per set, log2 of the model's summed luminance over stock's on the even or odd charts.
std::map<u32, double> fit_set_ev(const FitProblem&, const FitWeights&, bool odd);
// The largest |EV| over the sets; 0 when there are none.
double worst_set_ev(const std::map<u32, double>&) noexcept;

// Worker threads the fit's sums run on (0: the hardware's). The sums are chunked in a fixed order, so the
// result is the same bytes whatever the count.
void set_fit_workers(unsigned workers) noexcept;

// The one global emissive scale, fitted across levels: each level keeps its own (capped) ambient and class
// flags (fit_row with the scale held), and the scale minimises the mean over levels of texel_objective.
// Per-set energy alone cannot tell a flat ambient floor from emitter pools (DIAG_BAKE_COLOR). Every level
// counts once, however many samples it has.
struct JointEmissiveLevel {
    FitRow row;
    std::map<u32, double> even_ev, odd_ev;
};
struct JointEmissiveFit {
    f32 emissive{};
    double objective{};                      // mean over levels of texel_objective
    std::vector<JointEmissiveLevel> levels;  // in the order given
};
double joint_emissive_objective(std::span<const FitProblem>, f32 emissive, std::vector<JointEmissiveLevel>* levels = nullptr);
// Searches log2(scale) over [lo, hi]: a grid of 1/16 stop, then golden section around the best
// cell. The objective is not convex (a level whose ambient clamps at 0 plateaus), so the grid is what finds the valley.
JointEmissiveFit fit_emissive_jointly(std::span<const FitProblem>, f32 lo = 0.5f, f32 hi = 32.f);

// The global law's constants: ONE ambient radiance, emissive scale and set of class bounce flags shared by
// every level, minimising the mean over levels of texel_objective. No level keeps a value of its own, so
// a custom map bakes on exactly what the stock levels were scored with.
struct GlobalLevelScore {
    double objective{};                      // texel_objective on the even charts
    std::map<u32, double> even_ev, odd_ev;   // per-set log2(ours / stock)
};
struct GlobalFit {
    FitRow row;                              // row.objective: the mean over levels
    std::vector<GlobalLevelScore> levels;    // in the order given
};
// The weights a global row puts on this level: the row's constants times the level's bases.
FitWeights level_weights(const FitProblem&, const FitRow&) noexcept;
GlobalLevelScore score_level(const FitProblem&, const FitRow&);
// `flags_from`: hold the class flags at that row's instead of searching every pattern.
GlobalFit fit_global_row(std::span<const FitProblem>, const FitRow* flags_from = nullptr);

// Stock luminance at or below this is a black texel.
inline constexpr double kFitBlackStock = 1e-6;
// Why a level cannot take part in a fit (both empty when it can): no even or odd samples, at least half the samples
// on black stock, no ambient column, a stock median that is not positive, or a value that is not finite.
struct UnusableFit {
    std::string reason_id;   // the condition's stable name ("black_stock"); compared by the batch, never worded
    std::string text;        // the reason with the level's numbers, as the log prints it
};
UnusableFit unusable_fit_level(const FitProblem&);
// A global row outside these is a collapsed fit, never a law (the shipped rows: ambient luminance ~0.02,
// emissive_scale 2.4-2.7).
inline constexpr double kGlobalAmbientRange[2] = {1e-3, 1.0};
inline constexpr double kGlobalEmissiveRange[2] = {0.1, 100.0};
// Why a fitted global row is degenerate ("" when it is healthy): a non-finite objective, or the median over the
// levels of the ambient luminance (levels that take the row's ambient) or emissive scale (levels with emitters)
// they bake with, the row times their bases, outside its range.
std::string collapsed_global_row(const FitRow&, std::span<const FitProblem>);

}  // namespace echo::bakes
