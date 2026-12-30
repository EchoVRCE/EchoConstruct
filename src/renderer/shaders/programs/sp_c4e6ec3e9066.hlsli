// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=c4e6ec3e9066 fn=sp_c4e6ec3e9066
// @slots 21
// @oracle set=F0A95C14B93CF69F element=0 model=unlit
// G-LIT-LM-EXPO-1T (body 6eb4b0f0b9): 3921f2d27e98's glow in another colour, spu_wire_glow.
float4 sp_c4e6ec3e9066(VSOut i, MaterialPass p) { return spu_wire_glow(i, p, float3(0.191445306f, 2.08224249f, 3.0f)); }
