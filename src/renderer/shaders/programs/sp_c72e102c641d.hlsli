// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=c72e102c641d fn=sp_c72e102c641d
// @slots 35,31,33,34,36,29,32,27,30,39,40,42
// @oracle set=1D11FEC837039DE5 element=0 model=static live=1
// G-LIT-DECAL-LM-2T body 9468282fba: spl3_lm_static_blend3, BLEND = the vertex's COLOR1 weights. The decal
// clusters stay empty (no decal buffer): their loop folds to 0 over the blended surface.
float4 sp_c72e102c641d(VSOut i, MaterialPass p) { return spl3_lm_static_blend3(i, p); }
