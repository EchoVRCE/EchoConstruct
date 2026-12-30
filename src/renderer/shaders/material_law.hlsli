// NOTICE: parts of this file are adapted from, or describe, Echo VR's shaders, solely for interoperability (an
// accurate material preview). They are not original EchoConstruct work and this file is excluded from
// EchoConstruct's MIT licence. All rights belong to their respective owners (Echo VR's developer and publisher); no
// ownership is claimed, EchoConstruct is not affiliated with or endorsed by them, and the adapted parts will be
// removed on a rights holder's request. See NOTICE and LICENSE.
// The material law, term for term the same as src/codecs/material_law.cpp (see its header for the
// shader lines each term is read from). material_law_tests holds the two to each other on the GPU.

#ifndef MATERIAL_LAW_HLSLI
#define MATERIAL_LAW_HLSLI

#define LAW_HAS_BASE_COLOUR 1u
#define LAW_HAS_EMISSIVE    2u
#define LAW_VERTEX_COLOUR   4u
#define LAW_FADE_NEAR       8u
#define LAW_FADE_FAR        16u
#define LAW_LAYERED         32u

#define LAYER_EMISSIVE      1u
#define LAYER_FADE_NEAR     2u
#define LAYER_FADE_FAR      4u
#define LAYER_VERTEX_COLOUR 8u
#define LAYER_COVERS        16u
#define LAYER_TIMES_MASK    32u
#define LAYER_LESS_HEIGHT   64u

// codecs::MaterialLawParams, 64 bytes; cbuffer packing puts every field at the C++ offset.
struct MaterialLawParams {
    float3 base_tint;
    float  base_intensity;
    float3 emissive_tint;
    float  emissive_intensity;
    float  emissive_scale;
    float  opacity_scale;
    float  near_start;
    float  near_end;
    float  far_start;
    float  far_end;
    uint   flags;
    uint   layer_row;
};

// codecs::MaterialLayerLaw, 48 bytes: one of layers 1-3 of a layered element.
struct MaterialLayerLaw {
    float3 emission;
    uint   flags;
    float  near_start;
    float  near_end;
    float  far_start;
    float  far_end;
    float  weight_scale;
    float  weight_offset;
    float  weight_fade;
    float  blend_factor;
};

float3 law_albedo(MaterialLawParams p, float3 base_texel) {
    if ((p.flags & LAW_HAS_BASE_COLOUR) == 0u) return base_texel;
    return (p.base_tint * p.base_intensity) * base_texel;
}

float law_fade(MaterialLawParams p, float eye_distance) {
    float fade = 1.0f;
    if ((p.flags & LAW_FADE_NEAR) != 0u) {
        const float width = max(p.near_end, p.near_start + 0.01f) - p.near_start;
        fade *= saturate((eye_distance - p.near_start) / width);
    }
    if ((p.flags & LAW_FADE_FAR) != 0u) {
        const float width = max(p.far_end, p.far_start + 0.01f) - p.far_start;
        fade *= 1.0f - saturate((eye_distance - p.far_start) / width);
    }
    return fade;
}

// The VS's COLOR output [vs.ll %395-%432]: the mesh's COLOR0 times the placement's instance
// colour, each raised to 2.2; a negative instance alpha passes the instance colour through raw.
float3 law_vertex_colour(float3 colour0, float4 instance_colour) {
    const float3 inst = instance_colour.a < 0.0f ? instance_colour.rgb
                                                 : pow(saturate(instance_colour.rgb), 2.2f);
    return pow(saturate(colour0), 2.2f) * inst;
}

float3 law_emissive(MaterialLawParams p, float3 emissive_texel, float3 vertex_colour, float eye_distance) {
    if ((p.flags & LAW_HAS_EMISSIVE) == 0u) return float3(0.0f, 0.0f, 0.0f);
    float3 e = ((p.emissive_tint * (p.emissive_intensity * p.emissive_scale)) * emissive_texel)
               * law_fade(p, eye_distance);
    if ((p.flags & LAW_VERTEX_COLOUR) != 0u) e *= vertex_colour;
    return e;
}

float law_layer_weight(MaterialLayerLaw l, float blend, float height) {
    float w = saturate(l.weight_scale * blend + l.weight_offset);
    if ((l.flags & LAYER_LESS_HEIGHT) != 0u) w -= height;
    w /= max(l.weight_fade, 0.001f);
    if ((l.flags & LAYER_TIMES_MASK) != 0u) w *= height;
    return saturate(w) * l.blend_factor;
}

float3 law_layer_emissive(MaterialLawParams p, MaterialLayerLaw l, float3 emissive_texel, float3 vertex_colour, float weight,
                          float eye_distance) {
    if ((p.flags & (LAW_HAS_EMISSIVE | LAW_LAYERED)) != (LAW_HAS_EMISSIVE | LAW_LAYERED)) return float3(0.0f, 0.0f, 0.0f);
    if ((l.flags & LAYER_EMISSIVE) == 0u) return float3(0.0f, 0.0f, 0.0f);
    float fade = 1.0f;
    if ((l.flags & LAYER_FADE_NEAR) != 0u) {
        const float width = max(l.near_end, l.near_start + 0.01f) - l.near_start;
        fade *= saturate((eye_distance - l.near_start) / width);
    }
    if ((l.flags & LAYER_FADE_FAR) != 0u) {
        const float width = max(l.far_end, l.far_start + 0.01f) - l.far_start;
        fade *= 1.0f - saturate((eye_distance - l.far_start) / width);
    }
    const float3 e = (l.emission * (fade * weight * p.emissive_scale)) * emissive_texel;
    return (l.flags & LAYER_VERTEX_COLOUR) != 0u ? e * vertex_colour : e;
}

// x = saturate(1 - dot(V, N)), 1 - x when inverted; pow as exp2(log2(x) * falloff) [ps 52b2efc7.ll:1290-1308].
float3 rim_emissive(float3 radiance, float falloff, bool invert, float3 rim_texel, float3 n, float3 v) {
    float x = saturate(1.0f - dot(v, n));
    if (invert) x = 1.0f - x;
    return radiance * rim_texel * exp2(log2(x) * falloff);
}

// layer0's normal: the map's xy = 2 rg - 1, z = sqrt(saturate(1 - y^2 - x^2)), lerped from (0, 0, 1) by
// the intensity, then T, B = cross(N, T) x T.w, N [ps 52b2efc7.ll:1253-1285]. N and T are the interpolated
// vertex frame; the rim's layer1 term keeps the vertex normal.
float3 layer0_mapped_normal(float2 map_rg, float intensity, float3 n, float4 t) {
    const float2 xy = map_rg * 2.0f - 1.0f;
    const float  z = sqrt(saturate(1.0f - xy.y * xy.y - xy.x * xy.x));
    const float3 ts = float3(xy * intensity, (z - 1.0f) * intensity + 1.0f);
    const float3 b = cross(n, t.xyz) * t.w;
    return normalize(ts.x * t.xyz + ts.y * b + ts.z * n);
}

// layer1's emissive weight, MaterialLayerBlendParams [ps 52b2efc7.ll:1321-1361].
float layer1_emissive_weight(float blend_x, float mask_r, float weight_scale, float weight_offset, float fade,
                             float height_scale, float height_offset, bool invert_height, float emissive_factor) {
    float h = saturate(height_scale * mask_r + height_offset);
    if (invert_height) h = 1.0f - h;
    const float w = saturate(saturate(weight_scale * blend_x + weight_offset) / max(fade, 0.001f) * h);
    return w * emissive_factor;
}

float law_unlit_alpha(MaterialLawParams p, float emissive_texel_alpha) {
    return p.opacity_scale * emissive_texel_alpha;
}

#endif
