// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=ca5cd8a944a9 fn=sp_ca5cd8a944a9
// @slots 27,28,29,26,31,32
// @oracle set=2AE33372076D89B1 element=0 model=static live=1
// cdb274a34e35's body (sps_lm_static_detail) with parallax occlusion on mpl_cbt_plastic_a_tile_geo_hgt:
// sps_lm_static_detail_parallax.
float4 sp_ca5cd8a944a9(VSOut i, MaterialPass p) { return sps_lm_static_detail_parallax(i, p); }
