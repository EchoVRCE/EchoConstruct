#include <echo/bakes/bake.hpp>

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace echo::bakes {
namespace {

Diagnostic unbuilt(std::string_view what, std::string_view packet) {
    return {Severity::Blocking, "BAKE.UNBUILT",
            std::string(what) + " is not built yet (packet " + std::string(packet) + ").", std::string(what), {}};
}

template <class T>
Result<T> unbuilt_result(std::string_view what, std::string_view packet) {
    return Result<T>(std::vector<Diagnostic>{unbuilt(what, packet)});
}

// For signatures with no error channel: nothing calls these before their packet lands, so reaching
// one is a wiring bug that must not pass as a value.
[[noreturn]] void unbuilt_abort(const char* what, const char* packet) {
    std::fprintf(stderr, "BAKE.UNBUILT: %s is not built yet (packet %s)\n", what, packet);
    std::abort();
}

}  // namespace

FinalQualitySetting clamped(FinalQualitySetting q) noexcept {
    if (q.level > FinalLevel::Custom) q.level = FinalLevel::Normal;
    q.texel_samples = std::clamp(q.texel_samples, kCustomSamplesMin, kCustomSamplesMax);
    q.bounces = std::min(q.bounces, 4u);
    q.filter_strength = q.filter_strength >= 0.f ? std::min(q.filter_strength, kFilterStrengthMax) : 0.f;
    q.new_chart_scale = q.new_chart_scale >= kNewChartScaleMin ? std::min(q.new_chart_scale, kNewChartScaleMax) : kNewChartScaleMin;
    return q;
}

u32 custom_bounces(const FinalQualitySetting& q) noexcept {
    return q.level == FinalLevel::Custom ? clamped(q).bounces : 0;
}

// Prefilter samples stay at Normal's above Draft: a probe's prefilter is one submission per face and
// PROBESAFE caps it, while GI and volume samples are split into bounded tiles however many there are.
BakePreset preset_for(BakeQuality quality, const FinalQualitySetting& final_quality) noexcept {
    const FinalQualitySetting q = clamped(final_quality);
    const f32 chart_scale = q.level == FinalLevel::Custom ? q.new_chart_scale : 1.f;
    if (quality != BakeQuality::Final)
        return BakePreset{256, 256, 256, codecs::BcQuality::Fast, 1, 0, true, 1.f, chart_scale};
    BakePreset p{1024, 1024, 1024, codecs::BcQuality::Normal, 2, 2, true, 1.f, chart_scale};
    switch (q.level) {
        case FinalLevel::Draft:  p.texel_samples = p.volume_samples = p.prefilter_samples = 256; break;
        case FinalLevel::Normal: break;
        case FinalLevel::High:   p.texel_samples = 4096, p.volume_samples = 2048; break;
        case FinalLevel::Ultra:  p.texel_samples = 16384, p.volume_samples = 4096; break;
        case FinalLevel::Custom:
            p.texel_samples = q.texel_samples;
            p.volume_samples = std::clamp(q.texel_samples, 256u, 4096u);
            p.gi_filter_strength = q.filter_strength;
            if (q.filter_strength == 0.f) p.gi_smooth_radius = 0;   // radius 0 is how fit_set runs no filter
            break;
    }
    return p;
}

const char* final_level_name(FinalLevel level) noexcept {
    switch (level) {
        case FinalLevel::Draft:  return "draft";
        case FinalLevel::Normal: return "normal";
        case FinalLevel::High:   return "high";
        case FinalLevel::Ultra:  return "ultra";
        case FinalLevel::Custom: return "custom";
    }
    return "normal";
}

std::string format_final_quality(const FinalQualitySetting& setting) {
    const FinalQualitySetting q = clamped(setting);
    if (q == FinalQualitySetting{}) return {};
    const std::string volumes = q.volume_lights ? " volume_lights=1" : "";
    std::string out = final_level_name(q.level);
    const FinalQualitySetting defaults;
    if (q.texel_samples == defaults.texel_samples && q.bounces == defaults.bounces && q.filter_strength == defaults.filter_strength
        && q.new_chart_scale == defaults.new_chart_scale)
        return out + volumes;
    const auto number = [](f32 v) {
        char buf[32];
        const auto end = std::to_chars(buf, buf + sizeof buf, v).ptr;
        return std::string(buf, end);
    };
    return out + " spp=" + std::to_string(q.texel_samples) + " bounces=" + std::to_string(q.bounces) + " filter="
           + number(q.filter_strength) + " new_charts=" + number(q.new_chart_scale) + volumes;
}

Result<FinalQualitySetting> parse_final_quality(std::string_view text) {
    const auto refuse = [&text](const std::string& why) {
        return Result<FinalQualitySetting>(std::vector<Diagnostic>{{Severity::Warning, "BAKE.QUALITY.READ",
            "The project's bake quality \"" + std::string(text) + "\" does not read (" + why + "); Normal is used.", {}, {}}});
    };
    FinalQualitySetting q;
    bool named = false;
    std::size_t at = 0;
    while (at < text.size()) {
        const std::size_t end = std::min(text.find(' ', at), text.size());
        const std::string_view token = text.substr(at, end - at);
        at = end + 1;
        if (token.empty()) continue;
        if (!named) {
            named = true;
            bool known = false;
            for (const FinalLevel level : {FinalLevel::Draft, FinalLevel::Normal, FinalLevel::High, FinalLevel::Ultra, FinalLevel::Custom})
                if (token == final_level_name(level)) q.level = level, known = true;
            if (!known) return refuse("no level is named " + std::string(token));
            continue;
        }
        const std::size_t eq = token.find('=');
        if (eq == std::string_view::npos) return refuse(std::string(token) + " has no value");
        const std::string_view key = token.substr(0, eq), value = token.substr(eq + 1);
        const char* const last = value.data() + value.size();
        std::from_chars_result read{};
        if (key == "spp") read = std::from_chars(value.data(), last, q.texel_samples);
        else if (key == "bounces") read = std::from_chars(value.data(), last, q.bounces);
        else if (key == "filter") read = std::from_chars(value.data(), last, q.filter_strength);
        else if (key == "new_charts") read = std::from_chars(value.data(), last, q.new_chart_scale);
        else if (key == "volume_lights") {
            u32 on = 0;
            read = std::from_chars(value.data(), last, on);
            q.volume_lights = on != 0;
        }
        else return refuse("no field is named " + std::string(key));
        if (read.ec != std::errc{} || read.ptr != last) return refuse(std::string(key) + " is not a number");
    }
    if (!named) return refuse("it is empty");
    return clamped(q);
}

LightRule rule_for(const LightAssignment& a, u32 light_row, LightKind kind, u32 light_flags, u32 light_usage,
                   bool baked) noexcept {
    if (!baked) return kNotBakedLightRule;
    const auto it = std::lower_bound(a.overrides.begin(), a.overrides.end(), light_row,
                                     [](const std::pair<u32, LightRule>& o, u32 row) { return o.first < row; });
    if (it != a.overrides.end() && it->first == light_row) return it->second;
    if (kind == LightKind::Directional) {
        return (light_flags & kSunLightFlag) != 0 ? a.directional : a.secondary_directional;
    }
    if ((light_usage & kLightUsageRuntime) == 0) return kBakedLightRule;
    if ((light_flags & kPunOccLightFlag) != 0) return a.punocc_punctual;
    return kind == LightKind::Spot ? a.spot : a.point;
}

Status validate(const LightAssignment& a) {
    Status status;
    const auto refuse = [&status](std::string message) {
        status.add({Severity::Blocking, "BAKE.ASSIGNMENT", std::move(message), "LightAssignment", {}});
    };
    if (a.bounces < 1 || a.bounces > 4) refuse("bounces is " + std::to_string(a.bounces) + "; it must be 1 to 4.");
    for (std::size_t i = 1; i < a.overrides.size(); ++i) {
        if (a.overrides[i - 1].first >= a.overrides[i].first) {
            refuse("light override rows must be sorted and unique; row " + std::to_string(a.overrides[i].first)
                   + " follows row " + std::to_string(a.overrides[i - 1].first) + ".");
        }
    }
    // DirOcc holds one light's visibility: only the sun's class default or one override may claim it.
    if (a.secondary_directional.route == LightRoute::RuntimeDirOcc) {
        refuse("only the sun (the directional light flagged 0x100000) can use the baked directional shadow.");
    }
    const auto dirocc_overrides = std::count_if(a.overrides.begin(), a.overrides.end(), [](const auto& o) {
        return o.second.route == LightRoute::RuntimeDirOcc;
    });
    if (dirocc_overrides > 1) {
        refuse(std::to_string(dirocc_overrides) + " light overrides use the baked directional shadow; at most one can.");
    }
    if (a.emissive.route != LightRoute::InGi && a.emissive.route != LightRoute::Ignored) {
        refuse("emissive light can only be baked into GI or ignored.");
    }
    for (const f32 ratio : {a.ground_ratio.r, a.ground_ratio.g, a.ground_ratio.b}) {
        if (!(ratio >= 0.f && ratio <= 1e4f)) refuse("ground_ratio must be 0 to 10000 in each channel.");
    }
    if (!(a.outside_sky_range == kOutsideSkySurfacesOnly || (a.outside_sky_range >= 0.f && a.outside_sky_range <= 1e4f)))
        refuse("outside_sky_range must be 0 (unlimited) to 10000 m, or -1 (surfaces only).");
    return status;
}

BakeQuality effective_quality(const BakeState& state) noexcept {
    const BakeQuality lighting = state.lighting ? state.lighting->quality : BakeQuality::Final;
    const BakeQuality probes = state.probes ? state.probes->quality : BakeQuality::Final;
    return std::min(lighting, probes);
}

}  // namespace echo::bakes
