// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=1b5fb15f0aa4 fn=sp_1b5fb15f0aa4
// @slots 31,30,29,32,34,37,38
// @oracle set=2EEE102E79E55285 element=0 model=dynlit3 live=1
#include "body_w04d_volume_static.hlsli"
// G-LIT-DECAL-LM-VOL-2T body e40467d1e8 (ps_2EEE102E79E55285_e000_1b5fb15f0aa4.ll): e5687acffd's spb_w04d_vol_static_layer with a
// (1, 0.2349, 0.3838) glow; slots traced per sample site. The decal clusters stay empty (no decal buffer).
float4 sp_1b5fb15f0aa4(VSOut i, MaterialPass p) { return spb_w04d_vol_static_layer_glow(i, p, float3(1.0f, 0.234895214f, 0.383774906f)); }
