// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=e30c0c60296e fn=sp_e30c0c60296e
// @slots 20,21,18,19,22,24,25
// @oracle set=5F328C2A37552F53 element=0 model=w04c live=1
#include "body_w04c_meshlist_glow.hlsli"
// G-LIT-DECAL-LM-REFL-2T body 0a1a39ed13 (celebration_room_orange), a scene mesh-list PS: spb_w04c_meshlist_glow with
// an orange glow (0.5, 0.0935, 0.5 * pow(0, 2.2) = 0) (:904-917). Lightmap, probe and masks as sp_217413668764: the
// row's TEXCOORD4 page and reflectioncb through LPIDX / PROBE (dl byte 0xFF [I]). The decal clusters stay empty:
// their loop folds to 0.
float4 sp_e30c0c60296e(VSOut i, MaterialPass p) {
    return spb_w04c_meshlist_glow(i, p, float3(0.5f, 0.0934943929f, 0.0f));
}
