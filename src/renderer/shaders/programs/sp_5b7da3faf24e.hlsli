// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=5b7da3faf24e fn=sp_5b7da3faf24e
// @slots 22,20,19,21,29,27,28,31,30
// @oracle set=2080C91596DD96A5 element=0 model=volume live=1
// G-LIT-LM-VOL-REFL-MP-2T (body 27da528124), the blaster: 7f389fbc0f59's instructions on its own slots.
float4 sp_5b7da3faf24e(VSOut i, MaterialPass p) { return spv_weapon_2t(i, p); }
