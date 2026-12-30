// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// The clustered SGDecal loop of the DECAL volume-lit bodies (ps_7521A42FC7447719_e000_ed2bce7138c6.ll line
// numbers): each decal in the pixel's cluster blends albedo, F0, roughness, normal and emissive into the surface.
// The preview has no decal buffer yet, so spv_decal_max_per_cluster() is 0 and the loop leaves the surface as is.
#ifndef SPB_DECAL
#define SPB_DECAL

struct SpvSurface {
    float3 n;
    float3 emissive;
    float  ao;           // the diffuse occlusion
    float  rough;
    float  spec_level;   // the specular decal's 0.03 + 0.97 m; the diffuse keeps 1 - it
    float3 f0;
    float3 albedo;
};

// v + w t + q x t, t = 2 q x v: the rotation by the unit quaternion (q, w).
float3 spv_rotate(float3 v, float3 q, float w) {
    const float3 t = cross(q, v) * 2.0f;
    return v + w * t + cross(q, t);
}

// The rotation taking unit `from` to unit `to`, applied to d.
float3 spv_rotate_onto(float3 from, float3 to, float3 d) {
    const float k = dot(from, to) + 1.0f;
    const float s = sqrt(k * 2.0f);
    const float3 q = cross(from, to) / s;
    const float w = k / s;
    return (w * w - dot(q, q)) * d + q * 2.0f * dot(q, d) + w * 2.0f * cross(q, d);
}

float4 spv_unorm8x4(uint v) {
    return saturate(float4(v & 0xFFu, (v >> 8) & 0xFFu, (v >> 16) & 0xFFu, v >> 24) * 0.00392156886f);
}

float2 spv_half2(uint v) { return float2(f16tof32(v & 0xFFFFu), f16tof32(v >> 16)); }

// SGDecal.textures[k] at the decal's (u, v): frac(uvscale uv + uvscrollspeed time + uvoffset), with the projected
// gradients scaled alike. :463-490
float4 spv_decal_sample(uint decal, uint k, float2 uv, float2 gx, float2 gy) {
    const uint base = 48u + k * 16u;
    const float2 scroll = spv_half2(spv_decal_word(decal, base + 4u)) * spv_time();
    const float2 scale = spv_half2(spv_decal_word(decal, base + 8u));
    const float2 offset = spv_half2(spv_decal_word(decal, base + 12u));
    return spv_decal_tex(spv_decal_word(decal, base), frac(scale * uv + scroll + offset), scale * gx, scale * gy);
}

// One SGDecal over the surface. :805-996
SpvSurface spv_apply_decal(VSOut i, SpvSurface s, float3 n0, uint decal, float3 dpdx, float3 dpdy) {
    const uint mask_flags = spv_decal_word(decal, 36u);
    if ((spv_light_mask(i) & 0xFFFFu & mask_flags) == 0u) return s;

    const float3 pos = asfloat(uint3(spv_decal_word(decal, 0u), spv_decal_word(decal, 4u), spv_decal_word(decal, 8u)));
    const uint rot_xy = spv_decal_word(decal, 12u);
    const uint rot_zw = spv_decal_word(decal, 16u);
    const float4 q = max(float4(int(rot_xy << 16) >> 16, int(rot_xy) >> 16, int(rot_zw << 16) >> 16, int(rot_zw) >> 16)
                         * (1.0f / 32767.0f), -1.0f);
    const float2 scale_xy = spv_half2(spv_decal_word(decal, 20u));
    const float2 scale_z_emissive = spv_half2(spv_decal_word(decal, 24u));
    const float3 inv_scale = 1.0f / float3(scale_xy, scale_z_emissive.x);

    const float3 l = spv_rotate(i.world - pos, -q.xyz, q.w) * inv_scale;
    if (!(all(l >= -1.0f) && all(l <= 1.0f))) return s;
    const float2 uv = 0.5f - l.xy * 0.5f;
    const float2 gx = spv_rotate(dpdx, -q.xyz, q.w).xy * -0.5f * inv_scale.xy;
    const float2 gy = spv_rotate(dpdy, -q.xyz, q.w).xy * -0.5f * inv_scale.xy;
    const float4 mask = spv_decal_sample(decal, 4u, uv, gx, gy);

    // The decal's -Z: it fades as the surface turns away from it, and toward its x / y edges.
    const float3 axis = float3(-2.0f * q.w * q.y - 2.0f * q.x * q.z, 2.0f * q.w * q.x - 2.0f * q.y * q.z,
                               2.0f * q.x * q.x + 2.0f * q.y * q.y - 1.0f);
    const float facing = saturate(dot(n0, axis) * 2.0f);
    const float4 fades = spv_unorm8x4(spv_decal_word(decal, 40u));
    const float fade_x = 1.0f - saturate((abs(l.x) - fades.x) / (max(fades.y, fades.x + 0.00999999978f) - fades.x));
    const float fade_y = 1.0f - saturate((abs(l.y) - fades.z) / (max(fades.w, fades.z + 0.00999999978f) - fades.z));
    const float weight = facing * facing * fade_x * fade_y;

    // mask_flags 0x10000 / 0x20000 / 0x40000 / 0x80000: the mask's .x gates albedo / normal / specular / emissive.
    const uint gates = mask_flags >> 16;
    const float4 opacity = spv_unorm8x4(spv_decal_word(decal, 28u));
    const float w_albedo = weight * ((gates & 1u) != 0u ? mask.x : 1.0f) * opacity.y;
    const float w_normal = weight * ((gates & 2u) != 0u ? mask.x : 1.0f) * opacity.z;
    const float w_spec = weight * ((gates & 4u) != 0u ? mask.x : 1.0f) * opacity.w;
    const float w_emissive = opacity.x * ((gates & 8u) != 0u ? mask.x : 1.0f) * weight;

    if (w_albedo > 0.0f || w_spec > 0.0f) {   // :587-696
        const float3 albedo = spv_decal_sample(decal, 0u, uv, gx, gy).rgb;
        const float2 spec = spv_decal_sample(decal, 2u, uv, gx, gy).xy;
        s.albedo += (albedo - s.albedo - spec.x * albedo) * w_albedo;
        s.ao += w_albedo * (mask.z - s.ao);
        s.f0 += (0.0299999993f - s.f0 + spec.x * (albedo - 0.0299999993f)) * w_spec;
        s.spec_level += (0.0299999993f - s.spec_level + spec.x * 0.970000029f) * w_spec;
        s.rough += (max(spec.y, 0.00100000005f) - s.rough) * w_spec;
    }
    if (w_normal > 0.0f) {   // :708-923
        const float2 xy = spv_decal_sample(decal, 1u, uv, gx, gy).xy * 2.0f - 1.0f;
        const float z = sqrt(saturate(1.0f - xy.y * xy.y - xy.x * xy.x));
        const float3 nt = z > 0.999000013f ? float3(-0.0f, -0.0f, -1.0f) : -float3(xy, z);
        const float3 dn = spv_rotate(nt, q.xyz, q.w);
        const float3 to_vertex = normalize(s.n + (spv_rotate_onto(axis, n0, dn) - s.n) * w_normal);
        const float3 to_surface = (spv_rotate_onto(axis, s.n, dn) - s.n) * w_normal;
        const float t = saturate((mask.y - 0.25f) * 2.0f);
        s.n = to_vertex + (s.n - to_vertex + to_surface) * (t * t * (3.0f - t * 2.0f));
    }
    if (w_emissive > 0.0f) {   // :929-996
        const float intensity = scale_z_emissive.y;
        float3 e = float3(0.0f, 0.0f, 0.0f);
        if (intensity > 0.0f)
            e = spv_decal_sample(decal, 3u, uv, gx, gy).rgb * intensity * spv_unorm8x4(spv_decal_word(decal, 32u)).rgb;
        s.emissive += (e - s.emissive) * w_emissive;
    }
    return s;
}

// The decal cluster at the pixel and view depth, its decals in bit order. :145-260, 1013
SpvSurface spv_decals(VSOut i, SpvSurface s, float3 n0) {
    const uint max_per_cluster = spv_decal_max_per_cluster();
    if (max_per_cluster == 0u) return s;
    const uint2 dims = spv_decal_cluster_dims();
    const float2 range = spv_decal_cluster_range();
    const uint2 tile = uint2(i.clip.xy) >> 4;
    const float depth = dot(i.world - camera_pos, spv_eye_forward());
    const uint slice = min(uint(saturate((depth - range.x) / (range.y - range.x)) * 16.0f), 15u);
    const uint cluster = slice * dims.y + dims.x * tile.y + tile.x;
    const uint words = max_per_cluster >> 5;
    const uint first_decal = spv_viewport() * max_per_cluster;
    const float3 dpdx = ddx_coarse(i.world);
    const float3 dpdy = ddy_coarse(i.world);
    uint word_mask = spv_decal_cluster_word(cluster + spv_decal_elem_masks_offset());
    while (word_mask != 0u) {
        const uint w = firstbitlow(word_mask);
        word_mask &= ~(1u << w);
        uint bits = spv_decal_cluster_word(w + cluster * words);
        while (bits != 0u) {
            const uint b = firstbitlow(bits);
            bits &= ~(1u << b);
            s = spv_apply_decal(i, s, n0, (w << 5) + first_decal + b, dpdx, dpdy);
        }
    }
    return s;
}

#endif
