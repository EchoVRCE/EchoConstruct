// The light-shaft pass: every volumetric light row is one instance of a 36-vertex hexahedron, drawn by three
// pipelines (eye inside, near, outside the volume). Each instance's VS picks the engine's variant for the eye and
// collapses the faces the bound pipeline does not draw, so the per-view choice costs no CPU work.
cbuffer VlFrame : register(b0) {
    float4 vl_view_rows[4];     // stock k_view rows: the transpose of the preview's view matrix
    float4 vl_proj_rows[4];     // stock k_proj rows
    float3 vl_eye_pos;
    float  vl_near_radius;      // the eye's distance to the near plane's corners: the "near" band's depth
    float2 vl_projection_ab;    // k_projection_a / b
};
StructuredBuffer<float4> vl_records : register(t0);   // 36 registers per volume, the stock lightshaftcb image
// Stock reads gTex2DFloatTable[k_lowres_depth_idx] (perframecb @44), the low-res transparents' depth (collector 18,
// after every opaque collector); the preview binds the prepass copy (k_non_msaa_depth) instead.
Texture2D<float>         vl_depth : register(t1);

static const uint kVlRecordRegs = 36u;
static uint vl_base;

float4 vl_reg(uint i) { return vl_records[vl_base + i]; }
float3 vl_eye() { return vl_eye_pos; }
float4 vl_view_row(uint i) { return vl_view_rows[i]; }
float4 vl_proj_row(uint i) { return vl_proj_rows[i]; }
float2 vl_depth_ab() { return vl_projection_ab; }
float  vl_scene_depth(float4 p) { return vl_depth.Load(int3(uint2(p.xy), 0)); }

#include "volumelight.hlsli"

static const uint kVlInside = 0u, kVlNear = 1u, kVlOutside = 2u;

// Faces in plane order k_p0..k_p5: near loop, far loop, then the four sides. Two triangles each.
static const uint kVlFaceCorners[36] = {0, 1, 2, 0, 2, 3, 4, 5, 6, 4, 6, 7, 0, 1, 5, 0, 5, 4,
                                        1, 2, 6, 1, 6, 5, 2, 3, 7, 2, 7, 6, 3, 0, 4, 3, 4, 7};

struct VlOut {
    float4                 position : SV_Position;
    float3                 world : WORLDPOS;
    nointerpolation float  fade : CAMERAFADE;
    nointerpolation uint   base : RECORD;
};

VlOut vl_vs(uint vertex_id, uint instance, uint variant) {
    vl_base = instance * kVlRecordRegs;
    const VlVertex v = vl_vertex(kVlFaceCorners[vertex_id]);
    float outside = -3.4e38f;
    [unroll] for (uint k = 0; k < 6u; ++k) {
        const float4 plane = vl_reg(20u + k);
        outside = max(outside, dot(plane.xyz, vl_eye_pos) - plane.w);
    }
    const float  s = outside / vl_near_radius;
    const uint   chosen = s < 0.f ? kVlInside : (s < 1.f ? kVlNear : kVlOutside);
    const float4 face = vl_reg(20u + vertex_id / 6u);
    const bool   front = dot(face.xyz, vl_eye_pos) - face.w > 0.f;
    // The engine skips a volume whose camera fade is 0; the front pass draws front faces, the others back faces.
    const bool   drawn = chosen == variant && front == (variant == kVlOutside) && v.camera_fade > 0.f;
    VlOut o;
    o.position = drawn ? v.position : float4(0.f, 0.f, 0.f, 1.f);
    o.world = v.world;
    o.fade = v.camera_fade;
    o.base = vl_base;
    return o;
}

VlOut vs_inside(uint id : SV_VertexID, uint inst : SV_InstanceID) { return vl_vs(id, inst, kVlInside); }
VlOut vs_near(uint id : SV_VertexID, uint inst : SV_InstanceID) { return vl_vs(id, inst, kVlNear); }
VlOut vs_outside(uint id : SV_VertexID, uint inst : SV_InstanceID) { return vl_vs(id, inst, kVlOutside); }

float4 ps_inside(VlOut i) : SV_Target {
    vl_base = i.base;
    return vl_inside(i.position, i.world, i.fade);
}
float4 ps_near(VlOut i) : SV_Target {
    vl_base = i.base;
    return vl_near(i.position, i.world, i.fade);
}
float4 ps_outside(VlOut i) : SV_Target {
    vl_base = i.base;
    return vl_outside(i.position, i.world, i.fade);
}
