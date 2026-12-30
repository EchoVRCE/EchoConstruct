#pragma once

// Selective rebake (LIGHTFIX31): which charts a partial bake lights again, the key its result is cached
// under, and the cache's file form of a bake's raw lightmaps (LightmapBase).

#include <echo/bakes/bake_types.hpp>
#include <echo/codecs/texture_resource.hpp>

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace echo::bakes {

enum class RebakeMode : u8 {
    Full,        // every chart
    OutOfDate,   // the statics whose SurfaceState is NeedsBake (out_of_date_actors)
    Selected,    // the statics the user picked
    NewOnly,     // the statics the base bake never lit
};

// Per BakeInputs instance, 1 where a rebake in `mode` lights it again. `states` (by actor) serves OutOfDate,
// `selected` (nodeids) Selected, `base_nodeids` NewOnly. A nodeid in `pinned` ("Keep original bake") is never
// picked. Charts the base has no texels for are lit whatever this says (bake_lightmaps' merge).
// A selective bake with no bake of ours under it: the game's original bake is the base. The targets are
// rebake_targets' with the level's stock statics as the base's; every other receiver keeps its stock texels
// (kKeepStock) and stock_base keeps every texel no target owns. Needs the stock lit page (StockState::read_page).
std::vector<u8> stock_base_targets(const BakeInputs&, RebakeMode, std::span<const InstanceBakeState> states,
                                   std::span<const u64> selected, std::span<const u64> pinned);
void keep_stock_except(BakeInputs&, std::span<const u8> targets);

std::vector<u8> rebake_targets(const BakeInputs&, RebakeMode, std::span<const InstanceBakeState> states,
                               std::span<const u64> selected, std::span<const u64> base_nodeids,
                               std::span<const u64> pinned);

// A partial bake is not the full bake of its inputs, so it is cached under its own key: the full key, the base
// it was merged into and the instances it lit again.
model::Sha256 partial_lighting_key(const model::Sha256& full, const model::Sha256& base, const BakeInputs&,
                                   std::span<const u8> retrace);

// What a partial bake's lighting is current for: `now` for the statics `retrace` lit again and the pinned ones,
// `before` (what the merged-into bake was current for) for every other static, and `before`'s level-wide fields
// unless every static out of date against `before` was lit again or is pinned (every static, when a level-wide
// field changed). So a surface the partial bake skipped still reads out of date, and a skipped light or sun
// change still reads as changed, afterwards.
LightingFingerprints partial_bake_from(const LightingFingerprints& now, const LightingFingerprints& before,
                                       const BakeInputs&, std::span<const u8> retrace);

// Tests' must-fail arms: "ignore-pins" (a pinned static is picked anyway), "relight-all" (every static is picked),
// "covers-all" (partial_bake_from returns `now`: a partial bake claims every surface), "global-stale" (out of date
// picks every static once anything is stale), "maybe-outdated" (out of date also picks MayBeOutdated neighbours).
void set_rebake_mutant(std::string_view);
// "ignore-pins" also makes the lightmap bake ignore kKeepStock, so no static keeps the stock texels.
bool pins_ignored_by_mutant();
// "gather-refuses": the gather refuses what it otherwise works around (two lights on the baked directional shadow,
// irradiance volumes or reflection probes that do not read).
bool gather_heals_off_by_mutant();
// "stock-base-refused": a selective bake with no bake bound falls back to a full bake (the pre-0.1.6 rule).
// "no-backdrop": the gather leaves the level's backdrop rows out, so the bake writes none of their texels.
bool stock_base_refused_by_mutant();
bool backdrop_ignored_by_mutant();
// "memory-component-order": the gather numbers an actor's model placements in the order its components sit in
// memory, which a save and reopen can change, instead of canonical order (the REOPENFIX bug).
bool component_order_ignored_by_mutant();
// "keep-deleted-backdrop": the gather keeps backdrop rows whose every piece is deleted.
// "stock-page-full-size": a stock lit page smaller than a set is decoded as if it were 1024 x 1024.
bool deleted_backdrop_kept_by_mutant();

// Reflections captured over a partial bake: the inputs' probes key folded with that bake's lighting key, so a
// later full bake of the same inputs never takes them. "probes-full-key" is its must-fail arm.
model::Sha256 partial_probes_key(const model::Sha256& probes, const model::Sha256& lighting);

inline constexpr u64 kSetBlocks = u64{256} * 256;   // 4x4 blocks in a 1024 x 1024 set

// One 4x4 block of a stock lit-page set, decoded to RawLighting's forms (texel i = row * 4 + column).
struct StockBlock {
    u16 gi[5][16][4]{};
    u8 ao0[16][2]{}, ao1[16][2]{};
    u8 dir_occ[16]{}, pun_occ[16]{};
};
// The stock page holds `set` at `gi_slices` GI slices.
bool stock_page_holds(const StockLayout::Page&, u32 set, u32 gi_slices);
// `block` is a set block; each of its texels reads the page texel at the same place on the page.
void decode_stock_block(const StockLayout::Page&, u32 set, u64 block, StockBlock& out);
// A page at a set's own size in every slot, whose blocks an encoded page can take byte for byte.
bool stock_page_native(const StockLayout::Page&);
// Reads one slot of the stock lit page (mip 0 of every slice) into `page` at its own size, or says why it cannot.
std::string take_stock_page_slot(u32 slot, u32 dxgi_format, std::span<const codecs::TextureImage> images,
                                 std::span<const u8> payload, StockLayout::Page& page, u32& slices);
void put_stock_texel(const StockBlock&, u32 i, RawLighting& out, u32 set, u64 t);
// Copies every block `from_stock` marks from the stock page into an encoded page's slots (GI, AO0, AO1,
// DirOcc, PunOcc; slice-major, `sets` in page order at `set_slices` GI slices each).
void splice_stock_blocks(const StockLayout::Page&, std::span<const u8> from_stock, std::span<const u64> sets,
                         std::span<const u8> set_slices, std::span<std::vector<u8>* const, 5> slots);

std::vector<u8> serialise_lightmap_base(const LightmapBase&);
std::optional<LightmapBase> deserialise_lightmap_base(std::span<const u8>);

}  // namespace echo::bakes
