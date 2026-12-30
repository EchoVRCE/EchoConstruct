#include "dxr_internal.hpp"

#include <echo/bakes/bake_inputs.hpp>
#include <echo/bakes/rest_colour.hpp>
#include <echo/foundation/gpu_guard.hpp>

#include "../internal/bake_routes.hpp"

#include <dxgi1_4.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <map>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <limits>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <utility>

#include "bake_gbuffer_ps.h"
#include "bake_gbuffer_vs.h"
#include "bake_measure_primary_cs.h"
#include "bake_measure_secondary_cs.h"
#include "bake_occlusion_tile_cs.h"
#include "bake_pack_gbuffer_cs.h"
#include "bake_trace_rays_cs.h"
#include "bake_visibility_tile_cs.h"

namespace echo::render::bake {
namespace {

std::atomic<int> g_forced_tier{-1};

// Root parameter indices: GBUFFER_RS and PACK_RS in bake_gbuffer.hlsl.
enum GbufferRoot : UINT { kSetConstants = 0, kGbufferVertices, kGbufferInstances, kGbufferTris };
enum PackRoot : UINT { kPackConstants = 0, kPackTable, kPackTexels };
// VIS_RS in bake_visibility.hlsl.
enum VisibilityRoot : UINT { kVisTile = 0, kVisConstants, kVisScene, kVisTexels, kVisLights, kVisAccum, kVisPointSamples, kVisInstances,
                          kVisVertices, kVisIndices, kVisGeometries, kVisGeometryPasses };

struct ChartTri { u32 row, v0, v1, v2, uv0, uv1, uv2, coarse; };   // coarse: of an LOD tier behind the near one
struct SurfacePoint { f32 pos[3]; u32 hit; f32 nrm[3]; f32 pad; };
struct SetConstants { u32 size, set, pad0, pad1; };
static_assert(sizeof(ChartTri) == 32 && sizeof(SurfacePoint) == 32);
static_assert(sizeof(TraceRay) == 32 && sizeof(TraceHit) == 16);


std::string adapter_name(ID3D12Device* device) {
    Com<IDXGIFactory4> factory;
    Com<IDXGIAdapter1> adapter;
    DXGI_ADAPTER_DESC1 desc{};
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(factory.put())))
        || FAILED(factory->EnumAdapterByLuid(device->GetAdapterLuid(), IID_PPV_ARGS(adapter.put())))
        || FAILED(adapter->GetDesc1(&desc)))
        return "unknown";
    const int needed = WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, nullptr, 0, nullptr, nullptr);
    if (needed <= 1) return "unknown";
    std::string name(static_cast<std::size_t>(needed) - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, name.data(), needed, nullptr, nullptr);
    return name;
}

// (M^-1)^T of the 3x3 part: normals stay perpendicular under non-uniform scale and mirroring.
void normal_matrix(const bakes::Affine3x4& w, f32 out[12]) {
    const auto& m = w.m;
    const f32 c00 = m[1][1] * m[2][2] - m[1][2] * m[2][1], c01 = m[1][2] * m[2][0] - m[1][0] * m[2][2],
              c02 = m[1][0] * m[2][1] - m[1][1] * m[2][0];
    const f32 c10 = m[0][2] * m[2][1] - m[0][1] * m[2][2], c11 = m[0][0] * m[2][2] - m[0][2] * m[2][0],
              c12 = m[0][1] * m[2][0] - m[0][0] * m[2][1];
    const f32 c20 = m[0][1] * m[1][2] - m[0][2] * m[1][1], c21 = m[0][2] * m[1][0] - m[0][0] * m[1][2],
              c22 = m[0][0] * m[1][1] - m[0][1] * m[1][0];
    const f32 det = m[0][0] * c00 + m[0][1] * c01 + m[0][2] * c02;
    const f32 inv = det != 0.f ? 1.f / det : 0.f;
    const f32 cof[12] = {c00, c01, c02, 0.f, c10, c11, c12, 0.f, c20, c21, c22, 0.f};
    for (int i = 0; i < 12; ++i) out[i] = cof[i] * inv;
}


// Surface points per point-chart texel: equal-area strata of its meshes, which its samples cycle through.
constexpr u32 kPointSamples = 64;

// Twice the lightmap-UV area of a span's triangles, in u16 units: 0 for a chart that is a point or a line.
double span_uv_area2(const std::vector<u32>& pool, u32 first, const std::vector<u32>& indices) {
    double area2 = 0;
    for (std::size_t i = 0; i + 2 < indices.size(); i += 3) {
        const u32 a = pool[first + indices[i]], b = pool[first + indices[i + 1]], c = pool[first + indices[i + 2]];
        const double ax = a & 0xFFFF, ay = a >> 16;
        area2 += std::fabs(((b & 0xFFFF) - ax) * ((c >> 16) - ay) - ((b >> 16) - ay) * ((c & 0xFFFF) - ax));
    }
    return area2;
}

u32 texel_of(u32 uv) {   // bake_gbuffer.hlsl texel_uv, floored
    const auto axis = [](u32 v) { return std::min(kSetSize - 1, static_cast<u32>(v / 65535.0 * kSetSize)); };
    return axis(uv >> 16) * kSetSize + axis(uv & 0xFFFF);
}

// Whether one of the set's chart triangles holds the centre of texel `t`. The conservative G-buffer
// also keeps texels a triangle only touches, at a position clamped onto it; stock's bake does not
// (its gutter texels are dilated), so only centre texels are the charts' own light.
bool centre_charted(const std::vector<ChartTri>& tris, u32 t) {
    const double px = t % kSetSize + 0.5, py = t / kSetSize + 0.5;
    const auto at = [](u32 uv, double& x, double& y) {
        x = (uv & 0xFFFF) / 65535.0 * kSetSize;
        y = (uv >> 16) / 65535.0 * kSetSize;
    };
    for (const ChartTri& tri : tris) {
        double ax, ay, bx, by, cx, cy;
        at(tri.uv0, ax, ay), at(tri.uv1, bx, by), at(tri.uv2, cx, cy);
        if (std::max({ax, bx, cx}) < px || std::min({ax, bx, cx}) > px || std::max({ay, by, cy}) < py || std::min({ay, by, cy}) > py)
            continue;
        const double d0 = (bx - ax) * (py - ay) - (by - ay) * (px - ax), d1 = (cx - bx) * (py - by) - (cy - by) * (px - bx),
                     d2 = (ax - cx) * (py - cy) - (ay - cy) * (px - cx);
        if ((d0 >= 0 && d1 >= 0 && d2 >= 0) || (d0 <= 0 && d1 <= 0 && d2 <= 0)) return true;
    }
    return false;
}

struct WorldTri { Vec3 p[3]; Vec3 normal; f32 area{}; };
struct PointTexel { u32 row{}; std::vector<WorldTri> tris; };

Vec3 apply(const bakes::Affine3x4& w, Vec3 v, f32 translate) {
    return {w.m[0][0] * v.x + w.m[0][1] * v.y + w.m[0][2] * v.z + w.m[0][3] * translate,
            w.m[1][0] * v.x + w.m[1][1] * v.y + w.m[1][2] * v.z + w.m[1][3] * translate,
            w.m[2][0] * v.x + w.m[2][1] * v.y + w.m[2][2] * v.z + w.m[2][3] * translate};
}

// The triangle in world space, its face normal turned to agree with its vertex normals.
WorldTri world_tri(const bakes::BakeMesh& mesh, const bakes::Affine3x4& world, u32 a, u32 b, u32 c) {
    WorldTri t;
    const u32 v[3] = {a, b, c};
    Vec3 shading{};
    for (int k = 0; k < 3; ++k) {
        t.p[k] = apply(world, mesh.positions[v[k]], 1.f);
        if (v[k] < mesh.normals.size()) {
            const Vec3 n = apply(world, mesh.normals[v[k]], 0.f);
            shading = {shading.x + n.x, shading.y + n.y, shading.z + n.z};
        }
    }
    const Vec3 e1{t.p[1].x - t.p[0].x, t.p[1].y - t.p[0].y, t.p[1].z - t.p[0].z},
               e2{t.p[2].x - t.p[0].x, t.p[2].y - t.p[0].y, t.p[2].z - t.p[0].z};
    const Vec3 n{e1.y * e2.z - e1.z * e2.y, e1.z * e2.x - e1.x * e2.z, e1.x * e2.y - e1.y * e2.x};
    const f32 len = std::sqrt(n.x * n.x + n.y * n.y + n.z * n.z);
    t.area = 0.5f * len;
    if (!(len > 0.f)) return t;
    const f32 sign = n.x * shading.x + n.y * shading.y + n.z * shading.z < 0.f ? -1.f : 1.f;
    t.normal = {sign * n.x / len, sign * n.y / len, sign * n.z / len};
    return t;
}

// One texel standing for its meshes' whole surface: kPointSamples equal-area points over its triangles,
// appended to `samples`, and the texel that cycles through them.
std::optional<gpu::Texel> point_texel(const PointTexel& g, f32 texel_world, std::vector<gpu::PointSample>& samples) {
    std::vector<double> cdf;
    cdf.reserve(g.tris.size());
    double total = 0;
    Vec3 centroid{}, normal_sum{};
    const WorldTri* largest = nullptr;
    for (const WorldTri& t : g.tris) {
        total += t.area;
        cdf.push_back(total);
        for (const Vec3& p : t.p)
            centroid = {centroid.x + t.area * p.x / 3, centroid.y + t.area * p.y / 3, centroid.z + t.area * p.z / 3};
        normal_sum = {normal_sum.x + t.area * t.normal.x, normal_sum.y + t.area * t.normal.y, normal_sum.z + t.area * t.normal.z};
        if (largest == nullptr || t.area > largest->area) largest = &t;
    }
    if (!(total > 0)) return std::nullopt;
    const u32 first = static_cast<u32>(samples.size());
    for (u32 j = 0; j < kPointSamples; ++j) {
        const double at = (j + 0.5) / kPointSamples * total;
        const std::size_t k = std::min<std::size_t>(std::lower_bound(cdf.begin(), cdf.end(), at) - cdf.begin(), g.tris.size() - 1);
        const WorldTri& t = g.tris[k];
        // R2 within the triangle, square-root warped to uniform area
        const double u = std::fmod(0.5 + j * 0.7548776662466927, 1.0), v = std::fmod(0.5 + j * 0.5698402909980532, 1.0);
        const double r = std::sqrt(u);
        const double w0 = 1 - r, w1 = r * (1 - v), w2 = r * v;
        gpu::PointSample s{};
        s.pos[0] = f32(w0 * t.p[0].x + w1 * t.p[1].x + w2 * t.p[2].x);
        s.pos[1] = f32(w0 * t.p[0].y + w1 * t.p[1].y + w2 * t.p[2].y);
        s.pos[2] = f32(w0 * t.p[0].z + w1 * t.p[1].z + w2 * t.p[2].z);
        s.nrm[0] = t.normal.x, s.nrm[1] = t.normal.y, s.nrm[2] = t.normal.z;
        samples.push_back(s);
    }
    gpu::Texel x{};
    const f32 inv = f32(1 / total);
    x.pos[0] = centroid.x * inv, x.pos[1] = centroid.y * inv, x.pos[2] = centroid.z * inv;
    x.instance = g.row;
    const f32 spread = std::sqrt(normal_sum.x * normal_sum.x + normal_sum.y * normal_sum.y + normal_sum.z * normal_sum.z);
    const Vec3 axis = spread > 1e-3f * f32(total) ? Vec3{normal_sum.x / spread, normal_sum.y / spread, normal_sum.z / spread}
                                                   : largest->normal;
    x.nrm[0] = axis.x, x.nrm[1] = axis.y, x.nrm[2] = axis.z;
    x.world_size = -texel_world;
    x.tan[0] = std::bit_cast<f32>(first);
    x.tan[1] = std::bit_cast<f32>(kPointSamples);
    x.tan[3] = 1.f;
    return x;
}

}  // namespace

u32 sample_batch_for(double rays_per_second, u32 rays_per_sample, u32 max_samples) noexcept {
    if (!(rays_per_second > 0.0) || rays_per_sample == 0 || max_samples <= 1) return 1;
    const double fits = rays_per_second * kTileSeconds / (static_cast<double>(kTileTexels) * rays_per_sample);
    u32 k = 1;
    while (k * 2 <= max_samples && static_cast<double>(k) * 2.0 <= fits) k *= 2;
    return k;
}

std::string no_dxr_sentence(std::string_view adapter) {
    return "Baking lighting needs a graphics card with DirectX ray tracing (NVIDIA RTX 20-series or newer, AMD "
           "RX 6000 or newer). Your card: " + std::string(adapter) + ". You can keep editing, but Play and Export "
           "need baked lighting once you change the level's geometry or look.";
}

void force_raytracing_tier(int tier) noexcept { g_forced_tier.store(tier); }

int raytracing_tier(ID3D12Device* device) {
    if (const int forced = g_forced_tier.load(); forced >= 0) return forced;
    D3D12_FEATURE_DATA_D3D12_OPTIONS5 options5{};
    if (device != nullptr && SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &options5, sizeof options5)))
        return options5.RaytracingTier;
    return D3D12_RAYTRACING_TIER_NOT_SUPPORTED;
}


DxrBaker::DxrBaker(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
// A queue that stalled may still be running this bake's work: everything the bake owns stays alive until both
// queues finish or the device is removed (its fences then read UINT64_MAX).
DxrBaker::~DxrBaker() {
    if (!impl_) return;
    impl_->compute.drain();
    impl_->direct.drain();
    const auto running = [](const Queue& q) { return q.fence && q.fence->GetCompletedValue() < q.value; };
    const bool finished = !running(impl_->compute) && !running(impl_->direct);
    const auto progress = [](const Queue& q) -> gpusafe::GpuParking::Completed {
        if (!q.fence) return [] { return UINT64_MAX; };
        return gpusafe::fence_progress(q.fence.get());
    };
    gpusafe::GpuParking::Completed compute = progress(impl_->compute), direct = progress(impl_->direct);
    const u64 compute_value = impl_->compute.value, direct_value = impl_->direct.value;
    gpusafe::release_or_park(
        "a lighting bake's GPU queues", finished,
        [=] { return compute() >= compute_value && direct() >= direct_value ? UINT64{1} : UINT64{0}; }, 1,
        std::shared_ptr<Impl>(std::move(impl_)));
}

Result<std::unique_ptr<DxrBaker>> DxrBaker::create(ID3D12Device* device) {
    using R = std::unique_ptr<DxrBaker>;
    if (device == nullptr) return fail<R>(refusal("The GPU baker was given no device."));
    auto impl = std::make_unique<Impl>();
    Impl& s = *impl;
    s.adapter = adapter_name(device);
    const bool device5 = SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(s.device.put())));
    if (!device5 || raytracing_tier(device) < D3D12_RAYTRACING_TIER_1_1)
        return fail<R>(Diagnostic{Severity::Blocking, "BAKE.NO_DXR", no_dxr_sentence(s.adapter), "gpu-baker",
                                  std::nullopt});

    D3D12_FEATURE_DATA_D3D12_OPTIONS options{};
    if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof options)))
        s.conservative = options.ConservativeRasterizationTier != D3D12_CONSERVATIVE_RASTERIZATION_TIER_NOT_SUPPORTED;

    ID3D12Device5* d = s.device.get();
    HRESULT hr = s.compute.create(d, D3D12_COMMAND_LIST_TYPE_COMPUTE);
    if (SUCCEEDED(hr)) hr = s.direct.create(d, D3D12_COMMAND_LIST_TYPE_DIRECT);
    if (FAILED(hr)) return fail<R>(failure("Creating the baker's queues", hr));
    s.compute.queue->SetName(L"bake compute");
    s.direct.queue->SetName(L"bake direct");
    {
        Com<IDXGIFactory4> factory;
        Com<IDXGIAdapter3> adapter;
        DXGI_QUERY_VIDEO_MEMORY_INFO info{};
        // F9: a quarter of the OS's local budget, so the bake never pushes the desktop into paging.
        if (SUCCEEDED(CreateDXGIFactory2(0, IID_PPV_ARGS(factory.put())))
            && SUCCEEDED(factory->EnumAdapterByLuid(d->GetAdapterLuid(), IID_PPV_ARGS(adapter.put())))
            && SUCCEEDED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)))
            s.vram_cap = info.Budget / 4;
    }

    hr = d->CreateRootSignature(0, kBakeTraceRaysCs, sizeof kBakeTraceRaysCs, IID_PPV_ARGS(s.trace_rs.put()));
    if (SUCCEEDED(hr))
        hr = d->CreateRootSignature(0, kBakeGbufferPs, sizeof kBakeGbufferPs, IID_PPV_ARGS(s.gbuffer_rs.put()));
    if (SUCCEEDED(hr))
        hr = d->CreateRootSignature(0, kBakePackGbufferCs, sizeof kBakePackGbufferCs, IID_PPV_ARGS(s.pack_rs.put()));
    if (SUCCEEDED(hr))
        hr = d->CreateRootSignature(0, kBakeVisibilityTileCs, sizeof kBakeVisibilityTileCs,
                                    IID_PPV_ARGS(s.visibility_rs.put()));
    if (FAILED(hr)) return fail<R>(failure("Creating the baker's root signatures", hr));

    const auto compute_pso = [&](ID3D12RootSignature* rs, const void* code, std::size_t size,
                                 Com<ID3D12PipelineState>& out) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = rs;
        desc.CS = {code, size};
        return dx::create_pipeline(d, "bake-compute", &desc, IID_PPV_ARGS(out.put()));
    };
    hr = compute_pso(s.trace_rs.get(), kBakeTraceRaysCs, sizeof kBakeTraceRaysCs, s.trace_pso);
    if (SUCCEEDED(hr))
        hr = compute_pso(s.trace_rs.get(), kBakeMeasurePrimaryCs, sizeof kBakeMeasurePrimaryCs, s.primary_pso);
    if (SUCCEEDED(hr))
        hr = compute_pso(s.trace_rs.get(), kBakeMeasureSecondaryCs, sizeof kBakeMeasureSecondaryCs, s.secondary_pso);
    if (SUCCEEDED(hr))
        hr = compute_pso(s.trace_rs.get(), kBakeOcclusionTileCs, sizeof kBakeOcclusionTileCs, s.tile_pso);
    if (SUCCEEDED(hr))
        hr = compute_pso(s.visibility_rs.get(), kBakeVisibilityTileCs, sizeof kBakeVisibilityTileCs, s.visibility_pso);
    if (SUCCEEDED(hr))
        hr = compute_pso(s.pack_rs.get(), kBakePackGbufferCs, sizeof kBakePackGbufferCs, s.pack_pso);
    if (SUCCEEDED(hr)) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = s.gbuffer_rs.get();
        desc.VS = {kBakeGbufferVs, sizeof kBakeGbufferVs};
        desc.PS = {kBakeGbufferPs, sizeof kBakeGbufferPs};
        for (UINT i = 0; i < 3; ++i) {
            desc.BlendState.RenderTarget[i].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
            desc.RTVFormats[i] = DXGI_FORMAT_R32G32B32A32_FLOAT;
        }
        desc.SampleMask = UINT_MAX;
        desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;   // charts may be mirrored
        desc.RasterizerState.DepthClipEnable = TRUE;
        desc.RasterizerState.ConservativeRaster =
            s.conservative ? D3D12_CONSERVATIVE_RASTERIZATION_MODE_ON : D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF;
        desc.DepthStencilState.DepthEnable = TRUE;
        desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
        desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        desc.NumRenderTargets = 3;
        desc.DSVFormat = DXGI_FORMAT_D32_FLOAT;
        desc.SampleDesc.Count = 1;
        hr = dx::create_pipeline(d, "bake-gbuffer", &desc, IID_PPV_ARGS(s.gbuffer_pso.put()));
    }
    if (FAILED(hr)) return fail<R>(failure("Creating the baker's pipelines", hr));

    D3D12_QUERY_HEAP_DESC query{};
    query.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    query.Count = kTimestampSlots;
    UINT64 frequency = 0;
    hr = d->CreateQueryHeap(&query, IID_PPV_ARGS(s.timestamps.put()));
    if (SUCCEEDED(hr)) hr = s.compute.queue->GetTimestampFrequency(&frequency);
    if (SUCCEEDED(hr))
        hr = make_buffer(d, D3D12_HEAP_TYPE_READBACK, kTimestampSlots * sizeof(u64), D3D12_RESOURCE_FLAG_NONE,
                         D3D12_RESOURCE_STATE_COPY_DEST, s.timestamp_readback);
    s.ticks_per_ms = static_cast<double>(frequency) / 1000.0;
    if (SUCCEEDED(hr))
        hr = make_buffer(d, D3D12_HEAP_TYPE_DEFAULT, 4096, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON,
                         s.dummy_srv);
    if (SUCCEEDED(hr))
        hr = make_buffer(d, D3D12_HEAP_TYPE_DEFAULT, 4096, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                         D3D12_RESOURCE_STATE_COMMON, s.dummy_uav);
    if (FAILED(hr)) return fail<R>(failure("Creating the baker's timing and binding resources", hr));

    const auto target_desc = [](DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags) {
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = kSetSize;
        desc.Height = kSetSize;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = format;
        desc.SampleDesc.Count = 1;
        desc.Flags = flags;
        return desc;
    };
    D3D12_CLEAR_VALUE zero{};
    zero.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    for (Tracked& target : s.targets)
        if (SUCCEEDED(hr))
            hr = dx::create_committed(d, D3D12_HEAP_TYPE_DEFAULT,
                                      target_desc(DXGI_FORMAT_R32G32B32A32_FLOAT,
                                                  D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET),
                                      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, &zero, target);
    D3D12_CLEAR_VALUE far_depth{};
    far_depth.Format = DXGI_FORMAT_D32_FLOAT;
    far_depth.DepthStencil.Depth = 1.f;
    if (SUCCEEDED(hr))
        hr = dx::create_committed(d, D3D12_HEAP_TYPE_DEFAULT,
                                  target_desc(DXGI_FORMAT_D32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL),
                                  D3D12_RESOURCE_STATE_DEPTH_WRITE, &far_depth, s.depth);
    const auto heap = [&](D3D12_DESCRIPTOR_HEAP_TYPE type, D3D12_DESCRIPTOR_HEAP_FLAGS flags,
                          Com<ID3D12DescriptorHeap>& out) {
        D3D12_DESCRIPTOR_HEAP_DESC desc{};
        desc.Type = type;
        desc.NumDescriptors = 3;
        desc.Flags = flags;
        return d->CreateDescriptorHeap(&desc, IID_PPV_ARGS(out.put()));
    };
    if (SUCCEEDED(hr)) hr = heap(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, s.rtv_heap);
    if (SUCCEEDED(hr)) hr = heap(D3D12_DESCRIPTOR_HEAP_TYPE_DSV, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, s.dsv_heap);
    if (SUCCEEDED(hr))
        hr = heap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, s.srv_heap);
    if (SUCCEEDED(hr))
        hr = make_buffer(d, D3D12_HEAP_TYPE_DEFAULT, u64{kSetSize} * kSetSize * sizeof(gpu::Texel),
                         D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, s.texels);
    if (FAILED(hr)) return fail<R>(failure("Creating the texel G-buffer", hr));

    s.rtv_stride = d->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    const UINT srv_stride = d->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    for (UINT i = 0; i < 3; ++i) {
        D3D12_CPU_DESCRIPTOR_HANDLE rtv = s.rtv_heap->GetCPUDescriptorHandleForHeapStart();
        rtv.ptr += static_cast<SIZE_T>(i) * s.rtv_stride;
        d->CreateRenderTargetView(s.targets[i].get(), nullptr, rtv);
        D3D12_SHADER_RESOURCE_VIEW_DESC view{};
        view.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        view.Texture2D.MipLevels = 1;
        D3D12_CPU_DESCRIPTOR_HANDLE srv = s.srv_heap->GetCPUDescriptorHandleForHeapStart();
        srv.ptr += static_cast<SIZE_T>(i) * srv_stride;
        d->CreateShaderResourceView(s.targets[i].get(), &view, srv);
    }
    d->CreateDepthStencilView(s.depth.get(), nullptr, s.dsv_heap->GetCPUDescriptorHandleForHeapStart());

    return R(new DxrBaker(std::move(impl)));
}

namespace {

const std::array<Vec3, 2>& mesh_box(const bakes::BakeMesh& mesh, std::array<Vec3, 2>& box, u8& done) {
    if (done) return box;
    done = 1;
    constexpr f32 kInf = std::numeric_limits<f32>::infinity();
    box = {Vec3{kInf, kInf, kInf}, Vec3{-kInf, -kInf, -kInf}};
    for (const Vec3& p : mesh.positions) {
        box[0] = {std::min(box[0].x, p.x), std::min(box[0].y, p.y), std::min(box[0].z, p.z)};
        box[1] = {std::max(box[1].x, p.x), std::max(box[1].y, p.y), std::max(box[1].z, p.z)};
    }
    return box;
}

void grow_world_box(FixtureBox& box, const bakes::Affine3x4& world, const std::array<Vec3, 2>& local) {
    if (!(local[0].x <= local[1].x)) return;
    for (u32 corner = 0; corner < 8; ++corner) {
        const f32 p[3] = {(corner & 1) ? local[1].x : local[0].x, (corner & 2) ? local[1].y : local[0].y,
                          (corner & 4) ? local[1].z : local[0].z};
        for (u32 a = 0; a < 3; ++a) {
            const f32 w = world.m[a][0] * p[0] + world.m[a][1] * p[1] + world.m[a][2] * p[2] + world.m[a][3];
            box.lo[a] = std::min(box.lo[a], w);
            box.hi[a] = std::max(box.hi[a], w);
        }
    }
}

}  // namespace

std::vector<gpu::Light> with_fixtures(std::span<const gpu::Light> lights, std::span<const FixtureBox> boxes) {
    std::vector<gpu::Light> out(lights.begin(), lights.end());
    constexpr std::size_t kSlots = std::extent_v<decltype(gpu::Light::fixtures)>;
    std::vector<const FixtureBox*> holding;
    for (gpu::Light& l : out) {
        std::fill(std::begin(l.fixtures), std::end(l.fixtures), bakes::kNoIndex);
        const auto kind = static_cast<bakes::LightKind>(l.bits & 0xFFu);
        if (kind != bakes::LightKind::Point && kind != bakes::LightKind::Spot) continue;
        holding.clear();
        for (const FixtureBox& b : boxes) {
            const bool inside = l.pos[0] >= b.lo[0] && l.pos[0] <= b.hi[0] && l.pos[1] >= b.lo[1] && l.pos[1] <= b.hi[1]
                                && l.pos[2] >= b.lo[2] && l.pos[2] <= b.hi[2];
            if (inside) holding.push_back(&b);
        }
        const std::size_t kept = std::min(holding.size(), kSlots);
        std::partial_sort(holding.begin(), holding.begin() + kept, holding.end(),
                          [](const FixtureBox* x, const FixtureBox* y) { return x->volume < y->volume || (x->volume == y->volume && x->owner < y->owner); });
        for (std::size_t k = 0; k < kept; ++k) l.fixtures[k] = holding[k]->owner;
    }
    return out;
}

namespace {
// bake_bind_blankfuzz_no_placeholder plants ECHO_BAKE_MUTANT=no-placeholder: a level with nothing static is refused.
bool placeholder_mutant() {
    static const bool planted = [] {
        char*       value = nullptr;
        std::size_t length = 0;
        if (_dupenv_s(&value, &length, "ECHO_BAKE_MUTANT") != 0 || !value) return false;
        const bool on = std::string_view(value) == "no-placeholder";
        std::free(value);
        return on;
    }();
    return planted;
}
}  // namespace

Result<SceneStats> DxrBaker::prepare_scene(const bakes::BakeInputs& in, std::span<const u8> shell) {
    Impl& s = *impl_;
    ID3D12Device5* d = s.device.get();
    SceneStats stats;
    stats.meshes = static_cast<u32>(in.meshes.size());

    std::vector<gpu::Vertex> vertices;
    std::vector<u32> indices;
    std::vector<gpu::Geometry> geometries;
    std::vector<MeshLayout> meshes(in.meshes.size());
    for (std::size_t m = 0; m < in.meshes.size(); ++m) {
        const bakes::BakeMesh& mesh = in.meshes[m];
        const std::string which = "Mesh " + std::to_string(m);
        if (mesh.positions.size() != mesh.vertex_count)
            return fail<SceneStats>(refusal(which + " has " + std::to_string(mesh.positions.size())
                                            + " positions for " + std::to_string(mesh.vertex_count) + " vertices."));
        if (mesh.indices.size() % 3 != 0) return fail<SceneStats>(refusal(which + " is not a triangle list."));
        for (const u32 i : mesh.indices)
            if (i >= mesh.vertex_count) return fail<SceneStats>(refusal(which + " indexes past its vertices."));
        MeshLayout& layout = meshes[m];
        layout.vertex_base = static_cast<u32>(vertices.size());
        layout.index_base = static_cast<u32>(indices.size());
        layout.geometry_base = static_cast<u32>(geometries.size());
        for (u32 v = 0; v < mesh.vertex_count; ++v) {
            gpu::Vertex out{};
            const Vec3& p = mesh.positions[v];
            out.pos[0] = p.x; out.pos[1] = p.y; out.pos[2] = p.z;
            if (v < mesh.normals.size()) {
                out.nrm[0] = mesh.normals[v].x; out.nrm[1] = mesh.normals[v].y; out.nrm[2] = mesh.normals[v].z;
            }
            if (v < mesh.tangents.size()) {
                const Vec4& t = mesh.tangents[v];
                out.tan[0] = t.x; out.tan[1] = t.y; out.tan[2] = t.z; out.tan[3] = t.w;
            }
            if (v < mesh.uv0.size()) { out.uv0[0] = mesh.uv0[v].x; out.uv0[1] = mesh.uv0[v].y; }
            vertices.push_back(out);
        }
        indices.insert(indices.end(), mesh.indices.begin(), mesh.indices.end());
        for (const bakes::MaterialRange& range : mesh.ranges) {
            if (u64{range.first_index} + range.index_count > mesh.indices.size() || range.index_count % 3 != 0)
                return fail<SceneStats>(refusal(which + " has a material range outside its triangles."));
            if (range.index_count == 0) continue;
            geometries.push_back({layout.index_base + range.first_index, range.index_count, layout.vertex_base,
                                  range.material});
            layout.triangles += range.index_count / 3;
        }
        layout.geometry_count = static_cast<u32>(geometries.size()) - layout.geometry_base;
    }

    std::vector<TlasRow> rows;
    std::vector<gpu::Instance> instances;
    std::vector<FixtureBox> fixture_boxes;
    std::vector<std::array<Vec3, 2>> mesh_bounds(in.meshes.size());
    std::vector<u8> mesh_bounded(in.meshes.size());
    const std::vector<f32> emission_gain = bakes::lod_emission_gains(in);
    for (u32 i = 0; i < in.instances.size(); ++i) {
        const bakes::BakeInstance& inst = in.instances[i];
        if (u64{inst.first_ref} + inst.ref_count > in.refs.size())
            return fail<SceneStats>(refusal("Instance " + std::to_string(i) + " refers past the mesh refs."));
        const u32 owner = static_cast<u32>(rows.size());
        const std::array<f32, 3> tint = bakes::instance_colour_term(inst.colour);
        constexpr f32 kInf = std::numeric_limits<f32>::infinity();
        FixtureBox box{{kInf, kInf, kInf}, {-kInf, -kInf, -kInf}, 0.f, owner};
        for (u32 r = 0; r < inst.ref_count; ++r) {
            const bakes::MeshRef& ref = in.refs[inst.first_ref + r];
            const u32 mesh = ref.mesh;
            if (mesh >= meshes.size())
                return fail<SceneStats>(refusal("Instance " + std::to_string(i) + " refers to a missing mesh."));
            if (meshes[mesh].geometry_count == 0) continue;
            if (ref.occluder) grow_world_box(box, inst.world, mesh_box(in.meshes[mesh], mesh_bounds[mesh], mesh_bounded[mesh]));
            gpu::Instance row{};
            std::memcpy(row.world, inst.world.m, sizeof row.world);
            normal_matrix(inst.world, row.normal_world);
            row.geometry_base = meshes[mesh].geometry_base;
            row.geometry_count = meshes[mesh].geometry_count;
            row.flags = (ref.occluder ? inst.flags : inst.flags & ~u32{bakes::kOccluder}) | u32{inst.light_mask} << 16;
            row.owner = owner;
            std::memcpy(row.emissive_tint, tint.data(), sizeof row.emissive_tint);
            row.emission_gain = emission_gain[i];
            row.set = inst.stock_set < 0 ? bakes::kNoIndex : static_cast<u32>(inst.stock_set);
            rows.push_back({i, r, mesh});
            instances.push_back(row);
            stats.triangles += meshes[mesh].triangles;
        }
        const bool is_shell = i < shell.size() && shell[i] != 0;
        if ((inst.flags & bakes::kOccluder) != 0 && !is_shell && box.lo[0] <= box.hi[0]) {
            box.volume = (box.hi[0] - box.lo[0]) * (box.hi[1] - box.lo[1]) * (box.hi[2] - box.lo[2]);
            fixture_boxes.push_back(box);
        }
    }
    const u32 traced_rows = static_cast<u32>(rows.size());
    // Every pass traces a TLAS. A level with nothing static gets one row no ray can hit (InstanceMask 0, a
    // zero-area triangle), so its volumes and probes still bake from the lights and the sky.
    if (traced_rows == 0) {
        if (placeholder_mutant()) return fail<SceneStats>(refusal("The level has no static geometry to trace."));
        MeshLayout layout{static_cast<u32>(vertices.size()), static_cast<u32>(indices.size()),
                          static_cast<u32>(geometries.size()), 1, 1};
        vertices.resize(vertices.size() + 3);
        indices.insert(indices.end(), {0u, 1u, 2u});
        geometries.push_back({layout.index_base, 3, layout.vertex_base, bakes::kNoIndex});
        gpu::Instance row{};
        row.geometry_base = layout.geometry_base;
        row.geometry_count = 1;
        row.set = bakes::kNoIndex;
        rows.push_back({bakes::kNoIndex, 0, static_cast<u32>(meshes.size())});
        meshes.push_back(layout);
        instances.push_back(row);
    }
    if (rows.size() >= (1u << 24)) return fail<SceneStats>(refusal("The level has more instances than a TLAS holds."));

    // Uploads: one list, then a wait, so the BLAS builds below time only themselves.
    auto t0 = Clock::now();
    std::vector<Buffer> staging;
    Queue& q = s.compute;
    HRESULT hr = q.begin(0);
    const auto upload = [&](const void* data, u64 bytes, Buffer& dst) {
        if (FAILED(hr)) return;
        hr = ensure_buffer(d, D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON,
                           dst);
        Buffer stage;
        if (SUCCEEDED(hr))
            hr = make_buffer(d, D3D12_HEAP_TYPE_UPLOAD, bytes, D3D12_RESOURCE_FLAG_NONE,
                             D3D12_RESOURCE_STATE_GENERIC_READ, stage);
        if (SUCCEEDED(hr)) hr = write_upload(stage, data, bytes);
        if (SUCCEEDED(hr)) q.list->CopyBufferRegion(dst.resource.get(), 0, stage.resource.get(), 0, bytes);
        staging.push_back(std::move(stage));
    };
    upload(vertices.data(), vertices.size() * sizeof(gpu::Vertex), s.vertices);
    upload(indices.data(), indices.size() * sizeof(u32), s.indices);
    upload(geometries.data(), geometries.size() * sizeof(gpu::Geometry), s.geometries);
    // bake_visibility.hlsl geometry_bits: 1 passes light, 2 two-sided
    std::vector<u32> geometry_bits(geometries.size());
    for (std::size_t g = 0; g < geometries.size(); ++g) {
        if (geometries[g].material >= in.materials.size()) continue;
        const bakes::BakeMaterial& m = in.materials[geometries[g].material];
        geometry_bits[g] = (bakes::passes_light(m) ? 1u : 0u) | (m.two_sided ? 2u : 0u);
    }
    upload(geometry_bits.data(), geometry_bits.size() * sizeof(u32), s.geometry_passes);
    upload(instances.data(), instances.size() * sizeof(gpu::Instance), s.instances);
    if (FAILED(hr)) return fail<SceneStats>(failure("Uploading the bake geometry", hr));
    if (Status done = q.finish_keeping(staging); !done.ok()) return Result<SceneStats>(diags(done.diagnostics()));
    staging.clear();
    stats.upload_ms = ms_since(t0);

    // BLAS: every mesh whose key is not cached with the same shape.
    t0 = Clock::now();
    struct Pending {
        u64 key;
        u32 mesh;
        std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> descs;
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info;
    };
    std::vector<Pending> pending;
    std::unordered_map<u64, u32> queued;
    u64 max_scratch = 0, all_scratch = 0, all_results = 0;
    const auto queue = [&](Pending p) {
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs{};
        inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
        inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
        inputs.NumDescs = static_cast<UINT>(p.descs.size());
        inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
        inputs.pGeometryDescs = p.descs.data();
        d->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &p.info);
        max_scratch = std::max<u64>(max_scratch, p.info.ScratchDataSizeInBytes);
        all_scratch += align_up(p.info.ScratchDataSizeInBytes, 256);
        all_results += align_up(p.info.ResultDataMaxSizeInBytes, kBlasAlignment);
        pending.push_back(std::move(p));
    };
    for (u32 m = 0; m < in.meshes.size(); ++m) {
        const bakes::BakeMesh& mesh = in.meshes[m];
        const MeshLayout& layout = meshes[m];
        if (layout.geometry_count == 0 || queued.count(mesh.key) != 0) continue;
        const auto cached = s.blas.find(mesh.key);
        if (cached != s.blas.end() && cached->second.vertex_count == mesh.vertex_count
            && cached->second.index_count == mesh.indices.size()
            && cached->second.geometry_count == layout.geometry_count) {
            ++stats.blas_reused;
            queued.emplace(mesh.key, bakes::kNoIndex);
            continue;
        }
        Pending p{mesh.key, m, {}, {}};
        for (u32 g = 0; g < layout.geometry_count; ++g) {
            const gpu::Geometry& geometry = geometries[layout.geometry_base + g];
            // Alpha-tested ranges run the GI pass's alpha test; ranges light passes through never block a GI ray.
            bool any_hit = false;
            if (geometry.material < in.materials.size()) {
                const bakes::BakeMaterial& material = in.materials[geometry.material];
                any_hit = bakes::alpha_class(material.blend_mode, material.material_type) == bakes::AlphaMode::AlphaTest
                          || bakes::passes_light(material);
            }
            D3D12_RAYTRACING_GEOMETRY_DESC desc{};
            desc.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
            desc.Flags = any_hit ? D3D12_RAYTRACING_GEOMETRY_FLAG_NONE : D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
            desc.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
            desc.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
            desc.Triangles.IndexCount = geometry.index_count;
            desc.Triangles.VertexCount = mesh.vertex_count;
            desc.Triangles.IndexBuffer = s.indices.gpu() + u64{geometry.first_index} * sizeof(u32);
            desc.Triangles.VertexBuffer.StartAddress = s.vertices.gpu() + u64{layout.vertex_base} * sizeof(gpu::Vertex);
            desc.Triangles.VertexBuffer.StrideInBytes = sizeof(gpu::Vertex);
            p.descs.push_back(desc);
        }
        queued.emplace(mesh.key, static_cast<u32>(pending.size()));
        queue(std::move(p));
    }
    if (traced_rows == 0 && s.placeholder_blas == 0) {
        const MeshLayout& layout = meshes[rows.front().mesh];
        D3D12_RAYTRACING_GEOMETRY_DESC desc{};
        desc.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
        desc.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
        desc.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
        desc.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
        desc.Triangles.IndexCount = 3;
        desc.Triangles.VertexCount = 3;
        desc.Triangles.IndexBuffer = s.indices.gpu() + u64{layout.index_base} * sizeof(u32);
        desc.Triangles.VertexBuffer.StartAddress = s.vertices.gpu() + u64{layout.vertex_base} * sizeof(gpu::Vertex);
        desc.Triangles.VertexBuffer.StrideInBytes = sizeof(gpu::Vertex);
        queue(Pending{0, rows.front().mesh, {desc}, {}});
    }
    stats.blas_built = static_cast<u32>(pending.size());

    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS tlas_inputs{};
    tlas_inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
    tlas_inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
    tlas_inputs.NumDescs = static_cast<UINT>(rows.size());
    tlas_inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO tlas_info{};
    d->GetRaytracingAccelerationStructurePrebuildInfo(&tlas_inputs, &tlas_info);
    max_scratch = std::max<u64>(max_scratch, tlas_info.ScratchDataSizeInBytes);

    const u64 scratch_bytes = std::max<u64>(align_up(max_scratch, 256), std::min(all_scratch, kScratchBatchBytes));
    hr = ensure_buffer(d, D3D12_HEAP_TYPE_DEFAULT, scratch_bytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                       D3D12_RESOURCE_STATE_COMMON, s.scratch);
    if (FAILED(hr)) return fail<SceneStats>(failure("Allocating acceleration-structure scratch", hr));

    if (!pending.empty()) {
        set_bake_pass("acceleration structures");
        u64 scratch_used = 0, list_triangles = 0;
        bool recording = false;
        for (Pending& p : pending) {
            const u64 need = align_up(p.info.ScratchDataSizeInBytes, 256);
            const u64 triangles = meshes[p.mesh].triangles;
            // Separate lists keep each submission short; a list boundary also orders the scratch reuse.
            if (recording && list_triangles + triangles > kBlasTrianglesPerList) {
                if (Status done = q.finish(); !done.ok()) return Result<SceneStats>(diags(done.diagnostics()));
                recording = false;
            }
            if (!recording) {
                if (FAILED(hr = q.begin(0))) return fail<SceneStats>(failure("Recording the BLAS builds", hr));
                recording = true;
                scratch_used = 0;
                list_triangles = 0;
            }
            list_triangles += triangles;
            if (scratch_used + need > s.scratch.bytes) {
                uav_barrier(q.list.get());
                scratch_used = 0;
            }
            Result<D3D12_GPU_VIRTUAL_ADDRESS> address = s.allocate_blas(p.info.ResultDataMaxSizeInBytes, all_results);
            if (!address.ok()) return Result<SceneStats>(diags(address.diagnostics()));
            D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build{};
            build.DestAccelerationStructureData = address.value();
            build.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
            build.Inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
            build.Inputs.NumDescs = static_cast<UINT>(p.descs.size());
            build.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
            build.Inputs.pGeometryDescs = p.descs.data();
            build.ScratchAccelerationStructureData = s.scratch.gpu() + scratch_used;
            q.list->BuildRaytracingAccelerationStructure(&build, 0, nullptr);
            scratch_used += need;
            all_results -= align_up(p.info.ResultDataMaxSizeInBytes, kBlasAlignment);
            if (p.mesh >= in.meshes.size()) {
                s.placeholder_blas = address.value();
            } else {
                const bakes::BakeMesh& mesh = in.meshes[p.mesh];
                s.blas[p.key] = {address.value(), mesh.vertex_count, static_cast<u32>(mesh.indices.size()),
                                 meshes[p.mesh].geometry_count};
            }
        }
        if (Status done = q.finish(); !done.ok()) return Result<SceneStats>(diags(done.diagnostics()));
    }
    stats.blas_ms = ms_since(t0);

    t0 = Clock::now();
    std::vector<D3D12_RAYTRACING_INSTANCE_DESC> descs(rows.size());
    for (std::size_t r = 0; r < rows.size(); ++r) {
        D3D12_RAYTRACING_INSTANCE_DESC& desc = descs[r];
        if (rows[r].instance == bakes::kNoIndex) {   // the placeholder: InstanceMask 0
            desc.Transform[0][0] = desc.Transform[1][1] = desc.Transform[2][2] = 1.f;
            desc.InstanceID = static_cast<UINT>(r);
            desc.AccelerationStructure = s.placeholder_blas;
            continue;
        }
        const bakes::BakeInstance& inst = in.instances[rows[r].instance];
        std::memcpy(desc.Transform, inst.world.m, sizeof desc.Transform);
        desc.InstanceID = static_cast<UINT>(r);
        const bool is_shell = rows[r].instance < shell.size() && shell[rows[r].instance] != 0;
        const bool occludes = (inst.flags & bakes::kOccluder) != 0 && in.refs[inst.first_ref + rows[r].ref].occluder;
        desc.InstanceMask = !occludes ? 0x00 : is_shell ? kShellMask : kSceneMask;
        desc.Flags = D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE;
        desc.AccelerationStructure = s.blas.at(in.meshes[rows[r].mesh].key).address;
    }
    hr = ensure_buffer(d, D3D12_HEAP_TYPE_UPLOAD, descs.size() * sizeof descs[0], D3D12_RESOURCE_FLAG_NONE,
                       D3D12_RESOURCE_STATE_GENERIC_READ, s.instance_descs);
    if (SUCCEEDED(hr)) hr = write_upload(s.instance_descs, descs.data(), descs.size() * sizeof descs[0]);
    if (SUCCEEDED(hr))
        hr = ensure_buffer(d, D3D12_HEAP_TYPE_DEFAULT, tlas_info.ResultDataMaxSizeInBytes,
                           D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                           D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, s.tlas);
    if (SUCCEEDED(hr)) hr = q.begin(0);
    if (FAILED(hr)) return fail<SceneStats>(failure("Building the TLAS", hr));
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build{};
    build.DestAccelerationStructureData = s.tlas.gpu();
    build.Inputs = tlas_inputs;
    build.Inputs.InstanceDescs = s.instance_descs.gpu();
    build.ScratchAccelerationStructureData = s.scratch.gpu();
    q.list->BuildRaytracingAccelerationStructure(&build, 0, nullptr);
    if (Status done = q.finish(); !done.ok()) return Result<SceneStats>(diags(done.diagnostics()));
    stats.tlas_ms = ms_since(t0);

    s.meshes = std::move(meshes);
    s.rows = std::move(rows);
    s.fixture_boxes = std::move(fixture_boxes);
    s.gbuffer_set = bakes::kNoIndex;
    s.gi.ready = false;
    stats.tlas_rows = traced_rows;
    if (Status fits = s.check_vram(); !fits.ok()) return Result<SceneStats>(diags(fits.diagnostics()));
    return stats;
}

std::span<const TlasRow> DxrBaker::tlas_rows() const noexcept {
    const std::vector<TlasRow>& rows = impl_->rows;
    if (!rows.empty() && rows.front().instance == bakes::kNoIndex) return {};
    return rows;
}

Result<std::vector<TraceHit>> DxrBaker::trace(std::span<const TraceRay> rays) {
    using R = std::vector<TraceHit>;
    Impl& s = *impl_;
    ID3D12Device5* d = s.device.get();
    if (s.rows.empty()) return fail<R>(refusal("trace() needs prepare_scene() first."));
    if (rays.empty()) return R{};
    if (rays.size() > kMaxDispatchThreads) return fail<R>(refusal("Too many rays for one trace() call."));
    const u64 ray_bytes = rays.size_bytes(), hit_bytes = rays.size() * sizeof(TraceHit);
    HRESULT hr = ensure_buffer(d, D3D12_HEAP_TYPE_UPLOAD, ray_bytes, D3D12_RESOURCE_FLAG_NONE,
                               D3D12_RESOURCE_STATE_GENERIC_READ, s.rays);
    if (SUCCEEDED(hr)) hr = write_upload(s.rays, rays.data(), ray_bytes);
    if (SUCCEEDED(hr))
        hr = ensure_buffer(d, D3D12_HEAP_TYPE_DEFAULT, hit_bytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                           D3D12_RESOURCE_STATE_COMMON, s.hits);
    if (SUCCEEDED(hr))
        hr = ensure_buffer(d, D3D12_HEAP_TYPE_READBACK, hit_bytes, D3D12_RESOURCE_FLAG_NONE,
                           D3D12_RESOURCE_STATE_COPY_DEST, s.hits_readback);
    if (FAILED(hr)) return fail<R>(failure("Preparing a trace", hr));
    TilePlanner planner(static_cast<u32>(rays.size()), 1);
    while (!planner.done()) {
        const TileShape slice = planner.next(budget_for(current_bake_mode()).target_ms);
        if (FAILED(hr = s.compute.begin(0))) return fail<R>(failure("Recording a trace", hr));
        ID3D12GraphicsCommandList4* list = s.compute.list.get();
        gpu::TileConstants constants{};
        constants.texel_count = slice.texel_count;
        list->SetPipelineState(s.trace_pso.get());
        s.bind_trace(list, constants, 0, s.rays.gpu() + u64{slice.texel_first} * sizeof(TraceRay),
                     s.hits.gpu() + u64{slice.texel_first} * sizeof(TraceHit), 0, 0, 0);
        list->Dispatch((slice.texel_count + 63) / 64, 1, 1);
        if (Status done = s.compute.finish(); !done.ok()) return Result<R>(diags(done.diagnostics()));
        planner.retired(slice, s.compute.slot_ms[0]);
    }
    if (FAILED(hr = s.compute.begin(0))) return fail<R>(failure("Reading trace results", hr));
    s.compute.list->CopyBufferRegion(s.hits_readback.resource.get(), 0, s.hits.resource.get(), 0, hit_bytes);
    if (Status done = s.compute.finish(); !done.ok()) return Result<R>(diags(done.diagnostics()));
    R out(rays.size());
    hr = read_back(s.hits_readback, out.data(), hit_bytes);
    if (FAILED(hr)) return fail<R>(failure("Reading trace results", hr));
    return out;
}

Result<std::vector<gpu::Texel>> DxrBaker::build_gbuffer(const bakes::BakeInputs& in, const bakes::ChartPlan& plan,
                                                        u32 set, bool readback) {
    using R = std::vector<gpu::Texel>;
    Impl& s = *impl_;
    set_bake_pass("gbuffer set " + std::to_string(set));
    ID3D12Device5* d = s.device.get();
    if (s.rows.empty()) return fail<R>(refusal("build_gbuffer() needs prepare_scene() first."));
    if (plan.instances.size() != in.instances.size())
        return fail<R>(refusal("The chart plan does not match the bake inputs' instances."));

    std::vector<ChartTri> tris;
    // Charts that are a point (stock ships them) or a line: no triangle covers a texel, so the
    // rasteriser lights nothing. Each texel such a chart reads stands for the triangles that read it.
    std::map<u32, PointTexel> point_groups;
    for (u32 row = 0; row < s.rows.size(); ++row) {
        const TlasRow& r = s.rows[row];
        if (r.instance == bakes::kNoIndex) continue;
        const bakes::InstanceChart& chart = plan.instances[r.instance];
        if (chart.set < 0 || static_cast<u32>(chart.set) != set || r.ref >= chart.span_count) continue;
        if (u64{chart.first_span} + r.ref >= plan.spans.size()) continue;
        const bakes::MeshSpan& span = plan.spans[chart.first_span + r.ref];
        const bakes::BakeMesh& mesh = in.meshes[r.mesh];
        // The engine draws a row unlit when its span disagrees with the mesh; the bake leaves it out too.
        if (span.count != mesh.vertex_count || u64{span.first} + span.count > plan.pool.size()) continue;
        if (span_uv_area2(plan.pool, span.first, mesh.indices) == 0.0) {
            const bakes::Affine3x4& world = in.instances[r.instance].world;
            for (const bakes::MaterialRange& range : mesh.ranges) {
                for (u32 i = range.first_index; i + 2 < range.first_index + range.index_count; i += 3) {
                    const u32 a = mesh.indices[i], b = mesh.indices[i + 1], c = mesh.indices[i + 2];
                    const WorldTri t = world_tri(mesh, world, a, b, c);
                    if (!(t.area > 0.f)) continue;
                    u32 texels[3] = {texel_of(plan.pool[span.first + a]), texel_of(plan.pool[span.first + b]),
                                     texel_of(plan.pool[span.first + c])};
                    std::sort(texels, texels + 3);
                    for (int k = 0; k < 3; ++k) {
                        if (k > 0 && texels[k] == texels[k - 1]) continue;
                        PointTexel& g = point_groups[texels[k]];
                        if (g.tris.empty()) g.row = row;
                        g.tris.push_back(t);
                    }
                }
            }
            continue;
        }
        const MeshLayout& layout = s.meshes[r.mesh];
        const u32 coarse = in.refs[in.instances[r.instance].first_ref + r.ref].occluder ? 0u : 1u;
        for (const bakes::MaterialRange& range : mesh.ranges) {
            for (u32 i = range.first_index; i + 2 < range.first_index + range.index_count; i += 3) {
                const u32 a = mesh.indices[i], b = mesh.indices[i + 1], c = mesh.indices[i + 2];
                tris.push_back({row, layout.vertex_base + a, layout.vertex_base + b, layout.vertex_base + c,
                                plan.pool[span.first + a], plan.pool[span.first + b], plan.pool[span.first + c], coarse});
            }
        }
    }

    std::vector<gpu::PointSample> point_samples;
    std::vector<std::pair<u32, gpu::Texel>> point_texels;
    const f32 texel_world = in.stock.texels_per_metre > 0.f ? 1.f / in.stock.texels_per_metre : 0.05f;
    for (const auto& [texel, group] : point_groups)
        if (std::optional<gpu::Texel> x = point_texel(group, texel_world, point_samples)) point_texels.emplace_back(texel, *x);

    const u64 texel_bytes = u64{kSetSize} * kSetSize * sizeof(gpu::Texel);
    HRESULT hr = S_OK;
    s.point_samples_bound = !point_texels.empty();
    if (s.point_samples_bound) {
        std::vector<gpu::Texel> rows;
        for (const auto& entry : point_texels) rows.push_back(entry.second);
        hr = ensure_buffer(d, D3D12_HEAP_TYPE_UPLOAD, point_samples.size() * sizeof(gpu::PointSample), D3D12_RESOURCE_FLAG_NONE,
                           D3D12_RESOURCE_STATE_GENERIC_READ, s.point_samples);
        if (SUCCEEDED(hr)) hr = write_upload(s.point_samples, point_samples.data(), point_samples.size() * sizeof(gpu::PointSample));
        if (SUCCEEDED(hr))
            hr = ensure_buffer(d, D3D12_HEAP_TYPE_UPLOAD, rows.size() * sizeof(gpu::Texel), D3D12_RESOURCE_FLAG_NONE,
                               D3D12_RESOURCE_STATE_GENERIC_READ, s.point_texels);
        if (SUCCEEDED(hr)) hr = write_upload(s.point_texels, rows.data(), rows.size() * sizeof(gpu::Texel));
        if (SUCCEEDED(hr))
            hr = ensure_buffer(d, D3D12_HEAP_TYPE_READBACK, point_texels.size() * 9 * sizeof(gpu::Texel), D3D12_RESOURCE_FLAG_NONE,
                               D3D12_RESOURCE_STATE_COPY_DEST, s.point_neighbourhoods);
    }
    s.point_fills.clear();
    if (!tris.empty()) {
        hr = ensure_buffer(d, D3D12_HEAP_TYPE_UPLOAD, tris.size() * sizeof(ChartTri), D3D12_RESOURCE_FLAG_NONE,
                           D3D12_RESOURCE_STATE_GENERIC_READ, s.tris);
        if (SUCCEEDED(hr)) hr = write_upload(s.tris, tris.data(), tris.size() * sizeof(ChartTri));
    }
    if (SUCCEEDED(hr) && readback)
        hr = ensure_buffer(d, D3D12_HEAP_TYPE_READBACK, texel_bytes, D3D12_RESOURCE_FLAG_NONE,
                           D3D12_RESOURCE_STATE_COPY_DEST, s.texel_readback);
    if (SUCCEEDED(hr)) hr = s.direct.begin(0);
    if (FAILED(hr)) return fail<R>(failure("Preparing the texel G-buffer", hr));

    ID3D12GraphicsCommandList4* list = s.direct.list.get();
    const SetConstants constants{kSetSize, set, 0, 0};
    D3D12_CPU_DESCRIPTOR_HANDLE rtvs[3];
    for (UINT i = 0; i < 3; ++i) {
        s.targets[i].barrier(list, D3D12_RESOURCE_STATE_RENDER_TARGET);
        rtvs[i] = s.rtv_heap->GetCPUDescriptorHandleForHeapStart();
        rtvs[i].ptr += static_cast<SIZE_T>(i) * s.rtv_stride;
        const f32 zero[4] = {0.f, 0.f, 0.f, 0.f};
        list->ClearRenderTargetView(rtvs[i], zero, 0, nullptr);
    }
    const D3D12_CPU_DESCRIPTOR_HANDLE dsv = s.dsv_heap->GetCPUDescriptorHandleForHeapStart();
    list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.f, 0, 0, nullptr);
    if (!tris.empty()) {
        list->OMSetRenderTargets(3, rtvs, FALSE, &dsv);
        const D3D12_VIEWPORT viewport{0.f, 0.f, static_cast<f32>(kSetSize), static_cast<f32>(kSetSize), 0.f, 1.f};
        const D3D12_RECT scissor{0, 0, static_cast<LONG>(kSetSize), static_cast<LONG>(kSetSize)};
        list->RSSetViewports(1, &viewport);
        list->RSSetScissorRects(1, &scissor);
        list->SetGraphicsRootSignature(s.gbuffer_rs.get());
        list->SetPipelineState(s.gbuffer_pso.get());
        list->SetGraphicsRoot32BitConstants(kSetConstants, 4, &constants, 0);
        list->SetGraphicsRootShaderResourceView(kGbufferVertices, s.vertices.gpu());
        list->SetGraphicsRootShaderResourceView(kGbufferInstances, s.instances.gpu());
        list->SetGraphicsRootShaderResourceView(kGbufferTris, s.tris.gpu());
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        list->DrawInstanced(static_cast<UINT>(tris.size() * 3), 1, 0, 0);
    }
    for (Tracked& target : s.targets) target.barrier(list, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

    ID3D12DescriptorHeap* heaps[] = {s.srv_heap.get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(s.pack_rs.get());
    list->SetPipelineState(s.pack_pso.get());
    list->SetComputeRoot32BitConstants(kPackConstants, 4, &constants, 0);
    list->SetComputeRootDescriptorTable(kPackTable, s.srv_heap->GetGPUDescriptorHandleForHeapStart());
    list->SetComputeRootUnorderedAccessView(kPackTexels, s.texels.gpu());
    list->Dispatch(kSetSize / 8, kSetSize / 8, 1);
    D3D12_RESOURCE_STATES texels_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    if (!point_texels.empty()) {
        // Stock's point meshes all read texel (0, 0) of their set, and what they show is whatever its bake
        // left there: a chart's texel, or its gutter dilation of the chart at (1, 1). So a point texel a
        // chart covers is left to that chart, one charts border is filled from them (Impl::point_fills),
        // and only one alone (a re-charted point island) is baked from its meshes' own surface.
        std::vector<u32> probed;   // the 3x3 around each point texel, kNoIndex off the set
        probed.reserve(point_texels.size() * 9);
        for (const auto& entry : point_texels) {
            const i32 x = static_cast<i32>(entry.first % kSetSize), y = static_cast<i32>(entry.first / kSetSize);
            for (i32 dy = -1; dy <= 1; ++dy) {
                for (i32 dx = -1; dx <= 1; ++dx) {
                    const i32 nx = x + dx, ny = y + dy, size = static_cast<i32>(kSetSize);
                    probed.push_back(nx >= 0 && ny >= 0 && nx < size && ny < size ? static_cast<u32>(ny * size + nx) : bakes::kNoIndex);
                }
            }
        }
        buffer_barrier(list, s.texels, texels_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
        for (std::size_t k = 0; k < probed.size(); ++k) {
            if (probed[k] == bakes::kNoIndex) continue;
            list->CopyBufferRegion(s.point_neighbourhoods.resource.get(), k * sizeof(gpu::Texel), s.texels.resource.get(),
                                   u64{probed[k]} * sizeof(gpu::Texel), sizeof(gpu::Texel));
        }
        if (Status done = s.direct.finish(); !done.ok()) return Result<R>(diags(done.diagnostics()));
        std::vector<gpu::Texel> around(probed.size());
        if (FAILED(hr = read_back(s.point_neighbourhoods, around.data(), around.size() * sizeof(gpu::Texel))))
            return fail<R>(failure("Reading the point texels' neighbourhoods", hr));
        std::vector<std::size_t> baked;
        for (std::size_t p = 0; p < point_texels.size(); ++p) {
            const auto covered = [&](std::size_t k) {
                return probed[9 * p + k] != bakes::kNoIndex && around[9 * p + k].instance != bakes::kNoIndex;
            };
            if (covered(4)) continue;
            PointFill fill{point_texels[p].first, {}};
            for (std::size_t k = 0; k < 9; ++k)
                if (k != 4 && covered(k)) fill.from.push_back(probed[9 * p + k]);
            if (fill.from.empty()) {
                baked.push_back(p);
                continue;
            }
            std::vector<u32> centred;
            for (const u32 t : fill.from)
                if (centre_charted(tris, t)) centred.push_back(t);
            if (!centred.empty()) fill.from = std::move(centred);
            s.point_fills.push_back(std::move(fill));
        }

        // command lists end with buffers decayed to COMMON
        if (FAILED(hr = s.direct.begin(0))) return fail<R>(failure("Writing the point texels", hr));
        list = s.direct.list.get();
        texels_state = D3D12_RESOURCE_STATE_COMMON;
        if (!baked.empty()) {
            buffer_barrier(list, s.texels, texels_state, D3D12_RESOURCE_STATE_COPY_DEST);
            texels_state = D3D12_RESOURCE_STATE_COPY_DEST;
        }
        for (const std::size_t p : baked)
            list->CopyBufferRegion(s.texels.resource.get(), u64{point_texels[p].first} * sizeof(gpu::Texel),
                                   s.point_texels.resource.get(), p * sizeof(gpu::Texel), sizeof(gpu::Texel));
    }
    if (readback) {
        buffer_barrier(list, s.texels, texels_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->CopyBufferRegion(s.texel_readback.resource.get(), 0, s.texels.resource.get(), 0, texel_bytes);
    }
    if (Status done = s.direct.finish(); !done.ok()) return Result<R>(diags(done.diagnostics()));
    s.gbuffer_set = set;
    s.active_texels = kSetSize * kSetSize;

    R out;
    if (readback) {
        out.resize(u64{kSetSize} * kSetSize);
        hr = read_back(s.texel_readback, out.data(), texel_bytes);
        if (FAILED(hr)) return fail<R>(failure("Reading the texel G-buffer", hr));
    }
    return out;
}

Result<RayRates> DxrBaker::measure(u32 rays_per_kind) {
    Impl& s = *impl_;
    ID3D12Device5* d = s.device.get();
    if (s.rows.empty()) return fail<RayRates>(refusal("measure() needs prepare_scene() first."));
    rays_per_kind = std::clamp<u32>(rays_per_kind / 64 * 64, 64, kMaxDispatchThreads / 64 * 64);
    const u32 zeros[4] = {};
    HRESULT hr = ensure_buffer(d, D3D12_HEAP_TYPE_DEFAULT, u64{rays_per_kind} * sizeof(SurfacePoint),
                               D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, s.points);
    if (SUCCEEDED(hr))
        hr = ensure_buffer(d, D3D12_HEAP_TYPE_DEFAULT, sizeof zeros, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                           D3D12_RESOURCE_STATE_COMMON, s.counters);
    if (SUCCEEDED(hr))
        hr = ensure_buffer(d, D3D12_HEAP_TYPE_UPLOAD, sizeof zeros, D3D12_RESOURCE_FLAG_NONE,
                           D3D12_RESOURCE_STATE_GENERIC_READ, s.counters_zero);
    if (SUCCEEDED(hr)) hr = write_upload(s.counters_zero, zeros, sizeof zeros);
    if (SUCCEEDED(hr))
        hr = ensure_buffer(d, D3D12_HEAP_TYPE_READBACK, sizeof zeros, D3D12_RESOURCE_FLAG_NONE,
                           D3D12_RESOURCE_STATE_COPY_DEST, s.counters_readback);
    if (FAILED(hr)) return fail<RayRates>(failure("Preparing the rays/s probe", hr));

    set_bake_pass("measure");
    RayRates rates;
    Queue& q = s.compute;
    for (u32 pass = 0; pass < 2; ++pass) {   // the first pass warms caches and clocks; the second is reported
        if (FAILED(hr = q.begin(0))) return fail<RayRates>(failure("Recording the rays/s probe", hr));
        q.list->CopyBufferRegion(s.counters.resource.get(), 0, s.counters_zero.resource.get(), 0, sizeof zeros);
        if (Status done = q.finish(); !done.ok()) return Result<RayRates>(diags(done.diagnostics()));
        rates.primary_gpu_ms = rates.secondary_gpu_ms = 0.0;
        for (u32 kind = 0; kind < 2; ++kind) {
            // One dispatch per list: the probe itself stays a short submission.
            for (u32 r = 0; r < kMeasureRepeats; ++r) {
                if (FAILED(hr = q.begin(0))) return fail<RayRates>(failure("Recording the rays/s probe", hr));
                ID3D12GraphicsCommandList4* list = q.list.get();
                gpu::TileConstants constants{};
                constants.texel_count = rays_per_kind;
                constants.sample_first = static_cast<u32>(s.rows.size());
                constants.flags = kind == 0 ? 0x51ED270Bu + pass * kMeasureRepeats + r
                                            : 0xA5A5A5A5u ^ (pass * kMeasureRepeats + r);
                list->SetPipelineState(kind == 0 ? s.primary_pso.get() : s.secondary_pso.get());
                s.bind_trace(list, constants, 0, 0, 0, 0, s.points.gpu(), s.counters.gpu());
                list->Dispatch(rays_per_kind / 64, 1, 1);
                if (Status done = q.finish(); !done.ok()) return Result<RayRates>(diags(done.diagnostics()));
                (kind == 0 ? rates.primary_gpu_ms : rates.secondary_gpu_ms) += q.slot_ms[0];
            }
        }
        if (FAILED(hr = q.begin(0))) return fail<RayRates>(failure("Reading the rays/s probe", hr));
        q.list->CopyBufferRegion(s.counters_readback.resource.get(), 0, s.counters.resource.get(), 0, sizeof zeros);
        if (Status done = q.finish(); !done.ok()) return Result<RayRates>(diags(done.diagnostics()));
    }
    u32 counts[4]{};
    if (FAILED(hr = read_back(s.counters_readback, counts, sizeof counts)))
        return fail<RayRates>(failure("Reading the rays/s probe", hr));
    rates.primary_rays = u64{rays_per_kind} * kMeasureRepeats;
    rates.primary_hits = counts[0];
    rates.secondary_rays = counts[1];
    rates.secondary_hits = counts[2];
    if (rates.primary_gpu_ms > 0.0) rates.primary_per_second = rates.primary_rays / (rates.primary_gpu_ms / 1000.0);
    if (rates.secondary_gpu_ms > 0.0)
        rates.secondary_per_second = rates.secondary_rays / (rates.secondary_gpu_ms / 1000.0);
    // The bake's rays are mostly bounce rays: size tiles on the incoherent rate.
    s.sample_batch = sample_batch_for(rates.secondary_per_second, kRaysPerTexelSample, kMaxSampleBatch);
    return rates;
}

u32 DxrBaker::sample_batch() const noexcept { return impl_->sample_batch; }
void DxrBaker::set_sample_batch(u32 k) noexcept { impl_->forced_batch = impl_->sample_batch = std::max(k, 1u); }

Result<TileRun> DxrBaker::run_occlusion_tiles(u32 set, u32 samples, BakeProgress& progress,
                                              const std::atomic<bool>& cancel) {
    Impl& s = *impl_;
    return s.run_tiles("occlusion", set, samples, progress, cancel, [&s](ID3D12GraphicsCommandList4* list, gpu::TileConstants& c) {
        list->SetPipelineState(s.tile_pso.get());
        s.bind_trace(list, c, s.texels.gpu(), 0, 0, s.accum.gpu(), 0, 0);
    });
}

Status DxrBaker::set_lights(std::span<const gpu::Light> lights) {
    Impl& s = *impl_;
    const u64 bytes = std::max<u64>(lights.size(), 1) * sizeof(gpu::Light);
    HRESULT hr = ensure_buffer(s.device.get(), D3D12_HEAP_TYPE_UPLOAD, bytes, D3D12_RESOURCE_FLAG_NONE,
                               D3D12_RESOURCE_STATE_GENERIC_READ, s.lights);
    const std::vector<gpu::Light> housed = with_fixtures(lights, s.fixture_boxes);
    if (SUCCEEDED(hr) && !housed.empty()) hr = write_upload(s.lights, housed.data(), housed.size() * sizeof(gpu::Light));
    if (FAILED(hr)) return Status(std::vector<Diagnostic>{failure("Uploading the bake lights", hr)});
    s.light_count = static_cast<u32>(lights.size());
    return {};
}

Result<TileRun> DxrBaker::run_visibility_tiles(u32 set, u32 samples, const VisibilityConstants& visibility,
                                               BakeProgress& progress, const std::atomic<bool>& cancel) {
    Impl& s = *impl_;
    if (!s.lights.resource) return fail<TileRun>(refusal("run_visibility_tiles() needs set_lights() first."));
    VisibilityConstants constants = visibility;
    constants.light_count = s.light_count;
    if (constants.dirocc_light != bakes::kNoIndex && constants.dirocc_light >= s.light_count)
        return fail<TileRun>(refusal("The DirOcc light is not among the uploaded lights."));
    const auto record = [&s, &constants](ID3D12GraphicsCommandList4* list, const gpu::TileConstants& tile) {
        list->SetPipelineState(s.visibility_pso.get());
        list->SetComputeRootSignature(s.visibility_rs.get());
        list->SetComputeRoot32BitConstants(kVisTile, 8, &tile, 0);
        list->SetComputeRoot32BitConstants(kVisConstants, sizeof constants / 4, &constants, 0);
        list->SetComputeRootShaderResourceView(kVisScene, s.tlas.gpu());
        list->SetComputeRootShaderResourceView(kVisTexels, s.texels.gpu());
        list->SetComputeRootShaderResourceView(kVisLights, s.lights.gpu());
        list->SetComputeRootUnorderedAccessView(kVisAccum, s.accum.gpu());
        list->SetComputeRootShaderResourceView(kVisPointSamples, s.point_samples_bound ? s.point_samples.gpu() : s.dummy_srv.gpu());
        list->SetComputeRootShaderResourceView(kVisInstances, s.instances.gpu());
        list->SetComputeRootShaderResourceView(kVisVertices, s.vertices.gpu());
        list->SetComputeRootShaderResourceView(kVisIndices, s.indices.gpu());
        list->SetComputeRootShaderResourceView(kVisGeometries, s.geometries.gpu());
        list->SetComputeRootShaderResourceView(kVisGeometryPasses, s.geometry_passes.gpu());
    };
    return s.run_tiles("visibility", set, samples, progress, cancel, record);
}

Result<TileRun> DxrBaker::Impl::run_tiles(const char* pass, u32 set, u32 samples, BakeProgress& progress,
                                          const std::atomic<bool>& cancel, const TileRecorder& record) {
    Impl& s = *this;
    if (s.gbuffer_set != set) return fail<TileRun>(refusal("A bake pass needs this set's G-buffer."));
    if (samples == 0) return fail<TileRun>(refusal("A bake needs at least one sample per texel."));
    const u64 accum_bytes = u64{kSetSize} * kSetSize * sizeof(gpu::Accum);
    HRESULT hr = ensure_buffer(s.device.get(), D3D12_HEAP_TYPE_DEFAULT, accum_bytes,
                               D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, s.accum);
    if (FAILED(hr)) return fail<TileRun>(failure("Allocating the accumulators", hr));
    if (Status fits = s.check_vram(); !fits.ok()) return Result<TileRun>(diags(fits.diagnostics()));
    const std::string name = std::string(pass) + " set " + std::to_string(set);
    set_bake_pass(name);

    TilePlanner planner(s.active_texels, samples, unbounded_tiles_mutant() ? samples : s.forced_batch);
    u64 units_done = 0;
    const BakeShare share = bake_share();
    constexpr u32 kWholeStage = 1'000'000;
    const auto show_progress = [&] {
        const double part = static_cast<double>(units_done) / static_cast<double>(std::max<u64>(planner.units_total(), 1));
        progress.done.store(static_cast<u32>(kWholeStage * std::lerp(share.from, share.to, part)));
    };
    show_progress();
    progress.total.store(kWholeStage);

    TileRun run;
    Queue& q = s.compute;
    TileShape shape[kTilesInFlight]{};
    u64 fence_of[kTilesInFlight]{};
    u32 oldest = 0, in_flight = 0;
    double max_ms = 0.0;
    const auto retire_oldest = [&]() -> Status {
        Status waited = q.wait(fence_of[oldest]);
        if (!waited.ok()) return waited;
        const double ms = q.slot_ms[oldest];
        planner.retired(shape[oldest], ms);
        run.tile_gpu_ms.push_back(ms);
        max_ms = std::max(max_ms, ms);
        units_done += u64{shape[oldest].texel_count} * shape[oldest].sample_count;
        ++run.tiles_done;
        show_progress();
        oldest = (oldest + 1) % kTilesInFlight;
        --in_flight;
        return {};
    };
    const auto t0 = Clock::now();
    auto logged = t0;
    while (!planner.done()) {
        if (cancel.load(std::memory_order_relaxed)) {
            run.cancelled = true;
            break;
        }
        const BakeMode mode = current_bake_mode();
        progress.mode.store(static_cast<u32>(mode));
        const SliceBudget budget = budget_for(mode);
        while (in_flight >= budget.in_flight)
            if (Status done = retire_oldest(); !done.ok()) return Result<TileRun>(diags(done.diagnostics()));
        const u32 slot = (oldest + in_flight) % kTilesInFlight;
        const TileShape tile = planner.next(unbounded_tiles_mutant() ? 1e9 : budget.target_ms);
        if (run.tiles_done + in_flight == 0) run.sample_batch = tile.sample_count;
        run.final_sample_batch = tile.sample_count;
        gpu::TileConstants constants{};
        constants.set = set;
        constants.texel_first = tile.texel_first;
        constants.texel_count = tile.texel_count;
        constants.sample_first = tile.sample_first;
        constants.sample_count = tile.sample_count;
        if (FAILED(hr = q.begin(slot))) return fail<TileRun>(failure("Recording a bake tile", hr));
        ID3D12GraphicsCommandList4* list = q.list.get();
        record(list, constants);
        list->Dispatch((constants.texel_count + 63) / 64, 1, 1);
        Result<u64> sent = q.submit(mode);
        if (!sent.ok()) return Result<TileRun>(diags(sent.diagnostics()));
        fence_of[slot] = sent.value();
        shape[slot] = tile;
        ++in_flight;
        if (ms_since(logged) >= 1000.0) {
            logged = Clock::now();
            bake_log("%s: %.1f %%, tile %u texels x %u samples, max %.2f ms, %s", name.c_str(),
                     100.0 * static_cast<double>(units_done) / static_cast<double>(planner.units_total()),
                     tile.texel_count, tile.sample_count, max_ms, bake_mode_text(mode));
        }
    }
    const auto cancel_seen = Clock::now();
    while (in_flight > 0)
        if (Status done = retire_oldest(); !done.ok()) return Result<TileRun>(diags(done.diagnostics()));
    run.wall_ms = ms_since(t0);
    if (run.cancelled) run.cancel_to_idle_ms = ms_since(cancel_seen);
    bake_log("%s: %u tiles, max %.2f ms, %.0f ms wall%s", name.c_str(), run.tiles_done, max_ms, run.wall_ms,
             run.cancelled ? ", cancelled" : "");
    return run;
}

Status DxrBaker::Impl::check_vram() {
    if (vram_cap == 0) return {};
    const u64 used = committed().total();
    if (used <= vram_cap) return {};
    return Status({refusal("The bake needs " + std::to_string(used >> 20) + " MB of video memory, over its cap of "
                           + std::to_string(vram_cap >> 20) + " MB (a quarter of this graphics card's budget).")});
}

Result<std::vector<gpu::Accum>> DxrBaker::read_accumulators(u32 count) {
    using R = std::vector<gpu::Accum>;
    Impl& s = *impl_;
    if (!s.accum.resource) return fail<R>(refusal("No accumulators yet."));
    count = std::min(count, kSetSize * kSetSize);
    const u64 bytes = u64{count} * sizeof(gpu::Accum);
    HRESULT hr = ensure_buffer(s.device.get(), D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_FLAG_NONE,
                               D3D12_RESOURCE_STATE_COPY_DEST, s.accum_readback);
    if (SUCCEEDED(hr)) hr = s.compute.begin(0);
    if (FAILED(hr)) return fail<R>(failure("Reading the accumulators", hr));
    s.compute.list->CopyBufferRegion(s.accum_readback.resource.get(), 0, s.accum.resource.get(), 0, bytes);
    if (Status done = s.compute.finish(); !done.ok()) return Result<R>(diags(done.diagnostics()));
    R out(count);
    if (FAILED(hr = read_back(s.accum_readback, out.data(), bytes)))
        return fail<R>(failure("Reading the accumulators", hr));
    return out;
}

GpuMemory DxrBaker::memory() const noexcept { return impl_->committed(); }

GpuMemory DxrBaker::Impl::committed() const {
    const Impl& s = *this;
    const auto size = [](const Buffer& b) { return b.resource ? b.bytes : u64{0}; };
    GpuMemory m;
    for (const BlasPool& pool : s.pools) m.blas += pool.bytes;
    m.tlas = size(s.tlas);
    m.scratch = size(s.scratch);
    m.geometry = size(s.vertices) + size(s.indices) + size(s.geometries) + size(s.geometry_passes) + size(s.instances) + size(s.instance_descs);
    m.gbuffer = 3ull * kSetSize * kSetSize * 16 + u64{kSetSize} * kSetSize * 4 + size(s.texels) + size(s.tris);
    m.accumulators = size(s.accum) + size(s.emitted);
    m.staging = size(s.lights) + size(s.texel_readback) + size(s.accum_readback) + size(s.rays) + size(s.hits) + size(s.hits_readback)
                + size(s.accum_upload) + size(s.emitted_readback)
                + size(s.points) + size(s.timestamp_readback) + size(s.dummy_srv) + size(s.dummy_uav)
                + size(s.fit.tables) + size(s.fit.gi) + size(s.fit.vis) + size(s.fit.input) + size(s.fit.readback);
    return m;
}

const std::string& DxrBaker::adapter() const noexcept { return impl_->adapter; }
bool DxrBaker::conservative_raster() const noexcept { return impl_->conservative; }

}  // namespace echo::render::bake

namespace echo::render {

bool bake_tier_forced() noexcept { return bake::g_forced_tier.load() >= 0; }

void force_bake_raytracing_tier(int tier) noexcept { bake::force_raytracing_tier(tier); }

bool device_can_bake(ID3D12Device* device) { return bake::raytracing_tier(device) >= D3D12_RAYTRACING_TIER_1_1; }

struct GpuBaker::Impl {
    std::unique_ptr<bake::DxrBaker> dxr;
};

Result<std::unique_ptr<GpuBaker>> GpuBaker::create(ID3D12Device* device) {
    Result<std::unique_ptr<bake::DxrBaker>> dxr = bake::DxrBaker::create(device);
    if (!dxr.ok()) return Result<std::unique_ptr<GpuBaker>>(bake::diags(dxr.diagnostics()));
    auto baker = std::unique_ptr<GpuBaker>(new GpuBaker());
    baker->impl_ = std::make_unique<Impl>();
    baker->impl_->dxr = std::move(dxr.value());
    return baker;
}

GpuBaker::~GpuBaker() = default;

Result<double> GpuBaker::measure_rays_per_second(const bakes::BakeInputs& inputs) {
    Result<bake::SceneStats> scene = impl_->dxr->prepare_scene(inputs);
    if (!scene.ok()) return Result<double>(bake::diags(scene.diagnostics()));
    Result<bake::RayRates> rates = impl_->dxr->measure(1u << 22);
    if (!rates.ok()) return Result<double>(bake::diags(rates.diagnostics()));
    return rates.value().secondary_per_second;
}

Result<bakes::RawLighting> GpuBaker::bake_lighting(const bakes::BakeInputs& inputs, const bakes::ChartPlan& plan,
                                                   const bakes::LightTree& tree, BakeProgress& progress,
                                                   const std::atomic<bool>& cancel) {
    return bake::bake_lightmaps(*impl_->dxr, inputs, plan, tree, progress, cancel, nullptr, inputs.preset.gi_seed);
}

Result<bakes::RawLighting> GpuBaker::rebake_lighting(const bakes::BakeInputs& inputs, const bakes::ChartPlan& plan,
                                                     const bakes::LightTree& tree, const bakes::LightmapRebake& rebake,
                                                     BakeProgress& progress, const std::atomic<bool>& cancel) {
    return bake::bake_lightmaps(*impl_->dxr, inputs, plan, tree, progress, cancel, nullptr, inputs.preset.gi_seed, &rebake);
}

Result<bakes::RawVolumes> GpuBaker::bake_volumes(const bakes::BakeInputs& inputs, const bakes::LightTree& tree,
                                                 BakeProgress& progress, const std::atomic<bool>& cancel, u32 seed) {
    return bake::bake_volumes(*impl_->dxr, inputs, tree, progress, cancel, nullptr, seed);
}

}  // namespace echo::render
