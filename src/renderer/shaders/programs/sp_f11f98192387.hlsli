// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=f11f98192387 fn=sp_f11f98192387
// @slots 33,29,30,32,34,36,37
// @oracle set=C0919AE382F94EA9 element=0 model=dynlit3 live=1
#include "body_w04d_volume_static.hlsli"
// G-LIT-DECAL-LM-VOL-2T body e5687acffd (ps_C0919AE382F94EA9_e000_f11f98192387.ll): spb_w04d_vol_static_layer, slots
// traced per sample site. The decal clusters stay empty (no decal buffer): their loop folds to 0 over the layered surface.
float4 sp_f11f98192387(VSOut i, MaterialPass p) { return spb_w04d_vol_static_layer(i, p); }
