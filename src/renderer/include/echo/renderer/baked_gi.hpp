// NOTICE: parts of this file are adapted from, or describe, Echo VR's shaders, solely for interoperability (an
// accurate material preview). They are not original EchoConstruct work and this file is excluded from
// EchoConstruct's MIT licence. All rights belong to their respective owners (Echo VR's developer and publisher); no
// ownership is claimed, EchoConstruct is not affiliated with or endorsed by them, and the adapted parts will be
// removed on a rights holder's request. See NOTICE and LICENSE.
#pragma once

// The BAKED-GI ARITHMETIC of the game's lit-world forward-opaque pixel shader, transcribed
// instruction by instruction out of shipped DXIL. CPU-side, no graphics API: the same arithmetic
// runs in `shaders/scene.hlsl`, and this file exists so a test can evaluate it without a device and
// compare the two.
//
// ★★★ PROVENANCE, SETTLED BEFORE ANY OF IT WAS BELIEVED. The disassembly this is read from --
//     `<ECHO_ROOT>\editor\_verify\RENDER_D3D12_FULL_0810\out\ps_09.ll` -- is element 11 of shipped
//     shaderset `0x15452003B5EDFAB6`, and 135/135 of the `.dxbc` blobs that trove was disassembled
//     from hash-match, byte-exact by SHA-256, containers embedded in the shipped
//     `CGShaderSetResourceWin10` corpus. our notes carries the match
//     report. This is the game's own compiled shader, not a reimplementation and not a guess.
//
// ★★ EVERY LINE BELOW CARRIES ITS OWN IR CITATION and each was re-read from the `.ll` here rather
//    than copied out of the prose derivation. Two things the prose does NOT say came out of that
//    re-read and are recorded in `gi_lobe_isotropic_is_dc()` and in the axis-order note.
//
// ★★ WHAT THIS FILE MUST NOT GROW. There is no exposure, no tone curve and no sRGB anywhere in
//    it, because there is none in the forward pass: the shader writes LINEAR HDR radiance to
//    SV_Target0 and 0 of 3 world shaders searched contain any sRGB transfer-function literal
//    (SHADER_MATH §6.4). The post chain is a different shaderset that nobody has disassembled.

#include <span>
#include <string_view>

#include <echo_contracts.hpp>

namespace echo::render {

// ── WHICH ENCODING A LIGHTMAP SET IS IN ─────────────────────────────────────────────────────────
//
// ★★★ THE SLICE COUNT IS NOT A COUNT OF THE SAME THING. Two encodings ship, and they are read by
//     two different shadersets with two different tap structures:
//
//       4 slices = 1 DC + 3 per-channel direction  -> ONE exponentiated-cosine lobe.
//       5 slices = radiance from 5 FIXED basis directions -> an N.L sum plus a per-tap GGX.
//     Both are implemented in this file, each read out of its own shipped shader.
//
//     TWO MEASUREMENTS SAY THIS, AND THEY HAVE DIFFERENT DENOMINATORS. `SHADER_MATH.md` counted
//     SAMPLE SITES over the 60 disassemblies that happened to be on disk: 25 use
//     `slice = 4*LIGHTUV.z + i` in a loop whose trip count is exactly 4, 10 use
//     `5*LIGHTUV.z + {0,1,2,3,4}` unrolled, 0 of 149 use any other multiplier, and both resolve to
//     the same `SGShaderInputs` field (@20, `k_ambient_lightmaps_idx`) -- two encodings of one
//     resource, not two resources.
//
//     ★★★ THIS FILE'S OWN CENSUS COVERS THE WHOLE CORPUS RATHER THAN A SAMPLE, and it agrees: 195
//         of the 642 unique LIGHTUV pixel shaders in all 3,692 shipped shadersets multiply
//         LIGHTUV.z, 38 by 4 and 157 by 5, and **0 by anything else**. A third encoding is
//         REFUTED, not merely unobserved. The full distribution is under the basis table below.
//
// ★★★ SO THE RULE IS NEVER HARD-CODED. It is `GI.array_size / AO.array_size`, measured per page by
//     `slices_per_lightmap_set()` in baked_lighting.hpp -- and over the 26 stock pages that carry
//     both ids the answer is 5 on 18 and 4 on 8. A renderer that assumes 4 is arena-correct and
//     wrong for 18 of 26 pages.
//
// ★★ AND THE FAILURE MODE OF GETTING IT WRONG IS SILENT. Both rules produce a valid in-range slice
//    index; both sample successfully; you get lit geometry either way. Applying the 4-rule to a
//    5-slice set reads three-quarters of its light out of the NEIGHBOURING set. It does not look
//    like a bug, it looks like a slightly-off bake. So the encoding decides which arithmetic runs,
//    and neither is ever a fallback for the other.
//
// ★★ BOTH DIFFUSE HALVES ARE NOW TRANSCRIBED, each from its own shipped shader: the 4-slice
//    exponentiated-cosine lobe below, and the 5-basis weighted N.L sum further down. Each is
//    diffuse-only by the same amount -- the 4-slice path's `ComputeSHContribution` specular and the
//    5-basis path's per-tap GGX are both untraced -- so neither is refused for a gap the other
//    shares.
enum class GiEncoding : u8 {
    Unknown = 0,      // the ratio did not divide evenly, or no page carries both a GI and an AO id
    DirectionalFour,  // 1 DC + 3 direction slices, one exponentiated-cosine lobe
    BasisFive,        // 5 fixed tangent-frame directions, a weighted N.L sum
    Irradiance,       // 1 slice: the DC alone, a GI page with no ao0 (Quest's); the 4-slice lobe with r = 0
};

// A GI page that ships no ao0 has no array to divide by, and holds one slice per set.
inline constexpr u32 kGiOnlySlicesPerSet = 1;

GiEncoding gi_encoding(u32 slices_per_set) noexcept;

// ── THE FETCH ───────────────────────────────────────────────────────────────────────────────────
//
// The four taps, in slice order, for ONE colour channel. `[VERIFIED: ps_09.ll:2566-2586]`
//   for (i = 0; i < 4; ++i)
//       T[i] = gTex2DArrayTable[k_ambient_lightmaps_idx]
//                  .SampleLevel(k_linear_clamp_sampler, LIGHTUV.xy, 4*LIGHTUV.z + i, LOD=0)
// `icmp eq i32 %1470, 4` is the loop bound and `fmul %17, 4.0` the multiplier, both literal.
//
// LOD 0 with no mip selection is consistent with the established format law: the GI atlas is
// BC6H_UF16, exactly 1 mip, `is_srgb == 0`, on 26/26 populated pages -- so there is no chain to
// select, no sRGB decode, and NO LDR CLAMP. Clamping this to [0,1] is the kind of wrong that looks
// merely flat. `[VERIFIED: baked_lighting.hpp gi_texture_is_linear_hdr()]`
struct GiChannelSlices {
    f32 t0{}, t1{}, t2{}, t3{};
};

// ── THE DECODE ──────────────────────────────────────────────────────────────────────────────────
//
// ★★ THE DIRECTION IS PER COLOUR CHANNEL. Red's direction is built from the RED components of
//    slices 3, 1, 2; green's from green's; blue's from blue's. Checked in all three unrolled
//    blocks -- R at :2646, G at :2682, B at :2718 -- which use disjoint operands, so this is not
//    the compiler replicating one shared direction. `[VERIFIED]`
//
// ★★ AND THE AXIS ORDER IS (3, 1, 2), NOT (1, 2, 3). Slice 3 supplies X, slice 1 supplies Y, slice
//    2 supplies Z. Read off the IR directly: the vector normalised at :2657-2660 is
//    (%1522, %1523, %1524) = (%1517, %1511, %1514) halved, and %1517 is the slice-3 product while
//    %1511 is the slice-1 product. `[VERIFIED: ps_09.ll:2645-2660]`
//    A renderer that writes (1,2,3) here still produces a smooth, plausible, WRONG bake -- the
//    lighting simply arrives from a rotated direction, which no count can see.
struct GiLobe {
    f32  dc{};          // slice 0 for this channel: the DC / intensity term
    Vec3 direction{};   // V_c = DC * d_c, already in the shader's (3,1,2) axis order
    f32  length{};      // |V_c|
    f32  r{};           // |d_c| = length / dc -- the directionality, 0..1
    f32  p{};           // 2r + 1, the lobe exponent
    f32  q{};           // (1-r)/(1+r), the isotropic floor
    f32  s{};           // (1-q)(2r+2), the lobe scale
};

// `[VERIFIED: ps_09.ll:2597-2645 for the 2v-1 decode, :2646-2673 for r/p/q/s]`
GiLobe gi_decode_lobe(const GiChannelSlices&) noexcept;

// `E_c`, one channel. `normal` is the SHADING NORMAL, unit length, in the same space the bake was
// authored in -- the shader passes the interpolated NORMAL input straight into the Dot3 at :2661.
//
// ★★ `abs(ndl)`, NOT `saturate(ndl)`, AND `ndl` IS THE REMAP `(dot + 1) * 0.5` RATHER THAN THE
//    RAW COSINE. The IR is explicit: `%1536 = %1535 * 0.5` after `%1535 = dot + 1.0`, then
//    `%1547 = FAbs(%1536)` -- DXIL op 6, not op 7 (Saturate). So the lobe never reaches zero on the
//    back face; it reaches `q * DC`. That isotropic floor is what stops baked GI going black in
//    cavities, and substituting `saturate` looks correct on every directional bake and only
//    diverges on a flat one. `[VERIFIED: ps_09.ll:2661-2663, 2674]`
//
// ★★ AND `r` IS NORMALISED BY `DC`, NOT BY `length`. `%1540 = %1530 / %1478` divides the vector
//    length by slice 0. Dividing by the length instead yields a constant 1 and kills the lobe.
//    `[VERIFIED: ps_09.ll:2666-2667]`
//
// `pow` is emitted as `Exp(Log(x) * p)` with DXIL ops 21/23, which are base-2, so it is
// `exp2(log2(x) * p)`. Reproduced here as `std::pow`, which agrees to float precision on the
// domain this is evaluated over and is checked against the shader per pixel by the harness.
// `[VERIFIED: ps_09.ll:2674-2676]`
f32 gi_evaluate_lobe(const GiLobe&, Vec3 normal) noexcept;

// decode + evaluate, the whole channel in one call.
f32 gi_lobe_channel(const GiChannelSlices&, Vec3 normal) noexcept;

// ★★★ THE DISCRIMINATING CHECK, AND THE ONE PLACE THIS PORT KNOWINGLY DIFFERS FROM THE SHADER.
//
//     Set all three direction slices to 0.5. Then d = (0,0,0), r = 0, q = 1, s = 0, and the lobe
//     collapses algebraically to `E_c = DC_c` exactly, for EVERY normal. An isotropic bake must
//     come out view-independent and equal to slice 0. `recon/shader_math/gi_lobe_example.py`
//     asserts exactly this, and it is the test to run first because it separates a correct reading
//     from a plausible wrong one: `saturate` for `abs`, or normalising by `length` instead of `DC`,
//     both survive every directional bake and only diverge here.
//
//     ★★ BUT THE SHIPPED SHADER HAS NO ZERO-LENGTH GUARD, AND THIS PORT DOES. Re-read off the IR:
//        the ONLY guard in the block is `%1520 = fcmp ogt %1478, 0.0` on DC. When `|V| == 0` the
//        shader divides by it at :2658-2660, so `ndl` is NaN, `|NaN|^p` is NaN, and `s * NaN` is
//        NaN even though `s` is exactly 0 -- the shader's value at a perfectly isotropic texel is
//        NaN, not DC. That is a removable singularity: `s -> 0` with `|ndl|^p` bounded, so
//        `E -> q*DC = DC` from every approach direction even though `V/|V|` itself has no limit.
//        This port supplies `ndl = 0.5` there and lets the rest of the lobe run, so a measure-zero
//        texel is a colour rather than a hole in the frame. It is NOT a substituted magnitude --
//        there is no magnitude, only a value the shader leaves undefined -- but it IS a difference
//        from the bytecode and is named here rather than left for a per-pixel compare to find.
//        `[VERIFIED: ps_09.ll:2645-2679 -- one fcmp, on DC, and no other branch in the block]`
//
//     ★★ WHAT THIS CHECK DOES NOT CATCH, MEASURED RATHER THAN ASSUMED. `ndl` is `(dot+1)*0.5` and
//        `dot` is a unit-vector dot product, so `ndl` is in [0,1] and `saturate(ndl)` and
//        `abs(ndl)` are IDENTICAL on the whole domain -- swapping one for the other changes
//        nothing anywhere, isotropic bake included. The mistakes this check really separates are
//        normalising `r` by `length` instead of by `DC` (which makes `r == 1`, `q == 0` and the
//        result `4*DC*|ndl|^3`), and dropping the `(dot+1)*0.5` REMAP for a raw `saturate(dot)`.
//        The remap error is invisible on a back or front face and only shows at grazing angles, so
//        the isotropic check alone cannot see it: `tests/lighting_main.cpp` pairs this with the
//        §3.3.1 worked example, whose perpendicular row is 0.193083 with the remap and 0.062500
//        without it, and whose front row moves if the (3,1,2) axis order is wrong.
bool gi_lobe_isotropic_is_dc() noexcept;

// ── THE DIFFUSE COMBINE ─────────────────────────────────────────────────────────────────────────
//
// `[VERIFIED: ps_09.ll:2764-2769 for the per-channel product, :2971 for the meeting with E]`
//
//   %1628 = %1218 * 0x3FD45F3060000000     ; occlusion * (1/PI)
//   %1629 = %1628 * %1317                  ; * diffuse albedo, channel R
//   %1630 = %1629 * %1476                  ; * k_world_ambient.x
//   %1817 = %1630 * %1555                  ; * E_R
//
// so, per channel:  diffuseGI_c = occlusion * (1/PI) * albedo_c * k_world_ambient_c * E_c
//
// and that product is summed with the ambient-specular term at :2977 (`%1823 = %1820 + %1817`)
// before the four top-level radiance terms are added at ps_03.ll:4439-4447.
//
// ★★ `k_world_ambient` IS `perframecb` ROW 1, COMPONENTS 0/1/2 = BYTES 16/20/24, whose named field
//    in the shader's own Buffer Definitions block is `k_world_ambient` float3 @16. It is a
//    PER-LEVEL look constant that decodes from `CGFSEffectsResourceWin10`, and the engine hands the
//    shader `tint.rgb * intensity` with no colour-space decode -- `AmbientBlock::world_ambient()`
//    already computes exactly that. `[VERIFIED: ps_09.ll:2543, 2766/2768/2770]`
//
// ★ `albedo_c` is `base_c * (1 - metallic)` through the layer-blend chain (`%1314 = %1215 * (1 -
//   %1219)`, `%1317 = %1314 * %342`). That %1219 is metallic and %1218 is occlusion are the two
//   `[INFERRED]`s of the derivation -- element 11 is the two-layer variant and both arrive through
//   blend chains rather than from a single named cbuffer field. What IS verified is the algebraic
//   position and that %1218's phi default is 1.0 (:2310), which is the value this preview uses.
inline constexpr f32 kInversePi = 0.31830987f;   // literal 0x3FD45F3060000000 at ps_09.ll:2764

struct GiDiffuse {
    f32 r{}, g{}, b{};
};

// `albedo` and `world_ambient` are LINEAR, which is what they already are: the sampler decoded the
// base colour when the format said so, and `world_ambient` is copied out of the level's settings
// with no decode at all. Nothing here converts a colour space.
GiDiffuse gi_diffuse(const GiChannelSlices& red, const GiChannelSlices& green,
                     const GiChannelSlices& blue, Vec3 normal, GiDiffuse albedo,
                     GiDiffuse world_ambient, f32 occlusion) noexcept;

// ── THE 5-BASIS ENCODING'S DIFFUSE TERM ─────────────────────────────────────────────────────────
//
// ★★★ 5 IS NOT 4 WITH A SPARE SLICE, AND ITS DIFFUSE HALF NEEDS NO GGX AT ALL. Each of the five
//     slices is the radiance arriving from one FIXED direction in the surface's tangent frame. The
//     shipped shader shades each tap through a full analytic GGX for the SPECULAR half -- which is
//     not transcribed here -- but the DIFFUSE half is a plain weighted N.L sum, and it factors out
//     of the per-tap block cleanly. `[VERIFIED: _q2_4E7E_v00_ps.ll.txt:2138-2312 for tap 0, and the
//     four identical blocks at :2311, :2488, :2665, :2842]`
//
//     Per tap i, the shader computes (:2148 the sample, :2154-2156 the weight, :2158-2159 the N.L,
//     :2281-2287 the diffuse product, :2299-2301 the tap total, :2469 the accumulation):
//
//       slice_i = 5*LIGHTUV.z + i                      ; i literal in {0,1,2,3,4}
//       T_i     = gTex2DArrayTable[k_ambient_lightmaps_idx]
//                     .SampleLevel(k_linear_clamp_sampler, LIGHTUV.xy, slice_i, LOD 0)
//       d_i     = c_t*TANGENT + c_b*BITANGENT + c_n*NORMAL
//       ndl_i   = saturate(dot(d_i, shadingNormal))    ; DXIL op 7 -- a REAL saturate here
//       out    += W * T_i[c] * ( specular_i + albedo_c * (1/PI) * k_world_ambient_c * S * ndl_i )
//
//     so the diffuse half sums to, per channel:
//
//       diffuseGI_c = albedo_c * (1/PI) * k_world_ambient_c * S * W
//                   * SUM_i ( T_i[c] * saturate(dot(d_i, shadingNormal)) )
//
//     Same four factors as the 4-slice form, with the exponentiated-cosine lobe replaced by a
//     weighted sum over five fixed directions. `k_world_ambient` and the `1/PI` are the same
//     cbuffer field and the same literal in both.
//
// ★★ THE `saturate` HERE IS REAL, UNLIKE THE ONE IN THE 4-SLICE LOBE. `dot(d_i, N)` is a raw
//    cosine over the whole sphere, so it genuinely reaches negative values and the clamp genuinely
//    fires. In the 4-slice path the argument is `(dot+1)*0.5`, already in [0,1], where `saturate`
//    and `abs` are provably identical. Two paths, the same two functions, opposite answers about
//    whether swapping them matters -- which is why neither is assumed from the other.
//
// ★ THE PER-TAP GATE, RECORDED RATHER THAN SILENTLY DROPPED. Each block is guarded by
//   `icmp eq (perframecb row 274 component i), 0`, and offset 4384 is declared `uint4 k_one[3]`.
//   A guard on a field the engine's own symbol table names `k_one` is a loop the compiler could
//   not prove always-taken, so all five taps run. `[INFERRED from the field NAME, not measured --
//   the falsifier is a level where any component of k_one is 0, which would drop that tap.]`
inline constexpr u32 kGiBasisTaps = 5;

// A direction in the surface's tangent frame: `d = t*T + b*B + n*N`.
struct GiBasisDirection {
    f32 t{}, b{}, n{};
};

// ★ VERBATIM, AND NEVER RECONSTRUCTED FROM THE PATTERN THEY ALMOST MAKE. The `n` components are
//   exactly (2i+1)/10 and the (t, b) pairs are unit-normalised in the tangent plane, which looks
//   like a closed-form hemisphere spiral. It is not reproduced from one: the shipped literals are
//   the specification, and a regenerated set that differs in the seventh decimal changes every
//   pixel of every 5-slice level. `[VERIFIED: read off the fmul/FMad chain of each tap by
//   following its SSA operands -- see the note in the .cpp about what a window scan produced]`
//
// ★★★ HOW FAR THIS TABLE IS PROVEN, WITH ITS DENOMINATOR. It was read out of ONE shaderset, so the
//     corpus was censused to find out whether that shaderset is representative. Scanning all 3,692
//     shipped `CGShaderSetResourceWin10` files for DXBC containers in situ -- 7,042 containers,
//     1,758 unique by SHA-256 -- gives 642 unique LIGHTUV pixel shaders, and disassembling every
//     one of them classifies:
//
//         4-slice                     38      (LIGHTUV.z * 4)
//         5-basis                    157      (LIGHTUV.z * 5)
//         LIGHTUV.z never loaded     151
//         z loaded, never multiplied 296      (the occlusion maps, slice = LIGHTUV.z)
//         any other multiplier         0      <- 0 of 195. There is no third encoding.
//
//     ★★ So the 4-vs-5 adjudication holds over 195 GI-sampling shaders rather than the 35 sample
//        sites the original measurement had, and a third rule is REFUTED rather than merely
//        unobserved.
//
//     ★★ AND THE HONEST BOUND ON THIS TABLE: of the 157 five-basis shaders, 42 build their tap
//        directions from a chain anchored directly on TANGENT.x, and all 42 carry THIS table,
//        identical to seven decimal places, with exactly 5 chains each -- never 4, never 6. The
//        other 115 never multiply TANGENT.x by anything, so they assemble their frame some other
//        way (an orthogonalised tangent, most likely) and this scan did not decode them. The table
//        is therefore proven over 42 of 157, and the 115 are a named hole rather than an assumed
//        agreement. A renderer binding a 5-basis page whose shader is one of those 115 is outside
//        what has been measured.
const GiBasisDirection& gi_basis_direction(u32 tap) noexcept;

// One weight, shared by all five taps. `[VERIFIED: 0x3FEBB61340000000, the ONLY distinct value the
// per-tap channel multiply takes across all five blocks]`
inline constexpr f32 kGiBasisTapWeight = 0.865975976f;

// ★ The frame the directions are expressed in, exactly as the shader builds it: TANGENT.xyz from
//   input register 6, NORMAL.xyz from register 5, and the bitangent as `cross(NORMAL, TANGENT)`
//   scaled by TANGENT.w -- the handedness sign, which is a `w` the mesh must actually carry.
//   `[VERIFIED: _q2_4E7E_v00_ps.ll.txt:782-788 for the inputs, :920-929 for the cross and the
//   handedness multiply]`
struct GiTangentFrame {
    Vec3 tangent;
    Vec3 bitangent;
    Vec3 normal;
};

GiTangentFrame gi_tangent_frame(Vec3 tangent, f32 handedness, Vec3 normal) noexcept;

// `d_i` in the space the frame's vectors are in.
Vec3 gi_basis_direction_world(u32 tap, const GiTangentFrame&) noexcept;

// `W * SUM_i ( taps[i] * saturate(dot(d_i, shading_normal)) )`, one colour channel.
//
// ★★ `shading_normal` IS THE NORMAL-MAPPED NORMAL AND `frame.normal` IS THE GEOMETRIC ONE, and
//    they are separate arguments because this shaderset reads `layer0_normalmap_map_idx` -- so on
//    a normal-mapped surface they differ, and passing one for the other collapses every tap to its
//    own `n` coefficient. That collapse is exactly the invariant `gi_basis_flat_is_n()` asserts,
//    which is what makes the mistake detectable rather than merely possible.
f32 gi_basis_channel(const f32 taps[kGiBasisTaps], const GiTangentFrame&,
                     Vec3 shading_normal) noexcept;

// ★★★ THE DISCRIMINATING CHECK FOR THIS PATH. With no normal map -- shading normal == geometric
//     normal -- T and B are perpendicular to N, so `dot(d_i, N)` collapses to exactly `c_n` for
//     every tap, for ANY tangent. So a unit tap set must return `W * (0.1+0.3+0.5+0.7+0.9)` = 2.5W
//     regardless of how the surface is oriented or how its tangent is chosen.
//     It separates: the coefficient order (c_n landing on T or B gives 0), a bitangent built as
//     `cross(T,N)` instead of `cross(N,T)` (sign flip, invisible on this invariant but caught by
//     the oriented rows in the harness), and the tap weight being applied per-tap versus once.
bool gi_basis_flat_is_n() noexcept;

GiDiffuse gi_diffuse_basis5(const f32 red[kGiBasisTaps], const f32 green[kGiBasisTaps],
                            const f32 blue[kGiBasisTaps], const GiTangentFrame&,
                            Vec3 shading_normal, GiDiffuse albedo, GiDiffuse world_ambient,
                            f32 occlusion) noexcept;

// ── THE 5-BASIS SPECULAR HALF: a full analytic GGX, per tap ─────────────────────────────────────
//
// ★★ EACH TAP IS SHADED AS THOUGH IT WERE A LIGHT COMING FROM `d_i`, through a complete
//    microfacet BRDF. `[VERIFIED: _q2_4E7E_v00_ps.ll.txt:2178-2276 for tap 0, and the four
//    identical blocks at the other tap offsets]`
//
//      V     = normalize(cameraPos - worldPos)                    ; :2179-2190
//      H     = normalize(V + d_i)                                 ; :2191-2196
//      NdotH = saturate(dot(N, H))  NdotL = saturate(dot(N, d_i))  NdotV = saturate(dot(N, V))
//      a2    = alpha * alpha                                      ; :2198
//      k     = (alpha*0.5 + 0.5)^2                                ; :2200-2202
//      VisL  = 1 / (NdotL + sqrt(NdotL^2*(1-k) + k))              ; :2204-2209
//      VisV  = 1 / (NdotV + sqrt(NdotV^2*(1-k) + k))              ; :2210-2215
//      D     = a2 / (PI * ((a2 - 1)*NdotH^2 + 1)^2)               ; :2218-2224
//      F     = F0 + (1 - F0) * (1 - saturate(dot(d_i, H)))^5      ; :2255-2266
//      mask  = saturate(dot(F0, float3(333, 333, 333)))           ; :2267-2268
//      spec_i = VisL * D * VisV * ndl_i * mask * F                ; :2247-2249, 2269-2274
//
// ★★★ TWO NDFs ARE COMPILED IN AND ONLY ONE CAN RUN. The branch at :2207 selects between the
//     isotropic Trowbridge-Reitz above and an ANISOTROPIC form that builds a second tangent frame
//     and takes `dot(T,H)` and `dot(B,H)` (:2214-2246). Its condition is
//     `dx.op.waveAnyTrue(i32 113, i1 false)` -- a wave vote over a literal `false`, which is false
//     on every lane -- so the anisotropic branch is UNREACHABLE.
//     Measured rather than eyeballed: across `_q2_4E7E_v00_ps.ll.txt` and `ps_09.ll`, **0 of 12
//     `waveAnyTrue` CALL SITES pass anything but the literal `false`** (the only non-`false`
//     occurrence in either file is the `declare` line), and `gauss_dd02_ps.ll.txt` emits no
//     `waveAnyTrue` at all while still carrying 3 isotropic NDF sites.
//     ★ So the isotropic form is implemented and the anisotropic one is recorded here and NOT
//       written: implementing an unreachable branch would put arithmetic nobody can reach behind a
//       flag somebody would eventually set.
//
// ★★ THE ALPHA FLOOR IS AN ENGINE CONSTANT, NOT A GUARD. `alpha = max(roughness*roughness, 0.25)`
//    -- `FMax(%1157, 2.500000e-01)` at :2159 -- so this path can never produce a highlight sharper
//    than a perceptual roughness of 0.5, however smooth the material claims to be. That is a look
//    decision baked into the shader, and it is carried verbatim rather than being "fixed".
inline constexpr f32 kGiGgxAlphaFloor = 0.25f;      // FMax literal 2.500000e-01, :2159
inline constexpr f32 kGiPi = 3.14159274f;           // literal 0x400921FB60000000, :2221
// ★ The 333 is not a magnitude with a meaning -- it is a "does this surface have ANY specular"
//   test, scaled so that any non-trivial F0 saturates to exactly 1. Carried as read.
inline constexpr f32 kGiSpecularMaskScale = 333.0f;

f32 gi_ggx_alpha(f32 roughness) noexcept;

struct GiGgxSurface {
    Vec3      normal;        // the SHADING normal
    Vec3      view;          // normalize(cameraPos - worldPos)
    GiDiffuse f0;            // the specular colour
    f32       alpha{};       // from gi_ggx_alpha()
};

// The terms, published individually so a test can assert them one at a time rather than only
// their product -- a product can be right for two compensating reasons.
struct GiGgxTerms {
    f32       d{}, vis_l{}, vis_v{}, ndl{}, mask{};
    GiDiffuse fresnel;
};

GiGgxTerms gi_ggx_terms(Vec3 light_dir, const GiGgxSurface&) noexcept;
GiDiffuse  gi_ggx_specular(Vec3 light_dir, const GiGgxSurface&) noexcept;

// ★ THE WHOLE 5-BASIS AMBIENT TERM, both halves, as the shader accumulates it (:2299-2301 for the
//   per-tap total and :2469 for the accumulation):
//     out_c = SUM_i  W * T_i[c] * ( spec_i_c * k_world_ambient_spec_c
//                                 + albedo_c * (1/PI) * k_world_ambient_c * occlusion * ndl_i )
//   Note the two ambient tints are DIFFERENT cbuffer fields and multiply different halves.
GiDiffuse gi_ambient_basis5(const f32 red[kGiBasisTaps], const f32 green[kGiBasisTaps],
                            const f32 blue[kGiBasisTaps], const GiTangentFrame&,
                            const GiGgxSurface&, GiDiffuse albedo, GiDiffuse world_ambient,
                            GiDiffuse world_ambient_spec, f32 occlusion) noexcept;

// ── WHETHER A LEVEL'S GI TERM CAN RUN AT ALL ────────────────────────────────────────────────────
//
// ★★★ THE ARITHMETIC ABOVE IS COMPLETE AND THE TERM STILL CANNOT RENDER. Four links have to close
//     before one texel of baked GI is correct, and on the shipped corpus one of them is open on 29
//     of the 32 levels. This is here, as code, rather than in a report, because a prose blocker
//     rots and a measured one goes green by itself the day the missing link is found.
//
// ★★ THE OPEN LINK IS `LIGHTUV.z` -- THE PER-INSTANCE LIGHTMAP SET INDEX.
//    The vertex shader reads it as `(k_instancedata[instance].u32 @+24) >> 16`, out of a buffer the
//    engine builds at draw time, and the compiler's own struct names the field
//    `SGTransformPacked::transform_lmidx`. `[VERIFIED: v04_vs.ll.txt, the output-dependency table
//    gives LIGHTUV.z <- SV_InstanceID only]`
//
//    Where the engine gets it from is NOT on disk, and that is a measurement rather than a guess:
//      * every field of all six tables of `CGStaticInstanceResourceWin10` was swept -- u8, u16 and
//        u32 at every aligned offset -- against the law a set index must obey, `max(value) ==
//        sets - 1`, over the 20 levels that have both instances and a multi-set atlas (sets
//        spanning 2..13). **0 fields scored better than 2 of 20**, and those two are levels with
//        `sets == 2` where any 0/1 field passes by accident.
//      * `CGLightMapData`'s own `meshinstancebindings` table -- the one thing in the format shaped
//        like an instance-to-page binding -- has **count 0 on 635/635 files**, so it is not the
//        route either.
//
// ★★ AND GUESSING IT IS THE WORST AVAILABLE MOVE, not a shortcut. Every wrong z is still a valid
//    in-range slice index that samples successfully, so the frame comes out lit, smooth, stable and
//    reading its light out of another room. It would not look like a bug; it would look like a
//    slightly-off bake -- which is exactly the class of error this project was rebuilt to stop.
//
//    ★ On a level whose atlas holds exactly ONE set, `z` is 0 with no ambiguity at all, so the term
//      is unblocked there without anything being assumed. Measured: 3 of 32 levels close all four
//      links. Neither of the two the preview harness opens by default is among them -- `mpl_arena_a`
//      has 5 sets and `mpl_combat_dyson` needs the 5-basis encoding.
struct GiLinks {
    bool       gi_page{};        // the level's lightmap page carries BOTH a GI and an ao0 id
    bool       linear_hdr{};     // that GI texture is BC6H_UF16, 1 mip, is_srgb 0
    GiEncoding encoding{};       // from GI.array_size / AO.array_size -- never hard-coded
    u32        sets{};           // GI.array_size / slices_per_set: how many values LIGHTUV.z takes
    bool       uv_pool{};        // the level's per-vertex LIGHTUV pool is present and its law holds
};

// In link order, so the FIRST thing missing is what gets reported. `None` means all four close.
enum class GiBlocker : u8 {
    None = 0,
    NoGiPage,
    AtlasNotLinearHdr,
    EncodingUnknown,
    EncodingBasisFive,
    NoLightmapUvPool,
    SetIndexUnresolved,
};

GiBlocker        gi_blocker(const GiLinks&) noexcept;
std::string_view gi_blocker_reason(GiBlocker) noexcept;

// ★ THE PER-VERTEX LIGHTUV POOL'S SIZE LAW, so a caller can check the pool it fetched rather than
//   trust its name. `CGStaticInstanceResource` table 2 is 16-byte rows of
//   `{u64 key, u32 first_vertex @+8, u32 vertex_count @+12}`, and the level's
//   `0xDD3FF9850E4EED35` sidecar is exactly `4 * max(first_vertex + vertex_count)` bytes -- 4 being
//   one `R16G16_UNORM` pair per vertex, which is the same element size `LightMapData::element_size`
//   states on 32/32. Measured: the law holds on 32/32 levels and the spans TILE the pool with no
//   gap and no overlap on 32/32. `[VERIFIED — including the 8 levels where both sides are 0]`
constexpr u64 gi_lightmap_uv_pool_bytes(u64 max_vertex_end) noexcept { return max_vertex_end * 4; }

// ── IRRADIANCE VOLUMES: THE SAMPLING LAW OF DYNAMIC-OBJECT GI (BK8a) ─────────────────────────────
//
// Read out of the shipped PS containers that bind `gTex3DTable` and `k_irradiance_0_idx`: 250 of
// the corpus's 1,352 unique pixel shaders (disassembled with the SDK's `dxc -dumpbin`; smallest,
// b9f73017f12fb4d4 = `0xF73929F7226D3985.bin` element 0 PS, is the line reference below), and the
// CPU side out of the game's own code.
//
//   uvw   = 0.5 * mul(float4(P_world, 1), k_irradiance_transform) + 0.5            :573-588
//   T_i   = gTex3DTable[k_irradiance_i_idx].SampleLevel(k_linear_clamp_sampler, uvw, 0)   :589-599
//   E_c   = lobe(T_0.c, T_1.c, T_2.c, T_3.c, N)   -- THE SAME LOBE AS THE 4-SLICE LIGHTMAP :601-735
//   out_c = E_c / PI * k_ggx_irradiance_intensity * albedo_c * k_world_ambient_irradiance_c  :736-750
//
// so `gi_lobe_channel` above is the volume decode too: texture 0 is the DC, textures (3, 1, 2)
// supply X, Y, Z biased at 0.5. 243/250 shaders carry exactly this lobe three times; the other 7
// (`0xED2467B085C091E9` and its kin) evaluate the L1 terms linearly over a fixed basis loop and read
// no look field -- not transcribed, see the report.
//
// ★★ THE LOOK APPLIES AT SHADE TIME. `k_world_ambient_irradiance` (perframecb @48 -- NOT the
//    lightmap's `k_world_ambient` @16) and `k_ggx_irradiance_intensity` (@864) multiply the volume
//    term in the shader, read by 243/243 law shaders. A look edit does not stale the volumes.

// The engine's world -> volume matrix, row-major for a ROW vector (`p * M`): the engine builds
// L * inverse(rigid(centre, rotation)) * scale(1/half_extents) with L = identity.
// The OBB maps to [-1, 1]^3; the same 64 bytes are the shader's `k_irradiance_transform`.
struct VolumeMatrix {
    f32 m[16]{};
};

VolumeMatrix volume_world_to_unit(Vec3 center, Quat rotation, Vec3 half_extents) noexcept;
Vec3         volume_unit(const VolumeMatrix&, Vec3 world) noexcept;
Vec3         volume_uvw(const VolumeMatrix&, Vec3 world) noexcept;    // the shader's 0.5 * u + 0.5

// ★★ THE PROBE GRID THE SHADER SEES is the texture's: probe i sits at uvw = (i + 0.5) / n, i.e. at
//    centre + axis * h * ((2i + 1) / n - 1). That spacing is 2h/n, which equals the row's `step`
//    only when 2(|h| - 0.01)/step is within 0.02/step of an integer; the baker (BK8b) must place
//    probes where the shader reads them, not at `step`.
Vec3 volume_probe_position(Vec3 center, Quat rotation, Vec3 half_extents,
                           u32 nx, u32 ny, u32 nz, u32 ix, u32 iy, u32 iz) noexcept;

// One probe's texel set, as the textures hold it: `irradiance[i]` is texture k_irradiance_i (RGB),
// `dirshadow` / `lightshadow` the .r of the two BC4 volumes (1 when the volume has none).
struct VolumeTexel {
    GiDiffuse irradiance[4]{};
    f32       dirshadow{1.0f};
    f32       lightshadow{1.0f};
};

// A 3-D texture set, x fastest (the codec's sample order).
struct VolumeField {
    u32 nx{}, ny{}, nz{};
    std::span<const VolumeTexel> texels;
};

// `SampleLevel(k_linear_clamp_sampler, uvw, 0)` on every texture of the set: trilinear, texel
// centres at (i + 0.5) / n, coordinates clamped to [0, 1] and taps to the border texel. Exact
// float weights; the hardware quantises the fraction (at least 8 bits), which is the whole
// CPU-vs-GPU residual this law admits.
VolumeTexel volume_sample(const VolumeField&, Vec3 uvw) noexcept;

// E per channel, then the shade-time product (1/PI and the look fields included).
GiDiffuse volume_irradiance(const VolumeTexel&, Vec3 normal) noexcept;
GiDiffuse volume_ambient(const VolumeTexel&, Vec3 normal, GiDiffuse albedo,
                         GiDiffuse world_ambient_irradiance, f32 ggx_irradiance_intensity) noexcept;

// ── WHICH VOLUME AN ACTOR USES: the engine's pick, reimplemented ──────────────────────────────────
// Per volume: u = clamp-residual of volume_unit(P) outside [-1,1]^3, d2 = sum((u_i * h_i)^2), 0
// inside. The strictly smaller d2 wins; a d2 within 1.1920929e-7 of the best is taken instead when
// its density 1/(sx*sy*sz) is strictly higher -- and then the best d2 is NOT
// lowered. Outside every volume the nearest still wins; no volume -> -1 (engine defaults).
struct VolumeCandidate {
    VolumeMatrix to_unit;
    Vec3         half_extents{};
    f32          density{};
};

f32 volume_density(Vec3 step) noexcept;
f32 volume_distance2(const VolumeCandidate&, Vec3 world) noexcept;
i64 select_volume(std::span<const VolumeCandidate>, Vec3 world) noexcept;

}  // namespace echo::render
