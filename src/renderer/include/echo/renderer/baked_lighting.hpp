#pragma once

// The BAKED-LIGHTING RESOURCE: `CGLightMapResource`, its five-texture pages, and the per-vertex
// lightmap-UV normaliser. CPU-side, no graphics API, no path, no level name.
//
// ★★★ THIS RESOLVES WHICH TEXTURE GOES TO WHICH SHADER INPUT. IT DOES NOT SAMPLE ONE, AND IT MUST
//     NOT GROW A COMBINE. The combine now EXISTS and lives in `baked_gi.hpp`, read instruction by
//     instruction out of the shipped DXIL of shaderset `0x15452003B5EDFAB6` element 11. This file
//     still stops at the binding table, and that separation is deliberate: what a texture is FOR is
//     a property of the resource, what is DONE with it is a property of the shader.
//
// ★ THE PREMISE THIS FILE WAS WRITTEN UNDER IS NOW RETIRED. It used to say "no shader arithmetic
//   has been read"; 135/135 of the disassembled `.dxbc` hash-match, byte-exact by SHA-256,
//   containers in the shipped `CGShaderSetResourceWin10` corpus, and `recon/shader_math/` reads the
//   GI fetch, decode, lobe and diffuse combine out of them. See `baked_gi.hpp`.

#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::render {

// ── S6: the five slots of a lightmap page, IN SLOT ORDER ─────────────────────────────────────────
//
// NRadEngine::Serialize(SLightMapTextureNames&) serialises exactly
// five 8-byte fields; CGDrawDataSet::SetLightMap binds each to the input name below;
// CGLightMaps::Initialize fills the same 88-byte offsets from page fields +0..+32.
//
// ★ CORRECTION THIS PACKET CARRIES FORWARD: slots 3 and 4 are NOT "shadow0/shadow1" as the
//   knowledge bank recorded. They are the directional-light and punctual-light occlusion maps, and
//   both names are rad_hash-confirmed against shipped shadersets (579 and 578 records).
enum class LightMapSlot : u32 {
    Gi                = 0,   // k_ambient_lightmaps
    Ao0               = 1,   // k_ambient_lightmap_ao0
    Ao1               = 2,   // k_ambient_lightmap_ao1
    DirLightOcclusion = 3,   // k_dirlight_occlusion_map
    PunctualOcclusion = 4,   // k_punctual_occlusion_map
};

inline constexpr u32 kLightMapSlotCount = 5;

// ★★ BIND BY INPUT NAME. NEVER BY A FIXED SLOT NUMBER, NEVER THROUGH THE MATERIAL OVERRIDE MAP.
//    The descriptor table is sparse and `slot` is not stable per name -- `k_ambient_lightmaps`
//    alone uses descriptor slot 2, 5 or 11 depending on the element, 3,983 of 4,358 populated
//    tables have holes, and one input name spans 32 distinct slots corpus-wide. A "slot N is the
//    lightmap" rule produces garbage or black binds that read as a lighting bug and get "fixed" by
//    tuning a constant.
//    ★ The override map cannot be the route either: all five of these are declared
//      `engineresource == 1` with `textureassetid == -1` in 100% of shipped records, and the
//      material's +336 map is consulted only when `engineresource == 0`.
std::string_view light_map_slot_input_name(LightMapSlot) noexcept;

// The same name as the 64-bit symbol the shaderset record actually carries. Computed, never
// tabulated: a hard-coded hash is a second copy of a name that can drift from the first.
Symbol64 light_map_slot_input_hash(LightMapSlot) noexcept;

// ★ ABSENT MEANS "TAKE THE ENGINE DEFAULT FOR **THAT** SLOT" -- not slice 0, not the whole page
//   off, and not a texture this project picked. Each slot falls back independently
//   [CGLightMaps::Initialize, separate 88-byte defaults at +5648 / +5912 / +6000].
inline constexpr u64 kLightMapSlotAbsent = 0xFFFFFFFFFFFFFFFFull;

struct LightMapPage {
    u64 slot[kLightMapSlotCount]{};

    u64  texture(LightMapSlot s) const noexcept { return slot[static_cast<u32>(s)]; }
    bool wants_engine_default(LightMapSlot s) const noexcept {
        return texture(s) == kLightMapSlotAbsent;
    }
    // A page whose five fields are ALL absent is "no lightmaps at all", which is legal and is what
    // the engine's own enable test computes.
    bool empty() const noexcept;
};

struct LightMapData {
    std::vector<LightMapPage> pages;
    u64 gpu_data_size{};     // 0 on 635/635 -- which is why the alternative UV buffer is never made
    u32 element_size{};      // 4 on 635/635
    u32 light_uv_count{};    // 0 on 635/635
};

// `CGLightMapData` [AttachToStream], read as the file lays it out:
//   +0  u32 meshinstancebindings count   (0 on 635/635)
//   +4  u32 scalar                       (lands at struct+56; 0 on 635/635)
//   +8  u32 page count P
//   +12 P x 40-byte SLightMapTextureNames
//   then u64 gpudatasize, u32 elementsize, u32 lightuvcount
// so `size == 28 + 40*P` exactly, and that holds on 635/635 including the two zero-page files.
//
// ★ REFUSES a non-zero meshinstancebindings count. That table has count 0 in 635/635, so its
//   32-byte element layout has ZERO test vectors anywhere in the corpus. Skipping `32*count` bytes
//   on a guess would silently shift every page.
bool decode_light_map_resource(std::span<const u8> bytes, LightMapData& out, std::string& error);

// ── The resolved binding: one row per slot, ready to hand to a binder that does not exist yet ────
struct LightMapBinding {
    LightMapSlot     slot{};
    std::string_view input_name;
    Symbol64         input_hash{};
    u64              texture{};        // valid only when `engine_default` is false
    bool             engine_default{}; // ★ UNRESOLVED, not a substitute -- see below
};

// ★★ AN `engine_default` ROW IS A HOLE THIS PROJECT CANNOT FILL YET, AND IT SAYS SO.
//    The engine's own defaults (`CGEngineResources+7456`; the strings `gi_lightmap_default` /
//    `ao0_lightmap_default`) have never been LOCATED -- only readers were found, never a writer.
//    And this is not a corner: across all 1,023 stock pages the GI slot is absent on 997 (97.5%),
//    ao0/ao1 on 870 (85.0%), dirlight-occlusion on 998, punctual-occlusion on 997. Only 26 pages
//    carry a real GI id. So a caller that substitutes any texture here is inventing content on
//    97.5% of pages. Leave the row unresolved, or label whatever you bind as preview-only.
std::vector<LightMapBinding> resolve_page_bindings(const LightMapPage&);

// ── The formats, checked rather than assumed ─────────────────────────────────────────────────────

// Texture-resource header words. Offsets from our notes
// (+196 full_width, +200 full_height, +204 total_mips, +208 array_size, +216 dxgi_format,
// +220 is_srgb), each measured against the DDS payload on 12,275/12,275 assets.
struct LightMapTextureShape {
    u32 full_width{}, full_height{}, total_mips{}, array_size{}, dxgi_format{}, is_srgb{};
};

inline constexpr std::size_t kTextureShapeMinBytes = 224;

bool decode_texture_shape(std::span<const u8> bytes, LightMapTextureShape& out, std::string& error);

inline constexpr u32 kDxgiBc6hUf16 = 95;
inline constexpr u32 kDxgiBc5Unorm = 83;
inline constexpr u32 kDxgiBc4Unorm = 80;

// ★★ THE GI ATLAS IS TRUE LINEAR HDR. BC6H_UF16, exactly 1 mip, `is_srgb == 0` -- on 26/26 GI ids,
//    and every one of the 383 referenced slot textures has 1 mip and is_srgb 0.
//    ★ SO: NO LDR CLAMP AND NO sRGB DECODE ON THIS PATH. Either one is wrong, and clamping HDR
//      radiance to [0,1] is the kind of wrong that looks merely "flat".
//    This CHECKS the law and reports; it never coerces a texture into satisfying it.
bool gi_texture_is_linear_hdr(const LightMapTextureShape&) noexcept;

// ★★ SLICES PER LIGHTMAP SET = GI.array_size / AO.array_size, AND IT IS 4 **OR** 5.
//    Measured over 26/26 populated pages: ratio 5 on 18, ratio 4 on 8. A renderer that hard-codes a
//    4-member directional basis is arena-correct and wrong for 18 of the 26 GI pages -- the worst
//    failure mode there is for a fidelity gate that starts on the arena.
//
//    ★★★ THE APPARENT CONTRADICTION WITH THE BYTECODE IS ADJUDICATED, AND BOTH READINGS ARE
//        TRUE. `recon` records a shader computing `slice = 4*LIGHTUV.z + i`; it also records two
//        others computing `5*LIGHTUV.z + {0,1,2,3,4}`. Measured over 149 array-coordinate sample
//        sites in 60 unique disassemblies: 25 sites use x4 in a loop whose trip count is exactly 4,
//        10 use x5 fully unrolled, 0 use any other multiplier -- and BOTH resolve to the same
//        `SGShaderInputs` field @20. It is a PER-SHADERSET ENCODING CHOICE, not a disagreement.
//        `[VERIFIED: our notes]`
//
//    ★★ AND 4 AND 5 ARE NOT THE SAME THING WITH A SPARE SLICE. 4 = one DC plus three direction
//       slices through one exponentiated-cosine lobe; 5 = radiance from five FIXED basis directions
//       through a full analytic GGX. `baked_gi.hpp` implements the first and REFUSES the second.
//       This function still returns the MEASURED ratio and 0 when the division does not come out
//       even; `gi_encoding()` is what turns that number into which arithmetic may run.
u32 slices_per_lightmap_set(u32 gi_array_size, u32 ao_array_size) noexcept;

// ── S5: the per-vertex lightmap-UV normaliser ────────────────────────────────────────────────────
//
// ★★ THE STREAM IS `R16G16_UNORM`. DIVIDE BY 65535 -- NOT 65536, AND NOT float16.
//    Format enum 23 at the `CGStaticInstanceResource::Attach` call site
//    resolves through the same tables the texture path uses: enum 23 is format 77
//    (VK_FORMAT_R16G16_UNORM) with an element size of 4, and that size is what the
//    call site independently declares in the same struct. Reading the bytes as float16 yields NaN
//    on one stock level and -1833.0 on another.
//    ★ SCOPE OF THE EVIDENCE, STATED: that is a VULKAN format table read out of the Quest binary,
//      while the shipped data is `...Win10` and the target is D3D12. The same call site was not
//      re-read in `echovr.exe`. The conclusion is corroborated elsewhere in `recon`, but the
//      evidence is narrower than the assertion.
inline constexpr f32 kLightMapUvNormaliser = 65535.0f;

constexpr Vec2 decode_light_map_uv(u16 u, u16 v) noexcept {
    return {static_cast<f32>(u) / kLightMapUvNormaliser,
            static_cast<f32>(v) / kLightMapUvNormaliser};
}

// ── The byte seam ────────────────────────────────────────────────────────────────────────────────
struct BakedLightingProvider {
    virtual ~BakedLightingProvider() = default;
    // `CGLightMapResourceWin10\<scene>.bin`. Keyed by the SCENE, not by the level: all 626 scene
    // stems have one of the same name. Its GPU sidecar is zero-length on 635/635, so it is not
    // fetched. The key is opaque here -- the renderer never spells a level.
    virtual bool fetch_light_maps(Symbol64 scene, std::vector<u8>& out) = 0;
    // `cgtextureresourceWin10\<asset>.bin`. Only the header words are read.
    virtual bool fetch_texture_shape(Symbol64 asset, std::vector<u8>& out) = 0;
};

// One scene's baked-lighting set: the pages, their resolved bindings, and the measured slice ratio.
class BakedLighting {
public:
    explicit BakedLighting(BakedLightingProvider* provider) noexcept : provider_(provider) {}

    bool open(Symbol64 scene);

    bool ready() const noexcept { return ready_; }
    const LightMapData& data() const noexcept { return data_; }

    // Per page, in page order. A row with `engine_default` set is unresolved on purpose.
    const std::vector<std::vector<LightMapBinding>>& bindings() const noexcept { return bindings_; }

    // 0 when no page carries both a GI and an AO id, or when the division is not even. Never 4 by
    // default -- see slices_per_lightmap_set().
    u32 slices_per_set() const noexcept { return slices_per_set_; }

    u32 pages_total() const noexcept { return pages_total_; }
    u32 pages_empty() const noexcept { return pages_empty_; }
    // ★ The denominator the derivation omitted. Published so nobody reads "26 pages" without it.
    u32 slots_wanting_engine_default() const noexcept { return default_slots_; }
    u32 slots_total() const noexcept { return pages_total_ * kLightMapSlotCount; }
    u32 gi_textures_checked() const noexcept { return gi_checked_; }
    u32 gi_textures_linear_hdr() const noexcept { return gi_linear_hdr_; }

    const std::vector<Diagnostic>& diagnostics() const& noexcept { return diagnostics_; }
    std::vector<Diagnostic>        diagnostics() const&& { return diagnostics_; }

private:
    BakedLightingProvider*                    provider_{};
    LightMapData                              data_;
    std::vector<std::vector<LightMapBinding>> bindings_;
    std::vector<Diagnostic>                   diagnostics_;
    u32  slices_per_set_{}, pages_total_{}, pages_empty_{}, default_slots_{};
    u32  gi_checked_{}, gi_linear_hdr_{};
    bool ready_{};
};

}  // namespace echo::render
