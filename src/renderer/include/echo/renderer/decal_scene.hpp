#pragma once
// The clustered decals every DECAL family's PS reads (k_decal_buffer_idx, k_decal_clusters_idx), built on the
// CPU for viewport 0.
//
// What the engine does:
// - A decal row is installed only when all five of its textures load; otherwise CDecalCS logs "Failed to load
//   decal texture for decal component '%s' on actor '%s'." and drops the row.
// - SubmitDecalsGlobal packs, in component order, every row whose light mask
//   and master opacity are set and whose viewport weight is > 0, up to its category's cap. The renderer
//   settings (copied from the game's settings and clamped)
//   hold one category whose cap is k_max_decals_per_cluster: 512.
// - The decal buffer is viewports x 512 records of 128 B; the cluster buffer is ceil(W/16) x ceil(H/16) x 16
//   slices x (512/32 + 1) words, the decal bit words first, then one word-mask per cluster at
//   k_decal_elem_masks_offset (perframecb @4344 / @4348).
// - The engine fills the clusters on the GPU by rasterising each decal's bounds cube. The PS box-tests every
//   decal it reads, so any superset gives the same pixels: here each decal's box is projected to a
//   conservative tile rectangle and depth-slice range.
// - k_cluster_range_min / max (perframecb @4352 / @4356) are the settings' +80 / +84
//   (whose shipped defaults are 0 m and 350 m).
//   The slice partition does not change the output, only which lists hold a decal.
#include <array>
#include <span>
#include <string>
#include <vector>

#include <echo/codecs/decal_resource.hpp>
#include <echo/document-model/document.hpp>
#include <echo/renderer/camera.hpp>

namespace echo::render {

struct LightmapProvider;

inline constexpr u32 kDecalMaxPerCluster = 512;
inline constexpr u32 kDecalClusterWords = kDecalMaxPerCluster / 32;
inline constexpr u32 kDecalClusterTile = 16;
inline constexpr u32 kDecalClusterSlices = 16;
inline constexpr f32 kDecalClusterRangeMin = 0.0f;
inline constexpr f32 kDecalClusterRangeMax = 350.0f;
inline constexpr u32 kDecalRecordBytes = sizeof(codecs::SgDecal);
inline constexpr u32 kDecalTextures = 5;
inline constexpr u32 kDecalNoTexture = 0xFFFFFFFFu;

struct DecalScene {
    std::string                   why;    // empty when the level's decals decoded
    std::vector<codecs::DecalRow> rows;   // component order
    // Per row: its actor's transform and visibility, read from the Document (refresh_decal_poses).
    std::vector<Trs> pose;
    std::vector<u8>  shown;               // 0: the actor is hidden or not in the Document
    u32 rows_unposed{};                   // rows whose actor the Document does not hold
    u32 rows_named_transform{};           // rows posed by a named CTransformCR: drawn at the actor's own, as placements are

    bool active() const noexcept { return why.empty() && !rows.empty(); }
};

// The level's CDecalCRWin10 rows, posed by the Document's actors.
DecalScene build_decal_scene(const model::Document&, LightmapProvider&);
void       refresh_decal_poses(DecalScene&, const model::Document&);

struct DecalClusterGrid {
    u32 x{};   // k_num_x_clusters
    u32 y{};
    u32 xy() const noexcept { return x * y; }   // k_num_xy_clusters
    u32 clusters() const noexcept { return xy() * kDecalClusterSlices; }
    u32 elem_masks_offset() const noexcept { return clusters() * kDecalClusterWords; }
    u32 words() const noexcept { return elem_masks_offset() + clusters(); }
};

DecalClusterGrid decal_cluster_grid(u32 width, u32 height) noexcept;
// spv_decals' depth slice and cluster index.
u32 decal_cluster_slice(f32 view_depth) noexcept;
u32 decal_cluster_index(const DecalClusterGrid&, u32 tile_x, u32 tile_y, u32 slice) noexcept;

struct DecalView {
    Mat4 view_proj;
    Vec3 camera_pos;
    Vec3 eye_forward;
    u32  width{};
    u32  height{};
};

struct DecalFrame {
    std::vector<codecs::SgDecal> records;    // viewport 0, at most kDecalMaxPerCluster
    std::vector<u32>             clusters;   // grid.words(): the bit words, then the word masks
    std::vector<u32>             touched;    // the clusters with a decal, each once
    DecalClusterGrid             grid;
    u32 rows_uninstalled{};                  // a texture did not load: the engine drops the row
    u32 rows_capped{};                       // past the category cap
};

// One frame of SubmitDecalsGlobal for viewport 0 and its cluster lists. Only the previous frame's touched
// clusters are cleared, so `out` is meant to be reused frame to frame. `texture_slot` is per row: the
// bindless index of each of its five textures, kDecalNoTexture where one did not load.
void build_decal_frame(const DecalScene&, std::span<const std::array<u32, kDecalTextures>> texture_slot, const DecalView&,
                       DecalFrame& out);

// Sets decal `bit`'s cluster bits over the screen tiles and depth slices its posed box can cover.
void bin_decal(const codecs::DecalPose&, u32 bit, const DecalView&, DecalFrame& out);

}  // namespace echo::render
