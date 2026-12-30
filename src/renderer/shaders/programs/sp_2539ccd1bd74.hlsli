// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=2539ccd1bd74 fn=sp_2539ccd1bd74
// @slots 27
// @oracle set=50737A826CBDD785 element=0 model=static live=1
// fabd4bb34511's lighting on a one-map surface (ps_50737A826CBDD785_e000_2539ccd1bd74.ll:735-756): no normal map
// (the vertex normal), base = COLOR.rgb x 0.5356 x k 0, albedo = 0.5917 base, spec = lerp(0.00853, 0.0316, base),
// spec_a 0.144, roughness 0.6325, no components map (cavity and metal_keep 1; decal-loop phis :846-858).
// The SSAO prepass taps (:757-772, k_enable_prepass) stay 1: the preview has no prepass, nor does the oracle.
#include "body_lm_static_layers.hlsli"
float4 sp_2539ccd1bd74(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    const float3 base = i.vtxcol * 0.535641372f * bp_tex(p, 0u, i.uv).rgb;
    BplSurface s;
    s.albedo = base * 0.591683865f;
    s.spec = 0.00853493437f - base * 0.00853493437f + base * 0.0316108651f;
    s.spec_a = 0.143999994f;
    s.rough = 0.632499993f;
    s.cavity = 1.0f;
    s.metal_keep = 1.0f;
    s.n = f.n0;
    return bpl_composite_lit(i, f, s, float3(0.0f, 0.0f, 0.0f), sps_dir_light(i, s, camera_pos, bpl_dir_occ(i)));
}
