// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// The volume-lit static template of body 2c0d9001f8 (G-LIT-DECAL-LM-VOL-2T, 24 PSs that differ only in their
// SGShaderInputs layout): ps_266DC02F8BB05FF9_e000_30a4dfcde553.ll, cited bare. Its terms and engine inputs are
// inputs_volume_lit.hlsli's and inputs_volume.hlsli's; the oracle serves them from oracle_model_volume_static.py,
// whose harness defines BP_ORACLE_VOLUME_STATIC (other models' harnesses lack the accessors this calls).
#if !defined(BP_ORACLE) || defined(BP_ORACLE_VOLUME_STATIC)

// sps_lm_static_detail's surface (8C71's composite surface and detail normal, the wave map at uv / 2; :734-1880 are
// 89ef's :696-1842) lit by the draw's irradiance volume instead of its lightmap. The volume's diffuse lobes, unoccluded
// by AO0 (unlike the dynamic template), and its SH specular on the vertex frame take the place of the 5-basis lightmap
// and its SG specular; the AO0/AO1 ray occlusion still gates the probe. lightshadow occludes the clustered lights
// (PunOcc's place, :2678, :3034), dirshadow the volume's directional light (DirOcc's, :3936-3960). The clustered
// decals are not modelled (their edits to the surface, :734-1880, as in sps_lm_static_detail).
// Its statics are the level table's volume-lit entries (resource_map models, actor_set rows): the engine queries one
// volume per entry at the union of its instances' spheres and binds it to the entry's draws (volume_scene.hpp).
// k 0 = composite_diffuse, 1 = composite_specular, 2 = composite_components, 3 = composite_normals,
// 4 = cmn_variation_paint_a_wave_nml.
float4 sps_vol_static_lit_emissive(VSOut i, BplFrame f, BplSurface s, float3 emissive);
float4 sps_vol_static_lit(VSOut i, BplFrame f, BplSurface s) {
    return sps_vol_static_lit_emissive(i, f, s, float3(0.0f, 0.0f, 0.0f));
}
float4 sps_vol_static_detail(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    return sps_vol_static_lit(i, f, bpl_composite_surface(i, p, bpl_detail_normal(f, bp_tex(p, 3u, i.uv).rg, bp_tex(p, 4u, i.uv * 0.5f).rg)));
}
// The cutout permutation (ps_3414FCC6BDFA444F_e000_b0770a370c50.ll): alpha = diffuse.a, discard !(a > 1e-4); no
// SV_Target1.
float4 sps_vol_static_detail_cutout(VSOut i, MaterialPass p) {
    const float a = bp_tex(p, 0u, i.uv).a;
    if (a <= 9.99999975e-05f) discard;   // fcmp ugt: NaN keeps the pixel
    return float4(sps_vol_static_detail(i, p).rgb, max(a, 0.0f));
}
// `emissive` is the surface's own (5e1ea706d7's glow), added after the probe where 2c0d adds its decals' zero emissive
// (ps_E325624CF6336D05_e000_7a3f19ac59e9.ll:4226-4232).
float4 sps_vol_static_lit_emissive(VSOut i, BplFrame f, BplSurface s, float3 emissive) {
    const float rough = max(s.rough, 0.00100000005f);
    const float3 r = -f.v - 2.0f * dot(-f.v, s.n) * s.n;
    float a0;
    const float occ = bpl_spec_occlusion_at(f, r, spv_lightuv(i), a0);
    const float4 sg = bpl_sgopts();   // :1881-1901, the volume's share of the specular
    const float cutoff = saturate(sg.x - sg.y);
    const float w_spec = (rough < sg.x && rough > cutoff) ? 1.0f - (sg.x - rough) / sg.y : (rough > cutoff ? 1.0f : 0.0f);

    const SpvVolume vol = spv_volume(i);                       // :1902-1983
    const float2 shadows = spv_volume_shadows(i, vol.uvw);     // :1984-1988
    float3 l[3];
    [unroll] for (uint d = 0u; d < 3u; ++d)
        l[d] = mad(kSpvLobeDirs[d].z, f.n0, mad(kSpvLobeDirs[d].y, f.b, kSpvLobeDirs[d].x * f.t));
    const float3 to_eye = camera_pos - i.world;
    const float3 v = to_eye * rsqrt(dot(to_eye, to_eye));
    const float spec_gate = saturate(dot(s.spec, float3(333.0f, 333.0f, 333.0f)));
    const float3 spec = spv_volume_spec(vol, l, s.n, v, s.spec, spec_gate, rough) * w_spec;   // :2106-2272

    const float3 probe = bpl_probe(i, f, s, occ, w_spec);                     // :2277-2503
    const float3 lights = bpl_punctual_lights(i, s, camera_pos, shadows.y);   // :2504-3329, NOT oracle-checked
    const float3 dir = spv_volume_dir_light(i, s, shadows.x);                 // :3330-4131
    const float3 diffuse = s.metal_keep * 0.318309873f * (1.0f - s.spec_a) * s.albedo * s.cavity *
                           spv_volume_diffuse(vol, s.n) * spv_world_ambient_irradiance();   // :1991-2105, :4136-4159
    const float3 c = probe + bp_emissive(emissive) + lights + dir +(diffuse + spec) * spv_ggx_irradiance_intensity();   // :4151-4164
    return float4(max(bpl_perframe_fog(c, f.dist, i.world.y), 0.0f), 1.0f);
}

#endif
