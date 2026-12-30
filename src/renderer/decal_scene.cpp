#include <echo/renderer/decal_scene.hpp>

#include <algorithm>
#include <cmath>
#include <unordered_map>

#include <echo/renderer/lightmap_scene.hpp>

namespace echo::render {

namespace {

// The box test reads the pose through snorm16 rotation and half scale: widening the box by 1 % keeps every
// pixel the PS can accept inside the binned region.
constexpr f32 kBinMargin = 1.01f;
constexpr f32 kNearW = 1e-4f;

Vec3 rotate(const Quat& q, Vec3 v) noexcept {
    const Vec3 t{2.0f * (q.y * v.z - q.z * v.y), 2.0f * (q.z * v.x - q.x * v.z), 2.0f * (q.x * v.y - q.y * v.x)};
    return Vec3{v.x + q.w * t.x + (q.y * t.z - q.z * t.y), v.y + q.w * t.y + (q.z * t.x - q.x * t.z),
                v.z + q.w * t.z + (q.x * t.y - q.y * t.x)};
}

u32 tile_of(f32 pixel, u32 tiles) noexcept {
    const f32 t = std::floor(pixel / static_cast<f32>(kDecalClusterTile));
    return static_cast<u32>(std::clamp(t, 0.0f, static_cast<f32>(tiles - 1)));
}

}  // namespace

DecalScene build_decal_scene(const model::Document& doc, LightmapProvider& provider) {
    DecalScene      out;
    std::vector<u8> bytes;
    if (!provider.fetch_decals(bytes)) {
        out.why = "the level ships no decal resource";
        return out;
    }
    Result<codecs::DecalResource> decoded = codecs::decode_decal_resource(bytes);
    if (!decoded.ok()) {
        out.why = "the level's decal resource did not decode";
        return out;
    }
    out.rows = std::move(decoded.value().rows);
    for (const codecs::DecalRow& row : out.rows) {
        if (row.transformname != ~u64{0}) ++out.rows_named_transform;
    }
    refresh_decal_poses(out, doc);
    return out;
}

void refresh_decal_poses(DecalScene& scene, const model::Document& doc) {
    scene.pose.assign(scene.rows.size(), Trs{});
    scene.shown.assign(scene.rows.size(), 0);
    scene.rows_unposed = 0;
    if (scene.rows.empty()) return;
    std::unordered_map<u64, const model::Actor*> by_nodeid;
    by_nodeid.reserve(doc.actors.size());
    for (const model::Actor& actor : doc.actors) by_nodeid.emplace(static_cast<u64>(actor.nodeid), &actor);
    for (std::size_t r = 0; r < scene.rows.size(); ++r) {
        const auto found = by_nodeid.find(scene.rows[r].actor);
        if (found == by_nodeid.end()) {
            ++scene.rows_unposed;
            continue;
        }
        scene.pose[r] = found->second->transform;
        scene.shown[r] = found->second->visible ? 1 : 0;
    }
}

DecalClusterGrid decal_cluster_grid(u32 width, u32 height) noexcept {
    return DecalClusterGrid{(width + kDecalClusterTile - 1) / kDecalClusterTile, (height + kDecalClusterTile - 1) / kDecalClusterTile};
}

u32 decal_cluster_slice(f32 view_depth) noexcept {
    const f32 t = std::clamp((view_depth - kDecalClusterRangeMin) / (kDecalClusterRangeMax - kDecalClusterRangeMin), 0.0f, 1.0f);
    return std::min(static_cast<u32>(t * static_cast<f32>(kDecalClusterSlices)), kDecalClusterSlices - 1);
}

u32 decal_cluster_index(const DecalClusterGrid& grid, u32 tile_x, u32 tile_y, u32 slice) noexcept {
    return slice * grid.xy() + grid.x * tile_y + tile_x;
}

void bin_decal(const codecs::DecalPose& pose, u32 bit, const DecalView& view, DecalFrame& out) {
    const DecalClusterGrid& grid = out.grid;
    if (grid.xy() == 0) return;
    const Vec3 half{std::abs(pose.scale.x) * kBinMargin, std::abs(pose.scale.y) * kBinMargin,
                    std::abs(pose.scale.z) * kBinMargin};
    f32  depth_lo = INFINITY, depth_hi = -INFINITY;
    f32  px_lo = INFINITY, px_hi = -INFINITY, py_lo = INFINITY, py_hi = -INFINITY;
    bool behind = false;
    u32  in_front = 0;
    for (u32 c = 0; c < 8; ++c) {
        const Vec3 local{(c & 1) ? half.x : -half.x, (c & 2) ? half.y : -half.y, (c & 4) ? half.z : -half.z};
        const Vec3 r = rotate(pose.rotation, local);
        const Vec3 p{pose.position.x + r.x, pose.position.y + r.y, pose.position.z + r.z};
        const f32  depth = (p.x - view.camera_pos.x) * view.eye_forward.x + (p.y - view.camera_pos.y) * view.eye_forward.y
                          + (p.z - view.camera_pos.z) * view.eye_forward.z;
        depth_lo = std::min(depth_lo, depth);
        depth_hi = std::max(depth_hi, depth);
        const Vec4 clip = mat4_transform(view.view_proj, Vec4{p.x, p.y, p.z, 1.0f});
        if (clip.w > 0.0f) ++in_front;
        if (!(clip.w > kNearW)) {
            behind = true;
            continue;
        }
        const f32 px = (clip.x / clip.w * 0.5f + 0.5f) * static_cast<f32>(view.width);
        const f32 py = (0.5f - clip.y / clip.w * 0.5f) * static_cast<f32>(view.height);
        px_lo = std::min(px_lo, px);
        px_hi = std::max(px_hi, px);
        py_lo = std::min(py_lo, py);
        py_hi = std::max(py_hi, py);
    }
    if (in_front == 0) return;   // the box lies behind the eye plane: no pixel sees it
    // A corner at or behind the eye plane: its projection is unbounded, so the box may cover any tile.
    u32 tx0 = 0, tx1 = grid.x - 1, ty0 = 0, ty1 = grid.y - 1;
    if (!behind) {
        if (px_hi < 0.0f || py_hi < 0.0f || px_lo > static_cast<f32>(view.width) || py_lo > static_cast<f32>(view.height)) return;
        tx0 = tile_of(px_lo, grid.x);
        tx1 = tile_of(px_hi, grid.x);
        ty0 = tile_of(py_lo, grid.y);
        ty1 = tile_of(py_hi, grid.y);
    }
    const u32 s0 = decal_cluster_slice(depth_lo);
    const u32 s1 = decal_cluster_slice(depth_hi);
    const u32 word = bit >> 5;
    const u32 bit_mask = 1u << (bit & 31u);
    const u32 word_mask = 1u << word;
    const u32 masks = grid.elem_masks_offset();
    for (u32 s = s0; s <= s1; ++s) {
        for (u32 ty = ty0; ty <= ty1; ++ty) {
            for (u32 tx = tx0; tx <= tx1; ++tx) {
                const u32 cluster = decal_cluster_index(grid, tx, ty, s);
                if (out.clusters[masks + cluster] == 0) out.touched.push_back(cluster);
                out.clusters[static_cast<std::size_t>(cluster) * kDecalClusterWords + word] |= bit_mask;
                out.clusters[masks + cluster] |= word_mask;
            }
        }
    }
}

void build_decal_frame(const DecalScene& scene, std::span<const std::array<u32, kDecalTextures>> texture_slot,
                       const DecalView& view, DecalFrame& out) {
    out.records.clear();
    out.rows_uninstalled = 0;
    out.rows_capped = 0;
    const DecalClusterGrid grid = decal_cluster_grid(view.width, view.height);
    if (grid.x != out.grid.x || grid.y != out.grid.y || out.clusters.size() != grid.words()) {
        out.grid = grid;
        out.clusters.assign(grid.words(), 0u);
    } else {
        const u32 masks = grid.elem_masks_offset();
        for (const u32 cluster : out.touched) {
            std::fill_n(out.clusters.begin() + static_cast<std::ptrdiff_t>(cluster) * kDecalClusterWords, kDecalClusterWords, 0u);
            out.clusters[masks + cluster] = 0;
        }
    }
    out.touched.clear();
    if (!scene.active()) return;
    for (std::size_t r = 0; r < scene.rows.size(); ++r) {
        const codecs::DecalRow& row = scene.rows[r];
        if (r >= texture_slot.size() || std::ranges::find(texture_slot[r], kDecalNoTexture) != texture_slot[r].end()) {
            ++out.rows_uninstalled;
            continue;
        }
        if (scene.shown[r] == 0 || !codecs::decal_submits(row)) continue;
        const Trs&              trs = scene.pose[r];
        const codecs::DecalPose pose = codecs::decal_pose(row, trs.rot, trs.pos, trs.scale);
        const Vec3 d{pose.position.x - view.camera_pos.x, pose.position.y - view.camera_pos.y, pose.position.z - view.camera_pos.z};
        const f32  weight = codecs::decal_view_weight(row, pose, std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z));
        if (!(weight > 0.0f)) continue;
        if (out.records.size() >= kDecalMaxPerCluster) {
            ++out.rows_capped;
            continue;
        }
        bin_decal(pose, static_cast<u32>(out.records.size()), view, out);
        out.records.push_back(codecs::pack_sg_decal(row, pose, weight, texture_slot[r]));
    }
}

}  // namespace echo::render
