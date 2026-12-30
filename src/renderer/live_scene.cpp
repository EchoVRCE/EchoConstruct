#include <echo/renderer/live_scene.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <numeric>

namespace echo::render {
namespace {

// The marker cube's half extent in its instance's local space; preview_d3d12.cpp builds the cube
// at 0.5 * kActorMarkerMetres (0.5 m) around the origin.
constexpr f32 kMarkerHalfExtent = 0.25f;
constexpr f32 kInfinity = std::numeric_limits<f32>::infinity();

Affine world_of(const GpuInstance& inst) noexcept {
    Affine out;
    std::memcpy(out.m, inst.world, sizeof out.m);
    return out;
}

void set_world(GpuInstance& inst, const Affine& world) noexcept {
    std::memcpy(inst.world, world.m, sizeof inst.world);
}

// Slab test. Returns the parametric interval where the ray is inside the box, clipped to t >= 0.
bool ray_box(Vec3 origin, Vec3 dir, const Aabb& box, f32& t_enter, f32& t_exit) noexcept {
    const f32 o[3] = {origin.x, origin.y, origin.z};
    const f32 d[3] = {dir.x, dir.y, dir.z};
    const f32 lo[3] = {box.lo.x, box.lo.y, box.lo.z};
    const f32 hi[3] = {box.hi.x, box.hi.y, box.hi.z};
    f32 enter = 0.f;
    f32 exit = kInfinity;
    for (int a = 0; a < 3; ++a) {
        if (std::fabs(d[a]) < 1e-20f) {
            if (o[a] < lo[a] || o[a] > hi[a]) return false;
            continue;
        }
        const f32 inv = 1.f / d[a];
        f32       t0 = (lo[a] - o[a]) * inv;
        f32       t1 = (hi[a] - o[a]) * inv;
        if (t0 > t1) std::swap(t0, t1);
        enter = std::max(enter, t0);
        exit = std::min(exit, t1);
        if (enter > exit) return false;
    }
    t_enter = enter;
    t_exit = exit;
    return true;
}

Vec3 vertex_at(const MeshScene& mesh, const MeshBatch& batch, u32 index) noexcept {
    const MeshVertexPNT& v =
        mesh.vertices[static_cast<std::size_t>(static_cast<i64>(batch.base_vertex) + mesh.indices[index])];
    return Vec3{v.pos[0], v.pos[1], v.pos[2]};
}

// The weights of `p` on the triangle's corners; all zero when the triangle has no area.
Vec3 barycentric(const std::array<Vec3, 3>& c, Vec3 p) noexcept {
    const Vec3 e0 = vec3_sub(c[1], c[0]);
    const Vec3 e1 = vec3_sub(c[2], c[0]);
    const Vec3 ep = vec3_sub(p, c[0]);
    const f32  d00 = vec3_dot(e0, e0), d01 = vec3_dot(e0, e1), d11 = vec3_dot(e1, e1);
    const f32  denom = d00 * d11 - d01 * d01;
    if (!(denom > 1e-10f * d00 * d11) || denom <= 0.f) return {};
    const f32 v = (d11 * vec3_dot(ep, e0) - d01 * vec3_dot(ep, e1)) / denom;
    const f32 w = (d00 * vec3_dot(ep, e1) - d01 * vec3_dot(ep, e0)) / denom;
    return {1.f - v - w, v, w};
}

u64 group_key(ClassKind kind, u64 key) noexcept {
    return key ^ (static_cast<u64>(kind) * 0x9E3779B97F4A7C15ull);
}

// One asset draws as one group per draw switch (kDrawSwitchFlags), so a class can own several groups.
u64 run_key(ClassKind kind, u64 key, u32 switches) noexcept {
    return group_key(kind, key) ^ (static_cast<u64>(switches) * 0xC2B2AE3D27D4EB4Full);
}

}  // namespace

Ray ray_through_pixel(const FlyCamera& cam, f32 x, f32 y, u32 width, u32 height) noexcept {
    const PixelRay ray = pixel_ray(cam, x, y, width, height);
    return Ray{ray.origin, ray.dir};
}

void LiveScene::reset(SceneData scene, MeshScene mesh) {
    ++geometry_serial_;
    scene_ = std::move(scene);
    layers_.clear();
    layer_ranges_.clear();
    mark_document_extent();
    mesh_ = std::move(mesh);

    groups_.clear();
    faces_.clear();
    mesh_trees_.clear();
    for (u32 b = 0; b < mesh_.batches.size(); ++b) {
        const MeshBatch& batch = mesh_.batches[b];
        if (b > 0 && batch.first_instance == mesh_.batches[b - 1].first_instance) {
            groups_.back().batch_end = b + 1;
            continue;
        }
        Group group;
        group.batch_begin = b;
        group.batch_end = b + 1;
        group.environment = batch.environment;
        if (!batch.environment && batch.first_instance < mesh_.instances.size()) {
            const u32 klass = mesh_.instances[batch.first_instance].klass;
            if (klass < scene_.classes.size()) {
                group.kind = scene_.classes[klass].kind;
                group.key = scene_.classes[klass].key;
            }
            group.switches = mesh_.instances[batch.first_instance].flags & kDrawSwitchFlags;
        }
        groups_.push_back(group);
    }
    for (Group& group : groups_) measure_group(group);

    index_scene();
    mark_level_assets_tried();
    fallback_baked_.clear();

    // Keep the build's own batching when it agrees with the class lookup; re-batch otherwise.
    bool consistent = true;
    std::fill(mesh_slot_.begin(), mesh_slot_.end(), kNone);
    for (u32 slot = 0; slot < mesh_.instances.size(); ++slot) {
        const u32 placement = mesh_.instances[slot].pad;
        if (placement >= mesh_slot_.size() || mesh_slot_[placement] != kNone) {
            consistent = false;
            break;
        }
        mesh_slot_[placement] = slot;
    }
    for (u32 p = 0; consistent && p < mesh_slot_.size(); ++p) {
        consistent = (mesh_slot_[p] == kNone) == (group_of_placement_[p] == kNone);
    }
    if (!consistent) rebatch_meshes();
    resolve_probe_lit();

    selection_.clear();
    selected_.clear();
    hatch_.clear();
    hatched_.clear();
    canvas_shown_actors_.clear();
    rebuild_markers();
    resolve_user_flags();
    clear_dirty();
    dirty_.all_markers = true;
    dirty_.all_meshes = true;
    dirty_.overlay = true;
}

void LiveScene::mark_document_extent() {
    doc_placements_ = static_cast<u32>(scene_.instances.size());
    doc_actors_ = static_cast<u32>(scene_.actor_ids.size());
    doc_classes_ = static_cast<u32>(scene_.classes.size());
}

void LiveScene::truncate_layers() {
    const auto shrink = [](auto& v, std::size_t n) {
        if (v.size() > n) v.resize(n);
    };
    shrink(scene_.instances, doc_placements_);
    shrink(scene_.placement_actor, doc_placements_);
    shrink(scene_.placement_component, doc_placements_);
    shrink(scene_.placement_light_mask, doc_placements_);
    shrink(scene_.actor_ids, doc_actors_);
    shrink(scene_.actor_nodeids, doc_actors_);
    shrink(scene_.actor_parent, doc_actors_);
    shrink(scene_.actor_world, doc_actors_);
    shrink(scene_.classes, doc_classes_);
    layer_ranges_.clear();
}

// Appends each layer after the document's placements and actors. A layer class the scene already has
// (same kind and key) is shared, so the same mesh asset draws from one group, instanced with the level's.
void LiveScene::append_layers() {
    layer_ranges_.clear();
    if (layers_.empty()) return;
    const auto fit = [](auto& v, std::size_t n, auto fill) {
        if (v.size() != n) v.resize(n, fill);
    };
    fit(scene_.placement_actor, doc_placements_, SceneData::kNoActor);
    fit(scene_.placement_component, doc_placements_, SceneData::kNoComponent);
    fit(scene_.placement_light_mask, doc_placements_, SceneData::kAllLightMask);
    fit(scene_.actor_nodeids, doc_actors_, u64{});
    fit(scene_.actor_parent, doc_actors_, SceneData::kNoActor);
    fit(scene_.actor_world, doc_actors_, Affine{});

    std::unordered_map<u64, u32> class_of_key;
    for (u32 c = 0; c < scene_.classes.size(); ++c) {
        class_of_key.emplace(group_key(scene_.classes[c].kind, scene_.classes[c].key), c);
    }
    for (const LayerScene& layer : layers_) {
        const SceneData& from = layer.scene;
        const u32        first = static_cast<u32>(scene_.instances.size());
        const u32        actor_base = static_cast<u32>(scene_.actor_ids.size());
        std::vector<u32> klass(from.classes.size());
        for (u32 c = 0; c < from.classes.size(); ++c) {
            const auto [it, added] = class_of_key.emplace(group_key(from.classes[c].kind, from.classes[c].key),
                                                          static_cast<u32>(scene_.classes.size()));
            if (added) scene_.classes.push_back(from.classes[c]);
            klass[c] = it->second;
        }
        for (u32 p = 0; p < from.instances.size(); ++p) {
            GpuInstance inst = from.instances[p];
            inst.klass = inst.klass < klass.size() ? klass[inst.klass] : kNone;
            inst.pad = first + p;
            inst.flags = (inst.flags & ~kInstanceSelected) | kInstanceLayer;
            scene_.instances.push_back(inst);
            const u32 actor = p < from.placement_actor.size() ? from.placement_actor[p] : SceneData::kNoActor;
            scene_.placement_actor.push_back(actor < from.actor_ids.size() ? actor_base + actor : SceneData::kNoActor);
            scene_.placement_component.push_back(p < from.placement_component.size() ? from.placement_component[p]
                                                                                     : SceneData::kNoComponent);
            scene_.placement_light_mask.push_back(p < from.placement_light_mask.size() ? from.placement_light_mask[p]
                                                                                       : SceneData::kAllLightMask);
        }
        for (u32 a = 0; a < from.actor_ids.size(); ++a) {
            scene_.actor_ids.push_back(from.actor_ids[a]);
            scene_.actor_nodeids.push_back(a < from.actor_nodeids.size() ? from.actor_nodeids[a] : u64{});
            const u32 parent = a < from.actor_parent.size() ? from.actor_parent[a] : SceneData::kNoActor;
            scene_.actor_parent.push_back(parent < from.actor_ids.size() ? actor_base + parent : SceneData::kNoActor);
            scene_.actor_world.push_back(a < from.actor_world.size() ? from.actor_world[a] : Affine{});
        }
        layer_ranges_.push_back({first, static_cast<u32>(scene_.instances.size()), layer.layer});
    }
}

void LiveScene::set_layers(std::vector<LayerScene> layers) {
    truncate_layers();
    layers_ = std::move(layers);
    append_layers();
    index_scene();
    rebatch_meshes();
    rebuild_markers();
    clear_dirty();
    dirty_.all_markers = true;
    dirty_.all_meshes = true;
    dirty_.overlay = true;
}

u32 LiveScene::layer_of(u32 placement) const noexcept {
    for (const LayerRange& range : layer_ranges_) {
        if (placement >= range.first && placement < range.end) return range.layer;
    }
    return kNone;
}

PickHit LiveScene::make_hit(u32 placement, f32 t, bool front, const PickedTriangle& picked, const Ray& ray) const {
    const u32     layer = layer_of(placement);
    const ActorId actor = layer == kNone ? scene_.actor_ids[scene_.placement_actor[placement]] : ActorId{};
    PickHit hit{actor, t, vec3_add(ray.origin, vec3_scale(ray.dir, t)), front, picked.row.mesh_row, picked.row.triangle, placement};
    hit.layer = layer;
    if (picked.batch != kNone) {
        const MeshBatch&    batch = mesh_.batches[picked.batch];
        const Affine        world = world_of(scene_.instances[placement]);
        std::array<Vec3, 3> corners;
        for (u32 k = 0; k < 3; ++k) corners[k] = affine_point(world, vertex_at(mesh_, batch, picked.first_index + k));
        hit.tri = corners;
        hit.bary = barycentric(corners, hit.point);
    }
    return hit;
}

std::array<Vec3, 8> LiveScene::placement_corners(u32 placement) const noexcept {
    const u32    g = group_of_placement_[placement];
    const Aabb   cube{Vec3{-kMarkerHalfExtent, -kMarkerHalfExtent, -kMarkerHalfExtent},
                      Vec3{kMarkerHalfExtent, kMarkerHalfExtent, kMarkerHalfExtent}};
    const Aabb&  box = g == kNone ? cube : groups_[g].local_bounds;
    const Affine world = world_of(scene_.instances[placement]);
    std::array<Vec3, 8> corners;
    for (u32 i = 0; i < 8; ++i) {
        corners[i] = affine_point(world, Vec3{(i & 1u) ? box.hi.x : box.lo.x, (i & 2u) ? box.hi.y : box.lo.y,
                                              (i & 4u) ? box.hi.z : box.lo.z});
    }
    return corners;
}

void LiveScene::measure_group(Group& group) const {
    Aabb& box = group.local_bounds;
    box.lo = Vec3{kInfinity, kInfinity, kInfinity};
    box.hi = Vec3{-kInfinity, -kInfinity, -kInfinity};
    for (u32 b = group.batch_begin; b < group.batch_end; ++b) {
        const MeshBatch& batch = mesh_.batches[b];
        for (u32 i = batch.first_index; i < batch.first_index + batch.index_count; ++i) {
            const Vec3 p = vertex_at(mesh_, batch, i);
            box.lo = Vec3{std::min(box.lo.x, p.x), std::min(box.lo.y, p.y), std::min(box.lo.z, p.z)};
            box.hi = Vec3{std::max(box.hi.x, p.x), std::max(box.hi.y, p.y), std::max(box.hi.z, p.z)};
        }
    }
}

// The level's build already tried every class it places; only a class an edit introduces is new.
void LiveScene::mark_level_assets_tried() {
    assets_tried_.clear();
    for (const SceneClass& c : scene_.classes) assets_tried_.insert(group_key(c.kind, c.key));
}

std::vector<SceneClass> LiveScene::take_unresolved_assets(bool retry_tried) {
    std::vector<SceneClass> out;
    std::unordered_set<u64> seen;
    for (u32 p = 0; p < group_of_placement_.size(); ++p) {
        if (group_of_placement_[p] != kNone) continue;
        const u32 klass = scene_.instances[p].klass;
        if (klass >= scene_.classes.size()) continue;
        const SceneClass& c = scene_.classes[klass];
        if (c.kind != ClassKind::MeshAsset && c.kind != ClassKind::DynamicMeshAsset) continue;
        const u64 key = group_key(c.kind, c.key);
        if (!seen.insert(key).second) continue;
        if (assets_tried_.insert(key).second || retry_tried) out.push_back(c);
    }
    return out;
}

u32 LiveScene::extend_library(std::span<const SceneClass> classes, MeshScene extra) {
    const u32 first_batch = static_cast<u32>(mesh_.batches.size());
    if (extra.batches.empty()) return first_batch;
    ++geometry_serial_;
    const i32 vertex_base = static_cast<i32>(mesh_.vertices.size());
    const u32 index_base = static_cast<u32>(mesh_.indices.size());
    mesh_.vertices.insert(mesh_.vertices.end(), extra.vertices.begin(), extra.vertices.end());
    mesh_.indices.insert(mesh_.indices.end(), extra.indices.begin(), extra.indices.end());

    const u32 first_group = static_cast<u32>(groups_.size());
    for (u32 b = 0; b < extra.batches.size(); ++b) {
        MeshBatch batch = extra.batches[b];
        const u32 probe = batch.first_instance;
        batch.first_index += index_base;
        batch.base_vertex += vertex_base;
        mesh_.batches.push_back(batch);
        const u32 index = static_cast<u32>(mesh_.batches.size() - 1);
        if (b > 0 && probe == extra.batches[b - 1].first_instance) {
            groups_.back().batch_end = index + 1;
            continue;
        }
        Group group;
        group.batch_begin = index;
        group.batch_end = index + 1;
        const u32 klass = probe < extra.instances.size() ? extra.instances[probe].klass : kNone;
        if (klass < classes.size()) {
            group.kind = classes[klass].kind;
            group.key = classes[klass].key;
        }
        if (probe < extra.instances.size()) group.switches = extra.instances[probe].flags & kDrawSwitchFlags;
        groups_.push_back(group);
    }
    for (u32 g = first_group; g < groups_.size(); ++g) measure_group(groups_[g]);

    mesh_.drawn_assets.insert(mesh_.drawn_assets.end(), extra.drawn_assets.begin(), extra.drawn_assets.end());
    mesh_.drawn_dynamic_assets.insert(mesh_.drawn_dynamic_assets.end(), extra.drawn_dynamic_assets.begin(),
                                      extra.drawn_dynamic_assets.end());
    mesh_.triangles += extra.triangles;
    mesh_.dyn_triangles += extra.dyn_triangles;
    ++counters.library_extensions;
    counters.assets_appended += static_cast<u64>(groups_.size() - first_group);

    index_scene();
    rebatch_meshes();
    rebuild_markers();
    clear_dirty();
    dirty_.all_markers = true;
    dirty_.all_meshes = true;
    dirty_.overlay = true;
    return first_batch;
}

u32 LiveScene::retire_assets(std::span<const u64> keys) {
    if (keys.empty()) return 0;
    const std::unordered_set<u64> wanted(keys.begin(), keys.end());
    u32 retired = 0;
    for (u32 g = 0; g < groups_.size(); ++g) {
        Group& group = groups_[g];
        if (group.retired || group.environment || group.kind != ClassKind::MeshAsset || !wanted.contains(group.key)) continue;
        group.retired = true;
        for (u32 b = group.batch_begin; b < group.batch_end; ++b) mesh_.triangles -= mesh_.batches[b].index_count / 3;
        // Only the retired model's faces: invalidate_faces() would also re-key every other model, and the
        // face tool reads a new pointer as a stale target.
        if (g < faces_.size()) faces_[g].reset();
        if (g < mesh_trees_.size()) mesh_trees_[g].reset();
        ++retired;
    }
    if (retired == 0) return 0;
    index_scene();
    rebatch_meshes();
    rebuild_markers();
    clear_dirty();
    dirty_.all_markers = true;
    dirty_.all_meshes = true;
    dirty_.overlay = true;
    return retired;
}

u32 LiveScene::count_drawn_assets(std::span<const u64> keys) const {
    if (keys.empty()) return 0;
    const std::unordered_set<u64> wanted(keys.begin(), keys.end());
    std::unordered_set<u64> drawn;
    for (const Group& group : groups_) {
        if (!group.retired && !group.environment && group.kind == ClassKind::MeshAsset && wanted.contains(group.key)) drawn.insert(group.key);
    }
    return static_cast<u32>(drawn.size());
}

void LiveScene::index_scene() {
    placement_tree_.rebuild = true;
    const u32 actors = static_cast<u32>(scene_.actor_ids.size());
    const u32 placements = static_cast<u32>(scene_.instances.size());

    actor_of_id_.clear();
    actor_of_id_.reserve(actors);
    for (u32 a = 0; a < std::min(actors, doc_actors_); ++a) actor_of_id_.emplace(static_cast<u32>(scene_.actor_ids[a]), a);

    const auto build_csr = [](u32 rows, const std::vector<u32>& row_of, std::vector<u32>& first,
                              std::vector<u32>& items) {
        first.assign(rows + 1, 0);
        for (u32 row : row_of) {
            if (row < rows) ++first[row + 1];
        }
        for (u32 r = 0; r < rows; ++r) first[r + 1] += first[r];
        items.resize(first[rows]);
        std::vector<u32> cursor(first.begin(), first.end() - 1);
        for (u32 i = 0; i < row_of.size(); ++i) {
            if (row_of[i] < rows) items[cursor[row_of[i]]++] = i;
        }
    };
    build_csr(actors, scene_.placement_actor, placements_first_, placements_);

    std::unordered_map<u64, u32> group_of_run;
    std::unordered_map<u64, u32> group_of_class;
    group_of_run.reserve(groups_.size());
    group_of_class.reserve(groups_.size());
    for (u32 g = 0; g < groups_.size(); ++g) {
        const Group& group = groups_[g];
        if (group.environment || group.retired) continue;
        group_of_run.emplace(run_key(group.kind, group.key, group.switches), g);
        group_of_class.emplace(group_key(group.kind, group.key), g);
    }
    group_of_placement_.assign(placements, kNone);
    for (u32 p = 0; p < placements; ++p) {
        const u32 klass = scene_.instances[p].klass;
        if (klass >= scene_.classes.size()) continue;
        const SceneClass& c = scene_.classes[klass];
        if (c.kind == ClassKind::ComponentSet) continue;
        if (const auto run = group_of_run.find(run_key(c.kind, c.key, scene_.instances[p].flags & kDrawSwitchFlags)); run != group_of_run.end()) {
            group_of_placement_[p] = run->second;
            continue;
        }
        // An edit that moves a placement to a switch its asset has no run for keeps it drawn with the asset's
        // first run until the level is rebuilt.
        const auto found = group_of_class.find(group_key(c.kind, c.key));
        if (found != group_of_class.end()) group_of_placement_[p] = found->second;
    }
    mesh_slot_.assign(placements, kNone);
    marker_slot_.assign(placements, kNone);
}

void LiveScene::rebatch_meshes() {
    std::vector<std::vector<u32>> members(groups_.size());
    for (u32 p = 0; p < group_of_placement_.size(); ++p) {
        if (group_of_placement_[p] != kNone) members[group_of_placement_[p]].push_back(p);
    }
    // Ordered by RestDraw, so a skinned batch draws the posed prefix and a rigid one the visible prefix.
    const auto rest_of = [&](u32 p) {
        return rest_draw(scene_.instances[p].flags, mesh_.draw_unposed_skinned, mesh_.draw_hidden_at_rest);
    };
    std::vector<u32> posed_count(groups_.size());
    std::vector<u32> visible_count(groups_.size());
    for (u32 g = 0; g < groups_.size(); ++g) {
        std::stable_sort(members[g].begin(), members[g].end(), [&](u32 a, u32 b) { return rest_of(a) < rest_of(b); });
        for (u32 p : members[g]) {
            const RestDraw rest = rest_of(p);
            posed_count[g] += rest == RestDraw::AllRows ? 1u : 0u;
            visible_count[g] += rest != RestDraw::None ? 1u : 0u;
        }
    }
    mesh_.instances.clear();
    mesh_.placements_drawn = 0;
    mesh_.dyn_placements_drawn = 0;
    mesh_.triangles_drawn = 0;
    mesh_.dyn_triangles_drawn = 0;
    for (u32 g = 0; g < groups_.size(); ++g) {
        const u32 first = static_cast<u32>(mesh_.instances.size());
        if (groups_[g].environment) {
            GpuInstance identity;
            identity.world[0] = identity.world[5] = identity.world[10] = 1.f;
            identity.rgba = 0xFFFFFFFFu;
            identity.flags = kInstanceVisible;
            identity.klass = identity.pad = kNone;
            mesh_.instances.push_back(identity);
            for (u32 b = groups_[g].batch_begin; b < groups_[g].batch_end; ++b) {
                mesh_.batches[b].first_instance = first;
                mesh_.batches[b].instance_count = 1;
            }
            continue;
        }
        const u32 count = static_cast<u32>(members[g].size());
        for (u32 p : members[g]) {
            mesh_slot_[p] = static_cast<u32>(mesh_.instances.size());
            mesh_.instances.push_back(scene_.instances[p]);
        }
        const bool dynamic = groups_[g].kind == ClassKind::DynamicMeshAsset;
        (dynamic ? mesh_.dyn_placements_drawn : mesh_.placements_drawn) += count;
        for (u32 b = groups_[g].batch_begin; b < groups_[g].batch_end; ++b) {
            MeshBatch& batch = mesh_.batches[b];
            batch.first_instance = first;
            batch.instance_count = batch.skinned ? posed_count[g] : visible_count[g];
            batch.run_count = count;
            (dynamic ? mesh_.dyn_triangles_drawn : mesh_.triangles_drawn) +=
                static_cast<u64>(batch.index_count / 3) * batch.instance_count;
        }
    }
}

void LiveScene::rebuild_markers() {
    markers_.clear();
    const auto canvas_shown = [&](u32 p) {
        const u32 actor = p < scene_.placement_actor.size() ? scene_.placement_actor[p] : SceneData::kNoActor;
        return actor < scene_.actor_ids.size() && std::binary_search(canvas_shown_actors_.begin(), canvas_shown_actors_.end(), scene_.actor_ids[actor]);
    };
    const auto append = [&](bool canvas_receiver) {
        for (u32 p = 0; p < doc_placements_; ++p) {
            if (group_of_placement_[p] != kNone) continue;
            if (canvas_shown(p) != canvas_receiver) continue;
            marker_slot_[p] = static_cast<u32>(markers_.size());
            markers_.push_back(scene_.instances[p]);
        }
    };
    append(false);
    const std::size_t rest = markers_.size();
    append(true);
    canvas_receiver_markers_ = static_cast<u32>(markers_.size() - rest);
}

void LiveScene::clear_dirty() {
    for (u32 slot : dirty_.markers) marker_dirty_[slot] = 0;
    for (u32 slot : dirty_.meshes) mesh_dirty_[slot] = 0;
    dirty_.markers.clear();
    dirty_.meshes.clear();
    dirty_.all_markers = false;
    dirty_.all_meshes = false;
    dirty_.overlay = false;
    marker_dirty_.resize(markers_.size(), 0);
    mesh_dirty_.resize(mesh_.instances.size(), 0);
}

void LiveScene::mark_marker(u32 slot) {
    ++counters.slots_patched;
    if (dirty_.all_markers || marker_dirty_[slot] != 0) return;
    marker_dirty_[slot] = 1;
    dirty_.markers.push_back(slot);
}

void LiveScene::mark_mesh(u32 slot) {
    ++counters.slots_patched;
    if (dirty_.all_meshes || mesh_dirty_[slot] != 0) return;
    mesh_dirty_[slot] = 1;
    dirty_.meshes.push_back(slot);
}

void LiveScene::write_world(u32 placement, const Affine& world) {
    set_world(scene_.instances[placement], world);
    if (!placement_tree_.rebuild) {
        // Past one entry per item a rebuild costs no more than the refit.
        if (placement_tree_.moved.size() < placement_tree_.placement_of_item.size()) placement_tree_.moved.push_back(placement);
        else placement_tree_.rebuild = true;
    }
    if (const u32 slot = marker_slot_[placement]; slot != kNone) {
        set_world(markers_[slot], world);
        mark_marker(slot);
    }
    if (const u32 slot = mesh_slot_[placement]; slot != kNone) {
        set_world(mesh_.instances[slot], world);
        mark_mesh(slot);
    }
}

void LiveScene::write_actor(u32 actor, const Affine& world) {
    ++counters.transform_updates;
    for (u32 i = placements_first_[actor]; i < placements_first_[actor + 1]; ++i) {
        write_world(placements_[i], world);
    }
    if (!selected_.empty()) dirty_.overlay = true;
}

u32 LiveScene::actor_index(ActorId id) const noexcept {
    const auto found = actor_of_id_.find(static_cast<u32>(id));
    return found == actor_of_id_.end() ? kNone : found->second;
}

bool LiveScene::set_actor_world(ActorId id, const Affine& world) {
    const u32 actor = actor_index(id);
    if (actor == kNone) return false;
    write_actor(actor, world);
    return true;
}

Aabb LiveScene::world_bounds(u32 placement) const noexcept {
    const u32  g = group_of_placement_[placement];
    const Aabb local = g == kNone ? Aabb{Vec3{-kMarkerHalfExtent, -kMarkerHalfExtent, -kMarkerHalfExtent},
                                         Vec3{kMarkerHalfExtent, kMarkerHalfExtent, kMarkerHalfExtent}}
                                  : groups_[g].local_bounds;
    const Affine world = world_of(scene_.instances[placement]);
    Aabb out{Vec3{kInfinity, kInfinity, kInfinity}, Vec3{-kInfinity, -kInfinity, -kInfinity}};
    for (int corner = 0; corner < 8; ++corner) {
        const Vec3 p = affine_point(world, Vec3{(corner & 1) ? local.hi.x : local.lo.x,
                                                (corner & 2) ? local.hi.y : local.lo.y,
                                                (corner & 4) ? local.hi.z : local.lo.z});
        out.lo = Vec3{std::min(out.lo.x, p.x), std::min(out.lo.y, p.y), std::min(out.lo.z, p.z)};
        out.hi = Vec3{std::max(out.hi.x, p.x), std::max(out.hi.y, p.y), std::max(out.hi.z, p.z)};
    }
    return out;
}

void LiveScene::update_transforms(std::span<const ActorId> ids, const model::Document& doc,
                                  u64 revision) {
    for (ActorId id : ids) {
        // Scene actor i is Document::actors[i] until the next structural rebuild.
        const u32           actor = actor_index(id);
        const model::Actor* source = actor < doc.actors.size() && doc.actors[actor].id == id ? &doc.actors[actor] : nullptr;
        if (actor == kNone || source == nullptr) {
            rebuild_structure(doc, revision);
            return;
        }
        scene_.actor_world[actor] = affine_from_trs(source->transform);
        write_actor(actor, scene_.actor_world[actor]);
    }
    scene_.revision = revision;
}

// ECHO_HIDE_MUTANT plants one regression for user_hidden_tests' must-fail rows (tests.cmake).
static bool hide_mutant(std::string_view arm) {
    static const std::string armed = [] {
        char        value[64]{};
        std::size_t n = 0;
        return getenv_s(&n, value, sizeof value, "ECHO_HIDE_MUTANT") == 0 && n != 0 ? std::string(value) : std::string();
    }();
    return armed == arm;
}

void LiveScene::rebuild_structure(const model::Document& doc, u64 revision) {
    ++counters.structural_rebuilds;
    scene_ = build_scene(doc, revision);
    mark_document_extent();
    append_layers();
    index_scene();
    selected_.clear();
    std::vector<ActorId> kept;
    for (ActorId id : selection_) {
        if (actor_index(id) != kNone) kept.push_back(id);
    }
    selection_ = std::move(kept);
    resolve_hatch();
    fallback_baked_.clear();
    resolve_probe_lit();
    for (ActorId id : selection_) {
        const u32 actor = actor_index(id);
        for (u32 i = placements_first_[actor]; i < placements_first_[actor + 1]; ++i) {
            selected_.push_back(placements_[i]);
            scene_.instances[placements_[i]].flags |= kInstanceSelected;
        }
    }
    culled_placements_.clear();
    for (ActorId id : preview_culled_) {
        const u32 actor = actor_index(id);
        if (actor == kNone) continue;
        for (u32 i = placements_first_[actor]; i < placements_first_[actor + 1]; ++i) {
            culled_placements_.push_back(placements_[i]);
            scene_.instances[placements_[i]].flags |= kInstancePreviewCulled;
        }
    }
    hidden_placements_.clear();
    locked_placements_.clear();
    if (!hide_mutant("no-reapply")) {
        collect_placements(user_hidden_, hidden_placements_);
        collect_placements(user_locked_, locked_placements_);
        for (u32 placement : hidden_placements_) scene_.instances[placement].flags |= kInstanceUserHidden;
        for (u32 placement : locked_placements_) scene_.instances[placement].flags |= kInstanceUserLocked;
    }
    rebatch_meshes();
    rebuild_markers();
    clear_dirty();
    dirty_.all_markers = true;
    dirty_.all_meshes = true;
    dirty_.overlay = true;
}

void LiveScene::set_instance_flag(u32 placement, u32 flag, bool on) {
    u32& flags = scene_.instances[placement].flags;
    const u32 next = on ? (flags | flag) : (flags & ~flag);
    if (next == flags) return;
    flags = next;
    if (const u32 slot = marker_slot_[placement]; slot != kNone) {
        markers_[slot].flags = next;
        mark_marker(slot);
    }
    if (const u32 slot = mesh_slot_[placement]; slot != kNone) {
        mesh_.instances[slot].flags = next;
        mark_mesh(slot);
    }
}

void LiveScene::set_preview_culled(std::span<const ActorId> ids) {
    for (u32 placement : culled_placements_) set_instance_flag(placement, kInstancePreviewCulled, false);
    culled_placements_.clear();
    preview_culled_.assign(ids.begin(), ids.end());
    for (ActorId id : preview_culled_) {
        const u32 actor = actor_index(id);
        if (actor == kNone) continue;
        for (u32 i = placements_first_[actor]; i < placements_first_[actor + 1]; ++i) culled_placements_.push_back(placements_[i]);
    }
    for (u32 placement : culled_placements_) set_instance_flag(placement, kInstancePreviewCulled, true);
}

void LiveScene::collect_placements(std::span<const ActorId> ids, std::vector<u32>& out) const {
    for (ActorId id : ids) {
        const u32 actor = actor_index(id);
        if (actor == kNone) continue;
        for (u32 i = placements_first_[actor]; i < placements_first_[actor + 1]; ++i) out.push_back(placements_[i]);
    }
}

// After a reset renumbered the placements: the flags go back on through the slots, so the next upload carries them.
void LiveScene::resolve_user_flags() {
    hidden_placements_.clear();
    locked_placements_.clear();
    collect_placements(user_hidden_, hidden_placements_);
    collect_placements(user_locked_, locked_placements_);
    for (u32 placement : hidden_placements_) set_instance_flag(placement, kInstanceUserHidden, true);
    for (u32 placement : locked_placements_) set_instance_flag(placement, kInstanceUserLocked, true);
}

void LiveScene::set_user_hidden(std::span<const ActorId> ids) {
    for (u32 placement : hidden_placements_) set_instance_flag(placement, kInstanceUserHidden, false);
    hidden_placements_.clear();
    user_hidden_.assign(ids.begin(), ids.end());
    collect_placements(user_hidden_, hidden_placements_);
    for (u32 placement : hidden_placements_) set_instance_flag(placement, kInstanceUserHidden, true);
}

void LiveScene::set_user_locked(std::span<const ActorId> ids) {
    for (u32 placement : locked_placements_) set_instance_flag(placement, kInstanceUserLocked, false);
    locked_placements_.clear();
    user_locked_.assign(ids.begin(), ids.end());
    collect_placements(user_locked_, locked_placements_);
    for (u32 placement : locked_placements_) set_instance_flag(placement, kInstanceUserLocked, true);
}

void LiveScene::set_selection(std::span<const ActorId> ids) {
    const auto set_flag = [&](u32 placement, bool on) { set_instance_flag(placement, kInstanceSelected, on); };
    for (u32 placement : selected_) set_flag(placement, false);
    selected_.clear();
    selection_.clear();
    for (ActorId id : ids) {
        const u32 actor = actor_index(id);
        if (actor == kNone) continue;
        selection_.push_back(id);
        for (u32 i = placements_first_[actor]; i < placements_first_[actor + 1]; ++i) {
            selected_.push_back(placements_[i]);
        }
    }
    for (u32 placement : selected_) set_flag(placement, true);
    dirty_.overlay = true;
}

void LiveScene::set_canvas_shown_placements(std::span<const u32> placements) {
    std::vector<ActorId> actors;
    for (const u32 p : placements) {
        const u32 actor = p < scene_.placement_actor.size() ? scene_.placement_actor[p] : SceneData::kNoActor;
        if (actor < scene_.actor_ids.size()) actors.push_back(scene_.actor_ids[actor]);
    }
    std::sort(actors.begin(), actors.end());
    actors.erase(std::unique(actors.begin(), actors.end()), actors.end());
    if (actors == canvas_shown_actors_) return;
    canvas_shown_actors_ = std::move(actors);
    rebuild_markers();
    dirty_.all_markers = true;
}

void LiveScene::set_hatch(std::span<const ActorId> ids) {
    hatch_.assign(ids.begin(), ids.end());
    resolve_hatch();
}

bool LiveScene::set_probe_lit(std::span<const ActorId> ids, u16 light_mask) {
    probe_lit_.assign(ids.begin(), ids.end());
    probe_lit_mask_ = light_mask;
    return resolve_probe_lit();
}

bool LiveScene::set_unbaked_fallback(std::span<const ActorId> ids) {
    unbaked_fallback_.assign(ids.begin(), ids.end());
    return resolve_probe_lit();
}

bool LiveScene::resolve_unbaked_fallback(std::span<const u8> placement_baked) {
    fallback_baked_.assign(placement_baked.begin(), placement_baked.end());
    return resolve_probe_lit();
}

namespace {
// ECHO_LIGHTMAP_MUTANT=fallback-drops-bake: every out-of-date object drops its last bake for probe light, for the
// must-fail row of bake_selftest's "Show out-of-date lighting" off check.
bool fallback_drops_bake_mutant() {
    static const bool planted = [] {
        char*       value = nullptr;
        std::size_t length = 0;
        if (_dupenv_s(&value, &length, "ECHO_LIGHTMAP_MUTANT") != 0 || !value) return false;
        const bool on = std::strcmp(value, "fallback-drops-bake") == 0;
        std::free(value);
        return on;
    }();
    return planted;
}
}  // namespace

bool LiveScene::resolve_probe_lit() {
    std::vector<u8> want(doc_placements_, 0);
    const auto mark = [&](std::span<const ActorId> ids, bool keep_baked, bool movables) {
        for (ActorId id : ids) {
            const u32 actor = actor_index(id);
            if (actor == kNone) continue;
            for (u32 i = placements_first_[actor]; i < placements_first_[actor + 1]; ++i) {
                const u32 p = placements_[i];
                if (p >= want.size()) continue;
                const GpuInstance& inst = scene_.instances[p];
                const bool lit_mesh = inst.klass < scene_.classes.size() && scene_.classes[inst.klass].kind == ClassKind::MeshAsset
                                      && (movables || (inst.flags & (kInstanceModelRow | kUnscriptedInstanceModelRow)) == 0);
                const bool baked = keep_baked && p < fallback_baked_.size() && fallback_baked_[p] != 0;
                if (lit_mesh && !baked) want[p] = 1;
            }
        }
    };
    mark(probe_lit_, false, true);
    mark(unbaked_fallback_, !fallback_drops_bake_mutant(), false);
    bool changed = scene_.probe_lit_light_mask != probe_lit_mask_;
    scene_.probe_lit_light_mask = probe_lit_mask_;
    for (u32 p = 0; p < want.size(); ++p) {
        const bool probe_lit = want[p] != 0;
        changed = changed || probe_lit != ((scene_.instances[p].flags & kProbeLitRow) != 0);
        set_instance_flag(p, kProbeLitRow, probe_lit);
    }
    return changed;
}

void LiveScene::resolve_hatch() {
    hatched_.clear();
    for (ActorId id : hatch_) {
        const u32 actor = actor_index(id);
        if (actor == kNone) continue;
        for (u32 i = placements_first_[actor]; i < placements_first_[actor + 1]; ++i) hatched_.push_back(placements_[i]);
    }
    dirty_.overlay = true;
}

std::span<const MeshBatch> LiveScene::group_batches(u32 placement) const noexcept {
    const u32 g = placement < group_of_placement_.size() ? group_of_placement_[placement] : kNone;
    if (g == kNone) return {};
    return std::span<const MeshBatch>(mesh_.batches.data() + groups_[g].batch_begin,
                                      groups_[g].batch_end - groups_[g].batch_begin);
}

bool LiveScene::hidden_in_game(const MeshBatch& batch, u32 placement, bool unscripted_drawn) const noexcept {
    if (batch.unscripted_instance_model) return !unscripted_drawn;
    return batch.skinned && !mesh_.draw_unposed_skinned && (scene_.instances[placement].flags & kInstanceUnposed) != 0;
}

std::vector<u8> LiveScene::actors_hidden_in_game(bool unscripted_drawn) const {
    std::vector<u8> hidden(doc_actors_, 0);
    for (u32 p = 0; p < doc_placements_; ++p) {
        const u32 g = group_of_placement_[p];
        if (g == kNone) continue;
        for (u32 b = groups_[g].batch_begin; b < groups_[g].batch_end; ++b) {
            if (!hidden_in_game(mesh_.batches[b], p, unscripted_drawn)) continue;
            hidden[scene_.placement_actor[p]] = 1;
            break;
        }
    }
    return hidden;
}

struct LiveScene::MeshTree {
    BoxBvh                         bvh;                    // items: the group's triangles in batch order
    std::vector<u32>               batch_first_triangle;   // per batch of the group, then the total
    std::vector<ModelFaces::Range> ranges;                 // the batch layout it was built from

    bool built_from(std::span<const MeshBatch> batches) const noexcept {
        if (batches.size() != ranges.size()) return false;
        for (std::size_t b = 0; b < batches.size(); ++b) {
            if (ranges[b] != ModelFaces::Range{batches[b].first_index, batches[b].index_count, batches[b].base_vertex}) return false;
        }
        return true;
    }
    std::size_t bytes() const noexcept {
        return sizeof(MeshTree) + bvh.memory_bytes() + batch_first_triangle.capacity() * sizeof(u32)
               + ranges.capacity() * sizeof(ModelFaces::Range);
    }
};

const LiveScene::MeshTree& LiveScene::mesh_tree(u32 group) const {
    if (mesh_trees_.size() < groups_.size()) mesh_trees_.resize(groups_.size());
    std::shared_ptr<const MeshTree>& cached = mesh_trees_[group];
    const std::span<const MeshBatch> batches(mesh_.batches.data() + groups_[group].batch_begin,
                                             groups_[group].batch_end - groups_[group].batch_begin);
    if (cached && cached->built_from(batches)) return *cached;

    auto tree = std::make_shared<MeshTree>();
    u32  triangles = 0;
    for (const MeshBatch& batch : batches) {
        tree->batch_first_triangle.push_back(triangles);
        tree->ranges.push_back({batch.first_index, batch.index_count, batch.base_vertex});
        triangles += batch.index_count / 3;
    }
    tree->batch_first_triangle.push_back(triangles);
    std::vector<Vec3> lo(triangles), hi(triangles), centre(triangles);
    u32               item = 0;
    for (const MeshBatch& batch : batches) {
        const u32 end = batch.first_index + batch.index_count - batch.index_count % 3;
        for (u32 i = batch.first_index; i < end; i += 3, ++item) {
            triangle_box(vertex_at(mesh_, batch, i), vertex_at(mesh_, batch, i + 1), vertex_at(mesh_, batch, i + 2),
                         lo[item], hi[item], centre[item]);
        }
    }
    tree->bvh.build(lo, hi, centre);
    cached = std::move(tree);
    return *cached;
}

// The placement's world box, padded so rounding never drops a placement whose local box the linear scan
// enters. False where the scan skips the placement: no bounds, or a singular world.
// pick_bvh_thin_box_empty's must-fail: the placement tree leaves out placements under 1 cm thick.
bool g_mutant_pick_thin_box_empty = false;

bool LiveScene::placement_pick_box(u32 placement, Vec3& lo, Vec3& hi) const {
    const u32 g = group_of_placement_[placement];
    if (g != kNone && groups_[g].local_bounds.lo.x > groups_[g].local_bounds.hi.x) return false;
    Affine inverse;
    if (!affine_inverse(world_of(scene_.instances[placement]), inverse)) return false;
    const Aabb box = world_bounds(placement);
    if (g_mutant_pick_thin_box_empty
        && std::min({box.hi.x - box.lo.x, box.hi.y - box.lo.y, box.hi.z - box.lo.z}) < 0.01f) return false;
    const f32  coords[6] = {box.lo.x, box.lo.y, box.lo.z, box.hi.x, box.hi.y, box.hi.z};
    f32        reach = 0.f;
    for (const f32 c : coords) {
        if (!std::isfinite(c)) {
            // The scan's slab test lets a non-finite local ray through, so this box takes every ray.
            lo = Vec3{-kInfinity, -kInfinity, -kInfinity};
            hi = Vec3{kInfinity, kInfinity, kInfinity};
            return true;
        }
        reach = std::max(reach, std::fabs(c));
    }
    const f32 pad = 1e-4f * (1.f + reach);
    lo = Vec3{box.lo.x - pad, box.lo.y - pad, box.lo.z - pad};
    hi = Vec3{box.hi.x + pad, box.hi.y + pad, box.hi.z + pad};
    return true;
}

void LiveScene::refresh_placement_tree() const {
    PlacementTree& tree = placement_tree_;
    const u32      placements = static_cast<u32>(scene_.instances.size());
    if (tree.item_of_placement.size() != placements) tree.rebuild = true;
    // Refitted boxes stay in their old subtrees, so the tree loosens as placements travel; past a quarter
    // of the items moved, a rebuild restores it.
    tree.refit_moves += tree.moved.size();
    if (tree.refit_moves > tree.placement_of_item.size() / 4) tree.rebuild = true;
    if (!tree.rebuild) {
        if (tree.moved.empty()) return;
        for (const u32 p : tree.moved) {
            const u32 item = tree.item_of_placement[p];
            Vec3      lo{};
            Vec3      hi{};
            if (placement_pick_box(p, lo, hi) != (item != kNone)) {
                tree.rebuild = true;
                break;
            }
            if (item == kNone) continue;
            tree.lo[item] = lo;
            tree.hi[item] = hi;
        }
        if (!tree.rebuild) {
            tree.bvh.refit(tree.lo, tree.hi);
            tree.moved.clear();
            ++tree.counters.refits;
            return;
        }
    }
    tree.lo.clear();
    tree.hi.clear();
    tree.placement_of_item.clear();
    tree.item_of_placement.assign(placements, kNone);
    std::vector<Vec3> centre;
    for (u32 p = 0; p < placements; ++p) {
        Vec3 lo{};
        Vec3 hi{};
        if (!placement_pick_box(p, lo, hi)) continue;
        tree.item_of_placement[p] = static_cast<u32>(tree.placement_of_item.size());
        tree.placement_of_item.push_back(p);
        tree.lo.push_back(lo);
        tree.hi.push_back(hi);
        centre.push_back(std::isfinite(lo.x) ? Vec3{(lo.x + hi.x) * 0.5f, (lo.y + hi.y) * 0.5f, (lo.z + hi.z) * 0.5f} : Vec3{});
    }
    tree.bvh.build(tree.lo, tree.hi, centre);
    tree.rebuild = false;
    tree.moved.clear();
    tree.refit_moves = 0;
    ++tree.counters.rebuilds;
}

LiveScene::TriangleHit LiveScene::nearest_triangle(u32 placement, Vec3 o, Vec3 d, f32 max_t, f32 facing_sign,
                                                   const PickFilter& filter, bool linear, PickStats* stats) const {
    const u32    g = group_of_placement_[placement];
    const Group& group = groups_[g];
    TriangleHit  best{kNone, 0, max_t};
    u32          best_item = kNone;
    u32          tests = 0;
    u32          nodes = 0;
    // `item` numbers the group's triangles in batch order. The tree meets them out of order, so on equal
    // distance the lower item wins: what the linear scan's strict `<` keeps.
    const auto test = [&](u32 b, u32 i, u32 item) {
        const MeshBatch& batch = mesh_.batches[b];
        const Vec3       v0 = vertex_at(mesh_, batch, i);
        const Vec3       v1 = vertex_at(mesh_, batch, i + 1);
        const Vec3       v2 = vertex_at(mesh_, batch, i + 2);
        f32              hit = 0.f;
        ++tests;
        // Front is counter-clockwise on screen (raster_state), i.e. (v1-v0)x(v2-v0) facing the ray's origin.
        if (ray_triangle(o, d, v0, v1, v2, hit) && (hit < best.t || (hit == best.t && best_item != kNone && item < best_item))
            && (filter.back_faces || facing_sign * vec3_dot(vec3_cross(vec3_sub(v1, v0), vec3_sub(v2, v0)), d) < 0.f)) {
            best = TriangleHit{b, i, hit};
            best_item = item;
        }
    };
    if (linear) {
        u32 item = 0;
        for (u32 b = group.batch_begin; b < group.batch_end; ++b) {
            const MeshBatch& batch = mesh_.batches[b];
            const u32        triangles = batch.index_count / 3;
            if (filter.hidden_in_game || !hidden_in_game(batch, placement, filter.unscripted_drawn)) {
                for (u32 k = 0; k < triangles; ++k) test(b, batch.first_index + 3 * k, item + k);
            }
            item += triangles;
        }
    } else {
        const MeshTree&         tree = mesh_tree(g);
        const std::vector<u32>& first = tree.batch_first_triangle;
        nodes = tree.bvh.walk(o, d, best.t, [&](u32 item) {
            const u32 local = static_cast<u32>(std::upper_bound(first.begin(), first.end(), item) - first.begin()) - 1;
            const u32 b = group.batch_begin + local;
            if (!filter.hidden_in_game && hidden_in_game(mesh_.batches[b], placement, filter.unscripted_drawn)) return;
            test(b, mesh_.batches[b].first_index + 3 * (item - first[local]), item);
        });
    }
    if (stats != nullptr) {
        stats->triangle_tests += tests;
        stats->nodes_visited += nodes;
    }
    return best;
}

bool LiveScene::hit_placement(u32 placement, const Ray& ray, f32 max_t, f32& t, PickStats* stats, bool linear, bool* front,
                              const PickFilter& filter, PickedTriangle* picked) const {
    const u32 flags = scene_.instances[placement].flags;
    if (!filter.skip.empty() && layer_of(placement) == kNone
        && std::binary_search(filter.skip.begin(), filter.skip.end(), scene_.actor_ids[scene_.placement_actor[placement]])) {
        return false;
    }
    if (!filter.user_hidden && (flags & kInstanceUserHidden) != 0 && !hide_mutant("pick-hidden")) return false;
    if (!filter.user_locked && (flags & kInstanceUserLocked) != 0) return false;
    Affine inverse;
    if (!affine_inverse(world_of(scene_.instances[placement]), inverse)) return false;
    const Vec3 o = affine_point(inverse, ray.origin);
    const Vec3 d = affine_vector(inverse, ray.dir);

    if (group_of_placement_[placement] == kNone) {
        if (!filter.markers || placement >= doc_placements_) return false;
        const Aabb cube{Vec3{-kMarkerHalfExtent, -kMarkerHalfExtent, -kMarkerHalfExtent},
                        Vec3{kMarkerHalfExtent, kMarkerHalfExtent, kMarkerHalfExtent}};
        f32 enter = 0.f;
        f32 exit = 0.f;
        if (!ray_box(o, d, cube, enter, exit) || enter >= max_t) return false;
        if (!filter.back_faces && enter <= 0.f) return false;   // from inside, the cube shows only back faces
        t = enter;
        if (front != nullptr) *front = true;
        if (picked != nullptr) *picked = PickedTriangle{};
        return true;
    }
    // The raster's winding is world space: a mirrored placement turns its object-space winding over.
    const f32*        w = scene_.instances[placement].world;
    const f32         det = w[0] * (w[5] * w[10] - w[6] * w[9]) - w[1] * (w[4] * w[10] - w[6] * w[8]) + w[2] * (w[4] * w[9] - w[5] * w[8]);
    const TriangleHit hit = nearest_triangle(placement, o, d, max_t, det < 0.f ? -1.f : 1.f, filter, linear, stats);
    if (hit.batch == kNone) return false;
    const MeshBatch& batch = mesh_.batches[hit.batch];
    t = hit.t;
    if (picked != nullptr) {
        *picked = PickedTriangle{RowTriangle{batch.mesh_row, batch.row_triangle_base + (hit.index - batch.first_index) / 3}, hit.batch, hit.index};
    }
    if (front != nullptr) {
        Vec3 normal{};
        for (u32 k = hit.index; k < hit.index + 3; ++k) {
            const MeshVertexPNT& v = mesh_.vertices[static_cast<std::size_t>(static_cast<i64>(batch.base_vertex) + mesh_.indices[k])];
            normal = vec3_add(normal, Vec3{v.normal[0], v.normal[1], v.normal[2]});
        }
        // Normals take the inverse transpose, so n.(eye - hit) keeps its sign in the placement's own space.
        // A mesh without usable normals says nothing about its facing, so it does not count as a back face.
        *front = vec3_dot(normal, d) < 0.f || vec3_dot(normal, normal) < 1e-12f;
    }
    return true;
}

std::optional<PickHit> LiveScene::pick_among(std::span<const u32> placements, const Ray& ray, const PickFilter& filter,
                                             bool linear, PickStats& stats) const {
    struct Candidate {
        f32 t;
        u32 placement;
    };
    std::vector<Candidate> candidates;
    const Aabb cube{Vec3{-kMarkerHalfExtent, -kMarkerHalfExtent, -kMarkerHalfExtent},
                    Vec3{kMarkerHalfExtent, kMarkerHalfExtent, kMarkerHalfExtent}};
    for (const u32 p : placements) {
        const u32   g = group_of_placement_[p];
        const Aabb& box = g == kNone ? cube : groups_[g].local_bounds;
        if (box.lo.x > box.hi.x) continue;
        Affine inverse;
        if (!affine_inverse(world_of(scene_.instances[p]), inverse)) continue;
        f32 enter = 0.f;
        f32 exit = 0.f;
        if (ray_box(affine_point(inverse, ray.origin), affine_vector(inverse, ray.dir), box, enter, exit)) {
            candidates.push_back({enter, p});
        }
    }
    std::sort(candidates.begin(), candidates.end(),
              [](const Candidate& a, const Candidate& b) { return a.t < b.t; });

    f32         best = kInfinity;
    u32         best_placement = kNone;
    bool        best_front = true;
    PickedTriangle best_row{};
    for (const Candidate& c : candidates) {
        if (c.t >= best) break;   // sorted by entry: nothing later can be nearer
        if (group_of_placement_[c.placement] != kNone) ++stats.meshes_tested;
        f32         t = 0.f;
        bool        front = true;
        PickedTriangle row{};
        if (hit_placement(c.placement, ray, best, t, &stats, linear, &front, filter, &row)) {
            best = t;
            best_placement = c.placement;
            best_front = front;
            best_row = row;
        }
    }
    stats.candidates = static_cast<u32>(candidates.size());
    if (best_placement == kNone) return std::nullopt;
    return make_hit(best_placement, best, best_front, best_row, ray);
}

std::optional<PickHit> LiveScene::pick(const Ray& ray, PickStats* stats, const PickFilter& filter) const {
    refresh_placement_tree();
    PickStats        local;
    std::vector<u32> reached;
    local.nodes_visited = placement_tree_.bvh.walk(ray.origin, ray.dir, kInfinity, [&](u32 item) {
        reached.push_back(placement_tree_.placement_of_item[item]);
    });
    // Ascending, the order the linear scan meets placements in, so std::sort leaves equal entries alike.
    std::sort(reached.begin(), reached.end());
    std::optional<PickHit> hit = pick_among(reached, ray, filter, false, local);
    if (stats != nullptr) *stats = local;
    return hit;
}

std::optional<PickHit> LiveScene::pick_linear(const Ray& ray, PickStats* stats, const PickFilter& filter) const {
    std::vector<u32> every(scene_.instances.size());
    std::iota(every.begin(), every.end(), 0u);
    PickStats              local;
    std::optional<PickHit> hit = pick_among(every, ray, filter, true, local);
    if (stats != nullptr) *stats = local;
    return hit;
}

void LiveScene::build_pick_trees() const {
    refresh_placement_tree();
    for (const u32 g : group_of_placement_) {
        if (g != kNone) mesh_tree(g);
    }
}

std::size_t LiveScene::pick_tree_bytes() const noexcept {
    const PlacementTree& tree = placement_tree_;
    std::size_t          bytes = tree.bvh.memory_bytes() + (tree.lo.capacity() + tree.hi.capacity()) * sizeof(Vec3)
                        + (tree.placement_of_item.capacity() + tree.item_of_placement.capacity() + tree.moved.capacity()) * sizeof(u32);
    for (const std::shared_ptr<const MeshTree>& mesh : mesh_trees_) {
        if (mesh) bytes += mesh->bytes();
    }
    return bytes;
}

std::optional<PickHit> LiveScene::pick_exhaustive(const Ray& ray, const PickFilter& filter) const {
    f32         best = kInfinity;
    u32         best_placement = kNone;
    bool        best_front = true;
    PickedTriangle best_row{};
    for (u32 p = 0; p < scene_.instances.size(); ++p) {
        f32         t = 0.f;
        bool        front = true;
        PickedTriangle row{};
        if (hit_placement(p, ray, best, t, nullptr, true, &front, filter, &row)) {
            best = t;
            best_placement = p;
            best_front = front;
            best_row = row;
        }
    }
    if (best_placement == kNone) return std::nullopt;
    return make_hit(best_placement, best, best_front, best_row, ray);
}

std::vector<LiveScene::BackdropDraw> LiveScene::backdrop_draws() const {
    std::vector<BackdropDraw> out;
    for (const MeshBatch& batch : mesh_.batches) {
        if (batch.environment) {
            out.push_back({batch.material, batch.shaderset, batch.sort_priority, batch.index_count / 3, {batch.backdrop_row, batch.row_triangle_base * 3}});
        }
    }
    return out;
}

// Every backdrop triangle, no bounds: it runs once per click, and the backdrop is a handful of draws.
std::optional<LiveScene::BackdropHit> LiveScene::pick_backdrop(const Ray& ray, std::span<const model::BackdropPiece> hidden) const {
    std::optional<BackdropHit> best;
    u32 draw = 0;
    for (const MeshBatch& batch : mesh_.batches) {
        if (!batch.environment) continue;
        if (std::ranges::binary_search(hidden, model::BackdropPiece{batch.backdrop_row, batch.row_triangle_base * 3})) {
            ++draw;
            continue;
        }
        const u32 end = batch.first_index + batch.index_count - batch.index_count % 3;
        for (u32 i = batch.first_index; i < end; i += 3) {
            f32 t = 0.f;
            if (ray_triangle(ray.origin, ray.dir, vertex_at(mesh_, batch, i), vertex_at(mesh_, batch, i + 1),
                             vertex_at(mesh_, batch, i + 2), t)
                && (!best || t < best->distance)) {
                best = BackdropHit{draw, t};
            }
        }
        ++draw;
    }
    return best;
}

std::optional<Aabb> LiveScene::backdrop_bounds(u32 draw) const {
    u32 at = 0;
    for (const MeshBatch& batch : mesh_.batches) {
        if (!batch.environment || at++ != draw) continue;
        if (batch.index_count == 0) return std::nullopt;
        Aabb box{vertex_at(mesh_, batch, batch.first_index), vertex_at(mesh_, batch, batch.first_index)};
        for (u32 i = batch.first_index; i < batch.first_index + batch.index_count; ++i) {
            const Vec3 p = vertex_at(mesh_, batch, i);
            box.lo = {std::min(box.lo.x, p.x), std::min(box.lo.y, p.y), std::min(box.lo.z, p.z)};
            box.hi = {std::max(box.hi.x, p.x), std::max(box.hi.y, p.y), std::max(box.hi.z, p.z)};
        }
        return box;
    }
    return std::nullopt;
}

std::shared_ptr<const ModelFaces> LiveScene::model_faces(u32 placement) const {
    const u32 g = placement < group_of_placement_.size() ? group_of_placement_[placement] : kNone;
    if (g == kNone || groups_[g].environment) return nullptr;
    const std::span<const MeshBatch> batches = group_batches(placement);
    if (faces_.size() < groups_.size()) faces_.resize(groups_.size());
    std::shared_ptr<const ModelFaces>& cached = faces_[g];
    if (!cached || !cached->built_from(batches)) cached = ModelFaces::build(mesh_.vertices, mesh_.indices, batches);
    return cached;
}

std::optional<LiveScene::FaceHit> LiveScene::pick_face(const Ray& ray, u32 placement, u32* triangle_tests) const {
    const std::shared_ptr<const ModelFaces> faces = model_faces(placement);
    if (!faces) return std::nullopt;
    Affine inverse;
    if (!affine_inverse(world_of(scene_.instances[placement]), inverse)) return std::nullopt;
    const std::optional<ModelFaces::Hit> hit =
        faces->intersect(affine_point(inverse, ray.origin), affine_vector(inverse, ray.dir), triangle_tests);
    if (!hit) return std::nullopt;
    return FaceHit{hit->triangle, faces->row_triangle(hit->triangle), hit->t,
                   vec3_add(ray.origin, vec3_scale(ray.dir, hit->t))};
}

}  // namespace echo::render
