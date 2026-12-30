// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=a9d6a6c0a9e3 fn=sp_a9d6a6c0a9e3
// @slots 19,21,24,29,31,34
// @param 13 0 layer0.emissive.tint
// @param 14 1 layer0.emissive.tint
// @param 15 2 layer0.emissive.tint
// @param 16 0 layer0.emissive.intensity
// @param 22 0 layer0.emissive.fade.nearstart
// @param 23 0 layer0.emissive.fade.nearend
// @param 24 0 layer0.emissive.fade.farstart
// @param 25 0 layer0.emissive.fade.farend
// @param 53 0 layer0.uvtransform.uscale
// @param 54 0 layer0.uvtransform.vscale
// @param 55 0 layer0.uvtransform.uoffset
// @param 56 0 layer0.uvtransform.voffset
// @param 58 0 layer0.uvtransform.scrollspeed
// @param 65 0 layer0.flowmap.uvtransform.uscale
// @param 66 0 layer0.flowmap.uvtransform.vscale
// @param 67 0 layer0.flowmap.uvtransform.uoffset
// @param 68 0 layer0.flowmap.uvtransform.voffset
// @param 70 0 layer0.flowmap.uvtransform.scrollspeed
// @param 71 0 layer0.flowmap.offset
// @param 129 0 layer1.emissive.tint
// @param 130 1 layer1.emissive.tint
// @param 131 2 layer1.emissive.tint
// @param 132 0 layer1.emissive.intensity
// @param 138 0 layer1.emissive.fade.nearstart
// @param 139 0 layer1.emissive.fade.nearend
// @param 140 0 layer1.emissive.fade.farstart
// @param 141 0 layer1.emissive.fade.farend
// @param 205 0 layer1.layerblend.blendfade
// @param 221 0 layer1.layerblend.blendweightscale
// @param 222 0 layer1.layerblend.blendweightoffset
// @param 228 0 layer1.layerblend.emissiveblendfactor
// @param 245 0 layer2.emissive.tint
// @param 246 1 layer2.emissive.tint
// @param 247 2 layer2.emissive.tint
// @param 248 0 layer2.emissive.intensity
// @param 254 0 layer2.emissive.fade.nearstart
// @param 255 0 layer2.emissive.fade.nearend
// @param 256 0 layer2.emissive.fade.farstart
// @param 257 0 layer2.emissive.fade.farend
// @param 261 0 layer2.emissive.uvtransform.uscale
// @param 262 0 layer2.emissive.uvtransform.vscale
// @param 263 0 layer2.emissive.uvtransform.uoffset
// @param 264 0 layer2.emissive.uvtransform.voffset
// @param 266 0 layer2.emissive.uvtransform.scrollspeed
// @param 297 0 layer2.flowmap.uvtransform.uscale
// @param 298 0 layer2.flowmap.uvtransform.vscale
// @param 299 0 layer2.flowmap.uvtransform.uoffset
// @param 300 0 layer2.flowmap.uvtransform.voffset
// @param 302 0 layer2.flowmap.uvtransform.scrollspeed
// @param 303 0 layer2.flowmap.offset
// @param 321 0 layer2.layerblend.blendfade
// @param 337 0 layer2.layerblend.blendweightscale
// @param 338 0 layer2.layerblend.blendweightoffset
// @param 344 0 layer2.layerblend.emissiveblendfactor
// @param 361 0 layer3.emissive.tint
// @param 362 1 layer3.emissive.tint
// @param 363 2 layer3.emissive.tint
// @param 364 0 layer3.emissive.intensity
// @param 370 0 layer3.emissive.fade.nearstart
// @param 371 0 layer3.emissive.fade.nearend
// @param 437 0 layer3.layerblend.blendfade
// @param 453 0 layer3.layerblend.blendweightscale
// @param 454 0 layer3.layerblend.blendweightoffset
// @param 460 0 layer3.layerblend.emissiveblendfactor
// @param 480 0 emissivescale
// @oracle set=15452003B5EDFAB6 element=5 model=sgfwd live=1
// Four flow-mapped emissive layers (ps_15452003B5EDFAB6_e005_a9d6a6c0a9e3.ll :1306-1569): spb_sgfwd_flow4.
#include "body_sgfwd.hlsli"
float4 sp_a9d6a6c0a9e3(VSOut i, MaterialPass p) { return spb_sgfwd_flow4(i, p, true); }
