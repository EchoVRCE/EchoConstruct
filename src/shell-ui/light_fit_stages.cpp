#include "light_fit_stages.hpp"

#include <echo/bakes/volume_emitters.hpp>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <iterator>
#include <thread>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <echo/bakes/bake_inputs.hpp>
#include <echo/bakes/chart_plan.hpp>
#include <echo/bakes/gi_fit.hpp>
#include <echo/bakes/volume_bake.hpp>
#include <echo/codecs/bc_decode.hpp>
#include <echo/codecs/irradiance_volumes.hpp>
#include <echo/codecs/scene_resource.hpp>
#include <echo/persistence/blob_ref.hpp>
#include <echo/renderer/baked_lighting.hpp>
#include <ui/bake_job.hpp>
#include <ui/mesh_source.hpp>

#include "bake/dxr_baker.hpp"
#include "bake_device.hpp"

namespace echo::ui {
namespace {

namespace rb = render::bake;
namespace gpu = bakes::gpu;

constexpr u32 kSide = 1024;
constexpr u64 kSetTexels = u64{kSide} * kSide;
constexpr u32 kStride = 4;       // every 4th in-chart texel is a sample
constexpr u64 kDdsHeader = 148;
constexpr u32 kDirOccSamples = 64;

std::string first_error(std::span<const Diagnostic> ds) { return ds.empty() ? std::string("no diagnostic") : ds.front().message; }

void parallel_for(std::size_t n, const std::function<void(std::size_t)>& body) {
    const std::size_t workers = std::max<std::size_t>(1, std::min<std::size_t>(std::thread::hardware_concurrency(), 16));
    std::atomic<std::size_t> next{0};
    std::vector<std::thread> pool;
    for (std::size_t w = 0; w < workers; ++w)
        pool.emplace_back([&] {
            for (std::size_t i = next.fetch_add(4096); i < n; i = next.fetch_add(4096))
                for (std::size_t j = i; j < std::min(n, i + 4096); ++j) body(j);
        });
    for (std::thread& t : pool) t.join();
}

u64 mix64(u64 x) {
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

// The hold-out split (BAKE design 4.3.6): hash(instance, mesh ref), the instance named by its model and
// world transform (the actor id is per open).
bool chart_is_odd(const bakes::BakeInstance& b, u32 ref) {
    u64 h = mix64(b.model ^ mix64(ref));
    u32 words[sizeof b.world / 4];
    std::memcpy(words, &b.world, sizeof words);
    for (const u32 w : words) h = mix64(h ^ w);
    return (h & 1) != 0;
}

// The world-space irradiance of SH9 radiance at normal n (gi_fit.cpp's band scales).
f32 sh9_irradiance(const f32* sh, int c, Vec3 n) {
    constexpr f32 kPi = 3.14159265f;
    const auto s = [&](int k) { return sh[k * 3 + c]; };
    const f32 band1 = 0.488603f * (s(1) * n.y + s(2) * n.z + s(3) * n.x);
    const f32 band2 = 1.092548f * (s(4) * n.x * n.y + s(5) * n.y * n.z + s(7) * n.x * n.z) +
                      0.315392f * s(6) * (3.f * n.z * n.z - 1.f) + 0.546274f * s(8) * (n.x * n.x - n.y * n.y);
    return kPi * 0.282095f * s(0) + 2.f * kPi / 3.f * band1 + kPi / 4.f * band2;
}

u32 class_of(const bakes::BakeLight& l) {
    if (l.kind == bakes::LightKind::Directional)
        return l.rule.route == bakes::LightRoute::RuntimeDirOcc ? bakes::kFitSun : bakes::kFitSecondaryDirectional;
    // A baked light (usage without kLightUsageRuntime) rides the PunOcc class's unit bake, direct and bounce, so
    // its light enters the fit once, at that class's held weight.
    if ((l.flags & bakes::kPunOccLightFlag) != 0 || (l.usage & bakes::kLightUsageRuntime) == 0) return bakes::kFitPunOccPunctual;
    return l.kind == bakes::LightKind::Spot ? bakes::kFitSpot : bakes::kFitPoint;
}

// Absent: no page of the level's lightmap resource names a texture for the slot, so the game draws it with the engine
// default and the level has no stock map there. Unreadable: the resource or a texture it names is not in the corpus.
enum class StockSlot : u8 { Found, Absent, Unreadable };

StockSlot fetch_stock_slot(CorpusLightmapProvider& provider, render::LightMapSlot slot, render::TextureBlobs& out, u64& id) {
    std::vector<u8> bytes;
    std::string error;
    render::LightMapData data;
    if (!provider.fetch_light_maps(bytes) || !render::decode_light_map_resource(bytes, data, error)) return StockSlot::Unreadable;
    for (const render::LightMapPage& page : data.pages) {
        if (page.empty() || page.wants_engine_default(slot)) continue;
        id = page.texture(slot);
        return provider.fetch_texture(static_cast<Symbol64>(id), out) ? StockSlot::Found : StockSlot::Unreadable;
    }
    return StockSlot::Absent;
}

// The stock maps the fit reads. The sun shadow (DirOcc) map only fits a sun's occluders, so a level without a sun
// needs none.
std::vector<render::LightMapSlot> fit_stock_slots(bool sun) {
    std::vector<render::LightMapSlot> slots{render::LightMapSlot::Gi, render::LightMapSlot::Ao0, render::LightMapSlot::PunctualOcclusion};
    if (sun) slots.push_back(render::LightMapSlot::DirLightOcclusion);
    return slots;
}

struct AbsentStockMap {
    std::string reason_id, text;
};

// Why the level has no stock map for the fit to read, from its lightmap resource alone; empty when every map the fit
// reads is named. A resource that does not decode is not this: the texture fetch reports it.
AbsentStockMap absent_stock_map(CorpusLightmapProvider& provider, bool sun) {
    std::vector<u8> bytes;
    std::string error;
    render::LightMapData data;
    if (!provider.fetch_light_maps(bytes) || !render::decode_light_map_resource(bytes, data, error)) return {};
    if (std::ranges::all_of(data.pages, [](const render::LightMapPage& p) { return p.empty(); }))
        return {"no_stock_lightmap", "it has no stock lightmap: its lightmap resource names no texture, so the game lights it with its engine defaults"};
    for (const render::LightMapSlot slot : fit_stock_slots(sun)) {
        if (std::ranges::any_of(data.pages, [&](const render::LightMapPage& p) { return !p.empty() && !p.wants_engine_default(slot); }))
            continue;
        switch (slot) {
            case render::LightMapSlot::Gi:
                return {"no_stock_gi_lightmap", "it has no stock GI lightmap: the game draws that map with its engine default"};
            case render::LightMapSlot::Ao0:
                return {"no_stock_ao_lightmap", "it has no stock ambient occlusion lightmap: the game draws that map with its engine default"};
            case render::LightMapSlot::PunctualOcclusion:
                return {"no_stock_light_shadow_lightmap", "it has no stock light shadow lightmap: the game draws that map with its engine default"};
            default:
                return {"no_stock_sun_shadow_lightmap",
                        "it has a sun but no stock sun shadow lightmap: the game draws that map with its engine default"};
        }
    }
    return {};
}

// A stock array's layer size from the texture header (cgtextureresource +196 width, +200 height): whole 4x4 blocks,
// 4..kSide texels a side. The lightmap UVs are normalised (bake_gbuffer.hlsl), so an array smaller than our
// kSide x kSide G-buffer either way spans the same charts. {} when the header is short or a side is out of range.
struct StockShape {
    u32 width = 0, rows = 0;
    bool operator==(const StockShape&) const = default;
};

StockShape stock_shape(const render::TextureBlobs& t) {
    if (t.resource.size() < 204) return {};
    u32 width = 0, rows = 0;
    std::memcpy(&width, t.resource.data() + 196, sizeof width);
    std::memcpy(&rows, t.resource.data() + 200, sizeof rows);
    const auto whole_blocks = [](u32 side) { return side >= 4 && side <= kSide && side % 4 == 0; };
    return whole_blocks(width) && whole_blocks(rows) ? StockShape{width, rows} : StockShape{};
}

double percentile(std::vector<double> v, double q) {
    if (v.empty()) return 0;
    const std::size_t k = std::min(v.size() - 1, static_cast<std::size_t>(q * static_cast<double>(v.size())));
    std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(k), v.end());
    return v[k];
}

std::string ev_text(const std::map<u32, double>& ev) {
    std::string out;
    for (const auto& [set, v] : ev) {
        char cell[32];
        std::snprintf(cell, sizeof cell, "%s%u:%+.4f", out.empty() ? "" : ",", set, v);
        out += cell;
    }
    return out;
}

// Brings the light strips and light sheets, as gathered for the fit, to what in.assignment gives them.
void scale_own_glow(bakes::BakeInputs& in) {
    const f32 strips = bakes::light_strip_scale(in.assignment);
    for (bakes::BakeInstance& i : in.instances) i.emission_scale = (i.flags & bakes::kLightStrip) != 0 ? strips : 1.f;
    const f32 sheets = bakes::light_sheet_scale(in.assignment);
    if (sheets == 1.f) return;
    for (bakes::BakeMaterial& m : in.materials)
        if (m.light_sheet && !m.law_glow)
            m.emissive_factor = {m.emissive_factor.r * sheets, m.emissive_factor.g * sheets, m.emissive_factor.b * sheets};
}

// Gives each material of L's the strength in.assignment holds for it. `in` holds L's materials as gathered.
void scale_single_glows(bakes::BakeInputs& in, const std::vector<u32>& glows) {
    for (const u32 g : glows) {
        bakes::BakeMaterial& m = in.materials[g];
        const auto given = std::ranges::find(in.assignment.emissive_scales, m.key, &std::pair<u64, bakes::Rgb>::first);
        if (given == in.assignment.emissive_scales.end()) continue;
        if (bakes::dark_sheet(m)) bakes::light_dark_sheet(m, given->second);
        else m.emissive_factor = bakes::bake_emission(m.emissive_factor, &given->second, {});
    }
}

// The level's strongest ordinary glows and its largest dark sheets.
std::vector<u32> single_glows(const bakes::BakeInputs& in) {
    std::vector<double> area(in.materials.size());
    for (const bakes::BakeInstance& inst : in.instances) {
        if ((inst.flags & bakes::kLightStrip) != 0) continue;
        const auto& w = inst.world.m;
        for (u32 k = 0; k < inst.ref_count; ++k) {
            const bakes::MeshRef& ref = in.refs[inst.first_ref + k];
            if (!ref.occluder && k != 0) continue;
            const bakes::BakeMesh& mesh = in.meshes[ref.mesh];
            for (const bakes::MaterialRange& range : mesh.ranges) {
                if (range.material >= area.size()) continue;
                for (u32 x = range.first_index; x + 2 < range.first_index + range.index_count; x += 3) {
                    f32 a[3], b[3];
                    const Vec3 p = mesh.positions[mesh.indices[x]], q = mesh.positions[mesh.indices[x + 1]], r = mesh.positions[mesh.indices[x + 2]];
                    for (int c = 0; c < 3; ++c) {
                        a[c] = w[c][0] * (q.x - p.x) + w[c][1] * (q.y - p.y) + w[c][2] * (q.z - p.z);
                        b[c] = w[c][0] * (r.x - p.x) + w[c][1] * (r.y - p.y) + w[c][2] * (r.z - p.z);
                    }
                    area[range.material] += 0.5 * std::hypot(a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]);
                }
            }
        }
    }
    std::vector<std::pair<double, u32>> own, dark;
    for (u32 i = 0; i < in.materials.size(); ++i) {
        const bakes::BakeMaterial& m = in.materials[i];
        if (area[i] <= 0) continue;
        if (bakes::dark_sheet(m)) dark.emplace_back(area[i], i);
        const f32 glow[3] = {m.emissive_factor.r, m.emissive_factor.g, m.emissive_factor.b};
        double power = area[i] * bakes::fit_luminance(glow);
        if (m.emissive_texture < in.textures.size()) power *= bakes::mean_texture_luminance(in.textures[m.emissive_texture]);
        if (!m.light_sheet && power > 0) own.emplace_back(power, i);
    }
    std::vector<u32> out;
    for (auto* kind : {&own, &dark}) {
        std::ranges::sort(*kind, std::greater<>());
        for (std::size_t i = 0; i < std::min<std::size_t>(kind->size(), kMaxGlowsOfAKind); ++i) out.push_back((*kind)[i].second);
    }
    return out;
}

// Bakes the level's live lamps whole, at the strength in.assignment gives them, when it routes them InGi. `in` holds
// L's lights as gathered.
void bake_live_lamps(bakes::BakeInputs& in, const std::vector<u32>& classes) {
    if (in.assignment.spot.route != bakes::LightRoute::InGi) return;
    const f32 scale = bakes::live_lamp_scale(in.assignment);
    for (std::size_t i = 0; i < in.lights.size(); ++i) {
        if (classes[i] != bakes::kFitSpot && classes[i] != bakes::kFitPoint) continue;
        in.lights[i].rule = in.assignment.spot;
        in.lights[i].intensity *= scale;
    }
}

}  // namespace

Diagnostic refusal(std::string message, std::string subject) {
    return {Severity::Blocking, "BAKE.LIGHTING.DERIVE", std::move(message), std::move(subject), {}};
}

std::string lighting_sidecar_text(const DerivedLighting& d) {
    std::string out;
    out += "method=" + std::to_string(d.method_version) + "\n";
    if (!d.level.empty()) out += "level=" + d.level + "\n";
    out += "stock_lightmap_sha256=" + d.stock_sha256 + "\n";
    out += "law_sha256=" + d.law_sha256 + "\n";
    out += "samples=" + std::to_string(d.samples) + "\n";
    if (!d.gather_digest.empty()) out += "gather_digest=" + d.gather_digest + "\n";
    out += "even_ev=" + ev_text(d.even_ev) + "\n";
    out += "odd_ev=" + ev_text(d.odd_ev) + "\n";
    out += "assignment=" + bakes::serialise(d.assignment);
    return out;
}

void stamp_fit_quality(DerivedLighting& d) {
    const double worst = bakes::worst_set_ev(d.odd_ev);
    d.assignment.fit_error_ev = static_cast<f32>(worst);
    d.assignment.status = !d.odd_ev.empty() && worst <= bakes::kLightingGateEv ? bakes::CalibrationStatus::Calibrated
                                                                              : bakes::CalibrationStatus::Approximate;
}

std::string stock_lightmap_sha256(const std::filesystem::path& corpus, const std::string& level) {
    CorpusLightmapProvider provider(corpus, level);
    std::vector<u8> bytes;
    if (!provider.fetch_light_maps(bytes) || bytes.empty()) return {};
    Result<model::Sha256> sha = persist::sha256(bytes);
    return sha.ok() ? persist::sha256_hex(sha.value()) : std::string();
}

void slices_irradiance(const f32 v[5][3], bool five, Vec3 n, f32 out[3]) {
    if (five) {
        for (int c = 0; c < 3; ++c) {
            const f32 taps[5] = {v[0][c], v[1][c], v[2][c], v[3][c], v[4][c]};
            out[c] = bakes::gi5_evaluate(taps, {0, 0, 1});
        }
        return;
    }
    const bakes::Texel4 t = bakes::gi4_from_slices(v);
    for (int c = 0; c < 3; ++c) out[c] = bakes::gi4_evaluate(t.dc[c], {t.dir[c][0], t.dir[c][1], t.dir[c][2]}, n);
}

Result<bakes::BakeInputs> gather_fit_inputs(const ExportSnapshot& unedited, const bakes::LightAssignment& law) {
    ExportSnapshot snapshot = unedited;
    bakes::LightAssignment with_strips = law;
    bakes::set_light_strip_scale(with_strips, 1.f);
    snapshot.document.level.law = bakes::serialise(with_strips);
    snapshot.bake_level_law = true;
    BakePipeline pipeline;
    return pipeline.gather(snapshot, bakes::BakeQuality::Final, {});
}

std::string sample_fit_level(rb::DxrBaker& dxr, const ExportSnapshot& unedited, bakes::BakeInputs in, LightFitLevel& L, bool keep_images) {
    L.name = unedited.level;
    L.in = std::move(in);
    Result<bakes::ChartPlan> plan = bakes::plan_charts(L.in);
    if (!plan.ok()) return "plan_charts refuses: " + first_error(plan.diagnostics());
    L.plan = std::move(plan.value());
    if (!L.plan.identity) return "the chart plan is not identity with stock, so texels do not pair";
    L.provisional = L.in.assignment;
    L.pictured = L.materials = L.in.materials;
    L.five = bakes::level_gi_encoding(L.in) == bakes::GiEncodingKind::Five;
    for (const bakes::BakeLight& l : L.in.lights) {
        L.classes.push_back(class_of(l));
        L.rules.push_back(l.rule);
        L.intensities.push_back(l.intensity);
        ++L.lights_of[L.classes.back()];
    }
    L.lights_of[kFitSunDirectInGi] = L.lights_of[bakes::kFitSun];
    L.lights_of[bakes::kFitAmbient] = L.lights_of[bakes::kFitEmissive] = 1;
    L.lights_of[kFitLightStrips] = static_cast<u32>(
        std::ranges::count_if(L.in.instances, [](const bakes::BakeInstance& i) { return (i.flags & bakes::kLightStrip) != 0; }));
    L.lights_of[kFitLightSheets] = static_cast<u32>(std::ranges::count_if(L.in.materials, [](const bakes::BakeMaterial& m) {
        return m.light_sheet && (m.emissive_factor.r > 0 || m.emissive_factor.g > 0 || m.emissive_factor.b > 0);
    }));
    L.lights_of[kFitLiveLamps] = L.lights_of[bakes::kFitSpot] + L.lights_of[bakes::kFitPoint];
    L.glows = single_glows(L.in);

    CorpusLightmapProvider provider(unedited.corpus, unedited.level);
    const bool sun = L.lights_of[bakes::kFitSun] != 0;
    if (const AbsentStockMap absent = absent_stock_map(provider, sun); !absent.reason_id.empty()) return absent.text;
    render::TextureBlobs gi, ao0, dir, pun;
    u64 gi_id = 0, other = 0;
    if (fetch_stock_slot(provider, render::LightMapSlot::Gi, gi, gi_id) != StockSlot::Found ||
        fetch_stock_slot(provider, render::LightMapSlot::Ao0, ao0, other) != StockSlot::Found ||
        (sun && fetch_stock_slot(provider, render::LightMapSlot::DirLightOcclusion, dir, other) != StockSlot::Found) ||
        fetch_stock_slot(provider, render::LightMapSlot::PunctualOcclusion, pun, other) != StockSlot::Found)
        return "a stock lightmap texture its lightmap resource names is not in the game files";
    // The stock array's layer count is the level's encoding (4 or 5 slices per set; the array may hold sets
    // past the last charted one). Gather's vote comes from BakeMesh::encoding, which nothing sets yet, so it
    // says 4 everywhere; the fit bakes stock's.
    const StockShape shape = stock_shape(gi);
    if (shape.width == 0) return "the stock GI texture's header gives no size of 4..1024 texels a side in whole 4x4 blocks";
    if (stock_shape(ao0) != shape || (sun && stock_shape(dir) != shape) || stock_shape(pun) != shape)
        return "the stock AO0/DirOcc/PunOcc arrays are not " + std::to_string(shape.width) + " x " + std::to_string(shape.rows) +
               " like the GI array";
    const u64 stock_width = shape.width, stock_height = shape.rows;
    const u64 layer = stock_width * stock_height;
    // Our texel (x, y) and the stock texel covering the same (u, v): column (2x + 1) w / 2kSide, row (2y + 1) h / 2kSide.
    // The identity when w = h = kSide.
    const auto stock_texel = [&](u64 t) {
        return (2 * (t / kSide) + 1) * stock_height / (2 * kSide) * stock_width + (2 * (t % kSide) + 1) * stock_width / (2 * kSide);
    };
    // Our texel holding that stock texel's centre; a sample whose stock texel centres in another chart is skipped.
    const auto centre_texel = [&](u64 st) {
        return (2 * (st / stock_width) + 1) * kSide / (2 * stock_height) * kSide + (2 * (st % stock_width) + 1) * kSide / (2 * stock_width);
    };
    const u64 stock_layers = gi.sidecar.size() > kDdsHeader ? (gi.sidecar.size() - kDdsHeader) / layer : 0;
    const bool fits5 = stock_layers % 5 == 0 && stock_layers / 5 >= L.plan.set_count;
    const bool fits4 = stock_layers % 4 == 0 && stock_layers / 4 >= L.plan.set_count;
    const bool exact5 = stock_layers == u64{L.plan.set_count} * 5, exact4 = stock_layers == u64{L.plan.set_count} * 4;
    if (exact4 == exact5 && fits4 == fits5)
        return "the stock GI array's " + std::to_string(stock_layers) + " layers are not 4 or 5 slices for each of " +
               std::to_string(L.plan.set_count) + " sets (layout unknown)";
    const bool stock_five = exact4 != exact5 ? exact5 : fits5;
    if (stock_five != L.five) {
        L.gather_encoding_wrong = true;
        const bakes::GiEncodingKind kind = stock_five ? bakes::GiEncodingKind::Five : bakes::GiEncodingKind::Four;
        L.in.encoding = kind;
        for (bakes::BakeMesh& m : L.in.meshes) m.encoding = kind;
        L.plan.level_slices = bakes::gi_slices_of(kind);
        for (u8& k : L.plan.set_slices) k = L.plan.level_slices;
        L.five = stock_five;
    }
    const u32 slices = L.five ? 5 : 4;
    if (gi.sidecar.size() < kDdsHeader + layer * slices * L.plan.set_count)
        return "the stock GI array holds fewer than set_count x " + std::to_string(slices) + " slices";
    if (ao0.sidecar.size() < kDdsHeader + layer * L.plan.set_count ||
        (sun && dir.sidecar.size() < kDdsHeader + layer / 2 * L.plan.set_count) || pun.sidecar.size() < kDdsHeader + layer / 2 * L.plan.set_count)
        return "a stock AO0/DirOcc/PunOcc array holds fewer than set_count layers";

    if (keep_images) {
        L.normals.assign(L.plan.set_count, {});
        L.stock_e.assign(L.plan.set_count, {});
    }
    std::vector<bool> charted(L.plan.set_count, false);
    for (const bakes::InstanceChart& c : L.plan.instances)
        if (c.set >= 0 && static_cast<u32>(c.set) < L.plan.set_count) charted[static_cast<u32>(c.set)] = true;
    Result<rb::SceneStats> scene = dxr.prepare_scene(L.in, rb::shell_instances(L.in));
    if (!scene.ok()) return "prepare_scene: " + first_error(scene.diagnostics());
    const std::vector<rb::TlasRow> rows(dxr.tlas_rows().begin(), dxr.tlas_rows().end());
    std::vector<Vec3> normals;
    std::vector<f32> stock;
    for (u32 set = 0; set < L.plan.set_count; ++set) {
        if (!charted[set]) continue;
        L.sets.push_back(set);
        Result<std::vector<gpu::Texel>> texels = dxr.build_gbuffer(L.in, L.plan, set, true);
        if (!texels.ok()) return "build_gbuffer: " + first_error(texels.diagnostics());
        std::vector<std::vector<u16>> s(slices);
        for (u32 i = 0; i < slices; ++i)
            s[i] = codecs::decode_bc6h_uf16({gi.sidecar.data() + kDdsHeader + layer * (u64{set} * slices + i), layer}, shape.width, shape.rows);
        normals.assign(kSetTexels, Vec3{NAN, 0, 0});
        stock.assign(kSetTexels * 3, 0.f);
        parallel_for(kSetTexels, [&](std::size_t t) {
            const gpu::Texel& x = texels.value()[t];
            if (x.instance == bakes::kNoIndex) return;
            const u64 st = stock_texel(t);
            normals[t] = {x.nrm[0], x.nrm[1], x.nrm[2]};
            f32 v[5][3];
            for (u32 i = 0; i < slices; ++i)
                for (int c = 0; c < 3; ++c) v[i][c] = codecs::half_to_float(s[i][st * 4 + c]);
            slices_irradiance(v, L.five, normals[t], &stock[t * 3]);
        });
        const std::size_t first = L.samples.size();
        u32 in_chart = 0;
        for (u64 t = 0; t < kSetTexels; ++t) {
            const gpu::Texel& x = texels.value()[t];
            if (x.instance != bakes::kNoIndex && texels.value()[centre_texel(stock_texel(t))].instance != x.instance) continue;
            if (x.instance == bakes::kNoIndex || in_chart++ % kStride != 0) continue;
            if (x.instance >= rows.size() || rows[x.instance].instance >= L.in.instances.size())
                return "a G-buffer texel names a TLAS row outside the scene";
            bakes::FitSample smp;
            smp.set = set;
            smp.texel = static_cast<u32>(t);
            smp.chart = x.instance;   // the G-buffer's instance is the TLAS row: one (instance, mesh ref) chart
            smp.odd = chart_is_odd(L.in.instances[rows[x.instance].instance], rows[x.instance].ref);
            smp.n = normals[t];
            std::copy(&stock[t * 3], &stock[t * 3] + 3, smp.stock);
            L.samples.push_back(smp);
        }
        const std::vector<f32> a = codecs::decode_bc5_unorm({ao0.sidecar.data() + kDdsHeader + layer * set, layer}, shape.width, shape.rows);
        const std::vector<f32> d =
            sun ? codecs::decode_bc4_unorm({dir.sidecar.data() + kDdsHeader + layer / 2 * set, layer / 2}, shape.width, shape.rows) : std::vector<f32>();
        const std::vector<f32> p = codecs::decode_bc4_unorm({pun.sidecar.data() + kDdsHeader + layer / 2 * set, layer / 2}, shape.width, shape.rows);
        for (std::size_t i = first; i < L.samples.size(); ++i) {
            const u64 t = stock_texel(L.samples[i].texel);
            L.stock_ao.push_back(a[t * 2]);
            // Without a sun no fit reads DirOcc (choose_dirocc_occluders), and the level may have no such map.
            L.stock_dir.push_back(sun ? d[t] : NAN);
            L.stock_pun.push_back(p[t]);
        }
        if (keep_images) {
            L.normals[set] = std::move(normals);
            L.stock_e[set] = std::move(stock);
        }
    }
    if (L.samples.empty()) return "the level has no charted texels";
    std::vector<u8> scene_bytes;
    if (!L.in.volumes.empty() && provider.fetch_scene(scene_bytes)) {
        Result<codecs::SceneResource> stock_scene = codecs::decode_scene_resource(scene_bytes);
        Result<codecs::IrradianceVolumesData> block =
            stock_scene.ok() ? codecs::decode_irradiance_volumes(stock_scene.value().irradiance_volumes) : Result<codecs::IrradianceVolumesData>(std::vector<Diagnostic>{});
        if (block.ok() && block.value().volumes.size() == L.in.volumes.size()) {
            for (const codecs::IrradianceVolume& v : block.value().volumes) {
                const std::size_t first = L.stock_probes.size();
                L.stock_probes.resize(first + v.samplecount * 12);
                std::memcpy(&L.stock_probes[first], &block.value().samples[v.sampleoffset / 24], v.samplecount * 24);
            }
        }
    }
    std::vector<double> lums;
    lums.reserve(L.samples.size());
    for (const bakes::FitSample& s : L.samples) lums.push_back(bakes::fit_luminance(s.stock));
    L.median = std::max(1e-6, percentile(std::move(lums), 0.5));
    return {};
}

void restore_fit_inputs(LightFitLevel& L) {
    L.in.assignment = L.provisional;
    L.in.materials = L.materials;
    for (std::size_t i = 0; i < L.in.lights.size(); ++i) {
        L.in.lights[i].rule = L.rules[i];
        L.in.lights[i].intensity = L.intensities[i];
    }
    scale_own_glow(L.in);
}

void set_fit_reflectance(LightFitLevel& L, bakes::Reflectance r) {
    bakes::set_law_reflectance(L.provisional, r);
    L.materials = L.pictured;
    for (bakes::BakeMaterial& m : L.materials) bakes::set_reflectance(m, L.in.textures, r);
    L.source_e.clear();
    restore_fit_inputs(L);
}

void add_volume_cells(LightFitLevel& L, const model::Document& doc) {
    const std::vector<bakes::BakeLight> cells = bakes::document_volume_emitters(doc, static_cast<u32>(L.in.lights.size()));
    for (const bakes::BakeLight& cell : cells) {
        L.in.lights.push_back(cell);
        L.rules.push_back(cell.rule);
        L.intensities.push_back(cell.intensity);
        L.classes.push_back(kFitVolumeCells);
    }
    L.lights_of[kFitVolumeCells] += static_cast<u32>(cells.size());
}

namespace {
// One source alone: ambient of unit radiance (the law's ambient model), emissive at scale 1, or one light
// class's bounce; kFitSunDirectInGi routes the sun InGi (the rejected route); kFitLightStrips and kFitLightSheets:
// that glow at the law's emissive scale; kFitLiveLamps: the spots and points without a shadow channel, direct light
// and bounce; kFitGlows and up: one material's glow at the law's emissive scale, or a dark sheet's at radiance 1.
void configure_source(LightFitLevel& L, u32 source, u32 bounces) {
    restore_fit_inputs(L);
    bakes::LightAssignment& a = L.in.assignment;
    a.bounces = bounces;
    a.ambient = source == bakes::kFitAmbient ? L.provisional.ambient : bakes::AmbientModel::None;
    a.ambient_radiance = {1, 1, 1};
    const bool glow = source == bakes::kFitEmissive || source == kFitLightStrips || source == kFitLightSheets || source >= kFitGlows;
    a.emissive.route = glow ? bakes::LightRoute::InGi : bakes::LightRoute::Ignored;
    for (bakes::BakeInstance& i : L.in.instances)
        i.emission_scale = ((i.flags & bakes::kLightStrip) != 0) == (source == kFitLightStrips) ? 1.f : 0.f;
    if (source >= kFitGlows) {
        const u32 own = L.glows[source - kFitGlows];
        for (u32 i = 0; i < L.in.materials.size(); ++i)
            if (i != own) L.in.materials[i].emissive_factor = {};
        if (bakes::BakeMaterial& m = L.in.materials[own]; bakes::dark_sheet(m)) bakes::light_dark_sheet(m, {1, 1, 1});
    } else {
        for (bakes::BakeMaterial& m : L.in.materials)
            if (source != kFitLightStrips && m.light_sheet != (source == kFitLightSheets)) m.emissive_factor = {};
    }
    for (std::size_t i = 0; i < L.in.lights.size(); ++i) {
        bakes::LightRule& rule = L.in.lights[i].rule;
        const u32 k = L.classes[i];
        rule.bounce_in_gi = k == source || (source == kFitSunDirectInGi && k == bakes::kFitSun);
        if ((L.in.lights[i].usage & bakes::kLightUsageRuntime) == 0 || k == kFitVolumeCells)
            rule.route = k == source ? bakes::LightRoute::InGi : bakes::LightRoute::Ignored;
        if (source == kFitSunDirectInGi && k == bakes::kFitSun) rule.route = bakes::LightRoute::InGi;
        if (source == kFitLiveLamps && (k == bakes::kFitSpot || k == bakes::kFitPoint))
            rule = {bakes::LightRoute::InGi, true};
    }
    // Gather scaled every emissive factor by the gathered row's scale: undo it, so this source is scale 1.
    if (source == bakes::kFitEmissive && L.provisional.emissive_scale > 0) {
        const f32 unscale = 1.f / L.provisional.emissive_scale;
        for (bakes::BakeMaterial& m : L.in.materials)
            m.emissive_factor = {m.emissive_factor.r * unscale, m.emissive_factor.g * unscale, m.emissive_factor.b * unscale};
    }
}
}  // namespace

std::string bake_fit_source(rb::DxrBaker& dxr, LightFitLevel& L, u32 source, u32 bounces, u32 samples, FitProgress* fit_progress) {
    FitProgress unwatched;
    FitProgress& p = fit_progress ? *fit_progress : unwatched;
    if (p.cancel) return "cancelled";
    configure_source(L, source, bounces);
    const bakes::LightTree tree = bakes::build_light_tree(L.in);
    const auto done = [&L](std::string why) {
        restore_fit_inputs(L);
        return why;
    };
    // The scene on the device holds each surface's glow, and the last source left its own there.
    if (L.lights_of[kFitLightStrips] != 0 || L.lights_of[kFitLightSheets] != 0 || !L.glows.empty())
        if (Result<rb::SceneStats> scene = dxr.prepare_scene(L.in, rb::shell_instances(L.in)); !scene.ok())
            return done(first_error(scene.diagnostics()));
    if (Status s = dxr.set_lights(tree.lights); !s.ok()) return done(first_error(s.diagnostics()));
    if (Status s = dxr.prepare_gi(L.in, tree); !s.ok()) return done(first_error(s.diagnostics()));
    if (Result<rb::RayRates> r = dxr.measure(1u << 21); !r.ok()) return done(first_error(r.diagnostics()));
    std::vector<f32>& e = L.source_e[{bounces, source}];
    e.assign(L.samples.size() * 3, 0.f);
    const f32 inv = 1.f / static_cast<f32>(samples);
    std::size_t first = 0;
    for (const u32 set : L.sets) {
        if (Result<std::vector<gpu::Texel>> g = dxr.build_gbuffer(L.in, L.plan, set, false); !g.ok()) return done(first_error(g.diagnostics()));
        Result<rb::TileRun> run = dxr.run_gi_tiles(set, samples, 1, p.bake, p.cancel);
        if (!run.ok() || p.cancel) {
            L.source_e.erase({bounces, source});
            return done(p.cancel ? std::string("cancelled")
                               : "source " + std::to_string(source) + " set " + std::to_string(set) + ": " + first_error(run.diagnostics()));
        }
        Result<std::vector<gpu::Accum>> accum = dxr.read_accumulators();
        if (!accum.ok()) return done(first_error(accum.diagnostics()));
        std::size_t end = first;
        while (end < L.samples.size() && L.samples[end].set == set) ++end;
        parallel_for(end - first, [&](std::size_t j) {
            const bakes::FitSample& s = L.samples[first + j];
            f32 sh[27];
            for (int k = 0; k < 27; ++k) sh[k] = accum.value()[s.texel].sh[k] * inv;
            for (int c = 0; c < 3; ++c) e[(first + j) * 3 + c] = sh9_irradiance(sh, c, s.n);
        });
        first = end;
    }
    return done({});
}

bakes::FitProblem fit_problem(const LightFitLevel& L, u32 bounces) {
    bakes::FitProblem f;
    f.samples = L.samples;
    f.median = L.median;
    for (u32 s = 0; s < bakes::kFitSources; ++s)
        if (auto it = L.source_e.find({bounces, s}); it != L.source_e.end()) f.columns[s] = it->second;
    if (auto it = L.source_e.find({bounces, kFitVolumeCells}); it != L.source_e.end()) f.fixed = it->second;
    if (auto it = L.source_e.find({bounces, kFitLightStrips}); it != L.source_e.end()) f.strips = it->second;
    if (auto it = L.source_e.find({bounces, kFitLightSheets}); it != L.source_e.end()) f.sheets = it->second;
    if (auto it = L.source_e.find({bounces, kFitLiveLamps}); it != L.source_e.end()) f.lamps = it->second;
    return f;
}

void apply_fit_row(LightFitLevel& L, const bakes::FitRow& r, u32 bounces, bakes::DirOccOccluders occluders) {
    restore_fit_inputs(L);
    bakes::LightAssignment& a = L.in.assignment;
    a.bounces = bounces;
    const bool sky = r.ambient[0] > 0 || r.ambient[1] > 0 || r.ambient[2] > 0;
    a.ambient = sky ? L.provisional.ambient : bakes::AmbientModel::None;
    using Radiance = decltype(a.ambient_radiance);
    a.ambient_radiance = sky ? Radiance{r.ambient[0], r.ambient[1], r.ambient[2]} : Radiance{};
    a.emissive.route = r.emissive > 0 ? bakes::LightRoute::InGi : bakes::LightRoute::Ignored;
    // gather scaled every emissive factor by the gathered scale; rescale to the row's
    const f32 rescale = L.provisional.emissive_scale > 0 ? r.emissive / L.provisional.emissive_scale : 0.f;
    a.emissive_scale = r.emissive > 0 ? r.emissive : L.provisional.emissive_scale;
    for (bakes::BakeMaterial& m : L.in.materials)
        m.emissive_factor = {m.emissive_factor.r * rescale, m.emissive_factor.g * rescale, m.emissive_factor.b * rescale};
    bakes::set_light_strip_scale(a, r.strips);
    if (L.lights_of[kFitLightSheets] != 0) bakes::set_light_sheet_scale(a, r.sheets);
    scale_own_glow(L.in);
    constexpr u32 k0 = bakes::kFitFirstClass;
    a.directional.bounce_in_gi = r.flag[bakes::kFitSun - k0];
    a.secondary_directional.bounce_in_gi = r.flag[bakes::kFitSecondaryDirectional - k0];
    // Stock holds no bounce of its runtime PunOcc lights (LIGHTFIX: arena's goal housings read 0.005 in stock,
    // 0.24-0.33 with it baked); a light the runtime does not add still bakes, by its own usage rule.
    a.punocc_punctual.bounce_in_gi = false;
    a.spot.bounce_in_gi = r.flag[bakes::kFitSpot - k0];
    a.point.bounce_in_gi = r.flag[bakes::kFitPoint - k0];
    if (r.lamps > 0) {
        a.spot = a.point = {bakes::LightRoute::InGi, true};
        bakes::set_live_lamp_scale(a, r.lamps);
    }
    a.dirocc_occluders = occluders;
    for (std::size_t i = 0; i < L.in.lights.size(); ++i) {
        if (L.classes[i] == kFitVolumeCells) continue;   // their own rule, at their own power
        const bool runtime_punocc = L.classes[i] == bakes::kFitPunOccPunctual && (L.in.lights[i].usage & bakes::kLightUsageRuntime) != 0;
        L.in.lights[i].rule.bounce_in_gi = !runtime_punocc && r.flag[L.classes[i] - k0];
    }
    bake_live_lamps(L.in, L.classes);
}

Result<bakes::RawLighting> bake_fit_level(rb::DxrBaker& dxr, LightFitLevel& L, u32 samples, u32 seed, FitProgress* fit_progress) {
    // The law is fitted to the GI as sampled: no smoothing, no seam stitch, no gutters, whatever the preset ships.
    const bakes::BakePreset kept = L.in.preset;
    L.in.preset.texel_samples = samples;
    L.in.preset.gi_smooth_radius = 0;
    L.in.preset.dilate_gutters = false;
    L.in.preset.stitch_seams = false;
    const bakes::LightTree tree = bakes::build_light_tree(L.in);
    FitProgress unwatched;
    FitProgress& p = fit_progress ? *fit_progress : unwatched;
    Result<bakes::RawLighting> raw = rb::bake_lightmaps(dxr, L.in, L.plan, tree, p.bake, p.cancel, nullptr, seed);
    L.in.preset = kept;
    return raw;
}

namespace {
constexpr u32 kGroundSamples = 256;   // the Preview preset's volume_samples: the fit is three medians over every probe

// Per probe and channel, the irradiance facing up and facing down through the engine's volume law.
struct UpDown { std::vector<f32> up, down; };   // 3 per probe

UpDown probe_up_down(std::span<const u16> halves) {
    const std::size_t probes = halves.size() / 12;
    UpDown out{std::vector<f32>(probes * 3), std::vector<f32>(probes * 3)};
    for (std::size_t p = 0; p < probes; ++p) {
        for (int c = 0; c < 3; ++c) {
            f32 s[4];
            for (int k = 0; k < 4; ++k) s[k] = codecs::half_to_float(halves[p * 12 + c * 4 + k]);
            const Vec3 dir{2 * s[3] - 1, 2 * s[1] - 1, 2 * s[2] - 1};
            out.up[p * 3 + c] = bakes::gi4_evaluate(s[0], dir, {0, 1, 0});
            out.down[p * 3 + c] = bakes::gi4_evaluate(s[0], dir, {0, -1, 0});
        }
    }
    return out;
}

// Every probe's 12 halves, volume order, as the stock block holds them; empty if the bake fails or is cancelled.
// One step of the running stage.
std::vector<u16> bake_probe_halves(rb::DxrBaker& dxr, const bakes::BakeInputs& in, FitProgress& progress) {
    Result<bakes::RawVolumes> raw = rb::bake_volumes(dxr, in, bakes::build_light_tree(in), progress.bake, progress.cancel);
    progress.step();
    std::vector<u16> halves;
    if (!raw.ok() || progress.cancel) return halves;
    for (const bakes::VolumeBake& v : raw.value().volumes) halves.insert(halves.end(), v.samples.begin(), v.samples.end());
    return halves;
}

std::optional<UpDown> bake_up_down(rb::DxrBaker& dxr, bakes::BakeInputs& in, bakes::Rgb ratio, FitProgress& progress) {
    in.assignment.ground_ratio = ratio;
    const std::vector<u16> halves = bake_probe_halves(dxr, in, progress);
    if (halves.empty()) return std::nullopt;
    return probe_up_down(halves);
}

// Per probe, the luminance of its irradiance averaged over the six axis normals (the volume gates' measure).
std::vector<f32> probe_luminance(std::span<const u16> halves) {
    constexpr Vec3 kAxes[6] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
    constexpr f32 kLuma[3] = {0.2126f, 0.7152f, 0.0722f};
    std::vector<f32> out(halves.size() / 12);
    for (std::size_t p = 0; p < out.size(); ++p) {
        for (int c = 0; c < 3; ++c) {
            f32 s[4];
            for (int k = 0; k < 4; ++k) s[k] = codecs::half_to_float(halves[p * 12 + c * 4 + k]);
            const Vec3 dir{2 * s[3] - 1, 2 * s[1] - 1, 2 * s[2] - 1};
            for (const Vec3& axis : kAxes) out[p] += kLuma[c] * bakes::gi4_evaluate(s[0], dir, axis) / 6.f;
        }
    }
    return out;
}

// Pearson correlation of log luminance over the probes in `use` lit in both.
f32 log_luminance_corr(const std::vector<f32>& a, const std::vector<f32>& b, std::span<const u8> use) {
    double n = 0, sa = 0, sb = 0, saa = 0, sbb = 0, sab = 0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (!use[i] || !(a[i] > 1e-4f) || !(b[i] > 1e-4f)) continue;
        const double x = std::log(a[i]), y = std::log(b[i]);
        n += 1, sa += x, sb += y, saa += x * x, sbb += y * y, sab += x * y;
    }
    const double va = saa - sa * sa / n, vb = sbb - sb * sb / n;
    return n < 2 || !(va > 0) || !(vb > 0) ? 0.f : static_cast<f32>((sab - sa * sb / n) / std::sqrt(va * vb));
}

f32 median_of(std::vector<f32>& v) {
    std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(v.size() / 2), v.end());
    return v[v.size() / 2];
}
}  // namespace

std::optional<bakes::Rgb> fit_ground_ratio(rb::DxrBaker& dxr, const LightFitLevel& L, const bakes::LightAssignment& row,
                                           FitProgress* progress) {
    FitProgress unwatched;
    FitProgress& p = progress ? *progress : unwatched;
    if (p.cancel || L.stock_probes.empty() || row.ambient == bakes::AmbientModel::None) return std::nullopt;
    bakes::BakeInputs in = L.in;
    in.assignment = row;
    scale_own_glow(in);
    scale_single_glows(in, L.glows);
    bake_live_lamps(in, L.classes);
    in.preset.volume_samples = kGroundSamples;
    const UpDown stock = probe_up_down(L.stock_probes);
    const std::vector<u8> fit_half = bakes::fit_half_mask(in.volumes);
    if (fit_half.size() * 3 != stock.up.size()) return std::nullopt;
    const std::optional<UpDown> none = bake_up_down(dxr, in, {0, 0, 0}, p);
    if (!none) return std::nullopt;
    const std::optional<UpDown> unit = bake_up_down(dxr, in, {1, 1, 1}, p);
    if (!unit || none->up.size() != stock.up.size() || unit->up.size() != stock.up.size()) return std::nullopt;
    // The ground sky's signature is the probes' down/up asymmetry, not their level: matching the median
    // log(down / up) leaves a level wrong for other reasons (arena's backstage) out of the ratio.
    // Only probes the ground sky reaches: at ratio 1 it gives at least a tenth of their light facing down.
    // Elsewhere the asymmetry is the level's own bounce, which the sky must not absorb (an enclosed level
    // would fit 0); a level with fewer than 100 such probes keeps the uniform sky. Only the fit half: the
    // probe gates judge the other.
    constexpr f32 kDark = 1e-6f;
    constexpr f32 kMaxRatio = 1e4f;
    constexpr f32 kGroundShare = 0.1f;
    constexpr std::size_t kMinProbes = 100;
    std::vector<u8> used(stock.up.size());
    for (std::size_t i = 0; i < used.size(); ++i)
        used[i] = fit_half[i / 3] && stock.up[i] > kDark && stock.down[i] > kDark && (*unit).down[i] - (*none).down[i] >= kGroundShare * (*unit).down[i];
    std::array<f32, 3> target{};
    for (int c = 0; c < 3; ++c) {
        std::vector<f32> logs;
        for (std::size_t i = c; i < stock.up.size(); i += 3)
            if (used[i]) logs.push_back(std::log(stock.down[i] / stock.up[i]));
        if (logs.size() < kMinProbes) return std::nullopt;
        target[c] = median_of(logs);
    }
    // The probes are linear in the ground radiance but their fitted lobes are not quite: along the secant
    // through ratios 0 and 1 from an anchor bake, the ratio whose median asymmetry is stock's; then again
    // from a bake at that ratio.
    const auto solve = [&](const UpDown& anchor, f32 anchor_ratio, int c) {
        const auto asymmetry = [&](f32 k) {
            std::vector<f32> logs;
            logs.reserve(anchor.up.size() / 3);
            for (std::size_t i = c; i < anchor.up.size(); i += 3) {
                if (!used[i]) continue;
                const f32 up = anchor.up[i] + (k - anchor_ratio) * (unit->up[i] - none->up[i]);
                const f32 down = anchor.down[i] + (k - anchor_ratio) * (unit->down[i] - none->down[i]);
                logs.push_back(std::log(std::max(down, kDark) / std::max(up, kDark)));
            }
            return median_of(logs);
        };
        f32 lo = 0.f, hi = kMaxRatio;
        if (asymmetry(lo) >= target[c]) return lo;
        if (asymmetry(hi) <= target[c]) return hi;
        for (int step = 0; step < 40; ++step) {
            const f32 mid = std::sqrt(std::max(lo, 1e-4f) * hi);
            (asymmetry(mid) < target[c] ? lo : hi) = mid;
        }
        return 0.5f * (lo + hi);
    };
    std::array<f32, 3> first{};
    for (int c = 0; c < 3; ++c) first[c] = solve(*none, 0.f, c);
    const std::optional<UpDown> refined = bake_up_down(dxr, in, {first[0], first[1], first[2]}, p);
    if (!refined || refined->up.size() != stock.up.size()) return std::nullopt;
    std::array<f32, 3> ratio{};
    for (int c = 0; c < 3; ++c) {
        ratio[c] = solve(*refined, first[c], c);
        if (!std::isfinite(ratio[c])) return std::nullopt;
    }
    return bakes::Rgb{ratio[0], ratio[1], ratio[2]};
}

std::optional<f32> fit_outside_sky_range(rb::DxrBaker& dxr, const LightFitLevel& L, const bakes::LightAssignment& row,
                                         FitProgress* progress) {
    FitProgress unwatched;
    FitProgress& p = progress ? *progress : unwatched;
    if (p.cancel || L.stock_probes.empty() || row.ambient != bakes::AmbientModel::ShortRangeSky) return std::nullopt;
    bool any_outside = false;
    for (const bakes::VolumeSpec& spec : L.in.volumes)
        for (u32 z = 0; z < spec.nz && !any_outside; ++z)
            for (u32 y = 0; y < spec.ny && !any_outside; ++y)
                for (u32 x = 0; x < spec.nx && !any_outside; ++x)
                    any_outside = !bakes::in_visibility_volumes(L.in.visibility_volumes, bakes::volume_probe_position(spec, x, y, z));
    if (!any_outside) return std::nullopt;
    bakes::BakeInputs in = L.in;
    in.assignment = row;
    scale_own_glow(in);
    scale_single_glows(in, L.glows);
    bake_live_lamps(in, L.classes);
    in.preset.volume_samples = kGroundSamples;
    const std::vector<f32> stock = probe_luminance(L.stock_probes);
    const std::vector<u8> fit_half = bakes::fit_half_mask(in.volumes);
    if (fit_half.size() != stock.size()) return std::nullopt;
    f32 best_range = 0.f, best_corr = -INFINITY;
    for (const f32 range : kOutsideSkyRanges) {
        in.assignment.outside_sky_range = range;
        const std::vector<u16> halves = bake_probe_halves(dxr, in, p);
        if (halves.size() != L.stock_probes.size()) return std::nullopt;
        const f32 corr = log_luminance_corr(probe_luminance(halves), stock, fit_half);
        if (corr > best_corr) best_corr = corr, best_range = range;
    }
    return best_range;
}

DirOccChoice choose_dirocc_occluders(rb::DxrBaker& dxr, LightFitLevel& L, FitProgress* progress) {
    DirOccChoice choice{L.provisional.dirocc_occluders, {}};
    if (L.lights_of[bakes::kFitSun] == 0) return choice;
    FitProgress unwatched;
    FitProgress& p = progress ? *progress : unwatched;
    constexpr bakes::DirOccOccluders kPolicies[] = {bakes::DirOccOccluders::AllGeometry, bakes::DirOccOccluders::ExcludeShell,
                                                    bakes::DirOccOccluders::None};
    static_assert(std::size(kPolicies) == kSunShadowBakes);
    double best = INFINITY;
    for (const bakes::DirOccOccluders o : kPolicies) {
        restore_fit_inputs(L);
        L.in.assignment.dirocc_occluders = o;
        Result<bakes::RawLighting> raw = bake_fit_level(dxr, L, kDirOccSamples, 1, &p);
        p.step();
        if (p.cancel) break;
        if (!raw.ok()) continue;
        double sum = 0;
        std::size_t n = 0;
        for (std::size_t i = 0; i < L.samples.size(); ++i) {
            const bakes::FitSample& s = L.samples[i];
            if (s.odd) continue;
            sum += std::fabs(raw.value().dir_occ[u64{s.set} * kSetTexels + s.texel] / 255.0 - L.stock_dir[i]);
            ++n;
        }
        const double mean = sum / static_cast<double>(std::max<std::size_t>(n, 1));
        choice.mean_error.emplace_back(o, mean);
        if (mean < best) {
            best = mean;
            choice.chosen = o;
        }
    }
    restore_fit_inputs(L);
    return choice;
}

namespace {
u32 source_count(const LightFitLevel& L) { return kFitGlows + static_cast<u32>(L.glows.size()); }

bool source_to_bake(const LightFitLevel& L, u32 bounces, u32 s) {
    return s != kFitSunDirectInGi && (s >= kFitGlows || L.lights_of[s] != 0) && !L.source_e.contains({bounces, s});
}

u32 sources_to_bake(const LightFitLevel& L, u32 bounces) {
    u32 n = 0;
    for (u32 s = 0; s < source_count(L); ++s) n += source_to_bake(L, bounces, s);
    return n;
}

constexpr u32 kReflectanceTrials = 1 + static_cast<u32>(std::size(bakes::kReflectances));   // the pictures first

// Every source of L not baked yet, one after the other. Empty on success or when cancelled.
std::string bake_sources(rb::DxrBaker& dxr, LightFitLevel& L, u32 bounces, u32 samples, FitProgress& p) {
    for (u32 s = 0; s < source_count(L); ++s) {
        if (!source_to_bake(L, bounces, s)) continue;
        std::string why = bake_fit_source(dxr, L, s, bounces, samples, &p);
        if (p.cancel) return {};
        if (!why.empty()) return why;
        p.step();
    }
    return {};
}

bakes::GlowFit fit_sources(const LightFitLevel& L, const bakes::FitProblem& problem, const bakes::LightAssignment& law) {
    std::vector<bakes::GlowSource> glows;
    for (u32 i = 0; i < L.glows.size(); ++i)
        glows.push_back({L.source_e.at({law.bounces, kFitGlows + i}), !bakes::dark_sheet(L.materials[L.glows[i]])});
    return bakes::fit_row_and_glows(problem, glows, law.emissive_scale);
}

// Leaves L with the reflectance whose fitted sources come nearest stock on the held-out charts: the pictures', unless
// another takes away kMinReflectanceGain of the error. Judged on short bakes and every 8th sample. Empty on success or
// when cancelled.
std::string choose_reflectance(rb::DxrBaker& dxr, LightFitLevel& L, const bakes::LightAssignment& law, FitProgress& p) {
    std::vector<bakes::FitSample> all = std::move(L.samples);
    L.samples.clear();
    for (std::size_t i = 0; i < all.size(); i += 8) L.samples.push_back(all[i]);
    const auto trial = [](std::size_t i) { return i == 0 ? bakes::Reflectance{} : bakes::kReflectances[i - 1]; };
    std::vector<double> errors;
    std::string why;
    for (u32 i = 0; i < kReflectanceTrials; ++i) {
        set_fit_reflectance(L, trial(i));
        why = bake_sources(dxr, L, law.bounces, kReflectanceTrialSamples, p);
        if (p.cancel || !why.empty()) break;
        const bakes::FitProblem problem = fit_problem(L, law.bounces);
        if (!bakes::unusable_fit_level(problem).reason_id.empty()) break;   // the real fit says so to the user
        errors.push_back(fit_sources(L, problem, law).held_out_error);
    }
    L.samples = std::move(all);
    set_fit_reflectance(L, trial(bakes::nearest_trial(errors, bakes::kMinReflectanceGain)));
    return why;
}
}  // namespace

u32 fit_planned_bakes(const LightFitLevel& L, u32 bounces) {
    return (L.lights_of[bakes::kFitSun] != 0 ? kSunShadowBakes : 0) + (kReflectanceTrials + 1) * sources_to_bake(L, bounces) +
           (L.stock_probes.empty() ? 0 : kGroundSkyBakes + kSkyRangeBakes);
}

Result<LevelFit> fit_level_lighting(rb::DxrBaker& dxr, LightFitLevel& L, const bakes::LightAssignment& law, const std::string& stock_sha256,
                                    FitProgress* progress, ExplicitSolve) {
    using R = Result<LevelFit>;
    const auto cancelled = [&] {
        return R(std::vector<Diagnostic>{{Severity::Blocking, "BAKE.LIGHTING.DERIVE_CANCELLED", L.name + ": the lighting fit was cancelled.", L.name, {}}});
    };
    FitProgress unwatched;
    FitProgress& p = progress ? *progress : unwatched;
    p.plan(fit_planned_bakes(L, law.bounces));
    LevelFit fit;
    p.begin(FitStage::SunShadows, L.lights_of[bakes::kFitSun] != 0 ? kSunShadowBakes : 0);
    fit.dirocc = choose_dirocc_occluders(dxr, L, &p);
    if (p.cancel) return cancelled();
    p.end_stage();
    p.begin(FitStage::LightSources, (kReflectanceTrials + 1) * sources_to_bake(L, law.bounces));
    std::string why = choose_reflectance(dxr, L, law, p);
    if (why.empty() && !p.cancel) why = bake_sources(dxr, L, law.bounces, kFitSourceSamples, p);
    if (p.cancel) return cancelled();
    if (!why.empty()) return R(std::vector<Diagnostic>{refusal(L.name + ": a unit-source bake failed: " + why, L.name)});
    p.begin(FitStage::RowFit, 1);
    bakes::FitProblem problem = fit_problem(L, law.bounces);
    if (const bakes::UnusableFit unusable = bakes::unusable_fit_level(problem); !unusable.reason_id.empty())
        return R(std::vector<Diagnostic>{{Severity::Blocking, std::string(kUnusableStockCode),
                                          L.name + ": the stock lightmap cannot calibrate this level: " + unusable.text + ".", L.name,
                                          unusable.reason_id}});
    // The level keeps the law's emitters and fits its own ambient uncapped: a stock map bakes its light field.
    const bakes::GlowFit own = fit_sources(L, problem, law);
    problem.fixed = own.fixed;
    fit.row = own.row;
    apply_fit_row(L, fit.row, law.bounces, fit.dirocc.chosen);
    bakes::LightAssignment a = L.in.assignment;
    for (std::size_t i = 0; i < L.glows.size(); ++i) {
        const bakes::BakeMaterial& m = L.materials[L.glows[i]];
        if (own.strengths[i] != (bakes::dark_sheet(m) ? 0.f : 1.f)) bakes::set_glow_scale(a, m.key, own.strengths[i]);
    }
    restore_fit_inputs(L);
    if (p.cancel) return cancelled();
    p.step();
    // The ground sky and the out-of-PVS range interact: the range is chosen under the first ratio, then the
    // ratio refitted under the chosen range.
    const bool probes = !L.stock_probes.empty();
    p.begin(FitStage::GroundSky, probes ? kGroundSkyBakes : 0);
    if (const std::optional<bakes::Rgb> ground = fit_ground_ratio(dxr, L, a, &p)) a.ground_ratio = *ground;
    if (p.cancel) return cancelled();
    p.end_stage();
    p.begin(FitStage::SkyRange, probes ? kSkyRangeBakes : 0);
    if (const std::optional<f32> range = fit_outside_sky_range(dxr, L, a, &p); range && *range != a.outside_sky_range) {
        a.outside_sky_range = *range;
        if (const std::optional<bakes::Rgb> ground = fit_ground_ratio(dxr, L, a, &p)) a.ground_ratio = *ground;
    }
    if (p.cancel) return cancelled();
    p.end_stage();
    a.source = "derived|" + stock_sha256;
    if (Status v = bakes::validate(a); !v.ok()) return R(std::vector<Diagnostic>{refusal(L.name + ": the fitted row does not validate: " + first_error(v.diagnostics()), L.name)});
    DerivedLighting& d = fit.derived;
    d.assignment = std::move(a);
    d.stock_sha256 = stock_sha256;
    d.law_sha256 = bakes::law_fit_key(law);
    d.samples = L.samples.size();
    const bakes::FitWeights w = bakes::weights_of(fit.row);
    d.even_ev = bakes::fit_set_ev(problem, w, false);
    d.odd_ev = bakes::fit_set_ev(problem, w, true);
    d.level = L.name;
    stamp_fit_quality(d);
    p.finish();
    return fit;
}

Result<std::string> gather_digest(const ExportSnapshot& unedited, const bakes::LightAssignment& law) {
    Result<bakes::BakeInputs> in = gather_fit_inputs(unedited, bakes::canonical_fit_law(law));
    if (!in.ok()) return Result<std::string>(diagnostics_of(in));
    return persist::sha256_hex(bakes::gather_data_key(in.value()));
}

Result<DerivedLighting> derive_level_lighting(const ExportSnapshot& unedited, const bakes::LightAssignment& law, FitProgress* progress,
                                              ExplicitSolve solve) {
    using R = Result<DerivedLighting>;
    const std::string stock_sha = stock_lightmap_sha256(unedited.corpus, unedited.level);
    if (stock_sha.empty()) return R(std::vector<Diagnostic>{refusal(unedited.level + " has no stock lightmap to fit to.", unedited.level)});
    Result<Microsoft::WRL::ComPtr<ID3D12Device>> device = bake_device();
    if (!device.ok()) return R(diagnostics_of(device));
    Result<std::unique_ptr<rb::DxrBaker>> dxr = rb::DxrBaker::create(device.value().Get());
    if (!dxr.ok()) return R(diagnostics_of(dxr));
    Result<bakes::BakeInputs> in = gather_fit_inputs(unedited, law);
    if (!in.ok()) return R(diagnostics_of(in));
    CorpusLightmapProvider provider(unedited.corpus, unedited.level);
    const bool sun = std::ranges::any_of(in.value().lights, [](const bakes::BakeLight& l) { return class_of(l) == bakes::kFitSun; });
    if (const AbsentStockMap absent = absent_stock_map(provider, sun); !absent.reason_id.empty())
        return R(std::vector<Diagnostic>{{Severity::Blocking, std::string(kNoStockLightmapCode), unedited.level + ": " + absent.text + ".",
                                          unedited.level, absent.reason_id}});
    LightFitLevel level;
    if (std::string why = sample_fit_level(*dxr.value(), unedited, std::move(in.value()), level, false); !why.empty())
        return R(std::vector<Diagnostic>{refusal(unedited.level + ": " + why, unedited.level)});
    if (progress && progress->cancel) return R(std::vector<Diagnostic>{refusal(unedited.level + ": the lighting fit was cancelled.", unedited.level)});
    Result<LevelFit> fit = fit_level_lighting(*dxr.value(), level, law, stock_sha, progress, solve);
    if (!fit.ok()) return R(diagnostics_of(fit));
    Result<std::string> digest = gather_digest(unedited, law);
    if (!digest.ok()) return R(diagnostics_of(digest));
    fit.value().derived.gather_digest = std::move(digest.value());
    return std::move(fit.value().derived);
}

}  // namespace echo::ui
