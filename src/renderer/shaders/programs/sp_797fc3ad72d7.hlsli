// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=797fc3ad72d7 fn=sp_797fc3ad72d7
// @slots 16
// @param 0 0 layer1_emissive_intensity
// @oracle set=18A7531B387167A7 element=0 model=small3 live=1
// G-LIT-MP-1T body 72df654dfb, a dynamic mesh: spu3_emissive_fog.
float4 sp_797fc3ad72d7(VSOut i, MaterialPass p) { return spu3_emissive_fog(i, p, float3(0.0090214815f, 0.632043123f, 1.0f)); }
