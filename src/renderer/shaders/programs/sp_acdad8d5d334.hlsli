// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=acdad8d5d334 fn=sp_acdad8d5d334
// @slots 13
// @param 13 0 layer0.emissive.tint
// @param 14 1 layer0.emissive.tint
// @param 15 2 layer0.emissive.tint
// @param 16 0 layer0.emissive.intensity
// @param 53 0 layer0.uvtransform.uscale
// @param 54 0 layer0.uvtransform.vscale
// @param 55 0 layer0.uvtransform.uoffset
// @param 56 0 layer0.uvtransform.voffset
// @param 58 0 layer0.uvtransform.scrollspeed
// @param 104 0 emissivescale
// @oracle set=EA01904D3B54FC36 element=0 model=sgfwd live=1
// Layer 0's emissive map under layer0.uvtransform: spb_sgfwd_emissive_uv. (ps_EA01904D3B54FC36_e000_acdad8d5d334.ll:587-740)
#include "body_sgfwd.hlsli"
float4 sp_acdad8d5d334(VSOut i, MaterialPass p) { return spb_sgfwd_emissive_uv(i, p); }
