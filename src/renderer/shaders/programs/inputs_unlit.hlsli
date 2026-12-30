// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// Unlit programs: the bpu_ helpers of backdrop_programs_unlit.hlsli plus the eye distance; no engine input beyond
// the exposure (bp_inv_exposure) and camera_pos.

// ps_6FED9B522922F4CB_e000_3921f2d27e98.ll:440-500. A wireframe glow: emi(uv * (1, 2)).rgb * k, divided by the
// exposure and faded in over the first 5 m and out from 4 m to 14 m; alpha sat(emi.a^2.2), discarded at <= 1e-4.
float4 spu_wire_glow(VSOut i, MaterialPass p, float3 k) {
    const float3 to_eye = camera_pos - i.world;
    const float d = sqrt(to_eye.x * to_eye.x + to_eye.y * to_eye.y + to_eye.z * to_eye.z);
    const float4 e = bp_tex(p, 0u, float2(i.uv.x, i.uv.y * 2.0f));
    const float fade = (1.0f - saturate((d - 4.0f) * 0.100000001f)) * saturate(d * 0.200000003f);
    const float a = saturate(bpu_pow22(e.a));
    if (!(a > 9.99999975e-05f)) discard;   // fcmp ugt: NaN keeps the pixel
    return bpu_out(bp_emissive((e.rgb * k) * bp_inv_exposure() * fade), a);
}
