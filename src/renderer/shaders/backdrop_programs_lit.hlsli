// NOTICE: parts of this file are adapted from, or describe, Echo VR's shaders, solely for interoperability (an
// accurate material preview). They are not original EchoConstruct work and this file is excluded from
// EchoConstruct's MIT licence. All rights belong to their respective owners (Echo VR's developer and publisher); no
// ownership is claimed, EchoConstruct is not affiliated with or endorsed by them, and the adapted parts will be
// removed on a rights holder's request. See NOTICE and LICENSE.
// Dyson's lit class -1 backdrop PSs (element 0), one bp_<shaderset> each, from the stock DXIL
// r6r3/ps_<shaderset>_e000_<hash>.ll. Each returns SV_Target0 with every lighting input at the preview's
// no-placement value: black lightmap, reflectioncb = 0 (no clustered or level directional light, probe 0 treated
// as no probe), fog ramp 0, empty decal clusters. What is left is each PS's unlit term, clamps, alpha and discard.
// The engine binds more than that: the level's probes and directional lights reach every mesh-list draw, and a row
// whose CGMeshData+132 names a lightmap page gets it with LIGHTUV.xy = TEXCOORD4 (DYSON_BACKDROP.md Round 2), so
// the lighting terms these functions drop are not zero in the game.
// The stock's SV_Target1 (velocity) is not modelled. Beyond bp_tex, camera_pos and bp_matparam, nothing is read.

// Saturate, Log, * 2.2, Exp: the stock's sRGB curve (no trailing saturate).
float bpl_pow22(float x) { return exp2(log2(saturate(x)) * 2.20000005f); }
float3 bpl_pow22(float3 x) { return exp2(log2(saturate(x)) * 2.20000005f); }
// FMax(FMax(rgb, 0), 0), FMin 11000; FMax(alpha, 0).
float4 bpl_out(float3 rgb, float a) { return float4(min(max(max(rgb, 0.0f), 0.0f), 11000.0f), max(a, 0.0f)); }
// Every term of target 0 is a lighting, probe, decal or fog term: rgb folds to 0, alpha is the constant 1.
float4 bpl_black() { return float4(0.0f, 0.0f, 0.0f, 1.0f); }

// The lit composite template (17D1, 8C71), transcribed from ps_17D17596ACE3179D_e000_f12ca0fd593b.ll; 8C71 differs
// only in its detail normal. Its engine inputs come through the bpl_ accessors below, so the oracle harness
// (BP_ORACLE) can serve them; a mesh-list draw's VSOut carries LIGHTUV = TEXCOORD4 with LIGHTSET =
// k_lightmap_index (-1: no page, the engine's default record, `bpl_lm_default`), PROBE = k_probe_index and LPIDX = probe |
// k_dirlight_mask << 8 | k_light_mask << 16. The decal clusters are empty: the decal term and its edits to the
// surface are not modelled.
#ifndef BP_ORACLE
// Map slots, in bpl_lm_sample's order: GI, DirOcc, PunOcc, AO0, AO1.
bool bpl_lm_bound(uint slot) {
    if (slot == 1u) return (rt_occlusion_bound & 1u) != 0u;
    if (slot == 2u) return (rt_occlusion_bound & 2u) != 0u;
    if (slot >= 3u) return (rt_occlusion_bound & 4u) != 0u;
    return true;
}
float4 bpl_lm_sample(uint slot, float3 uvw) {
    if (slot == 0u) return gi_lightmap.SampleLevel(lightmap_sampler, uvw, 0);
    if (slot == 1u) return dir_occ_map.SampleLevel(lightmap_sampler, uvw, 0).xxxx;
    if (slot == 2u) return pun_occ_map.SampleLevel(lightmap_sampler, uvw, 0).xxxx;
    if (slot == 3u) return ao0_map.SampleLevel(lightmap_sampler, uvw, 0);
    return ao1_map.SampleLevel(lightmap_sampler, uvw, 0);
}
float3 bpl_probe_sample(uint probe, float3 dir, float lod) {
    return probe_cubes.SampleLevel(lightmap_sampler, float4(dir, float(probe)), lod).rgb;
}
ProbeBoxRecord bpl_probe_box(uint probe) { return probe_boxes[probe]; }
uint bpl_probe_count() { return probe_count; }
// k_sgopts (perframecb @848): sg_rough_cutoff, cubemap_offset, sg_sharpness, sg_ambient_spec (the look's ambient
// +48..+60, written in that order [I for .zw]).
float4 bpl_sgopts() { return float4(sgopts, sg_sharpness, sg_ambient_spec); }
// A backdrop row's k_dirlight_mask is not traced [I]: its record carries 0xFF (every slot, as the static path
// reads LPIDX), which this template takes as the level's primary directional-light slot.
uint bpl_dirlight_slot(VSOut i) {
    const uint dl = (i.lpidx >> 8) & 0xFFu;
    return dl == 0xFFu && rt_primary_slot != RT_DIR_SLOT_ANY ? rt_primary_slot : dl & 0x7Fu;
}
float3 bpl_world_ambient() { return world_ambient; }
float3 bpl_world_ambient_spec() { return world_ambient_spec; }
float bpl_fog_density() { return fog_density; }
uint bpl_level_slots() { return rt_level_slots; }
RuntimeLight bpl_level_light(uint slot) { return runtime_lights[rt_light_count + slot]; }
uint bpl_punctual_begin() { return rt_primary_count; }
uint bpl_punctual_end() { return rt_light_count; }
RuntimeLight bpl_light(uint j) { return runtime_lights[j]; }
#endif

// A draw without a page binds the renderer's default record (renderer+5552), 1x1 maps:
// gi_lightmap_default 0; ao0/ao1_lightmap_default the halves of (sqrt(2 pi), 0, 0, 0), truncated, ao0 = (h0, h1),
// ao1 = (h2, h3); baked_shadow_map_default (DirOcc, PunOcc) all-ones bits, R16_UNORM = 1. Only .xy of the AO maps
// and .x of the occlusion maps are read.
float4 bpl_lm_default(uint slot) {
    if (slot == 1u || slot == 2u) return float4(1.0f, 1.0f, 1.0f, 1.0f);
    if (slot == 3u) return float4(2.505859375f, 0.0f, 0.0f, 0.0f);
    return float4(0.0f, 0.0f, 0.0f, 0.0f);
}

// Lightmap-family taps at LIGHTUV: a draw without a page reads the default record; a map the level leaves unbound
// reads `unbound`, as the static path's occlusion does.
float4 bpl_lm(VSOut i, uint slot, float slice, float4 unbound) {
    if (i.lightset < 0) return bpl_lm_default(slot);
    if (!bpl_lm_bound(slot)) return unbound;
    return bpl_lm_sample(slot, float3(i.lightuv, slice));
}

struct BplSurface {
    float3 albedo;       // layer0_composite_diffuse.rgb
    float3 spec;         // specular.rgb * specular.a
    float  spec_a;       // specular.a
    float  rough;        // components.x
    float  cavity;       // components.y
    float  metal_keep;   // saturate(1 - components.z)
    float3 n;            // the mapped world normal
};

struct BplFrame {
    float3 t, b, n0;   // normalized TANGENT, cross(N, T) * T.w, normalized NORMALWS
    float3 v;          // (eye - world) / dist
    float  dist;
};

// :672-714
BplFrame bpl_frame(VSOut i) {
    BplFrame f;
    const float3 to_eye = camera_pos - i.world;
    f.dist = sqrt(dot(to_eye, to_eye));
    f.v = to_eye / f.dist;
    f.n0 = i.normal * rsqrt(dot(i.normal, i.normal));
    f.t = i.tangent.xyz * rsqrt(dot(i.tangent.xyz, i.tangent.xyz));
    f.b = cross(f.n0, f.t) * i.tangent.w;
    return f;
}

float2 bpl_unpack_xy(float2 rg) { return rg * 2.0f - 1.0f; }
float bpl_unpack_z(float2 xy) { return sqrt(saturate(1.0f - xy.y * xy.y - xy.x * xy.x)); }

// :715-745. The tangent-space normal map on the vertex frame.
float3 bpl_mapped_normal(BplFrame f, float2 rg) {
    const float2 xy = bpl_unpack_xy(rg);
    const float3 n = xy.y * f.b + bpl_unpack_z(xy) * f.n0 + xy.x * f.t;
    return n * rsqrt(dot(n, n));
}

// ps_2226DFF7717FA78F_e000_095cd9cdc9c9.ll:791-823. The map's normal scaled toward +Z: lerp((0, 0, 1), n, strength),
// with xy taken from the raw rg as rg x 2 strength - strength.
float3 bpl_mapped_normal_k(BplFrame f, float2 rg, float strength) {
    const float2 xy = rg * (2.0f * strength) - strength;
    const float z = (bpl_unpack_z(bpl_unpack_xy(rg)) - 1.0f) * strength + 1.0f;
    const float3 n = xy.y * f.b + z * f.n0 + xy.x * f.t;
    return n * rsqrt(dot(n, n));
}

// ps_8C71922C9C898B99_e000_a91703f7b848.ll:205-292. A detail normal (map at uv / 2, scaled to 0.1 x 0.1 x 0.05
// around +Z) turned by the rotation that takes +Z to the base normal, in tangent space (x along T, y B, z N).
// `strength` is 0.05 in the composite templates, 0.03 in f227ddb871.
float3 bpl_detail_ts_k(float2 base_rg, float2 detail_rg, float strength) {
    const float2 bxy = bpl_unpack_xy(base_rg);
    const float3 base = float3(bxy, bpl_unpack_z(bxy));
    const float2 dxy = bpl_unpack_xy(detail_rg);
    const float3 d = float3(detail_rg * (2.0f * strength) - strength, (bpl_unpack_z(dxy) - 1.0f) * strength + 1.0f);
    const float s = sqrt((base.z + 1.0f) * 2.0f);
    const float2 q = float2(-base.y, base.x) / s;
    const float w = (base.z + 1.0f) / s;
    const float k = w * w - dot(q, q);
    const float qd = dot(q, d.xy);
    const float3 r = float3(2.0f * q.x * qd + q.y * d.z * 2.0f * w + k * d.x,
                            2.0f * q.y * qd - q.x * d.z * 2.0f * w + k * d.y,
                            k * d.z + 2.0f * w * (q.x * d.y - q.y * d.x));
    return r;
}

// The detail normal on the vertex frame.
float3 bpl_detail_ts(float2 base_rg, float2 detail_rg) { return bpl_detail_ts_k(base_rg, detail_rg, 0.0500000007f); }

float3 bpl_detail_normal_k(BplFrame f, float2 base_rg, float2 detail_rg, float strength) {
    const float3 r = bpl_detail_ts_k(base_rg, detail_rg, strength);
    const float3 n = r.y * f.b + r.z * f.n0 + r.x * f.t;
    return n * rsqrt(dot(n, n));
}

float3 bpl_detail_normal(BplFrame f, float2 base_rg, float2 detail_rg) {
    const float3 r = bpl_detail_ts(base_rg, detail_rg);
    const float3 n = r.y * f.b + r.z * f.n0 + r.x * f.t;
    return n * rsqrt(dot(n, n));
}

// Schlick's (1 - x)^5 as the shader computes it.
float bpl_pow5(float x) { return exp2(log2(1.0f - x) * 5.0f); }

// :2698-2793, and the clustered lights' copies (:1180-1211, :2940-2971): one light's diffuse and GGX lobe, the
// caller multiplying by saturate(N.L). The diffuse keeps what the specular's Fresnel at specular.a leaves. `ao` scales
// the diffuse (x) and specular (y): the SSAO prepass's occlusion in the volume-lit swatch template, else 1.
float3 bpl_light_brdf_ao(BplSurface s, float3 v, float3 l, uint flags, float2 ao) {
    const float3 h = normalize(v + l);
    const float fp = bpl_pow5(saturate(dot(l, h)));
    const float3 f = (fp * (1.0f - s.spec) + s.spec) * saturate(dot(s.spec, float3(333.0f, 333.0f, 333.0f)));
    float3 c = float3(0.0f, 0.0f, 0.0f);
    if ((flags & RT_DIFFUSE) != 0u)
        c = s.albedo * 0.318309873f * ao.x * (1.0f - (fp * (1.0f - s.spec_a) + s.spec_a) * saturate(s.spec_a * 1000.0f));
    if ((flags & RT_SPECULAR) != 0u) {
        const float r2 = max(s.rough, 0.00100000005f) * max(s.rough, 0.00100000005f);
        const float a2 = r2 * r2;
        const float ndh = saturate(dot(s.n, h));
        const float ndl = saturate(dot(s.n, l));
        const float ndv = saturate(dot(s.n, v));
        const float t = ndh * ndh * (a2 - 1.0f) + 1.0f;
        const float d = a2 / (t * t * 3.14159274f);
        const float k = (r2 * 0.5f + 0.5f) * (r2 * 0.5f + 0.5f);
        const float gl = 1.0f / (sqrt(ndl * ndl * (1.0f - k) + k) + ndl);
        const float gv = 1.0f / (sqrt(ndv * ndv * (1.0f - k) + k) + ndv);
        c += f * ao.y * (gl * d * gv);
    }
    return c;
}
// `spec_scale` scales the specular lobe. A separate helper, or a direct bpl_light_brdf_ao call, reorders the DXIL of
// existing programs.
float3 bpl_light_brdf(BplSurface s, float3 v, float3 l, uint flags, float spec_scale = 1.0f) {
    return bpl_light_brdf_ao(s, v, l, flags, float2(1.0f, spec_scale));
}

// :2698-2797. A directional light that passed its gates: colour * shadow, the eye-distance fog where flag 0x4 asks,
// the BRDF where N.L > 0.
float3 bpl_dir_light_shade_ao(VSOut i, BplSurface s, float3 eye, RuntimeLight l, float shadow, float2 ao) {
    const float3 colour = l.colour * shadow;
    const float fog = (l.flags & RT_FOG) != 0u ? exp2(bpl_fog_density() * -1.44269502f * length(eye - i.world)) : 1.0f;
    const float ndl = dot(l.pos, s.n);
    if (!(ndl > 0.0f)) return float3(0.0f, 0.0f, 0.0f);
    const float3 v = normalize(eye - i.world);
    return colour * fog * (saturate(ndl) * bpl_light_brdf_ao(s, v, l.pos, l.flags, ao));
}
float3 bpl_dir_light_shade(VSOut i, BplSurface s, float3 eye, RuntimeLight l, float shadow) {
    return bpl_dir_light_shade_ao(i, s, eye, l, shadow, float2(1.0f, 1.0f));
}

// :2620-2797. The level directional-light table's entry k_dirlight_mask & ~0x80 (no primary-light path), gated
// by flag 0x8 and the light mask; DirOcc where flag 0x80 asks, the eye-distance fog where flag 0x4 does.
float3 bpl_level_dir_light(VSOut i, BplSurface s, float3 eye, float dir_occ) {
    const uint slot = bpl_dirlight_slot(i);
    if (slot >= bpl_level_slots()) return float3(0.0f, 0.0f, 0.0f);
    const RuntimeLight l = bpl_level_light(slot);
    if ((l.flags & RT_LIGHTS_STATIC) == 0u || ((l.flags >> 16) & (i.lpidx >> 16)) == 0u) return float3(0.0f, 0.0f, 0.0f);
    return bpl_dir_light_shade(i, s, eye, l, (l.flags & RT_DIR_OCC) != 0u ? dir_occ : 1.0f);
}

// :1876-2615, NOT oracle-checked (the oracle's clusters are empty): the clustered point and spot lights through
// the runtime lights' radiance (runtime_direct_term.hlsli), each with this template's BRDF. `gate` is the light
// class flag the PS tests: 0x8, or 0x10 for the translucent volume-lit bodies. `spec_scale` scales each light's
// specular lobe (e490c79084a7: 1 + sat(BLEND.x)).
float3 bpl_punctual_lights(VSOut i, BplSurface s, float3 eye, float pun_occ, uint gate = RT_LIGHTS_STATIC,
                           float spec_scale = 1.0f) {
    float3 sum = float3(0.0f, 0.0f, 0.0f);
    for (uint j = bpl_punctual_begin(); j < bpl_punctual_end(); ++j) {
        const RuntimeLight l = bpl_light(j);
        if (rt_masked_out(l, gate, i.lpidx)) continue;
        float3 radiance, l_dir;
        const float occ = (l.flags & RT_PUNCTUAL_OCC) != 0u ? pun_occ : 1.0f;
        if (!rt_punctual_radiance(l, i.world, occ, eye, bpl_fog_density(), radiance, l_dir)) continue;
        const float ndl = dot(l_dir, s.n);
        if (ndl > 0.0f)
            sum += radiance * (saturate(ndl) * bpl_light_brdf(s, normalize(eye - i.world), l_dir, l.flags, spec_scale));
    }
    return sum;
}

// efcdbd038268's anisotropic GGX D (:3260-3297, one copy per light loop): T = aniso.xyz unnormalized as the stock
// has it, B = normalize(cross(n, T)) (the stock's x TANGENT.w drops out of the square), roughness `at` along T and
// at + (1 - at) x aniso.w across it. The stock takes this branch when any lane of the wave has aniso.w > 0.
float bpl_aniso_ggx_d(float3 n, float3 h, float4 aniso, float at) {
    const float3 b = normalize(cross(n, aniso.xyz));
    const float ab = (1.0f - at) * aniso.w + at;
    const float th = dot(aniso.xyz, h);
    const float bh = dot(b, h);
    const float ndh = saturate(dot(n, h));
    const float q = th * th / (at * at) + ndh * ndh + bh * bh / (ab * ab);
    return 1.0f / (q * q * (at * 3.14159274f * ab));
}

// efcdbd038268's anisotropic tangent and strength (:1033-1063, :2037-2045): the k 4 map at UV and `slice`, its
// rgb x 2 valid - 1 normalized, turned by sincos(rotation) where rotation > 0 and taken out of the vertex frame; the strength is
// anisotropyscale x valid x the map's alpha. `at` is SAnisotropicParams' offset (enabled is not read).
float4 bpl_aniso_k4(VSOut i, MaterialPass p, float valid, float slice, uint at) {
    const float4 map = bp_tex_array(p, 4u, i.uv, slice);
    const float3 d = normalize(map.rgb * (valid * 2.0f) - 1.0f);
    const float rotation = bp_matparam(p, at + 8u);
    float2 xy = d.xy;
    if (rotation > 0.0f) {
        float sn, cs;
        sincos(rotation, sn, cs);
        xy = float2(cs * d.x - sn * d.y, sn * d.x + cs * d.y);
    }
    const float3 b_raw = cross(i.normal, i.tangent.xyz) * i.tangent.w;
    return float4(xy.x * i.tangent.xyz + xy.y * b_raw + d.z * i.normal, bp_matparam(p, at + 4u) * valid * map.a);
}
// :2669-2713, the probe's reflection about the anisotropic bent normal: the tangent made orthogonal to the vertex
// normal, the normal that it and the view span, lerped from n by the strength.
float3 bpl_aniso_bent_reflection(VSOut i, float3 v, float3 n, float4 aniso) {
    const float3 n0 = normalize(i.normal);
    const float3 t = normalize(aniso.xyz - dot(aniso.xyz, n0) * n0);
    const float3 bent = (normalize(cross(cross(-v, t), t)) - n) * aniso.w + n;
    return -v - 2.0f * dot(-v, bent) * bent;
}

// bpl_light_brdf_ao, bpl_dir_light_shade_ao and bpl_punctual_lights with bpl_aniso_ggx_d in place of GGX's D where
// aniso.w > 0; aniso = (anisotropic tangent, strength). Copies: an extra argument on the originals reorders the
// DXIL of the volume-decal programs.
float3 bpl_light_brdf_aniso(BplSurface s, float3 v, float3 l, uint flags, float2 ao, float4 aniso) {
    const float3 h = normalize(v + l);
    const float fp = bpl_pow5(saturate(dot(l, h)));
    const float3 f = (fp * (1.0f - s.spec) + s.spec) * saturate(dot(s.spec, float3(333.0f, 333.0f, 333.0f)));
    float3 c = float3(0.0f, 0.0f, 0.0f);
    if ((flags & RT_DIFFUSE) != 0u)
        c = s.albedo * 0.318309873f * ao.x * (1.0f - (fp * (1.0f - s.spec_a) + s.spec_a) * saturate(s.spec_a * 1000.0f));
    if ((flags & RT_SPECULAR) != 0u) {
        const float r2 = max(s.rough, 0.00100000005f) * max(s.rough, 0.00100000005f);
        const float a2 = r2 * r2;
        const float ndh = saturate(dot(s.n, h));
        const float ndl = saturate(dot(s.n, l));
        const float ndv = saturate(dot(s.n, v));
        const float t = ndh * ndh * (a2 - 1.0f) + 1.0f;
        const float d = aniso.w > 0.0f ? bpl_aniso_ggx_d(s.n, h, aniso, r2) : a2 / (t * t * 3.14159274f);
        const float k = (r2 * 0.5f + 0.5f) * (r2 * 0.5f + 0.5f);
        const float gl = 1.0f / (sqrt(ndl * ndl * (1.0f - k) + k) + ndl);
        const float gv = 1.0f / (sqrt(ndv * ndv * (1.0f - k) + k) + ndv);
        c += f * ao.y * (gl * d * gv);
    }
    return c;
}
float3 bpl_dir_light_shade_aniso(VSOut i, BplSurface s, float3 eye, RuntimeLight l, float shadow, float2 ao,
                                 float4 aniso) {
    const float3 colour = l.colour * shadow;
    const float fog = (l.flags & RT_FOG) != 0u ? exp2(bpl_fog_density() * -1.44269502f * length(eye - i.world)) : 1.0f;
    const float ndl = dot(l.pos, s.n);
    if (!(ndl > 0.0f)) return float3(0.0f, 0.0f, 0.0f);
    const float3 v = normalize(eye - i.world);
    return colour * fog * (saturate(ndl) * bpl_light_brdf_aniso(s, v, l.pos, l.flags, ao, aniso));
}
float3 bpl_punctual_lights_aniso(VSOut i, BplSurface s, float3 eye, float pun_occ, uint gate, float spec_scale,
                                 float4 aniso) {
    float3 sum = float3(0.0f, 0.0f, 0.0f);
    for (uint j = bpl_punctual_begin(); j < bpl_punctual_end(); ++j) {
        const RuntimeLight l = bpl_light(j);
        if (rt_masked_out(l, gate, i.lpidx)) continue;
        float3 radiance, l_dir;
        const float occ = (l.flags & RT_PUNCTUAL_OCC) != 0u ? pun_occ : 1.0f;
        if (!rt_punctual_radiance(l, i.world, occ, eye, bpl_fog_density(), radiance, l_dir)) continue;
        const float ndl = dot(l_dir, s.n);
        if (ndl > 0.0f)
            sum += radiance * (saturate(ndl) * bpl_light_brdf_aniso(s, normalize(eye - i.world), l_dir, l.flags,
                                                                   float2(1.0f, spec_scale), aniso));
    }
    return sum;
}

// The perframe fog (:2827-2891 in 17D1; the same in every lit template): distance and height ramps.
float3 bpl_perframe_fog(float3 c, float dist, float world_y) {
    const float4 fog_color = bp_perframe(11u);   // k_fog_color     @176
    const float4 fog_depth = bp_perframe(12u);   // k_fog_depth     @192
    const float4 fog_low = bp_perframe(13u);     // k_fog_low_color @208
    const float4 fog_hi = bp_perframe(14u);      // k_fog_hi_color  @224
    const float fd = bp_fog_ramp(saturate((dist - fog_depth.x) / (fog_depth.y - fog_depth.x)) * 0.99609375f + 0.001953125f, 0.0f);
    const float fh = bp_fog_ramp(saturate((world_y - fog_depth.z) / (fog_depth.w - fog_depth.z)) * 0.99609375f + 0.001953125f, 1.0f);
    const float4 fc = fh * (fog_hi - fog_low) + fog_low;
    const float fw = (fd * fog_color.w) * fc.w;
    return fw * (fc.rgb * fog_color.rgb - c) + c;
}

// :1160-1204, the specular occlusion from AO0/AO1 on the reflection ray `r` in the vertex frame, LIGHTUV = `luv`;
// 1 where LIGHTUV is all zero. `a0` is AO0's DC term (its 1 default where LIGHTUV is zero), the volume-lit
// templates' diffuse occlusion.
float bpl_spec_occlusion_at(BplFrame f, float3 r, float3 luv, out float a0) {
    const bool has_lm = any(luv != 0.0f);
    a0 = 1.0f;
    float a0y = 0.0f, a1x = 0.0f, a1y = 0.0f;
    if (has_lm) {
        const bool no_page = luv.z < 0.0f;   // the engine's default record, as bpl_lm reads it
        const float4 ao0 = no_page ? bpl_lm_default(3u) : !bpl_lm_bound(3u) ? float4(0.0f, 0.0f, 0.0f, 0.0f) : bpl_lm_sample(3u, luv);
        const float4 ao1 = no_page ? bpl_lm_default(4u) : !bpl_lm_bound(4u) ? float4(0.0f, 0.0f, 0.0f, 0.0f) : bpl_lm_sample(4u, luv);
        a0 = ao0.x * 2.50662827f * 0.398942292f;
        a0y = ao0.y * 2.89440489f - 1.44720244f;
        a1x = ao1.x * 2.89440489f - 1.44720244f;
        a1y = ao1.y * 2.89440489f - 1.44720244f;
    }
    const float3 r_ts = float3(dot(r, f.t), dot(r, f.b), dot(r, f.n0));
    const float occ = saturate(((-(r_ts.x * a1y) - r_ts.y * a0y) + (r_ts.z * 2.0f - 1.0f) * a1x) * 0.690988302f + a0);
    if (has_lm && !bpl_lm_bound(3u) && luv.z >= 0.0f) {
        a0 = 1.0f;
        return 1.0f;
    }
    return occ;
}
float bpl_spec_occlusion(VSOut i, BplFrame f, float3 r) {
    float a0;
    return bpl_spec_occlusion_at(f, r, float3(i.lightuv, float(i.lightset)), a0);
}

// :1645-1651, DirOcc where LIGHTUV is not all zero.
float bpl_dir_occ(VSOut i) {
    const bool has_lm = any(float3(i.lightuv, float(i.lightset)) != 0.0f);
    return has_lm ? bpl_lm(i, 1u, float(i.lightset), float4(1.0f, 1.0f, 1.0f, 1.0f)).x : 1.0f;
}

// :1659-1875, the reflection probe k_probe_index: box-projected, lod 8 sqrt(sat(rough^2 - 0.01)), its share
// 1 - sg_weight of the specular, occluded by `occ`.
float3 bpl_probe(VSOut i, BplFrame f, BplSurface s, float occ, float sg_weight) {
    if (!(sg_weight < 1.0f) || i.probe >= bpl_probe_count()) return float3(0.0f, 0.0f, 0.0f);
    const float3 r = -f.v - 2.0f * dot(-f.v, s.n) * s.n;
    const float q = sqrt(saturate(s.rough * s.rough - 0.00999999978f));
    const float3 dir = probe_box_direction(bpl_probe_box(i.probe), i.world, r);
    const float3 cube = bpl_probe_sample(i.probe, dir, q * 8.0f);
    const float3 fp = saturate(bpl_pow5(saturate(dot(s.n, f.v))) * (1.0f - s.spec) / ((saturate(q) + 0.00100000005f) * 2.0f + 1.0f) + s.spec);
    const float spec_gate = saturate(dot(s.spec, float3(333.0f, 333.0f, 333.0f)));
    return occ * s.metal_keep * (1.0f - sg_weight) * cube * fp * spec_gate * bpl_world_ambient_spec();
}

// The composite template's SV_Target0 for a surface: 5-basis lightmap diffuse, the lightmap's SG specular, the probe
// specular, the clustered lights, the caller's directional light `dir_light`, then the perframe fog. rgb FMax 0
// (no FMin), a = 1. `spec_scale` scales the SG, probe and clustered lights' specular (the caller scales its own
// `dir_light`); `perframe_fog` false skips the fog (e490c79084a7 reads no k_fog_ramp).
float4 bpl_composite_lit(VSOut i, BplFrame f, BplSurface s, float3 emissive, float3 dir_light, float spec_scale = 1.0f,
                         bool perframe_fog = true) {
    const float3 eye = camera_pos;
    const float4 sg = bpl_sgopts();
    const float rough = max(s.rough, 0.00100000005f);
    const float r2 = rough * rough;
    const float3 r = -f.v - 2.0f * dot(-f.v, s.n) * s.n;
    const float3 n_ts = float3(dot(s.n, f.t), dot(s.n, f.b), dot(s.n, f.n0));
    const float occ = bpl_spec_occlusion(i, f, r);

    // :1209-1222, the SG / probe split of the specular.
    const float cutoff = saturate(sg.x - sg.y);
    const float sg_weight = (rough < sg.x && rough > cutoff) ? 1.0f - (sg.x - rough) / sg.y : (rough > cutoff ? 1.0f : 0.0f);

    // :1232-1332, the 5-basis lightmap's diffuse.
    const float slice = float(i.lightset) * 5.0f;
    float3 taps[5];
    float tap_dot[5];
    float3 e = float3(0.0f, 0.0f, 0.0f);
    [unroll] for (uint k = 0u; k < 5u; ++k) {
        taps[k] = bpl_lm(i, 0u, slice + float(k), float4(0.0f, 0.0f, 0.0f, 0.0f)).rgb;
        tap_dot[k] = dot(kGiBasis5[k], n_ts);
        e += max(taps[k] * 0.5f * (saturate(tap_dot[k]) * 0.551297426f), 0.0f);
    }

    // :1333-1640, each tap as a spherical Gaussian through an anisotropic GGX fit in the reflection frame.
    const float3 v_ts = float3(dot(f.t, f.v), dot(f.b, f.v), dot(f.n0, f.v));
    const float sharp = sg.z * 18.1390305f;
    const float ra = r2 + 1.00000001e-07f;
    const float lobe = 2.0f / (ra * ra);
    const float vn = dot(v_ts, n_ts);
    const float3 nn = vn * 2.0f * n_ts;
    const float3 rt = -(v_ts - nn);
    const float3 x1 = normalize(cross(n_ts, rt));
    const float3 y1 = normalize(cross(rt, x1));
    const float lx = lobe / (max(vn, 0.100000001f) * max(vn, 0.100000001f) * 4.0f);
    const float ly = lobe * 0.25f;
    const float ndr = saturate(dot(n_ts, rt));
    const float ndv_ts = saturate(dot(n_ts, v_ts));
    const float kk = (ra * 0.5f + 0.5f) * (ra * 0.5f + 0.5f);
    const float gr = 1.0f / (sqrt(ndr * ndr * (1.0f - kk) + kk) + ndr);
    const float gv = 1.0f / (sqrt(ndv_ts * ndv_ts * (1.0f - kk) + kk) + ndv_ts);
    const float vis = gv * gr / (ra * ra);
    const float3 spec_sg = s.spec * s.metal_keep;   // this term alone takes the metal factor into F0 (:1205-1207)
    const float3 fr = bpl_pow5(saturate(dot(rt, normalize(nn)))) * (1.0f - spec_sg) + spec_sg;
    const float sg_gate = saturate(dot(spec_sg, float3(333.0f, 333.0f, 333.0f)));
    const float ax = lx + sharp;
    const float ay = ly + sharp;
    const float amp = 1.0f / sqrt(ax * ay);
    const float bx = lx * sharp / ax;
    const float by = ly * sharp / ay;
    float3 sg_sum = float3(0.0f, 0.0f, 0.0f);
    [unroll] for (uint k2 = 0u; k2 < 5u; ++k2) {
        const float3 d = kGiBasis5[k2];
        const float ex = exp2((dot(x1, d) * dot(x1, d) * by + dot(y1, d) * dot(y1, d) * bx) * -1.44269502f);
        const float c = max(tap_dot[k2], 0.0f) * max(dot(d, rt), 0.0f);
        sg_sum += max(sg.z * 7.85398197f * taps[k2] * vis * sg_gate * fr * amp * c * ex, 0.0f);
    }
    const float3 sg_term = sg_weight * sg.w * sg_sum * bpl_world_ambient_spec();

    // :1645-1651, PunOcc (DirOcc is the caller's, in `dir_light`).
    const float pun_occ = bpl_lm(i, 2u, float(i.lightset), float4(1.0f, 1.0f, 1.0f, 1.0f)).x;

    const float3 probe = bpl_probe(i, f, s, occ, sg_weight);

    const float3 lights = bpl_punctual_lights(i, s, eye, pun_occ, RT_LIGHTS_STATIC, spec_scale) + dir_light;
    const float3 diffuse = (1.0f - s.spec_a) * s.metal_keep * s.albedo * s.cavity * bpl_world_ambient() * e;
    const float3 c = diffuse + sg_term * spec_scale + probe * spec_scale + lights + bp_emissive(emissive);

    return float4(max(perframe_fog ? bpl_perframe_fog(c, f.dist, i.world.y) : c, 0.0f), 1.0f);
}
// The backdrop rows' directional light: the level table's entry (bpl_level_dir_light).
float4 bpl_composite_emissive(VSOut i, BplFrame f, BplSurface s, float3 emissive) {
    return bpl_composite_lit(i, f, s, emissive, bpl_level_dir_light(i, s, camera_pos, bpl_dir_occ(i)));
}
float4 bpl_composite(VSOut i, BplFrame f, BplSurface s) { return bpl_composite_emissive(i, f, s, float3(0.0f, 0.0f, 0.0f)); }

// k 0 = composite_diffuse, 1 = composite_specular, 2 = composite_components, 3 = composite_normals (4 = detail),
// sampled at `uv`.
BplSurface bpl_composite_surface_at(VSOut i, MaterialPass p, float2 uv, float3 n) {
    const float4 spec = bp_tex(p, 1u, uv);
    const float4 comp = bp_tex(p, 2u, uv);
    BplSurface s;
    s.albedo = bp_tex(p, 0u, uv).rgb;
    s.spec = spec.rgb * spec.a;
    s.spec_a = spec.a;
    s.rough = comp.x;
    s.cavity = comp.y;
    s.metal_keep = saturate(1.0f - comp.z);
    s.n = n;
    return s;
}
BplSurface bpl_composite_surface(VSOut i, MaterialPass p, float3 n) { return bpl_composite_surface_at(i, p, i.uv, n); }

// ps_17D17596ACE3179D_e000_f12ca0fd593b.ll: the composite template on its own normal map.
float4 bp_17D17596ACE3179D(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    return bpl_composite(i, f, bpl_composite_surface(i, p, bpl_mapped_normal(f, bp_tex(p, 3u, i.uv).rg)));
}

// ps_8C71922C9C898B99_e000_a91703f7b848.ll: the same, with cmn_variation_paint_a_wave_nml's detail normal.
float4 bp_8C71922C9C898B99(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    const float3 n = bpl_detail_normal(f, bp_tex(p, 3u, i.uv).rg, bp_tex(p, 4u, i.uv * 0.5f).rg);
    return bpl_composite(i, f, bpl_composite_surface(i, p, n));
}

// The forward templates without the lightmap's SG split (792E, 1392, 609F, F293, 1A0A): one light's diffuse and GGX
// lobe with the caller's diffuse colour `kd` (albedo times the template's constant), multiplied by saturate(N.L) by
// the caller. ps_792E328D61217DCD_e000_92c28ebcdb21.ll:1923-2006.
float3 bpl_fwd_brdf(BplSurface s, float3 kd, float3 v, float3 l, uint flags) {
    const float3 h = normalize(v + l);
    const float fp = bpl_pow5(saturate(dot(l, h)));
    const float3 f = (fp * (1.0f - s.spec) + s.spec) * saturate(dot(s.spec, float3(333.0f, 333.0f, 333.0f)));
    float3 c = float3(0.0f, 0.0f, 0.0f);
    if ((flags & RT_DIFFUSE) != 0u) c = kd * (1.0f - (fp * (1.0f - s.spec_a) + s.spec_a) * saturate(s.spec_a * 1000.0f));
    if ((flags & RT_SPECULAR) != 0u) {
        const float r2 = max(s.rough, 0.00100000005f) * max(s.rough, 0.00100000005f);
        const float a2 = r2 * r2;
        const float ndh = saturate(dot(s.n, h));
        const float ndl = saturate(dot(s.n, l));
        const float ndv = saturate(dot(s.n, v));
        const float t = ndh * ndh * (a2 - 1.0f) + 1.0f;
        const float d = a2 / (t * t * 3.14159274f);
        const float k = (r2 * 0.5f + 0.5f) * (r2 * 0.5f + 0.5f);
        const float gl = 1.0f / (sqrt(ndl * ndl * (1.0f - k) + k) + ndl);
        const float gv = 1.0f / (sqrt(ndv * ndv * (1.0f - k) + k) + ndv);
        c += f * (gl * d * gv);
    }
    return c;
}

// :1836-2037. The level directional-light table's entry k_dirlight_mask & ~0x80, gated by flag 0x10 (these templates'
// light class) and the light mask; DirOcc where flag 0x80 asks, the eye-distance fog where flag 0x4 does. A light
// behind the surface adds `back` * -N.L where the light is diffuse (0 for a template without transmission).
float3 bpl_fwd_dir_light(VSOut i, BplSurface s, float3 kd, float3 back, float3 eye, float dir_occ) {
    const uint slot = bpl_dirlight_slot(i);
    if (slot >= bpl_level_slots()) return float3(0.0f, 0.0f, 0.0f);
    const RuntimeLight l = bpl_level_light(slot);
    if ((l.flags & RT_LIGHTS_VOLUME) == 0u || ((l.flags >> 16) & (i.lpidx >> 16)) == 0u) return float3(0.0f, 0.0f, 0.0f);
    const float3 colour = l.colour * ((l.flags & RT_DIR_OCC) != 0u ? dir_occ : 1.0f);
    const float fog = (l.flags & RT_FOG) != 0u ? exp2(bpl_fog_density() * -1.44269502f * length(eye - i.world)) : 1.0f;
    const float ndl = dot(l.pos, s.n);
    float3 c = float3(0.0f, 0.0f, 0.0f);
    if (ndl > 0.0f) c = saturate(ndl) * bpl_fwd_brdf(s, kd, normalize(eye - i.world), l.pos, l.flags);
    else if ((l.flags & RT_DIFFUSE) != 0u) c = back * -ndl;
    return colour * fog * c;
}

// :1026-1826, NOT oracle-checked (the oracle's clusters are empty): the clustered point and spot lights of the 0x10
// class through the runtime lights' radiance, each with bpl_fwd_brdf.
float3 bpl_fwd_punctual_lights(VSOut i, BplSurface s, float3 kd, float3 eye, float pun_occ) {
    float3 sum = float3(0.0f, 0.0f, 0.0f);
    for (uint j = bpl_punctual_begin(); j < bpl_punctual_end(); ++j) {
        const RuntimeLight l = bpl_light(j);
        if (rt_masked_out(l, RT_LIGHTS_VOLUME, i.lpidx)) continue;
        float3 radiance, l_dir;
        const float occ = (l.flags & RT_PUNCTUAL_OCC) != 0u ? pun_occ : 1.0f;
        if (!rt_punctual_radiance(l, i.world, occ, eye, bpl_fog_density(), radiance, l_dir)) continue;
        const float ndl = dot(l_dir, s.n);
        if (ndl > 0.0f) sum += radiance * (saturate(ndl) * bpl_fwd_brdf(s, kd, normalize(eye - i.world), l_dir, l.flags));
    }
    return sum;
}

// :957-987, 2044-2056. The reflection probe k_probe_index: box-projected, lod 8 sqrt(sat(rough^2 - 0.01)), the
// roughness-widened Fresnel, the AO occlusion and the metal factor; no share left to a lightmap SG term.
float3 bpl_fwd_probe(VSOut i, BplFrame f, BplSurface s, float occ) {
    if (i.probe >= bpl_probe_count()) return float3(0.0f, 0.0f, 0.0f);
    const float3 r = -f.v - 2.0f * dot(-f.v, s.n) * s.n;
    const float q = sqrt(saturate(s.rough * s.rough - 0.00999999978f));
    const float3 cube = bpl_probe_sample(i.probe, probe_box_direction(bpl_probe_box(i.probe), i.world, r), q * 8.0f);
    const float3 fp = saturate(bpl_pow5(saturate(dot(s.n, f.v))) * (1.0f - s.spec) / ((saturate(q) + 0.00100000005f) * 2.0f + 1.0f) + s.spec);
    return occ * s.metal_keep * cube * fp * saturate(dot(s.spec, float3(333.0f, 333.0f, 333.0f))) * bpl_world_ambient_spec();
}

// ps_C5C39C49542A78AF_e000_533bfb895303.ll. Saturn rings: the unlit (1.318, 1.671, 2) the level directional light
// adds to (:759-936, a fixed-roughness GGX on the vertex normal, specular F0 and diffuse from clr), the probe at a
// fixed lod 2.823 (:563-754, 937-948), the perframe fog, clamps (:1011-1020). a = sat(clr.a^2.2), discard
// !(a > 1e-4) (:522-548). k 0 = clr.
float4 bp_C5C39C49542A78AF(VSOut i, MaterialPass p) {
    const float4 clr = bp_tex(p, 0u, i.uv);
    const float a = saturate(bpl_pow22(clr.a));
    if (a <= 9.99999975e-05f) discard;   // fcmp ugt: NaN keeps the pixel
    const float3 spec = (float3(0.00315361866f, 0.00180750142f, 0.000856409955f)
                         - clr.rgb * float3(0.000924691791f, 0.00115459377f, 0.000856409955f))
                        + clr.rgb * float3(0.00319299637f, 0.0039868569f, 0.00295721646f);
    const float gate = saturate(dot(spec, float3(333.0f, 333.0f, 333.0f)));
    const BplFrame f = bpl_frame(i);
    const float3 eye = camera_pos;
    float3 c = float3(1.31844807f, 1.67105699f, 2.0f);
    const uint slot = bpl_dirlight_slot(i);
    if (slot < bpl_level_slots()) {
        const RuntimeLight l = bpl_level_light(slot);
        if ((l.flags & RT_LIGHTS_VOLUME) != 0u && ((l.flags >> 16) & (i.lpidx >> 16)) != 0u) {
            const float fog = (l.flags & RT_FOG) != 0u ? exp2(bpl_fog_density() * -1.44269502f * length(eye - i.world)) : 1.0f;
            const float ndl = dot(l.pos, f.n0);
            float3 lit = float3(0.0f, 0.0f, 0.0f);
            if (ndl > 0.0f) {
                const float3 v = normalize(eye - i.world);
                const float3 h = normalize(v + l.pos);
                const float fp = bpl_pow5(saturate(dot(l.pos, h)));
                const float3 fr = (fp * (1.0f - spec) + spec) * gate;
                if ((l.flags & RT_DIFFUSE) != 0u)
                    lit = clr.rgb * float3(0.0933335796f, 0.194377631f, 0.272152394f) * (0.852500021f - fp * 0.852500021f);
                if ((l.flags & RT_SPECULAR) != 0u) {
                    const float ndh = saturate(dot(f.n0, h));
                    const float nl = saturate(dot(f.n0, l.pos));
                    const float nv = saturate(dot(f.n0, v));
                    const float t = 1.0f - ndh * ndh * 0.981898367f;
                    const float d = 0.00576192234f / (t * t);
                    const float gl = 1.0f / (sqrt(nl * nl * 0.678203464f + 0.321796507f) + nl);
                    const float gv = 1.0f / (sqrt(nv * nv * 0.678203464f + 0.321796507f) + nv);
                    lit += fr * (gl * d * gv);
                }
                lit *= saturate(ndl);
            }
            c += l.colour * fog * lit;
        }
    }
    if (i.probe < bpl_probe_count()) {
        const float3 r = -f.v - 2.0f * dot(-f.v, f.n0) * f.n0;
        const float3 cube = bpl_probe_sample(i.probe, probe_box_direction(bpl_probe_box(i.probe), i.world, r), 2.82324338f);
        const float3 fp = saturate((1.0f - spec) * 0.585544944f * bpl_pow5(saturate(dot(f.n0, f.v))) + spec);
        c += fp * cube * gate * bpl_world_ambient_spec();
    }
    return bpl_out(bpl_perframe_fog(c, f.dist, i.world.y), a);
}

// ps_792E328D61217DCD_e000_92c28ebcdb21.ll. Patterned glass: the composite surface lit by the clustered lights,
// the probe (:957-987) and the level directional light, whose back side transmits (1 - spec.a) * 0.1079 *
// sat(opc.rgb) (:2014-2025); no lightmap diffuse. The perframe fog, clamps (:2083-2136); a = 1; SV_Target1 (the
// transmittance) is not modelled. k 0 = diffuse, 1 = specular, 2 = components, 3 = normals, 4 = the lobby opc.
float4 bp_792E328D61217DCD(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    const BplSurface s = bpl_composite_surface(i, p, bpl_mapped_normal(f, bp_tex(p, 3u, i.uv).rg));
    const float3 eye = camera_pos;
    const float3 r = -f.v - 2.0f * dot(-f.v, s.n) * s.n;
    const bool has_lm = any(float3(i.lightuv, float(i.lightset)) != 0.0f);
    const float pun_occ = bpl_lm(i, 2u, float(i.lightset), float4(1.0f, 1.0f, 1.0f, 1.0f)).x;
    const float dir_occ = has_lm ? bpl_lm(i, 1u, float(i.lightset), float4(1.0f, 1.0f, 1.0f, 1.0f)).x : 1.0f;
    const float3 kd = s.albedo * 0.210402831f;
    const float3 back = (1.0f - s.spec_a) * 0.107907042f * saturate(bp_tex(p, 4u, i.uv).rgb);
    const float3 c = bpl_fwd_punctual_lights(i, s, kd, eye, pun_occ) + bpl_fwd_probe(i, f, s, bpl_spec_occlusion(i, f, r))
                     + bpl_fwd_dir_light(i, s, kd, back, eye, dir_occ);
    return bpl_out(max(bpl_perframe_fog(c, f.dist, i.world.y), 0.0f), 1.0f);
}

// ps_F2938115917190E1_e000_c471a086374d.ll. Light strip, every map at (u, 2v): the emissive ems.rgb * COLOR.rgb *
// intensity * tint^2.2 (:733, 767-809; the empty decal clusters pass it, :1729) plus the composite surface's probe
// (:1738-2000), clustered lights and level directional light (:2800-2986, the composite template's 0x8 class, no DirOcc); the
// perframe fog; FMax 0 only (no FMin), a = 1 (:3000-3120). k 0 = ribbon_ems, 1 = diffuse, 2 = specular,
// 3 = components, 4 = normals. matparamcb: layer0_emissive_intensity @0, layer0_emissive_tint_color @16.
// The light strip's surface and emissive (F293 above; 09af290c28 lights it from the volume instead). Its variants drop
// the emissive map (`ems_map` false: COLOR alone, k 0 unsampled) or the intensity * tint^2.2 factor (`tinted` false).
BplSurface bpl_strip_surface_k(VSOut i, MaterialPass p, BplFrame f, bool ems_map, bool tinted, out float3 emissive) {
    const float2 uv = float2(i.uv.x, i.uv.y * 2.0f);
    emissive = i.vtxcol;
    if (ems_map) {
        emissive = bp_tex(p, 0u, uv).rgb * i.vtxcol;
    }
    if (tinted) {
        const float intensity = bp_matparam(p, 0u);
        const float3 tint = bpl_pow22(float3(bp_matparam(p, 16u), bp_matparam(p, 20u), bp_matparam(p, 24u)));
        emissive = (emissive * intensity) * tint;
    }
    const float4 spec = bp_tex(p, 2u, uv);
    const float4 comp = bp_tex(p, 3u, uv);
    BplSurface s;
    s.albedo = bp_tex(p, 1u, uv).rgb;
    s.spec = spec.rgb * spec.a;
    s.spec_a = spec.a;
    s.rough = comp.x;
    s.cavity = comp.y;
    s.metal_keep = saturate(1.0f - comp.z);
    s.n = bpl_mapped_normal(f, bp_tex(p, 4u, uv).rg);
    return s;
}

BplSurface bpl_strip_surface(VSOut i, MaterialPass p, BplFrame f, out float3 emissive) {
    return bpl_strip_surface_k(i, p, f, true, true, emissive);
}

float4 bp_F2938115917190E1(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    float3 emissive;
    const BplSurface s = bpl_strip_surface(i, p, f, emissive);
    const float3 eye = camera_pos;
    const float3 r = -f.v - 2.0f * dot(-f.v, s.n) * s.n;
    const float pun_occ = bpl_lm(i, 2u, float(i.lightset), float4(1.0f, 1.0f, 1.0f, 1.0f)).x;
    const float3 c = bpl_fwd_probe(i, f, s, bpl_spec_occlusion(i, f, r)) + bp_emissive(emissive) + bpl_punctual_lights(i, s, eye, pun_occ)
                     + bpl_level_dir_light(i, s, eye, 1.0f);   // this variant's directional light takes no DirOcc
    return float4(max(bpl_perframe_fog(c, f.dist, i.world.y), 0.0f), 1.0f);
}

// ps_609FC9D1D472D47B_e000_d24d3226b693.ll. Cutout paint: the composite template (as 17D1) on the maps at (u / 4, v)
// with 8C71's wave detail normal at uv / 2 (:661-766); alpha = diffuse.a, unconverted, discard !(a > 1e-4)
// (:766-789, 3595-3599). k 0 = diffuse, 1 = specular, 2 = components, 3 = normals, 4 = the wave normal.
float4 bp_609FC9D1D472D47B(VSOut i, MaterialPass p) {
    const float2 uv = float2(i.uv.x * 0.25f, i.uv.y);
    const float a = bp_tex(p, 0u, uv).a;
    if (a <= 9.99999975e-05f) discard;   // fcmp ugt: NaN keeps the pixel
    const BplFrame f = bpl_frame(i);
    const float3 n = bpl_detail_normal(f, bp_tex(p, 3u, uv).rg, bp_tex(p, 4u, i.uv * 0.5f).rg);
    return float4(bpl_composite(i, f, bpl_composite_surface_at(i, p, uv, n)).rgb, max(a, 0.0f));
}

// ps_13925199ACFC762D_e000_ec9a16587b01.ll. Occluder: base = COLOR.rgb * 0.5356 * occluder.rgb (:694-703), F0 from
// it (:704-715), fixed roughness 0.6325 and specular.a 0.144 (:1646-1648), the vertex normal; the probe with no
// metal factor (:1658-1920, 2921-2933), the clustered lights and the level directional light of the 0x8 class
// without DirOcc (:2736-2920); the decal-only emissive is 0 (:1649). The screen-space AO the engine applies when
// perframe +12 is set (:719-734) is 1 here: the preview has none. The perframe fog, FMax 0 (:2943-3007); a = 1.
// k 0 = cyn_occluder_orange.
float4 bp_13925199ACFC762D(VSOut i, MaterialPass p) {
    const float3 base = i.vtxcol * 0.535641372f * bp_tex(p, 0u, i.uv).rgb;
    const BplFrame f = bpl_frame(i);
    BplSurface s;
    s.albedo = base * 0.591683865f;
    s.spec = (0.00853493437f - base * 0.00853493437f) + base * 0.0316108651f;
    s.spec_a = 0.143999994f;
    s.rough = 0.632499993f;
    s.cavity = 1.0f;
    s.metal_keep = 1.0f;
    s.n = f.n0;
    const float3 eye = camera_pos;
    const float3 r = -f.v - 2.0f * dot(-f.v, s.n) * s.n;
    const float pun_occ = bpl_lm(i, 2u, float(i.lightset), float4(1.0f, 1.0f, 1.0f, 1.0f)).x;
    const float3 c = bpl_fwd_probe(i, f, s, bpl_spec_occlusion(i, f, r)) + bpl_punctual_lights(i, s, eye, pun_occ)
                     + bpl_level_dir_light(i, s, eye, 1.0f);
    return float4(max(bpl_perframe_fog(c, f.dist, i.world.y), 0.0f), 1.0f);
}

// The scene's MaterialPass carries 8 program maps (scene.hlsl prog_maps); 1A0A's lit port reads 12, so the scene
// keeps its glow-only port until the pass carries BP_PROGRAM_MAPS >= 12 (the oracle harness defines 16).
#ifndef BP_PROGRAM_MAPS
#define BP_PROGRAM_MAPS 8
#endif
#if BP_PROGRAM_MAPS >= 12
// ps_1A0AC079050C4E9B_e000_4390f4eb6e5e.ll. Plastic dots: two composite layers blended by
// w1 = sat((BLEND.x - sat(grid(u, v / 4) + 0.31)) * 1.538), each on its normal map with the wave detail at uv / 2,
// then the swatch normal, cavity 1 and metal factor 1 blended in by w2 = sat(BLEND.y - sat(dots * 0.75 + 0.32))
// (:742-1067); the composite template's lighting (as 17D1) plus an orange glow w2 * fade, faded in over 2..5 m and
// out over 30..35 m (:725-741, 1055-1067; the empty decal clusters pass it, :1991); FMax 0 only, a = 1
// (:3790-3916). k 0 = dots_hgt, 1 = L0 diffuse, 2 = L1 diffuse, 3 = L0 normals, 4 = L1 normals, 5 = L0 components,
// 6 = L1 components, 7 = combustion_grid_hgt, 8 = wave_nml, 9 = swatch_nml, 10 = L0 specular, 11 = L1 specular.
float4 bp_1A0AC079050C4E9B(VSOut i, MaterialPass p) {
    const float3 d = camera_pos - i.world;   // perviewcb k_eye_position[EYEIDX != 0].xyz - POSITIONWS
    const float dist = sqrt((d.x * d.x + d.y * d.y) + d.z * d.z);
    const float fade = (1.0f - saturate((dist + -30.0f) * 0.200000003f)) * saturate((dist + -2.0f) * 0.333333343f);
    const float dots = bp_tex(p, 0u, i.uv).x;
    const float m = saturate(i.blend.y - saturate(dots * 0.75f + 0.319999993f));
    const float3 glow = float3(fade * m, (fade * 0.234895214f) * m, (fade * 0.383774906f) * m);

    const float w1 = saturate((i.blend.x - saturate(bp_tex(p, 7u, float2(i.uv.x, i.uv.y * 0.25f)).x + 0.310000002f)) * 1.53846157f);
    const float2 wave = bp_tex(p, 8u, i.uv * 0.5f).rg;
    const float3 layers = (1.0f - w1) * bpl_detail_ts(bp_tex(p, 3u, i.uv).rg, wave) + w1 * bpl_detail_ts(bp_tex(p, 4u, i.uv).rg, wave);
    const float2 sw = bpl_unpack_xy(bp_tex(p, 9u, i.uv).rg);
    const float3 ts = (1.0f - m) * layers + m * float3(sw, bpl_unpack_z(sw));
    const BplFrame f = bpl_frame(i);
    const float3 nw = (ts.x * f.t + ts.y * f.b) + ts.z * f.n0;

    const float4 c0 = bp_tex(p, 5u, i.uv);
    const float4 c1 = bp_tex(p, 6u, i.uv);
    const float4 s0 = bp_tex(p, 10u, i.uv);
    const float4 s1 = bp_tex(p, 11u, i.uv);
    BplSurface s;
    s.albedo = (1.0f - w1) * bp_tex(p, 1u, i.uv).rgb + w1 * bp_tex(p, 2u, i.uv).rgb;
    s.spec = (s0.rgb * s0.a) * (1.0f - w1) + (s1.rgb * s1.a) * w1;
    s.spec_a = (1.0f - w1) * s0.a + w1 * s1.a;
    s.rough = (1.0f - w1) * c0.x + w1 * c1.x;
    s.cavity = (1.0f - m) * ((1.0f - w1) * c0.y + w1 * c1.y) + m;
    s.metal_keep = (1.0f - m) * ((1.0f - w1) * saturate(1.0f - c0.z) + w1 * saturate(1.0f - c1.z)) + m;
    s.n = nw * rsqrt(dot(nw, nw));
    return bpl_composite_emissive(i, f, s, glow);
}
#else
// ps_1A0AC079050C4E9B_e000_4390f4eb6e5e.ll:725-741, 997-998, 1009-1067, 3867-3869, 3913-3916: the glow alone (every
// lighting input at 0). k 0 = dots_hgt.
float4 bp_1A0AC079050C4E9B(VSOut i, MaterialPass p) {
    const float3 d = camera_pos - i.world;
    const float dist = sqrt((d.x * d.x + d.y * d.y) + d.z * d.z);
    const float fade = (1.0f - saturate((dist + -30.0f) * 0.200000003f)) * saturate((dist + -2.0f) * 0.333333343f);
    const float dots = bp_tex(p, 0u, i.uv).x;
    const float m = saturate(i.blend.y - saturate(dots * 0.75f + 0.319999993f));
    const float3 rgb = float3(fade * m, (fade * 0.234895214f) * m, (fade * 0.383774906f) * m);
    return float4(max(rgb, 0.0f), 1.0f);
}
#endif
