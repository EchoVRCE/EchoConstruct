// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=032390f38738 fn=sp_032390f38738
// @slots 29,27,30,28,32
// @oracle set=12969F08BA5CA089 element=0 model=static live=1
// G-LIT-DECAL-LM-2T body 5bbaa08e3e: 89ef13630939 with the slots moved and the wave detail at uv, scaled 0.06.
// The decal clusters stay empty (no decal buffer): their loop folds to 0 over the textured surface.
float4 sp_032390f38738(VSOut i, MaterialPass p) { return spl3_lm_static_detail_at(i, p, i.uv, 0.0599999987f); }
