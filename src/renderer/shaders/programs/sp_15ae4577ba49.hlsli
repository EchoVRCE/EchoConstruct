// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=15ae4577ba49 fn=sp_15ae4577ba49
// @slots 15,16,14
// @oracle set=83A19507C8EB70D4 element=0 model=vlit live=1
#include "body_decal.hlsli"
// ps_83A19507C8EB70D4_e000_15ae4577ba49.ll, fission's outer shell (scene mesh-list rows behind the glass): 71178bbd4d31's
// colour swatch (:723-800, albedo scaled per channel) with a constant emissive, under the clustered decals, lit with no
// ambient diffuse, no SG specular and no fog: the probe on the AO0/AO1 specular occlusion, the clustered lights and the
// mesh-list directional light (the SSAO prepass off its cascades, as the swatch), neither occluded by DirOcc or PunOcc,
// which the PS does not bind (:1700-3530). k 0 = colour, 1 = specular, 2 = normals.
float4 sp_15ae4577ba49(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    const float3 c = bp_tex(p, 0u, i.uv).rgb * i.vtxcol;
    const float3 sm = bp_tex(p, 1u, i.uv).rgb * float3(8.13736369e-06f, 7.99898226e-06f, 8.13736369e-06f);
    const float2 ssao = spv_ssao(i);
    SpvSurface s;
    s.n = bpl_mapped_normal(f, bp_tex(p, 2u, i.uv).rg);
    s.emissive = float3(0.00153880718f, 0.00198149611f, 0.00231035077f);
    s.ao = ssao.x;
    s.rough = 0.95599997f;
    s.spec_level = 0.00820000004f;
    s.f0 = (sm - sm * c) * 0.119999997f + sm * c;
    s.albedo = c * float3(0.0307134967f, 0.0382042751f, 0.0437351838f);
    s = spv_decals(i, s, f.n0);
    BplSurface b;
    b.albedo = s.albedo;
    b.spec = s.f0;
    b.spec_a = s.spec_level;
    b.rough = s.rough;
    b.cavity = s.ao;
    b.metal_keep = 1.0f;
    b.n = s.n;

    const float3 r = -f.v - 2.0f * dot(-f.v, b.n) * b.n;
    float a0;
    const float occ = bpl_spec_occlusion_at(f, r, spv_lightuv(i), a0);
    const float3 probe = bpl_probe(i, f, b, occ * ssao.y, 0.0f);
    const float3 lights = bpl_punctual_lights(i, b, camera_pos, 1.0f);
    float3 dir = float3(0.0f, 0.0f, 0.0f);
    if (sps_has_primary()) {
        const RuntimeLight l = sps_primary_light();
        if (!rt_masked_out(l, RT_LIGHTS_STATIC, i.lpidx) && rt_dirlight_mask_reaches(i.dlmask, sps_primary_slot())) {
            const bool cascaded = sps_primary_cascaded();
            const float shadow = cascaded ? sps_primary_cascade_shadow(i, 1.0f) : rt_unshadowed_primary(l, 1.0f);
            dir = bpl_dir_light_shade_ao(i, b, camera_pos, l, shadow, cascaded ? float2(1.0f, 1.0f) : ssao);
        }
    }
    return float4(max(bp_emissive(s.emissive) + probe + lights + dir, 0.0f), 1.0f);
}
