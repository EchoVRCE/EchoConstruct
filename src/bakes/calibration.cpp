// LightAssignment's TSV cell and the calibration lookup (BAKE design 4.3.6).
#include <echo/bakes/bake.hpp>
#include <echo/bakes/light_fit.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "sha256.hpp"

namespace echo::bakes {
namespace {

constexpr std::array<std::string_view, 5> kRoutes{"InGi", "RuntimeDirOcc", "RuntimePunOcc", "RuntimeOnly", "Ignored"};
constexpr std::array<std::string_view, 3> kAmbient{"None", "ConstantSky", "ShortRangeSky"};
constexpr std::array<std::string_view, 3> kOccluders{"AllGeometry", "ExcludeShell", "None"};
constexpr std::array<std::string_view, 2> kPunOcc{"StrongestPunctual", "UnionOfRouted"};
constexpr std::array<std::string_view, 2> kSkyLaw{"Uniform", "Exposure"};
constexpr std::array<std::string_view, 5> kStatus{"Provisional", "Calibrated", "Inherited", "Uncalibrated", "Approximate"};

constexpr std::array<std::string_view, 22> kKeys{"directional", "secondary_directional", "spot", "point",
                                                 "punocc_punctual", "overrides", "emissive", "emissive_scale",
                                                 "bounces", "ambient", "ambient_radiance", "sun_angular_radius_deg",
                                                 "dirocc_occluders", "punocc", "status", "source", "version",
                                                 "fit_error_ev", "ground_ratio", "outside_sky_range", "sky_law",
                                                 "emissive_scales"};
// Written only when they differ from the default (fit_error_ev 0; ground_ratio 1, a uniform sky; outside_sky_range
// 0, unlimited; sky_law Uniform), so every row
// without them serialises as before.
bool optional_key(std::string_view key) {
    return key == "fit_error_ev" || key == "ground_ratio" || key == "outside_sky_range" || key == "sky_law" ||
           key == "emissive_scales";
}
constexpr std::string_view kFormatVersion = "1";

// The cell sits in a TSV row and splits on ';' and '='.
std::string escaped(std::string_view s) {
    std::string out;
    for (const char c : s) {
        if (c == '%' || c == ';' || c == '=' || c == '\t' || c == '\n' || c == '\r') {
            char buf[4];
            std::snprintf(buf, sizeof buf, "%%%02X", static_cast<unsigned>(static_cast<u8>(c)));
            out += buf;
        } else {
            out.push_back(c);
        }
    }
    return out;
}

std::optional<std::string> unescaped(std::string_view s) {
    std::string out;
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '%') {
            out.push_back(s[i]);
            continue;
        }
        unsigned value = 0;
        if (i + 2 >= s.size()) return std::nullopt;
        const auto [end, ec] = std::from_chars(s.data() + i + 1, s.data() + i + 3, value, 16);
        if (ec != std::errc{} || end != s.data() + i + 3) return std::nullopt;
        out.push_back(static_cast<char>(value));
        i += 2;
    }
    return out;
}

std::string f32_text(f32 v) {
    char buf[32];
    std::snprintf(buf, sizeof buf, "%.9g", static_cast<double>(v));
    return buf;
}

template <std::size_t N>
std::string_view name_of(const std::array<std::string_view, N>& names, u8 value) {
    return value < N ? names[value] : std::string_view{"?"};
}

std::string rule_text(const LightRule& r) {
    return std::string(name_of(kRoutes, static_cast<u8>(r.route))) + (r.bounce_in_gi ? ",bounce" : ",nobounce");
}

template <std::size_t N>
std::optional<u8> index_of(const std::array<std::string_view, N>& names, std::string_view text) {
    for (std::size_t i = 0; i < N; ++i) {
        if (names[i] == text) return static_cast<u8>(i);
    }
    return std::nullopt;
}

std::optional<f32> parse_f32(std::string_view text) {
    if (text.empty()) return std::nullopt;
    const std::string s(text);
    char* end = nullptr;
    const f32 v = std::strtof(s.c_str(), &end);
    if (end != s.c_str() + s.size()) return std::nullopt;
    return v;
}

std::optional<u32> parse_u32(std::string_view text) {
    u32 v = 0;
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), v);
    if (ec != std::errc{} || end != text.data() + text.size()) return std::nullopt;
    return v;
}

std::vector<std::string_view> split(std::string_view s, char by) {
    std::vector<std::string_view> parts;
    std::size_t start = 0;
    for (std::size_t i = 0; i <= s.size(); ++i) {
        if (i == s.size() || s[i] == by) {
            parts.push_back(s.substr(start, i - start));
            start = i + 1;
        }
    }
    return parts;
}

std::optional<LightRule> parse_rule(std::string_view text) {
    const std::vector<std::string_view> parts = split(text, ',');
    if (parts.size() != 2) return std::nullopt;
    const std::optional<u8> route = index_of(kRoutes, parts[0]);
    if (!route || (parts[1] != "bounce" && parts[1] != "nobounce")) return std::nullopt;
    return LightRule{static_cast<LightRoute>(*route), parts[1] == "bounce"};
}

Diagnostic bad_cell(std::string message) {
    return {Severity::Blocking, "BAKE.CALIBRATION", std::move(message), "data/bake_calibration.tsv", {}};
}

std::string_view trimmed_line(std::string_view line) {
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.remove_suffix(1);
    return line;
}

}  // namespace

std::string serialise(const LightAssignment& a) {
    std::string out;
    const auto put = [&out](std::string_view key, const std::string& value) {
        out += key;
        out += '=';
        out += value;
        out += ';';
    };
    put("version", std::string(kFormatVersion));
    put("directional", rule_text(a.directional));
    put("secondary_directional", rule_text(a.secondary_directional));
    put("spot", rule_text(a.spot));
    put("point", rule_text(a.point));
    put("punocc_punctual", rule_text(a.punocc_punctual));
    std::string overrides;
    for (const auto& [row, rule] : a.overrides) {
        if (!overrides.empty()) overrides += '|';
        overrides += std::to_string(row) + ':' + rule_text(rule);
    }
    put("overrides", overrides);
    put("emissive", rule_text(a.emissive));
    put("emissive_scale", f32_text(a.emissive_scale));
    put("bounces", std::to_string(a.bounces));
    put("ambient", std::string(name_of(kAmbient, static_cast<u8>(a.ambient))));
    put("ambient_radiance",
        f32_text(a.ambient_radiance.r) + ',' + f32_text(a.ambient_radiance.g) + ',' + f32_text(a.ambient_radiance.b));
    put("sun_angular_radius_deg", f32_text(a.sun_angular_radius_deg));
    put("dirocc_occluders", std::string(name_of(kOccluders, static_cast<u8>(a.dirocc_occluders))));
    put("punocc", std::string(name_of(kPunOcc, static_cast<u8>(a.punocc))));
    put("status", std::string(name_of(kStatus, static_cast<u8>(a.status))));
    if (a.fit_error_ev > 0) put("fit_error_ev", f32_text(a.fit_error_ev));
    if (a.ground_ratio.r != 1.f || a.ground_ratio.g != 1.f || a.ground_ratio.b != 1.f)
        put("ground_ratio", f32_text(a.ground_ratio.r) + ',' + f32_text(a.ground_ratio.g) + ',' + f32_text(a.ground_ratio.b));
    if (a.outside_sky_range != 0.f) put("outside_sky_range", f32_text(a.outside_sky_range));
    if (a.sky_law != SkyLaw::Uniform) put("sky_law", std::string(name_of(kSkyLaw, static_cast<u8>(a.sky_law))));
    if (!a.emissive_scales.empty()) {
        std::string scales;
        for (const auto& [key, rgb] : a.emissive_scales) {
            char text[24];
            std::snprintf(text, sizeof text, "%016llx", static_cast<unsigned long long>(key));
            if (!scales.empty()) scales += '|';
            scales += std::string(text) + ':' + f32_text(rgb.r) + ',' + f32_text(rgb.g) + ',' + f32_text(rgb.b);
        }
        put("emissive_scales", scales);
    }
    put("source", escaped(a.source));
    out.pop_back();
    return out;
}

Result<LightAssignment> parse_assignment(std::string_view cell) {
    std::array<std::optional<std::string>, kKeys.size()> values;
    for (const std::string_view pair : split(cell, ';')) {
        const std::size_t eq = pair.find('=');
        if (eq == std::string_view::npos) return Result<LightAssignment>({bad_cell("\"" + std::string(pair) + "\" is not key=value.")});
        const std::string_view key = pair.substr(0, eq);
        const auto slot = std::find(kKeys.begin(), kKeys.end(), key);
        if (slot == kKeys.end()) return Result<LightAssignment>({bad_cell("unknown key \"" + std::string(key) + "\".")});
        auto& value = values[static_cast<std::size_t>(slot - kKeys.begin())];
        if (value) return Result<LightAssignment>({bad_cell("key \"" + std::string(key) + "\" appears twice.")});
        value = std::string(pair.substr(eq + 1));
    }
    for (std::size_t i = 0; i < kKeys.size(); ++i) {
        if (!values[i] && !optional_key(kKeys[i])) return Result<LightAssignment>({bad_cell("key \"" + std::string(kKeys[i]) + "\" is missing.")});
    }
    const auto value = [&](std::string_view key) -> const std::string& {
        return *values[static_cast<std::size_t>(std::find(kKeys.begin(), kKeys.end(), key) - kKeys.begin())];
    };
    const auto bad = [&](std::string_view key) {
        return Result<LightAssignment>({bad_cell("\"" + std::string(key) + "=" + value(key) + "\" does not parse.")});
    };
    if (value("version") != kFormatVersion) return bad("version");

    LightAssignment a;
    const std::pair<std::string_view, LightRule*> rules[] = {
        {"directional", &a.directional}, {"secondary_directional", &a.secondary_directional}, {"spot", &a.spot},
        {"point", &a.point}, {"punocc_punctual", &a.punocc_punctual}, {"emissive", &a.emissive}};
    for (const auto& [key, rule] : rules) {
        const std::optional<LightRule> parsed = parse_rule(value(key));
        if (!parsed) return bad(key);
        *rule = *parsed;
    }
    if (!value("overrides").empty()) {
        for (const std::string_view entry : split(value("overrides"), '|')) {
            const std::size_t colon = entry.find(':');
            const std::optional<u32> row = colon == std::string_view::npos ? std::nullopt : parse_u32(entry.substr(0, colon));
            const std::optional<LightRule> rule = row ? parse_rule(entry.substr(colon + 1)) : std::nullopt;
            if (!rule) return bad("overrides");
            a.overrides.emplace_back(*row, *rule);
        }
    }
    const std::optional<f32> emissive_scale = parse_f32(value("emissive_scale"));
    const std::optional<u32> bounces = parse_u32(value("bounces"));
    const std::optional<u8> ambient = index_of(kAmbient, value("ambient"));
    const std::vector<std::string_view> radiance = split(value("ambient_radiance"), ',');
    const std::optional<f32> sun = parse_f32(value("sun_angular_radius_deg"));
    const std::optional<u8> occluders = index_of(kOccluders, value("dirocc_occluders"));
    const std::optional<u8> punocc = index_of(kPunOcc, value("punocc"));
    const std::optional<u8> status = index_of(kStatus, value("status"));
    const std::optional<std::string> source = unescaped(value("source"));
    if (!emissive_scale) return bad("emissive_scale");
    if (!bounces) return bad("bounces");
    if (!ambient) return bad("ambient");
    if (radiance.size() != 3) return bad("ambient_radiance");
    const std::optional<f32> r = parse_f32(radiance[0]), g = parse_f32(radiance[1]), b = parse_f32(radiance[2]);
    if (!r || !g || !b) return bad("ambient_radiance");
    if (!sun) return bad("sun_angular_radius_deg");
    if (!occluders) return bad("dirocc_occluders");
    if (!punocc) return bad("punocc");
    if (!status) return bad("status");
    if (!source) return bad("source");
    const std::optional<std::string>& fit_error_cell = values[kKeys.size() - 5];
    const std::optional<f32> fit_error = fit_error_cell ? parse_f32(*fit_error_cell) : std::optional<f32>(0.f);
    if (!fit_error || !(*fit_error >= 0)) return bad("fit_error_ev");
    a.fit_error_ev = *fit_error;
    if (const std::optional<std::string>& ground_cell = values[kKeys.size() - 4]) {
        const std::vector<std::string_view> ground = split(*ground_cell, ',');
        const auto channel = [&](std::size_t i) { return ground.size() == 3 ? parse_f32(ground[i]) : std::nullopt; };
        const std::optional<f32> gr = channel(0), gg = channel(1), gb = channel(2);
        if (!gr || !gg || !gb) return bad("ground_ratio");
        a.ground_ratio = {*gr, *gg, *gb};
    }
    if (const std::optional<std::string>& range_cell = values[kKeys.size() - 3]) {
        const std::optional<f32> range = parse_f32(*range_cell);
        if (!range) return bad("outside_sky_range");
        a.outside_sky_range = *range;
    }
    if (const std::optional<std::string>& sky_cell = values[kKeys.size() - 2]) {
        const std::optional<u8> sky_law = index_of(kSkyLaw, *sky_cell);
        if (!sky_law) return bad("sky_law");
        a.sky_law = static_cast<SkyLaw>(*sky_law);
    }
    if (const std::optional<std::string>& scales_cell = values[kKeys.size() - 1]) {
        for (const std::string_view entry : split(*scales_cell, '|')) {
            const std::size_t colon = entry.find(':');
            const std::vector<std::string_view> rgb = colon == std::string_view::npos ? std::vector<std::string_view>{}
                                                                                       : split(entry.substr(colon + 1), ',');
            if (colon != 16 || rgb.size() != 3) return bad("emissive_scales");
            u64 key = 0;
            const auto [end, error] = std::from_chars(entry.data(), entry.data() + 16, key, 16);
            const std::optional<f32> sr = parse_f32(rgb[0]), sg = parse_f32(rgb[1]), sb = parse_f32(rgb[2]);
            if (error != std::errc{} || end != entry.data() + 16 || !sr || !sg || !sb || !(*sr >= 0 && *sg >= 0 && *sb >= 0))
                return bad("emissive_scales");
            if (!a.emissive_scales.empty() && a.emissive_scales.back().first >= key) return bad("emissive_scales");
            a.emissive_scales.emplace_back(key, Rgb{*sr, *sg, *sb});
        }
    }
    a.emissive_scale = *emissive_scale;
    a.bounces = *bounces;
    a.ambient = static_cast<AmbientModel>(*ambient);
    a.ambient_radiance = {*r, *g, *b};
    a.sun_angular_radius_deg = *sun;
    a.dirocc_occluders = static_cast<DirOccOccluders>(*occluders);
    a.punocc = static_cast<PunOccPolicy>(*punocc);
    a.status = static_cast<CalibrationStatus>(*status);
    a.source = *source;
    Status valid = validate(a);
    if (!valid.ok()) return Result<LightAssignment>(std::vector<Diagnostic>(valid.diagnostics().begin(), valid.diagnostics().end()));
    return a;
}

static f32 source_scale(const LightAssignment& law, u64 key, f32 unsaid) noexcept {
    const auto given = std::ranges::find(law.emissive_scales, key, &std::pair<u64, Rgb>::first);
    return given != law.emissive_scales.end() ? given->second.r : unsaid;
}

static void set_source_scale(LightAssignment& law, u64 key, f32 scale) {
    std::vector<std::pair<u64, Rgb>>& scales = law.emissive_scales;
    std::erase_if(scales, [&](const auto& s) { return s.first == key; });
    scales.insert(std::ranges::upper_bound(scales, key, {}, &std::pair<u64, Rgb>::first), {key, Rgb{scale, scale, scale}});
}

f32 light_strip_scale(const LightAssignment& law) noexcept { return source_scale(law, kLightStripsKey, 0.f); }

void set_light_strip_scale(LightAssignment& law, f32 scale) {
    if (scale > 0.f) return set_source_scale(law, kLightStripsKey, scale);
    std::erase_if(law.emissive_scales, [](const auto& s) { return s.first == kLightStripsKey; });
}

f32 light_sheet_scale(const LightAssignment& law) noexcept { return source_scale(law, kLightSheetsKey, 1.f); }

void set_light_sheet_scale(LightAssignment& law, f32 scale) { set_source_scale(law, kLightSheetsKey, scale); }

f32 live_lamp_scale(const LightAssignment& law) noexcept { return source_scale(law, kLiveLampsKey, 1.f); }

void set_live_lamp_scale(LightAssignment& law, f32 scale) { set_source_scale(law, kLiveLampsKey, scale); }

Reflectance law_reflectance(const LightAssignment& law) noexcept {
    const auto given = std::ranges::find(law.emissive_scales, kReflectanceKey, &std::pair<u64, Rgb>::first);
    return given != law.emissive_scales.end() ? Reflectance{given->second.r, given->second.g} : Reflectance{};
}

void set_law_reflectance(LightAssignment& law, Reflectance r) {
    std::vector<std::pair<u64, Rgb>>& scales = law.emissive_scales;
    std::erase_if(scales, [](const auto& s) { return s.first == kReflectanceKey; });
    if (r == Reflectance{}) return;
    scales.insert(std::ranges::upper_bound(scales, kReflectanceKey, {}, &std::pair<u64, Rgb>::first), {kReflectanceKey, Rgb{r.grey, r.picture, 0.f}});
}

void set_glow_scale(LightAssignment& law, u64 material_key, f32 scale) { set_source_scale(law, material_key, scale); }

LightAssignment canonical_fit_law(const LightAssignment& law) {
    LightAssignment canonical = law;
    canonical.source = is_derived_row(law) ? "derived|" : is_template_row(law) ? "template|" : "";
    canonical.status = CalibrationStatus::Uncalibrated;
    canonical.fit_error_ev = 0;
    return canonical;
}

std::string law_fit_key(const LightAssignment& law) {
    const std::string text = std::string(kFitKeyScheme) + "\n" + serialise(canonical_fit_law(law)) + "\nfit_method=" +
                             std::to_string(kLightFitMethodVersion) + "\nbaker=" + std::to_string(kBakerVersion);
    return hex_of(sha256_of(std::span<const u8>(reinterpret_cast<const u8*>(text.data()), text.size())));
}

// Rows: level, status, serialised LightAssignment. The one row is "*", the global law every level bakes
// on until its import derives its own row (the shell's lighting derivation); a per-level row refuses, so
// there is no second path. No "*" row: the built-in BK6a routing, Uncalibrated.
Result<LightAssignment> calibration_for(std::string_view level, std::string_view calibration_tsv) {
    struct Row {
        std::string_view level;
        std::string_view line;
        LightAssignment assignment;
    };
    std::vector<Row> rows;
    u32 line_number = 0;
    for (const std::string_view raw : split(calibration_tsv, '\n')) {
        ++line_number;
        const std::string_view line = trimmed_line(raw);
        if (line.empty() || line.front() == '#') continue;
        const std::vector<std::string_view> cells = split(line, '\t');
        if (cells[0] == "level") continue;
        const std::string where = "row " + std::to_string(line_number);
        if (cells.size() < 3) return Result<LightAssignment>({bad_cell(where + " has fewer than 3 columns.")});
        const std::optional<u8> status = index_of(kStatus, cells[1]);
        if (!status) return Result<LightAssignment>({bad_cell(where + " has status \"" + std::string(cells[1]) + "\".")});
        if (cells[0] != "*")
            return Result<LightAssignment>({bad_cell(where + " is a row for level \"" + std::string(cells[0]) +
                                                     "\"; the table holds only the global \"*\" row (each level's row is derived at import).")});
        Result<LightAssignment> parsed = parse_assignment(cells[2]);
        if (!parsed.ok()) {
            std::vector<Diagnostic> ds(parsed.diagnostics().begin(), parsed.diagnostics().end());
            for (Diagnostic& d : ds) d.message = where + ": " + d.message;
            return Result<LightAssignment>(std::move(ds));
        }
        LightAssignment a = std::move(parsed.value());
        a.status = static_cast<CalibrationStatus>(*status);
        rows.push_back({cells[0], line, std::move(a)});
    }
    const auto chosen = [&](const Row& row, CalibrationStatus status) {
        LightAssignment a = row.assignment;
        a.status = status;
        const std::span<const u8> bytes(reinterpret_cast<const u8*>(row.line.data()), row.line.size());
        a.source = std::string(row.level) + "|" + hex_of(sha256_of(bytes));
        return Result<LightAssignment>(std::move(a));
    };
    if (rows.size() > 1) return Result<LightAssignment>({bad_cell("the table has " + std::to_string(rows.size()) + " \"*\" rows.")});
    if (!rows.empty()) return chosen(rows.front(), rows.front().assignment.status);
    LightAssignment fallback;
    fallback.status = CalibrationStatus::Uncalibrated;
    fallback.source = std::string(level) + "|none";
    return fallback;
}

}  // namespace echo::bakes
