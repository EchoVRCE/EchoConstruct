// NOTICE: parts of this file are adapted from, or describe, Echo VR's shaders, solely for interoperability (an
// accurate material preview). They are not original EchoConstruct work and this file is excluded from
// EchoConstruct's MIT licence. All rights belong to their respective owners (Echo VR's developer and publisher); no
// ownership is claimed, EchoConstruct is not affiliated with or endorsed by them, and the adapted parts will be
// removed on a rights holder's request. See NOTICE and LICENSE.
// The primary directional light's cascaded shadow, transcribed from the lightmapped static PS
// (ps_09.ll:4163-4723, RENDER_D3D12_FULL_0810): 4-moment shadow maps (Hamburger 4MSM with Peters'
// optimized quantization) read with one linear-clamp SampleLevel, no comparison and no PCF. Inside
// the cascades their result replaces DirOcc; DirOcc is only the fade target at the end of the last
// cascade. The includer declares cbuffer Frame's csm_* fields, csm_moments and lightmap_sampler.
// k_cascade_blend_edges is 0 in the engine (never written), so the edge blend between cascades is not drawn.
#ifndef CASCADE_TERM_HLSLI
#define CASCADE_TERM_HLSLI

// ps_09.ll:4477-4570: the moments at uvz.xy of cascade `slice`, depth-biased by 0.0004, to visibility.
float csm_msm_visibility(float3 uvz, uint slice) {
    const float4 q = csm_moments.SampleLevel(lightmap_sampler, float3(uvz.xy, float(slice)), 0.0f);
    const float q0 = q.x - 0.0359558836f;
    float4 b = float4(q0 * 0.222774416f + q.y * 0.0771972835f + q.z * 0.792698681f + q.w * 0.0319417566f,
                      q0 * 0.154967919f + q.y * 0.139462948f + q.z * 0.796341598f + q.w * -0.172282323f,
                      q0 * 0.145198897f + q.y * 0.212020218f + q.z * 0.725869417f + q.w * -0.27580148f,
                      q0 * 0.163127437f + q.y * 0.259143233f + q.z * 0.653909266f + q.w * -0.337613165f);
    b += (0.5f - b) * 3.00000011e-05f;
    const float z = uvz.z - 0.000400000019f;

    const float l32_d22 = b.z - b.x * b.y;
    const float d22 = b.y - b.x * b.x;
    const float sq_dev = b.w - b.y * b.y;
    const float d33_d22 = sq_dev * d22 - l32_d22 * l32_d22;
    const float inv_d22 = 1.0f / d22;
    const float l32 = inv_d22 * l32_d22;
    const float c1 = z - b.x;
    const float c2 = (z * z - b.y - l32 * c1) * (d22 / d33_d22);
    const float c1n = inv_d22 * c1 - c2 * l32;
    const float c0 = 1.0f - (c1n * b.x + c2 * b.y);
    const float p = c1n / c2;
    const float qq = c0 / c2;
    const float r = sqrt(p * p * 0.25f - qq);
    const float z1 = -0.5f * p - r;
    const float z2 = r - 0.5f * p;
    const bool beyond_z2 = z2 < z;
    const bool beyond_z1 = z1 < z;
    const float sw0 = beyond_z2 ? z1 : (beyond_z1 ? z : 0.0f);
    const float sw1 = beyond_z2 ? z : (beyond_z1 ? z1 : 0.0f);
    const float sw2 = beyond_z2 ? 1.0f : 0.0f;
    const float sw3 = beyond_z2 || beyond_z1 ? 1.0f : 0.0f;
    const float quotient = (sw0 * z2 + b.y - (sw0 + z2) * b.x) / ((z2 - sw1) * (z - z1));
    const float intensity = saturate(sw3 * quotient + sw2);
    return saturate((0.75f - intensity) * 1.33333337f);
}

// ps_09.ll:4175-4471 cascade choice and fade, :4705-4727 the combine with DirOcc.
float csm_primary_shadow(float3 world, float dir_occ) {
    const float4 wp = float4(world, 1.0f);
    const float3 p0 = float3(dot(csm_rows[0], wp), dot(csm_rows[1], wp), dot(csm_rows[2], wp));
    const int last = int(csm_count) - 1;
    int c = last;
    for (int i = last; i >= 0; --i) {
        const float3 q = abs(2.0f * csm_scales[i].xyz * (p0 + csm_offsets[i].xyz) - 1.0f) * csm_scales[i].w;
        if (all(q <= 1.0f)) c = i;
    }
    const float3 uvz = (p0 + csm_offsets[c].xyz) * csm_scales[c].xyz;
    const float depth = dot(world - camera_pos, eye_forward);
    const float range = c == 0 ? csm_splits[0] : csm_splits[c] - csm_splits[c - 1];
    const float3 edge = abs(2.0f * uvz - 1.0f) * csm_scales[c].w;
    // FMax [:4471], not a min: a pixel keeps its cascade until both the box edge and the split are behind it.
    const float fade = max(1.0f - max(max(edge.x, edge.y), edge.z), (csm_splits[c] - depth) / range);
    const float s0 = c < last || fade > 0.0f ? csm_msm_visibility(uvz, uint(c)) : 1.0f;
    if (c != last) return s0;
    const float t = saturate(fade * 10.0f);
    return t * t * (3.0f - 2.0f * t) * (s0 - dir_occ) + dir_occ;
}

#endif
