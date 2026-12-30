// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=0f3334963a85 fn=sp_0f3334963a85
// @slots 30,33,35,29,36,27,34,26,28,40,41,42
// @oracle set=7A8A5D53479627B7 element=0 model=static live=1
// G-LIT-DECAL-LM-2T body bb65d4d044 (b0b428f4a366's code on its own slots): spl3_lm_static_blend3_glow with an orange glow (1, 0.18699, pow(0, 2.2) = 0),
// BLEND = the vertex's COLOR1 weights. The decal clusters stay empty in the oracle: the decal term is not checked.
float4 sp_0f3334963a85(VSOut i, MaterialPass p) { return spl3_lm_static_blend3_glow(i, p, float3(1.0f, 0.186988786f, 0.0f)); }
