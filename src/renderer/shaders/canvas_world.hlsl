// A Free canvas whose header mode is 3 or 4, drawn in the world from its render target. The RT holds the
// canvas composited over transparent black (colour SrcAlpha/InvSrcAlpha, alpha One/InvSrcAlpha), so it is
// premultiplied and the quad blends One/InvSrcAlpha. The _SRGB view returns linear light; the game's World GUI
// writes at most 1.0 there, so colour is clamped to 1.

cbuffer WorldQuad : register(b0) {
    float4x4 clip_from_uv;
    float4   uv_rect;   // the canvas uv the quad's corners (0,0) and (1,1) show: one plane of a curved strip
};

Texture2D<float4> g_canvas : register(t0);
SamplerState      g_linear : register(s0);

struct QuadVertex {
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
};

QuadVertex vs_world(uint id : SV_VertexID) {
    QuadVertex v;
    const float2 corner = float2(id & 1, id >> 1);
    v.position = mul(clip_from_uv, float4(corner, 0.0, 1.0));
    v.uv = lerp(uv_rect.xy, uv_rect.zw, corner);
    return v;
}

float4 ps_world(QuadVertex v) : SV_Target {
    const float4 c = g_canvas.Sample(g_linear, v.uv);
    return float4(min(c.rgb, 1.0), c.a);
}

// Depth only, after every quad: what is drawn later (light shafts, the editor's lines) stays behind a solid texel.
void ps_world_depth(QuadVertex v) {
    clip(g_canvas.Sample(g_linear, v.uv).a - 0.99);
}
