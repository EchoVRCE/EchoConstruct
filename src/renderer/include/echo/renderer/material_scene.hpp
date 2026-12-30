// NOTICE: parts of this file are adapted from, or describe, Echo VR's shaders, solely for interoperability (an
// accurate material preview). They are not original EchoConstruct work and this file is excluded from
// EchoConstruct's MIT licence. All rights belong to their respective owners (Echo VR's developer and publisher); no
// ownership is claimed, EchoConstruct is not affiliated with or endorsed by them, and the adapted parts will be
// removed on a rights holder's request. See NOTICE and LICENSE.
#pragma once

// Materials and textures for the preview: the CPU-side half of giving the level its colour. No
// graphics API here either -- this resolves a submesh's material to a decoded texture and hands the
// renderer a GPU-ready image, so the whole join can be measured and tested without a device.
//
// ★★ TWO COLOUR-SPACE CONVENTIONS MEET IN THIS FILE AND THEY POINT IN OPPOSITE DIRECTIONS.
//
//    TEXTURES: the colour space is carried by the DXGI FORMAT and by nothing else. An `_SRGB`
//    format holds sRGB-ENCODED bytes and the SAMPLER decodes them; every other format is linear.
//    The engine hands the payload to DirectXTex with `flags = 0` -- no forceSRGB, no remap
//    (recon/texture_layouts §3, and the resource states it a second time at +220, agreeing on
//    12,275/12,275). So `TextureUpload::dxgi_format` is passed to D3D12 UNCHANGED and the shader
//    converts nothing.
//
//    MATERIAL PROPERTIES: `colorspace == 1` means the stored floats are ALREADY LINEAR -- the
//    engine converts sRGB->linear on the way in from the authoring tool and back on the way out
//    (recon/material_layouts §3.1). Converting them again renders every coloured material too dark.
//    ★ The preview reads material properties ONLY as integer indices (`layer0.uvset`,
//      `baseuvset`), whose `colorspace` is 0 on every material the corpus ships, so this convention
//      cannot silently bite here -- and `MaterialEntry` publishes the count of `colorspace == 1`
//      properties per material so the census is visible rather than assumed.
//      `tests/preview_main.cpp` asserts colorspace == 0 on every property this renderer READS, over
//      a non-empty population, which is a check that fails if anyone later reaches for a tint.

#include <algorithm>
#include <array>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <span>
#include <memory>
#include <vector>

#include <echo/codecs/material_law.hpp>
#include <echo/codecs/shader_input_vocabulary.hpp>
#include <echo/codecs/material_resource.hpp>
#include <echo/renderer/backdrop_shaders.hpp>
#include <echo/renderer/fx_shaders.hpp>
#include <echo/renderer/shader_programs.hpp>
#include <echo/renderer/stock_transmittance.hpp>
#include <echo/renderer/mesh_scene.hpp>
#include <echo/renderer/shaderset_link.hpp>

namespace echo::render {

// ── The two byte sources, declared the way MeshProvider is: the renderer names no path ──────────
// The material and texture keys whose bytes an edit changed, sorted and unique.
struct ChangedAssets {
    std::vector<u64> materials;
    std::vector<u64> textures;
    bool empty() const noexcept { return materials.empty() && textures.empty(); }
};

struct MaterialProvider {
    virtual ~MaterialProvider() = default;
    // CGMaterialResourceWin10\<asset>.bin, whole. There is no GPU sidecar for this type.
    virtual bool fetch(Symbol64 asset, std::vector<u8>& out) = 0;
    // For a provider that serves edited bytes ahead of the corpus: the keys whose bytes changed since the
    // last call, given the Document resources an edit touched (`all`: every one may have). A key an edit
    // removed or renamed is included. A corpus provider changes nothing.
    virtual ChangedAssets changed_assets(std::span<const ResourceId>, bool /*all*/) { return {}; }
};

struct TextureBlobs {
    std::vector<u8> resource;   // cgtextureresourceWin10\<asset>.bin
    std::vector<u8> sidecar;    // 0xBEAC1969CB7B8861\<asset>.bin  (== rad_hash(type + "gpu"))
};

struct TextureProvider {
    virtual ~TextureProvider() = default;
    // BOTH files. The header word at +192 says which of them holds the DDS, so a provider that
    // returns only one cannot be completed by guessing.
    virtual bool fetch(Symbol64 asset, TextureBlobs& out) = 0;
    // ★ ONE STREAMED MIP LEVEL. `RawTexturePackfileWin10\<asset>.bin` is the RAW TEXEL BYTES of a
    //   single level with no header of any kind, and its length on disk equals the byte count the
    //   texture resource states for that level -- 17,226/17,226 corpus-wide, and 0/17,226 under the
    //   reversed mip order. The library re-checks that equality per level and refuses the texture
    //   when it does not hold, because the failure mode is a level of the chain landing on the
    //   wrong bytes rather than an error.
    virtual bool fetch_packfile(Symbol64 asset, std::vector<u8>& out) = 0;
    // A second reader of the same packfiles for the texture streamer's own thread, which must never
    // share this one. Null when the provider cannot make one; its textures then stay at the mips
    // their resources ship.
    virtual std::unique_ptr<TextureProvider> packfile_reader() const { return nullptr; }
};

// ── One decoded material, reduced to what this preview can honestly shade with ───────────────────
//
// ★ THE BASE-COLOUR BINDING KEY IS NOT ONE NAME, AND THAT IS A MEASUREMENT.
//   Two material families ship, with different shader-input vocabularies:
//     * the STATIC WORLD family binds `layer0_basecolor_map` -- 508 of the 652 materials the
//       CGInstancedModelResource bucket references, 351 distinct textures;
//     * the CHARACTER family binds `shading_basecolormap` -- 710 materials, 683 textures.
//   Every one of those names is HASH-EXACT against the recovered vocabulary
//   (our notes for the `layer0_*` set, recon/material_layouts §3.6 for
//   the `shading_*` set), and the roles cross-check against a file that does not know the role:
//   the `layer0_basecolor_map` textures are 350/351 an `_SRGB` format, while `layer0_normalmap_map`
//   is BC5_UNORM on 322/322 -- the same signature `shading_normalmap` has on 710/710.
//   No material in the corpus binds both keys, so the order they are tried in cannot matter.
struct MaterialEntry {
    bool present{};              // the provider had the file AND it decoded
    u64  base_colour{};          // the bound texture asset; 0 == this material binds none
    u8   base_uv_set{};          // the TEXCOORD index `layer0.uvset` / `baseuvset` names
    u16  material_type{};
    u16  blend_mode{};
    bool via_layer0{};           // resolved through `layer0_basecolor_map`
    bool via_shading{};          // resolved through `shading_basecolormap`
    bool overrides_textures{};   // flags bit 9 -- without it the engine keeps the SHADERSET default
    u32  bindings{};
    u32  properties{};
    u32  properties_tool_srgb{}; // handles with colorspace == 1: stored floats ALREADY LINEAR
    u32  uv_set_property{};      // 0 == absent, 1 == `layer0.uvset`, 2 == `baseuvset`
    // ★ The colour space of the ONE property this renderer reads. It is published rather than
    //   assumed so `tests/preview_main.cpp` can assert it is 0 over a non-empty population -- a
    //   check that fails the moment anyone reaches for a colour-valued property here, which is
    //   exactly where the "already linear" convention would start rendering materials too dark.
    u16  uv_set_colorspace{};
};

// Decodes each material once, whoever asks. The mesh build needs the UV set while it is writing
// vertices and the texture build needs the binding afterwards; decoding twice would be the same
// bytes read twice and, worse, two places that could disagree.
class MaterialCatalogue {
public:
    explicit MaterialCatalogue(MaterialProvider* provider) noexcept : provider_(provider) {}

    // Never null. An absent or undecodable material yields an entry with `present == false`, which
    // is not an error: it means the submesh keeps the flat class colour and is counted as such.
    const MaterialEntry& lookup(Symbol64 name);

    // ★ THE DECODED RESOURCE ITSELF, because the level path needs the material's `+336` map keyed
    //   by an input name the SHADERSET chooses -- a name this file cannot enumerate ahead of time.
    //   Null when the material is absent or did not decode. Callers must reach the map through
    //   `MaterialResource::find_texture`, never by searching `texture_bindings`: the stock CMap is
    //   ordered by the SIGNED int64 value of its rad_hash keys, so a std::lower_bound over u64
    //   finds nothing on most materials, silently.
    const codecs::MaterialResource* resource(Symbol64 name);

    // Asks the provider what an edit to `resources` changed and drops those materials, so the next lookup
    // decodes their new bytes. Invalidates references from earlier lookups of them.
    ChangedAssets forget_changed(std::span<const ResourceId> resources, bool all);

    u32 requested() const noexcept { return requested_; }
    u32 decoded() const noexcept { return decoded_; }
    u32 missing() const noexcept { return missing_; }
    u32 failed() const noexcept { return failed_; }
    u32 with_base_colour() const noexcept { return with_base_; }
    u32 without_base_colour() const noexcept { return without_base_; }
    u32 without_override_map() const noexcept { return no_override_; }
    u32 tool_srgb_properties() const noexcept { return tool_srgb_props_; }
    u32 uv_set_non_zero() const noexcept { return uv_non_zero_; }

    const std::vector<Diagnostic>& diagnostics() const& noexcept { return diagnostics_; }
    std::vector<Diagnostic>        diagnostics() const&& { return diagnostics_; }

private:
    MaterialProvider*                       provider_{};
    std::unordered_map<u64, MaterialEntry>  entries_;
    // Held beside the entry rather than inside it: the entry is copied into reports and the
    // resource is a few kilobytes of tables that nothing downstream needs a copy of.
    std::unordered_map<u64, codecs::MaterialResource> resources_;
    std::vector<Diagnostic>                 diagnostics_;
    u32 requested_{}, decoded_{}, missing_{}, failed_{};
    u32 with_base_{}, without_base_{}, no_override_{}, tool_srgb_props_{}, uv_non_zero_{};
};

// ── A texture, ready for the GPU ────────────────────────────────────────────────────────────────
struct TextureLevelSpan {
    u32 width{};
    u32 height{};
    u64 offset{};    // into TextureUpload::texels
    u64 bytes{};
};

// A level above the uploaded ones, still in its RawTexturePackfile asset.
struct StreamedLevel {
    u64 packfile{};
    u32 width{};
    u32 height{};
    u64 bytes{};
};

inline constexpr u32 kEngineShippedMipCount = 8;

struct TextureUpload {
    u64  asset{};
    u32  dxgi_format{};    // ★ handed to D3D12 UNCHANGED. See the header comment.
    u32  width{};          // of D3D level 0 AS UPLOADED
    u32  height{};
    u32  full_width{};     // what the artist authored
    u32  full_height{};
    u32  total_mips{};     // the whole chain
    u32  resident_mips{};  // how many of the smallest ship inside the resource
    bool streamed{};       // at least one level came from a RawTexturePackfile asset
    bool srgb{};           // the format is an _SRGB variant
    u32  slices{1};        // > 1: a Texture2DArray, uploaded resident-only and never streamed
    // D3D subresource order: level + slice x mips, so index 0 is slice 0's largest level uploaded.
    std::vector<TextureLevelSpan> levels;
    // The engine streams this texture: the levels above `levels`, largest first (D3D level 0 is
    // streamable[0]). Empty when the whole chain was uploaded or the texture never streams.
    std::vector<StreamedLevel> streamable;
    // The levels concatenated, in D3D order. The renderer clears this once the bytes are on the
    // GPU; holding a level's worth of texels twice is the one allocation that would actually show.
    std::vector<u8> texels;

    u32 mip_count() const noexcept { return slices == 0 ? 0u : static_cast<u32>(levels.size() / slices); }
};

// What the pixel shader does with a batch. The values are the wire format of the `shade_mode` root
// constant and are mirrored in shaders/scene.hlsl.
enum class ShadeMode : u32 {
    Flat = 0,       // no material-supplied base colour: the class colour, as before textures existed
    Textured = 1,   // sample the base colour map
    Missing = 2,    // ★ a base colour WAS named and could not be loaded -- drawn as a LOUD flag
    Selection = 3,  // the selection outline: one flat highlight colour
    StaleHatch = 4, // amber diagonal stripes over an instance whose baked lighting is out of date
    HiddenInGame = 5, // pink stripes over a mesh the game does not draw at rest (kViewHiddenInGame)
};

// ── WHAT THIS RENDERER MAKES OF A SHADER-INPUT NAME ─────────────────────────────────────────────
//
// ★★ THE ROLE OF AN INPUT IS ITS NAME, AND A NAME IS A 64-BIT HASH. `SShaderInputData.inputname`
//    carries no string, so "what is this input for" can only be answered by hashing a name this
//    project can spell and comparing. That is what `classify_shader_input` does, hash-exact, and
//    it is the ONLY thing that decides a role here. An `_SRGB` DXGI format says "colour map"; it
//    does not say "albedo" -- emissive and opacity maps are stored sRGB too, and this renderer
//    once bound `layer0_emissive_map` as the surface albedo on 26 batches for exactly that reason.
//
// ★★ THE VOCABULARY IS GENERATED FROM THE GRAMMAR, NOT LISTED BY HAND. The predecessor of this
//    function was two hand-written arrays, and they were incomplete in four separate families in
//    the same way: `layer1_blend_mask` listed and `layer2_` not, `layer0/1/2_emissive_map` listed
//    and `layer3_` not. Every hand-kept list of a regular family drifts like that. So the names
//    are CONSTRUCTED -- family x qualifier x role token x layer index -- and one new role token
//    covers every layer at once. See `codecs/shader_input_vocabulary.cpp` for the grammar and its provenance.
using InputRole = codecs::ShaderInputRole;

// Hash-exact. `name` is `SShaderInputData.inputname` verbatim; no ordering or comparison is applied
// to it, so the signed-key trap that has bitten this project three times cannot arise here.
InputRole classify_shader_input(u64 name) noexcept;

// The generated vocabulary, published so a test can assert it is the size it should be and that no
// two constructed names landed on one hash -- a collision would silently hand one name another's
// role, which is the failure this whole mechanism exists to prevent.
u32 shader_input_vocabulary_size() noexcept;
u32 shader_input_vocabulary_collisions() noexcept;
// The largest `layerN_` index the grammar constructs. A bound input whose record `layer` field is
// above this is one the vocabulary provably cannot cover, and it is counted rather than ignored.
u32 shader_input_max_layer() noexcept;

// ── ONE DISTINCT INPUT NAME THIS SCENE BOUND ────────────────────────────────────────────────────
//
// ★ PUBLISHED PER NAME BECAUSE A TOTAL CANNOT BE CHECKED. "the role guard fired 654 times" is a
//   number; "it fired on `layer0_emissive_map` 528 times and on `k_lens_dirt_map` 96" is a fact
//   somebody can disagree with. Unrecovered names appear as their hash and are never labelled.
struct InputNameCensus {
    u64       key{};
    u32       inputs_bound{};      // records naming it that carried a texture after the override
    u32       inputs_excluded{};   // times the role guard refused it as a base-colour candidate
    u32       batches_base{};      // batches whose base colour it supplied
    // ★ Batches this name would have base-coloured under a role-BLIND format test and now supplies
    //   nothing. Only counted when `MaterialSources::measure_role_refusals` asks; see there.
    u32       batches_lost{};
    InputRole role{};
};

// ── WHERE A BATCH'S BASE COLOUR CAME FROM ───────────────────────────────────────────────────────
//
// ★★ TWO OF THESE ARE THE ENGINE'S OWN PATH AND ONE IS NOT, AND THE DIFFERENCE IS PUBLISHED PER
//    BATCH RATHER THAN AVERAGED AWAY.
//
//    `ShaderSetNamed` is the whole engine rule executed: the LEVEL's table names the (shaderset,
//    element), the element's own `SShaderInputData` rows are walked, `textureassetid` is taken
//    verbatim unless the material's bit 9 is set and the record is material-overridable -- and the
//    input's name is one this project can SPELL, hash-exact against the recovered vocabulary.
//
//    `ShaderSetSrgbRole` is the same walk with one thing missing: the winning input's name hash has
//    no recovered preimage. Constructing names over the grammar recovers 118 of the corpus's 148
//    distinct input names and 51 of the 55 that carry a default texture; 4 bound names, over 214
//    records, are still nothing but a hash (`tests/evidence/input_vocabulary.txt`).
//    ★ So the ROLE is taken from the texture instead
//    of from the name: an `_SRGB` DXGI format is a colour map and nothing else is
//    (`layer0_basecolor_map` is 99.7 % sRGB over 294 textures; `layer0_normalmap_map` is 0 % over
//    262). That is a cross-file agreement -- the texture file does not know its role and the
//    shaderset does not know its format -- but it is NOT a name, and no plausible label is invented
//    for one. `MaterialScene::base_colour_keys` publishes the hash that supplied every batch.
//
//    `MaterialOnly` is the pre-level-table path, kept because it is the control the level table is
//    measured against, not because it is a fallback anybody should rely on: it reads
//    `SGMeshShaderSet`'s consumers rather than the level's, and the engine does not.
enum class BaseColourSource : u8 {
    None = 0,
    MaterialOnly,
    ShaderSetNamed,
    ShaderSetSrgbRole,
};

// What routes a batch to its pass and pipeline state: the material's raw EMaterialType (+26) and
// EBlendMode (+24), which codecs::engine_blend_state and the material-type predicates classify.
// A batch without a decoded material draws as the engine's Forward Opaque with blending off.
// The per-batch maps beyond the base colour and emissive, by the SGShaderInputs name each resolves.
enum PassMap : u32 {
    kPassMapRim0,        // layer0_rimlighting_map
    kPassMapNormal0,     // layer0_normalmap_map
    kPassMapRim1,        // layer1_rimlighting_map
    kPassMapBlendMask1,  // layer1_layerblend_blendmask
    kPassMapSpecular0,   // layer0_specular_map
    kPassMapBlendMask2,  // layer2_layerblend_blendmask
    kPassMapGlow1,       // layer1_rimlighting_map, for the rim-only PS
    kPassMapGlow1Map2,   // layer1_rimlighting_map2
    kPassMapFlow1,       // layer1_flowmap_map
    kPassMapGlow2,       // layer2_rimlighting_map
    kPassMapGlow2Map2,   // layer2_rimlighting_map2
    kPassMapFlow2,       // layer2_flowmap_map
    kPassMapBackdropAtlas,   // layer0_albedo_map, the backdrop PS's flipbook
    kPassMapBackdropNoise,   // layer2_blend_mask, the backdrop PS's layer-2 noise
    kPassMapFxEmissive,      // layer0_emissive_map (fx variant 0) or layer1_emissive_map (variant 1)
    kPassMapFxBase,          // layer0_basecolor_map, whose alpha fx variant 1 blends toward
    kPassMapLayer1Emissive,  // layer1_emissive_map .. layer3_emissive_map of a layered unlit element
    kPassMapLayer2Emissive,
    kPassMapLayer3Emissive,
    kPassMapFlow0,           // layer0_flowmap_map of a layered unlit element
    kPassMapLitBase,         // layer0_albedo_map: the lit backdrop's albedo and alpha
    kPassMapLitFlow,         // layer1_flowmap_map: its mask's uv distortion
    kPassMapLitMask,         // layer1_blend_mask: its emissive and alpha mask
    kPassMapProgram0,        // a BackdropProgram's slots, in its order; 16 in all
    kPassMapProgramLast = kPassMapProgram0 + 15,
    kPassMapCount,
};
inline constexpr u32 kNoPassMap = 0xFFFFFFFFu;

// The laser-filler PSs' material fields (fx_shaders.hpp), each as its PS reads it.
struct FxParams {
    std::array<f32, 3> radiance{};   // layerN.emissive tint x intensity x emissivescale
    f32 opacity{};                   // opacityscale
    std::array<f32, 4> uv{1.f, 1.f, 0.f, 0.f};        // layerN.emissive.uvtransform scale, offset
    f32 scroll_speed{};
    std::array<f32, 4> base_uv{1.f, 1.f, 0.f, 0.f};   // layer0.basecolor.uvtransform
    f32 base_scroll_speed{};
    std::array<f32, 4> flow_uv{1.f, 1.f, 0.f, 0.f};   // layer1.flowmap.uvtransform, scrolling on v
    f32 flow_scroll_speed{};
    f32 flow_speed{}, flow_offset{}, flow_scale{};   // progressionspeed, offset, progressionscale
    f32 weight_scale{}, weight_offset{}, blend_fade{1.f};   // layer1.layerblend
    f32 emissive_factor{}, opacity_factor{};
};

struct BatchPass {
    u16 material_type{1};
    u16 blend_mode{0};
    codecs::MaterialBlendParams blend{};
    codecs::MaterialSpecularParams specular{};
    codecs::MaterialRimParams rim{};           // layer0.rimlighting
    codecs::MaterialRimParams rim1{};          // layer1.rimlighting, weighted by layer1_blend
    // layer1/2.layerblend: each takes its emissiveblendfactor share of layer0's emissive, and layer1's
    // weights its rim. A layer's mask map is bound only when the batch's element samples it.
    codecs::MaterialLayerBlendParams layer1_blend{};
    codecs::MaterialLayerBlendParams layer2_blend{};
    // The batch draws with the rim-only PS (its element binds no base colour and layer1 or layer2 has a
    // rim): its colour is the glow layers' rims, nothing lit.
    bool glow_only{};
    std::array<codecs::MaterialRimLayerParams, 2> glow{};   // layer1, layer2
    f32 normal_intensity{1.f};                 // layer0.normalmap.intensity
    // A class -1 backdrop batch draws with its ported PS alone; the offset is the material's one
    // property (layer0_albedo_map_uoffset, or layer0_flipbook_offset on the grid).
    const BackdropShader* backdrop{};
    f32 backdrop_offset{};
    // A laser-filler batch draws with its ported emissive PS alone.
    const FxShader* fx{};
    FxParams fx_params{};
    // Layers 1-3 of a layered unlit element (kLawLayered) each sample their own emissive map at UV0,
    // displaced by the layer's flowmap, through the layer's emissive uvtransform scrolling on v
    // [PS a9d6a6c0 .ll:1337, 1378-1401, 1442]. Identity where the material leaves a transform off.
    struct EmissiveLayerUv {
        std::array<f32, 4> uv{1.f, 1.f, 0.f, 0.f};
        f32 scroll_speed{};
        std::array<f32, 4> flow_uv{1.f, 1.f, 0.f, 0.f};
        f32 flow_scroll_speed{};
        f32 flow_offset{};   // 0: no flowmap displacement
    };
    std::array<EmissiveLayerUv, 3> emissive_layers{};
    // Layer 0 samples its emissive map through the layer's own uvtransform, displaced by its flowmap
    // sampled through the flowmap's uvtransform of that UV [a9d6a6c0 .ll:1282-1309].
    EmissiveLayerUv layer0_emissive{};
    // The generic path's layer 0 maps (base colour, normal, specular) sample through layer0.uvtransform. Left at
    // identity for a shader program, whose own matparamcb carries it.
    codecs::MaterialLayerUv layer0_uv{};
    // A class -1 batch whose shaderset is in kLitBackdropShaders draws with lit_backdrop_ps.
    bool lit_backdrop{};
    // A class -1 batch whose shaderset is in kBackdropPrograms draws with that program alone.
    const BackdropProgram* program{};
    std::vector<f32> program_params;   // its matparamcb dwords (a backdrop program's or a shader program's), 0..last @param
    // Any draw class: the batch's (shaderset, element) PS is a ported program (shader_programs.hpp) and every
    // slot's map loaded. Null keeps the generic material shading.
    const ShaderProgram* shader_program{};
    // A generically shaded batch whose stock PS computes a textured transmittance (stock_transmittance.hpp) and
    // whose two maps loaded, at maps[kPassMapProgram0] (transmittance) and [kPassMapProgram0 + 1] (normal).
    const StockTransmittance* stock_transmittance{};
    // The (shaderset, element) whose PS the stock draws this batch with; 0 when the level does not resolve one.
    u64 key_set{};
    u32 key_element{};
    // The material's flags bit 0 (CGMaterial::DoubleSided). Drawing ignores it: echovr.exe's
    // material passes use render-state combos 0-2, whose rasterizer state culls back faces (SHADER_INT8B §1).
    bool two_sided{};
    // The stock PS binds no k_clustered_lights, so the game adds no point or spot light to this batch
    // (element_takes_live_lights). Unlinked batches keep false: their PS is unknown.
    bool no_live_lights{};
    // The stock PS samples no GI array (codecs::row_gi_slices 0), so the game adds no baked lighting to this batch:
    // a static with a lightmap page gets no irradiance volume either (BAKEPARITY.md). Unlinked batches keep false.
    bool no_baked_gi{};
    bool has_material{};   // the batch's material resource decoded
    // Indices into `textures`, or kNoTexture. A rim is drawn only with its map (and layer1's also with
    // its blend mask); a rim without layer0's normal map falls back to the vertex normal.
    std::array<u32, kPassMapCount> maps = [] { std::array<u32, kPassMapCount> a{}; a.fill(kNoPassMap); return a; }();
};

struct MaterialScene {
    std::vector<TextureUpload> textures;
    // The material law per batch (codecs/material_law.hpp) and its emissive map, parallel to
    // `batch_texture`. A batch without a decoded material keeps the default law, which emits nothing.
    std::vector<codecs::MaterialLawParams> batch_law;   // layer_row is the batch's own index
    std::vector<codecs::MaterialLayerLaws> batch_layers;   // parallel to batch_law; zero unless kLawLayered
    std::vector<u32>        batch_emissive_texture;   // index into `textures`, or kNoTexture
    std::vector<BatchPass>  batch_pass;
    u32 batches_emissive{};               // the law emits: layer0.emissive.enabled
    u32 batches_emissive_mapped{};        // ... and an emissive map resolved and loaded
    u32 batches_emissive_unmapped{};      // ... and none did, so the preview draws no emission
    u32 batches_emissive_vertex_colour{}; // applyvtxcolor variants, times the mesh's COLOR0
    u32 batches_rim{};                    // layer0.rimlighting enabled and its map resolved and loaded
    u32 batches_rim1{};                   // layer1.rimlighting enabled, its map and blend mask resolved and loaded
    u32 batches_glow{};                   // drawn by the rim-only PS with at least one glow map loaded
    u32 batches_transparent{};            // EMaterialType the engine's IsTransparentMaterialType accepts
    u32 batches_backdrop{};               // drawn by a ported backdrop PS with its atlas loaded
    u32 batches_fx{};                     // drawn by a ported laser-filler PS with its emissive map loaded
    u32 batches_lit_backdrop{};           // drawn by lit_backdrop_ps with its three maps resolved
    u32 batches_program{};                // drawn by a backdrop program with every slot's map loaded
    u32 batches_shader_program{};         // drawn by a shader program (shader_programs.hpp), any class
    u32 batches_shader_program_unbound{}; // a shader program's PS, left to the generic shading: a slot's map did not load
    u32 batches_stock_transmittance{};    // generic shading with the stock PS's textured transmittance, maps loaded
    u32 batches_no_live_lights{};         // the stock PS takes no point or spot light (BatchPass::no_live_lights)
    u32 batches_no_baked_gi{};            // the stock PS reads no baked lighting (BatchPass::no_baked_gi)
    // Parallel to MeshScene::batches.
    std::vector<u32>       batch_texture;   // index into `textures`, or kNoTexture
    std::vector<ShadeMode> batch_mode;
    std::vector<BaseColourSource> batch_source;

    u32 batches{};
    u32 batches_textured{};
    u32 batches_flat{};
    u32 batches_missing{};
    u64 triangles_textured{};   // distinct geometry, so it can be read against MeshScene::triangles
    u64 triangles_flat{};
    u64 triangles_missing{};

    // ── The level-side link, counted at every place it can decline to answer ────────────────────
    // ★★ THE DENOMINATOR THE COVERAGE FIGURE ACTUALLY HAS. A CGMeshListResource batch carries no
    //    material name AT ALL -- that resource has no material table and `CGMesh::Initialize`
    //    indexes a caller-supplied array -- so it can never be textured by any of this and is not a
    //    shortfall of the level table. Counting it in the flat pile without saying so understates
    //    the static world's coverage by whatever fraction of a level is per-actor geometry.
    u32 batches_no_material{};
    u32 batches_linked{};              // resolved to a (shaderset, element) through the LEVEL table
    u32 batches_unlinked{};            // no level table, or the resolve declined -- see ShaderSetLink
    u32 batches_base_named{};          // BaseColourSource::ShaderSetNamed
    u32 batches_base_srgb_role{};      // BaseColourSource::ShaderSetSrgbRole
    u32 batches_base_material_only{};  // BaseColourSource::MaterialOnly
    // ★ THE TIE POPULATION, PUBLISHED BECAUSE IT IS THE ONE PLACE THIS BUILD CHOOSES. When two or
    //   more of an element's bound inputs are sRGB colour maps, only one can be the base colour in
    //   a preview with one opaque pass. The choice is made by the record's own (layer, slot) --
    //   the shader's declaration order -- and `MaterialSources::prefer_last_slot` renders the
    //   opposite choice so the pair can be looked at instead of argued about.
    u32 batches_srgb_tie{};
    // ★★ WHAT THE ROLE GUARD COSTS IN COVERAGE, EMITTED RATHER THAN QUOTED. An audit went looking
    //    for the figure "-21 across 9 levels" that a hand-off note carried and found it existed
    //    nowhere in this repository -- no commit message, no artifact, no output. This is that
    //    quantity produced by the code that makes the decision: batches with no named base colour
    //    and no NON-excluded sRGB candidate, which a role-BLIND format test would have coloured
    //    from a candidate the vocabulary knows is not a base colour. `InputNameCensus::batches_lost`
    //    says which NAMES, so "the loss is all rim maps" is a fact with a denominator.
    //    ★ It reconstructs a role-blind version of THIS picker, not a byte-exact replay of the
    //      revision before the guard -- so it answers "what does the guard cost" and not "what did
    //      commit X change". ★ Only counted when `MaterialSources::measure_role_refusals` asks.
    u32 batches_base_lost_to_role{};
    u32 batches_base_pick_moved_by_role{};
    // ★★ THE GAP THE SWITCH OPENS, NAMED INSTEAD OF NETTED OFF. A batch whose MATERIAL binds a
    //    base colour but whose ELEMENT declares no base-colour input and no bound sRGB one is a
    //    batch this build used to texture and no longer does -- and that is the engine's own
    //    behaviour, not a loss: `InitShaderInputs` walks the SHADERSET's inputs, so a material
    //    binding for an input the shaderset never declares is never consulted. The count and the
    //    triangles behind it are published so "coverage went down on this level" is a quantity
    //    with a reason rather than a mystery.
    u32 batches_element_declares_none{};
    u64 triangles_element_declares_none{};
    u32 inputs_examined{};
    u32 inputs_bound_default{};        // SShaderInputData.textureassetid, taken VERBATIM
    u32 inputs_bound_override{};       // replaced from the material's +336 map (bit 9 + engineresource 0)
    // ★ Inputs the fallback REFUSED because their name is recovered and names another role -- an
    //   emissive or an opacity map, both of which are stored sRGB. Published so the guard can be
    //   watched firing instead of assumed reachable: it fires on both stock levels.
    u32 inputs_excluded_by_role{};
    // ★★ THE RESIDUAL CLASS, COUNTED RATHER THAN ASSUMED AWAY. A bound input whose name hashes to
    //    nothing this project can spell. It is not an error -- 4 of the corpus's 55 bound input
    //    names are in this state -- but it is the population the format test has to judge on its
    //    own, so its size is a published number and the batches it wins raise a diagnostic.
    u32 inputs_unrecovered_name{};
    u32 batches_base_unrecovered_name{};
    // ★★ THE NAME'S LAYER INDEX AGAINST THE RECORD'S OWN `layer` FIELD, WHICH DOES NOT KNOW IT.
    //    `layer2_emissive_map` is a string this renderer constructed; `SShaderInputData+18` is a
    //    number the file carries, and their agreement is the evidence that the grammar is the
    //    engine's rather than a story about the corpus.
    //    ★ THEY DO NOT ALWAYS AGREE, AND THAT WAS MEASURED RATHER THAN ASSUMED. 308 of the 4,980
    //      `layerN_` records corpus-wide carry `layer == 0` under a name whose index is 1, 2 or 3
    //      -- `layer1_emissive_map` on 69, `layer1_specular_map` on 49, `layer2_emissive_map` on 27
    //      and nine more. What NEVER happens is a third value: no `layer1_*` name has ever been
    //      seen with `layer == 2`. So the law is "the field is the name's index or it is zero", the
    //      two cases are counted separately, and `conflicts` is the one that must stay empty.
    u32 inputs_layer_field_agrees{};
    u32 inputs_layer_field_zeroed{};
    u32 inputs_layer_field_conflicts{};
    // A bound input whose record `layer` is above the largest index the grammar constructs. Zero
    // on this corpus (the field is 0..3 over all 46,531 records); non-zero means the vocabulary
    // has stopped covering the data and says so instead of quietly classifying nothing.
    u32 inputs_layer_above_vocabulary{};
    u32 textures_probed{};             // decoded to learn its FORMAT; not necessarily uploaded
    // ★ Kept APART from `textures_probed` so the probe budget still measures the product path: the
    //   role-refusal measurement opens textures the guard exists to leave shut.
    u32 textures_probed_measuring{};
    // The resource states its colour space twice and they agree on 12,275/12,275. This counts the
    // probes where they did NOT, so the agreement stays a number rather than an inherited claim.
    u32 srgb_format_flag_disagrees{};
    // Input-name hash -> batches whose base colour it supplied, descending. Unrecovered names
    // appear as their hash and are never given a label.
    std::vector<std::pair<u64, u32>> base_colour_keys;
    // Every distinct input name this scene bound, with what the vocabulary made of it. Descending
    // by bound records, then by the key, so a scene built twice publishes one order.
    std::vector<InputNameCensus> input_name_census;

    u32 textures_requested{};
    u32 textures_loaded{};
    u32 textures_absent{};     // the provider had no such asset
    u32 textures_failed{};     // it had one and it did not decode
    u32 textures_refused{};    // it decoded into something this uploader will not guess about
    u32 textures_streamed{};   // at least one level fetched from a packfile
    u32 textures_partial{};    // res_mips < total_mips
    u32 textures_array{};      // loaded as a Texture2DArray
    u32 array_textures_at_2d_sites{};   // an array texture named where a Texture2D is sampled: unbound
    u32 levels_streamed{};
    // ★ THE STREAMED LEVELS WHOSE PACKFILE ID IS NEGATIVE AS A SIGNED int64. The array's "not
    //   streamed" sentinel is -1, so a `< 0` test looks right and silently refuses every asset id
    //   with the top bit set -- about half of them. This counter is the population that test would
    //   have thrown away, published so a passing load cannot be agreement with a coin.
    u32 levels_streamed_signed_negative{};
    u32 levels_resident{};
    u32 levels_streamable{};   // recorded for the renderer's streamer rather than fetched at load
    u32 packfiles_missing{};
    u32 packfiles_wrong_size{};
    // ★★ THE MIP-ORDER CONTROL, RE-EXECUTED ON EVERY TEXTURE THIS LEVEL LOADS.
    //    The resource's mip arrays are indexed from the SMALLEST mip: D3D level `l` sits at index
    //    `total_mips - 1 - l`, so the payload's image `j` is D3D level `total_mips - res_mips + j`.
    //    Read the other way round and the 1x1 tail lands in mip 0, the full surface in the smallest
    //    level, and every textured surface is a smear -- with no error and a byte-exact round-trip.
    //    So each image's stated size is checked against BOTH readings and both are counted: the
    //    forward one must hold on every image and the reversed one must not, or the number below is
    //    agreement with a coin rather than with the format.
    u32 mip_images_forward_ok{};
    u32 mip_images_reversed_ok{};
    u32 mip_images_checked{};
    u64 texel_bytes{};         // what the GPU will hold
    u64 texel_bytes_resident{};// what the resident payloads alone would have been
    double build_ms{};

    std::vector<Diagnostic> diagnostics;
    // A packfile reader of the textures' provider, made at build so that a copy of this scene never
    // reaches back into a provider that is gone. Only `packfile_reader()` is called on it, which
    // makes the streamer a reader of its own.
    std::shared_ptr<const TextureProvider> packfile_source;

    static constexpr u32 kNoTexture = 0xFFFFFFFFu;

    // The textures of a batch a canvas receiver can replace, as the preview binds them: base colour, emissive,
    // then every pass map. The game swaps the overridden texture wherever the receiver's material holds it.
    using CanvasSlots = std::array<u32, 2 + kPassMapCount>;
    CanvasSlots canvas_slots(std::size_t batch) const noexcept {
        CanvasSlots slots;
        slots.fill(kNoTexture);
        if (batch < batch_texture.size()) slots[0] = batch_texture[batch];
        if (batch < batch_emissive_texture.size()) slots[1] = batch_emissive_texture[batch];
        if (batch < batch_pass.size()) std::copy(batch_pass[batch].maps.begin(), batch_pass[batch].maps.end(), slots.begin() + 2);
        return slots;
    }
    // (texture asset, batch), sorted: a texture the batch's material binds in an input none of its canvas_slots
    // samples (arena's panel material F258D31C3D38FB9B holds its screen in layer2_emissive_map). The game's
    // TextureOverride still swaps it there, so a canvas receiver can find its surface by it.
    std::vector<std::pair<u64, u32>> unsampled_textures;
};

struct MaterialSources {
    MaterialCatalogue* materials{};
    TextureProvider*   textures{};
    // ★ THE LEVEL'S OWN SHADERSET TABLE. Null keeps the material-only path, which is what this
    //   renderer did before and is now the CONTROL rather than the product path.
    ShaderSetLink*     link{};
    // The tie-break above, inverted. Exists so the alternative is a committed capture rather than
    // a paragraph; nothing in the product sets it.
    bool prefer_last_slot{false};
    // ★ THE STREAMED-MIP DECISION, MADE EXPLICITLY AND MEASURED BOTH WAYS.
    //   `res_mips < total_mips` on 8,416 of the 12,275 shipped textures and on 300 of the 351 the
    //   static world's base-colour bindings name: the resource's own payload is the SMALLEST few
    //   mips and the rest live in RawTexturePackfileWin10 assets. With this false the viewport
    //   samples the resident mips only, which is a 128x128 base colour where the artist authored
    //   2048x2048 -- true, cheap, and visibly not what the game shows. With it true the streamed
    //   levels are recorded per texture (`TextureUpload::streamable`) and the renderer streams
    //   them in by the engine's residency rule (texture_residency.hpp); `full_chain` uploads them
    //   all at load instead.
    bool stream_mips{true};
    // ★ Measure what the role guard REFUSES. Off in the product because learning it costs a format
    //   probe on every excluded candidate -- precisely the work the guard was added to avoid. The
    //   harness turns it on so the coverage delta is an emitted number instead of a quoted one.
    // ★★ LAST ON PURPOSE. Eight callers initialise this aggregate POSITIONALLY, so a field
    //    inserted in the middle silently reassigns `stream_mips` from every one of them.
    bool measure_role_refusals{false};
    // With `stream_mips`: upload every level at load, as before streaming followed the engine's
    // residency rule. Off in the product; the budget check's must-fail turns it on.
    bool full_chain{false};
};

// Resolves every batch of `mesh` to a base-colour texture. `mesh.batches[i]` is described by
// `batch_texture[i]` / `batch_mode[i]`, so the renderer indexes by batch and never searches.
MaterialScene build_material_scene(const MeshScene&, const MaterialSources&);
// For a renderer that already holds `held`: a texture among them comes back as its asset and slices, without texels,
// and its files aren't read.
MaterialScene build_material_scene(const MeshScene&, const MaterialSources&, std::span<const TextureUpload> held);

// Point and spot lights reach a stock PS only through its k_clustered_lights buffer: across all 460 ported
// stock PS, the port has a punctual-light loop exactly when the element binds that input
// Directional lights come through other inputs and are not judged here.
bool element_takes_live_lights(const ShaderSetElement&) noexcept;

// The placements (GpuInstance::pad, sorted, unique) with a batch the game lights with no point or spot
// light, whose world box meets the sphere. A batch without a model-space box counts by its origin.
std::vector<u32> placements_without_live_lights(const MeshScene&, const MaterialScene&, Vec3 centre, f32 radius);

// Loads each asset as build_material_scene loads a map, appending to `out.textures`: per asset its index
// there, or kNoTexture when it is absent, does not decode or is refused (out's counters say which).
// `array_sites`: the textures are sampled as Texture2DArray, so an array texture binds rather than being unbound.
std::vector<u32> load_textures(std::span<const u64> assets, const MaterialSources&, MaterialScene& out,
                               bool array_sites = false);

// Per incoming upload, the slot of `held` it replaces in place (PreviewRenderer::replace_textures): the one loaded
// from the same asset with the same slice count, neither streamed. kNoTexture when there is none, or when that slot
// already holds the incoming format and size (it was loaded from the same bytes).
std::vector<u32> texture_swap_slots(std::span<const TextureUpload> held, std::span<const TextureUpload> incoming);

// The dwords 0..last of a program's @params (a BackdropProgram's or a ShaderProgram's): its matparamcb as read.
template <class Program>
u32 program_param_dwords(const Program& program) {
    u32 dwords = 0;
    for (u32 k = 0; k < program.param_count; ++k) dwords = std::max<u32>(dwords, program.params[k].dword + 1u);
    return dwords;
}

// A pass's matparamcb dwords in the preview's pass buffer, after the rows: the row carries first and count.
struct ProgramParamRange {
    u32 first{};
    u32 count{};
};
ProgramParamRange append_program_params(const std::vector<f32>& params, std::vector<f32>& pool);
// scene.hlsl's bp_matparam over the packed pool: a dword past the pass's count reads 0.
f32 read_program_param(const std::vector<f32>& pool, ProgramParamRange range, u32 byte_offset);

}  // namespace echo::render
