#pragma once

// The GPU half of the bake (BAKE design 4.6, frozen at BK-S): the DXR baker, the GPU block
// encoder, probe capture and prefilter. A bake binds to the preview through render::LightmapProvider
// (lightmap_scene.hpp), served by the shell's state_lighting.

#include <array>
#include <atomic>
#include <string>
#include <memory>
#include <mutex>
#include <span>
#include <utility>
#include <vector>

#include <echo_contracts.hpp>
#include <echo/bakes/bake.hpp>
#include <echo/foundation/worker_pool.hpp>
#include <echo/codecs/bc_encoder.hpp>
#include <echo/renderer/material_scene.hpp>

struct ID3D12Device;

namespace echo::render {

struct BakeProgress {                            // worker writes, UI reads
    std::atomic<u32> stage{0};                   // index into kBakeStageNames (5.1 strings)
    std::atomic<u32> done{0}, total{0};
    std::atomic<u32> mode{0};                    // 0 until a GPU pass runs, then 1 Fast / 2 Background
};

// The bake log on disk (<app data>\bake.log), each line written through before it returns.
void open_bake_log();
void log_bake_line(const std::string& line);
void close_bake_log();
// This process's bake log, <app data>\logs\gpu-<pid>-<adapter>-<time>-<n>.log;
// empty before one opens.
std::wstring bake_log_file();
// "Fast (editor focused)" / "Background (low priority)" for BakeProgress::mode; "" for 0.
const char* bake_mode_status(u32 mode);
// DRED breadcrumbs and page-fault data for devices created after this call (the bake's own).
void enable_bake_dred();
// Whether the lighting bake runs on `device` (DXR 1.1), as GpuBaker::create decides it. Under the forced-tier
// test seam (bake::force_raytracing_tier) the forced tier answers and `device` may be null.
bool device_can_bake(ID3D12Device* device);
bool bake_tier_forced() noexcept;
// Test seam: >= 0 makes every device report that D3D12_RAYTRACING_TIER to the bake; < 0 clears it.
void force_bake_raytracing_tier(int tier) noexcept;

class GpuBaker {                                 // ONE worker thread: create, use, destroy there
public:
    // Refuses with BAKE.NO_DXR (the 5.3 sentence) when RaytracingTier < 1_1. Creates its own compute
    // queue and fence on `device`, which the viewport shares.
    static Result<std::unique_ptr<GpuBaker>> create(ID3D12Device* device);
    ~GpuBaker();                                 // drains its own queue
    Result<double> measure_rays_per_second(const bakes::BakeInputs&);           // BK3; also sets the sample batch k
    Result<bakes::RawLighting> bake_lighting(const bakes::BakeInputs&, const bakes::ChartPlan&, const bakes::LightTree&,
                                             BakeProgress&, const std::atomic<bool>& cancel);   // BK5a/b/c
    // bake_lighting merged into `rebake.base` (bake_lightmaps' rebake): only the retraced and re-laid charts are traced.
    Result<bakes::RawLighting> rebake_lighting(const bakes::BakeInputs&, const bakes::ChartPlan&, const bakes::LightTree&,
                                               const bakes::LightmapRebake& rebake, BakeProgress&,
                                               const std::atomic<bool>& cancel);
    Result<bakes::RawVolumes>  bake_volumes(const bakes::BakeInputs&, const bakes::LightTree&,
                                            BakeProgress&, const std::atomic<bool>& cancel, u32 seed = 1);   // BK8b
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
// BK2: D3D11 on the same adapter LUID. Every encoder shares one device, made by the first call and kept until
// release_gpu_bc_device (or until the device is removed).
Result<std::unique_ptr<codecs::BcEncoder>> make_gpu_bc_encoder(ID3D12Device*);
void release_gpu_bc_device();                     // before the D3D12 device goes; later encoders refuse
// Held by the UI thread around each frame's GPU calls and by the D3D11 compressor around each of its own, so a
// second device never calls into the driver while the viewport's does. Recursive: a frame may reach a path that
// takes it again. Taken after any gpusafe::HeavyGpuJob, never before one. Calls before_driver_lock first, so a thread
// that must never hold it (a Quest compile worker) is refused before it blocks.
std::recursive_mutex& driver_mutex();
// The UI thread's hold of driver_mutex around a frame's GPU calls. The mark keeps run_on_workers from waiting on
// helpers under it (a helper making a GPU encoder blocks on this lock) and reports a hold over budget.
class FrameDriverLock {
public:
    explicit FrameDriverLock(const char* label) : lock_(driver_mutex()), mark_(label) {}

private:
    std::lock_guard<std::recursive_mutex> lock_;
    HeldLockMark                          mark_;
};
u32  gpu_bc_devices_made() noexcept;              // D3D11 compressor devices this process made
// Test seam: true makes every make_gpu_bc_encoder call make a new device, as before BAKECRASH.
void force_gpu_bc_device_per_encoder(bool) noexcept;
// BC7 blocks the GPU encoders of this process sent to the CPU re-fit: the ones the GPU scored as visibly off.
u64  gpu_bc7_blocks_refit() noexcept;
// Test seam: true drops the GPU's per-block scores, so the re-fit decodes and scores every block on the CPU.
void score_gpu_bc7_on_cpu_for_tests(bool) noexcept;
// The removed device's DRED breadcrumbs into the bake log: each unfinished command list and its next op.
void log_bake_dred(ID3D12Device*);

enum class CaptureMode : u8 { Display, Probe };
// What a Probe-mode capture draws, whatever the preview's own options say; Display mode ignores it.
// The defaults are the capture as it stood before this seam. Each value and its evidence is a row of
// tests/data/probe_content_policy.tsv. `post` routes the face through the preview's bloom, exposure and
// tone curve: it exists for the gate's must-fail, never for a shipped capture.
// `ambient_specular` reflects the bound probe cubes; ui::capture_probe_passes turns it on only once
// they are the bake's own. The lightmap's SH specular draws either way.
struct ProbeContent { bool dynamics{false}; bool backdrop{true}; bool runtime_lights{true}; bool emissive{true};
                      bool translucent{true}; bool post{false};
                      bool ambient_specular{false}; bool instance_models{false};
                      bool unscripted_instance_models{false}; bool canvas_receivers{false}; };
struct CubeCaptureRequest { Vec3 position{}; u32 face_size{256}; f32 near_m{0.05f}; f32 far_m{0.f}; /*0: level zfar*/
                            CaptureMode mode{CaptureMode::Probe}; ProbeContent content{}; };
struct CapturedHdrCube { u32 face_size{}; std::array<std::vector<u16>, 6> faces;    // RGBA16F linear, D3D order, top row first
                         u32 standins{}; };   // Probe mode: texels of surfaces without baked lighting, drawn black
// The probe prefilter's compute queue and pipeline, made once per bake. After a stalled dispatch it refuses
// more work, and everything the GPU may still read stays alive until its fence passes (gpusafe::GpuParking).
// GGX roughness prefiltered into cube mip `cube_mip` (mip 0 is the mirror capture). The inverse of the
// game's probe read, LOD = last_mip * max(roughness, 0.001) [echovr lit pixel shaders, gTexCubeArrayTable
// SampleLevel]; one 8 x sqrt(r^2 - 0.01) variant agrees to within 0.04 roughness at mip 1 and less above.
constexpr f32 probe_mip_roughness(u32 cube_mip, u32 last_mip) noexcept {
    return static_cast<f32>(cube_mip) / static_cast<f32>(last_mip);
}

// How much of a cube face one prefilter submission covers. A submission slower than the limit means a busy or a weak
// card: the next ones cover less, so each stays far from Windows' 2 s GPU timeout, and quick ones grow it back.
class PrefilterPace {
public:
    static constexpr double kSlowMs = 250.0;
    static constexpr u32    kMaxStrips = 16;   // of the largest mip's 16 thread-group rows
    u32 strips() const { return strips_; }     // per face, for the next submission
    void finished(double ms);

private:
    u32 strips_ = 1;
};

class ProbePrefilter {
public:
    struct Gpu;
    static Result<std::unique_ptr<ProbePrefilter>> create(ID3D12Device*);
    explicit ProbePrefilter(std::unique_ptr<Gpu>);
    ~ProbePrefilter();
    ProbePrefilter(const ProbePrefilter&) = delete;
    ProbePrefilter& operator=(const ProbePrefilter&) = delete;

    Result<bakes::ProbeCube> run(const CapturedHdrCube&, u32 samples_per_texel);   // blocking
    double max_dispatch_ms() const { return max_dispatch_ms_; }   // the last run's slowest submission

private:
    std::unique_ptr<Gpu> gpu_;
    double               max_dispatch_ms_ = 0.0;
    PrefilterPace        pace_;   // kept across runs: a busy card is still busy at the next probe
};

Result<bakes::ProbeCube> prefilter_probe(ID3D12Device*, const CapturedHdrCube&, u32 samples_per_texel);   // one-shot ProbePrefilter
void probe_bake_log(const std::string& line);   // the bake log (bake_watch), and stderr

}  // namespace echo::render
