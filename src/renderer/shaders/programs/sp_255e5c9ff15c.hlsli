// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=255e5c9ff15c fn=sp_255e5c9ff15c
// @slots 19,17,18,20,22
// @oracle set=5E8A78628196405D element=0 model=w04c live=1
#include "body_w08_meshlist_composite.hlsli"
// G-LIT-DECAL-LM-REFL-2T body 25a4763b8c (celebration rooms), a scene mesh-list PS: spb_w08_meshlist_composite, 17ff67167a37's code on its own slots. Lightmap,
// probe and masks as sp_217413668764: the row's TEXCOORD4 page and reflectioncb through LPIDX / PROBE (dl byte 0xFF
// [I]). The decal clusters stay empty: their loop folds to 0.
float4 sp_255e5c9ff15c(VSOut i, MaterialPass p) { return spb_w08_meshlist_composite(i, p); }
