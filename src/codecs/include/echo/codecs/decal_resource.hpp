#pragma once

// CDecalCRWin10: a level's decal components, and the SGDecal record the engine packs from each one for
// the clustered decal buffer (`k_decal_buffer_idx`, 128 B a record) that every DECAL family's PS reads.
//
// On disk: a RadTableDesc (56 B) and `count` 296-B rows. CDecalCS installs a row
// like this: the 216 B at +72 become the component's properties, the five texture names at
// +32 are loaded in SGDecal.textures order, +288 names the actor transform that poses it (-1 = the
// actor's own). Each frame the pose is the transform with scale.xy *= decalscale, and
// every viewport weighs the decal by distance. SubmitDecalsGlobal
// then packs one record per viewport that sees it, in component order.

#include <array>
#include <span>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::codecs {

struct DecalTextureTransform {        // per SGDecal.textures[k]
    f32 scroll[2]{};                  // uvscrollspeed, per second
    f32 scale[2]{};
    f32 offset[2]{};
};
static_assert(sizeof(DecalTextureTransform) == 24);

struct DecalProperties {              // row +72, the component's +24
    f32 emissive_color[3]{};          // +0
    f32 emissive_intensity{};         // +12
    f32 opacity{};                    // +16 master; <= 0 is never submitted
    f32 albedo_opacity{};             // +20
    f32 normal_opacity{};             // +24
    f32 specular_opacity{};           // +28
    DecalTextureTransform textures[5];   // +32 albedo, normal, specular, emissive, mask
    f32 fades[4]{};                   // +152 |l.x| fade start / end, |l.y| fade start / end
    u16 sort_key{};                   // +168 the instance index buffer's entry
    u16 category{};                   // +170 the per-category submit cap's slot
    f32 fade_distance{};              // +172 m at scale 1; 0 = never fades
    f32 fade_fraction{};              // +176 of fade_distance
    u16 light_mask{};                 // +180 0 = never submitted
    u16 flags{};                      // +182 0x1..0x8 mask gates, 0x10 / 0x20 uv follows scale.x / .y
    f32 reference_scale[2]{};         // +184
    f32 decal_scale{};                // +192 multiplies the pose's scale.x and .y
    f32 spin{};                       // +196 > 0 turns the decal about its z each frame
    f32 uv_scale[2]{};                // +200
    f32 uv_offset[2]{};               // +208
};
static_assert(sizeof(DecalProperties) == 216);

struct DecalRow {
    u64             component{};      // +0
    u64             actor{};          // +8
    u8              reserved[16]{};   // +16 carried, not read by the install
    u64             textures[5]{};    // +32 texture resource names
    DecalProperties properties;       // +72
    u64             transformname{};  // +288
};
static_assert(sizeof(DecalRow) == 296);

struct DecalResource {
    u64                   capacity{};
    std::vector<DecalRow> rows;
};

Result<DecalResource> decode_decal_resource(std::span<const u8> bytes);

struct DecalPose {
    Quat rotation;
    Vec3 position;
    Vec3 scale;
};

// The pose the engine packs: the actor transform with scale.x and .y times decalscale. The spin
// (properties.spin > 0) is not applied: its per-frame angle is not modelled.
DecalPose decal_pose(const DecalRow& row, const Quat& rotation, const Vec3& position, const Vec3& scale);

// The viewport's weight for a decal at `distance` m from the camera: 1, fading to 0 over the last
// fade_fraction of fade_distance * max(scale.x, scale.y).
f32 decal_view_weight(const DecalRow& row, const DecalPose& pose, f32 distance);

// Whether SubmitDecalsGlobal packs the row at all (light mask and master opacity set).
bool decal_submits(const DecalRow& row);

using SgDecal = std::array<u8, 128>;

// The record for one viewport, `weight` > 0, with the bindless texture index of each of the five
// textures, bit for bit as the engine writes it.
SgDecal pack_sg_decal(const DecalRow& row, const DecalPose& pose, f32 weight, const std::array<u32, 5>& texture_index);

// The engine's float -> half: truncating, 0 below 2^-15, 0x7BFF from 65536 up.
u16 engine_half(f32 value);

}  // namespace echo::codecs
