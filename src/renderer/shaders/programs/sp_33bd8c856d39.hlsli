// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=33bd8c856d39 fn=sp_33bd8c856d39
// @slots 32,30,33,31,35
// @oracle set=416D7B7A022FF719 element=0 model=volume_static live=1
// G-LIT-DECAL-LM-VOL-2T, body f227ddb871: 2c0d9001f8's sps_vol_static_detail with the wave map at uv (not uv / 2)
// and detail strength 0.03 (:807-811).
float4 sp_33bd8c856d39(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    const float3 r = bpl_detail_ts_k(bp_tex(p, 3u, i.uv).rg, bp_tex(p, 4u, i.uv).rg, 0.0299999993f);
    const float3 n = r.y * f.b + r.z * f.n0 + r.x * f.t;
    return sps_vol_static_lit(i, f, bpl_composite_surface(i, p, n * rsqrt(dot(n, n))));
}
