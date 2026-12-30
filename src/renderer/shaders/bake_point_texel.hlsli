#ifndef ECHO_BAKE_POINT_TEXEL_HLSLI
#define ECHO_BAKE_POINT_TEXEL_HLSLI

// Point-chart texels (bake_layout.hlsli): each sample is taken at one of the texel's surface points, on
// that point's hemisphere. A direction is then reached only by the points facing it, so a sample along
// `dir` is weighted by the inverse of that share: the texel holds the average radiance its surface sees
// in each direction, and the renderer's lobe gives every normal of the mesh the light it would see.

#include "bake_layout.hlsli"

bool is_point_texel(BakeTexel x) { return x.world_size < 0.0f; }

BakePointSample point_sample(StructuredBuffer<BakePointSample> rows, BakeTexel x, uint s) {
    return rows[asuint(x.tan.x) + s % asuint(x.tan.y)];
}

float facing_share(StructuredBuffer<BakePointSample> rows, BakeTexel x, float3 dir) {
    const uint first = asuint(x.tan.x), count = asuint(x.tan.y);
    uint facing = 0;
    for (uint i = 0; i < count; ++i) facing += dot(rows[first + i].nrm, dir) > 0.0f ? 1u : 0u;
    return (float)max(facing, 1u) / (float)count;
}

#endif
