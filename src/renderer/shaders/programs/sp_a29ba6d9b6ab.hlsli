// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=a29ba6d9b6ab fn=sp_a29ba6d9b6ab
// @slots 15
// @oracle set=DFFB29633A5D272B element=0 model=unlit live=1
// @target1 unit
// combustion mesh-list logo (ps_DFFB29633A5D272B_e000_a29ba6d9b6ab.ll): dyson's bp_A8E1D210B2E67B63 code, bpu_logo.
float4 sp_a29ba6d9b6ab(VSOut i, MaterialPass p) { return bpu_logo(i, p, 0.5f); }
