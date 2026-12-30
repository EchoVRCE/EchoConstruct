// QUEST-QG: the graphics-feature census. Compares each PC level with its Quest *_lowspec twin, feature by feature,
// and prints the step the fixed rule derives. Read-only on both extracts; the per-pair table goes to --out (a cache
// folder), never into the repository.
#include <cstdio>
#include <fstream>
#include <string>

#include <echo/foundation/primitives.hpp>
#include <echo/quest/steps_graphics.hpp>

using namespace echo;
using namespace echo::quest;
namespace fs = std::filesystem;

int main(int argc, char** argv) {
    std::string pc, quest, out;
    for (int i = 1; i + 1 < argc; i += 2) {
        const std::string a = argv[i];
        if (a == "--corpus") pc = argv[i + 1];
        else if (a == "--quest") quest = argv[i + 1];
        else if (a == "--out") out = argv[i + 1];
    }
    if (pc.empty() || quest.empty()) {
        std::fprintf(stderr, "usage: quest_graphics_census --corpus <PC extract> --quest <Quest extract> [--out <cache dir>]\n");
        return 2;
    }
    Result<GraphicsPolicy> policy = census_graphics(path_from_utf8(pc), path_from_utf8(quest));
    if (!policy.has_value()) {
        for (const Diagnostic& d : policy.diagnostics()) std::fprintf(stderr, "%s: %s (%s)\n", d.code.c_str(), d.message.c_str(), d.subject.c_str());
        return 1;
    }
    static constexpr const char* kStep[] = {"(a) same", "(b) converted", "(c) dropped", "override"};
    std::printf("%-24s %-4s %-6s %-5s %-14s %-6s %-6s %s\n", "feature", "fam", "pairs", "kept", "step", "keep", "light", "reason");
    for (const FeatureCensus& f : policy.value().features) {
        const GraphicsFeatureInfo& info = graphics_feature_info(f.feature);
        int evidence = 0, kept = 0;
        for (const TwinEvidence& p : f.pairs) {
            evidence += p.pc.count > 0;
            kept += p.pc.count > 0 && p.lowspec.count > 0;
        }
        std::printf("%-24s %-4s %-6d %-5d %-14s %-6.3f %-6.3f %s%s\n", std::string(info.name).c_str(), std::string(family_name(info.family)).c_str(),
                    evidence, kept, kStep[static_cast<int>(f.step.step)], f.step.keep_ratio, f.step.intensity_ratio,
                    f.step.unverified ? "[unverified] " : "", f.step.reason.c_str());
    }
    if (!out.empty()) {
        fs::create_directories(path_from_utf8(out));
        std::ofstream(path_from_utf8(out) / "graphics_census.tsv", std::ios::binary) << graphics_census_tsv(policy.value());
        std::printf("wrote %s\n", path_utf8(path_from_utf8(out) / "graphics_census.tsv").c_str());
    }
    return 0;
}
