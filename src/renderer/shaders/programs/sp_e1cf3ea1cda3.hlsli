// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=e1cf3ea1cda3 fn=sp_e1cf3ea1cda3
// @slots 21,23,22
// @oracle set=CD303F46DF42C6A5 element=0 model=volume live=1
// G-LIT-DECAL-LM-VOL-REFL-2T (body 7a4537aba7), the missing-texture swatch (class scene_meshlist): spv_swatch_decal_lit on its literals. :838-855, :950-952
float4 sp_e1cf3ea1cda3(VSOut i, MaterialPass p) {
    return spv_swatch_decal_lit(i, p, float3(0.0649999976f, 0.0649999976f, 0.0649999976f), 0.180000007f, 0.491514176f, 0.346410006f,
                                0.0649999976f);
}
