#include <echo/quest/steps_graphics.hpp>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <map>
#include <numeric>
#include <set>

#include <echo/codecs/irradiance_volumes.hpp>
#include <echo/codecs/scene_emit.hpp>
#include <echo/codecs/scene_resource.hpp>
#include <echo/codecs/volumetric_lights.hpp>
#include <echo/distribution/stock_index.hpp>
#include <echo/document-model/document.hpp>
#include <echo/document-model/scene_lights.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/foundation/work_counters.hpp>
#include <echo/platform/platform.hpp>
#include <echo/quest/row_source.hpp>
#include "row_source_extract.hpp"

namespace echo::quest {
namespace fs = std::filesystem;
namespace {

using enum GraphicsFeature;
using enum FeatureSource;

constexpr GraphicsFeatureInfo kFeatures[] = {
    {LightShafts, "volumetric light shafts", Family::F9, "CGSceneResource", SceneTable, false},
    {RuntimeLights, "runtime lights", Family::F9, "CGSceneResource", SceneTable, false},
    {BakedLights, "lightmap-baked lights", Family::F9, "CGSceneResource", SceneTable, false},
    {IrradianceVolumes, "irradiance volumes", Family::F9, "CGSceneResource", SceneTable, false},
    {Fog, "fog parameters", Family::F9, "CGFSEffectsResource", LevelFile, false},
    {FogVolumes, "fog volumes", Family::F9, "CGFSEffectsVolumeResource", LoadList, false},
    {Lens, "lens effects", Family::F9, "CLensResource", LoadList, false},
    {LensConfig, "lens settings", Family::F9, "CLensConfigResource", LoadList, false},
    {ParticleComponents, "particle emitters", Family::F10, "CParticleEffectCR", ComponentTable, true},
    {ParticleEffects, "particle effects", Family::F10, "CGParticleEffectResource", LoadList, true},
    {ParticleGraphs, "particle graphs", Family::F10, "CGParticleGraphResource", LoadList, true},
    {Decals, "decals", Family::F10, "CDecalCR", ComponentTable, true},
    {TextureOverrides, "texture overrides", Family::F7, "CTextureOverrideCR", ComponentTable, true},
};
static_assert(std::size(kFeatures) == kGraphicsFeatureCount);

constexpr std::size_t kCrHeader = 56;   // CR table: record bytes at +8, row count at +40, rows from +56
constexpr double      kTolerance = 1e-3;

struct StepCodes { std::string_view same, converted, dropped; };
StepCodes codes_of(const GraphicsFeatureInfo& info) {
    switch (info.family) {
        case Family::F10: return {"QS.F10.RETYPE", "QS.PARTICLE.REDUCED", "QS.PARTICLE.DROPPED"};
        case Family::F7: return {"QS.TEX.OVERRIDE_KEPT", "QS.TEX.OVERRIDE_REDUCED", "QS.TEX.OVERRIDE_DROPPED"};
        default: break;
    }
    // The runtime-light cap is the one reduction "Keep all lights" undoes, so its fix row keys on a code of its own.
    if (info.feature == RuntimeLights && !perf::mutant("quest-lights-generic-code")) return {"QS.F9.KEPT", "QS.FX.LIGHTS_REDUCED", "QS.FX.DROPPED"};
    return {"QS.F9.KEPT", "QS.FX.REDUCED", "QS.FX.DROPPED"};
}

std::vector<Diagnostic> blocking(std::string code, std::string message, std::string subject) {
    return {Diagnostic{Severity::Blocking, std::move(code), std::move(message), std::move(subject), std::nullopt}};
}

std::string hex16(u64 v) {
    char buf[24];
    std::snprintf(buf, sizeof buf, "0x%016llX", static_cast<unsigned long long>(v));
    return buf;
}

std::string percent(double ratio) {
    char buf[16];
    std::snprintf(buf, sizeof buf, "%.0f%%", ratio * 100.0);
    return buf;
}

u64 fnv(std::span<const u8> bytes, u64 h = 0xCBF29CE484222325ull) {
    for (u8 b : bytes) h = (h ^ b) * 0x100000001B3ull;
    return h;
}
template <class T>
u64 fnv_rows(const std::vector<T>& rows) {
    return fnv({reinterpret_cast<const u8*>(rows.data()), rows.size() * sizeof(T)});
}

std::optional<std::vector<u8>> read_file(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    if (!in) return std::nullopt;
    return std::vector<u8>(std::istreambuf_iterator<char>(in), {});
}

// As every extract reader takes it: the extract holds manifest folders (16 hex digits each), or is one manifest
// folder itself (the runner's ECHO_CORPUS is the main manifest folder). Main manifest first.
std::vector<fs::path> manifest_folders(const fs::path& extract) {
    std::vector<fs::path> folders;
    std::error_code       ec;
    for (const fs::directory_entry& d : fs::directory_iterator(extract, ec)) {
        const std::string name = path_utf8(d.path().filename());
        const auto        hex = [](char c) { return std::isxdigit(static_cast<unsigned char>(c)) != 0; };
        if (name.size() == 16 && std::all_of(name.begin(), name.end(), hex) && d.is_directory(ec)) folders.push_back(d.path());
    }
    if (folders.empty()) folders.push_back(extract);
    detail::sort_manifests_main_first(folders);
    return folders;
}

// A level's file sits in exactly one manifest folder.
std::optional<fs::path> find_level_file(const fs::path& extract, const std::string& folder, std::string_view level) {
    std::error_code ec;
    for (const fs::path& manifest : manifest_folders(extract)) {
        fs::path candidate = manifest / folder / (std::string(level) + ".bin");
        if (fs::is_regular_file(candidate, ec)) return candidate;
    }
    return std::nullopt;
}

u64 read_u64(std::span<const u8> b, std::size_t at) {
    u64 v;
    std::memcpy(&v, b.data() + at, 8);
    return v;
}
void write_u64(std::vector<u8>& b, std::size_t at, u64 v) { std::memcpy(b.data() + at, &v, 8); }

struct CrShape { u64 count{}, stride{}, tail{}; };
std::optional<CrShape> cr_shape(std::span<const u8> b) {
    if (b.size() < kCrHeader) return std::nullopt;
    const u64 record_bytes = read_u64(b, 8), count = read_u64(b, 40);
    if (record_bytes > b.size() - kCrHeader) return std::nullopt;
    if (count == 0) return CrShape{0, 0, b.size() - kCrHeader - record_bytes};
    if (record_bytes == 0 || record_bytes % count) return std::nullopt;
    return CrShape{count, record_bytes / count, b.size() - kCrHeader - record_bytes};
}

bool is_of(const codecs::SceneLight& l, GraphicsFeature f) { return ((l.usage & 1u) != 0) == (f == RuntimeLights); }

// Shadow spots are ranked in row order (SceneLight::shadow_vis_index); a removed row shifts the ranks after it.
void rerank_shadows(std::vector<codecs::SceneLight>& lights) {
    i32 rank = 0;
    for (codecs::SceneLight& l : lights)
        if (l.shadow_vis_index >= 0) l.shadow_vis_index = rank++;
}

u64 scene_feature_count(const codecs::SceneResource& s, GraphicsFeature f) {
    if (f == LightShafts) return s.volumes_56.size();
    if (f == RuntimeLights || f == BakedLights)
        return static_cast<u64>(std::ranges::count_if(s.lights, [&](const codecs::SceneLight& l) { return is_of(l, f); }));
    if (s.irradiance_volumes.empty()) return 0;
    Result<codecs::IrradianceVolumesData> iv = codecs::decode_irradiance_volumes(s.irradiance_volumes);
    return iv.has_value() ? iv.value().volumes.size() : 0;
}

FeatureMeasure measure_scene(const codecs::SceneResource& s, GraphicsFeature f) {
    FeatureMeasure m;
    m.count = scene_feature_count(s, f);
    if (f == LightShafts) {
        for (const codecs::VolumetricLight& v : codecs::volumetric_lights_of(s.volumes_56)) m.intensity += v.intensity;
        m.digest = fnv_rows(s.volumes_56);
    } else if (f == RuntimeLights || f == BakedLights) {
        std::vector<codecs::SceneLight> rows;
        for (const codecs::SceneLight& l : s.lights)
            if (is_of(l, f)) rows.push_back(l);
        for (const codecs::SceneLight& l : rows) m.intensity += l.intensity;
        m.digest = fnv_rows(rows);
    } else {
        m.digest = fnv(s.irradiance_volumes);
    }
    return m;
}

// Indices of the `keep` rows with the highest intensity, back in row order. Rows marked in `first` (when given) rank
// ahead of every other row.
// The lowest tier first, each tier brightest first.
std::vector<std::size_t> brightest(const std::vector<double>& intensity, std::size_t keep, const std::vector<u8>& tier = {}) {
    std::vector<std::size_t> order(intensity.size());
    std::iota(order.begin(), order.end(), std::size_t{0});
    const auto tier_of = [&](std::size_t i) { return tier.empty() ? u8{0} : tier[i]; };
    std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
        if (tier_of(a) != tier_of(b)) return tier_of(a) < tier_of(b);
        return intensity[a] > intensity[b];
    });
    order.resize(keep);
    std::sort(order.begin(), order.end());
    return order;
}

std::size_t kept_rows(u64 n, double keep_ratio) {
    if (n == 0) return 0;
    const auto k = static_cast<std::size_t>(std::ceil(static_cast<double>(n) * keep_ratio - 1e-9));
    return std::clamp<std::size_t>(k, 1, static_cast<std::size_t>(n));
}

class GraphicsRule final : public StepRule {
public:
    GraphicsRule(const FeatureCensus& census, std::string subject, std::span<const SceneLightOrigin> scene_lights = {}, u64 scene_name = 0)
        : census_(census), info_(graphics_feature_info(census.feature)), codes_(codes_of(info_)),
          type_(graphics_type_hash(info_, platform::Platform::Win10)),
          sidecar_type_(static_cast<u64>(rad_hash(std::string(info_.type) + std::string(platform::platform_suffix(platform::Platform::Win10)) + "gpu"))),
          subject_(std::move(subject)), scene_lights_(scene_lights), scene_name_(scene_name) {}

    Family family() const noexcept override { return info_.family; }

    bool same(const EmitRow& row, const EmitContext&) const override {
        return row.type != type_ || census_.step.step == Step::Same || rows_in(row) == 0;
    }

    Status apply_same(EmitGroup&, const EmitContext&) const override { return {}; }

    std::optional<Status> convert(EmitGroup& group, const EmitContext&, ConversionReport& report) const override {
        if (census_.step.step != Step::Converted) return std::nullopt;
        for (EmitRow& row : group) {
            if (row.type != type_ || rows_in(row) == 0) continue;
            if (Status s = reduce(row, report); !s.ok()) return s;
        }
        return Status{};
    }

    Status drop(EmitGroup& group, const EmitContext&, ConversionReport& report) const override {
        std::set<u64> gone;   // a dropped load-list resource takes its GPU sidecar along; Quest has no type for either
        if (info_.source == LoadList)
            for (const EmitRow& row : group)
                if (row.type == type_) gone.insert(row.name);
        std::vector<EmitRow> kept;
        for (EmitRow& row : group) {
            if (row.type == sidecar_type_ && gone.contains(row.name)) continue;
            const u64 n = rows_in(row);
            if (row.type != type_ || n == 0) {
                kept.push_back(std::move(row));
                continue;
            }
            for (u64 i = 0; i < n; ++i) {
                const std::string original = std::string(info_.name) + " #" + std::to_string(i + 1) + " of " + std::to_string(n);
                if (Status s = add(report, Step::Dropped, codes_.dropped, row, original, "", census_.step.reason); !s.ok()) return s;
            }
            if (info_.source == SceneTable) {   // the scene stays; only the feature's table is emptied
                Result<std::vector<u8>> bytes = clear_scene_feature(row.bytes);
                if (!bytes.has_value()) return Status(std::vector<Diagnostic>(bytes.diagnostics().begin(), bytes.diagnostics().end()));
                row.bytes = std::move(bytes.value());
                kept.push_back(std::move(row));
            }
        }
        group = std::move(kept);
        return {};
    }

    u64 rows_in(const EmitRow& row) const {
        if (row.type != type_) return 0;
        switch (info_.source) {
            case SceneTable: {
                Result<codecs::SceneResource> s = codecs::decode_scene_resource(row.bytes);
                return s.has_value() ? scene_feature_count(s.value(), info_.feature) : 0;
            }
            case ComponentTable: {
                const std::optional<CrShape> shape = cr_shape(row.bytes);
                return shape ? shape->count : 0;
            }
            case LevelFile:
            case LoadList: return 1;
        }
        return 0;
    }

    Status add(ConversionReport& report, Step step, std::string_view code, const EmitRow& row, std::string original,
               std::string replacement, std::string reason) const {
        const RuleCode* rc = find_rule_code(code);
        ConversionEntry e;
        e.step = step;
        e.unverified = step == Step::Same;
        e.rule = std::string(code);
        e.family = std::string(family_name(info_.family));
        e.subject = subject_;
        e.type = row.type;
        e.name = row.name;
        e.original = std::move(original);
        e.replacement = std::move(replacement);
        e.reason = std::move(reason);
        e.severity = rc ? rc->severity : Severity::Warning;
        return report.add(std::move(e));
    }

    const FeatureCensus&      census_;
    const GraphicsFeatureInfo& info_;
    StepCodes                 codes_;
    u64                       type_;
    u64                       sidecar_type_;
    std::string               subject_;
    std::span<const SceneLightOrigin> scene_lights_;
    u64                       scene_name_;

private:
    struct LightChoice {
        std::vector<std::size_t> kept, cut;   // the feature's rows, as indices of the scene before the reduction
    };
    std::string count_text(u64 n) const { return std::to_string(n) + " " + std::string(info_.name); }

    Status keep_all(ConversionReport& report, const EmitRow& row, u64 n, std::string_view why) const {
        return add(report, Step::Same, codes_.same, row, count_text(n), "",
                   census_.step.reason + "; " + std::string(why) + ", so all " + std::to_string(n) + " are kept");
    }

    Status reduce(EmitRow& row, ConversionReport& report) const {
        const FeatureStep& st = census_.step;
        const u64          n = rows_in(row);
        const std::size_t  k = kept_rows(n, st.keep_ratio);
        if (info_.source == SceneTable && info_.feature != IrradianceVolumes) {
            Result<codecs::SceneResource> decoded = codecs::decode_scene_resource(row.bytes);
            codecs::SceneResource&        s = decoded.value();
            // The level's own scene holds the Document's lights in order; carried stock scenes have no origins.
            const bool own_scene = scene_name_ != 0 && row.name == scene_name_;
            const bool lined_up = own_scene && scene_lights_.size() == s.lights.size();
            const std::span<const SceneLightOrigin> origins = lined_up ? scene_lights_ : std::span<const SceneLightOrigin>{};
            const std::size_t scene_rows = s.lights.size();
            LightChoice choice;
            if (info_.feature != LightShafts) choice = reduce_lights(s.lights, info_.feature, k, st.intensity_ratio, origins);
            else reduce_shafts(s.volumes_56, k, st.intensity_ratio);
            Result<std::vector<u8>> bytes = codecs::encode_scene_resource(s);
            if (!bytes.has_value()) return Status(std::vector<Diagnostic>(bytes.diagnostics().begin(), bytes.diagnostics().end()));
            row.bytes = std::move(bytes.value());
            std::string replacement = count_text(k);
            if (st.intensity_ratio < 1.0) replacement += " at " + percent(st.intensity_ratio) + " intensity";
            if (k == n && st.intensity_ratio >= 1.0) return {};
            std::string reason = st.reason;
            if (info_.feature != LightShafts) {
                if (own_scene && !lined_up)
                    reason += "; the map's " + std::to_string(scene_lights_.size()) + " lights do not line up with the scene's "
                              + std::to_string(scene_rows) + " rows, so none is ranked as the map's own";
                describe_lights(choice, origins, replacement, reason);
            }
            if (Status added = add(report, Step::Converted, codes_.converted, row, count_text(n), std::move(replacement), std::move(reason));
                !added.ok())
                return added;
            if (info_.feature != RuntimeLights || origins.empty()) return {};
            for (std::size_t r : choice.cut) {
                if (!origins[r].scripted) continue;
                const std::string light = origins[r].name.empty() ? "Scene light #" + std::to_string(r + 1) : origins[r].name;
                const std::string why = light + " won't blink on Quest: the Quest light limit (" + std::to_string(k) + ") cut it";
                if (Status added = add(report, Step::Converted, codes_.converted, row, light, "baked light", why); !added.ok()) return added;
            }
            return {};
        }
        if (k == n) return {};
        if (info_.source == ComponentTable) {
            const CrShape shape = *cr_shape(row.bytes);
            if (shape.tail != 0) return keep_all(report, row, n, "this table carries trailing data that is not decoded");
            row.bytes.resize(kCrHeader + k * shape.stride);
            write_u64(row.bytes, 8, k * shape.stride);
            write_u64(row.bytes, 40, k);
            return add(report, Step::Converted, codes_.converted, row, count_text(n), count_text(k) + " (the first rows)", st.reason);
        }
        return keep_all(report, row, n, "no row order says which to keep");
    }

    // Reduces only the feature's subset of rows; the other lights keep their place. Per `origins` (one per row, or
    // none), the map's own lights rank first, then the lights its scripts name, then stock; each group brightest first.
    static LightChoice reduce_lights(std::vector<codecs::SceneLight>& lights, GraphicsFeature f, std::size_t keep, double intensity_ratio,
                                     std::span<const SceneLightOrigin> origins) {
        const bool               own_first = !origins.empty() && !perf::mutant("quest-lights-ignore-own");
        const bool               scripted_next = !origins.empty() && !perf::mutant("quest-lights-ignore-scripts");
        std::vector<std::size_t> subset;
        std::vector<double>      intensity;
        std::vector<u8>          tier;
        for (std::size_t i = 0; i < lights.size(); ++i)
            if (is_of(lights[i], f)) {
                subset.push_back(i);
                intensity.push_back(lights[i].intensity);
                tier.push_back(own_first && origins[i].own ? 0 : scripted_next && origins[i].scripted ? 1 : 2);
            }
        std::vector<bool> keep_row(lights.size(), true);
        for (std::size_t i : subset) keep_row[i] = false;
        for (std::size_t j : brightest(intensity, keep, tier)) {
            keep_row[subset[j]] = true;
            lights[subset[j]].intensity = static_cast<f32>(lights[subset[j]].intensity * intensity_ratio);
        }
        LightChoice choice;
        for (std::size_t i : subset) (keep_row[i] ? choice.kept : choice.cut).push_back(i);
        std::vector<codecs::SceneLight> out;
        for (std::size_t i = 0; i < lights.size(); ++i)
            if (keep_row[i]) out.push_back(lights[i]);
        rerank_shadows(out);
        lights = std::move(out);
        return choice;
    }

    // Replacement: "<n> runtime lights, 1 of them the map's own (qsm_light)" when the origins are known. Reason: the
    // census reason, "; cut: <name>, <name>" and "; <n> cut lights have no name (scene rows #4, #9)".
    static void describe_lights(const LightChoice& choice, std::span<const SceneLightOrigin> origins, std::string& replacement,
                                std::string& reason) {
        const auto name_of = [&](std::size_t row) { return origins.empty() ? std::string() : origins[row].name; };
        const auto row_text = [](std::size_t row) { return "#" + std::to_string(row + 1); };
        if (!origins.empty()) {
            std::string own_names;
            std::size_t own_count = 0;
            for (std::size_t row : choice.kept) {
                if (!origins[row].own) continue;
                ++own_count;
                const std::string name = name_of(row);
                own_names += (own_names.empty() ? "" : ", ") + (name.empty() ? "scene row " + row_text(row) + " (no name)" : name);
            }
            replacement += ", " + std::to_string(own_count) + " of them the map's own";
            if (own_count != 0) replacement += " (" + own_names + ")";
        }
        std::string named, unnamed;
        std::size_t unnamed_count = 0;
        for (std::size_t row : choice.cut) {
            const std::string name = name_of(row);
            if (!name.empty()) {
                named += (named.empty() ? "" : ", ") + name;
            } else {
                ++unnamed_count;
                unnamed += (unnamed.empty() ? "" : ", ") + row_text(row);
            }
        }
        if (!named.empty()) reason += "; cut: " + named;
        if (unnamed_count != 0)
            reason += "; " + std::to_string(unnamed_count) + (unnamed_count == 1 ? " cut light has" : " cut lights have") + " no name (scene rows "
                      + unnamed + ")";
    }

    static void reduce_shafts(std::vector<codecs::SceneRecord<296>>& rows, std::size_t keep, double intensity_ratio) {
        std::vector<codecs::VolumetricLight> shafts = codecs::volumetric_lights_of(rows);
        std::vector<double>                  intensity;
        for (const codecs::VolumetricLight& v : shafts) intensity.push_back(v.intensity);
        std::vector<codecs::SceneRecord<296>> out;
        for (std::size_t i : brightest(intensity, keep)) {
            codecs::VolumetricLight v = shafts[i];
            v.intensity = static_cast<f32>(v.intensity * intensity_ratio);
            out.push_back(codecs::volumetric_row_of(v));
        }
        rows = std::move(out);
    }

    Result<std::vector<u8>> clear_scene_feature(std::span<const u8> bytes) const {
        if (info_.feature == IrradianceVolumes) {
            Result<std::vector<u8>> empty = codecs::encode_irradiance_volumes(codecs::IrradianceVolumesData{});
            if (!empty.has_value()) return empty;
            return codecs::splice_irradiance_volumes(bytes, empty.value());
        }
        Result<codecs::SceneResource> decoded = codecs::decode_scene_resource(bytes);
        if (!decoded.has_value()) return std::vector<Diagnostic>(decoded.diagnostics().begin(), decoded.diagnostics().end());
        std::vector<codecs::SceneLight>& lights = decoded.value().lights;
        if (info_.feature == LightShafts) {
            decoded.value().volumes_56.clear();
        } else {
            std::erase_if(lights, [&](const codecs::SceneLight& l) { return is_of(l, info_.feature); });
            rerank_shadows(lights);
        }
        return codecs::encode_scene_resource(decoded.value());
    }
};

}  // namespace

std::span<const GraphicsFeatureInfo> graphics_features() noexcept { return kFeatures; }

const GraphicsFeatureInfo& graphics_feature_info(GraphicsFeature f) noexcept { return kFeatures[static_cast<std::size_t>(f)]; }

u64 graphics_type_hash(const GraphicsFeatureInfo& info, platform::Platform p) {
    return static_cast<u64>(rad_hash(std::string(info.type) + std::string(platform::platform_suffix(p))));
}

FeatureStep derive_feature_step(const GraphicsFeatureInfo& info, std::span<const TwinEvidence> pairs) {
    std::vector<const TwinEvidence*> evidence, kept;
    for (const TwinEvidence& p : pairs) {
        if (p.pc.count == 0) continue;
        evidence.push_back(&p);
        if (p.lowspec.count > 0) kept.push_back(&p);
    }
    FeatureStep st;
    if (evidence.empty()) {
        st.unverified = true;
        st.reason = "no PC level with a lowspec twin has " + std::string(info.name) + ", so there is no Quest evidence";
        return st;
    }
    if (kept.empty()) {
        st.step = Step::Dropped;
        st.reason = "none of the " + std::to_string(evidence.size()) + " Quest lowspec levels whose PC level has "
                    + std::string(info.name) + " keeps any";
        return st;
    }
    double pc_rows = 0, low_rows = 0, pc_light = 0, low_light = 0;
    for (const TwinEvidence* p : kept) {
        pc_rows += static_cast<double>(p->pc.count);
        low_rows += static_cast<double>(p->lowspec.count);
        pc_light += p->pc.intensity;
        low_light += p->lowspec.intensity;
    }
    st.keep_ratio = std::min(1.0, low_rows / pc_rows);
    if (pc_light > 0 && low_light > 0) st.intensity_ratio = std::min(1.0, (low_light / low_rows) / (pc_light / pc_rows));
    const std::string kept_text = std::to_string(kept.size()) + " of " + std::to_string(evidence.size()) + " Quest lowspec levels";
    if (st.keep_ratio < 1.0 - kTolerance || st.intensity_ratio < 1.0 - kTolerance) {
        st.step = Step::Converted;
        char buf[160];
        std::snprintf(buf, sizeof buf, "%s keep %s, with %.0f of %.0f rows at %s mean intensity", kept_text.c_str(),
                      std::string(info.name).c_str(), low_rows, pc_rows, percent(st.intensity_ratio).c_str());
        st.reason = buf;
        return st;
    }
    st.keep_ratio = st.intensity_ratio = 1.0;
    st.unverified = info.engine_only;
    st.reason = kept_text + " keep " + std::string(info.name) + " unreduced";
    return st;
}

namespace {

// A level's file in one type folder ("CGSceneResourceWin10") with the name a refusal shows; nothing when absent.
using LevelBytes   = std::optional<std::pair<std::vector<u8>, std::string>>;
using LevelFileOf = std::function<LevelBytes(const std::string& folder)>;
using MeasureLevel = std::function<Result<std::array<FeatureMeasure, kGraphicsFeatureCount>>(const std::string& level)>;

Result<std::array<FeatureMeasure, kGraphicsFeatureCount>> measure_level_files(const LevelFileOf& level_file, platform::Platform p,
                                                                               std::string_view level) {
    const std::string suffix(platform::platform_suffix(p));
    std::array<FeatureMeasure, kGraphicsFeatureCount> out{};

    const LevelBytes list_file = level_file("carchiveresource" + suffix);
    const auto entries = list_file ? dist::load_list_entries(list_file->first) : std::nullopt;
    if (!entries) return blocking("QUEST.CORPUS.MISSING", "the level's load list is missing or does not parse", std::string(level));
    std::map<u64, std::vector<u64>> names_by_type;
    for (const auto& [type, name] : *entries) names_by_type[type].push_back(name);

    std::optional<codecs::SceneResource> scene;
    if (const LevelBytes file = level_file("CGSceneResource" + suffix)) {
        Result<codecs::SceneResource> decoded = codecs::decode_scene_resource(file->first);
        if (!decoded.has_value())
            return blocking("QUEST.GRAPHICS.SCENE_DECODE", "the level's scene resource does not decode", file->second);
        scene = std::move(decoded.value());
    }

    for (const GraphicsFeatureInfo& info : kFeatures) {
        FeatureMeasure& m = out[static_cast<std::size_t>(info.feature)];
        if (info.source == SceneTable) {
            if (scene) m = measure_scene(*scene, info.feature);
        } else if (info.source == LoadList) {
            const auto it = names_by_type.find(graphics_type_hash(info, p));
            if (it != names_by_type.end()) {
                std::vector<u64> names = it->second;
                std::sort(names.begin(), names.end());
                m.count = names.size();
                m.digest = fnv_rows(names);
            }
        } else if (const LevelBytes file = level_file(std::string(info.type) + suffix)) {
            const std::vector<u8>* bytes = &file->first;
            m.digest = fnv(*bytes);
            if (info.source == LevelFile) {
                m.count = 1;
            } else {
                const std::optional<CrShape> shape = cr_shape(*bytes);
                if (!shape) return blocking("QUEST.GRAPHICS.TABLE", "not a component table", file->second);
                m.count = shape->count;
            }
        }
    }
    return out;
}

// An unreadable file reads as empty bytes, which the load list, scene and table decoders then refuse, as before.
LevelFileOf extract_level_files(const fs::path& extract, std::string_view level) {
    return [extract, level = std::string(level)](const std::string& folder) -> LevelBytes {
        const std::optional<fs::path> file = find_level_file(extract, folder, level);
        if (!file) return std::nullopt;
        std::optional<std::vector<u8>> bytes = read_file(*file);
        return std::pair{bytes ? std::move(*bytes) : std::vector<u8>{}, path_utf8(*file)};
    };
}

LevelFileOf row_level_files(const RowSource& rows, std::string_view level) {
    return [&rows, level = std::string(level)](const std::string& folder) -> LevelBytes {
        const u64 type = static_cast<u64>(rad_hash(folder)), name = static_cast<u64>(rad_hash(level));
        if (!rows.has(type, name)) return std::nullopt;
        Result<std::vector<u8>> bytes = rows.read(type, name);
        return std::pair{bytes.ok() ? std::move(bytes.value()) : std::vector<u8>{}, folder + "/" + level};
    };
}

Result<GraphicsPolicy> census_twins(std::span<const std::string> twins, const MeasureLevel& pc_measure, const MeasureLevel& quest_measure);

}  // namespace

Result<std::array<FeatureMeasure, kGraphicsFeatureCount>> measure_level_graphics(const fs::path& extract, platform::Platform p,
                                                                                  std::string_view level) {
    return measure_level_files(extract_level_files(extract, level), p, level);
}

Result<std::array<FeatureMeasure, kGraphicsFeatureCount>> measure_level_graphics(const RowSource& rows, std::string_view level) {
    return measure_level_files(row_level_files(rows, level), rows.platform(), level);
}

GraphicsPolicy graphics_policy_from(std::vector<FeatureCensus> features) {
    GraphicsPolicy policy;
    policy.features.resize(kGraphicsFeatureCount);
    for (const GraphicsFeatureInfo& info : kFeatures) policy.features[static_cast<std::size_t>(info.feature)].feature = info.feature;
    for (FeatureCensus& f : features) {
        FeatureCensus& slot = policy.features[static_cast<std::size_t>(f.feature)];
        slot.pairs = std::move(f.pairs);
        std::sort(slot.pairs.begin(), slot.pairs.end(), [](const TwinEvidence& a, const TwinEvidence& b) { return a.level < b.level; });
    }
    for (FeatureCensus& f : policy.features) f.step = derive_feature_step(graphics_feature_info(f.feature), f.pairs);
    return policy;
}

Result<GraphicsPolicy> census_graphics(const fs::path& pc_extract, const fs::path& quest_extract) {
    constexpr std::string_view kLowspec = "_lowspec";
    std::vector<std::string> twins;
    std::error_code          ec;
    const std::string        quest_lists = "carchiveresource" + std::string(platform::platform_suffix(platform::Platform::Android));
    for (const fs::path& manifest : manifest_folders(quest_extract)) {
        for (const fs::directory_entry& file : fs::directory_iterator(manifest / quest_lists, ec)) {
            const std::string stem = path_utf8(file.path().stem());
            if (!stem.ends_with(kLowspec)) continue;
            const std::string base = stem.substr(0, stem.size() - kLowspec.size());
            const std::string pc_lists = "carchiveresource" + std::string(platform::platform_suffix(platform::Platform::Win10));
            if (find_level_file(pc_extract, pc_lists, base)) twins.push_back(base);
        }
    }
    std::sort(twins.begin(), twins.end());
    twins.erase(std::unique(twins.begin(), twins.end()), twins.end());
    if (twins.empty())
        return blocking("QUEST.CORPUS.MISSING", "no Quest *_lowspec load list has a PC level of the same base name", path_utf8(quest_extract));
    return census_twins(twins, [&](const std::string& level) { return measure_level_graphics(pc_extract, platform::Platform::Win10, level); },
                        [&](const std::string& level) { return measure_level_graphics(quest_extract, platform::Platform::Android, level); });
}

Result<GraphicsPolicy> census_graphics(const RowSource& pc, const RowSource& quest, const NameOf& level_names) {
    constexpr std::string_view kLowspec = "_lowspec";
    const u64 quest_lists = static_cast<u64>(rad_hash("carchiveresource" + std::string(platform::platform_suffix(platform::Platform::Android))));
    const u64 pc_lists = static_cast<u64>(rad_hash("carchiveresource" + std::string(platform::platform_suffix(platform::Platform::Win10))));
    std::vector<std::string> twins;
    for (u64 name : quest.names_of(quest_lists)) {
        const std::string stem = level_names(name);
        if (!stem.ends_with(kLowspec)) continue;
        const std::string base = stem.substr(0, stem.size() - kLowspec.size());
        if (pc.has(pc_lists, static_cast<u64>(rad_hash(base)))) twins.push_back(base);
    }
    std::sort(twins.begin(), twins.end());
    twins.erase(std::unique(twins.begin(), twins.end()), twins.end());
    if (twins.empty()) return blocking("QUEST.CORPUS.MISSING", "no Quest *_lowspec load list has a PC level of the same base name", "");
    return census_twins(twins, [&](const std::string& level) { return measure_level_graphics(pc, level); },
                        [&](const std::string& level) { return measure_level_graphics(quest, level); });
}

namespace {

Result<GraphicsPolicy> census_twins(std::span<const std::string> twins, const MeasureLevel& pc_measure, const MeasureLevel& quest_measure) {
    constexpr std::string_view kLowspec = "_lowspec";

    std::vector<FeatureCensus> features(kGraphicsFeatureCount);
    for (const GraphicsFeatureInfo& info : kFeatures) features[static_cast<std::size_t>(info.feature)].feature = info.feature;
    for (const std::string& level : twins) {
        auto pc = pc_measure(level);
        if (!pc.has_value()) return std::vector<Diagnostic>(pc.diagnostics().begin(), pc.diagnostics().end());
        auto low = quest_measure(level + std::string(kLowspec));
        if (!low.has_value()) return std::vector<Diagnostic>(low.diagnostics().begin(), low.diagnostics().end());
        for (std::size_t i = 0; i < kGraphicsFeatureCount; ++i) features[i].pairs.push_back({level, pc.value()[i], low.value()[i]});
    }
    return graphics_policy_from(std::move(features));
}

}  // namespace

std::string graphics_census_tsv(const GraphicsPolicy& policy) {
    static constexpr std::string_view kStep[] = {"a", "b", "c", "override"};
    std::string out = "feature\tfamily\tlevel\tpc_count\tlowspec_count\tpc_intensity\tlowspec_intensity\tequal\tstep\tkeep_ratio\tintensity_ratio\n";
    char        buf[512];
    for (const FeatureCensus& f : policy.features) {
        const GraphicsFeatureInfo& info = graphics_feature_info(f.feature);
        const std::string_view     step = kStep[static_cast<std::size_t>(f.step.step)];
        for (const TwinEvidence& p : f.pairs) {
            std::snprintf(buf, sizeof buf, "%s\t%s\t%s\t%llu\t%llu\t%.6g\t%.6g\t%s\t%s\t%.6f\t%.6f\n", std::string(info.name).c_str(),
                          std::string(family_name(info.family)).c_str(), p.level.c_str(), static_cast<unsigned long long>(p.pc.count),
                          static_cast<unsigned long long>(p.lowspec.count), p.pc.intensity, p.lowspec.intensity,
                          p.pc.count == p.lowspec.count && p.pc.digest == p.lowspec.digest ? "yes" : "no", std::string(step).c_str(),
                          f.step.keep_ratio, f.step.intensity_ratio);
            out += buf;
        }
    }
    return out;
}

std::unique_ptr<StepRule> make_graphics_rule(const FeatureCensus& census, std::string subject) {
    return std::make_unique<GraphicsRule>(census, std::move(subject));
}

std::vector<SceneLightOrigin> scene_light_origins(const model::Document& doc, const std::function<std::string(u64)>& name_of,
                                                  std::span<const u64> script_lights) {
    Result<codecs::SceneLightTable> table = codecs::lower_scene_lights(doc);
    if (!table.has_value()) return {};
    std::vector<SceneLightOrigin> out(doc.lights.size());
    for (const codecs::LoweredLight& lowered : table.value().lights) {
        const model::SceneLight& light = doc.lights[lowered.doc_index];
        SceneLightOrigin&        origin = out[lowered.doc_index];
        origin.name = !light.name.empty() ? light.name : name_of ? name_of(model::light_engine_id(light)) : std::string();
        // Added lights only: comparing a stock light with its import (row bytes, owner, pose) flagged 13 untouched
        // stock spots on the smoke map, which then crowded the added light out of the cap.
        origin.own = !lowered.stock_identity;
        origin.scripted = std::ranges::binary_search(script_lights, model::light_engine_id(light));
    }
    return out;
}

Status run_graphics_steps(EmitGroup& group, const EmitContext& ctx, ConversionReport& report, const GraphicsPolicy& policy,
                          std::string_view subject, const GraphicsStepOptions& options) {
    for (const FeatureCensus& measured : policy.features) {
        std::optional<FeatureCensus> kept_all;
        if (options.keep_all_runtime_lights && measured.feature == RuntimeLights && !perf::mutant("quest-lights-ignore-keep-all")) {
            kept_all = measured;   // a verified (a): the plan's QS.OVERRIDE.KEEP_ALL_LIGHTS entry reports the choice
            kept_all->step = FeatureStep{};
        }
        const FeatureCensus& census = kept_all ? *kept_all : measured;
        GraphicsRule rule(census, std::string(subject), options.scene_lights, options.scene_name);
        if (Status s = run_steps(rule, group, ctx, report); !s.ok()) return s;
        if (census.step.step != Step::Same || !census.step.unverified) continue;
        for (const EmitRow& row : group) {
            const u64 n = rule.rows_in(row);
            if (n == 0) continue;
            const std::string original = std::to_string(n) + " " + std::string(rule.info_.name);
            if (Status s = rule.add(report, Step::Same, rule.codes_.same, row, original, "", census.step.reason); !s.ok()) return s;
        }
    }
    return {};
}

}  // namespace echo::quest
