// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=6a47fff0f1d3 fn=sp_6a47fff0f1d3
// @slots 22,23,21
// @oracle set=BE773B6455AFDF45 element=0 model=volume live=1
// G-LIT-DECAL-LM-VOL-REFL-2T (body 7a4537aba7), the grey 50 swatch: spv_swatch_decal_lit on its literals. :838-855, :950-952
float4 sp_6a47fff0f1d3(VSOut i, MaterialPass p) {
    return spv_swatch_decal_lit(i, p, float3(8.13736369e-06f, 7.99898226e-06f, 8.13736369e-06f), 0.119999997f, 0.581627309f, 0.95599997f,
                                0.00820000004f);
}
