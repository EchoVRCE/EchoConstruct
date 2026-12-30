// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=1b8c75aeae41 fn=sp_1b8c75aeae41
// @slots 21,22,23,24,25,31,35,32,33,34
// @param 45 0 emissive.tintcolor
// @param 46 1 emissive.tintcolor
// @param 47 2 emissive.tintcolor
// @param 48 0 emissive.eyetintcolor
// @param 49 1 emissive.eyetintcolor
// @param 50 2 emissive.eyetintcolor
// @param 51 0 emissive.intensity
// @param 52 0 emissive.talkingintensity
// @param 53 0 emissive.thrusterintensity
// @param 54 0 emissive.handleftintensity
// @param 55 0 emissive.handrightintensity
// @param 57 0 emissive.bodyrim.tint
// @param 58 1 emissive.bodyrim.tint
// @param 59 2 emissive.bodyrim.tint
// @param 60 0 emissive.bodyrim.intensity
// @param 61 0 emissive.bodyrim.falloff
// @param 67 0 emissive.hitfx.flowoffset
// @param 74 0 emissive.hitfx.flowuvxform.scrollspeed
// @param 76 0 emissive.hitfx.shield.tint
// @param 77 1 emissive.hitfx.shield.tint
// @param 78 2 emissive.hitfx.shield.tint
// @param 79 0 emissive.hitfx.shield.intensity
// @param 88 0 emissive.hitfx.shield.uvxform.voffset
// @param 92 0 emissive.hitfx.stun.tint
// @param 93 1 emissive.hitfx.stun.tint
// @param 94 2 emissive.hitfx.stun.tint
// @param 95 0 emissive.hitfx.stun.intensity
// @param 111 0 emissive.scrolling.uscale
// @param 112 0 emissive.scrolling.vscale
// @param 113 0 emissive.scrolling.uscrollspeed
// @param 114 0 emissive.scrolling.vscrollspeed
// @param 116 0 emissive.scrolling.color0
// @param 117 1 emissive.scrolling.color0
// @param 118 2 emissive.scrolling.color0
// @param 120 0 emissive.scrolling.color1
// @param 121 1 emissive.scrolling.color1
// @param 122 2 emissive.scrolling.color1
// @param 123 0 isbody
// @oracle set=430B176FF29C1ACC element=0 model=actor live=1
// The actor-customization body (ps_430B176FF29C1ACC_e000_1b8c75aeae41.ll): spba_body, its scrolling emissive at UV2 (the preview's
// TEXCOORD1 [I]).
#include "body_actor.hlsli"

float4 sp_1b8c75aeae41(VSOut i, MaterialPass p) { return spba_body(i, p, i.uv1); }
