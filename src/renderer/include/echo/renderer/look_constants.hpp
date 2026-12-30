// NOTICE: parts of this file are adapted from, or describe, Echo VR's shaders, solely for interoperability (an
// accurate material preview). They are not original EchoConstruct work and this file is excluded from
// EchoConstruct's MIT licence. All rights belong to their respective owners (Echo VR's developer and publisher); no
// ownership is claimed, EchoConstruct is not affiliated with or endorsed by them, and the adapted parts will be
// removed on a rights holder's request. See NOTICE and LICENSE.
#pragma once

// The per-level LOOK CONSTANTS: `CGFullScreenEffectSettings`, the 1,416-byte payload of
// `CGFSEffectsResourceWin10\<level>.bin`. CPU-side, no graphics API, no path, no level name.
//
// ★★★ THIS FILE LOADS DERIVED DATA. IT DOES NOT SHADE, AND NOTHING HERE MAY GROW A COMBINE.
//     our notes is the whole basis for this module, and its headline
//     is that lighting cannot yet be reimplemented faithfully -- no shader arithmetic has been read
//     by that workflow, so how albedo, lightmap, ao, probe, irradiance, clustered light, decal,
//     emissive and fog are multiplied and added is unknown. The seven EMPTY rows in
//     `frame_graph.hpp` stay empty. What follows is the level's own authored data, decoded at
//     offsets read out of engine code, and NOTHING is authored here.
//
// ★★★ THE VALUES ARE NOW APPLIED TO THE PREVIEW. THIS COMMENT USED TO SAY THE OPPOSITE, AND IT WAS
//     RIGHT WHEN IT DID -- the paragraph below is kept, corrected rather than deleted, because the
//     reasons it gave are the reasons the chain had to be completed before any of it could run.
//
//     What changed: an independent audit read the whole chain out of the shipped
//     `fs_tonemapping_e056_PS` and settled the two questions this note left open. The tone curve
//     really is divided by `k_hable_denominator` (read, not inferred), and the exposure question is
//     answered by APPLYING IT IN THE SHADER and asserting the CPU-side fold did not run -- which is
//     exactly the "exactly one side" discipline the paragraph below demanded. `resolve.hlsl` now
//     runs exp2 -> Hable/F(W) -> saturation -> screen tint -> the three sqrt-space zones ->
//     preserve-luminance, and `resolve_look` below is where the parameters and the two REFUSALS
//     live.
//     ★ SCOPE, because an unqualified "exact" was the audit's own F4 finding: that chain is the
//       complete stage set of the VR-enabled, distortion-free Hable permutation, which 30 of the 32
//       shipped levels select in VR. A non-VR permutation also applies a vignette; two levels also
//       composite the outline; 192 of 288 shaders also apply film grain; and bloom (`k_bloom_magnitude`
//       non-zero on 25 of 32) runs only behind the preview's bloom option (bloom.hlsl).
//     ★ The seven EMPTY frame-graph rows are still empty. This is the tonemap resolve, not the
//       world shading, and nothing here has learned how albedo, lightmap, ao or probe combine.
//
// ★★ THE ORIGINAL NOTE, KEPT FOR ITS REASONING:
//    `exposure_scale()` and the Hable arithmetic below are DERIVED and CORRECT, and the renderer
//    still does not multiply a pixel by either of them. Exposure without the tone curve that
//    follows it is half a chain: `exp2(2.5)` is 5.66x, and with `Tonemap`/`Grade` empty there is
//    nothing to bring it back. Two further reasons, both recorded and both unresolved:
//      * ★★ THE FOLD IS REAL AND IT IS A CPU-SIDE ALTERNATIVE, NOT A REFUTED HYPOTHESIS.
//        `SetFromFSEffectSettings` really does multiply `k_screen_tint` (CB+240..248) [WIN] by
//        `exp2(exposure)`, gated on `CGRenderConfig::LowSpecMode`, with a
//        further Quest-only x1.207. The shader side is the OTHER route, and the two are
//        ALTERNATIVES: 48 of the 288 shipped shader permutations read no `k_exposure` at all.
//        ★ THE PINNED CAPTURE IS ONE SAMPLE OF THAT BRANCH. CB+240 reading (1.0, 0.80784,
//          0.91673) rather than (5.657, 4.570, 5.186) proves the fold did not occur IN THAT
//          FRAME, taken with LowSpecMode in one unknown state. It does not prove it never occurs,
//          and the earlier wording here claimed more than one frame can carry.
//        ★★ SO EXPOSURE MUST BE APPLIED ON EXACTLY ONE SIDE, and whichever side is chosen the
//           other must be ASSERTED not to have run. Applying both is the 5.66x, and it is the
//           highest-consequence arithmetic hazard in this preview.
//      * Auto-exposure machinery exists (`k_exposure_buffer`, `k_luminance_reduction_target0..3`)
//        with no traced path to the tonemap draw. Reimplementing exposure is a NAMED prior failure
//        of the old editor.
//    So: decode it, publish it, let the editor show it. Applying it is a separate, later decision
//    that needs the shader, not this header.
//    ★ THAT DECISION HAS NOW BEEN TAKEN, on the evidence named at the top of this note: the shader
//      was read, exposure goes on the SHADER side, and the fold is asserted not to have run.
//      `lighting_tests` §11 measures that assertion over all 32 levels, with 14 of them carrying a
//      non-zero exposure so the comparison is not 1.0 == 1.0 on every row.
//
// ★ WHERE THE BYTES COME FROM IS THE CALLER'S PROBLEM. The file is keyed by the LEVEL, which this
//   module must not know the name of (`no-identity-literals` scans `renderer`), so the provider
//   fetches it and the renderer never spells a level.
//
// ★★ EVERY VA IN THIS FILE IS AN ARM64 ADDRESS, AND OFFSETS DO NOT PORT.
//    `libr15.so` is `lib/arm64-v8a/libr15.so` -- the QUEST build. Its structure and its semantics
//    are what this project reads from it, and those port to Windows. Its constant-buffer OFFSETS
//    DO NOT: field order, padding, alignment and vtable shape may all differ in a Windows x64
//    build. This file carried ARM64 outline destinations (+2048..) that NO Windows shader reads --
//    0 of 1,758 shipped containers read +2048, 144 read +4160 -- and nothing caught it, because
//    they sat among the offsets nothing asserts.
//    ★ SO EVERY CB OFFSET BELOW CARRIES ITS PROVENANCE, and an offset with no build named
//      beside it is an unexploded version of that bug:
//        [WIN]    reproduced against the pinned Windows D3D12 capture, or read from the WINDOWS
//                 shaders' own reflected names. Trustworthy on the target.
//        [QUEST]  read out of the ARM64 binary and NOT confirmed on Windows. Correct about WHAT
//                 the engine does; unproven about WHERE. Never use as a live destination.
//        [CORPUS] measured over the 32 shipped assets, which are Win10 files, so it is a fact
//                 about the FILE and is build-independent.
//    ★★ AND A [QUEST] OFFSET IS TRANSLATABLE, NOT USELESS. The two builds differ by ONE
//       constant: `k_irradiance_dir_lights` is [64] on Windows and [20] on Quest, 44 x 48 B =
//       2,112 bytes, and the array starts at +928 on both.
//         a field ABOVE the array (Quest offset > 1887):  [WIN] = [ARM] + 2112
//         a field BELOW the array (offset < 928)       :  [WIN] = [ARM], no displacement
//       Measured by the tonemap packet across all 14 outline fields, 0 of 14 exceptions, and
//       corroborated by a Windows-side reader count: 144 shaders read +4160, 0 read +2048.
//       It also explains why the grading map at +544..+708 needed no translation -- it sits
//       below the array. ★ THE ARRAY IS THE BOUNDARY, so state which side a field is on
//       BEFORE translating; the rule is not unconditional.
//    ★ ASSET offsets are [CORPUS]: the asset is a Win10 file and its layout is the file's,
//      not the engine's. 55 of the 59 this project decodes are independently corroborated by the
//      ARM64 field table at the same offsets with the same types, which is evidence the two
//      layouts coincide for those fields -- evidence over 55 fields, not proof over all of them.
//
// ★ FIELD OFFSETS. Every one below is quoted from LIGHTING_DERIVATION.md, which reads them out of
//   `CAmbientParams::Apply`, `CFogParams::Apply`,
//   `CToneMappingParams::Apply`, `CncaGameSpace::SetFullScreenExposure`
//   and `SGPerFrameUniforms::SetFromFSEffectSettings`. All 32 stock assets are
//   exactly 1,416 bytes (32/32, 0 exceptions).

#include <array>
#include <optional>
#include <string>
#include <span>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::render {

// ── ★★ S4: THREE SEPARATE sRGB RULES, MADE UNMERGEABLE BY THE TYPE SYSTEM ───────────────────────
//
// Merging any two of these is the "too dark" defect this project has already shipped twice, so they
// are not three comments -- they are two incompatible types and a third rule that lives elsewhere.
//
//   (a) The OUTLINE-CHANNEL colours ARE sRGB-encoded. `SetFromFSEffectSettings` runs the piecewise
//       EOTF on them longhand. They are the ONLY thing in this file that is `SrgbEncodedRgb`.
//       ★★ THEY WERE CALLED "GRADE ZONES" HERE, AND THAT WAS WRONG. Recorded rather than quietly
//          renamed, because the old name is in this file's history and in the commit that added
//          it. A SECOND, INDEPENDENT read of the same function named them: the block is gated on
//          `CGRenderConfig::EnableOutlineRendering`, `.rdata` names four RGBA OUTLINE CHANNELS
//          plus thickness / fade / shadow fields, and the code immediately after builds four fade
//          ranges, a shadow angle and a distance. Red / green / blue / white at alpha 1.0 are four
//          outline CHANNEL IDS -- which is exactly WHY no stock level can exercise the sRGB decode
//          rule: they are identifiers, not authored colours.
//          ★ The offsets, the stride and the arithmetic were RIGHT and are unchanged. Only the
//            name was wrong -- and a wrong name in this project's knowledge base is the failure
//            that sank the prior attempt, so it does not get to survive.
//          ★ Rule (a) therefore applies to OUTLINE CHANNEL colours, NOT to colour-grade
//            parameters. The colour-grade parameters are a different block at different offsets
//            (asset +444/+460/+476/+492 -> CB +656/+672/+688/+592) and nothing decodes them here.
//       ★★ AND THE RULE IS GATED. The whole outline-channel block sits behind a global the packet did
//          not name; the condition, the flag's identity and what is still unknown about it are at
//          `outline_channels` below. Rule (a) is "decode these WHEN the engine decodes them at all",
//          never "always applies", and a shader author reading only this list would get that wrong.
//   (b) The ambient / specular / irradiance TINTS and ALL FOG COLOURS are copied with NO decode and
//       are only multiplied by their own intensity scalar. There is no `pow()` anywhere on that
//       path in the engine. They are `LinearRgb`, and `LinearRgb` has no `decode()` to call.
//   (c) MATERIAL properties with `colorspace == 1` are ALREADY LINEAR. That rule is not in this
//       file at all: it belongs to `material_scene.hpp`, which already states and asserts it. It is
//       named here only so a reader counting the rules finds three.

struct LinearRgb {
    f32 r{}, g{}, b{};
    constexpr LinearRgb scaled(f32 by) const noexcept { return {r * by, g * by, b * by}; }
};

// The exact piecewise sRGB EOTF the engine writes out longhand, constants included:
//   x <= 0.04045 ? x * 0.077399 : pow(x * 0.94787 + 0.052133, 2.4)
// Not a 2.2 gamma approximation.
f32 srgb_eotf(f32 encoded) noexcept;

// The one type a decode may be applied to, and the only route out of it.
struct SrgbEncodedRgb {
    f32 r{}, g{}, b{};
    LinearRgb decode() const noexcept { return {srgb_eotf(r), srgb_eotf(g), srgb_eotf(b)}; }
};

// ── The tone operator ────────────────────────────────────────────────────────────────────────────
//
// ★ THE NUMBERING IS INFERRED, NOT READ. Five names are verified from the reflection blob
//   (Hable_Custom, Hable_LowContrast, Hable_HiContrast, Duiker, Hejl2015); the 1..5 assignment is
//   inferred from `CToneMappingParams::UpdateHableParams` handling only 2 and
//   3. The stock corpus contains ONLY types 1 and 2, so nothing in it can settle the rest.
//   `SetFromFSEffectSettings` also branches on `type != 7`: CB+108 [WIN] is `k_aces_scale`, 1.46 when
//   the type IS 7 and 1.0 otherwise, so slot 7 selects ACES. Types 1, 2 and 3 all reach the same
//   Hable block -- consistent with the overwrite rule below rather than contradicting it, because
//   `UpdateHableParams` switches the DATA in A,B,C,D,W and not the operator.
enum class ToneOperator : u32 {
    Unregistered    = 0,
    HableCustom     = 1,   // uses the asset's stored A,B,C,D,W
    HableLowContrast = 2,  // ★ the engine OVERWRITES the stored curve with a preset
    HableHiContrast = 3,   // ★ likewise
    Duiker          = 4,   // unimplemented -- REFUSED, never approximated
    Hejl2015        = 5,   // unimplemented -- REFUSED, never approximated
};

// ★★ S2. THE SELECTION RULE, AND GETTING IT BACKWARDS IS SILENT.
//    For type 2 and type 3 the engine WRITES OVER the asset's A,B,C,D,W with a preset and ignores
//    what the asset stored. Only type 1 uses the stored curve. Reading the stored values for a
//    type-2 level uses numbers the engine discards.
//
//    ★ THE STOCK CORPUS CANNOT FIRE THIS FALSIFIER. All 12 type-2 assets already carry exactly the
//      preset values (12.0, 10.0, 0.148, 6.35, 3.0) -- 0/12 exceptions -- so both readings agree on
//      every shipped level. The bug only surfaces on an AUTHORED level, which is the case that
//      matters here. `from_preset` is published so a caller can see which branch it got.
struct ToneCurve {
    ToneOperator op{};
    f32  A{}, B{}, C{}, D{}, W{};
    bool from_preset{};   // true when the engine preset replaced the asset's stored curve
};

// The two engine presets. [CToneMappingParams::UpdateHableParams]
inline constexpr f32 kPresetA = 12.0f;
inline constexpr f32 kPresetB = 10.0f;
inline constexpr f32 kPresetD = 6.35f;
inline constexpr f32 kPresetW = 3.0f;
inline constexpr f32 kPresetLowContrastC = 0.148f;
inline constexpr f32 kPresetHiContrastC  = 0.114f;

// ★ ENGINE CONSTANTS, NOT STOCK HABLE. E is 0.01 here and 0.02 in Hable's published curve; using
//   0.02 is a subtle toe error in every pixel of every level that no masked metric would catch.
//   Recorded twice over: as the white-point line in `SetFromFSEffectSettings`, and as
//   the shader's own DXIL literals (`render_d3d12/post_params.py`).
inline constexpr f32 kHableE = 0.01f;
inline constexpr f32 kHableF = 0.30f;

// F(x) = ((x*(A*x + C*B) + D*E) / (x*(A*x + B) + D*F)) - E/F, exactly as the engine computes it.
f32 hable_map(f32 x, const ToneCurve&) noexcept;

// F(W) -- what the engine precomputes into the per-frame CB at offset 104 and names
// `k_hable_denominator`. 0.83588 on the arena, which is what the live capture recorded.
//
// ★ THERE IS DELIBERATELY NO `tonemap(x)` HERE. That the shader DIVIDES by F(W) is INFERRED from
//   the reflected name plus convention, never read from bytecode. Providing the divide would ship
//   an inference as an operator.
f32 hable_white_point(const ToneCurve&) noexcept;

// ── The decoded settings ─────────────────────────────────────────────────────────────────────────

struct AmbientBlock {                 // bytes 0..107
    LinearRgb tint;                   // +0    ★ NO sRGB decode (rule b)
    f32       intensity{};            // +12
    LinearRgb specular_tint;          // +16   ★ NO sRGB decode (rule b)
    f32       specular_intensity{};   // +28
    LinearRgb irradiance_tint;        // +32   ★ NO sRGB decode (rule b)
    f32       irradiance_intensity{}; // +44
    // ★ THESE FOUR HAVE VALUES BUT NO MEANING. Measured per level (0.35-1.0 / 0.0-0.5 / 0.22-0.8),
    //   but what they DO -- how a cutoff or a sharpness selects a probe mip -- was not derived.
    //   Carried so the editor can show and round-trip them; using one to shape a specular response
    //   would be a confidently wrong constant that is self-consistent enough to survive review.
    f32 sg_rough_cutoff{};            // +48
    f32 cubemap_offset{};             // +52
    f32 sg_sharpness{};               // +56
    f32 sg_ambient_spec{};            // +60
    f32 ggx_irradiance{};             // +64
    f32 cloth_irradiance{};           // +68
    f32 skin_irradiance{};            // +72
    f32 hair_irradiance{};            // +76

    // What the engine actually hands the shader: the tint times its own intensity, no decode.
    // [CB[16..27] = tint.rgb * intensity]
    LinearRgb world_ambient() const noexcept { return tint.scaled(intensity); }
    LinearRgb world_ambient_specular() const noexcept { return specular_tint.scaled(specular_intensity); }
    LinearRgb world_ambient_irradiance() const noexcept { return irradiance_tint.scaled(irradiance_intensity); }
};

struct FogBlock {                     // bytes 208..311
    LinearRgb color;                  // +208  ★ NO sRGB decode (rule b)
    f32       color_alpha{};          // +220
    f32       intensity{};            // +224
    f32       start_depth{};          // +228  ★ passed to the shader VERBATIM
    f32       end_depth{};            // +232  ★ likewise -- there is no 1/(end-start) precompute,
    f32       start_height{};         // +236     so all falloff shaping lives inside the shader
    f32       end_height{};           // +240
    LinearRgb start_color;            // +244
    f32       start_color_alpha{};    // +256
    f32       start_intensity{};      // +260
    LinearRgb end_color;              // +264
    f32       end_color_alpha{};      // +276
    f32       end_intensity{};        // +280
    f32       blur_amount{};          // +284
    f32       density{};              // +288  ★ the engine multiplies this by 0.02 (see below)
    // ★ +292. It reads 0xFFFFFFFF on the arena -- an all-ones mask, consistent with the 14 dirty
    //   bits `CFogParams::Apply` uses, and NOT obviously an enable bit. Treating bit 0 as "fog on"
    //   could enable or disable fog on every level at once. Carried raw, interpreted nowhere.
    u32 flags{};                      // +292
    u64 ramp_asset{};                 // +296  0xFFFF..FF on 32/32 -- no stock level ships a ramp
    u64 height_ramp_asset{};          // +304  0xFFFF..FF on 32/32

    // The engine pre-multiplies before the shader sees any of these.
    // [CB[176..188] = fog.color.rgb * fog.intensity]
    LinearRgb shader_color() const noexcept { return color.scaled(intensity); }
    LinearRgb shader_start_color() const noexcept { return start_color.scaled(start_intensity); }
    LinearRgb shader_end_color() const noexcept { return end_color.scaled(end_intensity); }
    // ★ CB+172 [WIN] = `k_fog_density` = settings[+288] * 0.02. Nobody would guess a 0.02; without it
    //   fog density is 50x. It is one of THREE unnamed pre-multiplies in this function, and the
    //   other two belong to fields nothing here decodes yet, recorded so the next packet finds
    //   them rather than re-deriving them:
    //     +160 * 0.5   -> CB+140 [WIN]        `k_auto_exposure_key_value` -- below the light
    //                    array, so no displacement applies, and the pinned Windows capture
    //                    reproduces it: 0.10000 against 0.10000, a discriminating value.
    //     +540/+544/+548 * 0.01 -> CB+640/+644/+648 `k_color_offset` (THREE floats, not two).
    //                    [WIN BY POSITION: below the light array, so no displacement. The pinned
    //                    capture AGREES -- 0.0 against 0.0 on all three -- but the captured level
    //                    is zero there, so that is agreement and not evidence.]
    f32 shader_density() const noexcept { return density * 0.02f; }
};

// perframecb rows 11-14 as SGPerFrameUniforms::SetFromFSEffectSettings packs them : k_fog_color @176,
// k_fog_depth @192, k_fog_low_color @208 (the START colour), k_fog_hi_color @224 (the END colour). Each rgb is
// pre-multiplied by its intensity; no alpha is.
struct FogRows {
    f32 color[4]{};
    f32 depth[4]{};
    f32 low[4]{};
    f32 hi[4]{};
};

inline FogRows shader_fog_rows(const FogBlock& fog) noexcept {
    const LinearRgb c = fog.shader_color(), lo = fog.shader_start_color(), hi = fog.shader_end_color();
    return {{c.r, c.g, c.b, fog.color_alpha},
            {fog.start_depth, fog.end_depth, fog.start_height, fog.end_height},
            {lo.r, lo.g, lo.b, fog.start_color_alpha},
            {hi.r, hi.g, hi.b, fog.end_color_alpha}};
}

// The forward PSs' fog tail (bpl_perframe_fog) with the engine's default ramp, which is the identity on every stock
// level [CGFog::CreateRampTextures]: `c` lerps towards fog colour x the height colour by
// distance x colour alpha x height alpha. `dist` is the radial eye distance, `world_y` world-space height.
inline LinearRgb apply_fog(const FogRows& rows, LinearRgb c, f32 dist, f32 world_y) noexcept {
    const auto ramp = [](f32 x, f32 from, f32 to) {
        const f32 t = to == from ? (x >= to ? 1.f : 0.f) : (x - from) / (to - from);
        return t < 0.f ? 0.f : t > 1.f ? 1.f : t;
    };
    const f32 td = ramp(dist, rows.depth[0], rows.depth[1]);
    const f32 th = ramp(world_y, rows.depth[2], rows.depth[3]);
    f32 fc[4];
    for (int k = 0; k < 4; ++k) fc[k] = rows.low[k] + th * (rows.hi[k] - rows.low[k]);
    const f32 fw = td * rows.color[3] * fc[3];
    return {c.r + fw * (fc[0] * rows.color[0] - c.r), c.g + fw * (fc[1] * rows.color[1] - c.g), c.b + fw * (fc[2] * rows.color[2] - c.b)};
}

inline constexpr u32 kOutlineChannelCount = 4;

struct LookConstants {
    AmbientBlock ambient;
    FogBlock     fog;

    u32 tone_type{};                  // +128 -- raw; resolve_tone_curve() applies the S2 rule
    f32 stored_A{}, stored_B{}, stored_C{}, stored_D{}, stored_W{};   // +132 +136 +140 +144 +148

    // ★ +152 IS A GATE NOBODY HAS EXPLAINED. `SetFromFSEffectSettings` writes CB+136 [WIN] = 1.0 when
    //   bit 0 is set and 0.0 otherwise. It reads 8188 (0x1FFC) on 32/32 stock levels, bit 0 CLEAR,
    //   so CB+136 is 0.0 everywhere and the corpus cannot say what the other branch does.
    u32 exposure_gate{};              // +152
    f32 exposure{};                   // +156  ★ base-2; see exposure_scale()
    f32 exposure_offset{};            // +180

    // ★ A THIRD GLOBAL GATE, and it takes the MAGNITUDE alone. `SetFromFSEffectSettings` writes
    //   CB+156 [WIN] = settings[+188] and then FORCES IT TO ZERO when a global is clear,
    //   so a consumer that applies this unconditionally applies a value the engine may have
    //   discarded. Unlike the other two globals this one the
    //   capture CAN speak to: CB+156 reads 0.76 against 0.76 in the asset, so it was SET in that
    //   frame. `bloom_exposure` and `bloom_spread` are copied either way.
    f32 bloom_magnitude{};            // +188  ★ forced to 0 by a global -- see above
    f32 bloom_exposure{};             // +192
    f32 bloom_spread{};               // +200  the Gaussian sigma; no shader reads CB+168
    u32 bloom_flags{};                // +184  bit 0 bloom.hiquality: the Gaussian chain (set wherever magnitude > 0)
    u32 bloom_blur_iterations{};      // +196  (H, V) blur pairs, read by RenderBloom

    // ★ RAW IN THE PINNED FRAME, AND THAT IS ALL ONE FRAME CAN SAY. The engine folds
    //   exp2(exposure) into this slot behind `CGRenderConfig::LowSpecMode`. The
    //   capture discriminates the two readings -- a folded slot would read (5.657, 4.570, 5.186)
    //   and it reads (1.0, 0.80784, 0.91673) -- so the fold did not occur IN THAT FRAME. It is a
    //   single sample of a gated branch, not a proof that the fold never happens. Applying both
    //   this and exposure_scale() is 5.66x on the arena; apply exposure on ONE side and assert
    //   the other did not run.
    // ★ AND THE INTENSITY IS A MULTIPLY, not a companion field. CB+240..248 is tint * intensity,
    //   the same shape as the ambient and fog pairs -- so use shader_screen_tint(), not the raw
    //   member. It is 1.0 on 32/32 stock levels, so no shipped level can tell the multiply from a
    //   raw copy and an AUTHORED one can.
    // ★★ +436 IS A FLAG WORD, AND BIT 1 SELECTS THE NEW COLOUR GRADE. Decoded and published here
    //    because a per-level field the editor cannot see is a per-level field the editor will
    //    silently drop, and "editable but discarded at export" is the worst outcome this project
    //    recognises.
    //      bit 0  `k_color_preserve_luminance`. The engine writes `settings[+436] & 1` into CB+588 [WIN offset, value unverifiable: see below]
    //             as an INTEGER. MEASURED: set on 3 of 32 stock levels (the arena is one).
    //             ★ THE PINNED CAPTURE CANNOT CHECK IT. CB+588 holds an int, and a float-valued
    //               capture renders int 1 as 1.4e-45, which prints as 0.0 -- identical to int 0.
    //               So a cross-check there would AGREE under both readings. Corpus law only.
    //      bit 1  `screentint.enablecolorgrading`, which selects the NEW grade path. Identified by
    //             another packet's falsifiable prediction rather than by a read of mine: shader
    //             flag 0x4000 partitions the 288 permutations exactly as "reads k_color_midtones"
    //             does, 144 vs 144, set equality true, both differences zero. [VERIFIED THERE]
    //             MEASURED HERE: CLEAR on 32/32 stock levels, so the new grade is dead in shipped
    //             content.
    //    ★ DECODED AND EXPOSED, NOT RENDERED. The new grade's arithmetic stays unimplemented:
    //      no shipped level exercises it, so there is no ground truth to check a look against and
    //      drawing one would be inventing it. Decode is not render, and splitting them is the
    //      honest position.
    //    ★ ROUND-TRIP IS NOT YET POSSIBLE AND THAT IS ESCALATED, NOT PAPERED OVER: there is no
    //      encoder for `CGFullScreenEffectSettings` anywhere in this tree, so nothing can write
    //      this byte back. Exposing it as EDITABLE before an encoder exists would create exactly
    //      the "editable but discarded" outcome, so it is published read-only until then.
    u32 screen_tint_flags{};          // +436

    LinearRgb screen_tint;            // +364
    f32       screen_tint_intensity{};// +376
    f32       saturation{};           // +380
    f32       saturation_levels[3]{}; // +384 +388 +392

    // ── The OLD grade's three additive zones, decoded because the preview APPLIES them ──────────
    //
    // ★★ THESE RUN IN ALL 288 SHADERS AND THEY ARE NOT INERT. They were inside the 1,076 bytes
    //    nothing here read, and the chain cannot be reproduced without them:
    //      offsethigh non-zero on 20 of 32 stock levels, up to (0.5, 0.2, 0.2)
    //      offsetmid  non-zero on 18 of 32
    //      offsetlow  non-zero on  2 of 32
    //      offsetcenter non-zero on 32 of 32 (0.5 x12, 0.4 x8, 0.3 x4, 0.25 x4, 0.2 x2, 0.09 x2)
    //    Omitting them would mis-grade 20 of 32 levels, which is why they are decoded rather than
    //    left in the honest-gap column with the fields nothing reads.
    // ★ VERBATIM, NO DECODE, NO SCALE. `SetFromFSEffectSettings` copies all four straight through;
    //   the only non-identity transforms anywhere in the +544..+708 grading range are a reciprocal
    //   gamma on `screentint.gamma` and a x0.01 on `screentint.offset`, and neither is one of
    //   these. They are NOT sRGB-encoded either -- no grading parameter in that range carries a
    //   decode. So `LinearRgb`, and rule (b) applies: copied, never `pow`ed.
    // ★ THE WEIGHTS ARE COMPUTED IN GAMMA-2.0 (sqrt) LUMA, NOT sRGB -- see `frame_graph`'s
    //   tonemap note. The OFFSETS are added in the linear post-curve value.
    //   [SetFromFSEffectSettings, asset->cbuffer map; arithmetic read out of
    //    fs_tonemapping_e056_PS.ll:585-631]
    LinearRgb color_offset_low;       // +400  screentint.offsetlow  -> CB+544
    LinearRgb color_offset_mid;       // +412  screentint.offsetmid  -> CB+560
    LinearRgb color_offset_high;      // +424  screentint.offsethigh -> CB+576
    f32       color_offset_center{};  // +440  screentint.offsetcenter -> CB+556, the ONE split point

    // ★ (a) THE ONLY sRGB-ENCODED COLOURS IN THIS STRUCT. The stride is READ, not inferred:
    //   `SetFromFSEffectSettings` names the four zones at literal indices, and the last read lands
    //   exactly on +728, which is what closes the range the derivation quotes.
    //     zone 0  float +668 +672 +676, DWORD +680      zone 2  float +700 +704 +708, DWORD +712
    //     zone 1  float +684 +688 +692, DWORD +696      zone 3  float +716 +720 +724, DWORD +728
    //   -> stride 16, and the engine runs the piecewise EOTF on the three FLOATS and copies the
    //   fourth DWORD verbatim, which is why the alpha is a separate array here and not a component.
    //   (The earlier note calling this a units error was right: "+668..+728" is the span between
    //   the FIRST and LAST field offsets, not a block LENGTH, so 4x12 and 4x16 never had to divide
    //   it. See kOutlineChannelStride.)
    //   ★ THE CORPUS STILL CANNOT CONFIRM THE DECODE RULE: every component is exactly 0.0 or 1.0,
    //     and the EOTF is the identity at both, so decoding and not decoding are indistinguishable
    //     on all stock content -- (1,0,0,1) (0,1,0,1) (0,0,1,1) (1,1,1,1) on 32/32 levels, alpha
    //     1.0 on 128/128 slots. Published, not relied on.
    //
    // ★★ AND THE WHOLE BLOCK IS GATED -- THIS IS THE SECOND GLOBAL, AND IT GATES RULE (a).
    //    `SetFromFSEffectSettings` zeroes the block's CB slot, then returns when a global is clear.
    //    Clear that global and the four zones are never decoded and never reach the CB at all --
    //    the tail of the function, sRGB decode included, does not run.
    //    ★ THE FLAG IS THE OUTLINE-RENDERING CONFIG FLAG. `CGRenderConfig::EnableOutlineRendering`
    //      returns exactly that global, and its other readers are
    //      CGDrawDataSet::SetOutlineMode, Prepass/MainPassRenderPool(.., EMeshOutlineMode, ..),
    //      CGRenderTargetManager::Initialize and CGRenderPassMainAndroid::Render.
    //    ★ ITS STATE ON THE PC BUILD IS UNKNOWN, exactly as for `LowSpecMode`. libr15 is the
    //      Quest/ARM64 build (note the ...Android reader), and the one pinned PC capture ends at
    //      CB+800 while this block lands at CB+4160 [WIN], so the capture cannot answer it either.
    //    ★★ THE DESTINATIONS WERE WRONG HERE UNTIL A THIRD SOURCE SETTLED THEM. This file
    //       said CB+2048/+2064/+2080/+2096 -- ARM64 offsets, a uniform 2112 bytes low. The Windows
    //       shaders' own reflected names put `k_outline_channel0..3` at 4160 / 4176 / 4192 / 4208
    //       and the four alphas in a separate `k_outline_alphas` array at 4224 + 4z.
    //       ★★ AN EARLIER VERSION OF THIS COMMENT SAID THE ALPHAS "CHANGE SHAPE" BETWEEN THE
    //          BUILDS. THAT IS REFUTED. `k_outline_alphas` exists on Quest too, at [ARM] +2112,
    //          and is displaced by the same 2,112 bytes as everything else above the light array.
    //          Both builds carry the inline fourth float AND the separate array; I had described
    //          one of the two ARM64 writes as though it were the whole layout. All 14 outline
    //          fields exist on both builds with 0 exceptions to the displacement.
    //       Executed: 0 of 1,758 shipped containers read +2048;
    //       144 read +4160. [WIN, Windows shader reflection -- prefer this source wherever it
    //       exists, because it is native to the build this renderer targets.]
    //    ★ AND THERE IS A PER-LEVEL FIELD FOR THIS BLOCK THAT NOTHING HERE DECODES. Immediately
    //      after the gate the engine does CB+2032 [ARM] = CB+4144 [WIN, by the +2112 rule: it
    //      sits above the light array] = settings[+664] -- the DWORD before the
    //      zones, zeroed before the gate and set after it, so the shader receives an explicit
    //      per-level value for the outline block. MEASURED: +664 is 0 on 32/32 stock assets. What it
    //      MEANS is not read, so it is not decoded here rather than decoded under a guessed name.
    //    ==> on stock content the outline block is inert three ways over: a global gate of unknown
    //        state, a per-level field that is 0 on 32/32, and identity R/G/B/W zone values on
    //        32/32. A shader packet must not assume the outline channels do anything.
    SrgbEncodedRgb outline_channels[kOutlineChannelCount];
    f32            outline_channel_alpha[kOutlineChannelCount]{};

    // ★★ THIS PAIR HAD NO ORACLE OF ANY KIND, and a field that is loaded but never asserted is a
    //    field nobody notices going wrong: reading it at +1400 decoded to -1.29e28 on 32/32 levels
    //    and the suite still said OK. `capture_perframecb.json` carries 26 keys and none is
    //    vignette, which is why the summary could not catch it. The RAW capture can, and section 1
    //    now cross-checks all four slots against `tests/evidence/capture_cb_values.json`.
    // ★ AND THE WINDOWS SHADERS NAME THEM: CB+308 is `k_vignette_curve` and CB+312 is
    //   `k_vignette_exposure_offset`. There is no `k_vignette_amount` or `k_vignette_radius` in
    //   SGPerFrameConstants at all -- a search for those names returns "0 of N", which is a typo
    //   with a denominator rather than a negative result. Under the real names the pair has 160
    //   readers. [WIN]
    // ★ IT LANDS IN TWO PLACES. CB+308 = settings[+1408] and
    //   CB+312 = settings[+1412] unconditionally; CB+768/+772 then take the SAME pair unless bit 0
    //   of settings[+1240] is set, in which case they take the pair at settings[+1232]. That bit
    //   is CLEAR on 32/32 stock assets and +1232 reads (1.0, 0.0) there, so CB+768 reading 10.61
    //   on the captured level is a positive statement about both the branch and the source --
    //   1.0 is what the other branch would have written.
    // ★★ A PER-LEVEL FIELD WITH A BEHAVIOURAL EFFECT THAT NOTHING DECODED. It is 0.0 on 30
    //    of 32 stock levels and 0.025 on exactly two -- mpl_combat_gauss_section01a and
    //    mpl_combat_gauss_section01b -- and an audit reports, by execution, that those two levels
    //    use it to select a shader permutation that composites the outline.
    //    ★ NAMED FOR WHAT IT DOES, NOT FOR WHAT IT IS. "Selects a permutation" is the
    //      audit's executed finding; what the value MEANS is not read, here or there, so no
    //      plausible-sounding name is invented for it. [AUDIT-VERIFIED, not by this project]
    //    ★ WHY IT IS DECODED AT ALL: a per-level field that changes what the frame does,
    //      which the author cannot see and the export cannot carry, is exactly the defect this
    //      editor exists to prevent. Two levels of the shipped game set it; without this the
    //      editor would silently drop their intent. [CORPUS: 2 of 32]
    f32 permutation_select{};         // +1392, float per the engine field table

    f32 vignette_intensity{};         // +1408 -> CB+308 and CB+768
    f32 vignette_power{};             // +1412 -> CB+312 and CB+772

    // ★★ S3. exp2, NEVER natural exp. `CGRenderPassMain::Begin` pre-DIVIDES
    //    the main pass's clear colour by this same factor, which pins the direction unambiguously.
    //    Getting the base wrong turns 2.5 stops into 12.18x instead of 5.66x -- a 2.15x error.
    //
    //    ★ THE DERIVATION'S OWN ORACLE FOR THIS IS VACUOUS AND THE ADVERSARY'S IS NOT. "asset+156
    //      decodes to 2.5 and the capture says 2.5" proves only that a copy is a copy; it passes
    //      identically under both hypotheses. What settles it is the corpus: 18 of 32 stock levels
    //      store exactly 0.0 and 8 store -0.5, so a linear-multiplier reading renders 26 of 32
    //      levels black or negative. Under exp2, 0.0 is identity and -0.5 is a half-stop down.
    f32 exposure_scale() const noexcept;

    // What the engine actually hands the shader at CB+240..248. See the field note above.
    LinearRgb shader_screen_tint() const noexcept {
        return screen_tint.scaled(screen_tint_intensity);
    }

    // The two bits of +436, named rather than left to a caller to mask. See the field note.
    bool preserve_luminance() const noexcept { return (screen_tint_flags & 1u) != 0u; }
    bool color_grading_enabled() const noexcept { return (screen_tint_flags & 2u) != 0u; }

    // WRITABLE, which completes the ruling on +436: decoded, exposed, round-tripped. The other
    //   bits of that word are untouched, because nothing here knows what they mean and a setter
    //   that clears unknown bits is a setter that discards a level's data.
    void set_preserve_luminance(bool on) noexcept {
        screen_tint_flags = on ? (screen_tint_flags | 1u) : (screen_tint_flags & ~1u);
    }
    void set_color_grading_enabled(bool on) noexcept {
        screen_tint_flags = on ? (screen_tint_flags | 2u) : (screen_tint_flags & ~2u);
    }
};

// The stride of `LookConstants::outline_channels`, READ from the four literal offsets in
// `SetFromFSEffectSettings` rather than fitted to a range. See the field.
inline constexpr std::size_t kOutlineChannelStride = 16;

// Kept because it is a compile-time fact a caller may already assert on. It is now FALSE: the
// stride is read out of the very function the S4 rules are quoted from, and reporting it as
// inferred told the next engineer to re-derive something already settled.
inline constexpr bool kOutlineChannelStrideInferred = false;

// The struct is exactly this many bytes on disk. `CGFSEffectsResource::Attach`
// attaches exactly this; 32/32 stock assets are exactly this.
inline constexpr std::size_t kLookConstantsBytes = 1416;

// Refuses anything that is not exactly `kLookConstantsBytes`. A short blob is not a partial decode.
bool decode_look_constants(std::span<const u8> bytes, LookConstants& out, std::string& error);

// The settings the game draws with while no level's own are applied: fog off, tone curve type 2,
// exposure 0. The engine's default constructor, transcribed byte for byte.
std::array<u8, kLookConstantsBytes> engine_default_look_bytes();
LookConstants engine_default_look();

// ---- THE ENCODER, AND THE 1,076 BYTES IT MUST NOT TOUCH ---------------------------------------
//
// ★ A look you can see but not author is a viewer, not an editor, so this is the write half of the
// same map the decoder reads. It writes `c` over a COPY OF `original` and returns the result.
//
// ★ THE ORIGINAL IS REQUIRED, AND THAT IS THE WHOLE DESIGN. This module maps 340 of the
//    asset's 1,416 bytes -- the fields above, measured and proved row by row. The other 1,076 are
//    bytes nothing here has read, named or understood. They are PRESERVED BY NEVER BEING WRITTEN:
//    the buffer starts as a byte copy of the original and only the mapped offsets are overwritten.
//    That is a mechanism, not a policy -- there is no code path that can reach an unmapped byte.
//    Zero-filling them, or synthesising them from a default struct, would silently corrupt three
//    quarters of every level's look for fields this project cannot even name yet.
//    ★ The preservation is PROVED rather than asserted: the harness mutates all 1,076 unmapped
//      bytes to a distinctive pattern, decodes, re-encodes and requires every one of them back.
//      A round-trip that only ever saw stock content could pass by accident, because much of that
//      region reads as zero on stock levels.
//
// ★★ AN IDENTITY ROUND-TRIP IS NOT PROOF THAT THIS WRITES ANYTHING. `out = original` satisfies
//    decode-encode-compare on all 32 levels and ignores every edit. The falsifier is per FIELD:
//    perturb one field, re-encode, and require the new value back out at that field's offsets and
//    the original everywhere else. The harness does exactly that, per census row.
//
// Refuses an `original` that is not exactly `kLookConstantsBytes`, for the same reason the decoder
// does: a short blob is not a partial anything.
bool encode_look_constants(const LookConstants& c, std::span<const u8> original,
                           std::vector<u8>& out, std::string& error);

// ★★ S2 APPLIED. Types 2 and 3 return the PRESET with `from_preset = true`; type 1 returns the
//    stored curve. Duiker, Hejl2015, the unregistered slot 0 and any unknown value return EMPTY --
//    a REFUSAL. There is no approximation and no fallback curve, because a single curve is wrong
//    for 7 of the 8 distinct curves the 32 stock levels carry.
std::optional<ToneCurve> resolve_tone_curve(const LookConstants&) noexcept;

// ── The look as the TONEMAP PASS needs it ───────────────────────────────────────────────────────
//
// ★★ THIS IS WHERE THE REFUSALS LIVE, so no renderer can grade with a curve the asset did not
//    select. Two conditions turn `apply` off, and both leave the preview showing the untonemapped
//    image with a reason a human can read rather than a substituted curve:
//      * a tone operator this build does not evaluate (Duiker, Hejl2015, the unregistered slot 0,
//        anything unknown). A single fallback curve is wrong for 7 of the 8 distinct curves the 32
//        stock levels carry.
//      * `screentint.enablecolorgrading` — the NEW grade. Its arithmetic is deliberately
//        unimplemented: it is dead in stock content (CLEAR on 32/32) so there is no ground truth to
//        check a look against, and it also MOVES the screen tint to before the curve. Grading such
//        a level with the old chain would be confidently wrong rather than honestly absent.
//
// ★ AND THE EXPOSURE IS RESOLVED ONTO EXACTLY ONE SIDE. `screen_tint` here is tint x intensity and
//   NOTHING ELSE: the engine's CPU-side LowSpecMode fold multiplies it by exp2(exposure), and doing
//   that here as well as in the shader is the 5.66x error on the arena. `exposure_ev` carries the
//   stops; the tint carries none of them.
struct ResolvedLook {
    bool        apply{false};
    std::string why;             // why not, when `apply` is false; empty when it is true

    f32       exposure_ev{};     // k_exposure + k_exposure_offset, BEFORE exp2
    f32       exposure{};        // k_exposure alone, which a scene PS may read (auto exposure off)
    ToneCurve curve{};
    f32       hable_denominator{};   // F(W)
    f32       saturation{};
    f32       saturation_levels[3]{};
    LinearRgb screen_tint;       // tint x intensity, no exposure
    LinearRgb offset_low, offset_mid, offset_high;
    f32       offset_center{};
    bool      preserve_luminance{};

    // The engine adds `k_bloom_magnitude * bloom.Sample(...)` before the curve; bloom.hlsl builds the
    // map with the engine's chain when the preview's bloom option is on. Non-zero on 25 of 32 stock levels.
    f32 bloom_magnitude{};
    f32 bloom_exposure{};
    f32 bloom_spread{};
    u32 bloom_flags{};
    u32 bloom_blur_iterations{};
};

ResolvedLook resolve_look(const LookConstants&);

// What resolve.hlsl's ps_resolve shows for a scene colour, linear, without bloom: the same steps in the same order.
LinearRgb graded(LinearRgb scene, const ResolvedLook&) noexcept;

// ── WHETHER THE PREVIEW GRADES BY DEFAULT, AND THE MEASUREMENT THAT FLIPS IT ────────────────────
//
// ★★★ OFF, AND NOT AS A MATTER OF TASTE. The chain above is verified: every pixel of the compiled
//     shader matches a CPU transcription within 1 LSB on 40,320,000 of 40,320,000 pixels across 32
//     levels, and the transcription itself was checked step by step against the reference DXIL. The
//     ARITHMETIC IS RIGHT. What is wrong is the INPUT it is handed.
//
// ★★ THE DECIDING REASON IS A DISARMED SAFETY GUARD, not the picture. `scene.hlsl` draws a base
//    colour that was NAMED and would not load as an unshaded exact (255,0,255) checker, and the
//    preview oracle finds it with an EXACT-colour predicate — correctly, because a hue tolerance
//    reported 591 false magenta pixels on a clean frame here. The resolve grades that flag like any
//    other pixel: on 11 of 11 levels where a refused texture reaches the frame, the predicate finds
//    NOTHING with the chain on. The flag is still there — the chain maps it to a colour the chain
//    itself predicts, matching the ungraded count to the pixel — but the graded colour DIFFERS PER
//    LEVEL ((250,0,244), (217,0,217), (226,81,219)), so no single replacement constant restores the
//    predicate. A preview change that blinds a correctness check is not shippable.
//
// ★★ AND THE DOMAIN IS THE ASSET'S OWN WORD, not an opinion about the frame. `k_hable_white_point`
//    is the scene value a level's curve maps to display white. It is above 1.0 on 32 of 32 shipped
//    levels (2.0 x2, 3.0 x21, 6.0 x7, 7.0 x2) and 0 of 32 are handed an input that reaches it —
//    0.106 of W on the W=6.0 levels, 0.808 on the arena at best. The shoulder, the part of a filmic
//    curve that compresses, never runs. Measured consequence: 25 of 32 levels lose standard
//    deviation and 24 narrow their p05..p95 spread. The preview shows LESS separation than the
//    geometry pass produced.
//
// ★★ WHAT IS *NOT* DEFERRED, said plainly so nobody re-litigates it: the inspector shows and edits
//    all 384 modelled bytes, the encoder writes them, and the value reaches the exported package.
//    That chain is closed and stays closed. Only the PREVIEW'S RENDERING of the look waits here.
//
// ★★★ THE FLIP CONDITION IS A MEASUREMENT, NOT A MEMORY. Turn this true when the forward-opaque
//     stage produces values above 1.0 — i.e. when the pre-chain readback with blending off stops
//     reporting zero. Blended layers add onto what is under them and do exceed 1.0 (4.5 on the
//     preview_tests poses, PREVIEW_C1.md round 3); that is display colour summed, not radiance.
//     `tests/preview_main.cpp` measures exactly that every run and FAILS if this constant disagrees
//     with it, so the flip is enforced rather than remembered.
inline constexpr bool kApplyLookByDefault = false;

// ★★ THE CONSTANT ABOVE GOVERNS THE UNLIT FRAME ONLY. Once a level's baked GI is live the forward
//    pass writes the game's own radiance (scene.hlsl gi_irradiance) and every stand-in it cannot
//    light that way, the missing-texture flag included, reaches the resolve display-referred and
//    is passed through ungraded. Both reasons for the default are then gone for that level, and
//    the look is what the game shows, so the shells apply it.
constexpr bool look_applies_by_default(bool baked_gi_live) noexcept {
    return baked_gi_live || kApplyLookByDefault;
}

// The pre-chain population the constant above is keyed to, measured by `capture_with_source`.
// `above_one` is the whole point: while it is 0 the tone curve is compressing a range that is not
// there.
struct SourceRange {
    std::size_t pixels{};
    std::size_t above_one{};      // luminance > 1.0
    std::size_t channel_above_one{};
    f32         max_luminance{};
    f32         max_channel{};
};

// Rec.601 luma, the weights the chain itself uses. `rgba` is 4 floats per pixel, linear.
SourceRange measure_source_range(std::span<const f32> rgba) noexcept;


// ── The byte seam ────────────────────────────────────────────────────────────────────────────────
struct LookProvider {
    virtual ~LookProvider() = default;
    // ★ THE LEVEL'S OWN FILE, FETCHED WITHOUT NAMING IT, exactly as ShaderSetProvider does it.
    //   `CGFSEffectsResourceWin10\<level>.bin`. There is no GPU sidecar for this type.
    virtual bool fetch_level_full_screen_effects(std::vector<u8>& out) = 0;
};

// Loads one level's look constants. Holds no device state and draws nothing.
class LevelLook {
public:
    explicit LevelLook(LookProvider* provider) noexcept : provider_(provider) {}

    // False means the resource was absent or did not decode. Both are counted apart below, because
    // "the corpus does not hold it" and "this walk is wrong about a file that IS there" are
    // different answers and only one of them is a defect.
    bool open();

    bool ready() const noexcept { return ready_; }
    const LookConstants& constants() const noexcept { return constants_; }

    // ★ THE EDIT SEAM. Open, change what the level looks like, encode, write the bytes back. The
    //   bytes this decoded FROM are kept for exactly one reason: they carry the 1,076 bytes this
    //   module cannot name, and encoding without them would discard three quarters of the asset.
    LookConstants& edit() noexcept { return constants_; }
    std::span<const u8> source_bytes() const noexcept { return bytes_; }

    // False when nothing was loaded, or when the source blob is not the right size any more.
    bool encode(std::vector<u8>& out, std::string& error) const;

    // Empty when the level names a tone operator this project will not evaluate. A caller must
    // refuse to grade rather than substitute a curve.
    const std::optional<ToneCurve>& tone_curve() const noexcept { return tone_; }

    bool resource_absent() const noexcept { return absent_; }
    bool resource_failed() const noexcept { return failed_; }
    const std::vector<Diagnostic>& diagnostics() const& noexcept { return diagnostics_; }
    std::vector<Diagnostic>        diagnostics() const&& { return diagnostics_; }

private:
    LookProvider*           provider_{};
    std::vector<u8>         bytes_;      // the blob `constants_` was decoded from, kept for encode()
    LookConstants           constants_;
    std::optional<ToneCurve> tone_;
    std::vector<Diagnostic> diagnostics_;
    bool ready_{}, absent_{}, failed_{};
};

}  // namespace echo::render
