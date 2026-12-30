// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=059f698e3ffc fn=sp_059f698e3ffc
// @slots 19,17,20,18,22,24,26
// @oracle set=9CFD3EF99A0EA9BD element=0 model=w04c live=1
#include "body_w04c_meshlist_glow.hlsli"
// G-LIT-DECAL-LM-REFL-2T body 45f9f01e3a (celebration_room_blue), a scene mesh-list PS: spb_w04c_meshlist_glow with a
// cyan glow (0.0892, 1, 1) (:922-925). Lightmap, probe and masks as sp_217413668764: the row's TEXCOORD4 page and
// reflectioncb through LPIDX / PROBE (dl byte 0xFF [I]). The decal clusters stay empty: their loop folds to 0.
float4 sp_059f698e3ffc(VSOut i, MaterialPass p) {
    return spb_w04c_meshlist_glow(i, p, float3(0.0891932845f, 1.0f, 1.0f));
}
