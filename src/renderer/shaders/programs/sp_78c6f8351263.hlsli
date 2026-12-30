// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=78c6f8351263 fn=sp_78c6f8351263
// @oracle set=FE228101FD79700F element=0 model=small3 live=1
// G-LIT-DECAL-REFL-2T body 3c10fea07c, a scene mesh-list row: spu3_vertex_emissive_fog.
float4 sp_78c6f8351263(VSOut i, MaterialPass p) { return spu3_vertex_emissive_fog(i, float3(5.0f, 5.0f, 5.0f)); }
