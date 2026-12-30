#pragma once

// LPIN: the light prototypes an authored light starts from (FROMSCRATCH_PLAN §5.1 "Prototype rows",
// our notes). Each is a stock 360-byte SGLightParams row (the layout is
// codecs::SceneLight). Per class, the source is the first row, in (level file name, row) order, that
// carries the class's most common pattern of the 224 undecoded bytes, with +0xD8 counted as -1. The
// pinned bytes are that row put through normalise_light_row. light_prototypes_tests re-derives every
// prototype from the stock corpus.

#include <array>
#include <cstddef>
#include <optional>
#include <span>
#include <string_view>

#include <echo_contracts.hpp>

namespace echo::registry {

inline constexpr std::size_t kLightRowSize = 360;

inline constexpr std::size_t kLightFlagsOffset          = 0x00;
inline constexpr std::size_t kLightKindOffset           = 0x04;
inline constexpr std::size_t kLightMaskOffset           = 0xD4;
inline constexpr std::size_t kLightShadowVisIndexOffset = 0xD8;
inline constexpr std::size_t kLightClusterPriorityOffset = 0x154;
inline constexpr std::size_t kLightUsageOffset          = 0xDC;

inline constexpr u32 kLightFlagShadow = 0x4;       // spot: shadow caster; directional: primary candidate
inline constexpr u32 kLightFlagSun    = 0x100000;
// Baked only (BAKE_LIGHTS_AUTHORING §4.3, model::kUseEncoding's row until launch LPB): usage 6, the runtime bits
// cleared, the active bit set. light_prototypes_tests checks these against kUseEncoding.
inline constexpr u32 kBakedOnlyUsage       = 6;
inline constexpr u32 kBakedOnlyClearFlags  = 0x1 | 0x2 | 0x20 | 0x800;
inline constexpr u32 kBakedOnlySetFlags    = 0x100;
inline constexpr i32 kNoShadowVisIndex = -1;
// Every light group: a new sun reaches static imports (LightMaskBitFlags 1) and movable ones (256) alike.
// Stock arena's sun has 0x2 and so lights none of its statics.
inline constexpr u32 kSunLightMask = 0xFFFF;

// baked_point and baked_spot start Baked only lights: pinned by the same rule from the stock usage-6 rows of
// their class (classify_baked_light_row), then put through the Baked only encoding.
enum class LightPrototypeKind : u8 { point, spot, spot_shadow, directional, sun, baked_point, baked_spot };

using LightRow = std::array<u8, kLightRowSize>;

struct LightPrototype {
    LightPrototypeKind kind;
    std::string_view   name;
    std::string_view   source_level;     // CGSceneResourceWin10/<source_level>.bin
    u32                source_row;
    std::string_view   source_sha256;    // of the stock row's 360 bytes
    std::string_view   pinned_sha256;    // of `bytes`
    LightRow           bytes;
};

// One per LightPrototypeKind, in enum order.
std::span<const LightPrototype> light_prototypes() noexcept;
const LightPrototype&           light_prototype(LightPrototypeKind) noexcept;

// Point (kind 0), spot (kind 1) with or without the shadow flag, directional (kind 2) with or without
// the sun flag. Empty for any other kind.
std::optional<LightPrototypeKind> classify_light_row(std::span<const u8, kLightRowSize> row) noexcept;
// baked_point for a point, baked_spot for a spot without the shadow flag, when the row's usage is 6; empty
// otherwise. classify_light_row never returns these two: its five classes partition the corpus.
std::optional<LightPrototypeKind> classify_baked_light_row(std::span<const u8, kLightRowSize> row) noexcept;

// A stock row as a prototype: shadow_vis_index -1 (the stock value is the row's rank among its own
// level's shadow spots), cluster_priority 0, and on the sun the shadow flag (which makes it the
// engine's primary directional and its shadow caster) and kSunLightMask. baked_point and baked_spot also take
// the Baked only encoding (usage 6, kBakedOnlyClearFlags cleared, kBakedOnlySetFlags set).
LightRow normalise_light_row(LightPrototypeKind, std::span<const u8, kLightRowSize> stock_row) noexcept;

}  // namespace echo::registry
