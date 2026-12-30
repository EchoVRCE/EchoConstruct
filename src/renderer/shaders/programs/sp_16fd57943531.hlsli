// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=16fd57943531 fn=sp_16fd57943531
// @slots 20
// @oracle set=A257633059725A47 element=0 model=dynlit3 live=1
// The payload decal (ps_A257633059725A47_e000_16fd57943531.ll): spd3_flat_tinted_cutout. k 0 = veh_payload_a_decal_clr.
float4 sp_16fd57943531(VSOut i, MaterialPass p) { return spd3_flat_tinted_cutout(i, p); }
