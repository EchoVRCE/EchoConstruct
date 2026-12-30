// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
//
// The light-shaft shaderset CGShaderSetResourceWin10\volumelight.bin: the shared VS of element 2 and the PSs of
// elements 2 (eye outside, front faces), 6 (eye inside, back faces) and 10 (eye near, back faces).
// The includer defines the stock inputs:
//   float4 vl_reg(uint i)       lightshaftcb register i (564 B, 36 registers)
//   float3 vl_eye()             perviewcb k_eye_position (reg 0)
//   float4 vl_view_row(uint i)  perviewcb k_view rows (regs 21-24), applied as w.x*r0 + w.y*r1 + w.z*r2 + r3
//   float4 vl_proj_row(uint i)  perviewcb k_proj rows (regs 5-8)
//   float2 vl_depth_ab()        perviewcb k_projection_a / b (reg 93 .zw)
//   float  vl_scene_depth(float4 sv_position)  the depth texture at the pixel

static const float kVlIntensityScale = asfloat(0x40FEA5DDu);   // 25 / pi
static const float kVlExtinction = asfloat(0xB9BD18D0u);       // -0.00025 / ln 2: exp2 of it per metre
static const float kVlNoExit = 1e14f;

struct VlVertex {
    float4 position;
    float3 world;
    float  camera_fade;
};

float3 vl_view_point(float3 w) {
    return w.x * vl_view_row(0).xyz + w.y * vl_view_row(1).xyz + w.z * vl_view_row(2).xyz + vl_view_row(3).xyz;
}

VlVertex vl_vertex(uint corner) {
    VlVertex o;
    o.world = corner < 8u ? vl_reg(26u + corner).xyz : float3(0.f, 0.f, 0.f);
    const float3 v = vl_view_point(o.world);
    o.position = v.x * vl_proj_row(0) + v.y * vl_proj_row(1) + v.z * vl_proj_row(2) + vl_proj_row(3);

    // The eye's distance to the segment camfade_pos_a -> camfade_pos_b drives the proximity and distant fades.
    const float4 fade = vl_reg(16u), pos_a = vl_reg(17u), pos_b = vl_reg(18u), slopes = vl_reg(19u);
    const float3 axis = pos_b.xyz - pos_a.xyz;
    const float  axis_len = sqrt(dot(axis, axis));
    const float3 axis_n = axis / axis_len;
    const float3 eye = vl_eye() - pos_a.xyz;
    const float  along = min(max(dot(eye, axis_n), 0.f), axis_len);
    const float3 off = eye - along * axis_n;
    const float  r = sqrt(dot(off, off));
    const float  near_fade = saturate(r * pos_b.w + slopes.x) * (1.f - fade.w) + fade.w;
    const float  far_fade = saturate(r * slopes.y + slopes.z) * (1.f - pos_a.w) + pos_a.w;
    o.camera_fade = min(near_fade, far_fade);
    return o;
}

// The eye's distance to the scene point behind w's pixel, from the pixel's view depth.
float vl_scene_distance(float3 w, float view_depth) {
    const float3 v = vl_view_point(w);
    const float  x = v.x / v.z * view_depth;
    const float  y = v.y / v.z * view_depth;
    return sqrt(x * x + view_depth * view_depth + y * y);
}

float vl_view_length(float3 w) {
    const float3 v = vl_view_point(w);
    return sqrt(v.y * v.y + v.x * v.x + v.z * v.z);
}

float vl_view_depth(float4 sv_position) {
    const float2 ab = vl_depth_ab();
    return ab.y / (vl_scene_depth(sv_position) - ab.x);
}

// Distance from w along dir to the nearest of the six face planes k_p0..k_p5 ahead of it.
float vl_exit_distance(float3 w, float3 dir) {
    float exit = kVlNoExit;
    [unroll] for (uint k = 0; k < 6u; ++k) {
        const float4 plane = vl_reg(20u + k);
        const float  facing = dot(dir, plane.xyz);
        if (facing > 0.f) exit = min(max(abs((dot(plane.xyz, w) - plane.w) / facing), 0.f), exit);
    }
    return exit;
}

struct VlMarch {
    float in_scatter;
    float transmittance;
    float last_weight;
};

float vl_smooth(float x) {
    return saturate(x * x * (3.f - x * 2.f));
}

VlMarch vl_march(float3 start, float3 ray) {
    const float4 light_pos = vl_reg(9u);     // .w near offset
    const float4 light_dir = vl_reg(10u);    // .w far offset
    const float4 left = vl_reg(12u);         // .w left slope
    const float4 right = vl_reg(13u);        // .w right slope
    const float  atten_mode = vl_reg(15u).z;
    const float  offset_start = vl_reg(16u).y;
    const float  axis_len = sqrt(dot(light_dir.xyz, light_dir.xyz));
    const float  near_len = axis_len * light_pos.w;
    const float  far_span = axis_len - axis_len * light_dir.w;
    const float  left_len = sqrt(dot(left.xyz, left.xyz));
    const float  right_len = sqrt(dot(right.xyz, right.xyz));
    const float3 left_n = left.xyz / left_len;
    const float3 right_n = right.xyz / right_len;
    const float3 axis = light_dir.xyz / axis_len;
    const float3 apex = light_pos.xyz - axis * offset_start;
    const float  step_transmittance = exp2(sqrt(dot(ray, ray)) * kVlExtinction);
    const float  step_absorb = 1.f - step_transmittance;

    VlMarch m;
    m.in_scatter = 0.f;
    m.transmittance = 1.f;
    m.last_weight = 0.f;
    for (uint i = 0; i < 4u; ++i) {
        const float3 x = ray * 0.25f * (float(i) + 0.5f) + start;
        const float3 from_apex = x - apex;
        const float  depth_from_apex = dot(from_apex, axis);
        const float  depth = dot(x - light_pos.xyz, axis);
        const float  depth_n = depth / axis_len;
        const float3 radial = from_apex - depth * axis;
        const float  radius = sqrt(dot(radial, radial));
        const float  left_dist = abs(dot(radial, left_n));
        const float  right_dist = abs(dot(radial, right_n));
        const float  near_taper = vl_smooth(saturate(1.f / near_len * depth));
        const float  far_taper = saturate(1.f / far_span * (axis_len - depth));
        const float  falloff = min(1.f / exp2(log2(abs(depth_from_apex)) * atten_mode), 1000.f);
        const float  left_edge = (depth_n * left.w + left_len) * radius * (1.f / left_dist);
        const float  right_edge = (depth_n * right.w + right_len) * radius * (1.f / right_dist);
        const float  left_taper = vl_smooth(saturate((left_edge - radius) * (1.f / left_edge)));
        const float  right_taper = vl_smooth(saturate(1.f / right_edge * (right_edge - radius)));
        m.last_weight = far_taper * near_taper * falloff * left_taper * right_taper;
        m.in_scatter += m.transmittance * step_absorb * m.last_weight;
        m.transmittance *= step_transmittance;
    }
    return m;
}

float4 vl_output(VlMarch m, float camera_fade) {
    const float3 intensity = vl_reg(34u).rgb;
    const float3 rgb = max(intensity * kVlIntensityScale * m.in_scatter, 0.f) * camera_fade;
    return float4(rgb, m.last_weight * (1.f - m.transmittance));
}

// Element 2: from the front face into the volume, to its far side or the scene, whichever is nearer.
float4 vl_outside(float4 sv_position, float3 world, float camera_fade) {
    const float  view_depth = vl_view_depth(sv_position);
    const float3 to_world = world - vl_eye();
    const float3 dir = to_world * rsqrt(dot(to_world, to_world));
    const float  scene_left = vl_scene_distance(world, view_depth) - sqrt(dot(to_world, to_world));
    const float  segment = min(vl_exit_distance(world, dir), scene_left);
    return vl_output(vl_march(world, dir * segment), camera_fade);
}

// Element 6: from the eye to the back face, or to the scene where it is nearer.
float4 vl_inside(float4 sv_position, float3 world, float camera_fade) {
    const float  view_depth = vl_view_depth(sv_position);
    const float3 eye = vl_eye();
    const float3 to_world = world - eye;
    const float  inv_len = rsqrt(dot(to_world, to_world));
    const float  scene = vl_scene_distance(world, view_depth);
    float3 end = world;
    if (scene < vl_view_length(world)) end = to_world * inv_len * (scene - sqrt(dot(to_world, to_world))) + world;
    return vl_output(vl_march(eye, end - eye), camera_fade);
}

// Element 10: from where the eye ray enters the volume to the back face, or to the scene where it is nearer;
// nothing when the scene is nearer than the entry.
float4 vl_near(float4 sv_position, float3 world, float camera_fade) {
    const float  view_depth = vl_view_depth(sv_position);
    const float3 to_eye = vl_eye() - world;
    const float3 dir = to_eye * rsqrt(dot(to_eye, to_eye));
    const float3 entry = vl_exit_distance(world, dir) * dir + world;
    const float  scene = vl_scene_distance(world, view_depth);
    float3 end = world;
    if (scene < vl_view_length(world)) {
        end = (sqrt(dot(to_eye, to_eye)) - scene) * dir + world;
        if (scene < vl_view_length(entry)) {
            VlMarch none;
            none.in_scatter = 0.f;
            none.transmittance = 1.f;
            none.last_weight = 1.f;
            return vl_output(none, camera_fade);
        }
    }
    return vl_output(vl_march(entry, end - entry), camera_fade);
}
