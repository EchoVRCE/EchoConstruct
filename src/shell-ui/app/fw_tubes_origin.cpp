// FW-TUBES's origin recognisers (FWR-30 R3a, FWR-36): tubes.move_whole and tubes.flight_path.
// Module headers only: tests/fw_origin_main.cpp compiles this file into fw_origin_tests.
#include <algorithm>
#include <optional>
#include <set>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <echo/document-model/kit.hpp>
#include <echo/document-model/platform_points.hpp>
#include <echo/persistence/feature_origins.hpp>

#include <ui/controller.hpp>
#include <ui/evidence_gate.hpp>
#include <ui/feature_keys.hpp>
#include <ui/origin_rebuild.hpp>
#include <ui/script_instances.hpp>
#include <ui/tube_assembly.hpp>

namespace echo::ui::origin_tubes {
namespace {

// The context holds the map alone: no stock poses, no lifts and no history. A record's actor may be a Duplicate or
// paste copy (fresh nodeid and name, carried records) and its tube's launcher may be gone, so tube objects are found
// by what a copy keeps, not by identity.
constexpr std::string_view kMoveOverMatch =
    "Every object that may be a launch tube's reads as moved with \"Move / Turn the whole tube\", with its parents and "
    "children: each object a tubes kit placed, each object running the launcher script, and each object with the same "
    "rows or a script in common with one of those, so copies and look-alike props match too, moved or not; which tube "
    "each one belonged to is not recovered. While a kit or tube_shared.tsv cannot be read, every object does.";
constexpr std::string_view kFlightOverMatch =
    "Every object with launcher platform rows reads as having its flight path edited, edited or not, on any map: a "
    "copy of a platform keeps its rows and its record but none of its identity.";

// A minted copy is named "<map>/kit/<key>/<local>" (kit_insert's minted_name); after Save As the map prefix may be the
// old name, so only the part after the first '/' is read.
bool minted_by_a_tube_kit(std::string_view name, const tubes::TubeData& data) {
    const std::size_t slash = name.find('/');
    const std::string_view local = slash == std::string_view::npos ? name : name.substr(slash + 1);
    for (const std::string_view key : data.kits) {
        if (local.size() > 4 + key.size() && local.starts_with("kit/") && local.substr(4, key.size()) == key && local[4 + key.size()] == '/')
            return true;
    }
    return false;
}

// Every member and alias nodeid of the tubes kits. Null when a kit cannot be read (it may be a tubes kit) or no tubes
// kit is installed: the caller then takes every actor (fail closed).
std::optional<std::unordered_set<u64>> tube_kit_nodeids(const tubes::TubeData& data) {
    std::unordered_set<u64> nodeids;
    bool found = false;
    for (Result<kits::Kit>& kit : kits::read_kits(EditorController::kits_directory())) {
        if (!kit.has_value()) return std::nullopt;
        if (!tubes::is_tube_kit(data, kit.value().key)) continue;
        found = true;
        for (const kits::Member& m : kit.value().members) nodeids.insert(m.nodeid);
        for (const auto& [from, to] : kit.value().aliases) nodeids.insert(from), nodeids.insert(to);
    }
    if (!found) return std::nullopt;
    return nodeids;
}

std::vector<u64> row_systems(const model::Actor& a) {
    std::vector<u64> systems;
    for (const model::ComponentInstance& c : a.components) systems.push_back(static_cast<u64>(c.system));
    std::ranges::sort(systems);
    return systems;
}

// Kit-held actors and launcher hosts; then, as Duplicate and paste copy every row and script, every actor with the
// same rows as one or a script one hosts; then the ancestors and descendants of all of them.
std::vector<const model::Actor*> tube_actors(const model::Document& doc, const tubes::TubeData& data, const std::unordered_set<u64>& kit_nodeids) {
    std::unordered_set<u32> launcher_hosts;
    for (const u64 launcher : data.launchers)
        for (const auto& v : script::script_instances_of(doc, launcher)) launcher_hosts.insert(static_cast<u32>(v.host));
    const bool identity_only = tubes::detail::g_mutant_recogniser_identity_only;
    if (identity_only && launcher_hosts.empty()) return {};

    std::vector<const model::Actor*> found;
    std::unordered_set<u32> taken;
    const auto take = [&](const model::Actor& a) {
        if (taken.insert(static_cast<u32>(a.id)).second) found.push_back(&a);
    };
    for (const model::Actor& a : doc.actors) {
        const bool held = kit_nodeids.contains(static_cast<u64>(a.nodeid)) || minted_by_a_tube_kit(a.name, data);
        if (held || (!identity_only && launcher_hosts.contains(static_cast<u32>(a.id)))) take(a);
    }
    if (!identity_only) {
        std::set<std::vector<u64>> rows_of_found;
        std::unordered_set<u64> scripts_of_found;
        for (const model::Actor* a : found) {
            if (!a->components.empty()) rows_of_found.insert(row_systems(*a));
            for (const auto& v : script::script_instances(doc, a->id)) scripts_of_found.insert(v.asset);
        }
        for (const model::Actor& a : doc.actors) {
            if (taken.contains(static_cast<u32>(a.id))) continue;
            const bool same_rows = !a.components.empty() && rows_of_found.contains(row_systems(a));
            const bool same_script = std::ranges::any_of(script::script_instances(doc, a.id), [&](const auto& v) { return scripts_of_found.contains(v.asset); });
            if (same_rows || same_script) take(a);
        }
    }

    std::unordered_map<u32, const model::Actor*> by_id;
    std::unordered_map<u32, std::vector<const model::Actor*>> children;
    for (const model::Actor& a : doc.actors) {
        by_id.emplace(static_cast<u32>(a.id), &a);
        if (a.parent) children[static_cast<u32>(*a.parent)].push_back(&a);
    }
    std::vector<const model::Actor*> descend = found;
    for (const model::Actor* a : std::vector(found)) {
        for (std::optional<ActorId> up = a->parent; up;) {
            const auto parent = by_id.find(static_cast<u32>(*up));
            if (parent == by_id.end()) break;
            if (taken.insert(static_cast<u32>(*up)).second) found.push_back(parent->second), descend.push_back(parent->second);
            up = parent->second->parent;
        }
    }
    while (!descend.empty()) {
        const model::Actor* a = descend.back();
        descend.pop_back();
        if (const auto kids = children.find(static_cast<u32>(a->id)); kids != children.end())
            for (const model::Actor* kid : kids->second)
                if (taken.insert(static_cast<u32>(kid->id)).second) found.push_back(kid), descend.push_back(kid);
    }
    return found;
}

model::FeatureOrigin actor_row(const model::Actor& a, std::string_view gate) {
    model::FeatureOrigin row;
    row.subject = model::FeatureOrigin::Subject::Actor;
    row.key     = static_cast<u64>(a.nodeid);
    row.gate    = std::string(gate);
    row.carry   = evidence::carries(gate);
    return row;
}

std::vector<model::FeatureOrigin> recognise(const OriginRecognizeContext& ctx, bool platforms_only) {
    std::vector<model::FeatureOrigin> rows;
    const tubes::TubeData data = tubes::load_tube_data(EditorController::data_folder_with("objects"));
    if (tubes::detail::g_mutant_recogniser_launchers_only) {
        for (const u64 launcher : data.launchers)
            for (const auto& v : script::script_instances_of(ctx.doc, launcher))
                if (const model::Actor* host = model::find_actor(ctx.doc, v.host)) rows.push_back(actor_row(*host, ctx.gate));
        return rows;
    }
    if (platforms_only && !tubes::detail::g_mutant_recogniser_identity_only) {
        for (const model::Actor& a : ctx.doc.actors)
            if (model::has_platform_rows(a)) rows.push_back(actor_row(a, ctx.gate));
        return rows;
    }
    const std::optional<std::unordered_set<u64>> kit_nodeids = data.status.ok() ? tube_kit_nodeids(data) : std::nullopt;
    if (!kit_nodeids) {
        for (const model::Actor& a : ctx.doc.actors)
            if (!platforms_only || model::has_platform_rows(a)) rows.push_back(actor_row(a, ctx.gate));
        return rows;
    }
    for (const model::Actor* a : tube_actors(ctx.doc, data, *kit_nodeids))
        if (!platforms_only || model::has_platform_rows(*a)) rows.push_back(actor_row(*a, ctx.gate));
    return rows;
}

std::vector<model::FeatureOrigin> recognise_move_whole(const OriginRecognizeContext& ctx) { return recognise(ctx, false); }
std::vector<model::FeatureOrigin> recognise_flight_path(const OriginRecognizeContext& ctx) { return recognise(ctx, true); }

const OriginRecognizerRegistration kMoveWholeRecogniser{feature_keys::kTubesMoveWhole, recognise_move_whole, kMoveOverMatch};
const OriginRecognizerRegistration kFlightPathRecogniser{feature_keys::kTubesFlightPath, recognise_flight_path, kFlightOverMatch};

}  // namespace
}  // namespace echo::ui::origin_tubes
