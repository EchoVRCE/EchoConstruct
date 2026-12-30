// Stage 11, the TONEMAP resolve. It applies the level's authored look and changes colour space.
//
// ★★★ THIS IS THE GAME'S CHAIN, NOT A PLAUSIBLE ONE. Every line below is read out of the shipped
//     `fs_tonemapping_e056_PS` (line numbers quoted per step). No
//     step is inferred, no constant is chosen here, and the order is the shader's order:
//
//         exp2  ->  [bloom]  ->  Hable / F(W)  ->  saturation  ->  screen tint
//               ->  three additive zones weighted in sqrt-space luma  ->  [preserve luminance]
//
// ★★ SCOPE OF "EXACT", STATED BECAUSE AN UNQUALIFIED CLAIM WAS THE AUDIT'S F4. This is the
//    complete stage set of the VR-enabled, distortion-free Hable permutation (elements 56/59/68/71)
//    — what 30 of the 32 shipped levels select in VR. It is NOT the whole story for:
//      * a NON-VR permutation, every one of which also applies a VIGNETTE, and `k_vignette_curve`
//        is non-zero on 32/32 levels. A desktop preview is arguably one of those; which output the
//        game's flat view corresponds to is not established, so the vignette is NOT applied here
//        and is not silently applied either.
//      * `mpl_combat_gauss_section01a` / `01b`, the two levels with `[ASSET] +1392 = 0.025`, which
//        select a permutation that also composites the outline channels.
//      * film grain, read by 192 of 288 shaders and per-frame stochastic.
//
// ★★ BLOOM: the engine adds `k_bloom_magnitude * bloom.Sample(...)` before the curve (:474-499).
//    bloom.hlsl builds the map with the engine's own chain; `bloom_magnitude` arrives 0 when that
//    chain did not run (the option is off, or the level's magnitude is 0), so nothing is added.
//
// ★ NO sRGB ENCODE HERE, AND THAT IS THE ENGINE'S BEHAVIOUR TOO: `SV_Target` is LINEAR in all 372
//   shaders. The display target is R8G8B8A8_UNORM through an _SRGB view, so the hardware performs
//   the encode on write — exactly as it did before this stage existed.
//
// ★ AND THE EXPOSURE IS APPLIED ON EXACTLY ONE SIDE. The engine has a CPU-side fold that
//   multiplies `k_screen_tint` by `exp2(exposure)` under LowSpecMode; applying both is a 5.66x
//   error on the arena. `exposure_ev` arrives here and `screen_tint` arrives RAW — `LevelLook`
//   asserts the fold did not run on its side.

Texture2D<float4> hdr_source : register(t0);
Texture2D<float4> bloom_map  : register(t1);
SamplerState      linear_clamp : register(s0);

cbuffer BloomAdd : register(b1) {
    float bloom_magnitude;   // k_bloom_magnitude, or 0 when the bloom chain did not run this frame
};

cbuffer Frame : register(b0) {
    float4x4 view_proj;
    float3   camera_pos;
    float    frame_pad;
    // ── the look, or look_enabled == 0 when this build will not evaluate this level's operator ──
    float    look_enabled;
    float    exposure_ev;          // k_exposure + k_exposure_offset, BEFORE exp2
    float    hable_a;
    float    hable_b;
    float    hable_c;
    float    hable_d;
    float    hable_denominator;    // F(W), precomputed CPU-side as the engine precomputes it
    float    saturation;
    float3   saturation_levels;
    float    offset_center;        // the ONE split point between the three zones
    float3   screen_tint;          // tint * intensity, with NO exposure folded in
    float    preserve_luminance;
    float3   offset_low;
    float    look_pad0;
    float3   offset_mid;
    float    look_pad1;
    float3   offset_high;
    float    look_pad2;
};

static const float3 kLuma  = float3(0.299f, 0.587f, 0.114f);
// ★ ENGINE CONSTANTS, NOT STOCK HABLE. E is 0.01 here and 0.02 in Hable's published curve; 0.02 is
//   a subtle toe error in every pixel of every level that no masked metric would catch.
static const float  kHableE = 0.01f;
static const float  kHableF = 0.30f;

struct FSOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

FSOut vs_fullscreen(uint vid : SV_VertexID) {
    float2 uv = float2((vid << 1) & 2, vid & 2);
    FSOut  o;
    o.uv = uv;
    o.pos = float4(uv * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f), 0.0f, 1.0f);
    return o;
}

float3 hable(float3 x) {
    return ((x * (hable_a * x + hable_c * hable_b) + hable_d * kHableE)
          / (x * (hable_a * x + hable_b) + hable_d * kHableF)) - kHableE / kHableF;
}

float4 ps_resolve(FSOut i) : SV_Target0 {
    const float3 scene = hdr_source.Load(int3(int2(i.pos.xy), 0)).rgb;
    // An editor stand-in (scene.hlsl display_referred): a display colour, never graded.
    if (scene.r < -0.5f) return float4(-1.0f - scene, 1.0f);

    // ★ A LEVEL WHOSE TONE OPERATOR THIS BUILD WILL NOT EVALUATE IS NOT GRADED WITH A SUBSTITUTE
    //   CURVE. It passes through, and the shell says so. A single fallback curve is wrong for 7 of
    //   the 8 distinct curves the 32 stock levels carry.
    if (look_enabled == 0.0f) return float4(scene, 1.0f);

    float3 c = max(exp2(exposure_ev) * scene, 1e-4f);   // :the engine's `c = max(exp2(ev)*scene, 1e-4)`
    if (bloom_magnitude > 1.1920929e-7f) {             // :474-476
        float2 size, map_size;
        hdr_source.GetDimensions(size.x, size.y);
        bloom_map.GetDimensions(map_size.x, map_size.y);
        const float2 uv = i.pos.xy / size;              // :435-441, SV_Position x k_inverse_rt_size
        const float2 last_centre = (floor(map_size) - 0.5f) / map_size;   // :479-489
        c += bloom_magnitude * bloom_map.Sample(linear_clamp, min(uv, last_centre)).rgb;   // :490-499
    }
    c = saturate(hable(c) / hable_denominator);         // :550

    const float luma = dot(c, kLuma);                   // :553
    const float sum  = max(c.r + c.g + c.b, 1e-4f);     // :560-561
    const float selw = saturate(dot(c / sum, saturation_levels));   // :565-566
    const float satF = 1.0f + selw * (saturation - 1.0f);           // :567-569
    c = (c - luma) * satF + luma;                       // :570-578

    c = c * screen_tint;                                // :582-584

    const float gl = dot(sqrt(c), kLuma);               // :585-588  gamma 2.0, NOT sRGB
    const float ck = offset_center;                     // :590
    const float wLow  = 1.0f - saturate(gl / ck);
    const float wHigh = min(max(gl - ck, 0.0f), 1.0f - ck) / (1.0f - ck);
    const float wMid  = saturate(gl / ck) - wHigh;
    c = saturate(c + offset_low * wLow + offset_mid * wMid + offset_high * wHigh);   // :592-631

    // Set on 3 of 32 levels, `mpl_arena_a` among them — which is the level every parity capture in
    // this repo uses, so dropping it would be wrong on exactly the frame everyone looks at.
    if (preserve_luminance != 0.0f) {                   // :632-635
        c *= gl / dot(sqrt(c), kLuma);                  // :636-645
    }
    return float4(c, 1.0f);                             // :907-910  LINEAR
}
