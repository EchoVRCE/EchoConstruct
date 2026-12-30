// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=ccb8c4e2c9b6 fn=sp_ccb8c4e2c9b6
// @slots 30,27,28,29,32,36,31,33,37
// @oracle set=DC96F8339CCD7D6B element=0 model=static live=1
// G-LIT-DECAL-LM-2T (body 8c905ddab0, the painted coat in its own colour): sps_lm_static_color_coat.
float4 sp_ccb8c4e2c9b6(VSOut i, MaterialPass p) { return sps_lm_static_color_coat(i, p); }
