// canvas_raster_tests (UI_GIZMOS U3, design §8.5, §10, §11.2): the game's UI canvases rendered with the shipped GUI
// shaders on a D3D12 device, against U3a's CPU reference; the 96 MB pool rule; retirement through the fence.
//
//   canvas_raster_tests [--hardware] [--out <dir>] [--mutant budget-off|white-atlas|preview-through-set|reserve-every-slot]
//                       [--viewport --level <name>]
//
//   --hardware   the §10 smoke: every corpus canvas once on the default adapter with the debug layer and DRED
//   --viewport   the level in a preview, its Override canvases rendered and shown on their target meshes
//   budget-off   the pool's budget check disabled   -> "the pool stays within 96 MB"
//   white-atlas  the glyph atlases refused           -> "scoreboard text draws glyphs, not boxes"
//   old-row-order  each size given the glyph rows the codec read before GIZMO_U3 -> "glyph boxes sit on their own atlas's ink"

// The test target defines these on the command line; the renderer's d3d12_util.hpp defines them itself.
#undef WIN32_LEAN_AND_MEAN
#undef NOMINMAX
#include "../src/renderer/internal/d3d12_util.hpp"
#include "../src/renderer/preview_hooks.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <echo/bakes/bc7_decode.hpp>
#include <echo/codecs/bc_decode.hpp>
#include <echo/codecs/tt_font.hpp>
#include <echo/codecs/ui_canvas.hpp>
#include <echo/importers/palette_index.hpp>
#include <echo/renderer/canvas_layout.hpp>
#include <echo/renderer/canvas_raster.hpp>
#include <echo/renderer/d3d12_select.hpp>
#include <echo/renderer/material_scene.hpp>
#include <echo/renderer/mesh_scene.hpp>
#include <echo/renderer/preview.hpp>
#include <echo/renderer/scene.hpp>
#include <ui/canvas_rows.hpp>
#include <ui/capture_cli.hpp>
#include <ui/mesh_source.hpp>
#include <ui/session.hpp>

#include "test_paths.hpp"

using namespace echo;
namespace fs = std::filesystem;
using render::CanvasBatch;
using render::CanvasQuads;
using render::dx::Com;

namespace {

int         g_checks = 0, g_failures = 0;
std::string g_mutant;

bool check(bool ok, const std::string& what) {
    ++g_checks;
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    if (!ok) ++g_failures;
    return ok;
}

constexpr u64 kScoreboard = 0xE13CCF2AC0C2C968ull;
constexpr u64 kWorldTextStrip = 0xD198C01AA9EC5D5Eull;

std::string hex(u64 v) {
    char s[24];
    std::snprintf(s, sizeof s, "%016llx", static_cast<unsigned long long>(v));
    return s;
}

std::vector<u8> read_file(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

u64 key_of_stem(std::string_view stem) {
    if (stem.starts_with("0x")) {
        u64 value = 0;
        const auto [end, ec] = std::from_chars(stem.data() + 2, stem.data() + stem.size(), value, 16);
        if (ec == std::errc{} && end == stem.data() + stem.size()) return value;
    }
    return static_cast<u64>(rad_hash(stem));
}

std::map<u64, fs::path> index_dir(const fs::path& dir) {
    std::map<u64, fs::path> out;
    std::error_code         ec;
    for (const fs::directory_entry& e : fs::directory_iterator(dir, ec)) out.emplace(key_of_stem(e.path().stem().string()), e.path());
    return out;
}

// The main extract, then the second one (the glyph atlases ship in the second).
class ChainedTextures final : public render::TextureProvider {
public:
    ChainedTextures() : a_(test::corpus_dir()), b_(test::corpus2_dir()) {}
    std::set<u64> refused;
    bool fetch(Symbol64 asset, render::TextureBlobs& out) override {
        if (refused.contains(static_cast<u64>(asset))) return false;
        return a_.fetch(asset, out) || b_.fetch(asset, out);
    }
    bool fetch_packfile(Symbol64 asset, std::vector<u8>& out) override { return a_.fetch_packfile(asset, out) || b_.fetch_packfile(asset, out); }

private:
    ui::CorpusTextureProvider a_, b_;
};

struct Corpus {
    std::map<u64, codecs::UiCanvas> canvases;
    std::map<u64, codecs::TtFont>   fonts;
    std::map<u64, fs::path>         shaders;
    render::CanvasFonts             font_lookup;
    render::CanvasChildren          child_lookup;
    ChainedTextures                 textures;
    std::vector<u8>                 ui_font;

    render::CanvasRasterSources sources() {
        render::CanvasRasterSources s;
        s.textures = &textures;
        s.shader = [this](u64 symbol, std::vector<u8>& out) {
            const auto it = shaders.find(symbol);
            if (it == shaders.end()) return false;
            out = read_file(it->second);
            return !out.empty();
        };
        s.ui_font_ttf = ui_font;
        return s;
    }
    std::shared_ptr<const CanvasQuads> layout(u64 symbol) const {
        const auto it = canvases.find(symbol);
        if (it == canvases.end()) return nullptr;
        Result<CanvasQuads> r = render::layout_canvas(it->second, font_lookup, child_lookup);
        if (!r.ok()) return nullptr;
        auto q = std::make_shared<CanvasQuads>(std::move(r.value()));
        q->canvas = symbol;
        return q;
    }
};

// ── a bare D3D12 frame loop that drives the raster through the PreviewExtension hooks ───────────────
struct Gpu {
    Com<IDXGIFactory4>             factory;
    Com<ID3D12Device>              device;
    Com<ID3D12CommandQueue>        queue;
    Com<ID3D12CommandAllocator>    allocator;
    Com<ID3D12GraphicsCommandList> list;
    Com<ID3D12DescriptorHeap>      heap;
    Com<ID3D12Fence>               fence;
    render::DescriptorAlloc        descriptors;
    u64                            next_fence{1};
    std::vector<std::pair<Com<ID3D12Pageable>, u64>> retired;
    bool                           hardware{}, dred_on{};

    bool create(bool on_hardware) {
        hardware = on_hardware;
        Com<ID3D12Debug> debug;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(debug.put())))) debug->EnableDebugLayer();
        Com<ID3D12DeviceRemovedExtendedDataSettings> dred;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(dred.put())))) {
            dred->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
            dred->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
            dred_on = true;
        }
        if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(factory.put())))) return false;
        const HRESULT hr = hardware ? D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(device.put()))
                                    : static_cast<HRESULT>(render::create_warp_device(factory.get(), device.put()));
        if (FAILED(hr)) return false;
        const D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0};
        const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, render::kExtensionDescriptors,
                                            D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
        if (FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(queue.put())))
            || FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(allocator.put())))
            || FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.get(), nullptr, IID_PPV_ARGS(list.put())))
            || FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(heap.put())))
            || FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.put()))))
            return false;
        list->Close();
        descriptors = {device.get(), heap->GetCPUDescriptorHandleForHeapStart(), heap->GetGPUDescriptorHandleForHeapStart(),
                       device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV), render::kExtensionDescriptors, 1};
        return true;
    }

    template <class Record>
    bool submit(Record&& record) {
        allocator->Reset();
        list->Reset(allocator.get(), nullptr);
        ID3D12DescriptorHeap* heaps[]{heap.get()};
        list->SetDescriptorHeaps(1, heaps);
        record(list.get());
        if (FAILED(list->Close())) return false;
        ID3D12CommandList* lists[]{list.get()};
        queue->ExecuteCommandLists(1, lists);
        const u64 value = next_fence++;
        queue->Signal(fence.get(), value);
        if (fence->GetCompletedValue() < value) {
            HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            fence->SetEventOnCompletion(value, done);
            WaitForSingleObject(done, INFINITE);
            CloseHandle(done);
        }
        std::erase_if(retired, [&](const auto& r) { return r.second <= fence->GetCompletedValue(); });
        return device->GetDeviceRemovedReason() == S_OK;
    }

    render::FrameCtx ctx(ID3D12GraphicsCommandList* cl, bool game_view = false) {
        render::FrameCtx c;
        c.cl = cl;
        c.frame_fence = next_fence;
        c.game_view = game_view;
        c.game_ui = true;
        c.view = c.view_proj = render::mat4_identity();
        c.retire = [this](Com<ID3D12Pageable> p) { retired.emplace_back(std::move(p), next_fence); };
        c.descriptors = &descriptors;
        return c;
    }

    bool frame(render::PreviewExtension& raster, bool game_view = false) {
        return submit([&](ID3D12GraphicsCommandList* cl) {
            render::FrameCtx c = ctx(cl, game_view);
            raster.upload(c);
            raster.pre_scene(c);
        });
    }

    // Mip 0 of a canvas RT (PIXEL_SHADER_RESOURCE between frames), RGBA8 sRGB-encoded.
    std::vector<u8> read(ID3D12Resource* rt) {
        const D3D12_RESOURCE_DESC desc = rt->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout{};
        UINT   rows = 0;
        UINT64 row_bytes = 0, total = 0;
        device->GetCopyableFootprints(&desc, 0, 1, 0, &layout, &rows, &row_bytes, &total);
        const D3D12_HEAP_PROPERTIES readback{D3D12_HEAP_TYPE_READBACK};
        D3D12_RESOURCE_DESC buf{};
        buf.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        buf.Width = total;
        buf.Height = buf.DepthOrArraySize = buf.MipLevels = 1;
        buf.SampleDesc.Count = 1;
        buf.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        Com<ID3D12Resource> staging;
        if (FAILED(device->CreateCommittedResource(&readback, D3D12_HEAP_FLAG_NONE, &buf, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                   IID_PPV_ARGS(staging.put()))))
            return {};
        submit([&](ID3D12GraphicsCommandList* cl) {
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition = {rt, 0, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE};
            cl->ResourceBarrier(1, &b);
            D3D12_TEXTURE_COPY_LOCATION dst{staging.get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
            dst.PlacedFootprint = layout;
            D3D12_TEXTURE_COPY_LOCATION src{rt, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
            cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
            std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            cl->ResourceBarrier(1, &b);
        });
        std::vector<u8> out(static_cast<std::size_t>(desc.Width) * desc.Height * 4);
        u8* mapped = nullptr;
        staging->Map(0, nullptr, reinterpret_cast<void**>(&mapped));
        for (UINT y = 0; y < rows; ++y) std::memcpy(&out[y * desc.Width * 4], mapped + y * layout.Footprint.RowPitch, desc.Width * 4);
        staging->Unmap(0, nullptr);
        return out;
    }

    u32 debug_errors() {
        Com<ID3D12InfoQueue> info;
        if (FAILED(device->QueryInterface(IID_PPV_ARGS(info.put())))) return 0;
        u32 errors = 0;
        for (UINT64 i = 0, n = info->GetNumStoredMessages(); i < n; ++i) {
            SIZE_T size = 0;
            info->GetMessage(i, nullptr, &size);
            std::vector<u8> bytes(size);
            auto* m = reinterpret_cast<D3D12_MESSAGE*>(bytes.data());
            info->GetMessage(i, m, &size);
            if (m->Severity == D3D12_MESSAGE_SEVERITY_ERROR || m->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION) {
                if (errors < 10) std::printf("      debug layer: %.*s\n", static_cast<int>(m->DescriptionByteLength), m->pDescription);
                ++errors;
            }
        }
        info->ClearStoredMessages();
        return errors;
    }
};

render::CapturedFrame as_frame(u32 w, u32 h, std::vector<u8> rgba) {
    render::CapturedFrame f;
    f.width = w;
    f.height = h;
    f.rgba = std::move(rgba);
    return f;
}

// ── CPU texels for the reference, from the same files the raster loads ───────────────────────────────
std::map<u64, render::TexelImage> reference_texels(Corpus& corpus, const CanvasQuads& q) {
    std::map<u64, render::TexelImage> out;
    for (const u64 symbol : q.textures) {
        if (symbol == 0 || out.contains(symbol)) continue;
        render::MaterialSources sources;
        sources.textures = &corpus.textures;
        sources.stream_mips = true;
        sources.full_chain = true;
        render::MaterialScene scene;
        const std::vector<u32> slot = render::load_textures(std::span<const u64>(&symbol, 1), sources, scene);
        if (slot.empty() || slot[0] == render::MaterialScene::kNoTexture) continue;
        const render::TextureUpload& t = scene.textures[slot[0]];
        render::TexelImage img{t.width, t.height, t.srgb, std::vector<u8>(static_cast<std::size_t>(t.width) * t.height * 4)};
        const u8* src = t.texels.data();
        const std::size_t n = static_cast<std::size_t>(t.width) * t.height;
        switch (t.dxgi_format) {
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: std::memcpy(img.rgba.data(), src, n * 4); break;
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
            for (std::size_t i = 0; i < n; ++i) img.rgba[i * 4 + 0] = src[i * 4 + 2], img.rgba[i * 4 + 1] = src[i * 4 + 1], img.rgba[i * 4 + 2] = src[i * 4], img.rgba[i * 4 + 3] = src[i * 4 + 3];
            break;
        case DXGI_FORMAT_R8_UNORM:
        case DXGI_FORMAT_A8_UNORM:
            for (std::size_t i = 0; i < n; ++i) std::memset(&img.rgba[i * 4], src[i], 4);
            break;
        case DXGI_FORMAT_BC4_UNORM:
        case DXGI_FORMAT_BC7_UNORM:
        case DXGI_FORMAT_BC7_UNORM_SRGB: {
            const bool bc4 = t.dxgi_format == DXGI_FORMAT_BC4_UNORM;
            const u32  bw = (t.width + 3) / 4, bh = (t.height + 3) / 4;
            for (u32 by = 0; by < bh; ++by)
                for (u32 bx = 0; bx < bw; ++bx) {
                    u8 rgba[64];
                    if (bc4) {
                        f32 v[16];
                        codecs::decode_bc4_unorm_block(src + (by * bw + bx) * 8, v);
                        for (int k = 0; k < 16; ++k) std::memset(&rgba[k * 4], static_cast<u8>(std::clamp(v[k], 0.f, 1.f) * 255.f + 0.5f), 4);
                    } else {
                        bakes::decode_bc7_block(src + (by * bw + bx) * 16, rgba);
                    }
                    for (u32 k = 0; k < 16; ++k) {
                        const u32 x = bx * 4 + k % 4, y = by * 4 + k / 4;
                        if (x < t.width && y < t.height) std::memcpy(&img.rgba[(static_cast<std::size_t>(y) * t.width + x) * 4], &rgba[k * 4], 4);
                    }
                }
            break;
        }
        default:
            std::printf("      reference: texture %s format %u has no CPU decoder here; it samples white\n", hex(symbol).c_str(), t.dxgi_format);
            continue;
        }
        out.emplace(symbol, std::move(img));
    }
    return out;
}

void print_textures(Corpus& corpus, const CanvasQuads& q) {
    for (const u64 symbol : q.textures) {
        render::TextureBlobs blobs;
        if (symbol == 0) continue;
        render::MaterialSources sources;
        sources.textures = &corpus.textures;
        sources.stream_mips = true;
        sources.full_chain = true;
        render::MaterialScene scene;
        const std::vector<u32> slot = render::load_textures(std::span<const u64>(&symbol, 1), sources, scene);
        if (slot.empty() || slot[0] == render::MaterialScene::kNoTexture) {
            std::printf("      texture %s: not loaded (%s)\n", hex(symbol).c_str(), scene.diagnostics.empty() ? "absent" : scene.diagnostics.back().message.c_str());
            continue;
        }
        const render::TextureUpload& t = scene.textures[slot[0]];
        std::printf("      texture %s: %ux%u format %u, %zu mips, streamed %d\n", hex(symbol).c_str(), t.width, t.height, t.dxgi_format,
                    t.levels.size(), t.streamed ? 1 : 0);
    }
}

// U2's glyph boxes are tight bitmaps: in the atlas a size names, each box holds ink that reaches its edges and
// nothing outside it. A glyph table paired with another size's atlas lands its boxes on other glyphs.
void glyph_box_checks(Corpus& corpus) {
    u32 sizes = 0, tight_sizes = 0;
    for (const auto& [key, font] : corpus.fonts)
        for (const codecs::TtSize& size : font.sizes) {
            CanvasQuads one;
            one.textures = {size.atlas};
            const std::map<u64, render::TexelImage> texels = reference_texels(corpus, one);
            const auto it = texels.find(size.atlas);
            if (it == texels.end() || size.primary != 0) continue;   // the primary atlas is MSDF (no tight boxes)
            const render::TexelImage& img = it->second;
            const auto ink = [&](i32 x, i32 y) {
                return x >= 0 && y >= 0 && x < static_cast<i32>(img.width) && y < static_cast<i32>(img.height)
                    && img.rgba[(static_cast<std::size_t>(y) * img.width + static_cast<std::size_t>(x)) * 4] >= 96;
            };
            u32 glyphs = 0, tight = 0;
            for (const codecs::TtGlyph& g : size.glyphs) {
                if (g.size[0] < 3 || g.size[1] < 3 || g.codepoint == ' ') continue;
                ++glyphs;
                const i32 x0 = g.atlas_pos[0], y0 = g.atlas_pos[1], x1 = x0 + g.size[0], y1 = y0 + g.size[1];
                bool left = false, right = false, top = false, bottom = false, outside = false;
                for (i32 y = y0; y < y1; ++y) left = left || ink(x0, y) || ink(x0 + 1, y), right = right || ink(x1 - 1, y) || ink(x1 - 2, y);
                for (i32 x = x0; x < x1; ++x) top = top || ink(x, y0) || ink(x, y0 + 1), bottom = bottom || ink(x, y1 - 1) || ink(x, y1 - 2);
                for (i32 y = y0 - 1; y <= y1; ++y) outside = outside || ink(x0 - 2, y) || ink(x1 + 1, y);
                tight += left && right && top && bottom && !outside;
            }
            ++sizes;
            tight_sizes += glyphs > 0 && tight * 10 >= glyphs * 9;
            std::printf("      font %s size %u: %u of %u glyph boxes tight on atlas %s\n", hex(key).c_str(), size.pixel_size, tight, glyphs,
                        hex(size.atlas).c_str());
        }
    check(sizes > 0 && tight_sizes == sizes, "glyph boxes sit on their own atlas's ink (" + std::to_string(tight_sizes) + "/" + std::to_string(sizes) + " bitmap sizes)");
}

// ── the pool (CPU) ──────────────────────────────────────────────────────────────────────────────────
void pool_checks() {
    render::CanvasPool pool;
    pool.set_enforced(g_mutant != "budget-off");
    pool.reset(40);
    u64  peak = 0;
    bool first_halving_was_largest = true, saw_halving = false;
    for (std::size_t i = 0; i < 40; ++i) {
        render::CanvasPool::Entry& e = pool.at(i);
        e.width = e.height = 2048;
        e.last_visible = i;
        std::vector<std::size_t> released;
        u64 largest_before = 0;
        for (std::size_t j = 0; j < i; ++j) largest_before = std::max<u64>(largest_before, render::canvas_rt_bytes(pool.at(j).rt_w, pool.at(j).rt_h) * (pool.at(j).rt_w != 0));
        pool.reserve(i, released);
        if (!saw_halving && !released.empty()) {
            saw_halving = true;
            const render::CanvasPool::Entry& h = pool.at(released.front());
            first_halving_was_largest = !h.evicted && render::canvas_rt_bytes(2048, 2048) == largest_before && h.rt_w == 1024;
        }
        peak = std::max(peak, pool.used());
    }
    std::size_t evicted = 0, at_floor = 0;
    for (std::size_t i = 0; i < 40; ++i) {
        evicted += pool.at(i).evicted;
        at_floor += pool.at(i).rt_w == render::kCanvasMinSide;
    }
    std::printf("      40 canvases at 2048^2: peak %.1f MB, %zu at the 512 floor, %zu evicted\n", peak / 1048576.0, at_floor, evicted);
    check(peak <= render::kCanvasBudgetBytes, "the pool stays within 96 MB (40 canvases at 2048^2)");
    check(saw_halving && first_halving_was_largest, "the first downscale halves the largest RT (2048 -> 1024)");
    check(evicted == 0, "40 canvases fit by downscaling alone");

    pool.reset(120);
    for (std::size_t i = 0; i < 120; ++i) {
        pool.at(i).width = pool.at(i).height = 2048;
        pool.at(i).last_visible = 1000 + i;
        std::vector<std::size_t> released;
        pool.reserve(i, released);
        peak = std::max(peak, pool.used());
    }
    std::size_t first_kept = 120;
    evicted = 0;
    bool lru = true;
    for (std::size_t i = 0; i < 120; ++i) {
        if (pool.at(i).evicted) {
            ++evicted;
            lru = lru && first_kept == 120;   // every evicted canvas is older than every kept one
        } else if (first_kept == 120) {
            first_kept = i;
        }
    }
    std::printf("      120 canvases: %zu evicted, used %.1f MB\n", evicted, pool.used() / 1048576.0);
    check(g_mutant == "budget-off" || (evicted > 0 && lru), "past the floor the least recently visible RTs are evicted (OverBudget)");
    check(pool.used() <= render::kCanvasBudgetBytes, "the pool stays within 96 MB (120 canvases)");
}

// ── GPU ────────────────────────────────────────────────────────────────────────────────────────────
struct Compare { double mae{}; double iou{}; std::size_t covered{}; };

Compare compare(const std::vector<u8>& gpu, const std::vector<u8>& ref) {
    Compare c;
    if (gpu.size() != ref.size() || gpu.empty()) return {255.0, 0.0, 0};
    u64 diff = 0, inter = 0, uni = 0;
    for (std::size_t i = 0; i < gpu.size(); ++i) diff += static_cast<u64>(std::abs(gpu[i] - ref[i]));
    for (std::size_t i = 3; i < gpu.size(); i += 4) {
        const bool a = gpu[i] >= 128, b = ref[i] >= 128;
        inter += a && b;
        uni += a || b;
        c.covered += a;
    }
    c.mae = static_cast<double>(diff) / static_cast<double>(gpu.size());
    c.iou = uni == 0 ? 1.0 : static_cast<double>(inter) / static_cast<double>(uni);
    return c;
}

// Text quads whose every pixel is fully covered are white boxes; glyphs leave most of their box empty.
// Judged only where nothing but text draws (`beneath`: the canvas without its text batches): a glyph on an opaque
// panel is opaque whether it draws a glyph or a box.
double glyph_box_fill(const CanvasQuads& q, const std::vector<u8>& rgba, const std::vector<u8>& beneath) {
    u64 inside = 0, opaque = 0;
    for (const CanvasBatch& b : q.batches) {
        if (b.program == render::gui::GuiPixelProgram::Sprite) continue;
        for (u32 k = b.first; k < b.first + b.count; ++k) {
            const auto& a = q.quads[k].corners[0];
            const auto& c = q.quads[k].corners[2];
            const i32 x0 = static_cast<i32>(std::ceil(std::min(a.position[0], c.position[0]))), x1 = static_cast<i32>(std::max(a.position[0], c.position[0]));
            const i32 y0 = static_cast<i32>(std::ceil(std::min(a.position[1], c.position[1]))), y1 = static_cast<i32>(std::max(a.position[1], c.position[1]));
            for (i32 y = std::max(0, y0); y < std::min<i32>(y1, static_cast<i32>(q.height)); ++y)
                for (i32 x = std::max(0, x0); x < std::min<i32>(x1, static_cast<i32>(q.width)); ++x) {
                    const std::size_t alpha = (static_cast<std::size_t>(y) * q.width + x) * 4 + 3;
                    if (beneath[alpha] >= 5) continue;
                    ++inside;
                    opaque += rgba[alpha] >= 250;
                }
        }
    }
    return inside == 0 ? 1.0 : static_cast<double>(opaque) / static_cast<double>(inside);
}

std::vector<u64> reference_picks(const Corpus& corpus) {
    std::vector<u64> picks{kScoreboard, kWorldTextStrip, static_cast<u64>(rad_hash("mp_score_blue")), static_cast<u64>(rad_hash("mp_score_red"))};
    for (const auto& [key, c] : corpus.canvases)
        if (picks.size() < 5 && std::find(picks.begin(), picks.end(), key) == picks.end()
            && std::any_of(c.prims.begin(), c.prims.end(), [](const codecs::UiPrimitive& p) { return p.type == static_cast<u32>(codecs::UiPrimType::Sprite); })
            && c.width * c.height <= 1024u * 1024u)
            picks.push_back(key);
    return picks;
}

std::shared_ptr<render::CanvasSet> set_of(const std::vector<std::shared_ptr<const CanvasQuads>>& quads) {
    auto set = std::make_shared<render::CanvasSet>();
    for (u32 i = 0; i < quads.size(); ++i) {
        set->canvases.push_back(quads[i]);
        set->reasons.push_back(render::PlateReason::Count);
        render::CanvasDraw d;
        d.canvas = i;
        d.mode = render::CanvasDrawMode::Override;
        set->draws.push_back(d);
    }
    return set;
}

bool render_all(Gpu& gpu, render::PreviewExtension& ext, render::CanvasRaster& raster, std::size_t count, u32 max_frames) {
    for (u32 f = 0; f < max_frames; ++f) {
        if (!gpu.frame(ext)) return false;
        bool done = true;
        for (std::size_t i = 0; i < count; ++i) {
            const render::CanvasStatus s = raster.status_at(i);
            done = done && (s.state == render::CanvasStatus::State::Ready || s.state == render::CanvasStatus::State::Partial
                            || s.state == render::CanvasStatus::State::Plate);
        }
        if (done) return true;
    }
    return false;
}

// The Screen card's flat preview draws each element at its stored rect (canvas_editor.cpp draw_preview). Prints, per
// text element, how much of that rect the GPU render inks, and writes the render with the flat rects outlined.
void flat_preview_compare(u64 canvas, const CanvasQuads& q, const std::vector<u8>& rgba, const fs::path& out_dir) {
    const fs::path file = index_dir(test::corpus_dir() / "CUICanvasResourceWin10")[canvas];
    Result<codecs::CanvasDoc> doc = codecs::decode_canvas(read_file(file));
    if (!check(doc.ok() && doc.value().px_w > 0, hex(canvas) + ": the flat preview's canvas decodes")) return;
    const f32 sx = static_cast<f32>(q.width) / doc.value().px_w, sy = static_cast<f32>(q.height) / doc.value().px_h;
    std::vector<u8> overlay = rgba;
    u32 texts = 0, inked = 0;
    for (const codecs::CanvasElement& e : doc.value().elements) {
        std::array<f32, 4> r{};
        std::string text;
        for (const codecs::CanvasField& f : e.fields) {
            if (f.path == "rect" && f.width == 16) std::memcpy(r.data(), doc.value().bytes.data() + f.offset, 16);
            if (f.path == "text") text.assign(reinterpret_cast<const char*>(doc.value().bytes.data() + f.offset), strnlen(reinterpret_cast<const char*>(doc.value().bytes.data() + f.offset), f.width));
        }
        const i32 x0 = std::clamp(static_cast<i32>(r[0] * sx), 0, static_cast<i32>(q.width)), x1 = std::clamp(static_cast<i32>(r[2] * sx), 0, static_cast<i32>(q.width));
        const i32 y0 = std::clamp(static_cast<i32>(r[1] * sy), 0, static_cast<i32>(q.height)), y1 = std::clamp(static_cast<i32>(r[3] * sy), 0, static_cast<i32>(q.height));
        if (x1 <= x0 || y1 <= y0) continue;
        u64 ink = 0;
        for (i32 y = y0; y < y1; ++y)
            for (i32 x = x0; x < x1; ++x) ink += rgba[(static_cast<std::size_t>(y) * q.width + x) * 4 + 3] > 0;
        const bool is_text = e.kind_code == static_cast<u32>(codecs::UiPrimType::Text) && !text.empty();
        if (is_text) {
            ++texts;
            inked += ink > 0;
            std::printf("      flat %s text \"%s\": rect %d..%d x %d..%d, %.1f%% inked\n", hex(canvas).c_str(), text.c_str(), x0, x1, y0, y1,
                        100.0 * ink / (static_cast<double>(x1 - x0) * (y1 - y0)));
        }
        const u8 outline[4]{255, 200, 40, 255};
        for (i32 x = x0; x < x1; ++x)
            for (const i32 y : {y0, y1 - 1}) std::memcpy(&overlay[(static_cast<std::size_t>(y) * q.width + x) * 4], outline, 4);
        for (i32 y = y0; y < y1; ++y)
            for (const i32 x : {x0, x1 - 1}) std::memcpy(&overlay[(static_cast<std::size_t>(y) * q.width + x) * 4], outline, 4);
    }
    std::printf("      flat %s: %u of %u text elements ink their flat-preview rect\n", hex(canvas).c_str(), inked, texts);
    if (!out_dir.empty()) (void)ui::write_png_file(out_dir / ("flat_" + hex(canvas) + ".png"), as_frame(q.width, q.height, overlay));
}

// A canvas naming a texture the install does not hold renders the missing-texture checker and reports Partial.
bool drawn(const render::CanvasStatus& st) {
    return st.state == render::CanvasStatus::State::Ready || st.state == render::CanvasStatus::State::Partial;
}

// SCREENUI P2 (design §12.3): a canvas outside the bound set renders in a preview slot without the set being rebuilt,
// with the pixels the bound set draws for it, and survives the next set.
void preview_checks(Corpus& corpus, Gpu& gpu) {
    std::unique_ptr<render::PreviewExtension> ext = render::make_canvas_raster_for_device(gpu.device.get());
    render::CanvasRaster& raster = *render::as_canvas_raster(ext.get());
    raster.set_sources(corpus.sources());
    const std::vector<u64> picks = reference_picks(corpus);
    if (!check(picks.size() >= 2, "two reference canvases for the preview slots")) return;
    const std::shared_ptr<const CanvasQuads> bound = corpus.layout(picks[0]);
    const std::shared_ptr<const CanvasQuads> page = corpus.layout(picks[1]);
    if (!check(bound && page, "the preview canvases lay out")) return;
    canvas_raster_set(ext.get(), set_of({bound}));
    check(render_all(gpu, *ext, raster, 1, 8), "the bound canvas renders");
    const u64 sets = raster.stats().sets;
    const u64 rendered = raster.stats().canvases_rendered;

    const auto pump = [&](render::PreviewSlot slot) {
        for (u32 f = 0; f < 8; ++f) {
            if (!gpu.frame(*ext)) return false;
            if (drawn(raster.preview_status(slot))) return true;
        }
        return false;
    };
    raster.set_preview(render::PreviewSlot::Page, page, render::PlateReason::Count, picks[1]);
    const bool page_ready = pump(render::PreviewSlot::Page);
    check(raster.stats().sets == sets, "a preview renders without rebuilding the bound set (" + std::to_string(raster.stats().sets - sets) + " sets)");
    check(page_ready && raster.stats().canvases_rendered == rendered + 1, "a canvas outside the bound set renders once in the Page slot");
    check(drawn(raster.status_at(0)) && raster.stats().canvases_rendered == rendered + (page_ready ? 1 : 0), "the bound canvas keeps its RT");

    const u64 before_again = raster.stats().canvases_rendered;
    raster.set_preview(render::PreviewSlot::Page, page, render::PlateReason::Count, picks[1]);
    gpu.frame(*ext);
    gpu.frame(*ext);
    check(raster.stats().canvases_rendered == before_again, "setting the same preview every frame renders nothing more");

    raster.set_preview(render::PreviewSlot::Library, bound, render::PlateReason::Count, picks[0]);
    const bool library_ready = pump(render::PreviewSlot::Library);
    ID3D12Resource* library = raster.preview_resource(render::PreviewSlot::Library);
    if (check(library_ready && library != nullptr && raster.resource(0) != nullptr, "the Library slot renders beside the Page slot")) {
        const std::vector<u8> mine = gpu.read(library);
        const std::vector<u8> ref = gpu.read(raster.resource(0));
        check(!mine.empty() && mine == ref, "the Library slot draws the same pixels the bound set draws for that canvas");
    }

    const u64 before_set = raster.stats().canvases_rendered;
    canvas_raster_set(ext.get(), set_of({bound}));
    gpu.frame(*ext);
    check(drawn(raster.preview_status(render::PreviewSlot::Page)) && drawn(raster.preview_status(render::PreviewSlot::Library))
              && raster.stats().canvases_rendered == before_set,
          "a new bound set keeps both previews and their RTs");

    raster.set_preview(render::PreviewSlot::Page, nullptr, render::PlateReason::MissingAsset, 1);
    gpu.frame(*ext);
    const render::CanvasStatus plate = raster.preview_status(render::PreviewSlot::Page);
    check(plate.state == render::CanvasStatus::State::Plate && plate.reason == render::PlateReason::MissingAsset
              && raster.preview_resource(render::PreviewSlot::Page) != nullptr,
          "a preview with no layout shows its plate");
    raster.clear_preview(render::PreviewSlot::Page);
    check(raster.preview_status(render::PreviewSlot::Page).state == render::CanvasStatus::State::None
              && raster.preview_resource(render::PreviewSlot::Page) == nullptr,
          "a cleared preview slot holds nothing");

    // More bound canvases than one descriptor region holds, none drawn yet (lobby_b2 binds about 100).
    canvas_raster_set(ext.get(), set_of(std::vector<std::shared_ptr<const CanvasQuads>>(120, bound)));
    raster.set_preview(render::PreviewSlot::Page, page, render::PlateReason::Count, picks[1]);
    check(pump(render::PreviewSlot::Page), "with 120 canvases bound the Page slot still renders");
    raster.clear_preview(render::PreviewSlot::Page);

    render::FrameCtx idle = gpu.ctx(nullptr);
    ext->release_all(idle);
    canvas_raster_set(ext.get(), set_of({}));
    gpu.frame(*ext);
    gpu.frame(*ext);
}

void missing_texture_checks(Gpu& gpu, Corpus& corpus, const fs::path& out_dir) {
    std::unique_ptr<render::PreviewExtension> ext = render::make_canvas_raster_for_device(gpu.device.get());
    render::CanvasRaster& raster = *render::as_canvas_raster(ext.get());
    raster.set_sources(corpus.sources());
    auto q = std::make_shared<CanvasQuads>();
    q->canvas = 0x0123456789ABCDEFull;
    q->width = q->height = 64;
    const f32 rect[4]{0.f, 0.f, 64.f, 64.f}, uv[4]{0.f, 0.f, 1.f, 1.f}, white[4]{1.f, 1.f, 1.f, 1.f};
    q->quads.push_back(render::gui::make_gui_quad(rect, uv, render::gui::pack_gui_color(white), 0.f));
    q->textures.push_back(0xD15EA5E0D15EA5E0ull);
    q->batches.push_back({0, 1, 0, render::gui::GuiPixelProgram::Sprite, 0.f, 0.f, 0.f});
    canvas_raster_set(ext.get(), set_of({q}));
    const bool rendered = render_all(gpu, *ext, raster, 1, 8);
    const render::CanvasStatus st = raster.status_at(0);
    check(rendered && st.state == render::CanvasStatus::State::Partial, "a canvas with a missing texture renders and reports Partial");
    if (!rendered) return;
    const std::vector<u8> mine = gpu.read(raster.resource(0));
    std::size_t magenta = 0, white_px = 0, mip0 = std::size_t{64} * 64;
    for (std::size_t i = 0; i < mip0 && i * 4 + 3 < mine.size(); ++i) {
        const u8* p = &mine[i * 4];
        magenta += p[0] > 200 && p[1] < 60 && p[2] > 200 && p[3] > 200;
        white_px += p[0] > 200 && p[1] > 200 && p[2] > 200;
    }
    std::printf("      missing texture: %zu magenta px, %zu white px of %zu\n", magenta, white_px, mip0);
    check(magenta > mip0 / 4 && white_px == 0, "a missing texture shows the missing-texture checker, not white or blank");
    if (!out_dir.empty()) (void)ui::write_png_file(out_dir / "missing_texture.png", as_frame(64, 64, std::vector<u8>(mine.begin(), mine.begin() + mip0 * 4)));
    render::FrameCtx idle = gpu.ctx(nullptr);
    ext->release_all(idle);
    canvas_raster_set(ext.get(), set_of({}));
    gpu.frame(*ext);
    gpu.frame(*ext);
}

// Guards: every map's screen textures stayed on the card until the editor closed.
void texture_limit_checks(Gpu& gpu, Corpus& corpus) {
    std::unique_ptr<render::PreviewExtension> ext = render::make_canvas_raster_for_device(gpu.device.get());
    render::CanvasRaster& raster = *render::as_canvas_raster(ext.get());
    raster.set_sources(corpus.sources());
    const std::vector<u64> picks = reference_picks(corpus);
    const std::shared_ptr<const CanvasQuads> first = picks.empty() ? nullptr : corpus.layout(picks[0]);
    if (!check(first != nullptr, "a reference canvas for the texture limit")) return;
    canvas_raster_set(ext.get(), set_of({first}));
    if (!check(render_all(gpu, *ext, raster, 1, 8), "the first canvas renders")) return;
    const std::vector<u8> before = gpu.read(raster.resource(0));
    const u64             first_bytes = raster.stats().texture_bytes;

    for (auto c = corpus.canvases.begin(); c != corpus.canvases.end() && raster.stats().texture_bytes <= render::kCanvasTextureKeepBytes; ++c) {
        const std::shared_ptr<const CanvasQuads> q = corpus.layout(c->first);
        if (!q) continue;
        canvas_raster_set(ext.get(), set_of({q}));
        if (!check(render_all(gpu, *ext, raster, 1, 16), "canvas " + hex(c->first) + " renders")) return;
    }
    const u64 most = raster.stats().texture_bytes;
    check(most > render::kCanvasTextureKeepBytes, "the game's canvases name more textures than the limit keeps (" + std::to_string(most >> 20) + " MB)");
    canvas_raster_set(ext.get(), set_of({first}));
    check(raster.stats().texture_bytes <= first_bytes, "past the limit a new set keeps only its own textures (" + std::to_string(raster.stats().texture_bytes >> 20) + " MB)");
    check(render_all(gpu, *ext, raster, 1, 8) && raster.stats().texture_bytes == first_bytes && gpu.read(raster.resource(0)) == before,
          "the first canvas draws the same pixels again");
    render::FrameCtx idle = gpu.ctx(nullptr);
    ext->release_all(idle);
    canvas_raster_set(ext.get(), set_of({}));
    gpu.frame(*ext);
    gpu.frame(*ext);
}

void gpu_checks(Corpus& corpus, Gpu& gpu, const fs::path& out_dir) {
    std::unique_ptr<render::PreviewExtension> ext = render::make_canvas_raster_for_device(gpu.device.get());
    render::CanvasRaster& raster = *render::as_canvas_raster(ext.get());
    raster.set_sources(corpus.sources());

    const std::vector<u64> picks = reference_picks(corpus);
    std::vector<std::shared_ptr<const CanvasQuads>> quads;
    for (const u64 key : picks) quads.push_back(corpus.layout(key));
    check(quads.size() == 5 && std::all_of(quads.begin(), quads.end(), [](const auto& q) { return q != nullptr; }), "5 reference canvases lay out");
    if (std::any_of(quads.begin(), quads.end(), [](const auto& q) { return q == nullptr; })) return;
    print_textures(corpus, *quads[0]);

    canvas_raster_set(ext.get(), set_of(quads));
    const bool rendered = render_all(gpu, *ext, raster, quads.size(), 8);
    check(rendered, "the shipped GUI DXIL renders all 5 canvases (root signature from RTS0, PSOs created, no device removal)");
    check(raster.stats().canvases_rendered == 5, "each canvas rendered once (" + std::to_string(raster.stats().canvases_rendered) + ")");
    check(raster.stats().pipelines_created >= 2, "game GUI pipelines created: " + std::to_string(raster.stats().pipelines_created));
    const u64 before = raster.stats().canvases_rendered;
    gpu.frame(*ext);
    gpu.frame(*ext);
    check(raster.stats().canvases_rendered == before, "a rendered canvas is not rendered again");
    if (!rendered) return;

    for (std::size_t i = 0; i < quads.size(); ++i) {
        const CanvasQuads& q = *quads[i];
        const std::vector<u8> mine = gpu.read(raster.resource(i));
        const std::map<u64, render::TexelImage> texels = reference_texels(corpus, q);
        render::CanvasTexels lookup;
        lookup.texture = [&](u64 s) { const auto it = texels.find(s); return it == texels.end() ? nullptr : &it->second; };
        const std::vector<u8> ref = render::rasterize_canvas_reference(q, lookup);
        const Compare c = compare(mine, ref);
        const bool text = std::any_of(q.batches.begin(), q.batches.end(), [](const CanvasBatch& b) { return b.program != render::gui::GuiPixelProgram::Sprite; });
        std::printf("      %s %ux%u: %zu quads, MAE %.2f/255, coverage IoU %.3f, %zu covered px%s\n", hex(picks[i]).c_str(), q.width, q.height,
                    q.quads.size(), c.mae, c.iou, c.covered, text ? " (text)" : "");
        check(c.covered > 0, hex(picks[i]) + " covers pixels");
        check(c.mae <= 3.0, hex(picks[i]) + ": MAE against the reference <= 3/255");
        if (text) check(c.iou >= 0.9, hex(picks[i]) + ": text coverage IoU against the reference >= 0.9");
        if (i < 4) flat_preview_compare(picks[i], q, mine, out_dir);
        if (!out_dir.empty()) {
            (void)ui::write_png_file(out_dir / ("gpu_" + hex(picks[i]) + ".png"), as_frame(q.width, q.height, mine));
            (void)ui::write_png_file(out_dir / ("ref_" + hex(picks[i]) + ".png"), as_frame(q.width, q.height, ref));
        }
        if (picks[i] == kScoreboard && !out_dir.empty())
            for (const auto& [symbol, img] : texels) {
                render::CapturedFrame f = as_frame(img.width, img.height, img.rgba);
                for (std::size_t k = 3; k < f.rgba.size(); k += 4) f.rgba[k] = 255;
                (void)ui::write_png_file(out_dir / ("texture_" + hex(symbol) + ".png"), f);
            }
        if (picks[i] == kScoreboard) {
            for (const auto& [key, font] : corpus.fonts)
                for (const codecs::TtSize& size : font.sizes)
                    if (const codecs::TtGlyph* g = codecs::glyph(size, 'O'))
                        std::printf("      font %s size %u px, atlas %s, primary %u: 'O' at (%u, %u) size %ux%u slice %d, advance 'A' %u ' ' %u\n", hex(key).c_str(), size.pixel_size,
                                    hex(size.atlas).c_str(), size.primary, g->atlas_pos[0], g->atlas_pos[1], g->size[0], g->size[1],
                                    *reinterpret_cast<const i32*>(g->unnamed.data() + 24), codecs::glyph(size, 'A') ? codecs::glyph(size, 'A')->advance : 0u,
                                    codecs::glyph(size, ' ') ? codecs::glyph(size, ' ')->advance : 0u);
            CanvasQuads under = q;
            for (CanvasBatch& b : under.batches)
                if (b.program != render::gui::GuiPixelProgram::Sprite) b.count = 0;
            const double fill = glyph_box_fill(q, mine, render::rasterize_canvas_reference(under, lookup));
            std::printf("      scoreboard glyph boxes fully opaque: %.1f%%\n", fill * 100.0);
            check(fill < 0.7, "scoreboard text draws glyphs, not boxes");
        }
    }

    // Halving retires the old RT through the fence; the over-budget plate.
    const u64 retired_before = raster.stats().retired;
    std::vector<std::shared_ptr<const CanvasQuads>> big;
    for (u32 i = 0; i < 5; ++i) {
        auto q = std::make_shared<CanvasQuads>();
        q->canvas = 0xB16000 + i;
        q->width = q->height = 2048;
        const f32 rect[4]{0.f, 0.f, 2048.f, 2048.f}, uv[4]{0.f, 0.f, 1.f, 1.f};
        const f32 rgba[4]{0.2f * static_cast<f32>(i), 0.5f, 1.f, 1.f};
        q->quads.push_back(render::gui::make_gui_quad(rect, uv, render::gui::pack_gui_color(rgba), 0.f));
        q->textures.push_back(0);
        q->batches.push_back({0, 1, 0, render::gui::GuiPixelProgram::Sprite, 0.f, 0.f, 0.f});
        big.push_back(q);
    }
    canvas_raster_set(ext.get(), set_of(big));
    render_all(gpu, *ext, raster, big.size(), 12);
    u32 halved = 0;
    for (std::size_t i = 0; i < big.size(); ++i) halved += raster.pool().at(i).rt_w < 2048;
    std::printf("      5 canvases at 2048^2: pool %.1f MB, %u halved, %llu retired\n", raster.pool().used() / 1048576.0, halved,
                static_cast<unsigned long long>(raster.stats().retired - retired_before));
    check(raster.pool().used() <= render::kCanvasBudgetBytes && halved > 0, "5 RTs at 2048^2 fit 96 MB by halving");
    check(raster.stats().retired > retired_before, "replaced RTs are retired through the frame fence");

    render::FrameCtx idle = gpu.ctx(nullptr);
    ext->release_all(idle);
    check(raster.status_at(0).state == render::CanvasStatus::State::Pending, "after release_all a canvas is queued again");
    canvas_raster_set(ext.get(), set_of({}));
    gpu.frame(*ext);
    gpu.frame(*ext);
    check(gpu.retired.empty(), "every retired object is freed once its fence completes (" + std::to_string(gpu.retired.size()) + " left)");
}

// §10: every corpus canvas once, debug layer and DRED on, then teardown through the fence.
void smoke(Corpus& corpus, Gpu& gpu) {
    std::unique_ptr<render::PreviewExtension> ext = render::make_canvas_raster_for_device(gpu.device.get());
    render::CanvasRaster& raster = *render::as_canvas_raster(ext.get());
    raster.set_sources(corpus.sources());
    std::vector<std::shared_ptr<const CanvasQuads>> all;
    for (const auto& [key, c] : corpus.canvases)
        if (auto q = corpus.layout(key)) all.push_back(q);
    u64  rendered = 0;
    bool alive = true;
    for (std::size_t first = 0; first < all.size() && alive; first += 8) {
        std::vector<std::shared_ptr<const CanvasQuads>> chunk(all.begin() + static_cast<std::ptrdiff_t>(first),
                                                              all.begin() + static_cast<std::ptrdiff_t>(std::min(all.size(), first + 8)));
        canvas_raster_set(ext.get(), set_of(chunk));
        alive = render_all(gpu, *ext, raster, chunk.size(), 16);
    }
    rendered = raster.stats().canvases_rendered;
    std::printf("      %s: %llu of %zu canvases rendered, %llu quads, %llu PSOs\n", gpu.hardware ? "hardware" : "WARP",
                static_cast<unsigned long long>(rendered), all.size(), static_cast<unsigned long long>(raster.stats().quads_drawn),
                static_cast<unsigned long long>(raster.stats().pipelines_created));
    render::FrameCtx idle = gpu.ctx(nullptr);
    ext->release_all(idle);
    gpu.frame(*ext);
    gpu.frame(*ext);
    const HRESULT removed = gpu.device->GetDeviceRemovedReason();
    check(alive && removed == S_OK, "smoke: no device removal");
    check(rendered == all.size(), "smoke: every laid-out corpus canvas rendered once (" + std::to_string(rendered) + "/" + std::to_string(all.size()) + ")");
    const u32 errors = gpu.debug_errors();
    check(errors == 0, "smoke: zero debug-layer errors (" + std::to_string(errors) + ")");
    // DRED hands out breadcrumbs only after a removal; on a live device the API says so, and that is the pass.
    Com<ID3D12DeviceRemovedExtendedData> dred;
    bool breadcrumbs = false;
    if (gpu.dred_on && SUCCEEDED(gpu.device->QueryInterface(IID_PPV_ARGS(dred.put())))) {
        D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT out{};
        const HRESULT got = dred->GetAutoBreadcrumbsOutput(&out);
        breadcrumbs = got == DXGI_ERROR_NOT_CURRENTLY_AVAILABLE && removed == S_OK;
        if (SUCCEEDED(got)) {
            breadcrumbs = true;
            for (const D3D12_AUTO_BREADCRUMB_NODE* n = out.pHeadAutoBreadcrumbNode; n != nullptr; n = n->pNext)
                breadcrumbs = breadcrumbs && (n->pLastBreadcrumbValue == nullptr || *n->pLastBreadcrumbValue == n->BreadcrumbCount);
        }
        std::printf("      DRED on; breadcrumbs: %s\n", got == DXGI_ERROR_NOT_CURRENTLY_AVAILABLE ? "none (no removal)" : (SUCCEEDED(got) ? "read" : "error"));
    }
    check(breadcrumbs, "smoke: DRED on, breadcrumbs complete (none outstanding without a removal)");
    check(gpu.retired.empty(), "smoke: every RT retired through the fence at teardown");
}

// ── the level in a preview: Override canvases on their target meshes ────────────────────────────────
class ShowCanvas final : public render::PreviewExtension {
public:
    render::CanvasRaster*       raster{};
    std::map<u64, std::size_t>  by_texture;   // replaced texture symbol -> set index
    u32                         remapped{};
    bool remap_texture(u32, u32, u64 symbol, D3D12_GPU_DESCRIPTOR_HANDLE& out) override {
        const auto it = by_texture.find(symbol);
        if (raster == nullptr || it == by_texture.end()) return false;
        out.ptr = raster->srv(it->second);
        remapped += out.ptr != 0;
        return out.ptr != 0;
    }
};

void viewport(Corpus& corpus, const std::string& level, const fs::path& out_dir) {
    auto created = render::PreviewRenderer::create(render::PreviewOptions{});
    if (!check(created.ok(), "renderer created")) return;
    render::PreviewRenderer& renderer = *created.value();
    render::CanvasRaster*    raster = render::canvas_raster_of(renderer);
    if (!check(raster != nullptr, "the preview made and registered its canvas raster")) return;
    raster->set_sources(corpus.sources());

    ui::EditorSession session;
    session.load_names(fs::path(ECHO_SOURCE_DIR) / "recon/name_recovery/symbol_pool.txt");
    session.add_level_roster(fs::path(ECHO_SOURCE_DIR) / "recon/name_recovery/level_names.json");
    std::unique_ptr<ui::ViewportAssets> assets;
    bool opened = session.open_stock_level(test::corpus_dir(), level).ok();
    if (opened) {
        renderer.set_asset_sources({});
        assets = std::make_unique<ui::ViewportAssets>(session.corpus(), session.settings().level_name,
                                                      [&session](std::vector<u8>& out) { return importers::document_static_instances(session.document(), out); },
                                                      &session.document());
        opened = renderer.set_scene(render::build_scene(session.document(), 1)).ok();
        const render::MeshScene mesh = render::build_mesh_scene(renderer.scene(), assets->mesh_sources());
        opened = opened && renderer.set_mesh_scene(mesh).ok() && renderer.set_material_scene(render::build_material_scene(mesh, assets->material_sources())).ok();
        renderer.set_asset_sources({assets->mesh_sources(), assets->material_sources()});
    }
    if (!check(opened, level + " opens and loads")) return;

    const ui::CanvasRowSet rows = ui::canvas_rows(session.document());
    auto set = std::make_shared<render::CanvasSet>();
    std::map<u64, u32> index_of;
    u64 raw_all = 0, raw_resident = 0, mip_all = 0;
    for (const ui::CanvasRow& row : rows.rows) {
        if (row.canvas == 0) continue;
        auto [it, inserted] = index_of.try_emplace(row.canvas, static_cast<u32>(set->canvases.size()));
        if (inserted) {
            std::shared_ptr<const CanvasQuads> q = corpus.layout(row.canvas);
            set->canvases.push_back(q);
            set->reasons.push_back(q ? render::PlateReason::Count : render::PlateReason::MissingAsset);
            if (q) {
                raw_all += static_cast<u64>(q->width) * q->height * 4;
                mip_all += render::canvas_rt_bytes(std::min(q->width, 2048u), std::min(q->height, 2048u));
                if (row.mode == ui::CanvasMode::Override || row.placement == ui::CanvasPlacement::World) raw_resident += static_cast<u64>(q->width) * q->height * 4;
            }
        }
        render::CanvasDraw d;
        d.canvas = it->second;
        d.mode = row.mode == ui::CanvasMode::Override ? render::CanvasDrawMode::Override : render::CanvasDrawMode::Free;
        d.placement = row.placement == ui::CanvasPlacement::World ? render::CanvasDrawPlacement::World
                    : row.placement == ui::CanvasPlacement::Docked ? render::CanvasDrawPlacement::Docked : render::CanvasDrawPlacement::Unplaced;
        d.placements = row.placements;
        d.texture = row.texture;
        d.world = render::mat4_identity();
        set->draws.push_back(d);
    }
    std::printf("      %s: %zu distinct canvases; RGBA8 %.1f MB all distinct (design: arena 55.5), %.1f MB first-pass resident rows; %.1f MB with mips\n",
                level.c_str(), set->canvases.size(), raw_all / 1048576.0, raw_resident / 1048576.0, mip_all / 1048576.0);
    if (level == "mpl_arena_a") check(std::fabs(raw_all / 1048576.0 - 55.5) <= 55.5 * 0.05, "arena's distinct canvases need 55.5 MB at RGBA8 within 5%");

    auto show = std::make_unique<ShowCanvas>();
    ShowCanvas& shower = *show;
    shower.raster = raster;
    for (const render::CanvasDraw& d : set->draws)
        if (d.mode == render::CanvasDrawMode::Override && d.texture != 0 && set->canvases[d.canvas]) shower.by_texture.emplace(d.texture, d.canvas);
    check(render::add_preview_extension(renderer, std::move(show), true), "a test extension binds the RTs by texture symbol");
    check(renderer.set_canvases(set).ok(), "set_canvases accepts the level's set");

    // The scoreboard when one of its rows names the texture it replaces, else the first Override canvas that does.
    u64 shown = 0, board_texture = 0;
    for (const ui::CanvasRow& row : rows.rows) {
        if (row.mode != ui::CanvasMode::Override || row.texture == 0 || row.canvas == 0 || !set->canvases[index_of.at(row.canvas)]) continue;
        if (shown == 0 || row.canvas == kScoreboard) {
            shown = row.canvas;
            board_texture = row.texture;
        }
        if (row.canvas == kScoreboard) std::printf("      scoreboard row: receiver %s, texture %s\n", row.receiver ? "yes" : "no", hex(row.texture).c_str());
    }
    std::printf("      showing canvas %s on texture %s\n", hex(shown).c_str(), hex(board_texture).c_str());

    const render::MeshScene&     mesh = renderer.live_scene().mesh();
    const render::MaterialScene& materials = renderer.material_scene();
    // The receivers' own binding is U4's. When no batch's base colour is the row's texture, the scoreboard goes on
    // the batches that draw the placeholder card 34dfbe67 the design names for the override targets (§8.6).
    if (std::none_of(materials.textures.begin(), materials.textures.end(), [&](const render::TextureUpload& t) { return t.asset == board_texture; }))
        for (const render::TextureUpload& t : materials.textures)
            if ((t.asset >> 32) == 0x34DFBE67ull && index_of.contains(kScoreboard)) {
                shown = kScoreboard;
                board_texture = t.asset;
                shower.by_texture[t.asset] = index_of.at(kScoreboard);
                std::printf("      no batch draws the row's texture; showing the scoreboard on the placeholder card %s\n", hex(t.asset).c_str());
                break;
            }
    std::optional<render::FlyCamera> cam;
    for (u32 b = 0; b < mesh.batches.size() && b < materials.batch_texture.size() && !cam; ++b) {
        const u32 t = materials.batch_texture[b];
        if (t == render::MaterialScene::kNoTexture || materials.textures[t].asset != board_texture) continue;
        const render::MeshBatch& batch = mesh.batches[b];
        const render::GpuInstance& inst = mesh.instances[batch.first_instance];
        Vec3 v[3];
        for (u32 k = 0; k < 3; ++k) {
            const f32* p = mesh.vertices[static_cast<std::size_t>(batch.base_vertex + static_cast<i64>(mesh.indices[batch.first_index + k]))].pos;
            const f32* w = inst.world;
            v[k] = {w[0] * p[0] + w[1] * p[1] + w[2] * p[2] + w[3], w[4] * p[0] + w[5] * p[1] + w[6] * p[2] + w[7], w[8] * p[0] + w[9] * p[1] + w[10] * p[2] + w[11]};
        }
        const Vec3 e1{v[1].x - v[0].x, v[1].y - v[0].y, v[1].z - v[0].z}, e2{v[2].x - v[0].x, v[2].y - v[0].y, v[2].z - v[0].z};
        Vec3 n{e1.y * e2.z - e1.z * e2.y, e1.z * e2.x - e1.x * e2.z, e1.x * e2.y - e1.y * e2.x};
        const f32 len = std::sqrt(n.x * n.x + n.y * n.y + n.z * n.z);
        if (len < 1e-6f) continue;
        const Vec3 centre{(v[0].x + v[1].x + v[2].x) / 3.f, (v[0].y + v[1].y + v[2].y) / 3.f, (v[0].z + v[1].z + v[2].z) / 3.f};
        render::FlyCamera c;
        c.eye = {centre.x + n.x / len * 4.f, centre.y + n.y / len * 4.f, centre.z + n.z / len * 4.f};
        c.look_at(centre);
        cam = c;
    }
    if (!check(cam.has_value(), "a mesh draws the canvas's target texture " + hex(board_texture))) return;
    for (u32 f = 0; f < 40 && raster->status(shown).state == render::CanvasStatus::State::Pending; ++f) (void)renderer.capture(*cam, 320, 180);
    const render::CanvasStatus st = raster->status(shown);
    check(st.state == render::CanvasStatus::State::Ready || st.state == render::CanvasStatus::State::Partial, "the canvas renders in the preview's frame");
    renderer.set_game_ui(false);
    Result<render::CapturedFrame> off = renderer.capture(*cam, 960, 540);
    renderer.set_game_ui(true);
    for (u32 f = 0; f < 40 && raster->status(shown).state == render::CanvasStatus::State::Pending; ++f) (void)renderer.capture(*cam, 320, 180);
    shower.remapped = 0;
    Result<render::CapturedFrame> on = renderer.capture(*cam, 960, 540);
    check(on.ok() && off.ok() && shower.remapped > 0, "the canvas RT binds on its target mesh (" + std::to_string(shower.remapped) + " batches)");
    if (on.ok() && off.ok()) {
        u64 differ = 0;
        for (std::size_t i = 0; i < on.value().rgba.size() && i < off.value().rgba.size(); ++i) differ += on.value().rgba[i] != off.value().rgba[i];
        check(differ > 0, "the frame with the canvas differs from the frame with Game UI off (" + std::to_string(differ) + " bytes)");
        if (!out_dir.empty()) {
            (void)ui::write_png_file(out_dir / ("viewport_" + level + "_canvas.png"), on.value());
            (void)ui::write_png_file(out_dir / ("viewport_" + level + "_ui_off.png"), off.value());
        }
    }
}

}  // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    fs::path    out_dir;
    std::string level = "mpl_arena_a";
    bool        hardware = false, show_viewport = false;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--mutant" && i + 1 < argc) g_mutant = argv[++i];
        else if (arg == "--out" && i + 1 < argc) out_dir = argv[++i];
        else if (arg == "--level" && i + 1 < argc) level = argv[++i];
        else if (arg == "--hardware") hardware = true;
        else if (arg == "--viewport") show_viewport = true;
    }
    const fs::path canvas_dir = test::corpus_dir() / "CUICanvasResourceWin10";
    const fs::path fonts_dir = test::corpus2_dir() / "CTTFontResourceWin10";
    const fs::path shader_dir = test::corpus_dir() / "CGStandaloneShaderResourceWin10";
    const fs::path ui_font = fs::path(ECHO_SOURCE_DIR) / "third_party" / "fonts" / "Inter-Regular.ttf";
    if (!fs::is_directory(canvas_dir) || !fs::is_directory(fonts_dir) || !fs::is_directory(shader_dir)) {
        std::printf("REFUSED  canvas_raster_tests: no corpus canvases, fonts or GUI shaders under %s\n", test::corpus_dir().string().c_str());
        return 2;
    }
    if (!out_dir.empty()) fs::create_directories(out_dir);

    pool_checks();

    Corpus corpus;
    for (const auto& [key, path] : index_dir(fonts_dir)) {
        Result<codecs::TtFont> f = codecs::decode_tt_font(read_file(path));
        if (f.ok()) corpus.fonts.emplace(key, f.value());
    }
    for (const auto& [key, path] : index_dir(canvas_dir)) {
        Result<codecs::UiCanvas> c = codecs::decode_ui_canvas(read_file(path));
        if (c.ok()) corpus.canvases.emplace(key, c.value());
    }
    corpus.shaders = index_dir(shader_dir);
    corpus.ui_font = read_file(ui_font);
    corpus.font_lookup.font = [&](u64 s) { const auto it = corpus.fonts.find(s); return it == corpus.fonts.end() ? nullptr : &it->second; };
    corpus.child_lookup.canvas = [&](u64 s) { const auto it = corpus.canvases.find(s); return it == corpus.canvases.end() ? nullptr : &it->second; };
    if (g_mutant == "old-row-order")
        for (auto& [key, font] : corpus.fonts) {
            std::vector<std::vector<codecs::TtGlyph>> rows;
            for (std::size_t s = 0; s < font.sizes.size(); ++s) rows.push_back(font.sizes[(s + 1) % font.sizes.size()].glyphs);
            for (std::size_t s = 0; s < font.sizes.size(); ++s) font.sizes[s].glyphs = rows[s];
        }
    // white-atlas plants atlases that sample white, so a missing atlas must not show the missing-texture checker.
    if (g_mutant == "missing-white" || g_mutant == "white-atlas") _putenv_s("ECHO_CANVAS_MISSING_WHITE", "1");
    if (g_mutant == "preview-through-set") _putenv_s("ECHO_CANVAS_PREVIEW_THROUGH_SET", "1");
    if (g_mutant == "reserve-every-slot") _putenv_s("ECHO_CANVAS_RESERVE_EVERY_SLOT", "1");
    if (g_mutant == "white-atlas")
        for (const auto& [key, font] : corpus.fonts)
            for (const codecs::TtSize& size : font.sizes) corpus.textures.refused.insert(size.atlas);

    if (show_viewport) {
        viewport(corpus, level, out_dir);
    } else {
        Gpu gpu;
        if (!check(gpu.create(hardware), std::string("a D3D12 device on ") + (hardware ? "the default adapter" : "WARP"))) return 1;
        if (hardware) {
            smoke(corpus, gpu);
        } else {
            glyph_box_checks(corpus);
            gpu_checks(corpus, gpu, out_dir);
            missing_texture_checks(gpu, corpus, out_dir);
            preview_checks(corpus, gpu);
            texture_limit_checks(gpu, corpus);
        }
        const u32 errors = gpu.debug_errors();
        check(errors == 0, "zero debug-layer errors (" + std::to_string(errors) + ")");
    }
    std::printf("\n%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
