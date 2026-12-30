// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=6141f8456948 fn=sp_6141f8456948
// @slots 20,22,21
// @oracle set=533369F2997C8F29 element=0 model=dynlit3 live=1
// Body 3e118d233e (the representative): spd3_swatch. The decal loop folds to 0
// with the preview's empty clusters (sp_80c822dae49e). SV_Target1 is not modelled.
float4 sp_6141f8456948(VSOut i, MaterialPass p) { return spd3_swatch(i, p, 0.221000001f); }
