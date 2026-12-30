// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=217413668764 fn=sp_217413668764
// @slots 21,18,19,20,23,24,28,27,22
// @oracle set=57E2EDE896F7CC83 element=0 model=static live=1
// G-LIT-DECAL-LM-REFL-2T body 40927fc189, a scene mesh-list PS: spl3_lm_meshlist_paint. Its lightmap is the row's
// TEXCOORD4 page and its probe / light mask / dirlight mask come from reflectioncb, which the preview's mesh-list
// rows carry in LPIDX and PROBE (the env_light record: dl byte 0xFF [I]). COLOR = pow(saturate(COLOR0), 2.2), as
// i.vtxcol is with the white instance colour. The decal clusters stay empty: their loop folds to 0.
float4 sp_217413668764(VSOut i, MaterialPass p) { return spl3_lm_meshlist_paint(i, p); }
