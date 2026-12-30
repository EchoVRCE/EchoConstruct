#pragma once
// G-V2 (SHIP3 plan, S3-GV2; GV2-FIX): is a baked irradiance-volume block plausible lighting for the
// level it was baked for? A user's bake runs broken_volumes only; the reference below is for release tests
// (set_volume_reference_check). A blank map ships its baked volumes only when what ran passes; otherwise its
// bake stops (the stock volumes lit the world it removed), and another level keeps its stock ones with a Warning.
//
// The witness is ground truth for the same scene at the same probe positions: a reference bake at
// kGateReferenceScale x the preset's samples, as two independent halves (seeds). At least
// kGateMinAgreeing of the probes must agree with the reference, in EV and in lobe direction, within
// kGateAgree x the combined noise of the reference (its halves' disagreement) and of the preset (two
// more preset seeds), pooled over each probe's grid neighbours. Neither noise is measured from the
// block under test, so garbage cannot widen its own tolerance. As C-MOVE's reference (VOL_PARITY
// Round 2), with the noise local because a sky-only probe has none and one by a wall the most.
#include <span>
#include <string>
#include <vector>

#include <echo_contracts.hpp>
#include <echo/bakes/bake.hpp>

namespace echo::bakes {

// One chart texel of the bake: where it is, which way it faces, and the irradiance the lightmap
// gives it at its own normal (linear RGB, the fit's units).
struct SurfaceSample { Vec3 position{}; Vec3 normal{}; f32 irradiance[3]{}; };

// Every in-chart texel of `lighting`, placed by rasterising each chart triangle at texel centres on
// the CPU (the GPU G-buffer is not read back). Texels whose lightmap irradiance is zero are dropped.
std::vector<SurfaceSample> lightmap_surface_samples(const BakeInputs&, const ChartPlan&, const RawLighting&);

inline constexpr u32 kGateShippedSeed = 1;            // the seed the shipped block bakes with
inline constexpr u32 kGateRepeatSeeds[2] = {2, 3};     // the preset again: its own noise
inline constexpr u32 kGateReferenceSeeds[2] = {11, 12};
inline constexpr u32 kGateReferenceScale = 16;         // x the preset's volume samples, per half
inline constexpr f32 kGateAgree = 3.0f;                // x the combined noise (sigma), as C-MOVE
inline constexpr f32 kGateMinAgreeing = 0.95f;         // of the compared probes, in EV and in direction
inline constexpr f32 kGateFloorStops = 10.0f;          // luminance floor under the reference's median: "black"
inline constexpr int kGateNoiseRadius = 1;             // probes each way whose splits pool into a probe's noise (3x3x3)
inline constexpr f32 kGateStorageStops = 0.0014f;      // log2(1 + 2^-10): one half-float step of a DC
inline constexpr f32 kGateStorageLobe = 0.0017f;       // sqrt(3) x 2^-10: one half-float step of each lobe term near 1

// The bakes the gate compares against. Every one has the level's volume layout.
struct VolumeReference {
    RawVolumes half[2];                                // reference_inputs, kGateReferenceSeeds
    RawVolumes repeat[2];                              // the preset, kGateRepeatSeeds
};
BakeInputs reference_inputs(const BakeInputs&);        // the preset's volume samples x kGateReferenceScale

struct VolumeGateReport {
    bool pass{};
    std::vector<std::string> failures;               // one sentence per failed check
    u64 probes{};
    u64 nonfinite{};                                 // probes with a NaN or infinite value
    u64 negative{};                                  // probes with a negative DC or a directional term outside [0, 1]
    u32 dead_filled{};                               // probes inside geometry, filled from neighbours as stock does
    bool equals_stock{};                             // every sample is the level's stock block, bit for bit
    u64 compared{};                                  // probes every reference bake gives a finite, in-range value
    f32 ref_sigma_ev{}, preset_sigma_ev{};           // stops, luminance of the DC: medians of the per-probe noise
    f32 tolerance_ev{};                              // median of the per-probe tolerances
    f32 ev_agree{};                                  // fraction of compared probes within their tolerance
    u64 varying{};                                   // compared probes whose noise band exceeds the storage step
    f32 varying_agree{};                             // fraction of those within their tolerance
    f32 median_ev{}, p05_ev{}, p95_ev{};             // log2(shipped / reference)
    u64 lobed{};                                     // compared probes whose reference lobe stands above its noise
    f32 median_lobe{};                               // |reference lobe| (0: isotropic, 1: all light from one side)
    f32 tolerance_dir{};                             // median per-probe tolerance on the lobe vector's length
    f32 dir_agree{};                                 // fraction of lobed probes within their tolerance
    f32 median_dir{};                                // |shipped lobe - reference lobe| over the lobed probes
};

// The faults that need no reference bake, one sentence each: a wrong layout, broken numbers, the stock block, or
// every probe black while the surfaces are lit.
std::vector<std::string> broken_volumes(const BakeInputs&, const RawLighting&, const RawVolumes& shipped);
// Release tests only: every bake also runs check_volume_plausibility, whose reference takes as long as the rest of
// arena's bake. Off unless set.
void set_volume_reference_check(bool on) noexcept;
bool volume_reference_check() noexcept;
VolumeGateReport check_volume_plausibility(const BakeInputs&, const RawVolumes& shipped, const VolumeReference&);
std::string volume_gate_summary(const VolumeGateReport&);   // one line of every measurement

}  // namespace echo::bakes
