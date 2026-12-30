// NOTICE: parts of this file are adapted from, or describe, Echo VR's shaders, solely for interoperability (an
// accurate material preview). They are not original EchoConstruct work and this file is excluded from
// EchoConstruct's MIT licence. All rights belong to their respective owners (Echo VR's developer and publisher); no
// ownership is claimed, EchoConstruct is not affiliated with or endorsed by them, and the adapted parts will be
// removed on a rights holder's request. See NOTICE and LICENSE.
// Dyson's two-target backdrop PSs (element 0): an emissive surface, the clustered decal loop, then the
// engine's fog, with alpha 1. The preview has no decal buffer and the fog ramp is the engine's default
// (no located writer), so both leave the emissive as it is; target 1 (the screen-space motion) is not drawn.

// ps_36801F0E2272D513_e000_b5875b722cb6.ll:546-571, 1041-1046, 1090-1093: the enclosing sphere. k 0 = base_emi,
// 1 = gradient_emi (sampled at v * 25).
float4 bp_36801F0E2272D513(VSOut i, MaterialPass p) {
    const float3 base = bp_tex(p, 0u, i.uv).rgb;
    const float3 gradient = bp_tex(p, 1u, float2(i.uv.x, i.uv.y * 25.0f)).rgb;
    const float3 rgb = i.vtxcol * float3(0.824030042f, 0.894332886f, 1.09392071f) * base
                     + gradient * float3(0.859739363f, 1.22994423f, 1.5f) * (saturate(i.blend.x) * 0.50999999f);
    return float4(max(rgb, 0.0f), 1.0f);
}

// ps_678F33F3E29C70AD_e000_78c6f8351263.ll:552-554, 1083-1085, 1129-1132: COLOR x 5.
float4 bp_678F33F3E29C70AD(VSOut i, MaterialPass p) {
    return float4(max(i.vtxcol * 5.0f, 0.0f), 1.0f);
}

// ps_40E0C1DCE4B10BDB_e000_6f624a183c17.ll:547-582, 1111-1113: COLOR x a tint plus a view rim,
// clamp(|0.195 (1 - V.N)|^0.703, 0, 1) x a second tint.
float4 bp_40E0C1DCE4B10BDB(VSOut i, MaterialPass p) {
    const float3 v = normalize(camera_pos - i.world);
    const float3 n = i.normal * rsqrt(dot(i.normal, i.normal));
    const float rim = min(max(exp2(log2(abs((1.0f - dot(v, n)) * 0.194999993f)) * 0.703000009f), 0.0f), 1.0f);
    const float3 rgb = i.vtxcol * float3(0.659224033f, 0.147998139f, 0.20835954f) + rim * float3(0.453456134f, 0.20109576f, 0.204710543f);
    return float4(max(rgb, 0.0f), 1.0f);
}
