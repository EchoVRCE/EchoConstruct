// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// Shared bodies of packet W06's small lit-family dynamics (model=small3): included by their modules.
#ifndef SPB_W06L
#define SPB_W06L

// Body 44d148960d, G-LIT-1T (ps_13ED422C1B684B6F_e000_08d2d7fa5199.ll:403-530): the combat minimap decal. Its one
// map's rgb through the perframe fog at the eye distance, alpha sat(map.a^2.2), discarded at <= 1e-4 (fcmp ugt: NaN
// keeps the pixel). Despite the family name it reads no light. k 0 = the decal colour map.
float4 spb_w06l_emissive_fog(VSOut i, MaterialPass p) {
    const float4 e = bp_tex(p, 0u, i.uv);
    const float a = saturate(bpu_pow22(e.a));
    if (a <= 9.99999975e-05f) discard;
    return bpu_out(bpl_perframe_fog(bp_emissive(e.rgb), length(camera_pos - i.world), i.world.y), a);
}

#endif
