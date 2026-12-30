#ifndef ECHO_BAKE_FACING_HLSLI
#define ECHO_BAKE_FACING_HLSLI

// Which side of a scene triangle a ray meets, by the rule shade() and the inside-geometry count use:
// the geometric normal turned to the side its vertex normals point to, never the winding. The
// includer declares vertices (t1), indices (t2), geometries (t3) and instances (t4).

#include "bake_layout.hlsli"

float3 xform_point(float m[12], float3 p) {
    return float3(m[0] * p.x + m[1] * p.y + m[2] * p.z + m[3],
                  m[4] * p.x + m[5] * p.y + m[6] * p.z + m[7],
                  m[8] * p.x + m[9] * p.y + m[10] * p.z + m[11]);
}
float3 xform_dir(float m[12], float3 d) {
    return float3(m[0] * d.x + m[1] * d.y + m[2] * d.z,
                  m[4] * d.x + m[5] * d.y + m[6] * d.z,
                  m[8] * d.x + m[9] * d.y + m[10] * d.z);
}

struct Corner { uint geometry; uint i0, i1, i2; };
Corner corner_of(uint row, uint geometry_local, uint prim) {
    Corner c;
    c.geometry = instances[row].geometry_base + geometry_local;
    const BakeGeometry g = geometries[c.geometry];
    const uint i = g.first_index + prim * 3;
    c.i0 = g.vertex_base + indices[i];
    c.i1 = g.vertex_base + indices[i + 1];
    c.i2 = g.vertex_base + indices[i + 2];
    return c;
}

float3 front_normal(BakeInstance ins, BakeVertex v0, BakeVertex v1, BakeVertex v2, float2 bary) {
    const float3 p0 = xform_point(ins.world, v0.pos), p1 = xform_point(ins.world, v1.pos),
                 p2 = xform_point(ins.world, v2.pos);
    const float3 face = cross(p1 - p0, p2 - p0);
    const float w0 = 1.0f - bary.x - bary.y;
    const float3 shading = xform_dir(ins.normal_world, v0.nrm * w0 + v1.nrm * bary.x + v2.nrm * bary.y);
    float3 n = dot(face, face) > 0.0f ? normalize(face) : float3(0.0f, 0.0f, 1.0f);
    if (dot(n, shading) < 0.0f) n = -n;
    return n;
}

bool meets_front(uint row, uint geometry_local, uint prim, float2 bary, float3 ray_dir) {
    const Corner c = corner_of(row, geometry_local, prim);
    return dot(front_normal(instances[row], vertices[c.i0], vertices[c.i1], vertices[c.i2], bary), ray_dir) < 0.0f;
}

// A light's housing (BakeLight.fixtures: the light sits inside it) stops a ray toward the light only where the
// ray meets a face's back: the light gets out through it, and it still shadows what lies behind it.
bool housing_passes(uint4 fixtures, uint row, uint geometry_local, uint prim, float2 bary, float3 ray_dir) {
    return any(fixtures == instances[row].owner) && meets_front(row, geometry_local, prim, bary, ray_dir);
}

#endif
