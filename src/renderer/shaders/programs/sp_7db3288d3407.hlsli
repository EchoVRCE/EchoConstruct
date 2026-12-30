// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=7db3288d3407 fn=sp_7db3288d3407
// @slots 15,16
// @param 0 0 layer0_albedo_map_uoffset
// @oracle set=DCA620BB129E4E9B element=0 model=unlit live=1
// The flipbook ring at k_time0 x 6, BLEND side unlit: bpu_flipbook_ring_tinted. (ps_DCA620BB129E4E9B_e000_7db3288d3407.ll:364-476)
float4 sp_7db3288d3407(VSOut i, MaterialPass p) { return bpu_flipbook_ring_tinted(i, p, shader_time * 6.0f, float3(0.000535103958f, 0.0902305022f, 0.129999995f)); }
