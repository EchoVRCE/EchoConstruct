// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=e954b482608b fn=sp_e954b482608b
// @slots 20,21,22
// @oracle set=B1128F04D34D807F element=0 model=dynlit3 live=1
// Body 3e118d233e (6141f8456948 permuted, roughness 0.2): spd3_swatch. The decal loop folds to 0
// with the preview's empty clusters (sp_80c822dae49e). SV_Target1 is not modelled.
float4 sp_e954b482608b(VSOut i, MaterialPass p) { return spd3_swatch(i, p, 0.200000003f); }
