// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=f771b1465298 fn=sp_f771b1465298
// @slots 16,17,18
// @param 0 0 layer1_blend_mask_offset
// @param 1 0 layer2_blend_mask_offset
// @oracle set=4FFBEB05F7CC244D element=0 model=unlit live=1
// @target1 unit
// G-LIT-MP-2T body 101ed722ee, the combat door lock (ps_4FFBEB05F7CC244D_e000_f771b1465298.ll:433-692). Three emissive
// layers, each map's rgb times a flat tint plus a rim tint: layer 0 (k 0, base) rims at sat(|1 - 0.3 (1 - v.n)|^17.5),
// layers 1 and 2 (k 1 locked, k 2 unlocked) at sat(|1 - 0.75 (1 - v.n)|^16.12). Layers 1 and 2 are added by
// sat(BLEND.x) * sat(1 + layer1_blend_mask_offset) and sat(BLEND.y) * sat(1 + layer2_blend_mask_offset). Every green
// term is scaled by 0^2.2 (the shader's constant-folded pow of a zero tint), so green is 0 unless that reads NaN.
// Then the perframe fog. Alpha = sat(base.a^2.2) + w1 sat(lock.a^2.2) + w2 sat(unlock.a^2.2). No discard.
// SV_Target1 (sat(1 + w1 + w2)) is not modelled.
float4 sp_f771b1465298(VSOut i, MaterialPass p) {
    const float3 d = camera_pos - i.world;
    const float dist = sqrt(dot(d, d));
    const float3 v = d / dist;
    const float3 n = rsqrt(dot(i.normal, i.normal)) * i.normal;
    const float4 a = bp_tex(p, 0u, i.uv);
    const float4 b = bp_tex(p, 1u, i.uv);
    const float4 c = bp_tex(p, 2u, i.uv);
    const float z = bpu_pow22_zero();
    const float omd = 1.0f - dot(v, n);
    const float rim0 = min(max(exp2(log2(abs(1.0f - omd * 0.300000012f)) * 17.5f), 0.0f), 1.0f);
    const float rim1 = min(max(exp2(log2(abs(1.0f - omd * 0.75f)) * 16.1200008f), 0.0f), 1.0f);
    const float3 l0 = bp_emissive(float3(a.x * 0.100000001f, a.y * 0.100000001f * z, a.z * 0.0215764176f))
                      + float3(a.x * 2.20000005f * rim0, a.y * 2.20000005f * z * rim0, a.z * 0.474681199f * rim0);
    const float3 l1 = bp_emissive(float3(b.x * 0.100000001f, b.y * 0.100000001f * z, b.z * 0.0215764176f))
                      + float3(rim1 * b.x, z * b.y * rim1, b.z * 0.21576418f * rim1);
    const float3 l2 = bp_emissive(float3(c.x * 0.100000001f, c.y * 0.100000001f * z, c.z * 0.0215764176f))
                      + float3(rim1 * c.x, z * c.y * rim1, c.z * 0.21576418f * rim1);
    const float w1 = saturate(i.blend.x) * saturate(bp_matparam(p, 0u) + 1.0f);
    const float w2 = saturate(i.blend.y) * saturate(bp_matparam(p, 4u) + 1.0f);
    const float3 rgb = l0 + w1 * l1 + w2 * l2;
    const float alpha = saturate(bpu_pow22(a.w)) + w1 * saturate(bpu_pow22(b.w)) + w2 * saturate(bpu_pow22(c.w));
    return bpu_out(bpl_perframe_fog(rgb, dist, i.world.y), alpha);
}
