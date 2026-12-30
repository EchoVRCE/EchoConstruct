// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=2844d8f7e3fb fn=sp_2844d8f7e3fb
// @slots 28,27,24,26,31,31
// @oracle set=4C92693B8EA222CD element=0 model=static live=1
// @target1 computed
// 158f76c8dc56's glass (family B) on ps_4C92693B8EA222CD_e000_2844d8f7e3fb.ll with kd = diffuse x 0.2184, a back
// transmittance of 0.0999, the back map x 0.2084 (:687-689 -> :1342-1346) and the behind map unscaled. k 4 and
// k 5 share one SGShaderInputs field.
#include "body_lm_static_glass.hlsli"
float4 sp_2844d8f7e3fb(VSOut i, MaterialPass p) {
    return spb_lm_static_glass_dl_b(i, p, 0.218360573f, 0.0999493003f, 0.20835954f, 1.0f);
}
