// UI_GIZMOS U4 (design §8.6): Override canvases substituted on their receivers' meshes.
#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <echo/renderer/canvas_bind.hpp>
#include <echo/renderer/canvas_raster.hpp>
#include <echo/renderer/live_scene.hpp>
#include <echo/renderer/mesh_scene.hpp>

#include "canvas_world_depth_ps.h"
#include "canvas_world_ps.h"
#include "canvas_world_vs.h"
#include "internal/d3d12_util.hpp"
#include "preview_hooks.hpp"

namespace echo::render {
namespace {

// The preview's scene targets at post_opaque (preview_d3d12.cpp kHdrFormat, kDepthFormat).
constexpr DXGI_FORMAT kSceneHdrFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
constexpr DXGI_FORMAT kSceneDepthFormat = DXGI_FORMAT_D32_FLOAT;

// What a screen shows until its canvas has an image: near black on an opaque material, nothing on a see-through one.
constexpr u8 kNeutralRgba[4]{0x12, 0x15, 0x19, 0x00};

std::mutex                                           g_registry_mutex;
std::vector<std::pair<PreviewRenderer*, CanvasBind*>> g_registry;

struct ReceiverKey {
    u32  placement{};
    u64  texture{};
    bool operator==(const ReceiverKey&) const = default;
};
struct ReceiverKeyHash {
    std::size_t operator()(const ReceiverKey& k) const noexcept { return std::hash<u64>{}(k.texture ^ (u64{k.placement} * 0x9E3779B97F4A7C15ull)); }
};

// A canvas that could not be laid out still marks its place: the raster serves its placeholder at this shape.
const CanvasQuads& placeholder_canvas() {
    static const CanvasQuads canvas = [] {
        CanvasQuads q;
        q.header_mode = kCanvasModeWorld;
        q.authored[0] = 512.f, q.authored[1] = 256.f;
        q.pivot[0] = q.pivot[1] = 0.5f;
        return q;
    }();
    return canvas;
}

const CanvasQuads& canvas_or_placeholder(const CanvasSet& set, u32 canvas) {
    return set.canvases[canvas] != nullptr ? *set.canvases[canvas] : placeholder_canvas();
}

class CanvasBindPass final : public PreviewExtension, public CanvasBind {
public:
    explicit CanvasBindPass(PreviewRenderer& owner) : owner_(owner) {
        // ECHO_CANVAS_BIND_FIRST_INSTANCE=1: canvas_bind_tests' must-fail, a batch takes its first placement's canvas.
        std::size_t n = 0;
        first_instance_only_ = getenv_s(&n, nullptr, 0, "ECHO_CANVAS_BIND_FIRST_INSTANCE") == 0 && n != 0;
        // ECHO_CANVAS_BIND_SHOWN_ALL=1: canvas_bind_tests' must-fail, every receiver placement counts as shown.
        shown_all_ = getenv_s(&n, nullptr, 0, "ECHO_CANVAS_BIND_SHOWN_ALL") == 0 && n != 0;
        // ECHO_CANVAS_WORLD_OFF=1: canvas_bind_tests' must-fail, Free canvases are placed in the world but not drawn.
        world_off_ = getenv_s(&n, nullptr, 0, "ECHO_CANVAS_WORLD_OFF") == 0 && n != 0;
        std::lock_guard lock(g_registry_mutex);
        g_registry.emplace_back(&owner_, this);
    }
    ~CanvasBindPass() override {
        std::lock_guard lock(g_registry_mutex);
        std::erase_if(g_registry, [this](const auto& e) { return e.second == this; });
    }

    // Rows in order: a later row on the same (placement, texture) wins, as the game's later deferred
    // TextureOverride call overwrites the earlier one.
    void set(std::shared_ptr<const CanvasSet> set) {
        receivers_.clear();
        textures_.clear();
        shown_.clear();
        world_draws_.clear();
        world_quads_.clear();
        curves_.clear();
        set_ = set;
        if (set == nullptr) return;
        for (u32 i = 0; i < set->draws.size(); ++i) {
            const CanvasDraw& d = set->draws[i];
            if (!d.curve || d.canvas >= set->canvases.size()) continue;
            curves_.push_back({i, canvas_curve_segments(*d.curve, d.world)});
        }
        for (u32 i = 0; i < set->draws.size(); ++i) {
            const CanvasDraw& d = set->draws[i];
            if (d.mode != CanvasDrawMode::Free || d.placement != CanvasDrawPlacement::World || d.canvas >= set->canvases.size()) continue;
            const u32 mode = canvas_or_placeholder(*set, d.canvas).header_mode;
            if (mode == kCanvasModeWorld || mode == kCanvasModeWorldRt) world_draws_.push_back(i);
        }
        for (const CanvasDraw& d : set->draws) {
            if (d.mode != CanvasDrawMode::Override || d.texture == 0 || d.texture == ~u64{0} || d.canvas >= set->canvases.size()) continue;
            for (u32 p : d.placements) receivers_.insert_or_assign(ReceiverKey{p, d.texture}, d.canvas);
            if (!d.placements.empty()) textures_.insert(d.texture);
        }
        find_shown();
    }

    // The game substitutes on each receiver's own material instances, so the preview draws a
    // batch in runs of instances that want the same canvas (texture_run) and binds per run.
    bool remap_texture(u32 batch, u32 instance, u64 texture, D3D12_GPU_DESCRIPTOR_HANDLE& out) override {
        if (texture == 0 || !textures_.contains(texture)) return false;
        const u32 canvas = canvas_at(batch, first_instance_only_ ? 0 : instance, texture);
        if (canvas == kNoCanvas) return false;
        ++stats_.matched;
        CanvasRaster* raster = canvas_raster_of(owner_);
        const u64     srv = raster != nullptr ? raster->srv(canvas) : 0;
        if (srv == 0) ++stats_.unready;
        out.ptr = srv != 0 ? srv : neutral_srv_.ptr;
        if (out.ptr == 0) return false;
        ++stats_.remapped;
        return true;
    }

    void pre_scene(FrameCtx& ctx) override {
        if (ctx.cl == nullptr || ctx.descriptors == nullptr) return;
        if (!neutral_ && !create_neutral(ctx)) return;
        if (neutral_generation_ == ctx.descriptors->generation && neutral_srv_.ptr != 0) return;
        owner_.device()->CreateShaderResourceView(neutral_.get(), nullptr, ctx.descriptors->cpu_at(0));
        neutral_srv_ = ctx.descriptors->gpu_at(0);
        neutral_generation_ = ctx.descriptors->generation;
    }

    u32 texture_run(u32 batch, u32 first, u32 count, u64 texture) override {
        if (count <= 1 || first_instance_only_ || texture == 0 || !textures_.contains(texture)) return count;
        const u32 canvas = canvas_at(batch, first, texture);
        u32 run = 1;
        while (run < count && canvas_at(batch, first + run, texture) == canvas) ++run;
        if (run < count && first == 0) ++stats_.split;
        return run;
    }

    // The game places a mode 3/4 canvas in its instance's frame, one canvas width per unit:
    // canvas px (x, y) -> ((x - w*px)/w, (h*py - y)/w, 0). The frame is the actor's rotation and position with a
    // uniform scale: scale_min, or, when scale_min != scale_max, pixels over the screen px one metre spans at the
    // camera's distance, clamped to them. Header +32 == 1 turns it to the camera.
    void post_opaque(FrameCtx& ctx) override {
        world_quads_.clear();
        if ((world_draws_.empty() && curves_.empty()) || ctx.probe_face || !ctx.game_ui || ctx.cl == nullptr) return;
        CanvasRaster* raster = canvas_raster_of(owner_);
        if (raster == nullptr || !create_world_pipeline()) return;
        const Vec3 eye = eye_of(ctx.view);
        ID3D12GraphicsCommandList* cl = ctx.cl;
        bool                   bound = false;
        std::vector<DrawnQuad> drawn;
        const auto bind_pipeline = [&] {
            if (bound) return;
            cl->SetGraphicsRootSignature(world_root_.get());
            cl->SetPipelineState(world_pso_.get());
            cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
            bound = true;
        };
        const auto draw_quad = [&](const DrawnQuad& q) {
            const Mat4 clip_from_uv = mat4_mul(ctx.view_proj, q.uv_to_world);
            cl->SetGraphicsRoot32BitConstants(0, 16, clip_from_uv.m, 0);
            cl->SetGraphicsRoot32BitConstants(0, 4, q.uv_rect, 16);
            cl->SetGraphicsRootDescriptorTable(1, D3D12_GPU_DESCRIPTOR_HANDLE{q.srv});
            cl->DrawInstanced(4, 1, 0, 0);
        };
        for (const u32 i : world_draws_) {
            const CanvasDraw&  d = set_->draws[i];
            const CanvasQuads& q = canvas_or_placeholder(*set_, d.canvas);
            Mat4 uv_to_world;
            if (!world_frame(d, q, eye, ctx, uv_to_world)) continue;
            CanvasWorldQuad& placed = world_quads_.emplace_back();
            placed.draw = i;
            static constexpr f32 kCornerUv[4][2]{{0.f, 0.f}, {1.f, 0.f}, {1.f, 1.f}, {0.f, 1.f}};
            for (int c = 0; c < 4; ++c) {
                const Vec4 p = mat4_transform(uv_to_world, Vec4{kCornerUv[c][0], kCornerUv[c][1], 0.f, 1.f});
                placed.corners[c] = Vec3{p.x, p.y, p.z};
            }
            const u64 srv = raster->srv(d.canvas);
            if (srv == 0 || world_off_) continue;
            bind_pipeline();
            draw_quad(drawn.emplace_back(DrawnQuad{uv_to_world, {0.f, 0.f, 1.f, 1.f}, srv}));
            placed.drawn = true;
            ++stats_.world_drawn;
        }
        for (const Curve& curve : curves_) {
            const u64 srv = world_off_ ? 0 : raster->srv(set_->draws[curve.draw].canvas);
            for (const CanvasCurveSegment& s : curve.segments) {
                CanvasWorldQuad& placed = world_quads_.emplace_back();
                placed.draw = curve.draw;
                static constexpr f32 kCornerUv[4][2]{{0.f, 0.f}, {1.f, 0.f}, {1.f, 1.f}, {0.f, 1.f}};
                for (int c = 0; c < 4; ++c) {
                    const Vec4 p = mat4_transform(s.uv_to_world, Vec4{kCornerUv[c][0], kCornerUv[c][1], 0.f, 1.f});
                    placed.corners[c] = Vec3{p.x, p.y, p.z};
                }
                if (srv == 0) continue;
                bind_pipeline();
                draw_quad(drawn.emplace_back(DrawnQuad{s.uv_to_world, {s.u0, 0.f, s.u1, 1.f}, srv}));
                placed.drawn = true;
            }
            if (srv != 0) ++stats_.curve_drawn;
        }
        // Last, so that no quad hides another one's see-through parts.
        if (!drawn.empty()) cl->SetPipelineState(world_depth_pso_.get());
        for (const DrawnQuad& q : drawn) draw_quad(q);
    }

    void release_all(FrameCtx& ctx) override {
        if (world_pso_ && ctx.retire) {
            dx::Com<ID3D12Pageable> pageable;
            if (SUCCEEDED(world_pso_->QueryInterface(IID_PPV_ARGS(pageable.put())))) ctx.retire(std::move(pageable));
            if (SUCCEEDED(world_depth_pso_->QueryInterface(IID_PPV_ARGS(pageable.put())))) ctx.retire(std::move(pageable));
        }
        retire(ctx, neutral_);
        neutral_srv_ = {};
        world_pso_.reset();
        world_depth_pso_.reset();
        world_root_.reset();
        world_failed_ = false;
        world_quads_.clear();
    }

    std::span<const CanvasWorldQuad> world_quads() const noexcept override { return world_quads_; }
    const CanvasBindStats& stats() const noexcept override { return stats_; }
    void                   reset_stats() noexcept override { stats_ = {}; }
    u32                    receivers() const noexcept override { return static_cast<u32>(receivers_.size()); }
    std::span<const u32>   shown_placements() const noexcept override { return shown_; }

private:
    static constexpr u32 kNoCanvas = ~u32{0};
    struct DrawnQuad { Mat4 uv_to_world; f32 uv_rect[4]; u64 srv; };

    static void retire(FrameCtx& ctx, dx::Com<ID3D12Resource>& resource) {
        dx::Com<ID3D12Pageable> pageable;
        if (resource && ctx.retire && SUCCEEDED(resource->QueryInterface(IID_PPV_ARGS(pageable.put())))) ctx.retire(std::move(pageable));
        resource.reset();
    }

    // One neutral texel, copied up in this frame.
    bool create_neutral(FrameCtx& ctx) {
        ID3D12Device* device = owner_.device();
        if (device == nullptr) return false;
        D3D12_RESOURCE_DESC texel{};
        texel.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        texel.Width = texel.Height = 1;
        texel.DepthOrArraySize = texel.MipLevels = 1;
        texel.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
        texel.SampleDesc.Count = 1;
        D3D12_RESOURCE_DESC bytes{};
        bytes.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bytes.Width = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
        bytes.Height = bytes.DepthOrArraySize = bytes.MipLevels = 1;
        bytes.SampleDesc.Count = 1;
        bytes.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        const D3D12_HEAP_PROPERTIES local{D3D12_HEAP_TYPE_DEFAULT}, upload{D3D12_HEAP_TYPE_UPLOAD};
        dx::Com<ID3D12Resource> made, staging;
        void* mapped = nullptr;
        if (FAILED(device->CreateCommittedResource(&local, D3D12_HEAP_FLAG_NONE, &texel, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(made.put())))
            || FAILED(device->CreateCommittedResource(&upload, D3D12_HEAP_FLAG_NONE, &bytes, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(staging.put())))
            || FAILED(staging->Map(0, nullptr, &mapped)))
            return false;
        std::memcpy(mapped, kNeutralRgba, sizeof kNeutralRgba);
        staging->Unmap(0, nullptr);
        const D3D12_TEXTURE_COPY_LOCATION to{made.get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        D3D12_TEXTURE_COPY_LOCATION from{staging.get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        from.PlacedFootprint.Footprint = {texel.Format, 1, 1, 1, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT};
        ctx.cl->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        D3D12_RESOURCE_BARRIER readable{};
        readable.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        readable.Transition = {made.get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
        ctx.cl->ResourceBarrier(1, &readable);
        retire(ctx, staging);
        neutral_ = std::move(made);
        return true;
    }

    static Vec3 eye_of(const Mat4& view) {
        Vec3 e;
        e.x = -(view.m[0][0] * view.m[0][3] + view.m[1][0] * view.m[1][3] + view.m[2][0] * view.m[2][3]);
        e.y = -(view.m[0][1] * view.m[0][3] + view.m[1][1] * view.m[1][3] + view.m[2][1] * view.m[2][3]);
        e.z = -(view.m[0][2] * view.m[0][3] + view.m[1][2] * view.m[1][3] + view.m[2][2] * view.m[2][3]);
        return e;
    }

    static f32 instance_scale(const CanvasDraw& d, f32 distance, const FrameCtx& ctx) {
        if (std::fabs(d.scale_min - d.scale_max) <= 4.7683716e-7f) return d.scale_min;
        // The game projects view-space (0, 0, d) and (1, 0, d) and measures their distance in screen widths.
        const Vec4 a = mat4_transform(ctx.proj, Vec4{0.f, 0.f, distance, 1.f});
        const Vec4 b = mat4_transform(ctx.proj, Vec4{1.f, 0.f, distance, 1.f});
        if (a.w == 0.f || b.w == 0.f) return d.scale_min;
        const f32 dx = 0.5f * (b.x / b.w - a.x / a.w), dy = 0.5f * (b.y / b.w - a.y / a.w), dz = b.z / b.w - a.z / a.w;
        const f32 spanned = std::sqrt(dx * dx + dy * dy + dz * dz) * static_cast<f32>(ctx.width);
        if (!(spanned > 0.f)) return d.scale_min;
        return std::min(std::max(d.pixels / spanned, d.scale_min), d.scale_max);
    }

    static bool world_frame(const CanvasDraw& d, const CanvasQuads& q, Vec3 eye, const FrameCtx& ctx, Mat4& out) {
        const f32 w = q.authored[0], h = q.authored[1];
        if (!(w > 0.f) || !(h > 0.f)) return false;
        const Vec3 origin{d.world.m[0][3], d.world.m[1][3], d.world.m[2][3]};
        Vec3 x{d.world.m[0][0], d.world.m[1][0], d.world.m[2][0]};
        Vec3 y{d.world.m[0][1], d.world.m[1][1], d.world.m[2][1]};
        if (q.facing == 1) {
            // Rows (up x to_eye, up, horizontal to_eye): the canvas's +z faces the camera.
            const Vec3 up{0.f, 1.f, 0.f};
            x = vec3_cross(up, vec3_sub(eye, origin));
            y = up;
        }
        if (!(vec3_length(x) > 0.f) || !(vec3_length(y) > 0.f)) return false;
        x = vec3_normalize(x);
        y = vec3_normalize(y);
        const f32 s = instance_scale(d, vec3_length(vec3_sub(eye, origin)), ctx);
        const f32 aspect = h / w;
        const f32 col_u[3]{s * x.x, s * x.y, s * x.z};
        const f32 col_v[3]{-s * aspect * y.x, -s * aspect * y.y, -s * aspect * y.z};
        const f32 o[3]{origin.x, origin.y, origin.z};
        out = mat4_identity();
        for (int r = 0; r < 3; ++r) {
            out.m[r][0] = col_u[r];
            out.m[r][1] = col_v[r];
            out.m[r][2] = 0.f;
            out.m[r][3] = o[r] - q.pivot[0] * col_u[r] - q.pivot[1] * col_v[r];
        }
        return true;
    }

    bool create_world_pipeline() {
        if (world_pso_) return true;
        if (world_failed_) return false;
        world_failed_ = true;
        ID3D12Device* device = owner_.device();
        if (device == nullptr) return false;
        D3D12_ROOT_PARAMETER params[2]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants = {0, 0, 20};
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
        const D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable = {1, &range};
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_STATIC_SAMPLER_DESC sampler{};
        sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.MaxLOD = D3D12_FLOAT32_MAX;
        sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        const D3D12_ROOT_SIGNATURE_DESC root_desc{2, params, 1, &sampler, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        dx::Com<ID3DBlob> blob, error;
        if (FAILED(D3D12SerializeRootSignature(&root_desc, D3D_ROOT_SIGNATURE_VERSION_1, blob.put(), error.put()))
            || FAILED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(world_root_.put()))))
            return false;

        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = world_root_.get();
        desc.VS = {kCanvasWorldVs, sizeof kCanvasWorldVs};
        desc.PS = {kCanvasWorldPs, sizeof kCanvasWorldPs};
        D3D12_RENDER_TARGET_BLEND_DESC& blend = desc.BlendState.RenderTarget[0];
        blend.BlendEnable = TRUE;
        blend.SrcBlend = D3D12_BLEND_ONE;
        blend.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
        blend.BlendOp = D3D12_BLEND_OP_ADD;
        blend.SrcBlendAlpha = D3D12_BLEND_ONE;
        blend.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
        blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        // The HDR target's alpha belongs to the preview's own passes: the quad leaves it as the scene wrote it.
        blend.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN | D3D12_COLOR_WRITE_ENABLE_BLUE;
        desc.SampleMask = UINT_MAX;
        desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        desc.RasterizerState.DepthClipEnable = TRUE;
        desc.DepthStencilState.DepthEnable = TRUE;
        desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
        desc.DepthStencilState.DepthFunc = kReverseZ ? D3D12_COMPARISON_FUNC_GREATER_EQUAL : D3D12_COMPARISON_FUNC_LESS_EQUAL;
        desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        desc.NumRenderTargets = 1;
        desc.RTVFormats[0] = kSceneHdrFormat;
        desc.DSVFormat = kSceneDepthFormat;
        desc.SampleDesc.Count = 1;
        if (FAILED(dx::create_pipeline(device, "canvas world quad", &desc, IID_PPV_ARGS(world_pso_.put())))) {
            world_root_.reset();
            return false;
        }
        desc.PS = {kCanvasWorldDepthPs, sizeof kCanvasWorldDepthPs};
        desc.BlendState.RenderTarget[0].BlendEnable = FALSE;
        desc.BlendState.RenderTarget[0].RenderTargetWriteMask = 0;
        desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        if (FAILED(dx::create_pipeline(device, "canvas world quad depth", &desc, IID_PPV_ARGS(world_depth_pso_.put())))) {
            world_pso_.reset();
            world_root_.reset();
            return false;
        }
        world_failed_ = false;
        return true;
    }

    // The placements remap_texture will reach: a batch's instance whose (placement, slot texture) is a key.
    void find_shown() {
        const MeshScene&     mesh = owner_.live_scene().mesh();
        const MaterialScene& materials = owner_.material_scene();
        for (u32 b = 0; b < mesh.batches.size(); ++b) {
            const MeshBatch& batch = mesh.batches[b];
            for (const u32 texture : materials.canvas_slots(b)) {
                if (texture >= materials.textures.size()) continue;
                const u64 asset = materials.textures[texture].asset;
                if (!shown_all_ && !textures_.contains(asset)) continue;
                for (u32 i = 0; i < batch.instance_count; ++i) {
                    const std::size_t slot = std::size_t{batch.first_instance} + i;
                    if (slot >= mesh.instances.size()) break;
                    const u32 placement = mesh.instances[slot].pad;
                    if (shown_all_ || receivers_.contains(ReceiverKey{placement, asset})) shown_.push_back(placement);
                }
            }
        }
        if (shown_all_)
            for (const auto& [key, canvas] : receivers_) shown_.push_back(key.placement);
        std::sort(shown_.begin(), shown_.end());
        shown_.erase(std::unique(shown_.begin(), shown_.end()), shown_.end());
    }

    // The canvas the placement at `instance` of the batch's run wants on `texture`.
    u32 canvas_at(u32 batch, u32 instance, u64 texture) const {
        const MeshScene& mesh = owner_.live_scene().mesh();
        if (batch >= mesh.batches.size()) return kNoCanvas;
        const std::size_t slot = std::size_t{mesh.batches[batch].first_instance} + instance;
        if (slot >= mesh.instances.size()) return kNoCanvas;
        const auto it = receivers_.find(ReceiverKey{mesh.instances[slot].pad, texture});
        return it == receivers_.end() ? kNoCanvas : it->second;
    }

    PreviewRenderer&                                         owner_;

    bool                                                     first_instance_only_{};
    bool                                                     shown_all_{};
    bool                                                     world_off_{};
    bool                                                     world_failed_{};

    std::shared_ptr<const CanvasSet>                         set_;
    std::vector<u32>                                         world_draws_;   // indices into set_->draws
    struct Curve {
        u32                             draw{};
        std::vector<CanvasCurveSegment> segments;   // built once per set, in world space
    };
    std::vector<Curve>                                       curves_;
    std::vector<CanvasWorldQuad>                             world_quads_;   // this frame's, for picking
    dx::Com<ID3D12RootSignature>                             world_root_;
    dx::Com<ID3D12PipelineState>                             world_pso_;
    dx::Com<ID3D12PipelineState>                             world_depth_pso_;
    dx::Com<ID3D12Resource>                                  neutral_;
    D3D12_GPU_DESCRIPTOR_HANDLE                              neutral_srv_{};
    u64                                                      neutral_generation_{};

    std::unordered_map<ReceiverKey, u32, ReceiverKeyHash>    receivers_;
    std::unordered_set<u64>                                  textures_;   // every receiver key's texture
    std::vector<u32>                                         shown_;
    CanvasBindStats                                          stats_;
};

}  // namespace

std::unique_ptr<PreviewExtension> make_canvas_bind(PreviewRenderer& owner) { return std::make_unique<CanvasBindPass>(owner); }

void canvas_bind_set(PreviewExtension* pass, std::shared_ptr<const CanvasSet> set) {
    if (auto* bind = dynamic_cast<CanvasBindPass*>(pass)) bind->set(std::move(set));
}

std::vector<CanvasCurveSegment> canvas_curve_segments(const CanvasCurve& c, const Mat4& world) {
    constexpr f32 kHalfPi = 1.5707963f;
    const f32 w = c.width, height = c.height;
    if (!(w > 0.f) || !(height > 0.f)) return {};
    const f32 ox = (0.5f - c.pivot[0]) * w, oy = (c.pivot[1] - 0.5f) * height;
    const f32 arc = c.angle_deg * 0.017453292f;
    // The game divides by sin(arc / 2); a zero arc (none in the corpus) is drawn flat.
    const bool curved = arc > 1e-4f && c.planes > 0;
    const u32  planes = curved ? c.planes : 1;
    // ECHO_CANVAS_CURVE_BACKWARDS=1: canvas_bind_curve_backwards' must-fail turns the strip to face -z.
    std::size_t env = 0;
    const f32   facing = getenv_s(&env, nullptr, 0, "ECHO_CANVAS_CURVE_BACKWARDS") == 0 && env != 0 ? -1.f : 1.f;
    struct Column { f32 x, z, u; };
    std::vector<Column> columns(planes + 1);
    const f32 half = arc * 0.5f;
    const f32 radius = curved ? w * 0.5f / std::sin(half) : 0.f;
    for (u32 i = 0; i <= planes; ++i) {
        if (curved) {
            const f32 theta = std::min(-kHalfPi - half + static_cast<f32>(i) * arc / static_cast<f32>(planes), half - kHalfPi);
            columns[i] = {radius * std::cos(theta) + ox, radius * std::sin(theta) + radius * std::cos(half),
                          std::clamp((theta + kHalfPi + half) / arc, 0.f, 1.f)};
        } else {
            const f32 u = static_cast<f32>(i) / static_cast<f32>(planes);
            columns[i] = {(u - 0.5f) * w + ox, 0.f, u};
        }
    }
    std::vector<CanvasCurveSegment> out;
    out.reserve(planes);
    for (u32 i = 0; i < planes; ++i) {
        const Column& a = columns[i];
        const Column& b = columns[i + 1];
        Mat4 local{};   // columns: across the plane, down it, its normal, its top-left corner
        local.m[0][0] = (b.x - a.x) * facing;
        local.m[2][0] = (b.z - a.z) * facing;
        local.m[1][1] = -height;
        local.m[2][2] = facing;
        local.m[0][3] = a.x * facing;
        local.m[1][3] = height * 0.5f + oy;
        local.m[2][3] = a.z * facing;
        local.m[3][3] = 1.f;
        out.push_back({mat4_mul(world, local), a.u, b.u});
    }
    return out;
}

CanvasBind* canvas_bind_of(PreviewRenderer& renderer) {
    std::lock_guard lock(g_registry_mutex);
    for (const auto& [owner, bind] : g_registry)
        if (owner == &renderer) return bind;
    return nullptr;
}

}  // namespace echo::render
