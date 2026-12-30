// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=6da8d9a103df fn=sp_6da8d9a103df
// @slots 16
// @param 0 0 layer1_emissive_intensity
// @oracle set=8757C409AB847CEF element=0 model=small3 live=1
// G-LIT-MP-1T body 72df654dfb, a dynamic mesh: spu3_emissive_fog.
float4 sp_6da8d9a103df(VSOut i, MaterialPass p) { return spu3_emissive_fog(i, p, float3(1.0f, 0.246800616f, 0.0342301093f)); }
