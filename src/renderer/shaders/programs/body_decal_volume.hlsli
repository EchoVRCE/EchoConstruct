// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// Body of the G-LIT-DECAL-VOL-REFL-2T PSs (ps_7521A42FC7447719_e000_ed2bce7138c6.ll line numbers): a constant
// surface (albedo 0, F0 0, roughness sqrt(0.2)) that only the clustered decals overwrite, lit by the irradiance
// volume's diffuse and three-lobe specular, plus the PS's emissive, fogged. Included by their modules. The decal,
// volume and specular terms are inputs_volume_lit.hlsli's.
#ifndef SPB_DECAL_VOLUME
#define SPB_DECAL_VOLUME

float4 spb_decal_volume(VSOut i, float3 emissive) {
    const float3 n0 = i.normal * rsqrt(dot(i.normal, i.normal));
    const float2 ssao = spv_ssao(i);
    SpvSurface s;
    s.n = n0;
    s.emissive = emissive;
    s.ao = ssao.x;
    s.rough = 0.44721359f;
    s.spec_level = 0.0f;
    s.f0 = float3(0.0f, 0.0f, 0.0f);
    s.albedo = float3(0.0f, 0.0f, 0.0f);
    s = spv_decals(i, s, n0);

    // :1031-1046, the share of the specular the roughness leaves to the volume (the composite template's SG split).
    const float4 sg = bpl_sgopts();
    const float rough = max(s.rough, 0.00100000005f);
    const float cutoff = saturate(sg.x - sg.y);
    const float w_spec = (rough < sg.x && rough > cutoff) ? 1.0f - (sg.x - rough) / sg.y : (rough > cutoff ? 1.0f : 0.0f);

    // :1047-1126, the four k_irradiance taps; :1129-1239, their diffuse lobes.
    const SpvVolume vol = spv_volume(i);
    const float3 e = spv_volume_diffuse(vol, s.n) * 0.318309873f;

    // :1240-1383, the specular along three fixed lobes bent by the vertex normal.
    float3 l[3];
    [unroll] for (uint d = 0u; d < 3u; ++d)
        l[d] = float3(kSpvLobeDirs[d].z * n0.x + kSpvLobeDirs[d].x, kSpvLobeDirs[d].z * n0.y + kSpvLobeDirs[d].y,
                      kSpvLobeDirs[d].z * n0.z);
    const float3 to_eye = camera_pos - i.world;
    const float3 v = to_eye * rsqrt(dot(to_eye, to_eye));
    const float spec_gate = saturate(dot(s.f0, float3(333.0f, 333.0f, 333.0f))) * ssao.y;
    const float3 spec = spv_volume_spec(vol, l, s.n, v, s.f0, spec_gate, rough);

    // :1384-1412
    const float3 diffuse = s.albedo * (1.0f - s.spec_level) * s.ao * e * spv_world_ambient_irradiance();
    const float3 c = (diffuse + spec * w_spec) * spv_ggx_irradiance_intensity() + bp_emissive(s.emissive);
    return float4(max(bpl_perframe_fog(c, sqrt(dot(to_eye, to_eye)), i.world.y), 0.0f), 1.0f);
}

#endif
