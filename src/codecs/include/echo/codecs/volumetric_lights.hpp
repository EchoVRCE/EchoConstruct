#pragma once
// SGVolumetricLightParams: the stored scene's +56 table (volumes_56), one 296-byte row per additive light-shaft
// volume. Names are libr15's SGVolumetricLightParams::Serialize keys; offsets are the serializer's (AREALIGHTS §1a).
// The volume is a hexahedron: verts 0-3 loop around the near face, 4-7 around the far one, vert i+4 behind vert i.
// `position` is the near face's centre, `forward` the near-to-far depth vector, `right` and `left` the face's two
// half extents; none of the direction vectors is unit length.
#include <echo/codecs/scene_resource.hpp>

#include <array>
#include <cstddef>
#include <span>
#include <vector>

namespace echo::codecs {

struct VolumetricLight {
    u64                 name{};
    u64                 maya_id{};            // the owning scene-graph node's key
    Vec3                position;             // world
    Vec3                colour;               // linear
    f32                 intensity{};
    Vec3                forward;
    Vec3                right;
    Vec3                left;
    std::array<Vec3, 8> verts{};              // world
    f32                 far_offset{};
    f32                 near_offset{};
    f32                 radius_offset{};
    f32                 left_slope{};
    f32                 right_slope{};
    f32                 slices{};             // 4 on every stock row: the shader's 0x80 permutation
    f32                 atten_factor{};
    f32                 offset_start{};
    u32                 volume_type{};        // 0 hexahedron, the only shape the engine builds
    f32                 proximity_end{};
    f32                 proximity_start{};
    f32                 proximity_intensity{};
    f32                 distant_start{};
    f32                 distant_end{};
    f32                 distant_intensity{};
    u32                 fade_type{};
    u32                 unmodelled_f0{};
    u32                 joint_offset_index{};  // 0xFFFFFFFF on every stock row
    u8                  scene_mask[40]{};
    u64                 parent_joint{};        // ~0 on every stock row: static
};
static_assert(sizeof(VolumetricLight) == 296);
static_assert(offsetof(VolumetricLight, position) == 16 && offsetof(VolumetricLight, colour) == 28
              && offsetof(VolumetricLight, intensity) == 40 && offsetof(VolumetricLight, forward) == 44
              && offsetof(VolumetricLight, verts) == 80 && offsetof(VolumetricLight, far_offset) == 176
              && offsetof(VolumetricLight, slices) == 196 && offsetof(VolumetricLight, volume_type) == 208
              && offsetof(VolumetricLight, proximity_end) == 212 && offsetof(VolumetricLight, fade_type) == 236
              && offsetof(VolumetricLight, joint_offset_index) == 244 && offsetof(VolumetricLight, scene_mask) == 248
              && offsetof(VolumetricLight, parent_joint) == 288);

VolumetricLight      volumetric_light_of(const SceneRecord<296>&);
SceneRecord<296>     volumetric_row_of(const VolumetricLight&);
std::vector<VolumetricLight> volumetric_lights_of(std::span<const SceneRecord<296>>);

// The 12 edges of the hexahedron as vert index pairs.
inline constexpr std::array<std::array<u8, 2>, 12> kVolumeEdges{{
    {0, 1}, {1, 2}, {2, 3}, {3, 0}, {4, 5}, {5, 6}, {6, 7}, {7, 4}, {0, 4}, {1, 5}, {2, 6}, {3, 7}}};

Aabb volume_bounds(const VolumetricLight&);
// The handle frame: the verts' centroid, turned to the volume's right/left/forward axes, unit scale.
Trs  volume_frame(const VolumetricLight&);
// The volume carried rigidly (plus scale in `to`'s axes) from frame `from` to frame `to`: verts and position as
// points, the three direction vectors by the linear part, so their lengths follow a scale.
VolumetricLight volume_moved(const VolumetricLight&, const Trs& from, const Trs& to);
// A new 2 m box centred on `centre` shining along +Z, with the stock lobby's fade and slope values.
VolumetricLight default_volumetric_light(Vec3 centre, u64 name);

}  // namespace echo::codecs
