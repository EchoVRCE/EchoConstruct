// FW-PARTS origin recogniser (FWR-30 R3a and R6, FWR-36 O1). On a damaged map with an incomplete history, every graph
// in the store, detached ones included, whose body holds every node type of a part's pattern gets a ModeGraph record
// for that part. Build instantiates a pattern's nodes with their types unchanged, so a graph Build made from the part
// always matches: it never under-matches. Module headers only (origin_rebuild.hpp's link rule).
#include <echo/persistence/feature_origins.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <echo/scripting/graph_starters.hpp>
#include <ui/gamemode_build.hpp>
#include <ui/gamemode_view.hpp>
#include <ui/origin_rebuild.hpp>

#include <algorithm>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace echo::ui::origin_parts {

constexpr std::string_view kPartPrefix = "part.";

std::set<std::string> node_types(const script::AuthoredGraph& g) {
    std::set<std::string> out;
    for (const script::GraphNode& n : g.nodes) out.insert(n.type);
    return out;
}

// A picked `trigger` param turns its On Start node into an On Event (graph_starters instantiate), so that node's type
// is not part of what every built graph holds.
std::set<std::string> pattern_signature(const script::Starter& pattern) {
    std::set<u32> retyped;
    if (gamemode::detail::parts_mutant() != gamemode::detail::PartsMutant::RecogniserFixedTypes) {
        for (const script::StarterParam& p : pattern.params) {
            if (!p.trigger) continue;
            for (const script::StarterTarget& t : p.targets) retyped.insert(t.node);
        }
    }
    retyped.insert(pattern.state_steps.begin(), pattern.state_steps.end());   // a graph from before 0.3.1 lacks them
    std::set<std::string> out;
    for (const script::GraphNode& n : pattern.graph.nodes) {
        if (!retyped.contains(n.id)) out.insert(n.type);
    }
    return out;
}

std::vector<model::FeatureOrigin> recognise_part_graphs(const OriginRecognizeContext& ctx) {
    std::vector<model::FeatureOrigin> out;
    if (!ctx.gate.starts_with(kPartPrefix) || ctx.graphs == nullptr) return out;
    const std::string key(ctx.gate.substr(kPartPrefix.size()));
    const script::StarterLibrary* library = gamemode::mode_starter_library();
    const script::Starter* pattern = library ? library->find_pattern(key) : nullptr;
    // No pattern to compare with (the library did not load, or a part this version does not ship): every graph is a
    // candidate while the mode names the part or the library is missing, so it fails closed.
    const bool named_by_mode = ctx.spec != nullptr && std::ranges::any_of(ctx.spec->parts, [&](const model::mode::ModePart& p) { return p.pattern == key; });
    if (pattern == nullptr && library != nullptr && !named_by_mode) return out;
    const std::set<std::string> signature = pattern ? pattern_signature(*pattern) : std::set<std::string>{};
    for (const std::string& name : ctx.graphs->names()) {
        const std::shared_ptr<const script::AuthoredGraph> graph = ctx.graphs->get(name);
        if (graph == nullptr || !std::ranges::includes(node_types(*graph), signature)) continue;
        out.push_back({model::FeatureOrigin::Subject::ModeGraph, persist::mode_graph_origin_key(name), std::string(ctx.gate), name, 0, 0, false});
    }
    return out;
}

namespace {

constexpr std::string_view kOverMatch =
    "A graph built by hand that holds every node of the part's pattern reads as made by the part, and so does every graph "
    "when the pattern library did not load.";

// The part.* rows of data/evidence/features.tsv: each is a record gate (record_gates()), so each needs a recogniser.
const OriginRecognizerRegistration kLevelMusic{"part.level_music", recognise_part_graphs, kOverMatch};
const OriginRecognizerRegistration kTeleport{"part.teleport_player_on_event", recognise_part_graphs, kOverMatch};
const OriginRecognizerRegistration kEnable{"part.enable_on_event", recognise_part_graphs, kOverMatch};
const OriginRecognizerRegistration kDisable{"part.disable_on_event", recognise_part_graphs, kOverMatch};
const OriginRecognizerRegistration kSound{"part.sound_on_event", recognise_part_graphs, kOverMatch};
const OriginRecognizerRegistration kResetDisc{"part.reset_disc_on_event", recognise_part_graphs, kOverMatch};
const OriginRecognizerRegistration kChassis{"part.chassis_loadout", recognise_part_graphs, kOverMatch};
const OriginRecognizerRegistration kGoalScoring{"part.goal_scoring_on_event", recognise_part_graphs, kOverMatch};
const OriginRecognizerRegistration kScoreHeld{"part.score_while_held", recognise_part_graphs, kOverMatch};

}  // namespace
}  // namespace echo::ui::origin_parts
