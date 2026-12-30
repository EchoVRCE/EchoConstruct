#include "slice_planner.hpp"

#include <algorithm>
#include <cmath>

namespace echo::render::bake {

namespace {
constexpr double kGrowthFactor = 4.0;
// Lets a band whose first tiles measured next to nothing reach full-size tiles in a few steps.
constexpr double kGrowthFloorOfTarget = 0.25;
// A failed timestamp read reports 0 ms; never let it read as free.
constexpr double kMinTileMs = 0.001;
// A tile this far over its prediction met a cost rise it may only partly cover (it can straddle it).
constexpr double kOverrunRatio = 2.0;
}  // namespace

TilePlanner::TilePlanner(u32 texels, u32 samples, u32 fixed_batch)
    : texels_(samples == 0 ? 0 : texels), samples_(samples), fixed_batch_(fixed_batch),
      band_ms_((texels + kSliceBandTexels - 1) / kSliceBandTexels, -1.0),
      band_peak_ms_(band_ms_.size(), 0.0), band_row_seen_(band_ms_.size(), false),
      row_first_(band_ms_.size(), ~0u), row_texels_(band_ms_.size(), 0), row_ms_(band_ms_.size(), 0.0) {}

u32 TilePlanner::band_texels(u32 band) const noexcept {
    return std::min(texels_, (band + 1) * kSliceBandTexels) - band * kSliceBandTexels;
}

TileShape TilePlanner::next(double target_ms) {
    const u32 band = band_of(band_first_), width = band_texels(band), band_end = band_first_ + width;
    const double estimate = band_ms_[band];
    const double allowed_ms = std::min(target_ms, std::max(band_peak_ms_[band] * kGrowthFactor,
                                                           target_ms * kGrowthFloorOfTarget));
    if (row_k_ == 0) {
        u32 k = 1;
        if (fixed_batch_ > 0) k = fixed_batch_;
        else if (band_row_seen_[band])
            k = static_cast<u32>(std::clamp(allowed_ms / estimate, 1.0, double{kSliceMaxBatch}));
        row_k_ = std::min(k, samples_ - row_sample_);
        cursor_ = band_first_;
    }

    const u32 k = row_k_;
    u64 tile_texels = kSliceCellTexels;
    if (estimate >= 0.0) {
        const double pieces = std::max(1.0, std::ceil(estimate * k / allowed_ms));
        tile_texels = static_cast<u64>(std::ceil(width / pieces));
        tile_texels = (tile_texels + kSliceCellTexels - 1) / kSliceCellTexels * kSliceCellTexels;
    }
    const u32 end = static_cast<u32>(std::min<u64>(band_end, cursor_ + tile_texels));

    const double planned_ms = estimate < 0.0 ? -1.0 : estimate * k * (end - cursor_) / width;
    const TileShape tile{cursor_, end - cursor_, row_sample_, k, planned_ms};
    cursor_ = end;
    if (cursor_ >= band_end) {
        row_sample_ += k;
        row_k_ = 0;
        if (row_sample_ >= samples_) {
            row_sample_ = 0;
            band_first_ = band_end;
        }
    }
    return tile;
}

// A part of a band scales up to the whole by its width. Until the parts of a row cover the band they can
// only raise its figure (the slow part sets the pace); a covered row replaces it, since it measured
// exactly the texels every later row runs.
void TilePlanner::retired(const TileShape& tile, double gpu_ms) {
    if (tile.texel_count == 0 || tile.sample_count == 0) return;
    const u32 band = band_of(tile.texel_first), width = band_texels(band);
    const double ms = std::max(gpu_ms, kMinTileMs);
    double row_ms = ms / tile.sample_count;
    if (tile.planned_ms > 0.0 && ms > kOverrunRatio * tile.planned_ms) row_ms *= ms / tile.planned_ms;
    const double band_ms = row_ms * width / tile.texel_count;
    band_ms_[band] = band_ms_[band] < 0.0 ? band_ms : std::max(band_ms_[band], band_ms);
    band_peak_ms_[band] = std::max(band_peak_ms_[band], ms);

    if (row_first_[band] != tile.sample_first) row_first_[band] = tile.sample_first, row_texels_[band] = 0, row_ms_[band] = 0.0;
    row_texels_[band] += tile.texel_count;
    row_ms_[band] += row_ms;
    if (row_texels_[band] >= width) {
        band_ms_[band] = row_ms_[band];
        band_row_seen_[band] = true;
    }
}

std::string tag_texel_list(std::span<const u32> slots, u32 slot_count, std::span<u32> texel_of_slot) {
    if (texel_of_slot.size() != slot_count) return "the slot list does not hold slot_count slots";
    std::fill(texel_of_slot.begin(), texel_of_slot.end(), kNoTagSlot);
    for (u32 texel = 0; texel < slots.size(); ++texel) {
        const u32 slot = slots[texel];
        if (slot == kNoTagSlot) continue;
        if (slot >= slot_count || texel_of_slot[slot] != kNoTagSlot) return "each slot below slot_count goes to one texel";
        texel_of_slot[slot] = texel;
    }
    if (std::ranges::find(texel_of_slot, kNoTagSlot) != texel_of_slot.end()) return "every slot below slot_count needs a texel";
    return {};
}

}  // namespace echo::render::bake
