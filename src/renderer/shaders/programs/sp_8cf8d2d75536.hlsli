// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=8cf8d2d75536 fn=sp_8cf8d2d75536
// @slots 32,33,29,31,34,36,37
// @oracle set=54DC36024DDAC741 element=0 model=dynlit3 live=1
#include "body_w04d_volume_static.hlsli"
// G-LIT-DECAL-LM-VOL-2T body e40467d1e8 (ps_54DC36024DDAC741_e000_8cf8d2d75536.ll): e5687acffd's spb_w04d_vol_static_layer with a
// (1, 0.2349, 0.3838) glow; slots traced per sample site. The decal clusters stay empty (no decal buffer).
float4 sp_8cf8d2d75536(VSOut i, MaterialPass p) { return spb_w04d_vol_static_layer_glow(i, p, float3(1.0f, 0.234895214f, 0.383774906f)); }
