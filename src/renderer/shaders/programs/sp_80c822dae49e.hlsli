// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=80c822dae49e fn=sp_80c822dae49e
// @slots 22,23,20,21,26
// @oracle set=CB36757D9DE7EB1D element=0 model=dynlit3 live=1
// G-LIT-DECAL-LM-VOL-REFL-2T (body 0bea750703), the combat levels' dynamic composite mesh: spd3_composite_detail.
// The decal loop edits the surface and adds emissive only where a decal covers it; with the preview's empty
// clusters it folds to 0, as 89ef13630939's does. SV_Target1 (velocity) is not modelled.
float4 sp_80c822dae49e(VSOut i, MaterialPass p) { return spd3_composite_detail(i, p); }
