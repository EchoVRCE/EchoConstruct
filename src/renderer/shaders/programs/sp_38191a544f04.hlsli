// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=38191a544f04 fn=sp_38191a544f04
// @oracle set=B1ACA4B37FA423AE element=0 model=small3 live=1
// G-LIT-DECAL-REFL-2T body 3c10fea07c, a scene mesh-list row: spu3_vertex_emissive_fog.
float4 sp_38191a544f04(VSOut i, MaterialPass p) { return spu3_vertex_emissive_fog(i, float3(1.9188745f, 5.0f, 4.87149763f)); }
