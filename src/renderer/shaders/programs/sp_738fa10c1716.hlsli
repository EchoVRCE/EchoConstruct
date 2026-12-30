// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=738fa10c1716 fn=sp_738fa10c1716
// @slots 13,20
// @param 13 0 layer0.emissive.tint
// @param 14 1 layer0.emissive.tint
// @param 15 2 layer0.emissive.tint
// @param 16 0 layer0.emissive.intensity
// @param 189 0 layer1.layerblend.blendfade
// @param 193 0 layer1.layerblend.maskuvtransform.uscale
// @param 194 0 layer1.layerblend.maskuvtransform.vscale
// @param 195 0 layer1.layerblend.maskuvtransform.uoffset
// @param 196 0 layer1.layerblend.maskuvtransform.voffset
// @param 198 0 layer1.layerblend.maskuvtransform.scrollspeed
// @param 200 0 layer1.layerblend.customheightscale
// @param 201 0 layer1.layerblend.customheightoffset
// @param 202 0 layer1.layerblend.invertcustomheight
// @param 205 0 layer1.layerblend.blendweightscale
// @param 206 0 layer1.layerblend.blendweightoffset
// @param 212 0 layer1.layerblend.emissiveblendfactor
// @param 232 0 emissivescale
// @oracle set=773333040305A17A element=2 model=sgfwd live=1
// Layer 0's emissive darkened by layer 1's masked blend: spb_sgfwd_masked. (ps_773333040305A17A_e002_738fa10c1716.ll:784-974)
#include "body_sgfwd.hlsli"
float4 sp_738fa10c1716(VSOut i, MaterialPass p) { return spb_sgfwd_masked(i, p); }
