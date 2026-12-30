// The irradiance-volume bake on the DxrBaker (BAKE design 4.4, BK8b): probes on the shader's grid,
// cs_volume_tile over them through the GI pass's transport, then the lobe fit per volume.

#include "dxr_internal.hpp"

#include <algorithm>
#include <vector>

#include <echo/bakes/volume_bake.hpp>

#include "bake_volume_tile_cs.h"

namespace echo::render::bake {
namespace {

// Root parameter indices of VOLUME_RS (bake_volume.hlsl): GI_RS's, then b2 and t18.
enum VolumeRoot : UINT {
    kVolTile = 0, kVolTransport, kVolScene, kVolVertices, kVolIndices, kVolGeometries, kVolInstances, kVolProbes,
    kVolMaterials, kVolLights, kVolNodes, kVolEmitters, kVolDirectional, kVolTextureTable, kVolTextureTexels, kVolAccum,
    kVolEmissiveNodes, kVolEmissiveClusters, kVolEmissiveTris, kVolEmissiveLookup, kVolVertexColours, kVolPass,
    kVolVolumeLights, kVolLightRegions
};

constexpr u32 kVolumePass = 2;   // TileConstants.pass: decorrelates the probes' rotations from the other passes'

Diagnostic cancelled() { return {Severity::Blocking, "BAKE.CANCELLED", "The bake was cancelled.", {}, {}}; }

}  // namespace

Status DxrBaker::set_probes(u32 set, std::span<const gpu::Texel> probes, std::span<const VolumeLights> volumes) {
    Impl& s = *impl_;
    ID3D12Device5* d = s.device.get();
    if (probes.empty() || probes.size() > u64{kSetSize} * kSetSize) return Status({refusal("A probe chunk holds 1 to 1M probes.")});
    if (volumes.empty()) return Status({refusal("Probes need their volumes' lights.")});
    for (const gpu::Texel& p : probes)
        if (p.instance != bakes::kNoIndex && p.instance >= volumes.size()) return Status({refusal("A probe names no volume.")});
    const u64 probe_bytes = probes.size() * sizeof(gpu::Texel), volume_bytes = volumes.size() * sizeof(VolumeLights);
    Buffer probe_stage, volume_stage;
    HRESULT hr = make_buffer(d, D3D12_HEAP_TYPE_UPLOAD, probe_bytes, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ,
                             probe_stage);
    if (SUCCEEDED(hr)) hr = write_upload(probe_stage, probes.data(), probe_bytes);
    if (SUCCEEDED(hr))
        hr = make_buffer(d, D3D12_HEAP_TYPE_UPLOAD, volume_bytes, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ,
                         volume_stage);
    if (SUCCEEDED(hr)) hr = write_upload(volume_stage, volumes.data(), volume_bytes);
    if (SUCCEEDED(hr))
        hr = ensure_buffer(d, D3D12_HEAP_TYPE_DEFAULT, volume_bytes, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON,
                           s.volume.volume_lights);
    if (SUCCEEDED(hr)) hr = s.compute.begin(0);
    if (FAILED(hr)) return Status({failure("Uploading the volume probes", hr)});
    s.compute.list->CopyBufferRegion(s.texels.resource.get(), 0, probe_stage.resource.get(), 0, probe_bytes);
    s.compute.list->CopyBufferRegion(s.volume.volume_lights.resource.get(), 0, volume_stage.resource.get(), 0, volume_bytes);
    if (Status done = s.compute.finish_keeping(probe_stage, volume_stage); !done.ok()) return done;
    s.gbuffer_set = set;
    s.active_texels = static_cast<u32>(probes.size());
    return {};
}

u32 DxrBaker::volume_rays_per_sample() const noexcept { return gi_rays_per_sample() + 2; }

Result<TileRun> DxrBaker::run_volume_tiles(u32 set, u32 samples, u32 seed, const VolumePassConstants& constants,
                                           BakeProgress& progress, const std::atomic<bool>& cancel) {
    Impl& s = *impl_;
    if (!s.gi.ready) return fail<TileRun>(refusal("run_volume_tiles() needs prepare_gi() on this scene."));
    if (!s.volume.volume_lights.resource) return fail<TileRun>(refusal("run_volume_tiles() needs set_probes()."));
    if (!s.volume.pso) {
        ID3D12Device5* d = s.device.get();
        HRESULT hr = d->CreateRootSignature(0, kBakeVolumeTileCs, sizeof kBakeVolumeTileCs, IID_PPV_ARGS(s.volume.rs.put()));
        D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = s.volume.rs.get();
        desc.CS = {kBakeVolumeTileCs, sizeof kBakeVolumeTileCs};
        if (SUCCEEDED(hr)) hr = dx::create_pipeline(d, "bake-volume", &desc, IID_PPV_ARGS(s.volume.pso.put()));
        if (FAILED(hr)) return fail<TileRun>(failure("Creating the volume pipeline", hr));
    }
    return s.run_tiles("volume", set, samples, progress, cancel, [&s, seed, constants](ID3D12GraphicsCommandList4* list, gpu::TileConstants& c) {
        const GiScene& gi = s.gi;
        c.bounces = gi.bounces;
        c.pass = kVolumePass;
        c.flags = seed;
        const TransportConstants transport = transport_constants(gi, true);
        const auto srv = [&](const Buffer& b, bool bound) { return bound ? b.gpu() : s.dummy_srv.gpu(); };
        list->SetPipelineState(s.volume.pso.get());
        list->SetComputeRootSignature(s.volume.rs.get());
        list->SetComputeRoot32BitConstants(kVolTile, 8, &c, 0);
        list->SetComputeRoot32BitConstants(kVolTransport, kTransportConstantWords, &transport, 0);
        list->SetComputeRootShaderResourceView(kVolScene, s.tlas.gpu());
        list->SetComputeRootShaderResourceView(kVolVertices, s.vertices.gpu());
        list->SetComputeRootShaderResourceView(kVolIndices, s.indices.gpu());
        list->SetComputeRootShaderResourceView(kVolGeometries, s.geometries.gpu());
        list->SetComputeRootShaderResourceView(kVolInstances, s.instances.gpu());
        list->SetComputeRootShaderResourceView(kVolProbes, s.texels.gpu());
        // A level with nothing static uploads no materials or vertex colours; its placeholder row is never hit.
        list->SetComputeRootShaderResourceView(kVolMaterials, srv(gi.materials, gi.materials.resource.get() != nullptr));
        list->SetComputeRootShaderResourceView(kVolLights, srv(gi.lights, gi.lights_bound));
        list->SetComputeRootShaderResourceView(kVolNodes, srv(gi.nodes, gi.nodes_bound));
        list->SetComputeRootShaderResourceView(kVolEmitters, srv(gi.emitters, gi.emitters_bound));
        list->SetComputeRootShaderResourceView(kVolDirectional, srv(gi.directional, gi.directional_bound));
        list->SetComputeRootShaderResourceView(kVolTextureTable, srv(gi.texture_table, gi.textures_bound));
        list->SetComputeRootShaderResourceView(kVolTextureTexels, srv(gi.texture_texels, gi.textures_bound));
        list->SetComputeRootUnorderedAccessView(kVolAccum, s.accum.gpu());
        const bool emissive = gi.emissive_node_count > 0;
        list->SetComputeRootShaderResourceView(kVolEmissiveNodes, srv(gi.emissive_nodes, emissive));
        list->SetComputeRootShaderResourceView(kVolEmissiveClusters, srv(gi.emissive_clusters, emissive));
        list->SetComputeRootShaderResourceView(kVolEmissiveTris, srv(gi.emissive_tris, emissive));
        list->SetComputeRootShaderResourceView(kVolEmissiveLookup, srv(gi.emissive_lookup, emissive));
        list->SetComputeRootShaderResourceView(kVolVertexColours, srv(gi.vertex_colours, gi.vertex_colours.resource.get() != nullptr));
        list->SetComputeRoot32BitConstants(kVolPass, 2, &constants, 0);
        list->SetComputeRootShaderResourceView(kVolVolumeLights, s.volume.volume_lights.gpu());
        list->SetComputeRootShaderResourceView(kVolLightRegions, srv(gi.light_regions, gi.regions_bound));
    });
}

std::vector<VolumeLights> volume_lights(const bakes::BakeInputs& in, std::span<const gpu::Light> lights,
                                        const VisibilityConstants& vis) {
    // LightTree::lights is every non-Ignored scene light in row order.
    std::vector<u32> tree_index(in.lights.size(), bakes::kNoIndex);
    u32 next = 0;
    for (std::size_t i = 0; i < in.lights.size(); ++i)
        if (in.lights[i].rule.route != bakes::LightRoute::Ignored) tree_index[i] = next++;
    std::vector<VolumeLights> out(in.volumes.size());
    for (std::size_t v = 0; v < in.volumes.size(); ++v) {
        const bakes::VolumeSpec& spec = in.volumes[v];
        if (vis.dirocc_light != bakes::kNoIndex && vis.sun_mask != 0) {
            out[v].dir_light = vis.dirocc_light;
            out[v].sun_mask = vis.sun_mask;
        }
        if (!spec.shadow_bake || spec.primary_light_type != 2) continue;
        const u32 named = bakes::nth_directional(in.lights, spec.light_ref);
        if (named != bakes::kNoIndex && tree_index[named] < lights.size()) out[v].shadow_light = tree_index[named];
    }
    return out;
}

Result<bakes::RawVolumes> bake_volumes(DxrBaker& dxr, const bakes::BakeInputs& in, const bakes::LightTree& tree,
                                       BakeProgress& progress, const std::atomic<bool>& cancel, VolumeBakeTimes* times,
                                       u32 seed) {
    using R = Result<bakes::RawVolumes>;
    const auto t_start = Clock::now();
    VolumeBakeTimes local;
    VolumeBakeTimes& tm = times != nullptr ? *times : local;
    tm = {};
    bakes::RawVolumes out;
    out.key = in.keys.lighting;
    if (in.volumes.empty()) return out;

    auto t0 = Clock::now();
    Result<SceneStats> scene = dxr.prepare_scene(in, shell_instances(in));
    if (!scene.ok()) return R(diags(scene.diagnostics()));
    if (Status gi = dxr.prepare_gi(in, tree); !gi.ok()) return R(diags(gi.diagnostics()));
    Result<VisibilityConstants> visibility = visibility_constants(in, tree.lights);
    if (!visibility.ok()) return R(diags(visibility.diagnostics()));
    if (dxr.sample_batch() <= 1) {
        Result<RayRates> rates = dxr.measure(1u << 21);   // sizes k when no lightmap bake ran on this scene
        if (!rates.ok()) return R(diags(rates.diagnostics()));
    }
    const std::vector<VolumeLights> lights = volume_lights(in, tree.lights, visibility.value());
    const VolumePassConstants constants{visibility.value().cos_sun_radius, visibility.value().light_clearance};
    tm.prepare_ms = ms_since(t0);

    // Every probe of every volume, volume order then x fastest; the GPU sees them in chunks of one set.
    std::vector<gpu::Texel> probes;
    for (u32 v = 0; v < in.volumes.size(); ++v) {
        const bakes::VolumeSpec& spec = in.volumes[v];
        for (u32 z = 0; z < spec.nz; ++z)
            for (u32 y = 0; y < spec.ny; ++y)
                for (u32 x = 0; x < spec.nx; ++x) {
                    const Vec3 p = bakes::volume_probe_position(spec, x, y, z);
                    gpu::Texel t{};
                    t.pos[0] = p.x; t.pos[1] = p.y; t.pos[2] = p.z;
                    t.instance = v;
                    t.world_size = bakes::in_visibility_volumes(in.visibility_volumes, p) ? kAoRadius : in.assignment.outside_sky_range;
                    probes.push_back(t);
                }
    }
    tm.probes = static_cast<u32>(probes.size());
    const u32 samples = std::max(in.preset.volume_samples, 1u);
    std::vector<bakes::ProbeSums> sums(probes.size());
    const u64 chunk = u64{kSetSize} * kSetSize;
    for (u64 first = 0, index = 0; first < probes.size(); first += chunk, ++index) {
        const u64 count = std::min<u64>(chunk, probes.size() - first);
        const u32 set = 0x80000000u | static_cast<u32>(index);   // not a lightmap set
        if (Status up = dxr.set_probes(set, std::span(probes).subspan(first, count), lights); !up.ok())
            return R(diags(up.diagnostics()));
        t0 = Clock::now();
        Result<TileRun> run = dxr.run_volume_tiles(set, samples, seed, constants, progress, cancel);
        if (!run.ok()) return R(diags(run.diagnostics()));
        tm.tiles_ms += ms_since(t0);
        tm.tiles += run.value().tiles_done;
        for (double ms : run.value().tile_gpu_ms) tm.max_tile_ms = std::max(tm.max_tile_ms, ms);
        if (run.value().cancelled) return R(std::vector<Diagnostic>{cancelled()});
        t0 = Clock::now();
        Result<std::vector<gpu::Accum>> accum = dxr.read_accumulators(static_cast<u32>(count));
        if (!accum.ok()) return R(diags(accum.diagnostics()));
        for (u64 i = 0; i < count; ++i) {
            const gpu::Accum& a = accum.value()[i];
            bakes::ProbeSums& p = sums[first + i];
            std::copy(a.sh, a.sh + 27, p.sh);
            p.back = a.bent[0];
            p.dir_vis = a.dir_occ;
            p.light_vis = a.pun_occ;
        }
        tm.readback_ms += ms_since(t0);
    }
    tm.rays = u64{tm.probes} * samples * dxr.volume_rays_per_sample();

    // Dead fill and SH -> irradiance on the CPU; the lobe fit on the GPU (the 4-slice fitter on the
    // sphere set is fit_volume_probe).
    t0 = Clock::now();
    u64 first = 0;
    for (const bakes::VolumeSpec& spec : in.volumes) {
        const u64 n = bakes::volume_probe_count(spec);
        const bakes::VolumeFitInput fit_input = bakes::volume_fit_input(spec, std::span(sums).subspan(first, n), samples);
        const std::vector<Vec3> up(n, Vec3{0.f, 0.f, 1.f});
        Result<std::vector<u16>> fitted = dxr.fit_samples(fit_input.irradiance, up, false, true);
        if (!fitted.ok()) return R(diags(fitted.diagnostics()));
        out.volumes.push_back(bakes::pack_volume(spec, fit_input, fitted.value()));
        out.report.dead_probes_filled += fit_input.dead_filled;
        first += n;
    }
    tm.finish_ms = ms_since(t0);
    tm.total_ms = ms_since(t_start);
    out.report.rays = tm.rays;
    out.report.stages.push_back({"volumes: prepare", tm.prepare_ms});
    out.report.stages.push_back({"volumes: transport", tm.tiles_ms});
    out.report.stages.push_back({"volumes: readback", tm.readback_ms});
    out.report.stages.push_back({"volumes: fit", tm.finish_ms});
    return out;
}

}  // namespace echo::render::bake
