#include <ui/quest_merge_stage.hpp>

#include <algorithm>
#include <cstring>
#include <optional>
#include <unordered_map>

#include <echo/assembler/level_script_reach.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/codecs/visibility_resource.hpp>
#include <echo/document-model/document.hpp>
#include <echo/foundation/id_name.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/quest/export_context.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <echo/scripting/script_rekey.hpp>
#include <ui/script_export.hpp>
#include <ui/unbaked_imports.hpp>

namespace echo::ui {
namespace {

void sort_unique(std::vector<u64>& ids) {
    std::ranges::sort(ids);
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
}

}  // namespace

std::vector<u64> added_or_moved(const model::Document& doc) {
    const std::optional<std::unordered_map<u64, Trs>> imported = codecs::import_pose_map(doc);
    std::vector<u64> out;
    for (const model::Actor& a : doc.actors) {
        const u64 actor = static_cast<u64>(a.nodeid);
        const auto was = imported ? imported->find(actor) : std::unordered_map<u64, Trs>::const_iterator{};
        if (!imported || was == imported->end() || std::memcmp(&was->second, &a.transform, sizeof(Trs)) != 0) out.push_back(actor);
    }
    return out;
}

namespace {

// The objects of this level part a script or a rules file may change, each with the script's name. A script the game ships
// counts for what it names: stock Quest combines the same scenery under it. One of the user's that picks objects while
// the game runs holds every object of the part it runs in, and of no other part.
std::unordered_map<u64, std::string> script_objects_of(const QuestMergeStageInput& in) {
    const model::Document& doc = in.from.document;
    std::string            holds_all;
    const StockFileFetch   fetch = [&](u64, u64 script, std::vector<u8>& out) {
        Result<std::optional<script::LevelScriptDll>> dll = script::level_script_dll(in.pc_corpus, script);
        if (!dll.has_value() || !dll.value()) return false;   // missing: the game never shipped it, so nothing runs
        out = std::move(dll.value()->dll);
        if (dll.value()->carried && holds_all.empty() && module_changes_any_object(out)) holds_all = foundation::id_name(script, foundation::IdKind::Script);
        return true;
    };
    script::GraphStore attached;
    if (in.from.graphs)
        for (const script::Attached& a : script::attached_scripts(doc, *in.from.graphs, in.level))
            if (a.graph)
                if (std::shared_ptr<const script::AuthoredGraph> g = in.from.graphs->get(*a.graph)) attached.set(*a.graph, std::move(g));

    std::unordered_map<u64, std::string> out;
    const auto add = [&](const ScriptReach& reach) {
        for (std::size_t i = 0; i < reach.actors.size(); ++i) out.try_emplace(reach.actors[i], reach.scripts[i]);
    };
    add(level_script_reach(doc, &attached, script_catalog(), in.level, &fetch).reach);
    if (holds_all.empty()) holds_all = objects_scripts_change(doc, &attached, script_catalog(), in.level, nullptr).any_script;
    // The rules files ship beside the package, so no scan of it sees them.
    std::vector<std::span<const u8>> rules;
    for (const RulesRow& row : in.map.rule_rows) rules.emplace_back(row.bytes);
    if (!rules.empty()) {
        const std::vector<std::string> names(rules.size(), "Game rules");
        ScriptReachInput               named;
        named.document = &doc;
        named.files = rules;
        named.file_names = names;
        add(script_reach(named));
    }
    if (!holds_all.empty())
        for (const model::Actor& a : doc.actors) out.try_emplace(static_cast<u64>(a.nodeid), holds_all);
    return out;
}

}  // namespace

void QuestMergeStage::name_scripts(quest::QuestLevelSummary& summary) const {
    for (quest::QuestSeparateObject& o : summary.separate)
        if (const auto script = script_of.find(o.object.actor); o.reason == quest::KeptReason::Scripted && script != script_of.end()) o.script = script->second;
}

Result<QuestMergeStage> merge_quest_level(const QuestMergeStageInput& in) {
    const Package& package = in.map.package;
    std::unordered_map<quest::AssetKey, std::span<const u8>, quest::AssetKeyHash> rows;
    rows.reserve(package.index().size());
    std::size_t at = 0;
    for (const Package::IndexEntry& e : package.index()) {
        rows.emplace(quest::AssetKey{static_cast<u64>(e.type), static_cast<u64>(e.name)}, package.bytes().subspan(at, e.bytes));
        at += e.bytes;
    }

    std::unordered_map<u64, std::string> script_of = script_objects_of(in);
    std::vector<u64>                     scripted;
    for (const auto& [actor, script] : script_of) scripted.push_back(actor);
    sort_unique(scripted);
    std::vector<u64>  separate = in.plan.keep_separate;
    for (const auto& [actor, model] : in.plan.replaced_assets) separate.push_back(actor);
    sort_unique(separate);

    quest::MergeOptions options;
    options.keep_separate = separate;
    options.script_objects = scripted;
    options.lod_bias = &in.plan.lod_bias;
    options.cancel = &in.cancel;
    options.read = [&](quest::AssetKey key) -> std::optional<std::vector<u8>> {
        if (const auto own = rows.find(key); own != rows.end()) return std::vector<u8>(own->second.begin(), own->second.end());
        Result<std::vector<u8>> stock = in.ctx.pc->read(key.first, key.second);
        if (!stock.has_value()) return std::nullopt;
        return std::move(stock.value());
    };
    std::optional<codecs::VisibilityResource> game_zones;
    if (const Result<std::vector<u8>> bytes = in.ctx.pc->read(static_cast<u64>(codecs::visibility_emitter().type), static_cast<u64>(rad_hash(in.from.level))); bytes.has_value()) {
        if (Result<codecs::VisibilityResource> zones = codecs::decode_visibility_resource(bytes.value()); zones.has_value()) game_zones = std::move(zones.value());
    }
    const std::vector<u64> placed = added_or_moved(in.from.document);
    if (game_zones) options.game_zones = &*game_zones;
    options.placed = placed;
    Result<quest::MergeOutput> merged = quest::merge_static(package, in.load_list, static_cast<u64>(rad_hash(in.level)), options);
    if (!merged.has_value())
        return std::vector{Diagnostic{Severity::Blocking, std::string(quest::kEmitCancelled), "The Quest export was cancelled.", {}, {}}};
    // An object the merge left alone for the Quest model it draws instead, not for a Keep separate of the user's.
    for (auto& [actor, reason] : merged.value().report.kept)
        if (reason == quest::KeptReason::UserKept && !std::ranges::binary_search(in.plan.keep_separate, actor)) reason = quest::KeptReason::Overridden;
    // The merge sees only fixed objects, so it can't say why these are not among them.
    std::vector<std::pair<u64, quest::KeptReason>>& kept = merged.value().report.kept;
    for (const model::Actor& a : in.from.document.actors)
        if (ships_unlit(a)) kept.emplace_back(static_cast<u64>(a.nodeid), quest::KeptReason::Unlit);
    std::ranges::sort(kept);
    return QuestMergeStage{std::move(merged.value()), std::move(script_of)};
}

}  // namespace echo::ui
