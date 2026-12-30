// UI_GIZMOS G3: gizmo wires. Line list of GizmoWireVertex (preview.hpp), drawn twice over the scene's depth:
// once depth-tested, once where hidden (x-ray) over the list's leading kWireXray segments.

#define WIRE_FADES 1u

cbuffer WireConstants : register(b0) {
    float4x4 view_proj;
    float3   eye;
    float    fade_start;
    float    fade_end;
    float    pass_alpha;   // 1 in the depth-tested pass, 0.35 in the x-ray pass
};

struct WireIn {
    float3 pos   : POSITION;
    float4 col   : COLOR;
    uint   flags : FLAGS;
};

struct WireOut {
    float4               clip  : SV_Position;
    float4               col   : COLOR;
    float3               world : WORLD;
    nointerpolation uint flags : FLAGS;
};

WireOut vs_wire(WireIn v) {
    WireOut o;
    o.clip = mul(view_proj, float4(v.pos, 1.0f));
    o.col = v.col;
    o.world = v.pos;
    o.flags = v.flags;
    return o;
}

// The tints and alphas are display-referred and the target is a UNORM view of the sRGB-encoded frame, so the blend
// runs in display space.

float4 ps_wire(WireOut i) : SV_Target0 {
    float alpha = i.col.a * pass_alpha;
    if ((i.flags & WIRE_FADES) != 0) {
        const float d = distance(i.world, eye);
        alpha *= 1.0f - saturate((d - fade_start) / max(fade_end - fade_start, 1e-3f));
    }
    if (alpha < 1.0f / 255.0f) discard;
    return float4(i.col.rgb, alpha);
}
