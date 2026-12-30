#include <echo/quest/missing_scripts.hpp>

#include <algorithm>
#include <string_view>

#include <echo/distribution/stock_index.hpp>
#include <echo/foundation/id_name.hpp>
#include <echo/platform/platform.hpp>
#include <echo/quest/export_context.hpp>
#include <echo/quest/report.hpp>

namespace echo::quest {
namespace {

constexpr u64 kPcStreamingScript = 0x06EACE9F64204FD0ull;   // StreamingScriptWin10
constexpr u64 kCombatMatchRules = 0x6FA8CC9CD721A563ull;

enum Effect : u8 { Rules, Guns, Shots, Abilities, Spawning, Doors, Buttons, Screens, Sounds, Effects, Spectators, Other };
constexpr std::string_view kTitles[] = {
    "Match rules that don't run",
    "Guns that don't work",
    "Gun shots without a hit, a flash or a sound",
    "Grenades and abilities that don't work",
    "Spawning that doesn't work",
    "Doors and moving parts that stay still",
    "Buttons and menus that don't react",
    "Screens and markers that stay empty",
    "Sounds and music that don't play",
    "Light and particle effects that don't play",
    "Spectator views that stay empty",
    "Other scripts that don't run",
};

struct MissingScript {
    u64              asset;
    Effect           effect;
    std::string_view name;
};
constexpr MissingScript kMissingScripts[] = {
#include "quest_missing_scripts.inc"
};
static_assert(std::ranges::is_sorted(kMissingScripts, {}, &MissingScript::asset));

const MissingScript* known_script(u64 asset) {
    const auto it = std::ranges::lower_bound(kMissingScripts, asset, {}, &MissingScript::asset);
    return it != std::end(kMissingScripts) && it->asset == asset ? it : nullptr;
}

ConversionEntry dropped_entry(const char* rule, const std::string& level) {
    ConversionEntry e;
    e.step = Step::Dropped;
    e.rule = rule;
    e.family = "F4";
    e.subject = level;
    e.severity = Severity::Warning;
    return e;
}

}  // namespace

std::vector<u64> scripts_missing_on_quest(std::span<const u64> assets, const QuestExportContext& ctx) {
    std::vector<u64>         out;
    const std::optional<u64> android = platform::retype(kPcStreamingScript, platform::Platform::Android);
    if (!android || ctx.pc_stock == nullptr || ctx.quest_stock == nullptr) return out;
    const auto in_combat_pack = [&](u64 asset) { return ctx.combat && std::ranges::binary_search(ctx.combat->scripts, asset); };
    for (const u64 asset : assets)
        if (ctx.pc_stock->contains(kPcStreamingScript, asset) && !ctx.quest_stock->contains(*android, asset) && !in_combat_pack(asset)) out.push_back(asset);
    return out;
}

bool is_combat_map(std::span<const u64> script_assets) { return std::ranges::find(script_assets, kCombatMatchRules) != script_assets.end(); }

std::vector<ScriptLoss> script_losses(std::span<const u64> missing) {
    std::vector<std::string> names[std::size(kTitles)];
    for (const u64 asset : missing) {
        const MissingScript* script = known_script(asset);
        names[script != nullptr ? script->effect : Other].push_back(script != nullptr ? std::string(script->name)
                                                                                      : foundation::id_name(asset, foundation::IdKind::Script));
    }
    std::vector<ScriptLoss> out;
    for (std::size_t effect = 0; effect < std::size(kTitles); ++effect) {
        if (names[effect].empty()) continue;
        std::ranges::sort(names[effect]);
        ScriptLoss loss{std::string(kTitles[effect]) + ": " + std::to_string(names[effect].size()), {}};
        for (const std::string& name : names[effect]) loss.names += (loss.names.empty() ? "" : ", ") + name;
        out.push_back(std::move(loss));
    }
    return out;
}

bool is_known_missing_script(u64 asset) { return known_script(asset) != nullptr; }

std::vector<u64> missing_scripts_called(std::string_view name) {
    std::vector<u64> out;
    for (const MissingScript& script : kMissingScripts)
        if (script.name == name) out.push_back(script.asset);
    return out;
}

Status report_missing_scripts(std::span<const u64> script_assets, const QuestExportContext& ctx, const std::string& level, ConversionReport& report,
                              bool combat_map) {
    std::vector<u64> missing = scripts_missing_on_quest(script_assets, ctx);
    if (is_combat_map(missing) || (combat_map && !missing.empty())) {
        ConversionEntry e = dropped_entry("QS.F4.COMBAT_WALK_ONLY", level);
        e.original = kCombatUnfinished;
        e.reason = kCombatUnfinishedWhy;
        if (Status added = report.add(std::move(e)); !added.ok()) return added;
    }
    // The next export can build these, so they are not among what Quest can't do.
    std::erase_if(missing, [&](u64 asset) {
        return std::ranges::any_of(report.entries(), [&](const ConversionEntry& e) { return e.rule == "QS.F4.SCRIPT_TIMED_OUT" && e.name == asset && e.subject == level; });
    });
    for (ScriptLoss& loss : script_losses(missing)) {
        ConversionEntry e = dropped_entry("QS.F4.SCRIPT_MISSING", level);
        e.original = std::move(loss.what);
        e.reason = std::move(loss.names);
        if (Status added = report.add(std::move(e)); !added.ok()) return added;
    }
    return {};
}

}  // namespace echo::quest
