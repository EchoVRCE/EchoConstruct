// UI_GIZMOS U3: one mip level of a canvas render target from the level above it. The game regenerates a
// canvas RT's mips after each render (CGUIRenderer::UpdateMipMap); this is that step, a 2x2 box filter.
// Source and target views are _SRGB, so the average is taken in linear light as the hardware filter does.

Texture2D<float4> g_source : register(t0);
SamplerState      g_linear : register(s0);

struct MipVertex {
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
};

MipVertex vs_mip(uint id : SV_VertexID) {
    MipVertex v;
    v.uv = float2((id << 1) & 2, id & 2);
    v.position = float4(v.uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    return v;
}

float4 ps_mip(MipVertex v) : SV_Target {
    return g_source.SampleLevel(g_linear, v.uv, 0.0);
}
