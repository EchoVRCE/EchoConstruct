// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=03eba56b7460 fn=sp_03eba56b7460
// @slots 18
// @param 13 0 layer1.emissive.tint
// @param 14 1 layer1.emissive.tint
// @param 15 2 layer1.emissive.tint
// @param 16 0 layer1.emissive.intensity
// @param 29 0 layer1.emissive.uvtransform.uscale
// @param 30 0 layer1.emissive.uvtransform.vscale
// @param 31 0 layer1.emissive.uvtransform.uoffset
// @param 32 0 layer1.emissive.uvtransform.voffset
// @param 34 0 layer1.emissive.uvtransform.scrollspeed
// @param 125 0 layer1.layerblend.blendfade
// @param 141 0 layer1.layerblend.blendweightscale
// @param 142 0 layer1.layerblend.blendweightoffset
// @param 148 0 layer1.layerblend.emissiveblendfactor
// @param 149 0 layer1.layerblend.opacityblendfactor
// @param 166 0 opacityscale
// @param 168 0 emissivescale
// @oracle set=25BF6814A142A9B2 element=0 model=sgfwd live=1
// One emissive layer under its layer blend: spb_sgfwd_blended. (ps_25BF6814A142A9B2_e000_03eba56b7460.ll:629-720)
#include "body_sgfwd.hlsli"
float4 sp_03eba56b7460(VSOut i, MaterialPass p) { return spb_sgfwd_blended(i, p); }
