// Dyson's backdrop PSs past the ring and the shell, one function each (backdrop_programs_unlit.hlsli,
// backdrop_programs_emissive.hlsli, backdrop_programs_lit.hlsli), picked by the pass's program id (backdrop_programs_dispatch.hlsli, generated
// with backdrop_shaders.hpp's table by recon/scene_backdrop/gen_programs.py). A program reads its element
// inputs through bp_tex*, k indexing its table row's slots.

float4 bp_tex(MaterialPass p, uint k, float2 uv) { return material_maps[p.prog_maps[k]].Sample(base_sampler, uv); }
float4 bp_tex_level(MaterialPass p, uint k, float2 uv, float lod) { return material_maps[p.prog_maps[k]].SampleLevel(base_sampler, uv, lod); }
float4 bp_tex_bias(MaterialPass p, uint k, float2 uv, float bias) { return material_maps[p.prog_maps[k]].SampleBias(base_sampler, uv, bias); }
float bp_tex_lod(MaterialPass p, uint k, float2 uv) { return material_maps[p.prog_maps[k]].CalculateLevelOfDetailUnclamped(base_sampler, uv); }
// A map the stock PS reads through gTex2DArrayTable / gTex2DArrayFloat2Table, at `slice` (float(ARRAYTEXIDX)).
// Texture i's array view sits material_array_base descriptors past its Texture2D view.
float4 bp_tex_array(MaterialPass p, uint k, float2 uv, float slice) { return material_array_maps[material_array_base + p.prog_maps[k]].Sample(base_sampler, float3(uv, slice)); }

// The PSs select the auto-exposure buffer when k_enable_auto_exposure is set; the preview has none, so k_exposure.
float bp_inv_exposure() { return 1.0f / exp2(k_exposure); }

// Every emissive term of a shader program passes through bp_emissive. scene.hlsl clears bp_emissive_on for a shader
// program's draw under GAME_VIEW_EMISSIVE_OFF (probe_capture_tests' emissive-off mutant); a select, so on is exact.
static bool bp_emissive_on = true;
float3 bp_emissive(float3 e) { return bp_emissive_on ? e : float3(0.0f, 0.0f, 0.0f); }

// A program whose stock PS computes SV_Target1 (@target1 computed) stores it here; scene.hlsl writes it to target 1.
static float3 bp_target1 = float3(1.0f, 1.0f, 1.0f);

// matparamcb dwords 0-7, filled from the material's properties (programs_matparams.tsv).
float bp_matparam(MaterialPass p, uint byte_offset) {
    const uint dword = byte_offset / 4u;
    return dword < p.param_count ? asfloat(material_pass_bytes.Load(p.param_base + dword * 4u)) : 0.0f;
}

// k_fog_ramp: no stock level names a ramp asset, and the engine then fills both slices with the identity
// (u16[i] = i * 257, CGFog::CreateRampTextures). Sampled at the PS's half-texel inset it returns t exactly.
float bp_fog_ramp(float u, float slice) { return saturate((u - 0.001953125f) * (256.0f / 255.0f)); }
// Rows 11-14 are the level's fog; no other perframecb row a program reads is filled.
float4 bp_perframe(uint row) { return row >= 11u && row <= 14u ? fog_rows[row - 11u] : float4(0.0f, 0.0f, 0.0f, 0.0f); }

#include "backdrop_programs_unlit.hlsli"
#include "backdrop_programs_emissive.hlsli"
#include "backdrop_programs_lit.hlsli"
#include "backdrop_programs_dispatch.hlsli"
