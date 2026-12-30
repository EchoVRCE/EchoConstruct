// Compiled on every build so a drift in bake_layout.hlsli fails dxc's static_asserts, not BK3's
// first dispatch. It binds every layout so each struct is also instantiated as a buffer element.
#include "bake_layout.hlsli"

StructuredBuffer<BakeVertex>      vertices       : register(t0);
StructuredBuffer<BakeGeometry>    geometries     : register(t1);
StructuredBuffer<BakeInstance>    instances      : register(t2);
StructuredBuffer<BakeMaterial>    materials      : register(t3);
StructuredBuffer<BakeLight>       lights         : register(t4);
StructuredBuffer<BakeLightNode>   light_nodes    : register(t5);
StructuredBuffer<BakeEmitter>     emitters       : register(t6);
StructuredBuffer<BakeEmissiveTri> emissive_tris  : register(t7);
StructuredBuffer<BakeTexel>       texels         : register(t8);
StructuredBuffer<BakeVolumeProbe> volume_probes  : register(t9);
StructuredBuffer<BakePointSample> point_samples  : register(t10);
StructuredBuffer<BakeLightRegion> light_regions  : register(t11);
RWStructuredBuffer<BakeAccum>     accum          : register(u0);
ConstantBuffer<BakeTileConstants> tile           : register(b0);

[numthreads(1, 1, 1)]
void cs_layout_check(uint i : SV_DispatchThreadID) {
    accum[i].pad = vertices[i].uv0.x + (float)geometries[i].material + instances[i].world[0]
                 + materials[i].pad + lights[i].range + light_nodes[i].power + (float)emitters[i].kind
                 + emissive_tris[i].cdf + texels[i].world_size + volume_probes[i].pos.x + point_samples[i].nrm.y
                 + light_regions[i].to_unit[0].w
                 + (float)tile.pass;
}
