// The GPU BC6H (BAKE design 4.3.5) and BC7 (MATERIALS_SPLITTER 6.8, texture import) encoder: DirectXTex's
// DirectCompute encoder on a D3D11 device created on the same adapter as the viewport's D3D12 device. BC5, BC4
// and the other colour formats stay on the CPU encoder.
//
// One device serves the whole process: made on first use, kept until release_gpu_bc_device. A new one per
// encoder put a fresh D3D11 device beside the running viewport twice per bake, and both of a tester's TDRs began
// within a second of the third bake making one. Its driver calls run under driver_mutex, which the UI
// thread holds around each frame's GPU work.

#include <echo/codecs/bc_decode.hpp>
#include <echo/foundation/error_text.hpp>
#include <echo/foundation/gpu_guard.hpp>
#include <echo/renderer/bake.hpp>
#include <echo/renderer/d3d12_select.hpp>

#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <DirectXTex.h>
#include <BCDirectCompute.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")

namespace echo::render {
namespace {

using Microsoft::WRL::ComPtr;

Diagnostic gpu_bc_failure(std::string message) {
    return {Severity::Blocking, "BAKE.GPU_BC", std::move(message), "make_gpu_bc_encoder", {}};
}

std::string hex(HRESULT hr) {
    char text[16];
    std::snprintf(text, sizeof text, "0x%08lX", static_cast<unsigned long>(hr));
    return text;
}

// Guarded by driver_mutex.
struct SharedCompressor {
    LUID                                    luid{};
    ComPtr<ID3D11Device>                    device;
    std::unique_ptr<DirectX::GPUCompressBC> compressor;
    u32                                     generation{};   // bumped whenever the device goes, so older encoders refuse
    u32                                     prepared_width{}, prepared_height{};
    DXGI_FORMAT                             prepared_format{DXGI_FORMAT_UNKNOWN};
    DirectX::TEX_COMPRESS_FLAGS             prepared_flags{DirectX::TEX_COMPRESS_DEFAULT};

    void release() {
        compressor.reset();
        device.Reset();
        ++generation;
        prepared_width = prepared_height = 0;
        prepared_format = DXGI_FORMAT_UNKNOWN;
        prepared_flags = DirectX::TEX_COMPRESS_DEFAULT;
    }
};

SharedCompressor& shared_compressor() {
    static SharedCompressor compressor;
    return compressor;
}

std::atomic<u32>  g_devices_made{0};
std::atomic<bool> g_device_per_encoder{false};
std::atomic<u64>  g_bc7_blocks_refit{0};
std::atomic<bool> g_bc7_score_on_cpu{false};

// The CPU re-fit after a GPU BC7 encode. Only blocks the GPU scored above 400 (summed squared error over 64 channels)
// are candidates; the Quest import's 40 dB gate is ~416 averaged over every block. The re-fit stops once the scores
// predict 43 dB (an average of 209 a block), a 3 dB margin over that gate, and touches at most an eighth of a surface
// or 1024 blocks, whichever is more: a mip of 128x128 or less may be re-fit whole, as the CPU encoded it before.
// Refitting every block over 16 cost 1.5-2.7 s a 2K chain (TEXPERF-2).
constexpr u32 kGpuBc7RefitAbove = 400;
constexpr u32 kGpuBc7TargetBlockSse = 209;

std::string devices_made_text() {
    const u32 made = g_devices_made.load();
    return std::to_string(made) + (made == 1 ? " D3D11 device" : " D3D11 devices") + " made this session";
}

class GpuBcEncoder final : public codecs::BcEncoder {
public:
    explicit GpuBcEncoder(u32 generation) : generation_(generation), cpu_(codecs::make_cpu_bc_encoder()) {}

    Status bc6h_uf16(std::span<const u16> rgba16f, u32 width, u32 height, codecs::BcQuality,
                     std::vector<u8>& out) override {
        if (width == 0 || height == 0 || width % 4 != 0 || height % 4 != 0
            || rgba16f.size() != std::size_t(width) * height * 4) {
            return Status({{Severity::Blocking, "BC.INPUT",
                            "BC6H surface " + std::to_string(width) + "x" + std::to_string(height) + " with "
                                + std::to_string(rgba16f.size())
                                + " values: sides must be non-zero multiples of 4 and the input 4 values per texel.",
                            "BcEncoder", {}}});
        }
        // The compute shaders read R32G32B32A32_FLOAT.
        source_.resize(rgba16f.size());
        for (std::size_t i = 0; i < rgba16f.size(); ++i) source_[i] = codecs::half_to_float(rgba16f[i]);

        out.assign(std::size_t(width / 4) * (height / 4) * 16, 0);
        DirectX::Image src{width, height, DXGI_FORMAT_R32G32B32A32_FLOAT, std::size_t(width) * 16,
                           std::size_t(width) * 16 * height, reinterpret_cast<uint8_t*>(source_.data())};
        DirectX::Image dst{width, height, DXGI_FORMAT_BC6H_UF16, std::size_t(width / 4) * 16, out.size(), out.data()};
        return compress(src, dst, "BC6H", DirectX::TEX_COMPRESS_DEFAULT);
    }

    // One Compress call per surface: DirectXTex already splits it into dispatch batches of at most
    // kBlocksPerSubmission blocks and reads the blocks back once. Per-strip calls paid an upload and a GPU
    // round trip each. Every mip goes to the GPU, the small ones too: a round trip costs ~1 ms, and the CPU search
    // on the small mips of a busy chain took ~35 ms of a 2K chain's 61.
    Status bc7(std::span<const u8> rgba8, u32 width, u32 height, codecs::BcQuality quality, std::vector<u8>& out) override {
        const u32 blocks_wide = width / 4;
        if (width == 0 || height == 0 || width % 4 != 0 || height % 4 != 0
            || rgba8.size() != std::size_t(width) * height * 4) {
            return cpu_->bc7(rgba8, width, height, quality, out);
        }

        out.assign(std::size_t(blocks_wide) * (height / 4) * 16, 0);
        // Normal adds the three-subset modes 0 and 2, the search a texture that misses a quality gate retries with.
        const DirectX::TEX_COMPRESS_FLAGS flags =
            quality == codecs::BcQuality::Normal ? DirectX::TEX_COMPRESS_BC7_USE_3SUBSETS : DirectX::TEX_COMPRESS_DEFAULT;
        const std::size_t src_pitch = std::size_t(width) * 4, dst_pitch = std::size_t(blocks_wide) * 16;
        const DirectX::Image src{width, height, DXGI_FORMAT_R8G8B8A8_UNORM, src_pitch, rgba8.size(), const_cast<uint8_t*>(rgba8.data())};
        const DirectX::Image dst{width, height, DXGI_FORMAT_BC7_UNORM, dst_pitch, out.size(), out.data()};
        block_scores_.resize(out.size() / 16);
        if (Status s = compress(src, dst, "BC7", flags, block_scores_.data()); !s.ok()) return s;
        const auto refit_started = std::chrono::steady_clock::now();
        const u32 blocks = u32(block_scores_.size());
        const codecs::Bc7RefitPolicy policy{kGpuBc7RefitAbove, kGpuBc7TargetBlockSse, std::max(blocks / 8, std::min(blocks, 1024u))};
        const std::span<const u32> scores = g_bc7_score_on_cpu ? std::span<const u32>() : std::span<const u32>(block_scores_);
        const Result<codecs::Bc7Refit> refined = codecs::refine_bc7(rgba8, width, height, quality, scores, policy, out);
        if (!refined.ok()) return Status(std::vector<Diagnostic>(refined.diagnostics().begin(), refined.diagnostics().end()));
        g_bc7_blocks_refit += refined.value().refit;
        if (refined.value().refit > 0) {
            char line[160];
            std::snprintf(line, sizeof line, "gpu-bc: BC7 %ux%u CPU re-fit of %u blocks (%u replaced), %.1f ms", width, height,
                          refined.value().refit, refined.value().replaced,
                          std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - refit_started).count());
            log_bake_line(line);
        }
        return {};
    }

    Status bc5(std::span<const u8> rg8, u32 width, u32 height, std::vector<u8>& out) override {
        const gpusafe::CpuStepScope cpu_only;
        const auto started = std::chrono::steady_clock::now();
        Status done = cpu_->bc5(rg8, width, height, out);
        log_cpu_encode("BC5", width, height, started);
        return done;
    }
    Status bc4(std::span<const u8> r8, u32 width, u32 height, std::vector<u8>& out) override {
        const gpusafe::CpuStepScope cpu_only;
        const auto started = std::chrono::steady_clock::now();
        Status done = cpu_->bc4(r8, width, height, out);
        log_cpu_encode("BC4", width, height, started);
        return done;
    }

private:
    static constexpr u32 kBlocksPerSubmission = 16384;   // DirectXTex's own batch size

    static void log_cpu_encode(const char* what, u32 width, u32 height, std::chrono::steady_clock::time_point started) {
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
        char line[96];
        std::snprintf(line, sizeof line, "cpu-bc: %s %ux%u, %.1f ms", what, width, height, ms);
        log_bake_line(line);
    }
    Status compress(const DirectX::Image& src, const DirectX::Image& dst, const char* what, DirectX::TEX_COMPRESS_FLAGS flags,
                    u32* bc7_block_errors = nullptr) {
        const u32 width = u32(src.width), height = u32(src.height);
        // A heavy GPU job of its own when it runs outside a bake (inside one, the bake's hold covers it). It is
        // taken before the driver mutex, the order every holder of both uses.
        const gpusafe::HeavyGpuJob gpu_job("gpu-bc (D3D11)", false);
        const std::lock_guard      driver(driver_mutex());
        SharedCompressor&          c = shared_compressor();
        if (!c.compressor || c.generation != generation_) {
            return Status({gpu_bc_failure("the D3D11 compressor device was released while this encoder still held it.")});
        }
        if (width != c.prepared_width || height != c.prepared_height || dst.format != c.prepared_format || flags != c.prepared_flags) {
            const HRESULT hr = c.compressor->Prepare(width, height, flags, dst.format, 1.0f);
            if (FAILED(hr)) return Status({gpu_bc_failure(echo::foundation::failure_text("GPUCompressBC::Prepare", hr) + ".")});
            c.prepared_width = width;
            c.prepared_height = height;
            c.prepared_format = dst.format;
            c.prepared_flags = flags;
        }
        std::atomic<bool>      stalled{false};
        HRESULT                hr = S_OK;
        // A hardware limit: WARP (validation runs only) is a software rasteriser, minutes slower, timed by nothing.
        const DWORD   limit_ms = d3d12_use_warp() ? 600000 : 3000;
        const std::string limit = std::to_string(limit_ms / 1000) + " s";
        {
            // DirectXTex waits for the GPU inside Map with no bound; the watchdog at least logs it.
            const gpusafe::Watchdog watchdog(limit_ms, [&] {
                stalled = true;
                log_bake_line(std::string("GPU.STALL gpu-bc: ") + what + " " + std::to_string(width) + "x" + std::to_string(height)
                              + " on the D3D11 compressor device made no progress for " + limit);
            });
            const auto started = std::chrono::steady_clock::now();
            hr = c.compressor->Compress(src, dst, bc7_block_errors);
            // DirectXTex sends at most 16384 blocks per batch, each batch a run of mode dispatches, so the
            // per-batch time bounds every single dispatch from above.
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
            const std::size_t batches = (std::size_t(width / 4) * (height / 4) + kBlocksPerSubmission - 1) / kBlocksPerSubmission;
            char line[160];
            std::snprintf(line, sizeof line, "gpu-bc: %s %ux%u in %zu batches of <=16384 blocks, %.1f ms, %.1f ms per batch",
                          what, width, height, batches, ms, ms / static_cast<double>(batches));
            log_bake_line(line);
        }
        if (const HRESULT removed = c.device->GetDeviceRemovedReason(); FAILED(removed)) {
            log_bake_line("GPU.LOST gpu-bc: the D3D11 compressor device was removed: " + hex(removed));
            c.release();
            return Status({gpu_bc_failure(echo::foundation::with_cause("the D3D11 compressor device was lost", "gpu-bc device lost", removed) + ".")});
        }
        if (stalled) return Status({gpu_bc_failure(std::string(what) + " compress stalled over " + limit + "; the result is not used.")});
        if (FAILED(hr)) return Status({gpu_bc_failure(echo::foundation::failure_text("GPUCompressBC::Compress", hr) + ".")});
        ++gpusafe::progress().work_done;
        return {};
    }

    u32 generation_;
    std::unique_ptr<codecs::BcEncoder> cpu_;
    std::vector<f32> source_;
    std::vector<u32> block_scores_;
};

}  // namespace

Result<std::unique_ptr<codecs::BcEncoder>> make_gpu_bc_encoder(ID3D12Device* device12) {
    using R = Result<std::unique_ptr<codecs::BcEncoder>>;
    if (device12 == nullptr) return R({gpu_bc_failure("no D3D12 device was given.")});

    const std::lock_guard driver(driver_mutex());
    SharedCompressor&     c = shared_compressor();
    const LUID            luid = device12->GetAdapterLuid();
    const bool same_adapter = c.device && c.luid.LowPart == luid.LowPart && c.luid.HighPart == luid.HighPart;
    if (same_adapter && SUCCEEDED(c.device->GetDeviceRemovedReason()) && !g_device_per_encoder) {
        log_bake_line("device: D3D11 compressor device reused (" + devices_made_text() + ")");
        return R(std::unique_ptr<codecs::BcEncoder>(std::make_unique<GpuBcEncoder>(c.generation)));
    }
    c.release();

    ComPtr<IDXGIFactory4> factory;
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (FAILED(hr)) return R({gpu_bc_failure(echo::foundation::failure_text("CreateDXGIFactory1", hr) + ".")});
    ComPtr<IDXGIAdapter1> adapter;
    hr = factory->EnumAdapterByLuid(device12->GetAdapterLuid(), IID_PPV_ARGS(&adapter));
    if (FAILED(hr)) return R({gpu_bc_failure(echo::foundation::with_cause("the D3D12 device's adapter was not found by LUID", "EnumAdapterByLuid", hr) + ".")});

    const D3D_FEATURE_LEVEL wanted = D3D_FEATURE_LEVEL_11_0;
    ComPtr<ID3D11Device> device11;
    hr = D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, &wanted, 1, D3D11_SDK_VERSION,
                           &device11, nullptr, nullptr);
    if (FAILED(hr)) return R({gpu_bc_failure(echo::foundation::failure_text("D3D11CreateDevice on the viewport's adapter", hr) + ".")});
    ++g_devices_made;
    log_bake_line("device: D3D11 compressor device created (BC6H and BC7 encoder; " + devices_made_text() + ")");

    auto compressor = std::make_unique<DirectX::GPUCompressBC>();
    hr = compressor->Initialize(device11.Get());
    if (FAILED(hr)) return R({gpu_bc_failure(echo::foundation::failure_text("GPUCompressBC::Initialize", hr) + ".")});
    c.luid = luid;
    c.device = std::move(device11);
    c.compressor = std::move(compressor);
    return R(std::unique_ptr<codecs::BcEncoder>(std::make_unique<GpuBcEncoder>(c.generation)));
}

std::recursive_mutex& driver_mutex() {
    before_driver_lock("render::driver_mutex");
    static std::recursive_mutex mutex;
    return mutex;
}

void release_gpu_bc_device() {
    const std::lock_guard driver(driver_mutex());
    shared_compressor().release();
}

u32 gpu_bc_devices_made() noexcept { return g_devices_made.load(); }

void force_gpu_bc_device_per_encoder(bool on) noexcept { g_device_per_encoder = on; }

u64 gpu_bc7_blocks_refit() noexcept { return g_bc7_blocks_refit.load(); }

void score_gpu_bc7_on_cpu_for_tests(bool on) noexcept { g_bc7_score_on_cpu = on; }

}  // namespace echo::render
