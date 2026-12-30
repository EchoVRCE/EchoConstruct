// bake_calib_tests --corpus <dir> --roster <level_roster.tsv> [--level <name>]... [--images <dir>] [--image-level <name>]...
//                  [--component-samples <S>] [--drop-rowless] [--ambient-model ShortRangeSky|ConstantSky]
//
// GI_PARITY F3: scores the import-time lighting derivation (ui/lighting_derivation.hpp) against the decoded
// stock atlas. Each level runs the product's derivation on the product's samples (unit-source bakes at the
// global law's bounces, the DirOcc policy, bakes::fit_row on the even-hash charts); every parity number is on
// the odd-hash charts the fit never saw. On mpl_arena_a it also refits the law itself (bounces 1..3 and the
// emissive scale free) and checks that the '*' row of data/bake_calibration.tsv is that fit. The derived row
// is then baked for real at Final and scored against stock (M1-M5, per-set EV), with the design's must-fails,
// and arena's derived row is scored on every other level (transfer). Needs DXR; no window.

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <echo/bakes/bake.hpp>
#include <echo/bakes/bake_inputs.hpp>
#include <echo/bakes/light_fit.hpp>
#include <echo/bakes/volume_emitters.hpp>
#include <echo/codecs/bc_decode.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/persistence/blob_ref.hpp>
#include <echo/persistence/project.hpp>
#include <echo/renderer/bake.hpp>
#include <echo/renderer/baked_lighting.hpp>
#include <ui/bake_job.hpp>
#include <ui/lighting_derivation.hpp>
#include <ui/map_builder.hpp>
#include <ui/mesh_source.hpp>
#include <ui/session.hpp>

#include "bake/dxr_baker.hpp"
#include "fit_code.hpp"
#include <echo/foundation/gpu_guard.hpp>

using namespace echo;
namespace fs = std::filesystem;
namespace rb = echo::render::bake;
using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;

namespace {

int g_failures = 0;
bool g_drop_rowless = false;   // must-fail: rowless instances left out of the scene, as gather once did
constexpr u32 kSide = 1024;
constexpr u64 kSetTexels = u64{kSide} * kSide;
constexpr u32 kMinChartSamples = 16;        // M2 counts charts with at least this many samples

// 6.2 initial targets
constexpr double kM1 = 0.25, kM2 = 0.5, kM3 = 0.8, kM4 = 0.85, kM5 = 0.7, kClassFloor = 0.01;

void say(bool ok, const char* f, ...) {
    va_list a;
    va_start(a, f);
    std::printf("%s ", ok ? "[PASS]" : "[FAIL]");
    std::vprintf(f, a);
    std::printf("\n");
    va_end(a);
    std::fflush(stdout);
    if (!ok) ++g_failures;
}
void note(const char* f, ...) {
    va_list a;
    va_start(a, f);
    std::printf("  ");
    std::vprintf(f, a);
    std::printf("\n");
    va_end(a);
    std::fflush(stdout);
}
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
double lum(const f32 c[3]) { return bakes::fit_luminance(c); }
double percentile(std::vector<double> v, double q) {
    if (v.empty()) return 0;
    const std::size_t k = std::min(v.size() - 1, static_cast<std::size_t>(q * static_cast<double>(v.size())));
    std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(k), v.end());
    return v[k];
}


// ---- sources and a level (the product's, ui/lighting_derivation.hpp) -------------------------------------

using Level = ui::LightFitLevel;
using Sample = bakes::FitSample;
constexpr u32 kSunDirect = ui::kFitSunDirectInGi, kSources = ui::kFitVolumeCells + 1;
constexpr const char* kSourceNames[kSources] = {"ambient", "emissive", "sun_bounce", "secondary_directional_bounce",
                                                "punocc_punctual_bounce", "spot_bounce", "point_bounce", "sun_direct_in_gi",
                                                "volume_cells"};
constexpr u32 kFirstClass = bakes::kFitFirstClass, kSun = bakes::kFitSun;

double eps_of(const Level& L) { return 0.01 * L.median; }   // 1 % of the median stock luminance (metrics)

struct Metrics {
    double m1{}, m2{}, bias{}, black_ours{}, black_stock{};
    double m3{-1}, m4{-1}, m5{-1};   // -1: N/A (class under 1 % of stock in-chart texels) or not measured
    double dir_class{}, pun_class{};
    std::size_t samples{}, charts{};
};

bool fetch_stock_slot(ui::CorpusLightmapProvider& provider, render::LightMapSlot slot, render::TextureBlobs& out, u64& id) {
    std::vector<u8> bytes;
    std::string error;
    render::LightMapData data;
    if (!provider.fetch_light_maps(bytes) || !render::decode_light_map_resource(bytes, data, error)) return false;
    for (const render::LightMapPage& page : data.pages) {
        if (page.empty() || page.wants_engine_default(slot)) continue;
        id = page.texture(slot);
        return provider.fetch_texture(static_cast<Symbol64>(id), out);
    }
    return false;
}

bool is_lit(const fs::path& corpus, const std::string& name) {
    ui::CorpusLightmapProvider provider(corpus, name);
    render::TextureBlobs blobs;
    u64 id = 0;
    return fetch_stock_slot(provider, render::LightMapSlot::Gi, blobs, id) && !blobs.sidecar.empty();
}


// ---- metrics --------------------------------------------------------------------------------------------

using Predict = std::function<void(std::size_t, f32[3])>;

Predict linear(const Level& L, u32 bounces, const bakes::FitWeights& w) {
    return [cols = ui::fit_problem(L, bounces).columns, w](std::size_t i, f32 out[3]) {
        for (int c = 0; c < 3; ++c) out[c] = static_cast<f32>(bakes::fit_predict(cols, i, c, w));
    };
}

Metrics gi_metrics(const Level& L, bool odd, const Predict& predict) {
    Metrics m;
    std::vector<double> d, signed_d;
    std::map<u32, std::array<double, 3>> charts;   // chart -> sum ours, sum stock, count
    u64 black_o = 0, black_s = 0;
    for (std::size_t i = 0; i < L.samples.size(); ++i) {
        if (L.samples[i].odd != odd) continue;
        f32 o[3];
        predict(i, o);
        const double lo = std::max(0.0, lum(o)), ls = std::max(0.0, lum(L.samples[i].stock));
        signed_d.push_back(std::log2((lo + eps_of(L)) / (ls + eps_of(L))));
        d.push_back(std::fabs(signed_d.back()));
        black_o += lo <= 0;
        black_s += ls <= 0;
        std::array<double, 3>& c = charts[L.samples[i].chart];
        c[0] += lo; c[1] += ls; c[2] += 1;
    }
    m.samples = d.size();
    if (d.empty()) return m;
    m.m1 = percentile(d, 0.5);
    m.bias = percentile(signed_d, 0.5);
    std::vector<double> per_chart;
    for (const auto& [chart, c] : charts)
        if (c[2] >= kMinChartSamples) per_chart.push_back(std::fabs(std::log2((c[0] / c[2] + eps_of(L)) / (c[1] / c[2] + eps_of(L)))));
    m.charts = per_chart.size();
    m.m2 = percentile(per_chart, 0.9);
    m.black_ours = static_cast<double>(black_o) / static_cast<double>(d.size());
    m.black_stock = static_cast<double>(black_s) / static_cast<double>(d.size());
    return m;
}

// M3-M5 from a real bake's occlusion bytes; `force_dir`/`force_pun` >= 0 replace ours (the must-fails).
void occlusion_metrics(const Level& L, const bakes::RawLighting& raw, bool odd, Metrics& m, f32 force_dir = -1, f32 force_pun = -1) {
    u64 n = 0, dir_both = 0, dir_either = 0, dir_stock = 0, pun_both = 0, pun_either = 0, pun_stock = 0, ao_ok = 0;
    for (std::size_t i = 0; i < L.samples.size(); ++i) {
        const Sample& s = L.samples[i];
        if (s.odd != odd) continue;
        const u64 t = u64{s.set} * kSetTexels + s.texel;
        const f32 od = force_dir >= 0 ? force_dir : raw.dir_occ[t] / 255.f;
        const f32 op = force_pun >= 0 ? force_pun : raw.pun_occ[t] / 255.f;
        const f32 oa = raw.ao0[t * 2] / 255.f;
        const bool ds = L.stock_dir[i] < 0.5f, dd = od < 0.5f, ps = L.stock_pun[i] > 0.5f, pp = op > 0.5f;
        dir_both += ds && dd; dir_either += ds || dd; dir_stock += ds;
        pun_both += ps && pp; pun_either += ps || pp; pun_stock += ps;
        ao_ok += std::fabs(oa - L.stock_ao[i]) <= 0.1f;
        ++n;
    }
    if (n == 0) return;
    const double N = static_cast<double>(n);
    m.dir_class = static_cast<double>(dir_stock) / N;
    m.pun_class = static_cast<double>(pun_stock) / N;
    m.m3 = m.dir_class < kClassFloor ? -1 : static_cast<double>(dir_both) / static_cast<double>(std::max<u64>(dir_either, 1));
    m.m5 = m.pun_class < kClassFloor ? -1 : static_cast<double>(pun_both) / static_cast<double>(std::max<u64>(pun_either, 1));
    m.m4 = static_cast<double>(ao_ok) / N;
}

Predict decoded(const Level& L, const bakes::RawLighting& raw) {
    return [&L, &raw](std::size_t i, f32 out[3]) {
        const Sample& s = L.samples[i];
        const u32 k = raw.slices_per_set;
        f32 v[5][3];
        for (u32 j = 0; j < k; ++j)
            for (int c = 0; c < 3; ++c) v[j][c] = codecs::half_to_float(raw.gi[((u64{s.set} * k + j) * kSetTexels + s.texel) * 4 + c]);
        ui::slices_irradiance(v, L.five, s.n, out);
    };
}

bool gi_pass(const Metrics& m) { return m.m1 <= kM1 && m.m2 <= kM2; }

// Per lightmap set, log2 of ours / stock summed luminance over odd-chart samples: the offline gate's
// per-set EV (tools/echo_play/lightmap_gate.py, within 0.5 EV) on the harness's held-out texels.
std::map<u32, double> per_set_ev(const Level& L, const Predict& predict) {
    std::map<u32, std::array<double, 2>> sums;
    for (std::size_t i = 0; i < L.samples.size(); ++i) {
        if (!L.samples[i].odd) continue;
        f32 o[3];
        predict(i, o);
        std::array<double, 2>& s = sums[L.samples[i].set];
        s[0] += std::max(0.0, lum(o));
        s[1] += std::max(0.0, lum(L.samples[i].stock));
    }
    std::map<u32, double> ev;
    for (const auto& [set, s] : sums) ev[set] = std::log2((s[0] + eps_of(L)) / (s[1] + eps_of(L)));
    return ev;
}

// The levels the offline parity gate covers (GI_PARITY): every set within kSetParityEv there.
constexpr double kSetParityEv = 0.5;
constexpr std::array<std::string_view, 2> kParityLevels{"mpl_arena_a", "mpl_combat_dyson"};

void report_per_set(const Level& L, const char* what, const std::map<u32, double>& ev, bool gate) {
    std::string line;
    u32 pass = 0;
    for (const auto& [set, v] : ev) {
        char cell[32];
        std::snprintf(cell, sizeof cell, " %u:%+.2f", set, v);
        line += cell;
        pass += std::fabs(v) <= kSetParityEv;
    }
    if (gate)
        say(pass == ev.size() && !ev.empty(), "%s: %s, per-set ours/stock within %.1f EV on odd charts: %u/%zu |%s",
            L.name.c_str(), what, kSetParityEv, pass, ev.size(), line.c_str());
    else
        note("%s, per-set EV on odd charts: %u/%zu within %.1f |%s", what, pass, ev.size(), kSetParityEv, line.c_str());
}
bool all_pass(const Metrics& m) {
    return gi_pass(m) && (m.m3 < 0 || m.m3 >= kM3) && (m.m4 < 0 || m.m4 >= kM4) && (m.m5 < 0 || m.m5 >= kM5);
}
std::string text(const Metrics& m) {
    char b[320];
    const auto opt = [](double v) { return v < 0 ? std::string("N/A") : std::to_string(v).substr(0, 5); };
    std::snprintf(b, sizeof b, "M1 %.3f EV (bias %+.2f), M2 %.3f EV (%zu charts), black ours %.1f %% stock %.1f %%, M3 %s, M4 %s, M5 %s (%zu samples)",
                  m.m1, m.bias, m.m2, m.charts, 100 * m.black_ours, 100 * m.black_stock, opt(m.m3).c_str(), opt(m.m4).c_str(),
                  opt(m.m5).c_str(), m.samples);
    return b;
}

// Our own noise: median |dEV| between two bakes of one row that differ only in the GI seed (odd charts lit in
// either bake).
double noise_floor(const Level& L, const bakes::RawLighting& a, const bakes::RawLighting& b) {
    const Predict pa = decoded(L, a), pb = decoded(L, b);
    std::vector<double> d;
    for (std::size_t i = 0; i < L.samples.size(); ++i) {
        if (!L.samples[i].odd) continue;
        f32 x[3], y[3];
        pa(i, x);
        pb(i, y);
        if (!(lum(x) > 0) && !(lum(y) > 0)) continue;
        d.push_back(std::fabs(std::log2((std::max(0.0, lum(x)) + eps_of(L)) / (std::max(0.0, lum(y)) + eps_of(L)))));
    }
    return percentile(d, 0.5);
}

// ---- images ---------------------------------------------------------------------------------------------

// Reinhard on luminance with one exposure per level (stock's median maps to 0.5 before the curve), sRGB out.
// Out-of-chart texels are dark grey so an in-chart black texel reads as black.
void write_ppm(const fs::path& path, const Level& L, u32 set, const std::function<void(u64, f32[3])>& texel) {
    const double k = 1.0 / std::max(1e-9, 100 * eps_of(L));   // eps is 1 % of the median
    std::vector<u8> px(kSetTexels * 3);
    parallel_for(kSetTexels, [&](std::size_t t) {
        u8* p = &px[t * 3];
        if (std::isnan(L.normals[set][t].x)) { p[0] = p[1] = p[2] = 48; return; }
        f32 e[3];
        texel(t, e);
        const double l = std::max(0.0, lum(e)) * k;
        const double scale = l > 0 ? k / (1 + l) : 0;
        for (int c = 0; c < 3; ++c) {
            const double v = std::clamp(std::max(0.0, static_cast<double>(e[c])) * scale, 0.0, 1.0);
            const double s = v <= 0.0031308 ? 12.92 * v : 1.055 * std::pow(v, 1 / 2.4) - 0.055;
            p[c] = static_cast<u8>(std::lround(255 * s));
        }
    });
    std::ofstream f(path, std::ios::binary);
    f << "P6\n" << kSide << " " << kSide << "\n255\n";
    f.write(reinterpret_cast<const char*>(px.data()), static_cast<std::streamsize>(px.size()));
}

void write_images(const fs::path& dir, const Level& L, const bakes::RawLighting& provisional, const bakes::RawLighting& calibrated) {
    fs::create_directories(dir);
    const auto ours = [&L](const bakes::RawLighting& raw, u32 set) {
        return [&L, &raw, set](u64 t, f32 out[3]) {
            const u32 k = raw.slices_per_set;
            f32 v[5][3];
            for (u32 j = 0; j < k; ++j)
                for (int c = 0; c < 3; ++c) v[j][c] = codecs::half_to_float(raw.gi[((u64{set} * k + j) * kSetTexels + t) * 4 + c]);
            ui::slices_irradiance(v, L.five, L.normals[set][t], out);
        };
    };
    for (const u32 set : L.sets) {
        const std::string stem = L.name + "_set" + std::to_string(set);
        write_ppm(dir / (stem + "_stock.ppm"), L, set, [&](u64 t, f32 out[3]) { std::copy(&L.stock_e[set][t * 3], &L.stock_e[set][t * 3] + 3, out); });
        write_ppm(dir / (stem + "_provisional.ppm"), L, set, ours(provisional, set));
        write_ppm(dir / (stem + "_calibrated.ppm"), L, set, ours(calibrated, set));
    }
}


// ---- per level ------------------------------------------------------------------------------------------

struct Outcome {
    std::string level, status, note;
    double fit_residual{-1}, test_residual{-1}, transfer_residual{-1};
    std::string stock;
    bakes::SkyInputs sky;      // the map's authored look terms (the sky law's input)
    std::optional<bakes::Rgb> environment;   // the map's authored environment light (ENVRAD)
    double directional{};      // sum over its directional lights of luminance(colour) x intensity
};

const char* occluder_name(bakes::DirOccOccluders o) {
    return o == bakes::DirOccOccluders::AllGeometry ? "AllGeometry" : o == bakes::DirOccOccluders::ExcludeShell ? "ExcludeShell" : "None";
}

struct Options {
    u32 component_samples{ui::kFitSourceSamples};
    fs::path images;
    std::vector<std::string> image_levels;
    bool global_fit{};       // one ambient, emissive scale and flag set for every level, with leave-one-out scores
    bool joint_emissive{};   // keep every level's samples and unit-source bakes at bounces 1..3 for the joint fit
    bool fit_only{};         // --global-fit inputs only: the unit-source bakes at the law's bounces, no derivation or Final bakes
    fs::path ship_derived;   // write each level's derivation here, named as the editor's cache names it
    bool volume_lights{};    // --volume-lights: also bake the derived row with the volumes' emitter cells and compare
    bool volume_fit{};       // --volume-fit: the cells ride every unit-source bake (the fit's fixed term) and every Final bake
    bool parity_only{};      // --parity-only: the law row's Final bake against stock (a PARITY line), nothing else
    fs::path dump_problems;  // --dump-problems: write each level's fit inputs here (one file per level)
    fs::path from_problems;  // --from-problems: refit from such files, no GPU
};

// One level's fit data, kept past its Level for the joint emissive fit.
struct JointLevel {
    std::string name;
    bakes::SkyInputs sky;
    std::optional<bakes::Rgb> environment;
    double directional{};
    std::vector<bakes::FitSample> samples;
    std::map<std::pair<u32, u32>, std::vector<f32>> source_e;
    double median{};
    bakes::FitProblem problem(u32 bounces) const {
        bakes::FitProblem f;
        f.samples = samples;
        f.median = median;
        if (environment) {
            f.has_environment = true;
            f.environment[0] = environment->r, f.environment[1] = environment->g, f.environment[2] = environment->b;
        }
        for (u32 s = 0; s < bakes::kFitSources; ++s)
            if (auto it = source_e.find({bounces, s}); it != source_e.end()) f.columns[s] = it->second;
        if (auto it = source_e.find({bounces, ui::kFitVolumeCells}); it != source_e.end()) f.fixed = it->second;
        return f;
    }
};

// A level's fit inputs on disk, so the CPU fit can be rerun without its GPU bakes (game-derived: scratch only).
static_assert(std::is_trivially_copyable_v<bakes::FitSample> && std::is_trivially_copyable_v<bakes::SkyInputs>);
constexpr u32 kProblemFileVersion = 1;

template <class T> void put(std::ofstream& out, const T& v) { out.write(reinterpret_cast<const char*>(&v), sizeof v); }
template <class T> void put_vector(std::ofstream& out, const std::vector<T>& v) {
    put(out, static_cast<u64>(v.size()));
    out.write(reinterpret_cast<const char*>(v.data()), static_cast<std::streamsize>(v.size() * sizeof(T)));
}
template <class T> bool get(std::ifstream& in, T& v) { return static_cast<bool>(in.read(reinterpret_cast<char*>(&v), sizeof v)); }
template <class T> bool get_vector(std::ifstream& in, std::vector<T>& v) {
    u64 n{};
    if (!get(in, n) || n > (u64{1} << 32)) return false;
    v.resize(static_cast<std::size_t>(n));
    return static_cast<bool>(in.read(reinterpret_cast<char*>(v.data()), static_cast<std::streamsize>(n * sizeof(T))));
}

bool write_problem(const fs::path& file, const JointLevel& j) {
    std::ofstream out(file, std::ios::binary);
    put(out, kProblemFileVersion);
    put_vector(out, std::vector<char>(j.name.begin(), j.name.end()));
    put(out, j.sky);
    put(out, j.environment.has_value());
    put(out, j.environment.value_or(bakes::Rgb{}));
    put(out, j.directional);
    put(out, j.median);
    put_vector(out, j.samples);
    put(out, static_cast<u64>(j.source_e.size()));
    for (const auto& [key, e] : j.source_e) {
        put(out, key);
        put_vector(out, e);
    }
    return static_cast<bool>(out);
}

std::optional<JointLevel> read_problem(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    JointLevel j;
    u32 version{};
    std::vector<char> name;
    bool has_environment{};
    bakes::Rgb environment{};
    u64 sources{};
    if (!get(in, version) || version != kProblemFileVersion || !get_vector(in, name) || !get(in, j.sky) || !get(in, has_environment) ||
        !get(in, environment) || !get(in, j.directional) || !get(in, j.median) || !get_vector(in, j.samples) || !get(in, sources))
        return std::nullopt;
    j.name.assign(name.begin(), name.end());
    if (has_environment) j.environment = environment;
    for (u64 s = 0; s < sources; ++s) {
        std::pair<u32, u32> key;
        std::vector<f32> e;
        if (!get(in, key) || !get_vector(in, e) || e.size() != j.samples.size() * 3) return std::nullopt;
        j.source_e.emplace(key, std::move(e));
    }
    return j;
}

struct Globals { bool set{}; bakes::FitRow arena; };   // arena's derived row, scored untouched elsewhere (transfer)

std::string bake_sources(rb::DxrBaker& dxr, Level& L, u32 bounces, u32 samples, bool with_sun_direct) {
    for (u32 s = 0; s < kSources; ++s) {
        if (L.lights_of[s] == 0 || L.source_e.contains({bounces, s}) || (s == kSunDirect && !with_sun_direct)) continue;
        if (std::string why = ui::bake_fit_source(dxr, L, s, bounces, samples); !why.empty()) return why;
    }
    return {};
}

void note_sources(const Level& L, u32 bounces) {
    for (u32 s = 0; s < kSources; ++s) {
        const auto it = L.source_e.find({bounces, s});
        if (it == L.source_e.end()) continue;
        double sum = 0;
        std::size_t lit = 0;
        for (std::size_t i = 0; i < L.samples.size(); ++i) {
            const double v = lum(&it->second[i * 3]);
            sum += v;
            lit += v > 0;
        }
        const double n = static_cast<double>(std::max<std::size_t>(L.samples.size(), 1));
        note("source %-30s bounces %u: mean E %.4g, non-zero on %.1f %% of samples", kSourceNames[s], bounces, sum / n,
             100.0 * static_cast<double>(lit) / n);
    }
}

// VOLBAKE: the derived row's Final bake with and without the volumes' emitter cells (bakes::volume_emitters),
// both against stock over every charted sample, and over the footprint the cells change by more than 0.05 EV.
void volume_comparison(const Level& L, const std::string& name, const bakes::RawLighting& off, const bakes::RawLighting& on,
                       std::size_t cells, double power) {
    const Predict po = decoded(L, off), pn = decoded(L, on);
    struct Tally { std::vector<double> off, on; double signed_off{}, signed_on{}; };
    Tally all, foot;
    const double e = eps_of(L);
    for (std::size_t i = 0; i < L.samples.size(); ++i) {
        f32 a[3], b[3];
        po(i, a);
        pn(i, b);
        const double lo = std::max(0.0, lum(a)), ln = std::max(0.0, lum(b)), ls = std::max(0.0, lum(L.samples[i].stock));
        const double d_off = std::log2((lo + e) / (ls + e)), d_on = std::log2((ln + e) / (ls + e));
        Tally* const tallies[2] = {&all, std::fabs(std::log2((ln + e) / (lo + e))) > 0.05 ? &foot : nullptr};
        for (Tally* t : tallies) {
            if (t == nullptr) continue;
            t->off.push_back(std::fabs(d_off));
            t->on.push_back(std::fabs(d_on));
            t->signed_off += d_off;
            t->signed_on += d_on;
        }
    }
    const auto mean = [](const std::vector<double>& v) { double s = 0; for (const double x : v) s += x; return v.empty() ? 0.0 : s / v.size(); };
    const auto line = [&](const char* what, const Tally& t) {
        const double n = t.off.empty() ? 1.0 : static_cast<double>(t.off.size());
        std::printf("VOLBAKE\t%s\t%s\tsamples %zu\tmedian|EV| off %.4f on %.4f\tmean|EV| off %.4f on %.4f\tbias off %+.4f on %+.4f\n", name.c_str(),
                    what, t.off.size(), t.off.empty() ? 0.0 : percentile(t.off, 0.5), t.on.empty() ? 0.0 : percentile(t.on, 0.5), mean(t.off),
                    mean(t.on), t.signed_off / n, t.signed_on / n);
    };
    std::printf("VOLBAKE\t%s\tcells %zu\tpower %.5g\n", name.c_str(), cells, power);
    line("all", all);
    line("footprint", foot);
    std::fflush(stdout);
}

// One bake against stock over every sample, in volume_comparison's terms (EV = log2(ours / stock)).
void parity_line(const Level& L, const std::string& name, const bakes::RawLighting& raw) {
    const Predict ours = decoded(L, raw);
    const double e = eps_of(L);
    std::vector<double> abs_ev;
    abs_ev.reserve(L.samples.size());
    double sum = 0, signed_sum = 0;
    for (std::size_t i = 0; i < L.samples.size(); ++i) {
        f32 p[3];
        ours(i, p);
        const double d = std::log2((std::max(0.0, lum(p)) + e) / (std::max(0.0, lum(L.samples[i].stock)) + e));
        abs_ev.push_back(std::fabs(d));
        sum += std::fabs(d);
        signed_sum += d;
    }
    const double n = abs_ev.empty() ? 1.0 : static_cast<double>(abs_ev.size());
    std::printf("PARITY\t%s\tcells %u\tsamples %zu\tmedian|EV| %.4f\tmean|EV| %.4f\tbias %+.4f\n", name.c_str(),
                L.lights_of[ui::kFitVolumeCells], abs_ev.size(), abs_ev.empty() ? 0.0 : percentile(abs_ev, 0.5), sum / n, signed_sum / n);
    std::fflush(stdout);
}

Outcome run_level(rb::DxrBaker& dxr, ui::EditorSession& session, const fs::path& corpus, const std::string& name,
                  const bakes::LightAssignment& law, const Options& opt, Globals& globals, Level& L) {
    Outcome out;
    out.level = name;
    std::printf("\n== %s ==\n", name.c_str());
    std::fflush(stdout);
    const auto t0 = Clock::now();
    const auto refuse = [&](std::string why) {
        out.status = "Uncalibrated";
        out.note = std::move(why);
        say(false, "%s: %s", name.c_str(), out.note.c_str());
        return out;
    };
    if (Status opened = session.open_stock_level(corpus, name); !opened.ok()) return refuse("the level does not open: " + first_error(opened.diagnostics()));
    const ui::ExportSnapshot unedited = ui::snapshot_for_export(session);
    Result<bakes::BakeInputs> gathered = ui::gather_fit_inputs(unedited, law);
    if (!gathered.ok()) return refuse("gather refuses: " + first_error(gathered.diagnostics()));
    if (g_drop_rowless) {
        for (bakes::BakeInstance& inst : gathered.value().instances)
            if ((inst.flags & bakes::kReceiver) == 0) inst.ref_count = 0;
    }
    const bool keep_images = !opt.images.empty() && std::find(opt.image_levels.begin(), opt.image_levels.end(), name) != opt.image_levels.end();
    if (std::string why = ui::sample_fit_level(dxr, unedited, std::move(gathered.value()), L, keep_images); !why.empty()) return refuse(why);
    if (opt.volume_fit) {
        ui::add_volume_cells(L, unedited.document);
        note("%s: --volume-fit: %u volume cells ride every bake", name.c_str(), L.lights_of[ui::kFitVolumeCells]);
    }
    if (opt.parity_only) {
        ui::restore_fit_inputs(L);
        Result<bakes::RawLighting> raw = ui::bake_fit_level(dxr, L, L.in.preset.texel_samples);
        if (!raw.ok()) return refuse("the Final bake failed: " + first_error(raw.diagnostics()));
        parity_line(L, name, raw.value());
        out.status = "ParityOnly";
        return out;
    }
    if (L.gather_encoding_wrong)
        note("ENCODING: stock is %s-slice but gather says %s-slice; the derivation bakes stock's", L.five ? "5" : "4", L.five ? "4" : "5");
    out.sky = bakes::sky_inputs(unedited.document);
    out.environment = bakes::environment_radiance(unedited.document);
    if (out.environment)
        note("%s: authored environment light %.5f %.5f %.5f (replaces the law's ambient)", name.c_str(), out.environment->r,
             out.environment->g, out.environment->b);
    for (const bakes::BakeLight& light : L.in.lights)
        if (light.kind == bakes::LightKind::Directional) {
            const f32 rgb[3]{light.colour.r, light.colour.g, light.colour.b};
            out.directional += bakes::fit_luminance(rgb) * light.intensity;
        }
    note("%s: authored sky inputs: exposure %.3f EV, fog (%.3f %.3f %.3f), directional %.3f", name.c_str(), out.sky.exposure, out.sky.fog.r,
         out.sky.fog.g, out.sky.fog.b, out.directional);
    if (opt.fit_only) {
        if (std::string why = bake_sources(dxr, L, law.bounces, ui::kFitSourceSamples, false); !why.empty()) return refuse("source bake failed: " + why);
        note_sources(L, law.bounces);
        note("%s: %s-slice stock GI, %zu charted sets, %zu samples", name.c_str(), L.five ? "5" : "4", L.sets.size(), L.samples.size());
        note("%zu source bakes at bounces %u done (%.1f s since open)", L.source_e.size(), law.bounces,
             std::chrono::duration<double>(Clock::now() - t0).count());
        out.status = "FitOnly";
        return out;
    }
    {
        const bakes::BakePreset kept = L.in.preset;
        L.in.preset = bakes::preset_for(bakes::BakeQuality::Preview);
        const auto t_preview = Clock::now();
        Result<bakes::RawLighting> preview = ui::bake_fit_level(dxr, L, L.in.preset.texel_samples);
        note("Preview lightmap bake (S %u): %s in %.2f s", L.in.preset.texel_samples, preview.ok() ? "done" : "FAILED",
             std::chrono::duration<double>(Clock::now() - t_preview).count());
        L.in.preset = kept;
    }
    std::size_t odd = 0;
    for (const Sample& s : L.samples) odd += s.odd;
    std::string lights;
    for (u32 k = kFirstClass; k < bakes::kFitSources; ++k) lights += std::string(" ") + kSourceNames[k] + "=" + std::to_string(L.lights_of[k]);
    note("%s: %s GI, %zu charted sets, %zu samples (%zu odd-chart), eps %.3g, lights:%s", name.c_str(), L.five ? "5-slice" : "4-slice",
         L.sets.size(), L.samples.size(), odd, eps_of(L), lights.c_str());
    std::size_t emissive_materials = 0;
    for (const bakes::BakeMaterial& m : L.in.materials) emissive_materials += m.emissive_factor.r + m.emissive_factor.g + m.emissive_factor.b > 0;
    note("%zu of %zu gathered materials have a non-zero emissive factor", emissive_materials, L.in.materials.size());
    for (const bakes::BakeMaterial& m : L.in.materials) {
        if (!m.emissive_vertex_colour || m.emissive_factor.r + m.emissive_factor.g + m.emissive_factor.b <= 0) continue;
        std::size_t coloured = 0, used = 0;
        for (const bakes::BakeMesh& mesh : L.in.meshes) {
            const u32 index = static_cast<u32>(&m - L.in.materials.data());
            if (std::none_of(mesh.ranges.begin(), mesh.ranges.end(), [&](const bakes::MaterialRange& r) { return r.material == index; })) continue;
            ++used;
            coloured += !mesh.colour0.empty();
        }
        note("  vertex-coloured emitter %016llx: factor (%.3f %.3f %.3f), emissive map %s at uv x (%g, %g), %zu meshes (%zu with COLOR0)",
             static_cast<unsigned long long>(m.key), m.emissive_factor.r, m.emissive_factor.g, m.emissive_factor.b,
             m.emissive_texture == bakes::kNoIndex ? "none" : "bound", m.uv_scale.x, m.uv_scale.y, used, coloured);
    }
    {
        const std::vector<u8> shell = rb::shell_instances(L.in);
        std::size_t rowless = 0, triangles = 0, emitting = 0, shells = 0;
        std::map<u32, std::size_t> colour_of_emitter;
        for (std::size_t i = 0; i < L.in.instances.size(); ++i) {
            const bakes::BakeInstance& inst = L.in.instances[i];
            if ((inst.flags & bakes::kReceiver) != 0) continue;
            ++rowless;
            shells += shell[i];
            bool emits = false;
            for (u32 r = inst.first_ref; r < inst.first_ref + inst.ref_count; ++r) {
                const bakes::BakeMesh& mesh = L.in.meshes[L.in.refs[r].mesh];
                triangles += mesh.indices.size() / 3;
                for (const bakes::MaterialRange& range : mesh.ranges) {
                    const bakes::Rgb e = L.in.materials[range.material].emissive_factor;
                    if (e.r + e.g + e.b <= 0) continue;
                    emits = true;
                    if (!mesh.colour0.empty()) ++colour_of_emitter[mesh.colour0[mesh.indices[range.first_index]] & 0xFFFFFFu];
                }
            }
            emitting += emits;
        }
        note("rowless static instances gathered as occluder/emitter (no chart): %zu, %zu triangles, %zu with an emissive material, %zu "
             "classed shell%s", rowless, triangles, emitting, shells, g_drop_rowless ? "; DROPPED (--drop-rowless)" : "");
        for (const auto& [rgb, ranges] : colour_of_emitter)
            note("  rowless emitter COLOR0 %02X%02X%02X: %zu draw ranges", rgb & 0xFF, (rgb >> 8) & 0xFF, (rgb >> 16) & 0xFF, ranges);
    }
    {
        std::size_t scaled = 0;
        for (const bakes::BakeMaterial& m : L.in.materials) scaled += m.uv_scale.x != 1.f || m.uv_scale.y != 1.f;
        note("%zu of %zu gathered materials fetch their maps at a scaled TEXCOORD0 (shader_uv_scale)", scaled, L.in.materials.size());
    }


    // The product's derivation: the DirOcc policy, the unit-source bakes at the law's bounces, the row fit.
    const u32 B = law.bounces;
    const bool is_arena = name == "mpl_arena_a";
    Result<ui::LevelFit> fitted = ui::fit_level_lighting(dxr, L, law, ui::stock_lightmap_sha256(corpus, name), nullptr,
                                                         ui::testing::explicit_solve_for_tests());
    if (!fitted.ok()) return refuse(first_error(fitted.diagnostics()));
    const ui::LevelFit& fit = fitted.value();
    note("%s: derived row %s, held-out worst set %.2f EV", name.c_str(),
         fit.derived.assignment.status == bakes::CalibrationStatus::Calibrated ? "Calibrated" : "Approximate", fit.derived.assignment.fit_error_ev);
    if (!opt.ship_derived.empty()) {
        say(ui::write_derived_lighting_file(opt.ship_derived, fit.derived).ok(), "%s: the derivation is written to %s", name.c_str(),
            opt.ship_derived.string().c_str());
    }
    if (opt.joint_emissive || opt.global_fit)
        for (u32 b = 1; b <= 3; ++b)
            if (std::string why_not = bake_sources(dxr, L, b, ui::kFitSourceSamples, false); !why_not.empty()) return refuse("source bake failed: " + why_not);
    for (const auto& [o, mean] : fit.dirocc.mean_error) note("DirOcc occluders %-12s even charts: mean |ours - stock| %.4f", occluder_name(o), mean);
    const bakes::DirOccOccluders occluders = fit.dirocc.chosen;

    // The must-fails' sources: one bounce fewer, and the sun routed InGi.
    if (std::string why = bake_sources(dxr, L, B, ui::kFitSourceSamples, true); !why.empty()) return refuse("source bake failed: " + why);
    if (B > 1)
        if (std::string why = bake_sources(dxr, L, B - 1, ui::kFitSourceSamples, false); !why.empty()) return refuse("source bake failed: " + why);
    note_sources(L, B);
    note("%zu source bakes at S %u done (%.1f s since open)", L.source_e.size(), ui::kFitSourceSamples,
         std::chrono::duration<double>(Clock::now() - t0).count());
    for (u32 b = B; b + 1 >= B && b >= 1; --b) {
        const bakes::FitWeights w = bakes::free_fit(ui::fit_problem(L, b));
        note("free fit, bounces %u: ambient (%.3g, %.3g, %.3g) emissive %.3g | sun %.3g secondary %.3g punocc %.3g spot %.3g point %.3g | odd %s", b,
             w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], w[8], text(gi_metrics(L, true, linear(L, b, w))).c_str());
    }

    const bakes::FitRow& row = fit.row;
    const u32 row_bounces = B;
    const bakes::FitWeights w = bakes::weights_of(row);
    note("derived row: bounces %u, ambient (%.4g, %.4g, %.4g), emissive %.4g, flags sun %d secondary %d punocc %d spot %d point %d, dirocc %s",
         B, row.ambient[0], row.ambient[1], row.ambient[2], row.emissive, row.flag[0], row.flag[1], row.flag[2], row.flag[3], row.flag[4],
         occluder_name(occluders));
    note("linear model: even %s", text(gi_metrics(L, false, linear(L, B, w))).c_str());
    note("linear model: odd  %s", text(gi_metrics(L, true, linear(L, B, w))).c_str());
    {
        const std::string sidecar = ui::lighting_sidecar_text(fit.derived);
        const Result<ui::DerivedLighting> back = ui::parse_lighting_sidecar(sidecar);
        say(back.ok() && ui::lighting_sidecar_text(back.value()) == sidecar && bakes::serialise(back.value().assignment) == bakes::serialise(fit.derived.assignment),
            "%s: the derived row round-trips through its <project>.lighting text (%llu samples)", name.c_str(),
            static_cast<unsigned long long>(fit.derived.samples));
        std::string evs;
        for (const auto& [set, v] : fit.derived.odd_ev) evs += " " + std::to_string(set) + ":" + std::to_string(v).substr(0, std::to_string(v).find('.') + 4);
        note("derived row, per-set EV of the fitted model on odd charts:%s", evs.c_str());
    }

    if (globals.set && !is_arena) {
        const Metrics transfer = gi_metrics(L, true, linear(L, B, bakes::weights_of(globals.arena)));
        out.transfer_residual = transfer.m1;
        note("transfer (arena's derived row untouched), odd: %s", text(transfer).c_str());
    }

    // The real bakes at Final: the global law as it stands, then the derived row.
    const u32 final_samples = L.in.preset.texel_samples;
    ui::restore_fit_inputs(L);
    Result<bakes::RawLighting> provisional = ui::bake_fit_level(dxr, L, final_samples);
    ui::apply_fit_row(L, row, B, occluders);
    {
        bakes::LightAssignment baked = L.in.assignment;
        baked.status = fit.derived.assignment.status;
        baked.source = fit.derived.assignment.source;
        baked.fit_error_ev = fit.derived.assignment.fit_error_ev;
        baked.ground_ratio = fit.derived.assignment.ground_ratio;   // the probes' terms: the lightmap bake never reads them
        baked.outside_sky_range = fit.derived.assignment.outside_sky_range;
        say(bakes::serialise(baked) == bakes::serialise(fit.derived.assignment), "%s: the Final bake below bakes the derived row", name.c_str());
    }
    Result<bakes::RawLighting> real = ui::bake_fit_level(dxr, L, final_samples);
    if (opt.volume_lights && real.ok()) {
        const std::size_t own = L.in.lights.size();
        const std::vector<bakes::BakeLight> cells = bakes::document_volume_emitters(unedited.document, static_cast<u32>(own));
        double power = 0;
        for (const bakes::BakeLight& c : cells) {
            const f32 rgb[3]{c.colour.r, c.colour.g, c.colour.b};
            power += c.intensity * bakes::fit_luminance(rgb);
        }
        L.in.lights.insert(L.in.lights.end(), cells.begin(), cells.end());
        const auto t_vol = Clock::now();
        Result<bakes::RawLighting> with = ui::bake_fit_level(dxr, L, final_samples);
        L.in.lights.resize(own);
        note("VOLBAKE bake with %zu cells: %s in %.1f s", cells.size(), with.ok() ? "done" : "FAILED", std::chrono::duration<double>(Clock::now() - t_vol).count());
        if (with.ok()) volume_comparison(L, name, real.value(), with.value(), cells.size(), power);
    }
    ui::restore_fit_inputs(L);
    if (!provisional.ok() || !real.ok()) return refuse("the Final bake failed: " + first_error((real.ok() ? provisional : real).diagnostics()));
    Metrics prov = gi_metrics(L, true, decoded(L, provisional.value()));
    occlusion_metrics(L, provisional.value(), true, prov);
    Metrics fit_even = gi_metrics(L, false, decoded(L, real.value()));
    Metrics test = gi_metrics(L, true, decoded(L, real.value()));
    occlusion_metrics(L, real.value(), false, fit_even);
    occlusion_metrics(L, real.value(), true, test);
    note("Final bake, the '*' law row, odd: %s", text(prov).c_str());
    note("Final bake, derived row, even:    %s", text(fit_even).c_str());
    note("Final bake, derived row, odd:     %s", text(test).c_str());
    const bool parity_level = std::find(kParityLevels.begin(), kParityLevels.end(), name) != kParityLevels.end();
    report_per_set(L, "Final bake, the '*' law row", per_set_ev(L, decoded(L, provisional.value())), false);
    report_per_set(L, law.ambient == bakes::AmbientModel::ShortRangeSky ? "Final bake, derived row (ShortRangeSky)" : "Final bake, derived row (ConstantSky)",
                   per_set_ev(L, decoded(L, real.value())), parity_level);
    out.fit_residual = fit_even.m1;
    out.test_residual = test.m1;

    // Noise: the same row with GI seed 2, and at 4x the Final samples (only for the sheet levels: minutes).
    if (std::find(opt.image_levels.begin(), opt.image_levels.end(), name) != opt.image_levels.end()) {
        ui::apply_fit_row(L, row, B, occluders);
        Result<bakes::RawLighting> seed2 = ui::bake_fit_level(dxr, L, final_samples, 2);
        Result<bakes::RawLighting> more = ui::bake_fit_level(dxr, L, final_samples * 4);
        ui::restore_fit_inputs(L);
        if (seed2.ok()) note("noise floor at Final S %u: median |dEV| between seeds 1 and 2 = %.3f EV (6.2 wants < 25 %% of M1's 0.25)", final_samples,
                             noise_floor(L, real.value(), seed2.value()));
        if (more.ok()) note("derived row at S %u, odd: %s", final_samples * 4, text(gi_metrics(L, true, decoded(L, more.value()))).c_str());
    }

    // Must-fails (6.2), odd charts. GI ones through the linear model from the chosen row; N/A where the source is
    // absent or carries no light.
    struct MustFail { std::string what; bool applicable; bool failed; std::string numbers; };
    std::vector<MustFail> mf;
    const auto gi_mf = [&](const std::string& what, u32 bounces, const bakes::FitWeights& ww, bool applicable) {
        if (!applicable) { mf.push_back({what, false, true, "N/A"}); return; }
        const Metrics m = gi_metrics(L, true, linear(L, bounces, ww));
        mf.push_back({what, true, !gi_pass(m), text(m)});
    };
    {
        const bool fewer = row_bounces > 1 && L.source_e.contains({row_bounces - 1, bakes::kFitAmbient});
        gi_mf("one bounce fewer", row_bounces - (fewer ? 1 : 0), w, fewer);
        bakes::FitWeights ww = w;
        ww[3] *= std::sqrt(2.0);
        gi_mf("emitters +0.5 EV", row_bounces, ww, w[3] > 0);
        ww = w;
        ww[3] = 0;
        gi_mf("emissive off", row_bounces, ww, w[3] > 0);
        ww = w;
        ww[0] = ww[1] = ww[2] = 0;
        gi_mf("ambient off", row_bounces, ww, w[0] + w[1] + w[2] > 0);
        // H-a/H-b (REJECTED): the sun's direct term in GI, on top of the row
        if (const auto direct_it = L.source_e.find({row_bounces, kSunDirect}); direct_it != L.source_e.end()) {
            const std::vector<f32>* direct = &direct_it->second;
            const std::vector<f32>* bounce = &L.source_e.at({row_bounces, kSun});
            const Predict base = linear(L, row_bounces, w);
            const bool sun_on = row.flag[0];
            const Metrics m = gi_metrics(L, true, [&](std::size_t i, f32 o[3]) {
                base(i, o);
                for (int c = 0; c < 3; ++c) o[c] += (*direct)[i * 3 + c] - (sun_on ? (*bounce)[i * 3 + c] : 0.f);
            });
            mf.push_back({"sun direct in GI (H-a/H-b)", true, !gi_pass(m), text(m)});
        } else {
            mf.push_back({"sun direct in GI (H-a/H-b)", false, true, "N/A (no sun)"});
        }
        Metrics d1 = test, p0 = test;
        occlusion_metrics(L, real.value(), true, d1, 1.f, -1.f);
        occlusion_metrics(L, real.value(), true, p0, -1.f, 0.f);
        mf.push_back({"DirOcc = 1 everywhere (M3)", test.m3 >= 0, d1.m3 >= 0 && d1.m3 < kM3, "M3 " + std::to_string(d1.m3).substr(0, 5)});
        mf.push_back({"PunOcc = 0 everywhere (M5)", test.m5 >= 0, p0.m5 >= 0 && p0.m5 < kM5, "M5 " + std::to_string(p0.m5).substr(0, 5)});
    }
    bool every_mf_fails = true;
    for (const MustFail& m : mf) {
        if (m.applicable) every_mf_fails = every_mf_fails && m.failed;
        note("must-fail %-30s %s  %s", m.what.c_str(), !m.applicable ? "N/A " : m.failed ? "FAILS" : "PASSES (does not discriminate)",
             m.numbers.c_str());
    }


    const bool pass = all_pass(test);
    out.status = pass && every_mf_fails ? "6.2-met" : "6.2-missed";
    char why[512];
    std::snprintf(why, sizeof why, "odd-chart Final: %s; law row M1 %.3f EV black %.1f %%%s%s", text(test).c_str(), prov.m1,
                  100 * prov.black_ours, pass ? "" : "; 6.2 target missed", every_mf_fails ? "" : "; a must-fail passes");
    out.note = why;
    if (L.gather_encoding_wrong)
        out.note = std::string("BLOCKED: production gather bakes this ") + (L.five ? "5" : "4") + "-slice level as " + (L.five ? "4" : "5") +
                   "-slice (BakeMesh::encoding is never set); numbers are from a bake forced to stock's encoding; " + out.note;

    if (is_arena) {
        // The law itself (the '*' row): bounces 1..3 and the emissive scale free on the reference level.
        for (u32 b = 1; b <= 3; ++b)
            if (std::string why_not = bake_sources(dxr, L, b, ui::kFitSourceSamples, false); !why_not.empty()) return refuse("source bake failed: " + why_not);
        bakes::FitRow best;
        best.objective = INFINITY;
        u32 best_bounces = 0;
        for (u32 b = 1; b <= 3; ++b) {
            const bakes::FitRow r = bakes::fit_row(ui::fit_problem(L, b), true, 0.f, bakes::AmbientCap::On);
            note("law refit, bounces %u: emissive %.6g, even objective %.6g, even %s", b, r.emissive, r.objective,
                 text(gi_metrics(L, false, linear(L, b, bakes::weights_of(r)))).c_str());
            if (r.objective < best.objective) {
                best = r;
                best_bounces = b;
            }
        }
        // Arena alone no longer defines the law: --joint-emissive checks the '*' row against every level (M4).
        note("%s alone would pick bounces %u, emissive_scale %.6g (the '*' row: bounces %u, emissive_scale %.6g)", name.c_str(),
             best_bounces, best.emissive, B, law.emissive_scale);
        globals = {true, row};
    }
    say(true, "%s: derived (%s, %.1f s)", name.c_str(), out.status.c_str(), std::chrono::duration<double>(Clock::now() - t0).count());
    if (keep_images) write_images(opt.images, L, provisional.value(), real.value());
    return out;
}

ComPtr<ID3D12Device> create_device() {
    ComPtr<IDXGIFactory4> factory;
    if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)))) return {};
    ComPtr<IDXGIAdapter1> adapter;
    for (UINT i = 0; factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; ++i) {
        DXGI_ADAPTER_DESC1 desc{};
        adapter->GetDesc1(&desc);
        if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0) continue;
        ComPtr<ID3D12Device> device;
        echo::gpusafe::hold_for_process();   // one heavy GPU job per machine
        echo::gpusafe::enable_dred();
        if (SUCCEEDED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)))) return device;
    }
    return {};
}

std::string residual(double v) { return v < 0 ? std::string("-") : std::to_string(v).substr(0, 6); }


// ---- LIGHTING-FIT-SHIP 4.3: the batch's modes, which tools/ship_lighting_fits.ps1 drives ----------------------

struct BatchArgs {
    std::string solve_level;
    fs::path corpus, roster, out, fit_manifest, proof_level_of, proof_manifest, proof_stage, check_approvals;
    bool list_missing = false, print_key = false;
    ui::FitAttemptRule rule;
};

constexpr const char* kStageNames[] = {"Sampling", "SunShadows", "LightSources", "RowFit", "GroundSky", "SkyRange"};
constexpr std::size_t kFitStages = std::size(kStageNames);

std::string stages_text(u32 mask) {
    std::string out;
    for (std::size_t s = 0; s < kFitStages; ++s)
        if (mask & (1u << s)) out += (out.empty() ? "" : ",") + std::string(kStageNames[s]);
    return out;
}

bool has_every_stage(const std::string& stages) {
    for (const char* s : kStageNames)
        if (("," + stages + ",").find("," + std::string(s) + ",") == std::string::npos) return false;
    return true;
}

std::string fit_key_of(const bakes::LightAssignment& law) { return bakes::law_fit_key(law) + ":" + bakes::kFitCode; }

std::optional<bakes::LightAssignment> batch_law() {
    Result<bakes::LightAssignment> law = ui::global_light_law();
    if (!law.ok() || law.value().source.rfind("*|", 0) != 0 || law.value().source == "*|none") {
        std::printf("FAIL batch: data/bake_calibration.tsv has no readable '*' row\n");
        return std::nullopt;
    }
    return law.value();
}

std::optional<std::vector<std::string>> roster_levels(const fs::path& roster) {
    Result<std::vector<persist::RosterEntry>> entries = persist::read_level_roster(roster);
    if (!entries.has_value()) {
        std::printf("FAIL batch: the level roster %s does not read\n", path_utf8(roster).c_str());
        return std::nullopt;
    }
    persist::install_level_roster(entries.value());
    std::vector<std::string> levels;
    for (const persist::RosterEntry& e : entries.value()) levels.push_back(e.name);
    std::sort(levels.begin(), levels.end());
    levels.erase(std::unique(levels.begin(), levels.end()), levels.end());
    return levels;
}

std::unique_ptr<ui::EditorSession> named_session() {
    auto session = std::make_unique<ui::EditorSession>();
    (void)session->load_names(fs::path(ECHO_SOURCE_DIR) / "recon/name_recovery/symbol_pool.txt");
    (void)session->add_level_roster(fs::path(ECHO_SOURCE_DIR) / "recon/name_recovery/level_names.json");
    return session;
}

std::string file_bytes(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

bool write_text(const fs::path& p, const std::string& text) {
    fs::path temp = p;
    temp += ".tmp";
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        out << text;
        if (!out.flush()) return false;
    }
    std::error_code ec;
    fs::rename(temp, p, ec);
    return !ec;
}

int print_fit_key() {
    const std::optional<bakes::LightAssignment> law = batch_law();
    if (!law) return 1;
    std::printf("key_scheme\t%s\nlaw_key\t%s\nfit_method\t%u\nbaker\t%u\nfit_code\t%s\n", std::string(bakes::kFitKeyScheme).c_str(),
                bakes::law_fit_key(*law).c_str(), bakes::kLightFitMethodVersion, bakes::kBakerVersion, bakes::kFitCode);
    return 0;
}

// One attempt at one level, through the editor's own open and solve path; exit 0 fitted, 2 refused or failed (the
// attempt is recorded), 1 when the level asks for no solve.
int solve_level(const BatchArgs& a) {
    const std::optional<std::vector<std::string>> levels = roster_levels(a.roster);
    const std::optional<bakes::LightAssignment> law = batch_law();
    if (!levels || !law) return 1;
    std::error_code ec;
    fs::create_directories(a.out / "attempts", ec);
    fs::create_directories(a.out / "no-shipped", ec);
    // The lookup misses the way a new user's does: nothing shipped, an empty cache.
    const ui::ScopedLightingTiers tiers(a.out / "no-shipped", a.out / "user");
    const auto t0 = Clock::now();
    const std::string stock = ui::stock_lightmap_sha256(a.corpus, a.solve_level);
    const fs::path attempts_file = a.out / "attempts" / (a.solve_level + ".tsv");
    const auto record = [&](const std::string& code, const std::string& reason_id, const std::string& message) {
        u32 malformed = 0;
        const u32 number = static_cast<u32>(ui::read_fit_attempts(attempts_file, &malformed).size()) + malformed + 1;
        const double seconds = std::chrono::duration<double>(Clock::now() - t0).count();
        const ui::FitAttempt attempt{fit_key_of(*law), stock, number, code, reason_id, seconds, message};
        std::ofstream(attempts_file, std::ios::binary | std::ios::app) << ui::fit_attempt_line(attempt) << '\n';
    };
    auto session = named_session();
    if (Status opened = session->open_stock_level(a.corpus, a.solve_level); !opened.ok()) {
        const Diagnostic& d = opened.diagnostics().front();
        record(d.code, {}, "the level does not open: " + d.message);
        std::printf("REFUSED solve-level: %s does not open (%s)\n", a.solve_level.c_str(), d.message.c_str());
        return 2;
    }
    if (!session->lighting_request()) {
        // The editor's own reason for no request: the shipped data/solved_lighting file it applied holds the level's row.
        const ui::SolvedLightingFile solved = ui::shipped_solved_lighting_file(a.solve_level);
        if (!solved.path.empty() && session->solved_lighting_file() == solved.path && !session->derived_lighting()) {
            record(std::string(ui::kSolvedLightingCode), solved.sha256, "covered by " + path_utf8(solved.path.filename()));
            std::printf("PASS solve-level: %s is covered by its solved lighting file %s; no fit applies\n", a.solve_level.c_str(),
                        path_utf8(solved.path.filename()).c_str());
            return 4;
        }
        std::printf("FAIL solve-level: %s has no lighting request\n", a.solve_level.c_str());
        return 1;
    }
    ui::FitProgress progress;
    std::atomic<bool> finished{false};
    u32 stages = 0;
    // FitProgress holds the running stage only; a 20 ms sampler records the set that ran.
    std::thread sampler([&] {
        while (!finished.load()) {
            stages |= 1u << static_cast<u32>(progress.stage.load());
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    });
    Result<ui::DerivedLighting> derived = ui::derive_requested_lighting(*session->lighting_request(), session->names(), &progress,
                                                                        ui::testing::explicit_solve_for_tests());
    finished = true;
    sampler.join();
    stages = (stages | 1u << static_cast<u32>(progress.stage.load())) & ((1u << kFitStages) - 1);
    if (!derived.ok()) {
        const Diagnostic& d = derived.diagnostics().front();
        record(d.code, d.spec_id.value_or(std::string()), d.message);
        std::printf("REFUSED solve-level: %s: %s %s\n", a.solve_level.c_str(), d.code.c_str(), d.message.c_str());
        return 2;
    }
    if (Status written = ui::write_derived_lighting_file(a.out, derived.value()); !written.ok()) {
        record("BATCH.WRITE", {}, written.diagnostics().front().message);
        std::printf("REFUSED solve-level: %s\n", written.diagnostics().front().message.c_str());
        return 2;
    }
    record(std::string(ui::kFitOkCode), {}, stages_text(stages));
    std::printf("PASS solve-level: %s fitted in %.0f s (%s)\n", a.solve_level.c_str(),
                std::chrono::duration<double>(Clock::now() - t0).count(), stages_text(stages).c_str());
    return 0;
}

std::string batch_report(const ui::FitManifest& m) {
    std::map<std::string, u32> totals;
    for (const ui::FitManifestRow& r : m.rows) ++totals[r.outcome];
    std::string out = "# Lighting batch report\n\nLaw key `" + m.law_key + "`, fit method " + std::to_string(m.fit_method) +
                      ", light baker " + std::to_string(m.baker) + ", fit code `" + m.fit_code + "`.\n\n";
    for (const auto& [outcome, n] : totals) out += "- " + outcome + ": " + std::to_string(n) + "\n";
    out += "\n| Level | Outcome | Attempts | Code | Message |\n|---|---|---|---|---|\n";
    for (const ui::FitManifestRow& r : m.rows)
        if (r.outcome == "refused" || r.outcome == "unsolved")
            out += "| " + r.level + " | " + r.outcome + " | " + std::to_string(r.attempts) + " | " + r.code + " | " + r.note + " |\n";
    return out;
}

// m4 and the classifier: drops every stage file that is not current under this key, then classifies each roster level.
int fit_manifest(const BatchArgs& a) {
    const std::optional<std::vector<std::string>> levels = roster_levels(a.roster);
    const std::optional<bakes::LightAssignment> law = batch_law();
    if (!levels || !law) return 1;
    const fs::path& stage = a.fit_manifest;
    const std::string fit_key = fit_key_of(*law);
    std::map<std::string, std::string> stock_of;
    for (const std::string& level : *levels) stock_of[level] = ui::stock_lightmap_sha256(a.corpus, level);
    std::map<std::string, ui::DerivedLighting> fitted;
    std::error_code ec;
    std::vector<fs::path> files;
    if (fs::is_directory(stage, ec))
        for (const fs::directory_entry& e : fs::directory_iterator(stage, ec))
            if (e.is_regular_file()) files.push_back(e.path());
    for (const fs::path& file : files) {
        const std::string name = path_utf8(file.filename());
        std::string why;
        if (file.extension() == ".tmp") {
            why = "an unfinished write";
        } else if (file.extension() == ".lighting") {
            Result<ui::DerivedLighting> d = ui::parse_lighting_sidecar(file_bytes(file));
            const auto stock = d.ok() ? stock_of.find(d.value().level) : stock_of.end();
            if (!d.ok()) why = "it does not parse";
            else if (stock == stock_of.end()) why = "it is for no roster level";
            else if (name != ui::lighting_cache_name(d.value().level, stock->second, *law) ||
                     !ui::lighting_is_current(d.value(), stock->second, *law))
                why = "it is not current under this fit key";
            else fitted[d.value().level] = std::move(d.value());
        } else {
            continue;
        }
        if (!why.empty()) {
            fs::remove(file, ec);
            std::printf("removed %s: %s\n", name.c_str(), why.c_str());
        }
    }
    ui::FitManifest m;
    m.key_scheme = bakes::kFitKeyScheme;
    m.law_key = bakes::law_fit_key(*law);
    m.law_row_sha256 = law->source.substr(2);
    m.fit_method = bakes::kLightFitMethodVersion;
    m.baker = bakes::kBakerVersion;
    m.fit_code = bakes::kFitCode;
    m.fit_code_proof = "batch";
    u32 ignored_total = 0;
    std::vector<std::string> pending;
    for (const std::string& level : *levels) {
        ui::FitManifestRow row;
        row.level = level;
        row.stock_sha256 = stock_of[level];
        if (row.stock_sha256.empty()) {
            row.outcome = "no_stock_lightmap";
            m.rows.push_back(std::move(row));
            continue;
        }
        u32 ignored = 0;
        std::vector<ui::FitAttempt> attempts =
            ui::current_fit_attempts(ui::read_fit_attempts(stage / "attempts" / (level + ".tsv")), fit_key, row.stock_sha256, &ignored);
        // A solved attempt counts only for the solved lighting file that ships now.
        const ui::SolvedLightingFile solved = ui::shipped_solved_lighting_file(level);
        ignored += static_cast<u32>(std::erase_if(attempts, [&](const ui::FitAttempt& at) {
            return at.code == ui::kSolvedLightingCode && (solved.path.empty() || at.reason_id != solved.sha256);
        }));
        ignored_total += ignored;
        const auto file = fitted.find(level);
        const ui::FitOutcome outcome = ui::classify_fit_attempts(attempts, file != fitted.end(), a.rule);
        row.attempts = static_cast<u32>(attempts.size());
        if (outcome == ui::FitOutcome::Pending) {
            pending.push_back(level + "\t" + std::to_string(attempts.size()) + "\t" + row.stock_sha256);
            continue;
        }
        if (outcome == ui::FitOutcome::Solved) {
            row.outcome = "solved";
            row.file = level + ".tsv";
            row.note = "covered by data/solved_lighting/" + row.file;
            for (const ui::FitAttempt& at : attempts)
                if (at.code == ui::kSolvedLightingCode) row.seconds = at.seconds;
        } else if (outcome == ui::FitOutcome::Fitted) {
            row.outcome = "fitted";
            row.file = ui::lighting_cache_name(level, row.stock_sha256, *law);
            row.gather_digest = file->second.gather_digest;
            for (const ui::FitAttempt& at : attempts)
                if (at.code == ui::kFitOkCode) row.seconds = at.seconds, row.stages = at.message;
        } else {
            const auto last_refusal = std::find_if(attempts.rbegin(), attempts.rend(), [](const ui::FitAttempt& at) {
                return ui::is_deterministic_fit_refusal(at.code);
            });
            const ui::FitAttempt& last = outcome == ui::FitOutcome::Refused ? *last_refusal : attempts.back();
            row.outcome = outcome == ui::FitOutcome::Refused ? "refused" : "unsolved";
            row.code = last.code;
            row.note = outcome == ui::FitOutcome::Refused ? last.message : "batch failed: " + last.message;
            for (const ui::FitAttempt& at : attempts) row.seconds += at.seconds;
        }
        m.rows.push_back(std::move(row));
    }
    if (ignored_total) std::printf("ignored %u attempts made under another fit key or stock lightmap\n", ignored_total);
    // The reader's rules (one row per level, one file per row) hold before anything is listed or written.
    if (Result<ui::FitManifest> back = ui::parse_fit_manifest(ui::fit_manifest_text(m)); !back.ok()) {
        std::printf("FAIL fit-manifest: %s\n", back.diagnostics().front().message.c_str());
        return 1;
    }
    for (const std::string& p : pending) std::printf("pending\t%s\n", p.c_str());
    if (a.list_missing) {
        std::printf("PENDING %zu levels\n", pending.size());
        return 0;
    }
    if (!pending.empty()) {
        std::printf("FAIL fit-manifest: %zu levels are still pending; fits.tsv is not written\n", pending.size());
        return 1;
    }
    if (!write_text(stage / "fits.tsv", ui::fit_manifest_text(m)) || !write_text(stage / "BATCH_REPORT.md", batch_report(m))) {
        std::printf("FAIL fit-manifest: fits.tsv or BATCH_REPORT.md could not be written in %s\n", path_utf8(stage).c_str());
        return 1;
    }
    std::map<std::string, u32> totals;
    for (const ui::FitManifestRow& r : m.rows) ++totals[r.outcome];
    std::printf("PASS fit-manifest: %u fitted, %u solved, %u refused, %u unsolved, %u without a stock lightmap\n", totals["fitted"],
                totals["solved"], totals["refused"], totals["unsolved"], totals["no_stock_lightmap"]);
    return 0;
}

struct KeptFit {
    std::string level, file_sha256, reason;
};

// tools/lighting_ship/kept_on_purpose.tsv: fitted levels that ship older values than today's solver gives. A row holds only for
// the exact file it names by SHA-256, so other values in that file end the exception. Prints why and returns nothing
// when a row doesn't hold.
std::optional<std::vector<KeptFit>> read_kept_fits(const fs::path& install, const ui::FitManifest& m) {
    std::vector<KeptFit> kept;
    std::ifstream in(fs::path(ECHO_SOURCE_DIR) / "tools/lighting_ship/kept_on_purpose.tsv", std::ios::binary);
    bool header = false;
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line.front() == '#') continue;
        if (!header) {
            header = line == "level\tfile_sha256\treason";
            if (header) continue;
            std::printf("FAIL proof: kept_on_purpose.tsv has no column line 'level, file_sha256, reason'\n");
            return std::nullopt;
        }
        const std::size_t first = line.find('\t'), second = first == std::string::npos ? first : line.find('\t', first + 1);
        if (second == std::string::npos || line.find_first_not_of(' ', second + 1) == std::string::npos) {
            std::printf("FAIL proof: kept_on_purpose.tsv: '%s' is not 'level, file_sha256, reason'\n", line.c_str());
            return std::nullopt;
        }
        KeptFit k{line.substr(0, first), line.substr(first + 1, second - first - 1), line.substr(second + 1)};
        const ui::FitManifestRow* row = m.row(k.level);
        if (!row || row->outcome != "fitted") {
            std::printf("FAIL proof: kept_on_purpose.tsv names %s, which is no fitted level\n", k.level.c_str());
            return std::nullopt;
        }
        const std::string bytes = file_bytes(install / row->file);
        const Result<model::Sha256> digest = persist::sha256({reinterpret_cast<const u8*>(bytes.data()), bytes.size()});
        if (!digest.ok() || persist::sha256_hex(digest.value()) != k.file_sha256) {
            std::printf("FAIL proof: %s ships other values than the ones kept_on_purpose.tsv keeps\n", k.level.c_str());
            return std::nullopt;
        }
        kept.push_back(std::move(k));
    }
    return kept;
}

// -Proof's level: of the fitted levels that ran every fit stage and weren't kept on purpose, the one with the fewest seconds.
const ui::FitManifestRow* proof_row(const ui::FitManifest& m, const std::vector<KeptFit>& kept) {
    const ui::FitManifestRow* best = nullptr;
    for (const ui::FitManifestRow& r : m.rows)
        if (r.outcome == "fitted" && has_every_stage(r.stages) && std::ranges::find(kept, r.level, &KeptFit::level) == kept.end() &&
            (!best || r.seconds < best->seconds))
            best = &r;
    return best;
}

int proof_level(const BatchArgs& a) {
    Result<ui::FitManifest> m = ui::read_fit_manifest(a.proof_level_of / "fits.tsv");
    if (!m.ok()) {
        std::printf("FAIL proof: %s\n", m.diagnostics().front().message.c_str());
        return 1;
    }
    const std::optional<std::vector<KeptFit>> kept = read_kept_fits(a.proof_level_of, m.value());
    if (!kept) return 1;
    const ui::FitManifestRow* row = proof_row(m.value(), *kept);
    if (!row) {
        std::printf("FAIL proof: no fitted level exercises every fit stage\n");
        return 1;
    }
    std::printf("proof-level\t%s\t%s\n", row->level.c_str(), row->stages.c_str());
    return 0;
}

int proof_manifest(const BatchArgs& a) {
    const std::optional<bakes::LightAssignment> law = batch_law();
    if (!law) return 1;
    const fs::path manifest_file = a.proof_manifest / "fits.tsv";
    Result<ui::FitManifest> m = ui::read_fit_manifest(manifest_file);
    if (!m.ok()) {
        std::printf("FAIL proof: %s\n", m.diagnostics().front().message.c_str());
        return 1;
    }
    if (m.value().law_key != bakes::law_fit_key(*law) || m.value().baker != bakes::kBakerVersion ||
        m.value().fit_method != bakes::kLightFitMethodVersion || m.value().key_scheme != bakes::kFitKeyScheme) {
        std::printf("FAIL proof: the shipped fits are stale (law key, baker or fit method); run the full batch\n");
        return 1;
    }
    const std::optional<std::vector<KeptFit>> kept = read_kept_fits(a.proof_manifest, m.value());
    if (!kept) return 1;
    for (const KeptFit& k : *kept)
        std::printf("kept on purpose, not proven by this run: %s (%s)\n", k.level.c_str(), k.reason.c_str());
    const ui::FitManifestRow* row = proof_row(m.value(), *kept);
    if (!row) {
        std::printf("FAIL proof: no fitted level exercises every fit stage\n");
        return 1;
    }
    const fs::path fresh = a.proof_stage / row->file, shipped = a.proof_manifest / row->file;
    std::error_code ec;
    if (!fs::is_regular_file(fresh, ec) || file_bytes(fresh) != file_bytes(shipped)) {
        std::printf("FAIL proof: %s solves differently under the new fit code; bump kLightFitMethodVersion and run the full batch\n",
                    row->level.c_str());
        return 1;
    }
    const std::string level = row->level, stages = row->stages;
    m.value().fit_code = bakes::kFitCode;
    m.value().fit_code_proof = "proof " + level + " " + stages + " byte-identical";
    if (!write_text(manifest_file, ui::fit_manifest_text(m.value()))) {
        std::printf("FAIL proof: %s could not be rewritten\n", path_utf8(manifest_file).c_str());
        return 1;
    }
    std::printf("PASS proof: %s solves byte-identically under fit code %s\n", level.c_str(), bakes::kFitCode);
    return 0;
}

// check_package (8b)'s approval check: the shared reader over an installed derived_lighting folder.
int check_approvals(const BatchArgs& a) {
    Result<ui::FitManifest> m = ui::read_fit_manifest(a.check_approvals / "fits.tsv");
    Result<std::vector<ui::UnsolvedApproval>> approvals = ui::read_unsolved_approvals(a.check_approvals / "unsolved_approved.tsv");
    if (!m.ok() || !approvals.ok()) {
        std::printf("FAIL fits: %s\n", (!m.ok() ? m.diagnostics() : approvals.diagnostics()).front().message.c_str());
        return 1;
    }
    const ui::ApprovalCheck check = ui::check_unsolved_approvals(m.value(), approvals.value());
    for (const std::string& line : check.approved) std::printf("APPROVED fits: %s\n", line.c_str());
    for (const std::string& line : check.failures) std::printf("FAIL fits: %s\n", line.c_str());
    if (check.failures.empty()) std::printf("PASS fits: %zu approvals hold\n", check.approved.size());
    return check.failures.empty() ? 0 : 1;
}

std::optional<int> run_batch_mode(int argc, char** argv) {
    BatchArgs a;
    bool batch = false;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        const bool more = i + 1 < argc;
        if (arg == "--solve-level" && more) a.solve_level = argv[++i], batch = true;
        else if (arg == "--fit-manifest" && more) a.fit_manifest = argv[++i], batch = true;
        else if (arg == "--proof-level" && more) a.proof_level_of = argv[++i], batch = true;
        else if (arg == "--proof-manifest" && more) a.proof_manifest = argv[++i], batch = true;
        else if (arg == "--check-approvals" && more) a.check_approvals = argv[++i], batch = true;
        else if (arg == "--print-fit-key") a.print_key = batch = true;
        else if (arg == "--proof-stage" && more) a.proof_stage = argv[++i];
        else if (arg == "--list-missing") a.list_missing = true;
        else if (arg == "--max-attempts" && more) a.rule.max_attempts = static_cast<u32>(std::max(1, std::atoi(argv[++i])));
        else if (arg == "--out" && more) a.out = argv[++i];
        else if (arg == "--corpus" && more) a.corpus = argv[++i];
        else if (arg == "--roster" && more) a.roster = argv[++i];
    }
    if (!batch) return std::nullopt;
    if (a.print_key) return print_fit_key();
    if (!a.check_approvals.empty()) return check_approvals(a);
    if (!a.proof_level_of.empty()) return proof_level(a);
    if (!a.proof_manifest.empty()) {
        if (a.proof_stage.empty()) return std::printf("FAIL proof: --proof-manifest needs --proof-stage\n"), 1;
        return proof_manifest(a);
    }
    if (a.corpus.empty() || a.roster.empty()) return std::printf("FAIL batch: --corpus and --roster are required\n"), 1;
    if (!a.solve_level.empty()) {
        if (a.out.empty()) return std::printf("FAIL solve-level: --out <stage> is required\n"), 1;
        return solve_level(a);
    }
    return fit_manifest(a);
}

}  // namespace

int main(int argc, char** argv) {
    if (const std::optional<int> rc = run_batch_mode(argc, argv)) return *rc;
    fs::path corpus, roster, law_row;
    std::vector<std::string> levels;
    Options opt;
    Globals globals;
    bool constant_sky = false;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--corpus" && i + 1 < argc) corpus = argv[++i];
        else if (arg == "--roster" && i + 1 < argc) roster = argv[++i];
        else if (arg == "--level" && i + 1 < argc) levels.push_back(argv[++i]);
        else if (arg == "--images" && i + 1 < argc) opt.images = argv[++i];
        else if (arg == "--image-level" && i + 1 < argc) opt.image_levels.push_back(argv[++i]);
        else if (arg == "--drop-rowless") g_drop_rowless = true;
        else if (arg == "--volume-lights") opt.volume_lights = true;
        else if (arg == "--volume-fit") opt.volume_fit = true;
        else if (arg == "--parity-only") opt.parity_only = true;
        else if (arg == "--law-row" && i + 1 < argc) law_row = argv[++i];
        else if (arg == "--joint-emissive") opt.joint_emissive = true;
        else if (arg == "--global-fit") opt.global_fit = true;
        else if (arg == "--fit-only") opt.fit_only = opt.global_fit = true;
        else if (arg == "--dump-problems" && i + 1 < argc) opt.dump_problems = argv[++i];
        else if (arg == "--from-problems" && i + 1 < argc) opt.from_problems = argv[++i], opt.fit_only = opt.global_fit = true;
        else if (arg == "--ship-derived" && i + 1 < argc) opt.ship_derived = argv[++i];
        // ConstantSky, the old sky-on-a-miss model, reproduces the before numbers (the per-set must-fail).
        else if (arg == "--ambient-model" && i + 1 < argc) constant_sky = std::string(argv[++i]) == "ConstantSky";
    }
    if (corpus.empty() || roster.empty()) {
        std::printf("usage: bake_calib_tests --corpus <dir> --roster <level_roster.tsv> [--level L]... [--images D] "
                    "[--image-level L]... [--drop-rowless] [--ambient-model ShortRangeSky|ConstantSky]\n");
        return 2;
    }
    Result<std::vector<persist::RosterEntry>> entries = persist::read_level_roster(roster);
    if (!entries.has_value()) { say(false, "the level roster reads"); return 1; }
    persist::install_level_roster(entries.value());
    Result<bakes::LightAssignment> law = ui::global_light_law();
    if (!law.ok() || law.value().source.rfind("*|", 0) != 0) {
        say(false, "the global '*' row of data/bake_calibration.tsv reads (%s)", law.ok() ? law.value().source.c_str() : first_error(law.diagnostics()).c_str());
        return 1;
    }
    if (!law_row.empty()) {
        // A candidate '*' row (a SKY_ROW line's assignment), scored in place of the table's.
        std::ifstream file(law_row, std::ios::binary);
        std::string text;
        std::getline(file, text);
        while (!text.empty() && (text.back() == '\r' || text.back() == ' ')) text.pop_back();
        Result<bakes::LightAssignment> row = bakes::parse_assignment(text);
        if (!row.ok()) { say(false, "--law-row %s parses (%s)", law_row.string().c_str(), first_error(row.diagnostics()).c_str()); return 1; }
        const std::string source = law.value().source;
        law.value() = row.value();
        law.value().source = source;
    }
    if (constant_sky) law.value().ambient = bakes::AmbientModel::ConstantSky;
    note("global law: %s", bakes::serialise(law.value()).c_str());
    if (levels.empty()) {
        // every roster level whose CGLightMap names a GI page, arena first (its derived row is the transfer row)
        for (const persist::RosterEntry& e : entries.value())
            if (is_lit(corpus, e.name)) levels.push_back(e.name);
        std::sort(levels.begin(), levels.end());
        levels.erase(std::unique(levels.begin(), levels.end()), levels.end());
        note("lit levels (roster %s, CGLightMap with a GI page in %s): %zu", roster.string().c_str(), corpus.string().c_str(), levels.size());
    }
    if (const auto arena = std::find(levels.begin(), levels.end(), "mpl_arena_a"); arena != levels.end()) std::rotate(levels.begin(), arena, arena + 1);

    std::vector<Outcome> outcomes;
    std::vector<JointLevel> joint;
    if (!opt.from_problems.empty()) {
        for (const std::string& name : levels) {
            const fs::path file = opt.from_problems / (name + ".fitp");
            if (!fs::exists(file)) continue;
            std::optional<JointLevel> j = read_problem(file);
            if (!j) {
                say(false, "%s reads", file.string().c_str());
                return 1;
            }
            joint.push_back(std::move(*j));
        }
        note("fit inputs from %s: %zu levels", opt.from_problems.string().c_str(), joint.size());
        levels.clear();
    }
    for (const std::string& name : levels) {
        auto session = std::make_unique<ui::EditorSession>();
        (void)session->load_names(fs::path(ECHO_SOURCE_DIR) / "recon/name_recovery/symbol_pool.txt");
        (void)session->add_level_roster(fs::path(ECHO_SOURCE_DIR) / "recon/name_recovery/level_names.json");
        // A device and a baker per level: a level whose bake hangs the GPU (TDR) must not take the rest with it.
        const ComPtr<ID3D12Device> device = create_device();
        if (!device) { say(false, "a D3D12 device"); return 1; }
        auto made = rb::DxrBaker::create(device.Get());
        if (!made.ok()) { say(false, "DxrBaker (%s)", first_error(made.diagnostics()).c_str()); return 1; }
        Level L;
        outcomes.push_back(run_level(*made.value(), *session, corpus, name, law.value(), opt, globals, L));
        if ((opt.joint_emissive || opt.global_fit) && L.source_e.contains({law.value().bounces, bakes::kFitAmbient}))
        {
            joint.push_back({name, outcomes.back().sky, outcomes.back().environment, outcomes.back().directional, std::move(L.samples), std::move(L.source_e), L.median});
            if (!opt.dump_problems.empty()) {
                fs::create_directories(opt.dump_problems);
                say(write_problem(opt.dump_problems / (name + ".fitp"), joint.back()), "%s: fit inputs written", name.c_str());
            }
        }
    }
    if (!opt.dump_problems.empty()) opt.global_fit = false;
    // A level whose samples cannot constrain the fit (black stock, a missing half) would only skew it.
    std::erase_if(joint, [&](const JointLevel& j) {
        const std::string why = bakes::unusable_fit_level(j.problem(law.value().bounces)).text;
        if (!why.empty()) note("excluded from the fit: %s: %s", j.name.c_str(), why.c_str());
        return !why.empty();
    });   // the inputs are the run's output; refit with --from-problems
    if (opt.joint_emissive) {
        // M4: the one emissive scale, fitted across every level at once; each level keeps its own ambient and
        // class flags. Levels without emissive light constrain it only through their ambient.
        // The law's bounces are a choice (3: emission interreflects, DIAG_BAKE_COLOR); 1 and 2 are reported.
        const u32 law_bounces = law.value().bounces;
        bakes::JointEmissiveFit best;
        for (u32 b = 1; b <= 3; ++b) {
            std::vector<bakes::FitProblem> problems;
            for (const JointLevel& j : joint) problems.push_back(j.problem(b));
            bakes::JointEmissiveFit fit = bakes::fit_emissive_jointly(problems);
            note("joint emissive, bounces %u, %zu levels: emissive_scale %.6g, mean texel objective %.6g", b, joint.size(), fit.emissive, fit.objective);
            if (b == law_bounces) best = std::move(fit);
        }
        std::array<std::vector<f32>, 3> ambient;
        for (std::size_t i = 0; i < best.levels.size(); ++i) {
            std::string odd;
            for (const auto& [set, ev] : best.levels[i].odd_ev) odd += " " + std::to_string(ev).substr(0, 5);
            for (int c = 0; c < 3; ++c) ambient[c].push_back(best.levels[i].row.ambient[c]);
            note("joint emissive, %-28s ambient %.4f %.4f %.4f held-out worst %.2f EV:%s", joint[i].name.c_str(), best.levels[i].row.ambient[0],
                 best.levels[i].row.ambient[1], best.levels[i].row.ambient[2], bakes::worst_set_ev(best.levels[i].odd_ev), odd.c_str());
        }
        // The '*' row's ambient, for a map no stock lightmap calibrates: the median capped ambient per channel.
        f32 median[3]{};
        for (int c = 0; c < 3; ++c)
            if (!ambient[c].empty()) {
                std::sort(ambient[c].begin(), ambient[c].end());
                median[c] = ambient[c][ambient[c].size() / 2];
            }
        note("joint emissive, median ambient over levels: %.5f %.5f %.5f (the '*' row: %.5f %.5f %.5f)", median[0], median[1], median[2],
             law.value().ambient_radiance.r, law.value().ambient_radiance.g, law.value().ambient_radiance.b);
        say(std::fabs(best.emissive / law.value().emissive_scale - 1.f) <= 0.02f,
            "the '*' row's emissive_scale is the joint fit at its bounces %u (%.6g vs %.6g, within 2 %%)", law_bounces, best.emissive,
            law.value().emissive_scale);
    }

    if (opt.global_fit && !joint.empty()) {
        // One law for every map: the constants are fitted once over all levels, then each level is scored
        // with them, and each level again with constants fitted WITHOUT it (how a map the fit never saw bakes).
        const auto worst_of = [](const bakes::GlobalLevelScore& s) {
            return std::max(bakes::worst_set_ev(s.even_ev), bakes::worst_set_ev(s.odd_ev));
        };
        const auto flags_text = [](const bakes::FitRow& r) {
            std::string t;
            for (u32 k = 0; k < bakes::kFitClassCount; ++k) t += r.flag[k] ? '1' : '0';
            return t;
        };
        {
            // Each level under the law row as it is: what a refit has to beat, and where it stands per level.
            bakes::FitRow shipped;
            const bakes::LightAssignment& a = law.value();
            shipped.ambient[0] = a.ambient_radiance.r, shipped.ambient[1] = a.ambient_radiance.g, shipped.ambient[2] = a.ambient_radiance.b;
            shipped.emissive = a.emissive_scale;
            shipped.flag[bakes::kFitSun - bakes::kFitFirstClass] = a.directional.bounce_in_gi;
            shipped.flag[bakes::kFitSecondaryDirectional - bakes::kFitFirstClass] = a.secondary_directional.bounce_in_gi;
            shipped.flag[bakes::kFitPunOccPunctual - bakes::kFitFirstClass] = a.punocc_punctual.bounce_in_gi;
            shipped.flag[bakes::kFitSpot - bakes::kFitFirstClass] = a.spot.bounce_in_gi;
            shipped.flag[bakes::kFitPoint - bakes::kFitFirstClass] = a.point.bounce_in_gi;
            double sum = 0;
            for (const JointLevel& j : joint) {
                const bakes::FitProblem f = j.problem(a.bounces);
                const double objective = bakes::score_level(f, shipped).objective;
                const std::string why = bakes::unusable_fit_level(f).text;
                sum += objective;
                std::string sources;
                for (u32 s = 0; s < bakes::kFitSources; ++s) sources += f.columns[s].empty() ? '-' : '0' + static_cast<char>(s);
                note("law row on %-28s objective %.4f | %zu samples, median %.4g, sources %s, environment %s, %s", j.name.c_str(), objective,
                     j.samples.size(), j.median, sources.c_str(), j.environment ? "yes" : "no", why.empty() ? "usable" : why.c_str());
            }
            note("law row over %zu levels: mean objective %.5f", joint.size(), joint.empty() ? 0.0 : sum / static_cast<double>(joint.size()));
        }
        const std::vector<u32> bounce_list = opt.fit_only ? std::vector<u32>{law.value().bounces} : std::vector<u32>{1, 2, 3};
        u32 best_bounces = bounce_list.front();
        bakes::GlobalFit best;
        best.row.objective = INFINITY;
        for (const u32 b : bounce_list) {
            std::vector<bakes::FitProblem> problems;
            for (const JointLevel& j : joint) problems.push_back(j.problem(b));
            bakes::GlobalFit fit = bakes::fit_global_row(problems);
            note("global fit, bounces %u, %zu levels: ambient %.5f %.5f %.5f emissive_scale %.5g flags(sun,sec,punocc,spot,point) %s, mean objective %.5f",
                 b, joint.size(), fit.row.ambient[0], fit.row.ambient[1], fit.row.ambient[2], fit.row.emissive, flags_text(fit.row).c_str(),
                 fit.row.objective);
            for (std::size_t i = 0; i < joint.size(); ++i)
                note("global fit, bounces %u, %-28s objective %.4f worst set %.2f EV", b, joint[i].name.c_str(), fit.levels[i].objective,
                     worst_of(fit.levels[i]));
            if (fit.row.objective < best.row.objective) {
                best = std::move(fit);
                best_bounces = b;
            }
        }
        const auto row_of = [&](const bakes::FitRow& fitted, bakes::SkyLaw sky_law) {
            bakes::LightAssignment row = law.value();
            row.bounces = best_bounces;
            row.sky_law = sky_law;
            row.ambient_radiance = {fitted.ambient[0], fitted.ambient[1], fitted.ambient[2]};
            row.emissive_scale = fitted.emissive;
            row.directional.bounce_in_gi = fitted.flag[bakes::kFitSun - bakes::kFitFirstClass];
            row.secondary_directional.bounce_in_gi = fitted.flag[bakes::kFitSecondaryDirectional - bakes::kFitFirstClass];
            row.punocc_punctual.bounce_in_gi = fitted.flag[bakes::kFitPunOccPunctual - bakes::kFitFirstClass];
            row.spot.bounce_in_gi = fitted.flag[bakes::kFitSpot - bakes::kFitFirstClass];
            row.point.bounce_in_gi = fitted.flag[bakes::kFitPoint - bakes::kFitFirstClass];
            return row;
        };
        {
            std::vector<bakes::FitProblem> problems;
            for (const JointLevel& j : joint) problems.push_back(j.problem(best_bounces));
            if (const std::string why = bakes::collapsed_global_row(best.row, problems); !why.empty()) {
                say(false, "fit collapsed: %s (ambient %.3g %.3g %.3g, emissive_scale %.3g, flags %s, mean objective %.5f); no row is written",
                    why.c_str(), best.row.ambient[0], best.row.ambient[1], best.row.ambient[2], best.row.emissive, flags_text(best.row).c_str(),
                    best.row.objective);
                return 1;
            }
        }
        std::printf("GLOBAL_ROW\t%s\n", bakes::serialise(row_of(best.row, bakes::SkyLaw::Uniform)).c_str());

        // SKYLAW: each candidate puts the map's own authored quantity on the global constants (FitProblem's
        // bases). The class flags stay at the uniform fit's, which leave-one-out never moved.
        struct Candidate {
            const char* name;
            bakes::SkyLaw sky_law;   // the shipped law it is; Uniform for the diagnostic candidates
            std::function<void(const JointLevel&, bakes::FitProblem&)> set;
        };
        const auto scalar_ambient = [](bakes::FitProblem& f, double k) {
            for (int c = 0; c < 3; ++c) f.ambient_basis[c] = static_cast<f32>(k);
        };
        const auto exposure_scale = [](const JointLevel& j) { return bakes::sky_scale(bakes::SkyLaw::Exposure, j.sky); };
        const std::vector<Candidate> candidates = {
            {"uniform", bakes::SkyLaw::Uniform, [](const JointLevel&, bakes::FitProblem&) {}},
            {"exposure", bakes::SkyLaw::Exposure, [&](const JointLevel& j, bakes::FitProblem& f) { scalar_ambient(f, exposure_scale(j)); }},
            {"exposure+emissive", bakes::SkyLaw::Uniform,
             [&](const JointLevel& j, bakes::FitProblem& f) {
                 scalar_ambient(f, exposure_scale(j));
                 f.emissive_basis = exposure_scale(j);
             }},
            {"fog", bakes::SkyLaw::Uniform,
             [&](const JointLevel& j, bakes::FitProblem& f) {
                 const f32 rgb[3]{j.sky.fog.r, j.sky.fog.g, j.sky.fog.b};
                 scalar_ambient(f, bakes::fit_luminance(rgb));
             }},
            {"directional", bakes::SkyLaw::Uniform, [&](const JointLevel& j, bakes::FitProblem& f) { scalar_ambient(f, j.directional); }},
        };
        std::vector<bakes::FitProblem> all;
        for (const JointLevel& j : joint) all.push_back(j.problem(best_bounces));

        // The ambient each level would take on its own (log2 of a factor on the uniform row's, emissive and flags
        // held): what a candidate's basis has to predict.
        for (std::size_t i = 0; i < all.size(); ++i) {
            const auto cost = [&](double s) {
                bakes::FitWeights w = bakes::weights_of(best.row);
                for (int c = 0; c < 3; ++c) w[c] *= std::exp2(s);
                return bakes::texel_objective(all[i], w);
            };
            double lo = -8, hi = 8;
            for (int it = 0; it < 48; ++it) {
                const double a = lo + (hi - lo) * 0.381966, b = hi - (hi - lo) * 0.381966;
                if (cost(a) < cost(b)) hi = b;
                else lo = a;
            }
            const double s = 0.5 * (lo + hi);
            const f32 fog[3]{joint[i].sky.fog.r, joint[i].sky.fog.g, joint[i].sky.fog.b};
            note("sky law, %-28s own ambient %+.2f EV on the uniform row (objective %.4f vs %.4f) | exposure %+.2f EV, fog lum %.3f, "
                 "directional %.3f", joint[i].name.c_str(), s, cost(s), cost(0), joint[i].sky.exposure, bakes::fit_luminance(fog),
                 joint[i].directional);
        }

        const Candidate* chosen = &candidates.front();
        double chosen_objective = INFINITY;
        std::string star_row;        // the lowest-objective row a candidate ships as
        double star_objective = INFINITY;
        for (const Candidate& c : candidates) {
            std::vector<bakes::FitProblem> problems = all;
            for (std::size_t i = 0; i < problems.size(); ++i) c.set(joint[i], problems[i]);
            const bakes::GlobalFit fit = bakes::fit_global_row(problems, &best.row);
            double worst = 0;
            for (const bakes::GlobalLevelScore& s : fit.levels) worst = std::max(worst, worst_of(s));
            note("sky law %-18s bounces %u: ambient %.5f %.5f %.5f emissive_scale %.5g flags %s, mean objective %.5f, worst set over levels %.2f EV",
                 c.name, best_bounces, fit.row.ambient[0], fit.row.ambient[1], fit.row.ambient[2], fit.row.emissive, flags_text(fit.row).c_str(),
                 fit.row.objective, worst);
            for (std::size_t i = 0; i < joint.size(); ++i)
                note("sky law %-18s %-28s objective %.4f worst set %.2f EV", c.name, joint[i].name.c_str(), fit.levels[i].objective,
                     worst_of(fit.levels[i]));
            const std::string collapsed = bakes::collapsed_global_row(fit.row, problems);
            if (!collapsed.empty()) note("sky law %s: fit collapsed: %s; not a candidate", c.name, collapsed.c_str());
            else if (c.sky_law != bakes::SkyLaw::Uniform || &c == &candidates.front()) {
                std::printf("SKY_ROW\t%s\t%s\n", c.name, bakes::serialise(row_of(fit.row, c.sky_law)).c_str());
                std::fflush(stdout);
                if (fit.row.objective < star_objective) {
                    star_objective = fit.row.objective;
                    star_row = bakes::serialise(row_of(fit.row, c.sky_law));
                }
            }
            if (collapsed.empty() && fit.row.objective < chosen_objective) {
                chosen_objective = fit.row.objective;
                chosen = &c;
            }
        }
        note("sky law: lowest mean objective: %s (%.5f)", chosen->name, chosen_objective);
        // The data/bake_calibration.tsv line, as is: its source= names the law this fit ran on ("*|" + the sha256 of
        // that table's "*" line), which is how every refit of the row has been stamped.
        if (star_row.empty()) {
            say(false, "fit collapsed: every sky-law candidate; no STAR_ROW");
            return 1;
        }
        const std::size_t status_at = star_row.find(";status=") + 8;
        std::printf("STAR_ROW\t*\t%s\t%s\n", star_row.substr(status_at, star_row.find(';', status_at) - status_at).c_str(), star_row.c_str());
        note("STAR_ROW objective %.5f, fitted on the law %s", star_objective, law.value().source.c_str());
        std::fflush(stdout);

        // Leave-one-out for the uniform row and the shipped sky law. Each line is flushed as it lands; a run
        // without the closing "complete" line was cut short.
        for (const Candidate* c : {&candidates[0], &candidates[1]}) {
            std::vector<bakes::FitProblem> problems = all;
            for (std::size_t i = 0; i < problems.size(); ++i) c->set(joint[i], problems[i]);
            const bakes::GlobalFit in_fit = bakes::fit_global_row(problems, &best.row);
            std::size_t done = 0;
            for (std::size_t out = 0; out < problems.size() && problems.size() > 1; ++out) {
                std::vector<bakes::FitProblem> rest;
                for (std::size_t i = 0; i < problems.size(); ++i)
                    if (i != out) rest.push_back(problems[i]);
                const bakes::GlobalFit without = bakes::fit_global_row(rest, &best.row);
                const bakes::GlobalLevelScore held = bakes::score_level(problems[out], without.row);
                note("leave-one-out %-10s bounces %u, %-28s held-out objective %.4f (in-fit %.4f) worst set %.2f EV (in-fit %.2f); "
                     "fitted without it: ambient %.5f %.5f %.5f emissive_scale %.5g flags %s",
                     c->name, best_bounces, joint[out].name.c_str(), held.objective, in_fit.levels[out].objective, worst_of(held),
                     worst_of(in_fit.levels[out]), without.row.ambient[0], without.row.ambient[1], without.row.ambient[2], without.row.emissive,
                     flags_text(without.row).c_str());
                ++done;
            }
            note("leave-one-out %s complete: %zu of %zu levels", c->name, done, problems.size());
        }
    }

    std::printf("\n== levels ==\n");
    for (const Outcome& o : outcomes)
        std::printf("%-28s %-12s fit %s test %s transfer %s | %s\n", o.level.c_str(), o.status.c_str(), residual(o.fit_residual).c_str(),
                    residual(o.test_residual).c_str(), residual(o.transfer_residual).c_str(), o.note.c_str());
    std::printf("\n%s: %d failure(s)\n", g_failures == 0 ? "ALL PASS" : "FAILED", g_failures);
    return g_failures == 0 ? 0 : 1;
}
