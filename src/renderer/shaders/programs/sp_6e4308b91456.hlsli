// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=6e4308b91456 fn=sp_6e4308b91456
// @slots 32,33,30,31,34,37,38
// @oracle set=F654BC269D0F03CB element=0 model=dynlit3 live=1
#include "body_w04d_volume_static.hlsli"
// G-LIT-DECAL-LM-VOL-2T body e5687acffd (ps_F654BC269D0F03CB_e000_6e4308b91456.ll): spb_w04d_vol_static_layer, slots
// traced per sample site. The decal clusters stay empty (no decal buffer): their loop folds to 0 over the layered surface.
float4 sp_6e4308b91456(VSOut i, MaterialPass p) { return spb_w04d_vol_static_layer(i, p); }
