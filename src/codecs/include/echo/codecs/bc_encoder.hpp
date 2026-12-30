#pragma once

// Block compression for the bake's textures (BAKE design 4.6). BK-S freezes the interface; BK2
// implements the CPU path and the renderer's GPU path. P7m adds the colour formats for route-2 texture
// tint (MATERIALS_SPLITTER 6.8) and the block decode the tint reads its base through.

#include <functional>
#include <memory>
#include <span>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::codecs {

enum class BcQuality : u8 { Fast, Normal, Quick };

// One thread at a time; identical input -> identical bytes.
class BcEncoder {
public:
    virtual ~BcEncoder() = default;
    // Rows top-first; width and height multiples of 4; `out` is replaced by exactly the block bytes.
    virtual Status bc6h_uf16(std::span<const u16> rgba16f, u32 width, u32 height, BcQuality, std::vector<u8>& out) = 0;
    virtual Status bc5(std::span<const u8> rg8, u32 width, u32 height, std::vector<u8>& out) = 0;
    virtual Status bc4(std::span<const u8> r8, u32 width, u32 height, std::vector<u8>& out) = 0;

    // Colour blocks from RGBA8, R first, in the format's stored space (sRGB-encoded bytes for an _SRGB code).
    // These encode on the CPU with DirectXTex unless a derived encoder overrides them.
    // bc1 with `alpha_1bit` makes every texel whose alpha is below 128 transparent; without it alpha is ignored.
    virtual Status bc1(std::span<const u8> rgba8, u32 width, u32 height, bool alpha_1bit, std::vector<u8>& out);
    virtual Status bc3(std::span<const u8> rgba8, u32 width, u32 height, std::vector<u8>& out);
    // bc7e (third_party/bc7e, ISPC, SIMD-dispatched), threaded per block row: Fast is its "slow" preset, Normal
    // "basic", Quick "ultrafast" (mode 6 alone). The in-tree search it replaced runs only under use_legacy_bc7_for_tests,
    // DirectXTex's reference D3DXEncodeBC7 (~4 ms a block) only under use_reference_bc7_for_tests.
    virtual Status bc7(std::span<const u8> rgba8, u32 width, u32 height, BcQuality, std::vector<u8>& out);
};

struct Bc7Refit {
    u32 refit = 0;      // blocks re-encoded on the CPU
    u32 replaced = 0;   // of those, the ones the CPU decoded closer
};

// Block scores are summed squared errors over a block's 64 channels (0-255).
struct Bc7RefitPolicy {
    u32 refit_above = 0;       // a block scored at or under this is kept
    u32 target_block_sse = 0;  // stop once the surface's scores average at most this, counting a re-fit block as refit_above; 0 never stops
    u32 max_refits = 0;        // re-fit at most this many blocks
};

// Re-encodes with the CPU's fast search at `quality` the BC7 blocks scored above the policy's threshold, worst first,
// keeping whichever decodes closer. `scores` holds one score per block in row order, the encoder's own errors; when
// empty, each block is decoded and scored on the CPU. Deterministic; closes DirectXTex's GPU misses without paying
// the CPU on blocks it already got right.
Result<Bc7Refit> refine_bc7(std::span<const u8> rgba8, u32 width, u32 height, BcQuality quality, std::span<const u32> scores,
                            const Bc7RefitPolicy& policy, std::span<u8> blocks);

// The threads every CPU block encode and texture import may use: one per hardware thread unless capped (0 lifts
// the cap). Process-wide, for tests that share the machine with a game.
void set_encode_threads(u32 threads) noexcept;
u32  encode_threads() noexcept;

std::unique_ptr<BcEncoder> make_cpu_bc_encoder();   // DirectXTex for BC5 and BC6H; BC4 follows stock's encoder

// BC4 and BC5 for texture conversions, about 1 us a block: least-squares endpoints refined over their 3x3
// neighbourhood, plus the 6-value mode for a block holding 0 or 255. The virtual bc4 and bc5 keep the bakes' bytes
// (stock's exhaustive BC4 search at ~130 us a block, DirectXTex BC5). Threaded per block row; deterministic.
Status encode_bc4_fast(std::span<const u8> r8, u32 width, u32 height, std::vector<u8>& out);
Status encode_bc5_fast(std::span<const u8> rg8, u32 width, u32 height, std::vector<u8>& out);

// Test seam: routes every CPU bc7 call through DirectXTex's reference encoder, as before TEXPERF.
void use_reference_bc7_for_tests(bool on) noexcept;
// Test seam: routes every CPU bc7 call through the in-tree search bc7e replaced (TEXPERF-FIX-2), the quality baseline.
void use_legacy_bc7_for_tests(bool on) noexcept;

// The encoder texture conversions use: the one the registered factory makes (the editor registers its GPU encoder),
// with each call the factory's encoder refuses retried on the CPU; with no factory, or one that returns null, the CPU
// encoder. An empty factory unregisters, which the editor does before its device goes.
void set_preferred_bc_encoder(std::function<std::unique_ptr<BcEncoder>()> factory);
std::unique_ptr<BcEncoder> make_preferred_bc_encoder();

// Any block format the corpus ships (BC1, BC3, BC4, BC5, BC6H_UF16, BC7, and the _SRGB codes) to RGBA float in
// the stored space, rows top-first, as DirectXTex decodes it: BC4 fills R, BC5 R and G, the missing colour
// channels are 0 and a missing alpha is 1. Width and height as for the encoders.
Status decode_bc(u32 dxgi_format, std::span<const u8> blocks, u32 width, u32 height, std::vector<f32>& rgba);

}  // namespace echo::codecs
