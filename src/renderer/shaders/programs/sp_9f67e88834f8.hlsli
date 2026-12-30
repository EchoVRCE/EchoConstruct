// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=9f67e88834f8 fn=sp_9f67e88834f8
// @slots 21,23,22
// @oracle set=827C8F1FF0BF5811 element=0 model=volume live=1
// G-LIT-DECAL-LM-VOL-REFL-2T (body 7a4537aba7), the blue crayon grid: spv_swatch_decal_lit on its literals. :838-855, :950-952
float4 sp_9f67e88834f8(VSOut i, MaterialPass p) {
    return spv_swatch_decal_lit(i, p, float3(0.0316108651f, 0.0316108651f, 0.0316108651f), 0.270000011f, 0.591683865f, 0.632499993f,
                                0.143999994f);
}
