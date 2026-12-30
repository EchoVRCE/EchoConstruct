// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=f47fa3612437 fn=sp_f47fa3612437
// @slots 34,35,27,33,41,38,37,40,39,43,29,31,36,30
// @oracle set=09603AC53980A7F3 element=0 model=static live=1
// G-LIT-DECAL-LM: three composite layers blended by BLEND.x and BLEND.y against one mask, every normal detailed by
// the wave map (spl3_lm_static_layers3_blend). The decal clusters stay empty: their loop folds to 0.
float4 sp_f47fa3612437(VSOut i, MaterialPass p) { return spl3_lm_static_layers3_blend(i, p); }
