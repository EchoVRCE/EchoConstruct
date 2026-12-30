// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=d4ec289bd1fd fn=sp_d4ec289bd1fd
// @oracle set=61E703A7FF59308B element=0 model=volume live=1
// G-LIT-DECAL-VOL-REFL-2T, body 4e210207fc: ed2bce7138c6 with emissive pow(0, 2.2) = 0 in all three channels: without decals the mesh draws its fogged black.
// SV_Target1 (velocity) is not modelled.
#include "body_decal_volume.hlsli"
float4 sp_d4ec289bd1fd(VSOut i, MaterialPass p) { return spb_decal_volume(i, float3(0.0f, 0.0f, 0.0f)); }
