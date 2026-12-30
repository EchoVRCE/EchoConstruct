// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=cbe1ea1ce3ee fn=sp_cbe1ea1ce3ee
// @oracle set=C87ACC034E07C745 element=0 model=volume live=1
// G-LIT-DECAL-VOL-REFL-2T, body 0d7251b0bf: ed2bce7138c6 with emissive COLOR.rgb x (5 pow(0, 2.2) = 0, 2.023, 4.914) (ll:658-664).
// SV_Target1 (velocity) is not modelled.
#include "body_decal_volume.hlsli"
float4 sp_cbe1ea1ce3ee(VSOut i, MaterialPass p) { return spb_decal_volume(i, i.vtxcol * float3(0.0f, 2.02270341f, 4.9141326f)); }
