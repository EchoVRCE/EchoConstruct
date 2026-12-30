#pragma once

// ★★ THE FRAME GRAPH IS DECLARED IN FULL AND FILLED IN PART.
//
// An earlier attempt built a simple editor first and then *adapted* it
// towards the real format. The renderer's version of that mistake would be to write the two passes
// it needs today and grow a graph around them later. So the graph below is the one `05` §3 records
// from the game, in the game's order, complete — and most of its slots are EMPTY.
//
//   cull/light-bin (9 cs) -> shadow -> depth-prepass -> forward-opaque(+GI, HDR R16G16B16A16F)
//    -> decals -> translucents/particles -> FOG (ps806) -> bloom -> TONEMAP (ps817)
//    -> grade + hardware-sRGB (ps819) -> display resolve -> blit
//
// An empty slot is not a comment: it is a row in `stage_template()`, it is reported by
// `PreviewRenderer::stages()`, it appears in the harness output and in the editor's status bar with
// its own GPU timestamp, and `tests/preview_main.cpp` asserts this list against `05` §3 by name and
// by order. Adding a real pass is therefore filling a slot — never restructuring one.
//
// ★ WHY THERE IS NO TONE CURVE IN THE FILLED SET. `05` §5 forbids a fabricated magnitude in any
//   shading, post or exposure path, and `Tonemap` (ps817) and `Grade` (ps819) are exactly those
//   paths. A placeholder curve would be a tuned constant wearing a placeholder's name — the precise
//   failure mode the old editor's `K = 9.74` was. So both stay EMPTY, and `DisplayResolve` performs
//   only the sRGB ENCODE that the hardware does for a _SRGB render target view: a colour-space
//   change, not a look.

#include <span>
#include <string_view>

#include <echo_contracts.hpp>

namespace echo::render {

enum class Stage : u32 {
    CullLightBin,
    Shadow,
    DepthPrepass,
    ForwardOpaque,
    Decals,
    Translucent,
    Fog,
    Bloom,
    Tonemap,
    Grade,
    DisplayResolve,
    Blit,
};

inline constexpr u32 kStageCount = 12;

enum class StageState : u8 { Empty, Filled };

struct StageInfo {
    Stage            stage{};
    std::string_view name;
    // The game pass this slot is reserved for, as `05` §3 names it. Present on EMPTY rows too --
    // that is what makes the slot addressable before anything fills it.
    std::string_view engine_pass;
    // What actually executes here today. Empty string on an empty slot. Deliberately distinct from
    // `engine_pass`: `Translucent` runs the editor's overlay geometry, which is NOT the game's
    // translucent pass, and a reader must be able to see that without reading the source.
    std::string_view holds;
    // ★★★ WHY AN EMPTY SLOT IS EMPTY, WITH THE MEASUREMENT THAT SAYS SO. "Empty" alone reads as
    //     "nobody got to it yet", and on this graph that is wrong for every row: each one is
    //     blocked on a specific thing that is missing from the shipped bytes, and each of those has
    //     a denominator. Carrying the reason HERE rather than in a report is what stops the next
    //     engineer re-deriving it -- and what makes a stale reason fail a test instead of ageing
    //     quietly into a fact. Empty string on a FILLED row.
    std::string_view blocked_by;
    StageState       state{StageState::Empty};
    u32              draws{};
    u32              instances{};
    f32              gpu_ms{};
};

// The declared graph with all counters zeroed. A renderer copies this and fills the counters.
std::span<const StageInfo> stage_template() noexcept;

}  // namespace echo::render
