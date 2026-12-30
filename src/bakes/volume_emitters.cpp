#include <echo/bakes/volume_emitters.hpp>

#include <algorithm>
#include <cmath>
#include <numbers>

#include <echo/bakes/bake.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/codecs/scene_resource.hpp>
#include <echo/foundation/primitives.hpp>

namespace echo::bakes {
namespace {

// vl_output's 25 / pi times vl_march's absorption per metre (1 - exp(-0.00025 ds) for a short step).
constexpr f32 kEmissionPerMetre = 25.f / std::numbers::pi_v<f32> * 0.00025f;

Vec3 add(Vec3 a, Vec3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Vec3 sub(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec3 scale(Vec3 a, f32 k) { return {a.x * k, a.y * k, a.z * k}; }
f32 dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
Vec3 cross(Vec3 a, Vec3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
f32 length(Vec3 a) { return std::sqrt(dot(a, a)); }
f32 saturate(f32 x) { return std::clamp(x, 0.f, 1.f); }
f32 smooth(f32 x) { return saturate(x * x * (3.f - x * 2.f)); }

// saturate(x / width) as the shader evaluates it when width is 0: a step at 0.
f32 saturate_over(f32 x, f32 width) {
    if (width == 0.f) return x > 0.f ? 1.f : 0.f;
    return saturate(x / width);
}

// The hexahedron at (u, v, t) in the unit cube: bilinear over each face loop, linear from near to far.
Vec3 hex_point(const std::array<Vec3, 8>& p, f32 u, f32 v, f32 t) {
    const auto face = [&](u32 o) {
        return add(add(scale(p[o], (1 - u) * (1 - v)), scale(p[o + 1], u * (1 - v))),
                   add(scale(p[o + 2], u * v), scale(p[o + 3], (1 - u) * v)));
    };
    return add(scale(face(0), 1 - t), scale(face(4), t));
}

f32 hex_jacobian(const std::array<Vec3, 8>& p, f32 u, f32 v, f32 t) {
    constexpr f32 h = 1e-3f;
    const Vec3 du = scale(sub(hex_point(p, u + h, v, t), hex_point(p, u - h, v, t)), 0.5f / h);
    const Vec3 dv = scale(sub(hex_point(p, u, v + h, t), hex_point(p, u, v - h, t)), 0.5f / h);
    const Vec3 dt = scale(sub(hex_point(p, u, v, t + h), hex_point(p, u, v, t - h)), 0.5f / h);
    return std::fabs(dot(du, cross(dv, dt)));
}

f32 longest(const std::array<Vec3, 8>& p, std::initializer_list<std::array<u8, 2>> edges) {
    f32 out = 0.f;
    for (const auto& e : edges) out = std::max(out, length(sub(p[e[1]], p[e[0]])));
    return out;
}

bool finite(Vec3 v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }

}  // namespace

f32 volume_shaft_weight(const codecs::VolumetricLight& v, Vec3 x) noexcept {
    const f32 axis_len = length(v.forward);
    const f32 left_len = length(v.left), right_len = length(v.right);
    if (!(axis_len > 0.f) || !(left_len > 0.f) || !(right_len > 0.f)) return 0.f;
    const Vec3 axis = scale(v.forward, 1.f / axis_len);
    const Vec3 left_n = scale(v.left, 1.f / left_len), right_n = scale(v.right, 1.f / right_len);
    const f32 near_len = axis_len * v.near_offset;
    const f32 far_span = axis_len - axis_len * std::max(v.far_offset, v.near_offset);
    const Vec3 apex = sub(v.position, scale(axis, v.offset_start));

    const Vec3 from_apex = sub(x, apex);
    const f32 depth_from_apex = dot(from_apex, axis);
    const f32 depth = dot(sub(x, v.position), axis);
    const f32 depth_n = depth / axis_len;
    const Vec3 radial = sub(from_apex, scale(axis, depth));
    const f32 near_taper = smooth(saturate_over(depth, near_len));
    const f32 far_taper = saturate_over(axis_len - depth, far_span);
    const f32 apex_distance = std::fabs(depth_from_apex);
    const f32 falloff = v.atten_factor == 0.f ? 1.f
                        : apex_distance == 0.f ? 1000.f
                                               : std::min(1.f / std::pow(apex_distance, v.atten_factor), 1000.f);
    // The shader's (edge - r) / edge with edge = (depth_n slope + len) r / side_dist, without its 0/0 on the axis.
    const auto side_taper = [&](Vec3 side_n, f32 side_len, f32 slope) {
        const f32 reach = depth_n * slope + side_len;
        if (!(reach > 0.f)) return 0.f;
        return smooth(saturate(1.f - std::fabs(dot(radial, side_n)) / reach));
    };
    const f32 w = far_taper * near_taper * falloff * side_taper(left_n, left_len, v.left_slope)
                  * side_taper(right_n, right_len, v.right_slope);
    return std::isfinite(w) ? w : 0.f;
}

std::vector<BakeLight> volume_emitters(std::span<const codecs::VolumetricLight> volumes, u32 first_row) {
    std::vector<BakeLight> out;
    for (const codecs::VolumetricLight& v : volumes) {
        const Rgb colour{std::max(v.colour.x, 0.f), std::max(v.colour.y, 0.f), std::max(v.colour.z, 0.f)};
        if (v.volume_type != 0 || !(v.intensity > 0.f) || colour.r + colour.g + colour.b <= 0.f) continue;
        if (!std::all_of(v.verts.begin(), v.verts.end(), finite)) continue;
        const std::array<Vec3, 8>& p = v.verts;
        const f32 extent[3] = {longest(p, {{0, 1}, {3, 2}, {4, 5}, {7, 6}}), longest(p, {{0, 3}, {1, 2}, {4, 7}, {5, 6}}),
                               longest(p, {{0, 4}, {1, 5}, {2, 6}, {3, 7}})};
        u32 n[3]{};
        for (int a = 0; a < 3; ++a)
            n[a] = static_cast<u32>(std::clamp(std::ceil(extent[a] / kVolumeCellSpacing), 1.f, static_cast<f32>(kVolumeCellsMax)));
        while (n[0] * n[1] * n[2] > kVolumeCellsMax) --*std::max_element(n, n + 3);
        const f32 cell = std::max({extent[0] / n[0], extent[1] / n[1], extent[2] / n[2]});
        if (!(cell > 0.f)) continue;
        const f32 reach = std::max(kVolumeEmitterReachMin, 4.f * cell);
        const f32 cell_param_volume = 1.f / static_cast<f32>(n[0] * n[1] * n[2]);
        for (u32 i = 0; i < n[0]; ++i)
            for (u32 j = 0; j < n[1]; ++j)
                for (u32 k = 0; k < n[2]; ++k) {
                    const f32 u = (i + 0.5f) / n[0], s = (j + 0.5f) / n[1], t = (k + 0.5f) / n[2];
                    const Vec3 centre = hex_point(p, u, s, t);
                    const f32 w = volume_shaft_weight(v, centre);
                    const f32 power = v.intensity * kEmissionPerMetre * w * hex_jacobian(p, u, s, t) * cell_param_volume;
                    if (!(power > 0.f) || !std::isfinite(power)) continue;
                    BakeLight l;
                    l.row = first_row + static_cast<u32>(out.size());
                    l.kind = LightKind::Point;
                    l.flags = kDiffuseLightFlag;
                    l.position = centre;
                    l.direction = {0.f, 0.f, -1.f};
                    l.colour = colour;
                    l.intensity = power;
                    l.range = reach;
                    l.fade_range = reach;
                    l.atten_exponent = 2.f;
                    // Dark inside half a cell, full past one: the cell's own light is spread over it, not a 1/d^2 spike.
                    l.offset_start = 0.5f * cell / reach;
                    l.offset_dist = 0.5f * cell / reach;
                    l.rule = kBakedLightRule;
                    out.push_back(l);
                }
    }
    return out;
}

std::vector<BakeLight> document_volume_emitters(const model::Document& doc, u32 first_row) {
    const auto name = static_cast<ResourceNameHash>(rad_hash_seeded(~0ull, codecs::scene_emitter().type_name));
    for (const model::Resource& r : doc.resources) {
        if (r.kind != model::ResourceKind::Opaque || !(r.name == name)) continue;
        const auto* body = std::get_if<model::OpaqueBody>(&r.body);
        if (body == nullptr) return {};
        Result<codecs::ScenePlacementModel> placed = codecs::scene_model_from_body(*body);
        if (!placed.ok()) return {};
        Result<codecs::SceneResource> scene = codecs::decode_scene_resource(placed.value().remainder);
        if (!scene.ok()) return {};
        return volume_emitters(codecs::volumetric_lights_of(scene.value().volumes_56), first_row);
    }
    return {};
}

}  // namespace echo::bakes
