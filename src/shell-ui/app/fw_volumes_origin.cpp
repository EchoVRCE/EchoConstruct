#include <ui/volume_kinds.hpp>

#include <algorithm>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <variant>
#include <vector>

#include <echo/codecs/emitters.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/document-model/nested_edit.hpp>
#include <echo/foundation/keys.hpp>
#include <echo/persistence/feature_origins.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <ui/gamemode_build.hpp>
#include <ui/origin_rebuild.hpp>

// FW-VOLUMES's origin recognisers and their registrations (FWR-36). By ui/origin_rebuild.hpp's link rule this file
// includes module headers only and is compiled into the editor and into fw_origin_tests.
namespace echo::ui::origin_volumes {

namespace vk = ui::volumes;
using vk::detail::VolumeMutant;

model::FeatureOrigin volume_record(const model::Actor& a, const vk::VolumeKind& kind, std::string graph, u64 group, u32 index) {
    model::FeatureOrigin r;
    r.subject = model::FeatureOrigin::Subject::Actor;
    r.key     = static_cast<u64>(a.nodeid);
    r.gate    = vk::gate_of(kind.key);
    r.graph   = vk::detail::volume_mutant() == VolumeMutant::DeadScriptUse ? std::string() : std::move(graph);
    r.group   = group;
    r.index   = index;
    r.carry   = ui::evidence::carries(r.gate);
    return r;
}

namespace {

OfferMapSource g_offer_map = nullptr;

// FWR-30 origin recognisers, by ORIGIN-MODEL-CORRECTION.md section 3's adopted table. They read the document and the
// graph store, never the records or the graphs' names: place_zone writes the trigger's enter event and the graph's
// enter literal from one hash, and a rename moves neither.
std::optional<u64> symbol_field(const model::ComponentInstance& c, std::string_view leaf) {
    const std::optional<FieldId> id = codecs::record_field_id(c.system, leaf);
    if (!id) return std::nullopt;
    const auto held = std::ranges::find_if(c.fields, [&](const auto& f) { return f.first == *id; });
    if (held == c.fields.end()) return std::nullopt;
    const Symbol64* symbol = std::get_if<Symbol64>(&held->second.v);
    return symbol != nullptr ? std::optional<u64>(static_cast<u64>(*symbol)) : std::nullopt;
}

std::optional<double> number_field(const model::ComponentInstance& c, std::string_view leaf) {
    const std::optional<FieldId> id = codecs::record_field_id(c.system, leaf);
    if (!id) return std::nullopt;
    const auto held = std::ranges::find_if(c.fields, [&](const auto& f) { return f.first == *id; });
    if (held == c.fields.end()) return std::nullopt;
    return std::visit([](const auto& v) -> std::optional<double> {
        if constexpr (std::is_arithmetic_v<std::decay_t<decltype(v)>>) return static_cast<double>(v);
        else return std::nullopt;
    }, held->second.v);
}

using NodeSignature = std::vector<std::pair<u32, std::string_view>>;

NodeSignature signature_of(const script::AuthoredGraph& graph) {
    NodeSignature out;
    out.reserve(graph.nodes.size());
    for (const script::GraphNode& n : graph.nodes) out.emplace_back(n.id, n.type);
    std::ranges::sort(out);
    return out;
}

std::size_t shared_nodes(const NodeSignature& a, const NodeSignature& b) {
    std::size_t shared = 0;
    for (auto i = a.begin(), j = b.begin(); i != a.end() && j != b.end();) {
        if (*i < *j) ++i;
        else if (*j < *i) ++j;
        else { ++shared; ++i; ++j; }
    }
    return shared;
}

struct StoredGraph {
    std::string                                  name;
    std::shared_ptr<const script::AuthoredGraph> graph;
    NodeSignature                                signature;
};

struct ZoneBody {
    const vk::VolumeKind*  kind;
    const script::Starter* starter;
    NodeSignature          body;
};

// The enter literal of the stored graph when it holds every node of the kind's starter body, same id and type (nodes
// the user added later do not hide it).
std::optional<u64> starter_enter_of(const ZoneBody& zone, const StoredGraph& stored) {
    if (!std::ranges::includes(stored.signature, zone.body)) return std::nullopt;
    const auto enter = std::ranges::find(zone.starter->params, std::string_view("enter"), &script::StarterParam::name);
    if (enter == zone.starter->params.end() || enter->targets.empty()) return std::nullopt;
    const script::StarterTarget& target = enter->targets.front();
    const auto node = std::ranges::find(stored.graph->nodes, target.node, &script::GraphNode::id);
    if (node == stored.graph->nodes.end()) return std::nullopt;
    const auto lit = node->literals.find(target.port);
    if (lit == node->literals.end() || lit->second.bits == 0) return std::nullopt;
    return lit->second.bits;
}

// Scripted and Path, in two tiers, after one exact test: a trigger whose enter event is another kind's offer (FWR-40)
// is never this kind. A trigger whose enter event is the enter literal of a stored graph, attached or
// not, holding the row's starter body is this kind. When no kind on the trigger's component claims it that way, a
// trigger whose enter event a stored graph holds as a symbol is each kind whose starter nodes that graph shares most,
// whatever the user's edits left of the body (FWR-30: never under-match). Without the starter library there is no
// body to compare, so every trigger matches (fail closed).
std::vector<model::FeatureOrigin> recognise_zones(const ui::OriginRecognizeContext& ctx, const vk::VolumeKind& kind) {
    std::vector<model::FeatureOrigin> out;
    std::string why;
    const script::StarterLibrary* library = ui::gamemode::mode_starter_library(&why);
    const script::Starter*        starter = library != nullptr ? library->find(kind.starter) : nullptr;
    const CsNameHash system = codecs::system_of_type(kind.component);
    const auto trigger_of = [&](const model::Actor& a) { return std::ranges::find(a.components, system, &model::ComponentInstance::system); };
    if (starter == nullptr) {
        for (const model::Actor& a : ctx.doc.actors)
            if (trigger_of(a) != a.components.end()) out.push_back(volume_record(a, kind, {}, 0, 0));
        return out;
    }

    std::vector<ZoneBody> rivals{{&kind, starter, signature_of(starter->graph)}};   // this kind first
    for (const vk::VolumeKind& other : vk::volume_kinds())
        if (other.key != kind.key && (other.base == vk::Base::Scripted || other.base == vk::Base::Path) &&
            codecs::system_of_type(other.component) == system)
            if (const script::Starter* found = library->find(other.starter)) rivals.push_back({&other, found, signature_of(found->graph)});

    std::vector<StoredGraph> stored;
    std::unordered_map<u64, std::vector<std::size_t>> holders;   // symbol literal -> stored graphs holding it
    if (ctx.graphs != nullptr)
        for (const std::string& name : ctx.graphs->names())
            if (std::shared_ptr<const script::AuthoredGraph> graph = ctx.graphs->get(name)) {
                for (const script::GraphNode& n : graph->nodes)
                    for (const auto& [port, lit] : n.literals)
                        if (lit.type == script::PinType::Symbol && lit.bits != 0) {
                            std::vector<std::size_t>& held = holders[lit.bits];
                            if (held.empty() || held.back() != stored.size()) held.push_back(stored.size());
                        }
                NodeSignature signature = signature_of(*graph);
                stored.push_back({name, std::move(graph), std::move(signature)});
            }

    // place_zone names a zone's script <key>_<n> and hashes its enter event from that name on this map, so an event
    // that is one kind's offer names that kind. n stops at the most zones the level and the store could have made; a
    // zone past it falls to the ambiguous reading, which fails closed.
    std::unordered_map<u64, const vk::VolumeKind*> offered;
    if (const std::optional<std::string> map = g_offer_map != nullptr ? g_offer_map(ctx.doc) : std::nullopt;
        map && vk::detail::volume_mutant() != VolumeMutant::OfferEventOff) {
        const std::size_t triggers = static_cast<std::size_t>(std::ranges::count_if(ctx.doc.actors, [&](const model::Actor& a) { return trigger_of(a) != a.components.end(); }));
        const std::size_t most = triggers + stored.size() + 1;
        for (const ZoneBody& r : rivals)
            for (std::size_t n = 1; n <= most; ++n)
                if (const auto key = keys::map_scoped(*map, r.kind->key + "_" + std::to_string(n) + "_enter"); key.has_value())
                    offered.emplace(static_cast<u64>(key.value().hash), r.kind);
    }

    std::unordered_map<u64, std::string> graph_of_enter;   // this kind's full-body matches
    std::unordered_set<u64>              claimed;          // every rival's
    for (const StoredGraph& g : stored)
        for (const ZoneBody& r : rivals)
            if (const std::optional<u64> enter = starter_enter_of(r, g)) {
                claimed.insert(*enter);
                if (r.kind == &kind) graph_of_enter.emplace(*enter, g.name);
            }

    const bool event_tier = vk::detail::volume_mutant() != VolumeMutant::RecognizerBodyOnly;
    for (const model::Actor& a : ctx.doc.actors) {
        const auto trigger = trigger_of(a);
        if (trigger == a.components.end()) continue;
        const std::optional<u64> enter = symbol_field(*trigger, "enterevent");
        if (!enter) continue;
        const auto offer = offered.find(*enter);
        const vk::VolumeKind* offered_kind = offer != offered.end() ? offer->second : nullptr;
        if (offered_kind != nullptr && offered_kind != &kind) continue;
        if (const auto paired = graph_of_enter.find(*enter); paired != graph_of_enter.end()) {
            out.push_back(volume_record(a, kind, paired->second, 0, 0));
            continue;
        }
        if (!event_tier) continue;
        const auto heard = holders.find(*enter);
        if (heard == holders.end()) continue;
        if (offered_kind == &kind) {
            out.push_back(volume_record(a, kind, stored[heard->second.front()].name, 0, 0));
            continue;
        }
        if (claimed.contains(*enter)) continue;
        for (const std::size_t i : heard->second) {
            const std::size_t own = shared_nodes(stored[i].signature, rivals.front().body);
            if (std::ranges::none_of(rivals, [&](const ZoneBody& r) { return shared_nodes(stored[i].signature, r.body) > own; })) {
                out.push_back(volume_record(a, kind, stored[i].name, 0, 0));
                break;
            }
        }
    }
    return out;
}

// Component: the row's component carrying the row's default fields. Its boxes, how many, their size and place, are
// the user's to change. Without a scratch row to compare, the component alone matches (fail closed).
std::vector<model::FeatureOrigin> recognise_components(const ui::OriginRecognizeContext& ctx, const vk::VolumeKind& kind) {
    std::vector<model::FeatureOrigin> out;
    const CsNameHash system = codecs::system_of_type(kind.component);
    const Result<model::ComponentInstance> scratch = vk::scratch_component(kind);
    const auto placed_by_row = [&](const model::ComponentInstance& c) {
        if (c.system != system) return false;
        if (!scratch.has_value()) return true;
        for (const auto& [name, value] : kind.defaults) {
            const std::optional<double> want = number_field(scratch.value(), name);
            if (!want || number_field(c, name) != want) return false;
        }
        if (vk::detail::volume_mutant() != VolumeMutant::RecognizerOneBox || kind.shapes == vk::ShapeSet::None) return true;
        const Result<model::NestedTable> boxes = model::read_nested(c, "boxes");
        return boxes.has_value() && boxes.value().rows.size() == 1;
    };
    for (const model::Actor& a : ctx.doc.actors)
        if (std::ranges::any_of(a.components, placed_by_row)) out.push_back(volume_record(a, kind, {}, 0, 0));
    return out;
}

std::vector<model::FeatureOrigin> recognise_kind(const ui::OriginRecognizeContext& ctx, std::string_view key) {
    const vk::VolumeKind* kind = vk::volume_kind(key);
    if (kind == nullptr) return {};
    if (key == "push" && vk::detail::volume_mutant() == VolumeMutant::RecognizerUnregistered) return {};
    if (kind->base == vk::Base::Scripted || kind->base == vk::Base::Path) return recognise_zones(ctx, *kind);
    if (kind->evidence == ui::evidence::Evidence::Verified) return {};   // R6: a V gate holds no records
    return recognise_components(ctx, *kind);
}

// "No pre-FW route makes this" [read]: the fw_* starters are offered only by Volume... and create {volume} (design 2.2
// "New FW starters are named fw_*"; evidence_gate.hpp StarterKindRegistration gates them by "volume:<kind>").
constexpr std::string_view kZoneOverMatch =
    "A volume placed as a kind reads as that kind alone while its map keeps its name: its enter event is the kind's "
    "offer, edited script or not. Otherwise a trigger, stock or hand-made, whose enter event a script holding this "
    "kind's starter nodes listens to reads as this kind, and one whose event any script listens to reads as every "
    "kind whose starter nodes that script shares most. Stock scripts share none, so after a rebuild without full "
    "history a stock trigger volume (CEventCRWin10) that any stock script listens to reads as all six: Out of bounds "
    "(return to a point), Disc reset, Gravity for the disc and props, Gravity for players, Push zone and Push path. "
    "It shows as \"Volume (kind not known)\" with those six names, offers none of their fixes, and blocks Publish "
    "until it is checked. A hand-made Gravity zone trigger reads as Push zone and Push path and shows the same way. "
    "A push path's order is not recovered, so each of its zones stands alone. A zone whose script was deleted is not "
    "found: its record is no use.";
constexpr std::string_view kComponentOverMatch =
    "A volume, stock or hand-made, with this kind's component and its default fields reads as this kind, whatever its "
    "boxes: every Checkpoint with the default fields reads as Checkpoint (new). One "
    "whose default fields were changed is an ordinary volume of the offered kind and reads as that.";

struct KindRecognizer {
    std::string_view gate;
    VolumeRecognizer run;
    std::string_view over_match;
};
constexpr KindRecognizer kRecognizers[] = {
    {"volume:out_of_bounds_return", [](const ui::OriginRecognizeContext& c) { return recognise_kind(c, "out_of_bounds_return"); }, kZoneOverMatch},
    {"volume:out_of_bounds_respawn", [](const ui::OriginRecognizeContext& c) { return recognise_kind(c, "out_of_bounds_respawn"); }, kComponentOverMatch},
    {"volume:checkpoint_scratch", [](const ui::OriginRecognizeContext& c) { return recognise_kind(c, "checkpoint_scratch"); }, kComponentOverMatch},
    {"volume:disc_reset", [](const ui::OriginRecognizeContext& c) { return recognise_kind(c, "disc_reset"); }, kZoneOverMatch},
    {"volume:object_gravity", [](const ui::OriginRecognizeContext& c) { return recognise_kind(c, "object_gravity"); }, kZoneOverMatch},
    {"volume:player_gravity", [](const ui::OriginRecognizeContext& c) { return recognise_kind(c, "player_gravity"); }, kZoneOverMatch},
    {"volume:push", [](const ui::OriginRecognizeContext& c) { return recognise_kind(c, "push"); }, kZoneOverMatch},
    {"volume:push_path", [](const ui::OriginRecognizeContext& c) { return recognise_kind(c, "push_path"); }, kZoneOverMatch},
};
const bool kRecognizersRegistered = [] {
    for (const KindRecognizer& r : kRecognizers) (void)ui::OriginRecognizerRegistration{r.gate, r.run, r.over_match};
    return true;
}();

}  // namespace

void set_offer_map_source(OfferMapSource source) noexcept { g_offer_map = source; }

VolumeRecognizer volume_recognizer(std::string_view gate) {
    if (gate == "volume:push" && vk::detail::volume_mutant() == VolumeMutant::RecognizerUnregistered) return nullptr;
    const auto at = std::ranges::find(kRecognizers, gate, &KindRecognizer::gate);
    return at != std::end(kRecognizers) ? at->run : nullptr;
}

}  // namespace echo::ui::origin_volumes
