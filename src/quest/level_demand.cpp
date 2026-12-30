#include <echo/quest/emit_quest.hpp>

#include <echo/assembler/package.hpp>
#include <echo/distribution/stock_index.hpp>
#include <echo/document-model/document.hpp>
#include <echo/quest/export_context.hpp>
#include <echo/quest/rules.hpp>
#include <echo/quest/static_merge.hpp>

namespace echo::quest {

std::optional<LevelDemand> stock_level_demand(const QuestExportContext& ctx, const std::string& level, QuestEmitProgress* progress) {
    if (ctx.pc == nullptr) return std::nullopt;
    const u64    name = static_cast<u64>(rad_hash(level));
    BuilderState rows;
    for (const FamilyType& t : quest_family_types()) {
        if (t.win10 == 0 || !ctx.pc->has(t.win10, name)) continue;
        Result<std::vector<u8>> bytes = ctx.pc->read(t.win10, name);
        if (!bytes.ok()) return std::nullopt;
        rows.artifacts.push_back({static_cast<ResourceTypeHash>(t.win10), static_cast<ResourceNameHash>(name), SpecId{}, std::move(bytes.value())});
    }
    const Result<Package>         package = seal_package(rows);
    const Result<std::vector<u8>> list = ctx.pc->read(static_cast<u64>(rad_hash("carchiveresourceWin10")), name);
    if (!package.ok() || !list.ok()) return std::nullopt;
    const std::optional<std::vector<AssetKey>> entries = dist::load_list_entries(list.value());
    ConversionReport                           unread;
    const Result<QuestExportPlan>              plan = plan_platform_export(model::Document{}, platform::Platform::Android, unread);
    if (!entries || !plan.ok()) return std::nullopt;

    // The joined models weigh more than the ones they replace.
    MergeOptions merge;
    merge.read = [&](AssetKey key) -> std::optional<std::vector<u8>> {
        for (const BuilderState::Artifact& own : rows.artifacts)
            if (static_cast<u64>(own.type) == key.first && static_cast<u64>(own.name) == key.second) return own.bytes;
        Result<std::vector<u8>> stock = ctx.pc->read(key.first, key.second);
        return stock.ok() ? std::optional(std::move(stock.value())) : std::nullopt;
    };
    const Result<MergeOutput> merged = merge_static(package.value(), *entries, name, merge);
    if (!merged.ok()) return std::nullopt;

    QuestEmitInput   in{merged.value().package, merged.value().load_list, {}, level, level, plan.value(), {}, {}};
    QuestEmitOptions options;
    options.mode = EmitMode::Plan;
    options.progress = progress;
    in.family_level = true;
    Result<QuestEmitOutput> out = emit_quest(in, ctx, options, unread);
    if (!out.ok()) return std::nullopt;
    return std::move(out.value().demand);
}

}  // namespace echo::quest
