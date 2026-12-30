// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=891ffaa3a5fc fn=sp_891ffaa3a5fc
// @slots 23,24
// @oracle set=AA61A3A547557F8D element=0 model=unlit live=1
// @target1 unit
#include "body_w06u.hlsli"
// 4aada7e8a656's program on ps_AA61A3A547557F8D_e000_891ffaa3a5fc.ll (slots traced per sample site): same constants.
float4 sp_891ffaa3a5fc(VSOut i, MaterialPass p) { return spb_w06u_splash(i, p, float3(0.5f, 0.364959717f, 0.306032807f)); }
