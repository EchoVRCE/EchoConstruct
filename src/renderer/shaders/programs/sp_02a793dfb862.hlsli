// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=02a793dfb862 fn=sp_02a793dfb862
// @slots 21,24,20,22,26
// @oracle set=DCCD61129E77840D element=0 model=volume live=1
// G-LIT-DECAL-LM-VOL-REFL-2T (body bc3c02e3b2), the overheat meter: spv_decal_composite_lit with emissive 5 x the
// meter's emissive map (k 4). :829-848
float4 sp_02a793dfb862(VSOut i, MaterialPass p) {
    return spv_decal_composite_lit(i, p, bp_tex(p, 4u, i.uv).rgb * 5.0f);
}
