// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=bdb01b14fc8e fn=sp_bdb01b14fc8e
// @held never drawn at rest (W09): all 90 CModelCR rows naming its mesh list 0CF37F5C31D54ED4 (every combat parent and lobby_b_combat) lack component_flags 0x10 StartVisible (SModelCD::SProperties Inspect names the bit). InitModelCI copies that bit (bitwords2) to the instance and calls CNode3D::SetVisible(0) (which unregisters the render proxy); CModelCS applies SetVisible(StartVisible), so these models have no render node until gameplay shows them
// @oracle set=29CE6F8864213B15 element=0 model=unlit
// G-UNLIT-1T (body af80b546f2): a constant green, (pow(0, 2.2), 1, pow(0, 2.2), 1) clamped to [0, 11000]; it reads
// no input.
float4 sp_bdb01b14fc8e(VSOut i, MaterialPass p) { return bpu_out(bp_emissive(float3(bpu_pow22_zero(), 1.0f, bpu_pow22_zero())), 1.0f); }
