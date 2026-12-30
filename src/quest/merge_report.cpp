#include <echo/quest/merge_report.hpp>

#include <algorithm>
#include <array>
#include <format>
#include <map>
#include <unordered_map>
#include <unordered_set>

#include <echo/foundation/primitives.hpp>
#include <echo/quest/export_context.hpp>
#include <echo/quest/keys.hpp>
#include <echo/quest/quest_shader_cache.hpp>

#include "emit_detail.hpp"
#include "steps_common.hpp"

namespace echo::quest {
namespace {

constexpr std::string_view kGrouped = "QS.MERGE.GROUPED";

std::string counted(std::size_t n, std::string_view one, std::string_view many) {
    return std::to_string(n) + ' ' + std::string(n == 1 ? one : many);
}

std::string megabytes(u64 bytes) {
    const u64 tenths = (bytes * 10 + (1u << 19)) >> 20;
    return std::to_string(tenths / 10) + '.' + std::to_string(tenths % 10) + " MB";
}

const LevelLoad* heaviest(const QuestBudget& budget, u64 LevelLoad::*column) {
    const auto it = std::ranges::max_element(budget.levels, {}, column);
    return it == budget.levels.end() ? nullptr : &*it;
}

std::unordered_map<AssetKey, std::span<const u8>, AssetKeyHash> rows_of(const Package& package) {
    std::unordered_map<AssetKey, std::span<const u8>, AssetKeyHash> rows;
    rows.reserve(package.index().size());
    std::size_t at = 0;
    for (const IndexEntry& e : package.index()) {
        rows.emplace(AssetKey{static_cast<u64>(e.type), static_cast<u64>(e.name)}, package.bytes().subspan(at, e.bytes));
        at += e.bytes;
    }
    return rows;
}

}  // namespace

std::size_t QuestLevelSummary::combined_objects() const {
    std::unordered_set<u64> actors;   // one with several materials is part of several meshes
    for (const QuestMergedMesh& mesh : merged)
        for (const QuestMapObject& o : mesh.objects) actors.insert(o.actor);
    return actors.size();
}

QuestLevelSummary summarize_level(std::string level, const MergeReport& merge, const LevelCost& cost, const QuestBudget& budget,
                                  const std::function<std::string(u64)>& name_of_actor) {
    QuestLevelSummary out;
    out.level = std::move(level);
    out.not_merged = merge.discarded;
    for (const MergedGroup& group : merge.groups) {
        QuestMergedMesh mesh{group.name, {}, group.vertices, group.triangles};
        for (const u64 actor : group.members) mesh.objects.push_back({actor, name_of_actor(actor)});
        out.merged.push_back(std::move(mesh));
    }
    for (const auto& [actor, reason] : merge.kept) out.separate.push_back({{actor, name_of_actor(actor)}, reason});
    out.spot_draws_before = merge.draws_before;
    out.spot_draws_after = merge.draws_after;
    out.spot_triangles_before = merge.triangles_before;
    out.spot_triangles_after = merge.triangles_after;
    out.lost_detail = merge.lost_detail;
    out.lost_detail_nearby = merge.lost_detail_nearby;
    out.spot_triangles_limit = merge.triangles_limit;
    for (const SimplerModel& m : merge.simpler) out.simpler.push_back({name_of_actor(m.actor), m.copies, m.triangles, m.triangles_now, m.simpler});
    // Under a tenth of a stop nobody sees a difference.
    out.relit = static_cast<u32>(std::ranges::count_if(merge.relit, [](const auto& object) { return object.second >= 0.1f; }));
    out.mesh_bytes_before = merge.bytes_before;
    out.mesh_bytes = merge.bytes_after;
    out.mesh_bytes_limit = merge.bytes_limit;
    out.joined_see_through = merge.joined_see_through;

    const BudgetPlan& plan = cost.plan;
    out.draws = plan.draws;
    out.triangles = plan.triangles;
    out.objects = plan.instances;
    out.texture_bytes_before = plan.texture_bytes_before + plan.probe_bytes;
    out.texture_bytes = plan.texture_bytes + plan.probe_bytes;
    out.textures = plan.textures;
    out.heaviest_textures = cost.textures;
    out.heaviest_models = cost.models;

    out.stock = budget.levels;
    out.stock_draws = budget.draws;
    out.stock_triangles = budget.triangles;
    out.stock_texture_bytes = budget.texture_bytes + budget.probe_bytes;
    if (const LevelLoad* most = heaviest(budget, &LevelLoad::draws)) out.heaviest_stock_draws = stock_level_text(most->level);
    out.heaviest_stock_triangles = stock_level_text(budget.triangle_level);
    out.heaviest_stock_textures = stock_level_text(budget.texture_level);
    return out;
}

std::string first_names(std::span<const QuestMapObject> objects) {
    constexpr std::size_t kNamed = 3;
    std::string           out;
    const std::size_t     named = objects.size() == kNamed + 1 ? kNamed + 1 : std::min(objects.size(), kNamed);
    for (std::size_t i = 0; i < named; ++i) {
        if (i != 0) out += i + 1 == objects.size() ? " and " : ", ";
        out += objects[i].name;
    }
    if (named < objects.size()) out += " and " + std::to_string(objects.size() - named) + " more";
    return out;
}

std::string_view kept_reason_text(KeptReason reason) noexcept {
    switch (reason) {
    case KeptReason::UserKept: return "You set it to stay separate.";
    case KeptReason::Physics: return "It has physics.";
    case KeptReason::Moves: return "It can move.";
    case KeptReason::Scripted: return "A script uses it.";
    case KeptReason::Networked: return "It is shared between players over the network.";
    case KeptReason::Trigger: return "It is a trigger.";
    case KeptReason::Animated: return "It is animated.";
    case KeptReason::Parented: return "It is attached to an object that can move or change.";
    case KeptReason::Referenced: return "Another object uses it.";
    case KeptReason::Overridden: return "It has Quest settings or materials of its own.";
    case KeptReason::Transparent: return "It is see-through or glows.";
    case KeptReason::UnknownComponent: return "It has a part the editor cannot prove is plain scenery.";
    case KeptReason::Undecodable: return "Its model or material could not be read.";
    case KeptReason::NothingToMergeWith: return "Nothing else matches its material and lighting.";
    case KeptReason::StartsHidden: return "It starts switched off.";
    case KeptReason::OwnDetail: return "It shows only at some detail settings, or stands in for a far model.";
    case KeptReason::OwnLighting: return "It has no baked light, and combined it would get the light of another place.";
    case KeptReason::Mirrored: return "It is mirrored.";
    case KeptReason::SharesMesh: return "It shares one mesh with its copies, because combining all of them would take too much memory.";
    case KeptReason::Unlit: return "Its lighting is not finished, so it ships as a movable object, and those are never combined. Press Finish lighting, then export again.";
    }
    return "The editor left it as it is.";
}

std::string kept_reason_text(const QuestSeparateObject& o) {
    if (o.reason == KeptReason::Scripted && !o.script.empty()) return "The script '" + o.script + "' uses it, or may pick it while the game runs.";
    return std::string(kept_reason_text(o.reason));
}

Status report_merge(QuestLevelSummary summary, const AssetKey& level, ConversionReport& report) {
    const EmitRow row{level.first, level.second, {}};
    const auto    entry = [&](std::string_view rule, std::string original, std::string replacement, std::string reason) {
        return report.add(detail::make_entry(rule, Family::F5, summary.level, row, std::move(original), std::move(replacement), std::move(reason), false));
    };
    if (!summary.not_merged.empty()) {
        if (Status s = entry("QS.MERGE.DISCARDED", "the static objects", "the Quest map keeps each one separate", summary.not_merged); !s.ok()) return s;
    } else if (!summary.merged.empty()) {
        std::string reason = "draws in the busiest spot: " + std::to_string(summary.spot_draws_before) + " before, " + std::to_string(summary.spot_draws_after) + " after";
        reason += "; triangles in the heaviest spot: " + std::to_string(summary.spot_triangles_before) + " before, " + std::to_string(summary.spot_triangles_after) + " after";
        if (summary.lost_detail != 0) reason += "; " + counted(summary.lost_detail, "object has", "objects have") + " less detail than on PC";
        if (summary.lost_detail_nearby != 0) reason += ", " + std::to_string(summary.lost_detail_nearby) + " of them even close to where players get";
        reason += "; mesh memory: " + megabytes(summary.mesh_bytes_before) + " before, " + megabytes(summary.mesh_bytes) + " after, of " + megabytes(summary.mesh_bytes_limit);
        if (summary.mesh_bytes > summary.mesh_bytes_limit) reason += ", which is more than any stock Quest map holds: use fewer or simpler models";
        if (summary.relit != 0) reason += "; " + counted(summary.relit, "object", "objects") + " without baked light may look slightly brighter or darker than on PC";
        if (summary.joined_see_through) reason += "; matching see-through objects were combined";
        if (Status s = entry(kGrouped, counted(summary.combined_objects(), "static object", "static objects"),
                             counted(summary.merged.size(), "mesh", "meshes"), std::move(reason));
            !s.ok())
            return s;
    }
    constexpr std::size_t kNamed = 5;
    for (const QuestSimplerModel& m : std::span(summary.simpler).first(std::min(kNamed, summary.simpler.size()))) {
        const std::string copies = m.copies == 1 ? "The map has 1" : "The map has " + std::to_string(m.copies) + " (" + std::to_string(m.simpler) + " of them simpler)";
        if (Status s = entry("QS.MERGE.SIMPLER", m.name + ", " + std::to_string(m.triangles) + " triangles on PC,", std::to_string(m.triangles_now) + " triangles",
                             copies + ". One spot of the map can show about " + std::to_string(summary.spot_triangles_limit) +
                                 " triangles in all, so this model looks simpler up close. To keep more of its shape, place fewer copies near each other, or use a model with fewer triangles.");
            !s.ok())
            return s;
    }
    if (summary.not_merged.empty()) {
        std::map<std::pair<KeptReason, std::string>, std::vector<QuestMapObject>> by_reason;
        for (const QuestSeparateObject& o : summary.separate) by_reason[{o.reason, kept_reason_text(o)}].push_back(o.object);
        for (const auto& [reason, objects] : by_reason)
            if (Status s = entry("QS.MERGE.KEPT", counted(objects.size(), "object", "objects") + " (" + first_names(objects) + ")", {},
                                 "For each: " + reason.second);
                !s.ok())
                return s;
    }
    report.add_summary(std::make_shared<const QuestLevelSummary>(std::move(summary)));
    report.assign_ids();
    return Status{};
}

void ledger_against_original(std::vector<LedgerRow>& ledger, const Package& original, const Package& merged, const CarryPlan& original_carry) {
    const auto before = rows_of(original), after = rows_of(merged);

    std::vector<AssetKey> models;   // the Quest keys the merge's own rows ship under
    std::unordered_set<AssetKey, AssetKeyHash> accounted;
    for (LedgerRow& row : ledger) {
        const AssetKey key{row.type, row.name};
        accounted.insert(key);
        const auto was = before.find(key), now = after.find(key);
        if (was == before.end() && now != after.end() && original_carry.find(key) == nullptr) {
            row.outcome = LedgerOutcome::Produced;
            row.rule.clear();
            row.cause = "MERGE";
            models.insert(models.end(), row.outputs.begin(), row.outputs.end());
        } else if (was != before.end() && now != after.end() && !std::ranges::equal(was->second, now->second) &&
                   (row.outcome == LedgerOutcome::Same || row.outcome == LedgerOutcome::Converted)) {
            row.outcome = LedgerOutcome::Converted;
            row.rule = kGrouped;
        }
    }
    const auto left = [&](const AssetKey& key) {
        if (!accounted.insert(key).second) return;
        ledger.push_back({key.first, key.second, quest_family_of(key.first).value_or(Family::F5), LedgerOutcome::Converted, std::string(kGrouped), models, {}});
    };
    for (const IndexEntry& e : original.index()) left({static_cast<u64>(e.type), static_cast<u64>(e.name)});
    for (const CarryItem& item : original_carry.items) left(item.key);
    std::ranges::sort(ledger, {}, [](const LedgerRow& r) { return AssetKey{r.type, r.name}; });
}

Status ledger_against_original(std::vector<LedgerRow>& ledger, const Package& original, const Package& merged, std::span<const AssetKey> original_list,
                               std::span<const ParentArchive> chain, std::span<const ProjectBank> banks, const QuestExportContext& ctx) {
    const std::vector<AssetKey> needed = needed_assets(original_list, chain);
    Result<CarryPlan>           carry = plan_carry(*ctx.pc_graph, ctx.presence(), needed, emit::project_carry_rules(banks));
    if (!carry.ok()) return Status(std::vector<Diagnostic>(carry.diagnostics().begin(), carry.diagnostics().end()));
    ledger_against_original(ledger, original, merged, carry.value());
    return Status{};
}

std::string content_mark(std::span<const u8> bytes) {
    std::string mark = std::to_string(bytes.size()) + " bytes, sha256 ";
    for (const u8 b : sha256_parts(std::array{bytes})) mark += std::format("{:02x}", b);
    return mark;
}

Status ledger_against_pc_map(std::vector<LedgerRow>& ledger, const LedgerMap& pc, const LedgerMap& copy, std::span<const ProjectBank> banks,
                             ConversionReport& report, const QuestExportContext& ctx) {
    const auto all_rows = [](const LedgerMap& map) {
        auto rows = rows_of(map.package);
        for (const MapRow& r : map.beside) rows.emplace(AssetKey{r.type, r.name}, r.bytes);
        return rows;
    };
    const auto carry_of = [&](const LedgerMap& map) {
        return plan_carry(*ctx.pc_graph, ctx.presence(), needed_assets(map.load_list, map.chain), emit::project_carry_rules(banks));
    };
    const auto        before = all_rows(pc), now = all_rows(copy);
    Result<CarryPlan> pc_carry = carry_of(pc);
    if (!pc_carry.ok()) return Status(std::vector<Diagnostic>(pc_carry.diagnostics().begin(), pc_carry.diagnostics().end()));
    Result<CarryPlan> copy_carry = carry_of(copy);
    if (!copy_carry.ok()) return Status(std::vector<Diagnostic>(copy_carry.diagnostics().begin(), copy_carry.diagnostics().end()));

    const auto entry = [&](const AssetKey& key, Step step, std::string_view rule, std::string reason, std::string replacement) {
        ConversionEntry e;
        e.step = step;
        e.severity = Severity::Info;
        e.rule = std::string(rule);
        e.family = "F15";
        e.type = key.first;
        e.name = key.second;
        e.subject = id_name(key.second, IdKind::Asset);
        e.subject_id = key.second;
        e.subject_kind = IdKind::Asset;
        e.replacement = std::move(replacement);
        e.reason = std::move(reason);
        return report.add(std::move(e));
    };
    std::unordered_set<AssetKey, AssetKeyHash> accounted;
    for (LedgerRow& row : ledger) {
        const AssetKey key{row.type, row.name};
        accounted.insert(key);
        const auto was = before.find(key), is = now.find(key);
        if (was == before.end() || is == now.end() || std::ranges::equal(was->second, is->second)) continue;
        if (row.outcome != LedgerOutcome::Same && row.outcome != LedgerOutcome::Converted) continue;
        if (row.rule.starts_with("QS.MERGE.")) continue;
        row.rule = kQuestCopyRule;
        if (Status s = entry(key, Step::Converted, kQuestCopyRule, "something in it is hidden on Quest or left out there", content_mark(is->second)); !s.ok()) return s;
    }
    for (const ConversionEntry& e : report.entries())
        if (e.step == Step::Dropped) accounted.insert({e.type, e.name});

    std::vector<AssetKey> gone;
    // A row the copy still has but the ledger doesn't is a loss of the conversion: the census must find it.
    const auto look = [&](const AssetKey& key) {
        if (!now.contains(key) && copy_carry.value().find(key) == nullptr && accounted.insert(key).second) gone.push_back(key);
    };
    for (const auto& [key, bytes] : before) look(key);
    for (const CarryItem& item : pc_carry.value().items) look(item.key);
    std::ranges::sort(gone);
    for (const AssetKey& key : gone) {
        constexpr std::string_view kGone = "QS.F15.GONE_WITH_OBJECT";
        if (Status s = entry(key, Step::Dropped, kGone, "only something hidden on Quest or left out there used it", {}); !s.ok()) return s;
        ledger.push_back({key.first, key.second, quest_family_of(key.first).value_or(Family::F5), LedgerOutcome::Dropped, std::string(kGone), {}, {}});
    }
    std::ranges::sort(ledger, {}, [](const LedgerRow& r) { return AssetKey{r.type, r.name}; });
    return Status{};
}

}  // namespace echo::quest
