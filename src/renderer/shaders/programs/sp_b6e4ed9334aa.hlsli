// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=b6e4ed9334aa fn=sp_b6e4ed9334aa
// @slots 30,33,31,29,35,34
// @oracle set=9E0C80B44621A669 element=0 model=volume_static live=1
// G-LIT-DECAL-LM-VOL-2T, body 1c53b22712: 2c0d9001f8's sps_vol_static_detail whose albedo loses 0.08 x a variation
// map read at uv / 2 (k 5, :873, :894-899).
float4 sp_b6e4ed9334aa(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    BplSurface s = bpl_composite_surface(i, p, bpl_detail_normal(f, bp_tex(p, 3u, i.uv).rg, bp_tex(p, 4u, i.uv * 0.5f).rg));
    s.albedo -= bp_tex(p, 5u, i.uv * 0.5f).rgb * 0.0799999982f;
    return sps_vol_static_lit(i, f, s);
}
