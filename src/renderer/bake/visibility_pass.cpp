// The visibility pass's CPU half (BAKE design 4.3.3, 4.3.4; packet BK5a): which light and which
// occluders each channel uses, and the accumulators packed into the AO0/AO1/DirOcc/PunOcc bytes.
#include "dxr_baker.hpp"

#include <echo/bakes/gi_fit.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>

namespace echo::render::bake {
namespace {

using Clock = std::chrono::steady_clock;
namespace gpu = bakes::gpu;

double ms_since(Clock::time_point t0) { return std::chrono::duration<double, std::milli>(Clock::now() - t0).count(); }

std::vector<Diagnostic> diags(std::span<const Diagnostic> d) { return {d.begin(), d.end()}; }

u8 unorm8(f32 v) { return static_cast<u8>(std::lround(std::clamp(v, 0.f, 1.f) * 255.f)); }

constexpr u64 kSetTexels = u64{kSetSize} * kSetSize;
// Stock out-of-chart texels, decoded on arena and dyson (BK5A.md): AO0 (0, 0.5), AO1 (0.5, 0.5),
// DirOcc 0, PunOcc 0.
constexpr std::array<u8, 2> kAo0Outside{0, 128};
constexpr std::array<u8, 2> kAo1Outside{128, 128};

struct Bounds {
    Vec3 lo{1e30f, 1e30f, 1e30f}, hi{-1e30f, -1e30f, -1e30f};
    void grow(Vec3 p) {
        lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)};
        hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
    }
    bool empty() const { return lo.x > hi.x; }
};

Vec3 to_world(const bakes::Affine3x4& w, Vec3 p) {
    return {w.m[0][0] * p.x + w.m[0][1] * p.y + w.m[0][2] * p.z + w.m[0][3],
            w.m[1][0] * p.x + w.m[1][1] * p.y + w.m[1][2] * p.z + w.m[1][3],
            w.m[2][0] * p.x + w.m[2][1] * p.y + w.m[2][2] * p.z + w.m[2][3]};
}

}  // namespace

// The shell is the geometry that encloses the level: an occluder whose world bounds span at least
// 90 % of every occluder's bounds on both horizontal axes (y is up).
std::vector<u8> shell_instances(const bakes::BakeInputs& in) {
    std::vector<Bounds> bounds(in.instances.size());
    Bounds level;
    for (std::size_t i = 0; i < in.instances.size(); ++i) {
        const bakes::BakeInstance& inst = in.instances[i];
        if ((inst.flags & bakes::kOccluder) == 0) continue;
        for (u32 r = inst.first_ref; r < inst.first_ref + inst.ref_count; ++r)
            for (const Vec3& p : in.meshes[in.refs[r].mesh].positions) bounds[i].grow(to_world(inst.world, p));
        if (!bounds[i].empty()) {
            level.grow(bounds[i].lo);
            level.grow(bounds[i].hi);
        }
    }
    std::vector<u8> shell(in.instances.size(), 0);
    if (level.empty()) return shell;
    const f32 span_x = level.hi.x - level.lo.x, span_z = level.hi.z - level.lo.z;
    for (std::size_t i = 0; i < bounds.size(); ++i) {
        if (bounds[i].empty()) continue;
        shell[i] = bounds[i].hi.x - bounds[i].lo.x >= 0.9f * span_x && bounds[i].hi.z - bounds[i].lo.z >= 0.9f * span_z;
    }
    return shell;
}

Result<VisibilityConstants> visibility_constants(const bakes::BakeInputs& in, std::span<const gpu::Light> lights) {
    VisibilityConstants c;
    for (u32 i = 0; i < lights.size(); ++i) {
        if (((lights[i].bits >> 8) & 0xFFu) != static_cast<u32>(bakes::LightRoute::RuntimeDirOcc)) continue;
        if (c.dirocc_light != bakes::kNoIndex) {
            return Result<VisibilityConstants>(std::vector<Diagnostic>{
                {Severity::Blocking, "BAKE.ASSIGNMENT", "Two lights use the baked directional shadow; at most one can.",
                 "LightAssignment", std::nullopt}});
        }
        c.dirocc_light = i;
    }
    // A sun whose light_mask reaches no traced surface never lights one at runtime: stock leaves its DirOcc
    // unshadowed (arena, fission, war_room, the lobbies). One that does is shadowed by the geometry
    // (SKYLAW2 section 4: the best policy on all 12 levels).
    const bool sun_lights_surfaces = c.dirocc_light != bakes::kNoIndex
                                     && bakes::light_reaches(lights[c.dirocc_light].light_mask, bakes::traced_light_masks(in));
    if (!sun_lights_surfaces) c.sun_mask = 0;
    else c.sun_mask = in.assignment.dirocc_occluders == bakes::DirOccOccluders::ExcludeShell ? kSceneMask : kSceneMask | kShellMask;
    c.cos_sun_radius = std::cos(in.assignment.sun_angular_radius_deg * 0.017453292f);
    c.ao_radius = kAoRadius;
    // Stock's AO0.x is an obscurance (an AO ray hitting at t counts t / R). Binary visibility leaves enclosed
    // texels at 0, and the game's reflection-probe specular, the only term that reads AO0, goes dark there.
    c.flags = kVisibilityObscurance;
    c.punocc_policy = static_cast<u32>(in.assignment.punocc);
    c.light_clearance = kPunOccLightClearance;
    return c;
}

AoMoments ao_moments(const gpu::Accum& a) noexcept {
    if (a.samples <= 0.f) return {};
    // Cosine-weighted moments: E[x] = E[y] = 0, E[z] = 2/3, E[x^2] = E[y^2] = 1/4, E[z^2] = 1/2, so the
    // normal equations for V ~ c0 + c1 x + c2 y + c3 (2z - 1) decouple into c1, c2 and a 2x2 in c0, c3.
    const f32 inv = 1.f / a.samples;
    const f32 m0 = a.bent[3] * inv;
    const f32 m3 = 2.f * a.bent[2] * inv - m0;   // E[V (2z - 1)]
    return {m0, {4.f * a.bent[0] * inv, 4.f * a.bent[1] * inv, 1.5f * (3.f * m3 - m0)}};
}

void pack_visibility(std::span<const gpu::Accum> accum, u32 set, bakes::RawLighting& out) {
    const u64 base = u64{set} * kSetTexels;
    for (u64 t = 0; t < kSetTexels; ++t) {
        u8* ao0 = &out.ao0[(base + t) * 2];
        u8* ao1 = &out.ao1[(base + t) * 2];
        const gpu::Accum& a = accum[t];
        if (a.samples <= 0.f) {
            ao0[0] = kAo0Outside[0]; ao0[1] = kAo0Outside[1];
            ao1[0] = kAo1Outside[0]; ao1[1] = kAo1Outside[1];
            out.dir_occ[base + t] = 0;
            out.pun_occ[base + t] = 0;
            continue;
        }
        const AoMoments m = ao_moments(a);
        const bakes::AoTexel ao = bakes::fit_ao(m.visibility, m.bent);
        ao0[0] = unorm8(ao.ao0[0]); ao0[1] = unorm8(ao.ao0[1]);
        ao1[0] = unorm8(ao.ao1[0]); ao1[1] = unorm8(ao.ao1[1]);
        out.dir_occ[base + t] = unorm8(a.dir_occ / a.samples);
        out.pun_occ[base + t] = unorm8(a.pun_occ / a.samples);
    }
}

Result<VisibilityRun> bake_visibility(DxrBaker& dxr, const bakes::BakeInputs& in, const bakes::ChartPlan& plan,
                                      const VisibilityConstants& constants, u32 samples, bakes::RawLighting& out,
                                      BakeProgress& progress, const std::atomic<bool>& cancel) {
    using R = Result<VisibilityRun>;
    const auto t0 = Clock::now();
    VisibilityRun run;
    run.samples = samples;
    out.set_count = plan.set_count;
    out.ao0.assign(plan.set_count * kSetTexels * 2, 0);
    out.ao1.assign(plan.set_count * kSetTexels * 2, 0);
    out.dir_occ.assign(plan.set_count * kSetTexels, 0);
    out.pun_occ.assign(plan.set_count * kSetTexels, 0);
    std::vector<bool> charted(plan.set_count, false);
    for (const bakes::InstanceChart& c : plan.instances)
        if (c.set >= 0 && static_cast<u32>(c.set) < plan.set_count) charted[static_cast<u32>(c.set)] = true;

    const std::vector<gpu::Accum> empty(kSetTexels);
    for (u32 set = 0; set < plan.set_count; ++set) {
        if (!charted[set]) {
            pack_visibility(empty, set, out);
            continue;
        }
        auto t = Clock::now();
        Result<std::vector<gpu::Texel>> gbuffer = dxr.build_gbuffer(in, plan, set, false);
        if (!gbuffer.ok()) return R(diags(gbuffer.diagnostics()));
        run.gbuffer_ms += ms_since(t);
        t = Clock::now();
        Result<TileRun> tiles = dxr.run_visibility_tiles(set, samples, constants, progress, cancel);
        if (!tiles.ok()) return R(diags(tiles.diagnostics()));
        run.tiles_ms += ms_since(t);
        if (tiles.value().cancelled) {
            run.cancelled = true;
            break;
        }
        t = Clock::now();
        Result<std::vector<gpu::Accum>> accum = dxr.read_accumulators();
        if (!accum.ok()) return R(diags(accum.diagnostics()));
        run.readback_ms += ms_since(t);
        t = Clock::now();
        pack_visibility(accum.value(), set, out);
        for (const gpu::Accum& a : accum.value())
            if (a.samples > 0.f) run.rays += u64{samples} * 3;
        run.pack_ms += ms_since(t);
        ++run.sets;
    }
    run.total_ms = ms_since(t0);
    return run;
}

}  // namespace echo::render::bake
