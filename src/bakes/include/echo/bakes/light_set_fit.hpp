#pragma once
// BAKE_LIGHTS_AUTHORING §5 and §12.10, frozen by LS0; packet DF builds light_set_fit.cpp (CPU only). The fit of
// derived bake lights: clusters of deficit (R2-1 linking), candidates, greedy selection with the benefit stopping
// rule, refinement through a callback the GPU half (DG) drives, acceptance A1-A7 against the joint alternative
// model, the 2-fold spatial cross-fit and symmetry pairing (R2-3: tied geometry and luminance, colour per side).
// Every entry point is deterministic and independent of thread count.
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo/bakes/bake_types.hpp>

namespace echo::bakes {

// Separate from kLightFitMethodVersion: it keys the .lightset files (§5.10).
inline constexpr u32 kLightSetMethodVersion = 1;

// §5.11, one table; R2-1 adds kLsLinkDist. Distances in m, angles in degrees, shares of a fold's stock energy
// unless named otherwise.
inline constexpr f32 kLsDeficitEv        = 0.5f;    // log2 deficit a sample needs
inline constexpr f32 kLsFloor            = 0.25f;   // x the median Y(s): darker samples are never deficit
inline constexpr f32 kLsVoxel            = 1.f;
inline constexpr f32 kLsLinkDist         = 3.f;     // R2-1: deficit voxels whose centres are this close link
inline constexpr f32 kLsMinClusterShare  = 0.02f;
inline constexpr u32 kLsCandPerCluster   = 64;
inline constexpr f32 kLsStopGain         = 0.05f;   // of the STARTING deficit
inline constexpr u32 kLsRunaway          = 32;      // a 33rd pick is LS.RUNAWAY, an error
inline constexpr f32 kLsAltMargin        = 0.8f;    // SSE(joint + light) <= this x SSE(joint)
inline constexpr f32 kLsAltScaleMaxAmbientEmitter = 8.f;
inline constexpr f32 kLsAltScaleMaxLight = 4.f;
inline constexpr f32 kLsReachShare       = 0.10f;   // an existing light is in reach when it faces this share of samples
inline constexpr f32 kLsMinShare         = 0.01f;   // A3
inline constexpr f32 kLsMinClusterFill   = 0.25f;   // A3: of its cluster's deficit
inline constexpr f32 kLsRegionGainStops  = 0.15f;   // A1: MAE drop
inline constexpr f32 kLsNoRegressEv      = 0.05f;   // A2
inline constexpr f32 kLsClearance        = 0.1f;
inline constexpr f32 kLsBlock            = 4.f;     // checkerboard block edge
inline constexpr f32 kLsGap              = 1.f;     // excluded band at faces bordering the other fold
inline constexpr f32 kLsFoldAgreePos     = 1.f;
inline constexpr f32 kLsFoldAgreeChroma  = 0.03f;
inline constexpr f32 kLsFoldAgreeIntensity = 0.30f;   // +-30 %
inline constexpr f32 kLsDirMedian        = 30.f;
inline constexpr f32 kLsDirShareAngle    = 45.f;
inline constexpr f32 kLsDirShare         = 0.6f;
inline constexpr f32 kLsDiffuse          = 0.2f;    // first-moment length / irradiance below this: DIFFUSE
inline constexpr f32 kLsSymMatch         = 0.9f;
inline constexpr f32 kLsSymTol           = 0.25f;
inline constexpr f32 kLsPairTol          = 1.5f;
inline constexpr f32 kLsPairLuminanceTol = 0.25f;   // R2-3: a tied pair's luminances within +-25 %

// Folds of the spatial cross-fit (§5.2).
inline constexpr u8 kLsFoldA = 0, kLsFoldB = 1, kLsFoldGap = 2;
inline constexpr u8 kLsFoldsAB = 3;   // as a fit_fold: every non-gap sample (the final fit)
// 4 m x/z checkerboard; within kLsGap of a block face that borders the other fold is the gap.
u8 ls_fold(Vec3 world_position) noexcept;

// One fit sample (every 4th in-chart texel; DG fills it).
struct LsSample {
    u32  set{}, chart{};
    u8   fold{};                  // kLsFoldA, kLsFoldB or kLsFoldGap
    Vec3 pos{}, n{};              // world; n unit
    f32  area{};                  // texel area, m^2
    f32  stock[3]{}, model[3]{};  // linear RGB E at the normal: stock decode, our bake under the row
    f32  stock_dir[3]{};          // unit direction light ARRIVES FROM: stock's first moment over 26 directions
    f32  stock_dir_len{};         // first-moment length / irradiance, 0..1 (A7's diffuse test)
};
// A static instance as symmetry detection sees it (a TLAS row).
struct LsInstance {
    u64  mesh_key{};
    Vec3 centre{};                // world AABB centre
    Vec3 aabb_min{}, aabb_max{};  // world; their union is the scene bounds whose centre is the symmetry origin
};
struct LsSymmetry {
    enum Kind : u8 { None, MirrorX, MirrorZ, Rot180 } kind{None};
    Vec3 origin{};                // refined by least squares over matched pairs (plane x / z = origin, or the axis)
    f32  matched_share{};         // of instances with a partner within kLsSymTol
};
Vec3 ls_image(const LsSymmetry&, Vec3 point) noexcept;          // the point's mirror or rotation image
Vec3 ls_image_dir(const LsSymmetry&, Vec3 direction) noexcept;  // the same for a direction

struct LsCluster {
    Vec3 centroid{}, mean_normal{};
    f32  spread{};                // |sum n| / count: < 0.3 is an enclosure
    f32  energy{};                // sum area (Y(s) - Y(p)), linked cluster (R2-1)
    f32  share{};                 // energy / the fold's stock energy
    Vec3 aabb_min{}, aabb_max{};
    std::vector<u32> samples;     // indices into the sample span, deficit samples of the fit fold
};
struct LsCandidate {
    LightKind kind{LightKind::Point};   // Point or Spot only (D1)
    Vec3 pos{}, dir{};                  // dir: unit, where a spot's light travels; zero for a point
    f32  cone{};                        // spot full outer cone, degrees, in [20, 170]
    f32  range{};
    bool free_space{true};              // the free-space filter (DxrBaker::trace, DG) passed it
};
// 3 floats per sample, one per channel, over EVERY sample of the span in order (gap and both folds included).
struct LsColumn { std::vector<f32> e; };
// A4's joint model. `variant` for Light: kLsVariantBase, kLsVariantUnshadowed, kLsVariantAttenMinus,
// kLsVariantAttenPlus or ls_cone_variant(); for Emitter / EmitterColour0Off and LocalAmbient, 0.
struct LsAlternative {
    enum Kind : u8 { LocalAmbient, Emitter, EmitterColour0Off, Light } kind{LocalAmbient};
    u32  id{};                    // Emitter: emitter_catalogue index; Light: the existing light's row; else 0
    u8   variant{};
    f32  scale_max{};             // kLsAltScaleMaxAmbientEmitter or kLsAltScaleMaxLight
    Rgb  colour{};
    Vec3 pos{}, axis{};           // Light: its position and the cone variant's axis
    LsColumn column;              // full bounce
};
inline constexpr u8 kLsVariantBase = 0, kLsVariantUnshadowed = 1, kLsVariantAttenMinus = 2, kLsVariantAttenPlus = 3;
// cos^n with n in {0, 1, 2, 4, 8} (n_index 0..4) about the light's axis or axes 20 / 30 degrees off it
// (axis_index 0..2).
constexpr u8 ls_cone_variant(u8 n_index, u8 axis_index) noexcept { return static_cast<u8>(16 + 3 * n_index + axis_index); }

struct LsPlan {
    std::vector<LsCluster>          clusters;
    std::vector<LsCandidate>        candidates;   // <= kLsCandPerCluster per cluster
    std::vector<u32>                cluster_of;   // per candidate
    std::vector<std::optional<u32>> pair_of;      // per cluster: its mirror partner (A6)
};
struct LsPick {
    u32                candidate{};   // index into LsPlan::candidates
    LsCandidate        light;         // as refined
    f32                gain_share{};  // its held-in gain over the STARTING deficit (the stopping-rule trace)
    std::optional<u32> partner;       // index into LsSelection::picks of its tied mirror pick
};
struct LsSelection {
    std::vector<LsPick>      picks;
    f32                      starting_deficit{};
    std::vector<std::string> trace;   // one line per tried pick: kept / stopped and why
};
// Re-traces one candidate's screening column on the given samples (DG, on the device). Empty column: cancelled.
using LsRetrace = std::function<LsColumn(const LsCandidate&, std::span<const u32> samples)>;

enum class LsReason : u8 {
    RegionGain,        // A1
    Regression,        // A2
    Energy,            // A3
    LawSuspect,        // A4: an existing light's law variant explains it
    EmitterSuspect,    // A4: an emitter (or its COLOR0-off variant)
    AmbientSuspect,    // A4: the local ambient term
    Plausibility,      // A5
    SymmetryUnpaired,  // A6
    Direction,         // A7: stock's light does not come from it
    Diffuse,           // A7: the deficit has no direction
    FoldDisagree,      // the two runs did not both produce it
    Runaway,           // LS.RUNAWAY
};
std::string_view ls_reason_code(LsReason) noexcept;   // "LAW_SUSPECT", "SYMMETRY_UNPAIRED", "LS.RUNAWAY", ...

struct LsFoldNumbers {   // one held-out fold's §5.7 numbers for one light, on its footprint R_j
    f32 ev_before{}, ev_after{}, mae_before{}, mae_after{};
    f32 dir_median_deg{}, dir_share{};   // A7: median angle; share within kLsDirShareAngle
    f32 sse_ratio{};                     // A4: SSE(joint + light) / SSE(joint)
};
struct LsAccepted {
    LsCandidate        light;
    Rgb                colour{};          // linear, chromaticity per side for a tied pair (R2-3)
    f32                intensity{};
    LsFoldNumbers      numbers;
    std::string        region_label;
    std::optional<u32> pair;              // index into LsResult::accepted
};
struct LsRejection {
    u32         cluster{};
    Vec3        centroid{};
    LsReason    reason{};
    std::string alternative;              // the A4 alternative with the largest weight share, named
    f32         weight_share{};
    f32         sse_ratio{};
    f32         ev{};
};
struct LsStats { u32 clusters_evaluated{}, candidates_scored{}, alternatives_fitted{}; };
struct LsResult {
    std::vector<LsAccepted>  accepted;
    std::vector<LsRejection> rejected;    // every one, LS.RUNAWAY and SYMMETRY_UNPAIRED included
    bool                     calibrated{};   // both folds agree and every accepted light passes
    LsStats                  stats;          // the controls assert clusters_evaluated > 0 and candidates_scored > 0
    std::vector<std::string> report;         // §5.7 lines
};

// §5.13. Holds when >= kLsSymMatch of instances have a same-mesh partner within kLsSymTol of their image.
Result<LsSymmetry> detect_symmetry(std::span<const LsInstance>);
// §5.3-§5.4 on `fit_fold` (kLsFoldA, kLsFoldB or kLsFoldsAB): deficit samples, R2-1 linked clusters, candidates,
// pairs. Candidates' free_space is true here; DG filters and drops failures before screening.
Result<LsPlan> plan_light_set(std::span<const LsSample>, u8 fit_fold, const LsSymmetry&);
// §5.5 steps 2-3: greedy non-negative selection with the benefit stopping rule. `screening`: one column per
// candidate (scalar unit white, the bake's law, one shadow ray). A 33rd pick refuses LS.RUNAWAY.
Result<LsSelection> select_lights(std::span<const LsSample>, u8 fit_fold, const LsPlan&,
                                  std::span<const LsColumn> screening);
// §5.5 step 4: position on a shrinking 26-neighbour grid (0.5, 0.25, 0.125 m), spot aim and cone (+-10 then
// +-5 degrees), a move kept only if the fold objective drops. A cancelled retrace refuses.
Result<LsSelection> refine_lights(std::span<const LsSample>, u8 fit_fold, const LsPlan&, LsSelection,
                                  const LsRetrace&);
// §5.5 step 6 and §5.6 on `heldout_fold`: `full` is one full-bounce column per pick (bake_fit_lights).
Result<LsResult> accept_light_set(std::span<const LsSample>, u8 heldout_fold, const LsPlan&, const LsSelection&,
                                  std::span<const LsColumn> full, std::span<const LsAlternative>);
// §5.2: lights both runs produced (positions within kLsFoldAgreePos, chromaticity within kLsFoldAgreeChroma,
// intensity within kLsFoldAgreeIntensity); the rest are FoldDisagree.
Result<LsResult> agree_folds(const LsResult& a_on_b, const LsResult& b_on_a);

}  // namespace echo::bakes
