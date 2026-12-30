#pragma once

// Which reflection probe a static prop samples (REFLECTIONS_PLAN 4.4, RP0_PROBE_TABLES 2-3).
//
// A static's probe is the low byte of its SInstanceData `asset_word` (row +12), packed into the GPU
// instance once at load and never re-selected [RP0 2.2]. Every stock row holds a probe index below the
// level's probe count, or 0xFFFF when the level has no probes [RP0 3.2]; it is not a model index.
//
// An unmoved stock static keeps the byte the stock tool chose. Any other static (moved, copied, added,
// imported) takes select_probe from its placement position: the runtime rule the engine applies to dynamic
// instances (useVolumes = 0). The stock tool's own per-static rule was never
// read [RP0 2.3], so for row-bearing statics this is a labelled heuristic. The export and the preview
// both decide through static_probe_word.

#include <span>
#include <unordered_map>

#include <echo/codecs/probe_resource.hpp>
#include <echo_contracts.hpp>

namespace echo::model {
struct Document;
}

namespace echo::codecs {

struct StaticInstanceResource;

inline constexpr u32 kNoProbeIndex = 0xFFFFFFFFu;
inline constexpr u16 kNoProbeWord = 0xFFFF;   // the stock tool's "no probe" (mpl_combat_gauss)

// Nearest point by squared distance in the engine's summation order; a tie keeps the first row.
// kNoProbeIndex when there are no points.
u32 select_probe(std::span<const ProbePoint> points, Vec3 position) noexcept;

// A prop's own stock row word and the position it stood at when that word was chosen.
struct StockProbeWord {
    u16  word{kNoProbeWord};
    Vec3 chosen_at{};
};

// By nodeid: every row of `table` whose actor has an import pose. A prop added after import has none.
std::unordered_map<u64, StockProbeWord> stock_probe_words(const model::Document&, const StaticInstanceResource& table);

// Whether a static still ships its own stock row's word: the set is stock and it stands at its stock position.
bool keeps_stock_probe_word(const StockProbeWord* stock, Vec3 position, bool stock_set) noexcept;

// The word a placed static ships with. `stock` is its own row's entry (null when it has none: a copy or
// an added prop); `stock_set` is false once the level's probes are no longer the stock set.
u16 static_probe_word(const StockProbeWord* stock, Vec3 position, std::span<const ProbePoint> points, bool stock_set) noexcept;

}  // namespace echo::codecs
