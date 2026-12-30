// UI_GIZMOS G5: is each gizmo icon's world point behind the scene? One point primitive per probe point lands on
// its own pixel of a 64 x 64 viewport (no render target); the pixel shader reads the scene depth and writes
// 1 (occluded) or 0 to the point's slot. A pixel shader, because the scene depth is in PIXEL_SHADER_RESOURCE.

cbuffer ProbeConstants : register(b0) {
    float4x4 view_proj;
    float2   viewport;       // the scene depth's size in pixels
    float    depth_offset;   // P[2][2] / P[3][2]: clip w from depth d is w = depth_scale / (d - depth_offset)
    float    depth_scale;    // P[2][3]
    uint     point_count;
    float    margin_m;       // a surface nearer by less than margin_m + margin_rel * w does not occlude
    float    margin_rel;
    float    tap_px;         // the four outer taps' distance from the centre tap
};

StructuredBuffer<float3> points   : register(t0);
Texture2D<float>         depth    : register(t1);
RWStructuredBuffer<uint> occluded : register(u0);

struct ProbeVertex {
    float4               pos   : SV_Position;
    nointerpolation uint index : INDEX;
};

ProbeVertex vs_probe(uint index : SV_VertexID) {
    ProbeVertex o;
    const float2 cell = float2(index % 64u, index / 64u) + 0.5f;
    o.pos = float4(cell.x / 32.0f - 1.0f, 1.0f - cell.y / 32.0f, 0.5f, 1.0f);
    o.index = index;
    return o;
}

// True when the scene surface under `pixel` is nearer than the point by more than the margin.
bool surface_in_front(float2 pixel, float point_w) {
    if (any(pixel < 0.0f) || any(pixel >= viewport)) return false;
    const float d = depth.Load(int3(pixel, 0));
    const float denom = d - depth_offset;
    if (denom <= 0.0f) return false;   // cleared depth: nothing drawn here
    const float surface_w = depth_scale / denom;
    return surface_w < point_w - (margin_m + margin_rel * point_w);
}

void ps_probe(ProbeVertex v) {
    const uint i = v.index;
    if (i >= point_count) return;
    const float4 clip = mul(view_proj, float4(points[i], 1.0f));
    uint result = 0;
    if (clip.w > 0.0f) {
        const float2 ndc = clip.xy / clip.w;
        if (all(abs(ndc) <= 1.0f)) {
            const float2 pixel = float2(ndc.x * 0.5f + 0.5f, 0.5f - ndc.y * 0.5f) * viewport;
            // Occluded only when every tap is covered, so an icon on the edge of a wall stays bright.
            result = surface_in_front(pixel, clip.w) && surface_in_front(pixel + float2(tap_px, 0.0f), clip.w) &&
                     surface_in_front(pixel - float2(tap_px, 0.0f), clip.w) && surface_in_front(pixel + float2(0.0f, tap_px), clip.w) &&
                     surface_in_front(pixel - float2(0.0f, tap_px), clip.w) ? 1u : 0u;
        }
    }
    occluded[i] = result;
}
