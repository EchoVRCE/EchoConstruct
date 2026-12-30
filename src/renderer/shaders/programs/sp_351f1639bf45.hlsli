// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=351f1639bf45 fn=sp_351f1639bf45
// @slots 15,16
// @param 0 0 layer0_albedo_map_uoffset
// @oracle set=24EAB6D4AAA50733 element=0 model=unlit live=1
// The flipbook ring at k_time0 x 4 + 8, BLEND side unlit: bpu_flipbook_ring_tinted. (ps_24EAB6D4AAA50733_e000_351f1639bf45.ll:364-477)
float4 sp_351f1639bf45(VSOut i, MaterialPass p) { return bpu_flipbook_ring_tinted(i, p, shader_time * 4.0f + 8.0f, float3(6.78883662e-05f, 0.0208224244f, 0.0299999993f)); }
