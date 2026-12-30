#include <ui/lighting_derivation.hpp>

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
#include <mutex>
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
#include "light_fit_stages.hpp"

namespace echo::ui {
namespace {

namespace rb = render::bake;
namespace gpu = bakes::gpu;

std::optional<std::map<u32, double>> parse_ev(std::string_view text) {
    std::map<u32, double> ev;
    while (!text.empty()) {
        const std::size_t comma = text.find(',');
        const std::string_view cell = text.substr(0, comma);
        const std::size_t colon = cell.find(':');
        if (colon == std::string_view::npos) return std::nullopt;
        u32 set = 0;
        double v = 0;
        const std::string_view set_text = cell.substr(0, colon);
        std::string_view v_text = cell.substr(colon + 1);
        if (!v_text.empty() && v_text.front() == '+') v_text.remove_prefix(1);
        if (std::from_chars(set_text.data(), set_text.data() + set_text.size(), set).ec != std::errc{} ||
            std::from_chars(v_text.data(), v_text.data() + v_text.size(), v).ec != std::errc{})
            return std::nullopt;
        ev[set] = v;
        text = comma == std::string_view::npos ? std::string_view{} : text.substr(comma + 1);
    }
    return ev;
}

// ScopedLightingTiers' redirections, innermost last.
struct TierOverride {
    std::filesystem::path shipped, user;
};
std::mutex g_tiers_mutex;
std::vector<TierOverride> g_tiers;

std::optional<TierOverride> tier_override() {
    std::lock_guard lock(g_tiers_mutex);
    if (g_tiers.empty()) return std::nullopt;
    return g_tiers.back();
}

}  // namespace

ScopedLightingTiers::ScopedLightingTiers(std::filesystem::path shipped, std::filesystem::path user) {
    std::lock_guard lock(g_tiers_mutex);
    g_tiers.push_back({std::move(shipped), std::move(user)});
}

ScopedLightingTiers::~ScopedLightingTiers() {
    std::lock_guard lock(g_tiers_mutex);
    g_tiers.pop_back();
}

Result<DerivedLighting> parse_lighting_sidecar(std::string_view text) {
    using R = Result<DerivedLighting>;
    DerivedLighting d;
    bool method = false, stock = false, law = false, samples = false, even = false, odd = false, assignment = false;
    while (!text.empty()) {
        const std::size_t end = text.find('\n');
        std::string_view line = text.substr(0, end);
        text = end == std::string_view::npos ? std::string_view{} : text.substr(end + 1);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (line.empty()) continue;
        const std::size_t eq = line.find('=');
        if (eq == std::string_view::npos) return R(std::vector<Diagnostic>{refusal("the lighting line \"" + std::string(line) + "\" has no '='.")});
        const std::string_view key = line.substr(0, eq), value = line.substr(eq + 1);
        const auto number = [&](auto& out) { return std::from_chars(value.data(), value.data() + value.size(), out).ec == std::errc{}; };
        bool read = true;
        if (key == "method") read = method = number(d.method_version);
        else if (key == "level") d.level = value;
        else if (key == "stock_lightmap_sha256") { d.stock_sha256 = value; stock = true; }
        else if (key == "law_sha256") { d.law_sha256 = value; law = true; }
        else if (key == "samples") read = samples = number(d.samples);
        else if (key == "gather_digest") d.gather_digest = value;
        else if (key == "even_ev" || key == "odd_ev") {
            std::optional<std::map<u32, double>> ev = parse_ev(value);
            read = ev.has_value();
            if (read) (key == "even_ev" ? d.even_ev : d.odd_ev) = std::move(*ev);
            (key == "even_ev" ? even : odd) = read;
        } else if (key == "assignment") {
            Result<bakes::LightAssignment> a = bakes::parse_assignment(value);
            if (!a.ok()) return R(diagnostics_of(a));
            d.assignment = std::move(a.value());
            assignment = true;
        } else {
            return R(std::vector<Diagnostic>{refusal("the lighting key \"" + std::string(key) + "\" is unknown.")});
        }
        if (!read) return R(std::vector<Diagnostic>{refusal("the lighting value \"" + std::string(line) + "\" does not read.")});
    }
    if (!(method && stock && law && samples && even && odd && assignment)) return R(std::vector<Diagnostic>{refusal("the lighting record is missing a field.")});
    // A record from before the stamp said Calibrated whatever its fit; its own held-out EVs decide. A stamped record
    // keeps its stamp: odd_ev is stored at 4 decimals, so re-stamping would move fit_error_ev and with it the row.
    if (!(d.assignment.fit_error_ev > 0)) stamp_fit_quality(d);
    return d;
}

bool lighting_is_current(const DerivedLighting& d, const std::string& stock_sha256, const bakes::LightAssignment& law) {
    return d.method_version == bakes::kLightFitMethodVersion && !stock_sha256.empty() && d.stock_sha256 == stock_sha256 &&
           d.law_sha256 == bakes::law_fit_key(law);
}

std::filesystem::path lighting_cache_dir() {
    if (const std::optional<TierOverride> o = tier_override()) return o->user;
    return user_bake_cache_dir() / "lighting";
}

std::filesystem::path shipped_lighting_dir() {
    if (const std::optional<TierOverride> o = tier_override()) return o->shipped;
    wchar_t exe[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, exe, MAX_PATH) == 0) return {};
    const std::filesystem::path dir = std::filesystem::path(exe).parent_path();
    std::error_code ec;
    if (std::filesystem::is_directory(dir / "bake" / "derived_lighting", ec)) return dir / "bake" / "derived_lighting";
    std::filesystem::path up = dir;
    for (int level = 0; level < 6 && up.has_relative_path(); ++level, up = up.parent_path())
        if (std::filesystem::is_directory(up / "data" / "derived_lighting", ec)) return up / "data" / "derived_lighting";
    return {};
}

std::string lighting_file_name(std::string_view level, std::string_view stock_sha256, u32 fit_method, std::string_view law_key) {
    if (level.empty() || stock_sha256.size() < 32 || law_key.size() < 16) return {};
    std::string id(level);
    for (char& c : id) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-')) return {};
    }
    // 128 bits of each hash: unique enough, and short enough to stay under MAX_PATH in a deep profile.
    return id + "-" + std::string(stock_sha256.substr(0, 32)) + "-m" + std::to_string(fit_method) + "-" +
           std::string(law_key.substr(0, 16)) + ".lighting";
}

std::string lighting_cache_name(const std::string& level, const std::string& stock_sha256, const bakes::LightAssignment& law) {
    return lighting_file_name(level, stock_sha256, bakes::kLightFitMethodVersion, bakes::law_fit_key(law));
}

namespace {
std::optional<DerivedLighting> read_derivation(const std::filesystem::path& dir, const std::string& level, const std::string& stock_sha256,
                                               const bakes::LightAssignment& law) {
    const std::string name = lighting_cache_name(level, stock_sha256, law);
    if (dir.empty() || name.empty()) return std::nullopt;
    std::ifstream file(dir / name, std::ios::binary);
    if (!file) return std::nullopt;
    const std::string text{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    Result<DerivedLighting> d = parse_lighting_sidecar(text);
    if (!d.ok() || d.value().level != level || !lighting_is_current(d.value(), stock_sha256, law)) return std::nullopt;
    return std::move(d.value());
}
}  // namespace

std::optional<DerivedLighting> shipped_lighting(const std::string& level, const std::string& stock_sha256, const bakes::LightAssignment& law) {
    return read_derivation(shipped_lighting_dir(), level, stock_sha256, law);
}

std::optional<DerivedLighting> cached_lighting(const std::string& level, const std::string& stock_sha256, const bakes::LightAssignment& law) {
    if (std::optional<DerivedLighting> d = shipped_lighting(level, stock_sha256, law)) return d;
    return read_derivation(lighting_cache_dir(), level, stock_sha256, law);
}

Status write_derived_lighting_file(const std::filesystem::path& dir, const DerivedLighting& d) {
    const auto failed = [&](const std::string& what) {
        return Status(std::vector<Diagnostic>{{Severity::Blocking, "BAKE.LIGHTING.WRITE", what, path_utf8(dir), {}}});
    };
    const std::string name = lighting_file_name(d.level, d.stock_sha256, bakes::kLightFitMethodVersion, d.law_sha256);
    if (name.empty())
        return failed("The solved lighting for level \"" + d.level + "\" has no file name: its level id must be letters, digits, '_' or '-', with a stock digest and law key.");
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    const std::filesystem::path path = dir / name;
    std::filesystem::path temp = path;
    temp += ".tmp";
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        out << lighting_sidecar_text(d) << '\n';
        if (!out.flush()) {
            out.close();
            std::filesystem::remove(temp, ec);
            return failed("The solved lighting could not be written to " + path_utf8(temp) + ".");
        }
    }
    std::filesystem::rename(temp, path, ec);
    if (ec) {
        const std::string why = ec.message();
        std::filesystem::remove(temp, ec);
        return failed("The solved lighting could not be renamed into " + path_utf8(path) + " (" + why + ").");
    }
    return {};
}

bool store_cached_lighting(const DerivedLighting& d) { return write_derived_lighting_file(lighting_cache_dir(), d).ok(); }

LawLoad global_light_law_load() {
    LawLoad load;
    const std::filesystem::path table = calibration_table_path();
    if (table.empty()) {
        load.origin = LawLoad::Origin::Missing;
        load.why = "no data\\bake_calibration.tsv beside the editor";
        return load;
    }
    std::ifstream probe(table, std::ios::binary);
    Result<bakes::LightAssignment> law = global_light_law();
    if (!probe || !law.ok()) {
        load.origin = LawLoad::Origin::Unreadable;
        load.why = !probe ? path_utf8(table) + " does not open" : law.diagnostics().front().message;
        return load;
    }
    load.law = std::move(law.value());
    if (load.law.source.rfind("*|", 0) != 0 || load.law.source == "*|none") {
        load.origin = LawLoad::Origin::NoStarRow;
        load.why = path_utf8(table) + " has no '*' row";
    }
    return load;
}

}  // namespace echo::ui
