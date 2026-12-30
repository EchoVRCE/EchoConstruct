// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=d6f7ad7407a9 fn=sp_d6f7ad7407a9
// @slots 20,18,19
// @param 0 0 layer0_emissive_tint_color
// @param 1 1 layer0_emissive_tint_color
// @param 2 2 layer0_emissive_tint_color
// @param 3 3 layer0_emissive_tint_color
// @oracle set=443DD47051F69DA1 element=0 model=vlit live=1
// @target1 unit
// G-LIT-LM-VOL-REFL-MP-2T, body 041e885b7f: the combat levels' rim-lit glowing shell (lobby_b_combat, fission, gauss),
// lit by its irradiance volume with lightmap AO (spb_w06v_rim_shell). Not modelled: the decal clusters, SV_Target1.
#include "body_w06v.hlsli"
float4 sp_d6f7ad7407a9(VSOut i, MaterialPass p) { return spb_w06v_rim_shell(i, p); }
