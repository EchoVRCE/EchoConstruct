#include "nevr_internal.hpp"

#include <echo/distribution/nevr_layout.hpp>

namespace echo::nevr {

std::optional<unsigned> parse_plugin_api_version(std::string_view header_text) {
    static constexpr std::string_view kName = "NEVR_PLUGIN_API_VERSION";
    std::optional<unsigned> found;
    while (!header_text.empty()) {
        const std::size_t end = header_text.find('\n');
        std::string_view line = header_text.substr(0, end);
        header_text.remove_prefix(end == std::string_view::npos ? header_text.size() : end + 1);

        auto skip_blanks = [&] { while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) line.remove_prefix(1); };
        skip_blanks();
        if (line.empty() || line.front() != '#') continue;
        line.remove_prefix(1);
        skip_blanks();
        if (line.substr(0, 6) != "define") continue;
        line.remove_prefix(6);
        if (line.empty() || (line.front() != ' ' && line.front() != '\t')) continue;
        skip_blanks();
        if (line.substr(0, kName.size()) != kName) continue;
        line.remove_prefix(kName.size());
        if (line.empty() || (line.front() != ' ' && line.front() != '\t')) continue;
        skip_blanks();
        std::uint64_t value = 0;
        std::size_t digits = 0;
        while (digits < line.size() && line[digits] >= '0' && line[digits] <= '9' && value < 100000) {
            value = value * 10 + unsigned(line[digits] - '0');
            ++digits;
        }
        if (digits == 0) return std::nullopt;
        std::string_view rest = line.substr(digits);
        while (!rest.empty() && (rest.front() == ' ' || rest.front() == '\t' || rest.front() == '\r')) rest.remove_prefix(1);
        if (!rest.empty() && rest.substr(0, 2) != "//" && rest.substr(0, 2) != "/*") return std::nullopt;
        // Two defines with different values (an #if ladder) leave the target unknown.
        if (found && *found != value) return std::nullopt;
        found = static_cast<unsigned>(value);
    }
    return found;
}

CompatVerdict judge_compat(std::optional<unsigned> target_api, unsigned built, unsigned min) {
    CompatVerdict v;
    v.target_api = target_api;
    if (!target_api) {
        v.verdict = Compat::UnknownHeldBack;
        v.why = "The plugin API of this nevr release could not be read, so EchoConstruct cannot tell whether its map loader "
                "still loads.";
    } else if (*target_api > built) {
        v.verdict = Compat::NewerApiHeldBack;
        v.why = "This nevr release has plugin API " + std::to_string(*target_api) + "; EchoConstruct's map loader is built "
                "for API " + std::to_string(built) + ".";
    } else if (*target_api < min) {
        v.verdict = Compat::TooOld;
        v.why = "This nevr release has plugin API " + std::to_string(*target_api) + "; EchoConstruct's map loader needs at "
                "least API " + std::to_string(min) + ".";
    } else {
        v.verdict = Compat::Compatible;
        v.why = *target_api == built
            ? "Plugin API " + std::to_string(built) + " matches EchoConstruct's map loader."
            : "Plugin API " + std::to_string(*target_api) + " loads EchoConstruct's map loader; only the API "
                  + std::to_string(built) + " level log is missing.";
    }
    return v;
}

std::string plugin_header_url(std::string_view tag) {
    return "https://raw.githubusercontent.com/EchoTools/nevr-runtime/" + std::string(tag) + "/sdk/include/nevr/plugin_interface.h";
}

CompatVerdict check_compat(const TrustSeams& seams, std::string_view tag) {
    // The tag goes into a URL path: only v<X.Y.Z> is fetched.
    if (tag.size() < 2 || tag.front() != 'v' || !parse_version(tag.substr(1))) {
        return judge_compat(std::nullopt, nevr_layout::kPluginApiBuilt, nevr_layout::kPluginApiMin);
    }
    std::optional<unsigned> api;
    auto response = seam_fetch(seams, plugin_header_url(tag), kManifestMaxBytes, false);
    if (response.ok() && response.value().status == 200) {
        const auto& body = response.value().body;
        api = parse_plugin_api_version(std::string_view(reinterpret_cast<const char*>(body.data()), body.size()));
    }
    return judge_compat(api, nevr_layout::kPluginApiBuilt, nevr_layout::kPluginApiMin);
}

}  // namespace echo::nevr
