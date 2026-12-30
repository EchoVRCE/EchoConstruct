// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=e5c751d78fc2 fn=sp_e5c751d78fc2
// @slots 18,21
// @param 13 0 layer0.emissive.tint
// @param 14 1 layer0.emissive.tint
// @param 15 2 layer0.emissive.tint
// @param 16 0 layer0.emissive.intensity
// @param 29 0 layer0.emissive.uvtransform.uscale
// @param 30 0 layer0.emissive.uvtransform.vscale
// @param 31 0 layer0.emissive.uvtransform.uoffset
// @param 32 0 layer0.emissive.uvtransform.voffset
// @param 34 0 layer0.emissive.uvtransform.scrollspeed
// @param 101 0 layer1.emissive.tint
// @param 102 1 layer1.emissive.tint
// @param 103 2 layer1.emissive.tint
// @param 104 0 layer1.emissive.intensity
// @param 149 0 layer1.layerblend.blendfade
// @param 165 0 layer1.layerblend.blendweightscale
// @param 166 0 layer1.layerblend.blendweightoffset
// @param 172 0 layer1.layerblend.emissiveblendfactor
// @param 190 0 opacityscale
// @param 192 0 emissivescale
// @oracle set=06E6F73A08425468 element=1 model=sgfwd live=1
// Two emissive layers, layer 1 at UV1 under its blend: spb_sgfwd_two_layer. (ps_06E6F73A08425468_e001_e5c751d78fc2.ll:656-765)
#include "body_sgfwd.hlsli"
float4 sp_e5c751d78fc2(VSOut i, MaterialPass p) { return spb_sgfwd_two_layer(i, p); }
