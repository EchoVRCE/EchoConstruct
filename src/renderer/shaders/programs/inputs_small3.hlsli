// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// Shared bodies of the small W03 programs (model=small3). They read no engine input beyond the backdrop accessors.

// G-LIT-MP-1T (ps_18A7531B387167A7_e000_797fc3ad72d7.ll:442-578): layer 0 contributes only its map's alpha; layer 1
// is COLOR.rgb * k * layer1_emissive_intensity, weighted by BLEND.x, then the perframe fog at the eye distance.
float4 spu3_emissive_fog(VSOut i, MaterialPass p, float3 k) {
    const float a0 = saturate(bpu_pow22(bp_tex(p, 0u, i.uv).a));
    const float m = saturate(i.blend.x);
    const float3 c = ((i.vtxcol * k) * bp_matparam(p, 0u)) * m;
    const float a = (1.0f - m) * a0 + m * saturate(i.vtxalpha);
    if (a <= 9.99999975e-05f) discard;   // fcmp ugt: NaN keeps the pixel
    return bpu_out(bpl_perframe_fog(bp_emissive(c), length(camera_pos - i.world), i.world.y), a);
}

// G-LIT-DECAL-REFL-2T (ps_FE228101FD79700F_e000_78c6f8351263.ll:556-557, 1083-1132): COLOR.rgb * k, fogged, alpha 1.
// The clustered-decal loop between, the only writer of the emissive besides COLOR, is skipped when
// k_max_decals_per_cluster is 0: the preview's value, as it has no decal buffer. SV_Target1 (velocity) is not modelled.
float4 spu3_vertex_emissive_fog(VSOut i, float3 k) {
    return float4(max(bpl_perframe_fog(bp_emissive(i.vtxcol * k), length(camera_pos - i.world), i.world.y), 0.0f), 1.0f);
}
