// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=c471a086374d fn=sp_c471a086374d
// @slots 19,18,16,14,17
// @param 0 0 layer0_emissive_intensity
// @param 4 0 layer0_emissive_tint_color
// @param 5 1 layer0_emissive_tint_color
// @param 6 2 layer0_emissive_tint_color
// @oracle set=F2938115917190E1 element=0 model=static live=1
// G-LIT-DECAL-LM-REFL-MP-2T body 5b422ac08c, a light-strip mesh-list row: dyson's backdrop port of this PS
// (bp_F2938115917190E1, oracle-checked in lit_extra.txt) as a shader program, so every level that draws the PS binds it.
// Dyson and the backdrop-aliased levels keep their backdrop program, which takes precedence.
float4 sp_c471a086374d(VSOut i, MaterialPass p) { return bp_F2938115917190E1(i, p); }
