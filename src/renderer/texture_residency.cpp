#include <echo/renderer/texture_residency.hpp>

#include <echo/codecs/texture_resource.hpp>
#include <echo/codecs/texture_streaming.hpp>

#include <algorithm>
#include <cmath>
#include <unordered_map>

namespace echo::render {

u32 engine_size_requirement(f32 area_scale, f32 distance) noexcept {
    const f32 d = std::fmax(0.000001f, distance);
    const f32 texels = 784.66589f / d;
    const f32 half_log2 = std::fmax(std::log(texels * texels * area_scale) * 0.72134751f, 0.f);
    return static_cast<u32>(std::ceil(std::fmin(half_log2, 64.f)));
}

u32 engine_required_mips(f32 area_scale, f32 distance, u32 resident, u32 total_mips, u32 cap) noexcept {
    u32 mips = area_scale >= 0.f ? engine_size_requirement(area_scale, distance) : 16u;
    if (mips < resident) {
        mips = std::max(mips, engine_size_requirement(area_scale, std::fmax(0.f, distance - kEngineStreamLookahead)));
    }
    return std::min(std::max(mips, kEngineShippedMips), std::min(total_mips, cap));
}

namespace {

struct Plane {
    f32 x, y, z, w;
};

Plane plane_of(const Mat4& m, int row, f32 sign) {
    Plane p{m.m[3][0] + sign * m.m[row][0], m.m[3][1] + sign * m.m[row][1], m.m[3][2] + sign * m.m[row][2],
            m.m[3][3] + sign * m.m[row][3]};
    const f32 length = std::sqrt(p.x * p.x + p.y * p.y + p.z * p.z);
    if (length > 0.f) p = {p.x / length, p.y / length, p.z / length, p.w / length};
    return p;
}

// Left, right, bottom, top, and in front of the eye. No far plane: past it the requirement is the
// shipped 8 mips anyway.
struct Frustum {
    Plane planes[5];
    explicit Frustum(const Mat4& m)
        : planes{plane_of(m, 0, 1.f), plane_of(m, 0, -1.f), plane_of(m, 1, 1.f), plane_of(m, 1, -1.f),
                 plane_of(m, 3, 0.f)} {}
    bool sees(Vec3 c, f32 r) const {
        for (const Plane& p : planes) {
            if (p.x * c.x + p.y * c.y + p.z * c.z + p.w < -r) return false;
        }
        return true;
    }
};

Vec3 transform_point(const f32 (&w)[12], Vec3 p) {
    return {w[0] * p.x + w[1] * p.y + w[2] * p.z + w[3], w[4] * p.x + w[5] * p.y + w[6] * p.z + w[7],
            w[8] * p.x + w[9] * p.y + w[10] * p.z + w[11]};
}

f32 max_axis_scale(const f32 (&w)[12]) {
    f32 largest = 0.f;
    for (int c = 0; c < 3; ++c) {
        largest = std::max(largest, std::sqrt(w[c] * w[c] + w[4 + c] * w[4 + c] + w[8 + c] * w[8 + c]));
    }
    return largest;
}

struct SystemBuild {
    Aabb                              local{};
    bool                              has_local{};
    std::vector<u32>                  batches;
    std::unordered_map<u32, f32>      texture_scale;
};

Aabb joined(const Aabb& a, const Aabb& b) {
    return {{std::min(a.lo.x, b.lo.x), std::min(a.lo.y, b.lo.y), std::min(a.lo.z, b.lo.z)},
            {std::max(a.hi.x, b.hi.x), std::max(a.hi.y, b.hi.y), std::max(a.hi.z, b.hi.z)}};
}

struct GeometryScratch {
    std::vector<f32> positions, uvs;
    std::vector<u32> corners;
};

BatchGeometry geometry_of(const MeshScene& mesh, const MeshBatch& batch, GeometryScratch& scratch) {
    BatchGeometry out{.measured = true};
    scratch.positions.clear();
    scratch.uvs.clear();
    scratch.corners.clear();
    for (u32 k = 0; k < batch.index_count; ++k) {
        const std::size_t at = static_cast<std::size_t>(batch.first_index) + k;
        if (at >= mesh.indices.size()) break;
        const i64 vertex = static_cast<i64>(batch.base_vertex) + mesh.indices[at];
        if (vertex < 0 || static_cast<std::size_t>(vertex) >= mesh.vertices.size()) break;
        const MeshVertexPNT& v = mesh.vertices[static_cast<std::size_t>(vertex)];
        scratch.positions.insert(scratch.positions.end(), {v.pos[0], v.pos[1], v.pos[2]});
        scratch.uvs.insert(scratch.uvs.end(), {v.uv[0], v.uv[1]});
        scratch.corners.push_back(k);
        const Vec3 p{v.pos[0], v.pos[1], v.pos[2]};
        out.bounds = out.drawable ? joined(out.bounds, {p, p}) : Aabb{p, p};
        out.drawable = true;
    }
    out.scale = codecs::max_world_per_uv_area(scratch.positions, scratch.uvs, scratch.corners);
    if (!codecs::is_streamable_scale(out.scale)) out.scale = codecs::no_uv_area_scale(scratch.positions, scratch.corners);
    return out;
}

}  // namespace

TextureResidencyPlan plan_texture_residency(const MeshScene& mesh, const MaterialScene& materials) {
    std::vector<BatchGeometry> kept;
    return plan_texture_residency(mesh, materials, kept);
}

TextureResidencyPlan plan_texture_residency(const MeshScene& mesh, const MaterialScene& materials, std::vector<BatchGeometry>& kept) {
    TextureResidencyPlan plan;
    plan.total_mips.resize(materials.textures.size());
    plan.streams.resize(materials.textures.size());
    for (std::size_t t = 0; t < materials.textures.size(); ++t) {
        const TextureUpload& upload = materials.textures[t];
        plan.total_mips[t] = upload.total_mips;
        plan.streams[t] = upload.streamable.empty() ? 0 : 1;
    }

    std::unordered_map<u64, u32> system_of_model;
    std::vector<SystemBuild>     builds;
    GeometryScratch              scratch;
    kept.resize(mesh.batches.size());
    for (std::size_t b = 0; b < mesh.batches.size(); ++b) {
        const MeshBatch& batch = mesh.batches[b];
        if (batch.index_count < 3 || batch.instance_count == 0) continue;
        u32 system = static_cast<u32>(builds.size());
        if (!batch.environment && batch.model_asset != 0) {
            const auto [it, added] = system_of_model.emplace(batch.model_asset, system);
            system = it->second;
            if (added) builds.emplace_back();
        } else {
            builds.emplace_back();
        }
        SystemBuild& build = builds[system];
        build.batches.push_back(static_cast<u32>(b));

        BatchGeometry& geometry = kept[b];
        if (!geometry.measured) geometry = geometry_of(mesh, batch, scratch);
        if (geometry.drawable) {
            build.local = build.has_local ? joined(build.local, geometry.bounds) : geometry.bounds;
            build.has_local = true;
        }

        const auto add = [&](u32 texture) {
            if (texture >= materials.textures.size()) return;
            f32& largest = build.texture_scale[texture];
            largest = std::max(largest, geometry.scale);
        };
        if (b < materials.batch_texture.size()) add(materials.batch_texture[b]);
        if (b < materials.batch_emissive_texture.size()) add(materials.batch_emissive_texture[b]);
        if (b < materials.batch_pass.size()) {
            for (const u32 map : materials.batch_pass[b].maps) add(map);
        }
    }

    plan.systems.reserve(builds.size());
    for (SystemBuild& build : builds) {
        if (build.texture_scale.empty() || !build.has_local) continue;
        StreamingSystem system;
        system.centre = vec3_scale(vec3_add(build.local.lo, build.local.hi), 0.5f);
        system.radius = 0.5f * vec3_length(vec3_sub(build.local.hi, build.local.lo));
        system.batches = std::move(build.batches);
        for (const auto& [texture, scale] : build.texture_scale) system.textures.push_back({texture, scale});
        std::sort(system.textures.begin(), system.textures.end(),
                  [](const StreamingTexture& a, const StreamingTexture& b) { return a.texture < b.texture; });
        plan.systems.push_back(std::move(system));
    }
    return plan;
}

std::vector<u32> resident_mips_for(const TextureResidencyPlan& plan, const MeshScene& mesh,
                                   std::span<const ResidencyView> views, std::span<const u32> resident) {
    std::vector<u32> out(resident.begin(), resident.end());
    out.resize(plan.total_mips.size(), kEngineShippedMips);
    std::vector<u32> wanted(plan.total_mips.size(), 0);
    std::vector<Frustum> frusta;
    frusta.reserve(views.size());
    for (const ResidencyView& view : views) frusta.emplace_back(view.view_proj ? *view.view_proj : Mat4{});

    // Min distance and max scale are the same over a placement counted twice, so the batches of a
    // model need no de-duplication of their shared placements.
    for (const StreamingSystem& system : plan.systems) {
        f32  nearest = 0.f;
        f32  largest_scale = 0.f;
        bool sampled = false;
        for (const u32 b : system.batches) {
            if (b >= mesh.batches.size()) continue;
            const MeshBatch& batch = mesh.batches[b];
            for (u32 i = 0; i < batch.instance_count; ++i) {
                const std::size_t at = static_cast<std::size_t>(batch.first_instance) + i;
                if (at >= mesh.instances.size()) break;
                const GpuInstance& instance = mesh.instances[at];
                if ((instance.flags & kInstanceVisible) == 0) continue;
                const f32  scale = max_axis_scale(instance.world);
                const Vec3 centre = transform_point(instance.world, system.centre);
                const f32  radius = system.radius * scale;
                for (std::size_t v = 0; v < views.size(); ++v) {
                    if (views[v].view_proj != nullptr && !frusta[v].sees(centre, radius)) continue;
                    const f32 d = std::fmax(0.f, vec3_length(vec3_sub(views[v].eye, centre)) - radius);
                    nearest = sampled ? std::fmin(nearest, d) : d;
                    largest_scale = std::fmax(largest_scale, scale);
                    sampled = true;
                }
            }
        }
        for (const StreamingTexture& texture : system.textures) {
            const u32 t = texture.texture;
            if (!plan.streams[t]) continue;
            const u32 current = t < resident.size() ? resident[t] : kEngineShippedMips;
            const u32 mips = sampled ? engine_required_mips(largest_scale * largest_scale * texture.scale, nearest,
                                                            current, plan.total_mips[t])
                                     : std::min(kEngineShippedMips, plan.total_mips[t]);
            wanted[t] = std::max(wanted[t], mips);
        }
    }
    for (std::size_t t = 0; t < out.size(); ++t) {
        if (wanted[t] != 0) out[t] = wanted[t];
    }
    return out;
}

u64 texel_bytes_for_mips(const TextureUpload& upload, u32 mips) noexcept {
    u64 bytes = 0;
    const u32 total = upload.total_mips;
    for (u32 level = total > mips ? total - mips : 0; level < total; ++level) {
        bytes += codecs::dxgi_image_bytes(upload.dxgi_format, std::max(1u, upload.full_width >> level),
                                          std::max(1u, upload.full_height >> level));
    }
    return bytes * upload.slices;
}

}  // namespace echo::render
