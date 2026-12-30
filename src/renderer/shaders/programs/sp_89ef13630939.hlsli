// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=89ef13630939 fn=sp_89ef13630939
// @slots 28,29,26,27,32
// @oracle set=61F0419D146AB989 element=0 model=static live=1
// G-LIT-DECAL-LM-2T, the combat levels' static mesh (fission_cargobay's 149 rows): sps_lm_static_detail. Beside
// 8C71 it reads the probe and light mask from LPIDX and splits the directional light by dl (sps_dir_light). The
// decal clusters stay empty in the oracle: the decal term and its edits to the surface are not checked.
float4 sp_89ef13630939(VSOut i, MaterialPass p) { return sps_lm_static_detail(i, p); }
