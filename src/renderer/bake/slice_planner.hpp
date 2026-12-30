#pragma once

// Sizes every bake GPU submission from measured GPU time. This GPU preempts compute only between
// dispatches, so one long dispatch holds the desktop compositor off for its whole length, and one over
// ~2 s is a TDR (DIAG_BAKE_FREEZE). Pure CPU: bake_slice_tests drives it with synthetic costs.

#include <echo_contracts.hpp>

#include <span>
#include <string>
#include <vector>

namespace echo::render::bake {

enum class BakeMode : u8 { Fast = 1, Background = 2 };

struct SliceBudget { double target_ms, cap_ms; u32 in_flight; };

constexpr SliceBudget budget_for(BakeMode mode) noexcept {
    return mode == BakeMode::Fast ? SliceBudget{16.0, 33.0, 3} : SliceBudget{4.0, 8.0, 2};
}

inline constexpr double kSliceCeilingMs = 100.0;
inline constexpr u32 kSliceCellTexels = 256;     // the smallest texel slice: four thread groups
inline constexpr u32 kSliceBandTexels = 65536;   // a band runs all its samples before the next band
inline constexpr u32 kSliceMaxBatch = 32;    // higher k bought no speed at S = 512 and made Fast tiles 3x longer

struct TileShape {
    u32 texel_first{}, texel_count{}, sample_first{}, sample_count{};
    double planned_ms = -1.0;   // the planner's prediction; < 0 = a probe of a band not measured yet
};

// Plans tiles over [0, texels) x [0, samples). Every texel sees its samples in order, one row of k at a
// time, so the accumulated sums do not depend on the plan. Every band is sized from its own measurements
// only: it starts with kSliceCellTexels x 1-sample probes, k stays 1 until one whole row of the band has
// retired, and no tile is planned above max(kGrowthFactor x the band's slowest retired
// tile, target / 4) ms. A neighbouring band's cost says nothing about this one (empty texels return at once).
// `fixed_batch` > 0 pins k.
class TilePlanner {
public:
    TilePlanner(u32 texels, u32 samples, u32 fixed_batch = 0);

    bool done() const noexcept { return band_first_ >= texels_; }
    TileShape next(double target_ms);
    void retired(const TileShape& tile, double gpu_ms);

    u64 units_total() const noexcept { return u64{texels_} * samples_; }

private:
    u32 band_of(u32 texel) const noexcept { return texel / kSliceBandTexels; }
    u32 band_texels(u32 band) const noexcept;

    u32 texels_, samples_, fixed_batch_;
    std::vector<double> band_ms_;        // ms per sample over the whole band; < 0 = not measured yet
    std::vector<double> band_peak_ms_;   // the band's slowest retired tile
    std::vector<bool> band_row_seen_;    // a whole row of the band has retired
    // The row whose parts are retiring now: their summed ms per sample becomes the band's figure once they
    // cover it, so per-part dispatch overhead (which inflates a small probe ~20x) does not stick.
    std::vector<u32> row_first_, row_texels_;
    std::vector<double> row_ms_;
    u32 band_first_ = 0, row_sample_ = 0, row_k_ = 0, cursor_ = 0;
};

// The solver's tagged GI pass plans its tiles over sampled texels only and maps each thread (a slot) to its
// texel. `slots` holds each texel's slot, or kNoTagSlot; texel_of_slot (slot_count words) receives the list.
// Returns why the slots are refused, or "" when every slot below slot_count has exactly one texel: the
// shader would read a texel of kNoTagSlot for a slot without one.
inline constexpr u32 kNoTagSlot = 0xFFFFFFFFu;
std::string tag_texel_list(std::span<const u32> slots, u32 slot_count, std::span<u32> texel_of_slot);

}  // namespace echo::render::bake
