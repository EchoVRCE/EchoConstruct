// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=607b6e28b912 fn=sp_607b6e28b912
// @oracle set=47579EC750F94D97 element=0 model=volume live=1
// G-LIT-DECAL-VOL-REFL-2T, body f6c215f996: ed2bce7138c6 with emissive COLOR.rgb x 5 (ll:657-659).
// SV_Target1 (velocity) is not modelled.
#include "body_decal_volume.hlsli"
float4 sp_607b6e28b912(VSOut i, MaterialPass p) { return spb_decal_volume(i, i.vtxcol * 5.0f); }
