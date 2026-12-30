#ifndef ECHO_BAKE_TRANSPORT_HLSLI
#define ECHO_BAKE_TRANSPORT_HLSLI

// Light transport for the bake (BAKE design 4.3.3, BK5b): scene tables, hit shading, the alpha loop,
// next-event estimation through the light tree, and the diffuse path. The GI pass (bake_gi.hlsl)
// integrates it over lightmap texels; the volume pass (BK8b) over probe positions.
//
// Units follow BKL.md: a punctual light gives irradiance colour * intensity * punctual_factor * N.l,
// a surface reflects albedo / pi of it, emissive is outgoing radiance. Nothing here clamps, so the
// engine's negative fade band travels signed.

#include "bake_layout.hlsli"
#include "bake_lights.hlsli"

// Per-bake constants, root parameter 1.
struct BakeTransportConstants {
    uint material_count;       // the default material (a range without one) sits at this index
    uint node_count;
    uint directional_count;
    uint flags;                // kTransport*
    float3 ambient;            // radiance of a miss when kTransportAmbient
    uint emissive_node_count;  // the emissive NEE tree (gi_pass.cpp); 0: no emitter can be sampled
    float ambient_range;       // kTransportAmbientShortRange: the obscurance radius (kAoRadius)
    float3 ambient_below;      // the sky's radiance below the horizon: ambient in the GI pass, x ground_ratio for probes
};

static const uint kTransportAmbient = 1u;      // AmbientModel::ConstantSky
static const uint kTransportEmissive = 2u;     // emissive surfaces route InGi
static const uint kTransportDirectAtTexel = 4u;   // some light routes InGi: NEE at the texel can find one
static const uint kTransportEmissiveNee = 8u;     // emissive surfaces are also sampled by area (MIS)
static const uint kTransportNeeDropped = 16u;     // tests' must-fail: MIS weights kept, the NEE term dropped
static const uint kTransportAmbientShortRange = 32u;   // AmbientModel::ShortRangeSky: first ray only, by obscurance
// Diagnostics (ECHO_BAKE_MUTANT, gi_pass.cpp): at a path vertex on an added placement (kBakeInstanceNew), drop
// the light term, end the path after it, end the path before any term, or drop the emissive NEE term.
static const uint kTransportNewHitNoLight = 128u;
static const uint kTransportNewHitEnds = 256u;
static const uint kTransportNewHitBlack = 512u;
static const uint kTransportNewHitNoNee = 1024u;
static const uint kTransportAfterNewNoLight = 2048u;   // and the light term at every later vertex
// After such a vertex: drop emitters the path ray hits, the pass-through emitters it crosses, or emissive NEE.
static const uint kTransportAfterNewNoHitEmission = 4096u;
static const uint kTransportAfterNewNoCrossed = 8192u;
static const uint kTransportAfterNewNoNee = 16384u;
// Final bakes: every draw weighs each light. Doing so at the texel alone leaves bright spots on the arena's goal walls.
static const uint kTransportWeighLights = 32768u;

// BakeMaterial.flags
static const uint kMaterialClassMask = 3u;     // bakes::AlphaMode
static const uint kMaterialAlphaTest = 1u;
static const uint kMaterialTwoSided = 4u;
static const uint kMaterialVertexColour = 8u;   // emission x saturate(COLOR0.rgb)^2.2
static const uint kMaterialPassThrough = 16u;   // bakes::passes_light: stops no ray

// Non-opaque candidates one ray may test before it gives up, so no content can make a dispatch unbounded.
static const uint kMaxAlphaCandidates = 256u;

static const uint kRouteInGi = 0u;

// Where sample_direct runs: a path vertex takes every light in the tree; a lightmap texel or a volume
// probe only InGi lights. Stock's probes carry no Runtime* light's direct term, bouncing or not: dyson's
// sun moves them 0.10 stop under stock's own dirshadow (VOL_PARITY E2), and the engine adds that sun
// to volume-lit actors at runtime (GI_PARITY F4).
static const uint kDirectOnPath = 0u;
static const uint kDirectAtTexel = 1u;
static const float kPi = 3.14159265f;
static const float kRayOffset = 1.0e-3f;
static const float kFarRay = 1.0e4f;

ConstantBuffer<BakeTransportConstants> transport : register(b1);
RaytracingAccelerationStructure    scene            : register(t0);
StructuredBuffer<BakeVertex>       vertices         : register(t1);
StructuredBuffer<uint>             indices          : register(t2);
StructuredBuffer<BakeGeometry>     geometries       : register(t3);
StructuredBuffer<BakeInstance>     instances        : register(t4);
StructuredBuffer<BakeMaterial>     materials        : register(t6);
StructuredBuffer<BakeLight>        lights           : register(t7);
StructuredBuffer<BakeLightNode>    light_nodes      : register(t8);
StructuredBuffer<BakeEmitter>      emitters         : register(t9);
StructuredBuffer<uint>             directional      : register(t10);
StructuredBuffer<uint4>            texture_table    : register(t11);   // first texel, width, height, srgb
StructuredBuffer<uint>             texture_texels   : register(t12);   // RGBA8, row-major, mip 0
StructuredBuffer<BakeEmissiveNode>    emissive_nodes    : register(t13);
StructuredBuffer<BakeEmissiveCluster> emissive_clusters : register(t14);
StructuredBuffer<BakeEmissiveTri>     emissive_tris     : register(t15);   // {row, geometry, prim, area cdf}
StructuredBuffer<uint>                emissive_lookup   : register(t16);   // [row] -> block; block[geometry] -> cluster
StructuredBuffer<uint>                vertex_colours    : register(t17);   // COLOR0 RGBA8 per vertex, white when none
StructuredBuffer<BakeLightRegion>     light_regions     : register(t19);

#include "bake_facing.hlsli"

uint pcg(uint v) {
    const uint s = v * 747796405u + 2891336453u;
    const uint w = ((s >> ((s >> 28u) + 4u)) ^ s) * 277803737u;
    return (w >> 22u) ^ w;
}
float u01(uint h) { return (h >> 8) * (1.0f / 16777216.0f); }

// A stream of hashed uniforms for one (texel, sample): dimension d of the path.
struct Rng { uint state; };
float next_u(inout Rng r) { r.state = pcg(r.state); return u01(r.state); }


void basis(float3 n, out float3 t, out float3 b) {
    const float s = n.z >= 0.0f ? 1.0f : -1.0f;
    const float a = -1.0f / (s + n.z);
    const float c = n.x * n.y * a;
    t = float3(1.0f + s * n.x * n.x * a, s * c, -s * n.x);
    b = float3(c, s + n.y * n.y * a, -n.y);
}
float3 cosine_dir(float3 n, float u0, float u1) {
    float3 t, b;
    basis(n, t, b);
    const float r = sqrt(u0), phi = 6.2831853f * u1;
    return normalize(t * (r * cos(phi)) + b * (r * sin(phi)) + n * sqrt(max(0.0f, 1.0f - u0)));
}
float3 uniform_hemisphere_dir(float3 n, float u0, float u1) {
    float3 t, b;
    basis(n, t, b);
    const float r = sqrt(max(0.0f, 1.0f - u0 * u0)), phi = 6.2831853f * u1;
    return normalize(t * (r * cos(phi)) + b * (r * sin(phi)) + n * u0);
}

// Real SH to order 2, the basis and order of bakes::irradiance_from_sh9 (gi_fit.cpp).
void sh9_basis(float3 d, out float y[9]) {
    y[0] = 0.282095f;
    y[1] = 0.488603f * d.y;
    y[2] = 0.488603f * d.z;
    y[3] = 0.488603f * d.x;
    y[4] = 1.092548f * d.x * d.y;
    y[5] = 1.092548f * d.y * d.z;
    y[6] = 0.315392f * (3.0f * d.z * d.z - 1.0f);
    y[7] = 1.092548f * d.x * d.z;
    y[8] = 0.546274f * (d.x * d.x - d.y * d.y);
}

BakeMaterial material_of(BakeGeometry g) {
    return materials[g.material < transport.material_count ? g.material : transport.material_count];
}

float srgb_to_linear(float c) {
    return c <= 0.04045f ? c / 12.92f : pow((c + 0.055f) / 1.055f, 2.4f);
}

float4 texel_rgba(uint first, uint width, uint x, uint y) {
    const uint v = texture_texels[first + y * width + x];
    return float4(v & 0xFFu, (v >> 8) & 0xFFu, (v >> 16) & 0xFFu, v >> 24) * (1.0f / 255.0f);
}

// Bilinear, wrapped, at mip 0; colour decoded from sRGB when the texture is sRGB (alpha never is).
float4 sample_texture(uint index, float2 uv) {
    const uint4 t = texture_table[index];
    const float2 p = uv * float2(t.y, t.z) - 0.5f;
    const float2 f = frac(p);
    const int2 base = int2(floor(p));
    const uint x0 = (uint)((base.x % (int)t.y + (int)t.y) % (int)t.y), x1 = (x0 + 1) % t.y;
    const uint y0 = (uint)((base.y % (int)t.z + (int)t.z) % (int)t.z), y1 = (y0 + 1) % t.z;
    float4 c = lerp(lerp(texel_rgba(t.x, t.y, x0, y0), texel_rgba(t.x, t.y, x1, y0), f.x),
                    lerp(texel_rgba(t.x, t.y, x0, y1), texel_rgba(t.x, t.y, x1, y1), f.x), f.y);
    if (t.w != 0u) c.rgb = float3(srgb_to_linear(c.r), srgb_to_linear(c.g), srgb_to_linear(c.b));
    return c;
}

float3 vertex_colour(uint vertex) {
    const uint v = vertex_colours[vertex];
    return pow(float3(v & 0xFFu, (v >> 8) & 0xFFu, (v >> 16) & 0xFFu) * (1.0f / 255.0f), 2.2f);
}


float2 hit_uv(Corner c, float2 bary) {
    return vertices[c.i0].uv0 * (1.0f - bary.x - bary.y) + vertices[c.i1].uv0 * bary.x + vertices[c.i2].uv0 * bary.y;
}

// Whether a non-opaque candidate stops the ray: alpha-tested geometry by its cutoff, pass-through
// geometry (additive, or kept out of the engine's shadow maps) never. Other blended geometry is built opaque.
bool candidate_blocks(uint row, uint geometry_local, uint prim, float2 bary) {
    const Corner c = corner_of(row, geometry_local, prim);
    const BakeMaterial m = material_of(geometries[c.geometry]);
    const uint cls = m.flags & kMaterialClassMask;
    if ((m.flags & kMaterialPassThrough) != 0u) return false;
    if (cls != kMaterialAlphaTest || m.alpha_tex == kBakeNoIndex) return true;
    return sample_texture(m.alpha_tex, hit_uv(c, bary) * m.uv_scale + m.uv_offset).a >= m.alpha_cutoff;
}

struct Hit { bool found; uint row; uint geometry_local; uint prim; float2 bary; float t; };

// Emitting pass-through geometry stops no ray, but a path ray still meets its emission: trace_nearest keeps
// the nearest few it crossed so the path can add them MIS-weighted against their NEE (the lobby's blend
// 1/8 light strips, hundreds of m^2, are too large for NEE alone).
static const uint kMaxCrossedEmitters = 4u;
static Hit g_crossed[kMaxCrossedEmitters];
static uint g_crossed_count = 0u;

bool crossed_emitter(uint row, uint geometry_local) {
    const BakeMaterial m = material_of(geometries[instances[row].geometry_base + geometry_local]);
    return (m.flags & kMaterialPassThrough) != 0u && any(m.emissive != 0.0f) && (instances[row].flags & kBakeInstanceNoEmission) == 0u;
}

void note_crossed(uint row, uint geometry_local, uint prim, float2 bary, float t) {
    uint slot = g_crossed_count;
    if (slot == kMaxCrossedEmitters) {
        slot = 0u;
        for (uint k = 1u; k < kMaxCrossedEmitters; ++k)
            if (g_crossed[k].t > g_crossed[slot].t) slot = k;
        if (!(t < g_crossed[slot].t)) return;
    } else {
        ++g_crossed_count;
    }
    Hit h;
    h.found = true; h.row = row; h.geometry_local = geometry_local; h.prim = prim; h.bary = bary; h.t = t;
    g_crossed[slot] = h;
}

// A texel on a coarse LOD tier (a row that occludes nothing) traces its first rays through the back
// faces of its own placement: where the near tier stands proud of the coarse shell the ray starts
// inside it and would be buried. The placement's front faces still occlude and reflect, so the walls
// of a room-sized prop keep bounding its own floor. Cleared once a path leaves the texel.
static uint g_skip_owner = kBakeNoIndex;
// A texel of an added placement (kBakeInstanceNew) traces its first rays through the back faces of
// single-sided geometry, which the game culls: an import set against the back of a one-sided level
// mesh is not buried in it. Stock texels keep the stock rule. Cleared with g_skip_owner.
static bool g_pass_single_sided_backs = false;
bool skipped(uint row, uint geometry_local, uint prim, float2 bary, float3 dir) {
    const bool own = g_skip_owner != kBakeNoIndex && instances[row].owner == g_skip_owner;
    const bool single_sided = g_pass_single_sided_backs
                              && (material_of(geometries[instances[row].geometry_base + geometry_local]).flags & kMaterialTwoSided) == 0u;
    return (own || single_sided) && !meets_front(row, geometry_local, prim, bary, dir);
}
uint skip_flags() {
    return g_skip_owner != kBakeNoIndex || g_pass_single_sided_backs ? RAY_FLAG_FORCE_NON_OPAQUE : RAY_FLAG_NONE;
}

Hit trace_nearest(float3 origin, float3 dir) {
    RayDesc d;
    d.Origin = origin; d.TMin = 0.0f; d.Direction = dir; d.TMax = kFarRay;
    RayQuery<RAY_FLAG_NONE> q;
    q.TraceRayInline(scene, skip_flags(), 0xFF, d);
    uint candidates = 0u;
    g_crossed_count = 0u;
    while (q.Proceed()) {
        if (++candidates > kMaxAlphaCandidates) {
            q.Abort();
            break;
        }
        const uint row = q.CandidateInstanceID(), geometry_local = q.CandidateGeometryIndex(), prim = q.CandidatePrimitiveIndex();
        const float2 bary = q.CandidateTriangleBarycentrics();
        if (skipped(row, geometry_local, prim, bary, dir)) continue;
        if (candidate_blocks(row, geometry_local, prim, bary)) q.CommitNonOpaqueTriangleHit();
        else if (crossed_emitter(row, geometry_local)) note_crossed(row, geometry_local, prim, bary, q.CandidateTriangleRayT());
    }
    Hit h;
    h.found = q.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
    h.row = h.found ? q.CommittedInstanceID() : 0u;
    h.geometry_local = h.found ? q.CommittedGeometryIndex() : 0u;
    h.prim = h.found ? q.CommittedPrimitiveIndex() : 0u;
    h.bary = h.found ? q.CommittedTriangleBarycentrics() : float2(0.0f, 0.0f);
    h.t = h.found ? q.CommittedRayT() : kFarRay;
    return h;
}

bool visible(float3 origin, float3 dir, float t_max, uint4 fixtures) {
    RayDesc d;
    d.Origin = origin; d.TMin = 0.0f; d.Direction = dir; d.TMax = t_max;
    RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH> q;
    q.TraceRayInline(scene, skip_flags() | (fixtures.x != kBakeNoIndex ? RAY_FLAG_FORCE_NON_OPAQUE : RAY_FLAG_NONE), 0xFF, d);
    uint candidates = 0u;
    while (q.Proceed()) {
        if (++candidates > kMaxAlphaCandidates) {
            q.Abort();
            return false;
        }
        if (!skipped(q.CandidateInstanceID(), q.CandidateGeometryIndex(), q.CandidatePrimitiveIndex(),
                     q.CandidateTriangleBarycentrics(), dir)
            && !housing_passes(fixtures, q.CandidateInstanceID(), q.CandidateGeometryIndex(), q.CandidatePrimitiveIndex(),
                               q.CandidateTriangleBarycentrics(), dir)
            && candidate_blocks(q.CandidateInstanceID(), q.CandidateGeometryIndex(), q.CandidatePrimitiveIndex(),
                             q.CandidateTriangleBarycentrics()))
            q.CommitNonOpaqueTriangleHit();
    }
    return q.CommittedStatus() != COMMITTED_TRIANGLE_HIT;
}

bool visible(float3 origin, float3 dir, float t_max) { return visible(origin, dir, t_max, (uint4)kBakeNoIndex); }

// A hit seen from the ray: n faces the ray. `lit` is false on the back of one-sided geometry,
// which is black (the inside of a closed mesh must not leak light). `front` is geometric.
struct Surface { float3 pos; float3 n; float3 albedo; float3 emissive; bool lit; bool front; uint light_mask; uint material; };

// The solver's source-tagged GI pass (bake_gi_tag.hlsl) adds each contribution to its source's channel as
// well: transport is linear, so the channels sum to the texel's E(N). Sources: 0 the ambient sky, 1 + 2i
// light i's direct term at the texel, 2 + 2i its bounce, g_tag_material_base + m material m's emission.
static const uint kTagAmbient = 0u;
#ifdef BAKE_TAG
RWStructuredBuffer<uint> tag_out : register(u1);   // [slot] -> texel in set, then per slot per source rgb
static uint g_tag_base = 0xFFFFFFFFu;               // this texel's first channel word; none when not sampled
static float g_tag_weight = 0.0f;                    // E(N) per unit radiance along the current vertex-0 direction
static uint g_tag_material_base = 0u;
static const uint kBakeTagHeader = 1u << 20;         // the slot list: room for every texel of a 1024^2 set
void tag_add(uint source, float3 c) {
    if (g_tag_base == 0xFFFFFFFFu) return;
    const uint i = g_tag_base + source * 3u;
    tag_out[i] = asuint(asfloat(tag_out[i]) + c.x * g_tag_weight);
    tag_out[i + 1u] = asuint(asfloat(tag_out[i + 1u]) + c.y * g_tag_weight);
    tag_out[i + 2u] = asuint(asfloat(tag_out[i + 2u]) + c.z * g_tag_weight);
}
uint tag_material(uint m) { return g_tag_material_base + m; }
#define TAG(source, c) tag_add(source, c)
#else
#define TAG(source, c)
#endif

Surface shade(Hit h, float3 ray_dir) {
    const BakeInstance ins = instances[h.row];
    const Corner c = corner_of(h.row, h.geometry_local, h.prim);
    const BakeVertex v0 = vertices[c.i0], v1 = vertices[c.i1], v2 = vertices[c.i2];
    const float3 p0 = xform_point(ins.world, v0.pos), p1 = xform_point(ins.world, v1.pos),
                 p2 = xform_point(ins.world, v2.pos);
    const float w0 = 1.0f - h.bary.x - h.bary.y;
    Surface s;
    s.pos = p0 * w0 + p1 * h.bary.x + p2 * h.bary.y;
    s.light_mask = bake_instance_light_mask(ins);
    const float3 n = front_normal(ins, v0, v1, v2, h.bary);
    const uint material = geometries[c.geometry].material;
    const BakeMaterial m = material_of(geometries[c.geometry]);
    s.material = material < transport.material_count ? material : transport.material_count;
    const bool front = dot(n, ray_dir) < 0.0f;
    s.front = front;
    s.lit = front || (m.flags & kMaterialTwoSided) != 0u;
    s.n = front ? n : -n;
    const float2 uv = (v0.uv0 * w0 + v1.uv0 * h.bary.x + v2.uv0 * h.bary.y) * m.uv_scale + m.uv_offset;
    s.albedo = m.albedo;
    if (m.albedo_tex != kBakeNoIndex) s.albedo *= sample_texture(m.albedo_tex, uv).rgb;
    s.emissive = m.emissive;
    if (m.emissive_tex != kBakeNoIndex && any(m.emissive != 0.0f)) s.emissive *= sample_texture(m.emissive_tex, uv).rgb;
    if ((m.flags & kMaterialVertexColour) != 0u && any(m.emissive != 0.0f))
        s.emissive *= (vertex_colour(c.i0) * w0 + vertex_colour(c.i1) * h.bary.x + vertex_colour(c.i2) * h.bary.y)
                      * ins.emissive_tint;
    s.emissive *= ins.emission_gain;
    if ((ins.flags & kBakeInstanceRuntimeSurface) != 0u) s.emissive = dot(s.emissive, float3(0.2126f, 0.7152f, 0.0722f));
    if ((ins.flags & kBakeInstanceNoEmission) != 0u) s.emissive = 0.0f;
    return s;
}

// Power heuristic for a BSDF-sampled hit on an emitter that NEE could also have picked with pdf_nee.
float mis_power(float pdf_bsdf, float pdf_nee) {
    const float a = pdf_bsdf * pdf_bsdf, b = pdf_nee * pdf_nee;
    return a + b > 0.0f ? a / (a + b) : 0.0f;
}

bool emissive_nee_on() {
    return (transport.flags & (kTransportEmissive | kTransportEmissiveNee)) == (kTransportEmissive | kTransportEmissiveNee);
}

// power / max(d^2, r^2), or 0 when the node's sphere lies wholly behind the receiver's plane (no
// point of it can reach p through the hemisphere of n, so neither NEE nor a path ray finds it).
float emissive_node_importance(uint index, float3 p, float3 n) {
    const BakeEmissiveNode node = emissive_nodes[index];
    precise float3 v = node.centre - p;
    if (dot(n, v) < -node.radius) return 0.0f;
    precise float importance = node.power / max(max(dot(v, v), node.radius * node.radius), kBakeMinDistance2);
    return importance;
}

// The probability that the descent from p picks `cluster`: its trail replays the branches.
float emissive_cluster_pdf(uint cluster, float3 p, float3 n) {
    if (!(emissive_node_importance(0u, p, n) > 0.0f)) return 0.0f;
    const BakeEmissiveCluster c = emissive_clusters[cluster];
    if (c.depth > kBakeMaxTreeDepth) return 0.0f;
    precise float pdf = 1.0f;
    uint index = 0u;
    for (uint depth = 0u; depth < c.depth; ++depth) {
        const uint left = emissive_nodes[index].a, right = emissive_nodes[index].b;
        precise float wl = emissive_node_importance(left, p, n);
        precise float wr = emissive_node_importance(right, p, n);
        if (!(wl + wr > 0.0f)) return 0.0f;
        const bool go_right = ((c.trail >> depth) & 1u) != 0u;
        pdf *= go_right ? wr / (wl + wr) : wl / (wl + wr);
        index = go_right ? right : left;
    }
    return pdf;
}

uint emissive_cluster_of(uint row, uint geometry_local) {
    const uint block = emissive_lookup[row];
    return block == kBakeNoIndex ? kBakeNoIndex : emissive_lookup[block + geometry_local];
}

float3 hit_position(Hit h) {
    const BakeInstance ins = instances[h.row];
    const Corner c = corner_of(h.row, h.geometry_local, h.prim);
    const float3 p0 = xform_point(ins.world, vertices[c.i0].pos), p1 = xform_point(ins.world, vertices[c.i1].pos),
                 p2 = xform_point(ins.world, vertices[c.i2].pos);
    return p0 * (1.0f - h.bary.x - h.bary.y) + p1 * h.bary.x + p2 * h.bary.y;
}

// The solid-angle pdf with which emissive NEE from p (normal n) samples surface `s`, hit along `dir`
// at distance d; 0 when NEE cannot pick it.
float emissive_nee_pdf(Hit h, Surface s, float3 p, float3 n, float3 dir, float d) {
    const uint cluster = emissive_cluster_of(h.row, h.geometry_local);
    if (cluster == kBakeNoIndex) return 0.0f;
    const float cos_e = -dot(s.n, dir);
    if (!(cos_e > 0.0f)) return 0.0f;
    return emissive_cluster_pdf(cluster, p, n) / emissive_clusters[cluster].area * (d * d / cos_e);
}

// How the path ray the NEE sample is MIS-weighted against was drawn from p.
static const uint kPathHemisphere = 0u;   // uniform over n's hemisphere: a texel
static const uint kPathCosine = 1u;       // cosine about n: a bounce vertex
static const uint kPathSphere = 2u;       // uniform over the sphere, n unused: a volume probe

// One area sample of the emissive clusters from p (normal n), the origin path rays leave from: the
// emitted radiance arriving along `dir` over its solid-angle pdf, MIS-weighted against the path ray
// drawn by `path_law`. A sphere sample culls nothing by facing, the tree included (n = 0 there, as
// the probe's incident_radiance_seen n0 is, so emissive_nee_pdf replays the same descent).
float3 sample_emissive_from(float3 p, float3 n, uint path_law, inout Rng rng, out float3 dir, out uint material) {
    dir = n;
    material = 0u;
    const bool sphere = path_law == kPathSphere;
    if (sphere) n = 0.0f;
    precise float u = min(next_u(rng), kBakeOneMinus);
    const float u_tri = next_u(rng), u_a = next_u(rng), u_b = next_u(rng);
    if (!(emissive_node_importance(0u, p, n) > 0.0f)) return 0.0f;
    precise float pick_pdf = 1.0f;
    uint index = 0u;
    uint depth = 0u;
    while ((emissive_nodes[index].a & kBakeLeafFlag) == 0u) {
        if (++depth > kBakeMaxTreeDepth) return 0.0f;
        const uint left = emissive_nodes[index].a, right = emissive_nodes[index].b;
        precise float wl = emissive_node_importance(left, p, n);
        precise float wr = emissive_node_importance(right, p, n);
        if (!(wl + wr > 0.0f)) return 0.0f;
        precise float p_left = wl / (wl + wr);
        precise float p_right = wr / (wl + wr);
        if (u < p_left) {
            u = min(u / p_left, kBakeOneMinus);
            pick_pdf *= p_left;
            index = left;
        } else {
            u = min((u - p_left) / p_right, kBakeOneMinus);
            pick_pdf *= p_right;
            index = right;
        }
    }
    const BakeEmissiveCluster c = emissive_clusters[emissive_nodes[index].a & ~kBakeLeafFlag];
    uint lo = c.tri_first, hi = c.tri_first + c.tri_count - 1u;
    while (lo < hi) {
        const uint mid = (lo + hi) / 2u;
        if (u_tri < emissive_tris[mid].cdf) hi = mid; else lo = mid + 1u;
    }
    const float r = sqrt(u_a);
    Hit h;
    h.found = true;
    h.row = c.row;
    h.geometry_local = c.geometry;
    h.prim = emissive_tris[lo].prim;
    h.bary = float2(r * (1.0f - u_b), r * u_b);
    const float3 v = hit_position(h) - p;
    const float d = length(v);
    if (!(d > kRayOffset) || !(d < kFarRay)) return 0.0f;
    dir = v / d;
    const float cos_r = dot(n, dir);
    if (!sphere && !(cos_r > 0.0f)) return 0.0f;
    const Surface s = shade(h, dir);
    const float cos_e = -dot(s.n, dir);
    if (!s.lit || !(cos_e > 0.0f) || all(s.emissive == 0.0f)) return 0.0f;
    material = s.material;
    // A texel cut out of alpha-tested geometry lets path rays through, so it shows no emission. Pass-through
    // geometry stops no path ray either, but the path still meets its emission (g_crossed), cut-outs and all.
    const bool pass_through = (material_of(geometries[instances[h.row].geometry_base + h.geometry_local]).flags & kMaterialPassThrough) != 0u;
    if (!pass_through && !candidate_blocks(h.row, h.geometry_local, h.prim, h.bary)) return 0.0f;
    const float pdf = pick_pdf / c.area * (d * d / cos_e);
    if (!(pdf > 0.0f) || !visible(p, dir, d - kRayOffset)) return 0.0f;
    const float pdf_bsdf = sphere ? 1.0f / (4.0f * kPi) : path_law == kPathHemisphere ? 1.0f / (2.0f * kPi) : cos_r / kPi;
    // No path ray meets an instance that occludes nothing (a runtime surface, out of every ray mask), so its NEE
    // sample stands alone.
    const bool path_meets = (instances[h.row].flags & kBakeInstanceOccluder) != 0u;
    return s.emissive * ((path_meets ? mis_power(pdf, pdf_bsdf) : 1.0f) / pdf);
}

float3 sample_emissive(float3 p, float3 n, uint path_law, inout Rng rng, out float3 dir) {
    uint material;
    return sample_emissive_from(p, n, path_law, rng, dir, material);
}

// An unconfined light reaches everywhere; a confined one only points inside one of its boxes.
bool in_light_region(BakeLight l, float3 p) {
    if (l.region_count == 0u) return true;
    for (uint r = l.region_first; r < l.region_first + l.region_count; ++r) {
        const BakeLightRegion box = light_regions[r];
        const float3 local = float3(dot(box.to_unit[0], float4(p, 1.0f)), dot(box.to_unit[1], float4(p, 1.0f)),
                                    dot(box.to_unit[2], float4(p, 1.0f)));
        if (all(abs(local) <= 1.0f)) return true;
    }
    return false;
}

// One light drawn at p. Returns the irradiance it delivers on a surface facing it (the
// normal-incidence term, unshadowed, divided by the pick pdf) and the unit direction to it; zero
// when nothing was picked, the light is behind n, it is shadowed, its light_mask misses `receiver_mask`
// (the surface's LightMaskBitFlags), or `site` keeps its direct term out (at a texel or a probe Runtime*
// lights reach GI only through a bounce).
float3 sample_direct_from(float3 p, float3 n, float u, uint site, uint receiver_mask, out float3 to_light, out uint light) {
    to_light = n;
    light = 0u;
    const BakeLightPick pick = bake_sample_light(light_nodes, transport.node_count, emitters, lights, directional,
                                                 transport.directional_count, p, n, u,
                                                 (transport.flags & kTransportWeighLights) != 0u);
    if (pick.light == kBakeNoIndex || !(pick.pdf > 0.0f)) return 0.0f;
    const BakeLight l = lights[pick.light];
    light = pick.light;
    // A confined light reaches the surfaces inside its boxes whatever their masks: no mask takes it.
    if (l.region_count == 0u ? (l.light_mask & receiver_mask & 0xFFFFu) == 0u : !in_light_region(l, p)) return 0.0f;
    const bool in_gi = ((l.bits >> 8) & 0xFFu) == kRouteInGi;
    if (site == kDirectAtTexel && !in_gi) return 0.0f;
    const float3 origin = p + n * kRayOffset;
    float t_max = kFarRay;
    if ((l.bits & 0xFFu) == 2u) {
        to_light = pick.position;
    } else {
        const float3 v = pick.position - origin;
        const float d = length(v);
        if (!(d > kRayOffset)) return 0.0f;
        to_light = v / d;
        t_max = max(0.0f, d - max(kRayOffset, bake_near_window(l, -to_light)));
    }
    if (!(dot(n, to_light) > 0.0f)) return 0.0f;
    const float factor = bake_punctual_factor(l, p);
    if (factor == 0.0f) return 0.0f;
    if (!visible(origin, to_light, t_max, l.fixtures)) return 0.0f;
    return l.radiance * (factor / pick.pdf);
}

float3 sample_direct(float3 p, float3 n, float u, uint site, uint receiver_mask, out float3 to_light) {
    uint light;
    return sample_direct_from(p, n, u, site, receiver_mask, to_light, light);
}

float3 sky_radiance(float3 dir) { return dir.y < 0.0f ? transport.ambient_below : transport.ambient; }
// Cosine-weighted sky over the hemisphere about n, unoccluded: the upper sky covers (1 + n.y) / 2 of it.
float3 sky_on_surface(float3 n) { return lerp(transport.ambient_below, transport.ambient, 0.5f + 0.5f * n.y); }

// Radiance arriving at a vertex-0 point `origin` along `dir`, carried by a diffuse path of up to
// `bounces` surface vertices: emission of each surface a path ray hits and emissive NEE at each vertex
// that has a next one (MIS-weighted), one light per vertex, the ambient sky on a miss (ShortRangeSky with
// sky_range > 0: on the first ray only, weighted by its obscurance over sky_range, hit or miss; sky_range < 0:
// never on a miss, and each lit vertex reflects the unoccluded sky instead). The vertex-0 NEE
// sample is the caller's: sample_emissive about n0 (a texel) or, with n0 = 0, over the whole sphere (a
// volume probe). `back_face_first`: the first ray met the back of a face (a probe inside geometry).
float3 incident_radiance_split(float3 origin, float3 n0, float3 dir, float dir_pdf, uint bounces, float sky_range, inout Rng rng,
                               out bool back_face_first, out float3 first_emission) {
    back_face_first = false;
    first_emission = 0.0f;
    float3 radiance = 0.0f;
    float3 throughput = 1.0f;
    float pdf = dir_pdf;
    float3 from_n = n0;
    bool after_new = false;
    const bool nee = emissive_nee_on();
    const bool nee_counted = nee && (transport.flags & kTransportNeeDropped) == 0u;
    const bool sky = (transport.flags & kTransportAmbient) != 0u;
    const bool short_range = sky_range > 0.0f && (transport.flags & kTransportAmbientShortRange) != 0u;
    const bool surface_sky = sky && sky_range < 0.0f;
    for (uint vertex = 1; vertex <= bounces; ++vertex) {
        const Hit h = trace_nearest(origin, dir);
        g_skip_owner = kBakeNoIndex;
        g_pass_single_sided_backs = false;
        if (sky && short_range && vertex == 1) {
            radiance += sky_radiance(dir) * saturate(h.t / sky_range);
            TAG(kTagAmbient, sky_radiance(dir) * saturate(h.t / sky_range));
        }
        const uint after_new_flags = after_new ? transport.flags : 0u;
        if ((transport.flags & kTransportEmissive) != 0u && (after_new_flags & kTransportAfterNewNoCrossed) == 0u) {
            for (uint k = 0u; k < g_crossed_count; ++k) {
                const Hit c = g_crossed[k];
                if (!(c.t < h.t)) continue;
                const Surface cs = shade(c, dir);
                if (!cs.lit || all(cs.emissive == 0.0f)) continue;
                const float pdf_nee = nee ? emissive_nee_pdf(c, cs, origin, from_n, dir, length(cs.pos - origin)) : 0.0f;
                const float3 emitted = throughput * cs.emissive * mis_power(pdf, pdf_nee);
                radiance += emitted;
                TAG(tag_material(cs.material), emitted);
                if (vertex == 1) first_emission += emitted;
            }
        }
        if (!h.found) {
            if (sky && !short_range && !surface_sky) {
                radiance += throughput * sky_radiance(dir);
                TAG(kTagAmbient, throughput * sky_radiance(dir));
            }
            break;
        }
        const Surface s = shade(h, dir);
        if (vertex == 1) back_face_first = !s.front;
        if (!s.lit) break;
        const bool on_new = (instances[h.row].flags & kBakeInstanceNew) != 0u;
        const uint new_hit = on_new ? transport.flags : 0u;
        if ((new_hit & kTransportNewHitBlack) != 0u) break;
        if (surface_sky) {
            radiance += throughput * s.albedo * sky_on_surface(s.n);
            TAG(kTagAmbient, throughput * s.albedo * sky_on_surface(s.n));
        }
        if ((transport.flags & kTransportEmissive) != 0u && any(s.emissive != 0.0f) && (after_new_flags & kTransportAfterNewNoHitEmission) == 0u) {
            const float pdf_nee = nee ? emissive_nee_pdf(h, s, origin, from_n, dir, length(s.pos - origin)) : 0.0f;
            const float3 emitted = throughput * s.emissive * mis_power(pdf, pdf_nee);
            radiance += emitted;
            TAG(tag_material(s.material), emitted);
            if (vertex == 1) first_emission += emitted;
        }
        float3 to_light = s.n;
        uint light = 0u;
        float3 e = 0.0f;
        if ((new_hit & kTransportNewHitNoLight) == 0u && !(after_new && (transport.flags & kTransportAfterNewNoLight) != 0u))
            e = sample_direct_from(s.pos, s.n, next_u(rng), kDirectOnPath, s.light_mask, to_light, light);
        radiance += throughput * s.albedo * (e * (dot(s.n, to_light) / kPi));
        TAG(2u + 2u * light, throughput * s.albedo * (e * (dot(s.n, to_light) / kPi)));
        if (vertex == bounces || (new_hit & kTransportNewHitEnds) != 0u) break;
        const float3 next_origin = s.pos + s.n * kRayOffset;
        if (nee) {
            float3 to_emitter;
            uint material;
            const float3 l = sample_emissive_from(next_origin, s.n, kPathCosine, rng, to_emitter, material);
            if (nee_counted && (new_hit & kTransportNewHitNoNee) == 0u && (after_new_flags & kTransportAfterNewNoNee) == 0u) {
                radiance += throughput * s.albedo * (l * (dot(s.n, to_emitter) / kPi));
                TAG(tag_material(material), throughput * s.albedo * (l * (dot(s.n, to_emitter) / kPi)));
            }
        }
        const float u0 = next_u(rng), u1 = next_u(rng);
        dir = cosine_dir(s.n, u0, u1);
        pdf = dot(s.n, dir) / kPi;
        throughput *= s.albedo;
        origin = next_origin;
        after_new = after_new || on_new;
        from_n = s.n;
    }
    return radiance;
}

float3 incident_radiance_seen(float3 origin, float3 n0, float3 dir, float dir_pdf, uint bounces, float sky_range, inout Rng rng,
                              out bool back_face_first) {
    float3 first_emission;
    return incident_radiance_split(origin, n0, dir, dir_pdf, bounces, sky_range, rng, back_face_first, first_emission);
}

float3 incident_radiance(float3 origin, float3 n0, float3 dir, float dir_pdf, uint bounces, inout Rng rng) {
    bool back_face_first;
    return incident_radiance_seen(origin, n0, dir, dir_pdf, bounces, transport.ambient_range, rng, back_face_first);
}

#endif
