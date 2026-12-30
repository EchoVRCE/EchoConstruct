// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=3921f2d27e98 fn=sp_3921f2d27e98
// @slots 21
// @oracle set=6FED9B522922F4CB element=0 model=unlit
// G-LIT-LM-EXPO-1T (body 6eb4b0f0b9): the wireframe glow, spu_wire_glow; its LIGHTUV, LPIDX and TANGENT go unread.
float4 sp_3921f2d27e98(VSOut i, MaterialPass p) { return spu_wire_glow(i, p, float3(3.0f, 0.471843243f, 1.19788194f)); }
