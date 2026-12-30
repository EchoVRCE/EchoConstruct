#include <ui/quest_script_promote.hpp>

#include <ui/own_script_copy.hpp>
#include <ui/script_export.hpp>
#include <ui/stock_lift_service.hpp>
#include <ui/stock_scripts.hpp>

#include <echo/codecs/placement_model.hpp>
#include <echo/quest/emit_quest.hpp>
#include <echo/quest/export_context.hpp>
#include <echo/quest/missing_scripts.hpp>
#include <echo/quest/script_values_arm64.hpp>
#include <echo/quest/steps_script.hpp>
#include <echo/scripting/build.hpp>
#include <echo/scripting/graph_const_edits.hpp>
#include <echo/scripting/screen_buttons.hpp>
#include <echo/scripting/script_rekey.hpp>
#include <echo/scripting/stock_edits.hpp>

#include <ui/app_jobs.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <unordered_map>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace echo::ui {
namespace {

using ValueEdits = std::vector<model::ScriptConstEdit>;
using StepEdits = std::vector<script::StockEdit>;

struct Refusal {
    std::string why;
    bool        out_of_time{};   // nothing is wrong with the script: the next export can build it
};

struct LostEdit {
    u64         asset{};
    std::string what;
    Refusal     refusal;
};

const Refusal kOutOfTime{"building it ran out of time", true};

std::string reason_of(std::span<const Diagnostic> diags) {
    if (diags.empty()) return "no reason was given";
    std::string text = diags.front().message.substr(0, diags.front().message.find('\n'));
    // A build message names the graph by its key, "Script graph 'stock_<id>': ..."; the entry already names the script.
    if (const std::size_t colon = text.find("': "); text.starts_with("Script graph 'stock_") && colon != std::string::npos) text.erase(0, colon + 3);
    return text.substr(0, 300);
}

// The cause names engine parts, so it goes to the log and the report says what it means.
std::string cannot_rebuild(u64 asset, std::string_view cause) {
    std::fprintf(stderr, "the script %s can't be rebuilt for Quest: %.*s\n", script_display_name(asset).c_str(), static_cast<int>(cause.size()), cause.data());
    return "the editor can't rebuild this script for Quest yet";
}

// Why `edits` of one script can't be made in the Quest game's own module; empty when they can.
std::string patch_refusal(const quest::QuestExportContext* game, u64 asset, const ValueEdits& edits) {
    constexpr u64            kPcScript = 0x06EACE9F64204FD0ull;   // StreamingScriptWin10
    const std::optional<u64> android = platform::retype(kPcScript, platform::Platform::Android);
    if (game == nullptr || !android || !game->pc->has(kPcScript, asset)) return "the game's own script could not be read";
    if (!game->quest->has(*android, asset)) return "the Quest game does not have this script";
    const Result<std::vector<u8>> pc = game->pc->read(kPcScript, asset), stock = game->quest->read(*android, asset);
    if (!pc.has_value() || !stock.has_value()) return "the game's own script could not be read";
    const Result<std::vector<u8>> made = quest::edited_quest_module(pc.value(), stock.value(), edits, script_display_name(asset));
    return made.has_value() ? std::string() : reason_of(made.diagnostics());
}

// "changes to Target pos", once per input: a point's three lanes are one value to the person who moved it.
std::string named_values(std::span<const std::string> ports) {
    std::vector<std::string> names;
    for (std::string_view port : ports) {
        if (port.size() > 2 && port[port.size() - 2] == '.') port.remove_suffix(2);
        if (std::string name = friendly_label(port); std::ranges::find(names, name) == names.end()) names.push_back(std::move(name));
    }
    std::string out = "changes to ";
    for (std::size_t i = 0; i < names.size(); ++i) out += (i == 0 ? "" : ", ") + names[i];
    return out;
}

std::vector<std::string> ports_of(const ValueEdits& edits) {
    std::vector<std::string> ports;
    for (const model::ScriptConstEdit& e : edits) ports.push_back(e.port);
    return ports;
}

// The scripts screen buttons are switched off, redirected or copied from: those changes live in the PC modules, and a
// graph would answer the buttons again.
Result<std::set<u64>> button_scripts(const ExportSnapshot& copy, const std::string& name) {
    std::set<u64>                      out;
    std::vector<script::ShippedScript> muted;
    for (const auto& made : {script::apply_button_actions(copy.document, copy.corpus, name, muted),
                             script::button_copy_scripts(copy.document, copy.corpus, name, muted)}) {
        if (!made.has_value()) return std::vector<Diagnostic>(made.diagnostics().begin(), made.diagnostics().end());
        for (const script::ButtonCopyScript& b : made.value()) out.insert(b.source_asset);
    }
    for (const script::ShippedScript& s : muted) out.insert(s.source_asset);
    return out;
}

// Whether the script compiler is on this computer. Finding it runs vswhere.exe, which takes seconds on a busy PC, so it's
// done once, on a thread of its own, and again only when asked to.
std::shared_future<bool> script_compiler(bool again) {
    static std::mutex               mutex;
    static std::shared_future<bool> answer;
    const std::lock_guard           lock(mutex);
    if (answer.valid() && !again) return answer;
    const auto found = std::make_shared<std::promise<bool>>();
    answer = found->get_future().share();
    app_detach([found] {
        const script::ScopedToolCancel cancel(app_closing);
        bool here = false;
        try {
            script::ToolchainReport report = script::detect_script_toolchain();
            // It gives up after two minutes. That says nothing about the compiler, so it gets a second try.
            if (report.state == script::ToolchainState::CheckFailed) report = script::detect_script_toolchain();
            if (report.state == script::ToolchainState::CheckFailed) std::fprintf(stderr, "the search for the script compiler failed: %s\n", report.problem.c_str());
            here = report.toolset.has_value();
        } catch (const std::exception& error) {
            std::fprintf(stderr, "the search for the script compiler failed: %s\n", error.what());
        }
        found->set_value(here);
    });
    return answer;
}

// Why no script can be rebuilt on this computer; empty when both compilers are here.
std::string missing_tools(const std::filesystem::path& ndk_root) {
    if (quest::scripts_as_programs()) return {};   // nothing is compiled
    if (!script_compiler(false).get()) return "rebuilding it for Quest needs the script compiler, which is not installed";
    if (!script::find_ndk_toolset(ndk_root).has_value() && !script::find_ndk_toolset().has_value())
        return "rebuilding it for Quest needs the Android build tools, which are not installed";
    return {};
}

// The level's scripts name the map by its new name, as level_scripts_for_export has them do on PC.
std::unordered_map<u64, u64> level_renames(const ExportSnapshot& copy, const ExportOptions& options, const std::string& name) {
    std::unordered_map<u64, u64> renames;
    if (name != copy.level) renames.emplace(static_cast<u64>(rad_hash(copy.level)), static_cast<u64>(rad_hash(name)));
    for (const auto& [stock, renamed] : options.level_renames)
        renames.emplace(static_cast<u64>(rad_hash(stock)), static_cast<u64>(rad_hash(renamed)));
    return renames;
}

// Replaces stock script `asset` in the copy by its graph with `edits` and `steps` applied. Returns why it stays the game's own
// script, or nothing; `missing` gets the inputs the graph has no plain value for.
std::string promote(ExportSnapshot& copy, const std::shared_ptr<script::GraphStore>& store, u64 asset, const ValueEdits& edits,
                    const StepEdits& steps, const std::unordered_map<u64, u64>& renames, const std::string& name, bool replaces_level,
                    std::vector<std::string>& missing, std::stop_token stop) {
    const script::NodeCatalog* catalog = script_catalog(nullptr);
    if (catalog == nullptr) return "the script node list could not be read";
    const script::StockLift lift = lift_stock_script_now(copy.corpus, asset, stop);
    if (!lift.complete()) return cannot_rebuild(asset, lift.reason);
    Result<script::AuthoredGraph> lifted = script::parse_graph(lift.graph);
    if (!lifted.has_value()) return cannot_rebuild(asset, reason_of(lifted.diagnostics()));
    script::GraphConstEdits edited = script::apply_const_edits(std::move(lifted.value()), edits);
    if (!edits.empty() && edited.missing.size() == edits.size()) return "the rebuilt script has no such value";
    if (const std::string left = carry_small_edits(edited.graph, *catalog, {}, steps); !left.empty()) return "the rebuilt script can't take along " + left;

    // An object the level does not place keeps the id the stock script finds it by.
    for (script::GraphNode& n : edited.graph.nodes)
        for (auto& [port, lit] : n.literals)
            if (lit.type == script::PinType::Actor && lit.bits != 0 && !lit.game_none)
                lit.external = model::find_actor_by_nodeid(copy.document, static_cast<ActorNameHash>(lit.bits)) == nullptr;

    std::size_t        renamed = 0;
    const script::Edit named = script::rename_symbol_literals(edited.graph, *catalog, renames, renamed);
    if (!named.graph) return cannot_rebuild(asset, named.refusal);
    if (renamed != 0 && replaces_level) return "the script names its level, and this map takes a stock level's place";
    Result<persist::AuthoredCommand> opened = open_stock_graph_text(copy.document, store, asset, name, script::serialize(*named.graph));
    if (!opened.has_value()) return cannot_rebuild(asset, reason_of(opened.diagnostics()));
    model::CommandStack stack(copy.document);
    stack.apply(std::move(opened.value().command));
    missing = std::move(edited.missing);
    return {};
}

// The rebuilt script a diagnostic is about: its graph is the subject, or the first name quoted in the message.
std::optional<u64> named_script(const Diagnostic& d) {
    if (const std::optional<u64> asset = stock_graph_asset(d.subject)) return asset;
    const std::size_t open = d.message.find('\''), close = open == std::string::npos ? open : d.message.find('\'', open + 1);
    return close == std::string::npos ? std::nullopt : stock_graph_asset(d.message.substr(open + 1, close - open - 1));
}

// The rebuilt scripts whose build ran out of time; nothing when none did, or when one of the map's own scripts did.
std::set<u64> stock_out_of_time(std::span<const Diagnostic> diags, const std::set<u64>& moved) {
    std::set<u64> found;
    for (const Diagnostic& d : diags) {
        if (!script::script_ran_out_of_time(std::span(&d, 1))) continue;
        const std::optional<u64> asset = named_script(d);
        if (!asset || !moved.contains(*asset)) return {};
        found.insert(*asset);
    }
    return found;
}

// Which of the rebuilt scripts `moved` have no headset module, and why. One in `added` was never in the Quest game, so it
// also fails on a step no Quest script uses. The export's script step finds the modules made here in the cache.
Result<std::map<u64, Refusal>> android_failures(const BuiltMap& built, const ExportSnapshot& copy, const std::set<u64>& moved,
                                                const std::set<u64>& added, const QuestCopyTarget& target) {
    std::vector<CompiledScript> rebuilt;
    std::map<u64, u64>          stock_of;   // the rebuilt script's id -> the stock script it replaces
    for (const CompiledScript& s : built.scripts) {
        const std::optional<u64> stock = stock_graph_asset(s.graph);
        if (!stock || !moved.contains(*stock)) continue;
        rebuilt.push_back(s);
        stock_of.emplace(s.asset, *stock);
    }
    Result<ScriptStageInput> stage = export_script_stage_input(copy, copy.document, target.map);
    if (!stage.has_value()) return std::vector<Diagnostic>(stage.diagnostics().begin(), stage.diagnostics().end());
    quest::QuestScriptOptions options;
    options.ndk_root = target.ndk_root;
    options.cancel = target.cancel;
    options.stage = &stage.value();
    options.cache = target.cache;
    quest::ConversionReport tried;
    const quest::QuestExportContext none;
    const auto modules = quest::build_quest_scripts(rebuilt, *copy.graphs, target.game != nullptr ? *target.game : none, options, tried);
    std::map<u64, Refusal> failed;
    if (!modules.has_value()) {
        for (const u64 asset : stock_out_of_time(modules.diagnostics(), moved)) failed.emplace(asset, kOutOfTime);
        if (failed.empty()) return std::vector<Diagnostic>(modules.diagnostics().begin(), modules.diagnostics().end());
        return failed;
    }
    for (const quest::ConversionEntry& e : tried.entries()) {
        const u64 stock = stock_of.at(e.name);
        if (failed.contains(stock)) continue;
        if (e.rule == "QS.F4.SCRIPT_DROPPED" || (e.rule == "QS.F4.PORT_UNWITNESSED" && added.contains(stock))) failed.emplace(stock, Refusal{cannot_rebuild(stock, e.reason)});
    }
    return failed;
}

// The rebuilt scripts a refused build names, by their graphs; all of them when it names none.
std::set<u64> refused_scripts(std::span<const Diagnostic> diags, const std::set<u64>& moved) {
    std::set<u64> named;
    for (const Diagnostic& d : diags)
        if (const std::optional<u64> asset = named_script(d); asset && moved.contains(*asset)) named.insert(*asset);
    return named.empty() ? moved : named;
}

Status report_lost(std::span<const LostEdit> lost, const std::string& map, quest::ConversionReport& report) {
    for (const LostEdit& edit : lost) {
        quest::ConversionEntry e;
        e.step = edit.refusal.out_of_time ? quest::Step::Dropped : quest::Step::Converted;
        e.rule = edit.refusal.out_of_time ? "QS.F4.SCRIPT_TIMED_OUT" : "QS.F4.EDIT_PC_ONLY";
        e.family = "F4";
        e.subject = map;
        e.type = script::kScriptResourceType;
        e.name = edit.asset;
        e.original = script_display_name(edit.asset);
        e.replacement = edit.what;
        e.reason = edit.refusal.why;
        e.severity = Severity::Warning;
        if (Status added = report.add(std::move(e)); !added.ok()) return added;
    }
    return {};
}

}  // namespace

std::filesystem::path android_ndk_root() {
    for (const wchar_t* name : {L"ECHO_ANDROID_NDK", L"ANDROID_NDK_ROOT", L"ANDROID_NDK_HOME"}) {
        wchar_t     value[MAX_PATH];
        const DWORD n = GetEnvironmentVariableW(name, value, MAX_PATH);
        if (n > 0 && n < MAX_PATH) return value;
    }
    return {};
}

bool script_compiler_known() { return !quest::app_runs_map_scripts() || script_compiler(false).wait_for(std::chrono::seconds(0)) == std::future_status::ready; }
bool wait_for_script_compiler(const std::atomic<bool>& cancel) {
    if (!quest::app_runs_map_scripts()) return true;
    const std::shared_future<bool> answer = script_compiler(false);
    while (answer.wait_for(std::chrono::milliseconds(50)) != std::future_status::ready)
        if (cancel) return false;
    return true;
}
void recheck_script_compiler() { (void)script_compiler(true); }

bool quest_ships_map_scripts() { return quest::app_runs_map_scripts() && missing_tools(android_ndk_root()).empty(); }

bool has_script_edits(const model::Document& doc) { return !doc.script_const_edits.empty() || !doc.stock_graph_edits.empty(); }

std::vector<u64> rebuildable_missing_scripts(const model::Document& doc, const std::filesystem::path& corpus, const quest::QuestExportContext& game,
                                             const std::filesystem::path& ndk_root, const ScriptChecks& checks) {
    const std::vector<u64> assets = script::script_assets(doc);
    std::vector<u64>       missing = quest::scripts_missing_on_quest(assets, game);
    if (missing.empty() || quest::is_combat_map(assets) || !missing_tools(ndk_root).empty()) return {};
    std::vector<u64> rebuildable;
    bool             said = false;
    for (std::size_t i = 0; i < missing.size() && !checks.stop.stop_requested(); ++i) {
        const auto say = [&] {
            said = true;
            if (checks.on_check) checks.on_check(missing[i], i + 1, missing.size());
        };
        if (lift_stock_script_now(corpus, missing[i], checks.stop, say).complete()) rebuildable.push_back(missing[i]);
    }
    if (said && checks.on_check) checks.on_check(0, 0, 0);
    return rebuildable;
}

Result<BuiltMap> build_quest_copy(ExportSnapshot& copy, const ExportOptions& options, const ScriptProvider& scripts, const QuestCopyTarget& target,
                                  const QuestCopyBuild& build, quest::ConversionReport& report) {
    std::set<u64> added;   // scripts the Quest game never had
    if (target.game != nullptr)
        for (const u64 asset : rebuildable_missing_scripts(copy.document, copy.corpus, *target.game, target.ndk_root, target.checks)) added.insert(asset);
    const auto cancelled = [&] { return target.checks.stop.stop_requested() || script::tool_cancelled(); };
    const Diagnostic cancel{Severity::Blocking, std::string(quest::kEmitCancelled), "The Quest export was cancelled.", {}, {}};
    if (cancelled()) return std::vector{cancel};
    if (added.empty() && !has_script_edits(copy.document)) return build(copy, options, scripts);

    const std::string         name = options.map_name.empty() ? copy.level : options.map_name;
    const Result<std::set<u64>> buttons = button_scripts(copy, name);
    if (!buttons.has_value()) return std::vector<Diagnostic>(buttons.diagnostics().begin(), buttons.diagnostics().end());

    std::map<u64, ValueEdits> values;
    for (const model::ScriptConstEdit& e : copy.document.script_const_edits) values[e.asset].push_back(e);
    std::map<u64, StepEdits> steps;
    for (const model::StockGraphEdits& e : copy.document.stock_graph_edits) steps.emplace(e.asset, script::stock_edits_of(copy.document, e.asset));
    copy.document.stock_graph_edits.clear();
    // The Quest game's own script with the value in it comes first: it needs no compiler and changes nothing else.
    std::erase_if(values, [&](const auto& script) { return !steps.contains(script.first) && !buttons.value().contains(script.first) && patch_refusal(target.game, script.first, script.second).empty(); });
    std::erase_if(copy.document.script_const_edits, [&](const model::ScriptConstEdit& e) { return values.contains(e.asset); });

    std::erase_if(added, [&](u64 asset) { return buttons.value().contains(asset); });
    for (const u64 asset : added) values.try_emplace(asset);
    for (const auto& [asset, edits] : steps) values.try_emplace(asset);

    const std::string                  no_tools = values.empty() ? std::string() : missing_tools(target.ndk_root);
    const std::unordered_map<u64, u64> renames = level_renames(copy, options, name);
    std::map<u64, Refusal>             refused;   // scripts whose rebuilt form failed: Quest runs the game's own
    while (true) {
        if (cancelled()) return std::vector{cancel};
        ExportSnapshot        promoted = copy;
        const auto            store = std::make_shared<script::GraphStore>(copy.graphs ? *copy.graphs : script::GraphStore{});
        std::vector<LostEdit> unpromoted;
        std::set<u64>         moved;
        for (const auto& [asset, edits] : values) {
            std::vector<std::string> missing;
            const auto               changed = steps.find(asset);
            Refusal                  refusal;
            if (!no_tools.empty()) refusal.why = no_tools;
            else if (refused.contains(asset)) refusal = refused.at(asset);
            else if (buttons.value().contains(asset)) refusal.why = "this map also changes a screen button the script answers, and that works on PC only";
            else {
                const bool                           as_shipped = edits.empty() && changed == steps.end();
                const std::optional<model::Document> before = as_shipped ? std::optional(promoted.document) : std::nullopt;
                refusal.why = promote(promoted, store, asset, edits, changed != steps.end() ? changed->second : StepEdits{}, renames, name,
                                      target.replace_level.has_value(), missing, target.checks.stop);
                // The game's own script in another form is no edit: the level keeps the culling it shipped with.
                if (before && refusal.why.empty()) codecs::follow_import_fingerprints(promoted.document, *before);
            }
            if (!refusal.why.empty()) {
                if (!edits.empty()) unpromoted.push_back({asset, named_values(ports_of(edits)), refusal});
                if (changed != steps.end()) unpromoted.push_back({asset, "the skipped, deleted or rewired steps", refusal});
                if (refusal.out_of_time && edits.empty() && changed == steps.end()) unpromoted.push_back({asset, "it", refusal});
                continue;
            }
            moved.insert(asset);
            if (!missing.empty()) unpromoted.push_back({asset, named_values(missing), {"the rebuilt script has no such value"}});
        }
        if (cancelled()) return std::vector{cancel};
        if (moved.empty()) {
            if (Status said = report_lost(unpromoted, target.map, report); !said.ok()) return std::vector<Diagnostic>(said.diagnostics().begin(), said.diagnostics().end());
            return build(copy, options, scripts);
        }

        promoted.graphs = store;
        ExportOptions with_graphs = options;
        with_graphs.allow_level_owner_script_host = true;   // the graph runs where the stock script ran
        Result<BuiltMap> built = build(promoted, with_graphs, {});   // `scripts` compiles the project's own graphs only
        if (!built.has_value()) {
            if (cancelled()) return std::vector{cancel};
            if (script::script_ran_out_of_time(built.diagnostics())) {
                const std::set<u64> late = stock_out_of_time(built.diagnostics(), moved);
                if (late.empty()) return built;   // one of the map's own scripts: a Quest map without it is not a finished one
                for (const u64 asset : late) refused.emplace(asset, kOutOfTime);
                continue;
            }
            for (const u64 asset : refused_scripts(built.diagnostics(), moved)) refused.emplace(asset, Refusal{cannot_rebuild(asset, reason_of(built.diagnostics()))});
            continue;
        }
        Result<std::map<u64, Refusal>> failed = android_failures(built.value(), promoted, moved, added, target);
        if (!failed.has_value()) return std::vector<Diagnostic>(failed.diagnostics().begin(), failed.diagnostics().end());
        if (!failed.value().empty()) {
            refused.merge(failed.value());
            continue;
        }
        copy = std::move(promoted);
        if (Status said = report_lost(unpromoted, target.map, report); !said.ok()) return std::vector<Diagnostic>(said.diagnostics().begin(), said.diagnostics().end());
        return built;
    }
}

}  // namespace echo::ui
