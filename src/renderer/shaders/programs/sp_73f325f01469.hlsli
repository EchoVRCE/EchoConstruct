// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=73f325f01469 fn=sp_73f325f01469
// @slots 15
// @oracle set=2192C9D05627636F element=0 model=unlit live=1
// @target1 unit
// combustion mesh-list logo (ps_2192C9D05627636F_e000_73f325f01469.ll): dyson's bp_9E25CFA6134CFE4D code, bpu_logo.
float4 sp_73f325f01469(VSOut i, MaterialPass p) { return bpu_logo(i, p, 0.255698949f); }
