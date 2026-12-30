// The Quest script step (QUEST_EXPORT_DESIGN §4 C4): each authored graph rebuilt as an arm64 module and wrapped as
// StreamingScriptAndroid, or dropped with an alert; every port a shipped module binds checked against the Quest
// modules' witness set.
#include <echo/quest/steps_script.hpp>

#include <echo/assembler/script_stage.hpp>
#include <echo/distribution/stock_index.hpp>
#include <echo/foundation/hex_key.hpp>
#include <echo/foundation/id_name.hpp>
#include <echo/document-model/document.hpp>
#include <echo/foundation/keys.hpp>
#include <echo/platform/platform.hpp>
#include <echo/quest/export_context.hpp>
#include <echo/quest/missing_scripts.hpp>
#include <echo/quest/quest_map_writer.hpp>
#include <echo/quest/report.hpp>
#include <echo/quest/row_source.hpp>
#include <echo/quest/script_rekey_arm64.hpp>
#include <echo/quest/script_values_arm64.hpp>
#include <echo/scripting/build.hpp>
#include <echo/scripting/codegen.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <echo/scripting/port_roles.hpp>
#include <echo/scripting/quest_script.hpp>
#include <echo/scripting/script_const_export.hpp>
#include <echo/scripting/script_rekey.hpp>
#include <echo/scripting/so_cache.hpp>
#include <echo/scripting/target_sets.hpp>
#include <echo/scripting/toolchain_install.hpp>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <miniz.h>

namespace echo::quest {
namespace {

constexpr u64 kPcStreamingScript = 0x06EACE9F64204FD0ull;   // StreamingScriptWin10

Diagnostic blocking(std::string code, std::string message, std::string subject = {}) {
    return Diagnostic{Severity::Blocking, std::move(code), std::move(message), std::move(subject), std::nullopt};
}

std::string script_called(u64 asset) { return foundation::id_name(asset, foundation::IdKind::Script); }

// What a person reads for a script with no graph of this project: a carried or re-keyed stock script by its source
// script's name (row 67's origin, else the legacy "carried/" or "rekeyed/" label), an authored graph by its own name.
std::string script_label(const CompiledScript& c) {
    if (c.origin.scope != ScriptOrigin::Scope::None) return script_called(c.origin.source_asset);
    for (const std::string_view prefix : {std::string_view("carried/"), std::string_view("rekeyed/")}) {
        if (!c.graph.starts_with(prefix)) continue;
        if (const std::optional<u64> source = foundation::parse_hex(std::string_view(c.graph).substr(prefix.size()), foundation::k0xHex16Up))
            return script_called(*source);
    }
    return c.graph;
}

bool rekeyed(const CompiledScript& c) {
    return c.origin.scope == ScriptOrigin::Scope::Rekeyed || (c.origin.scope == ScriptOrigin::Scope::None && c.graph.starts_with("rekeyed/"));
}

// The first line of the first diagnostic: a compiler failure quotes its whole output, which the report cannot carry.
std::string first_reason(std::span<const Diagnostic> diags) {
    if (diags.empty()) return "no reason was given";
    std::string_view m = diags.front().message;
    m = m.substr(0, std::min(m.find('\n'), std::size_t{300}));
    return diags.front().code + ": " + std::string(m);
}

bool cancelled(const QuestScriptOptions& opt) { return opt.cancel != nullptr && opt.cancel->load(); }

struct PortFinding { std::string port, reason; };

// Every port the generated module binds (codegen's Bind: each port of each emitted class not marked unbound) whose
// name no Quest module of that class binds.
std::vector<PortFinding> unwitnessed_ports(const script::GeneratedModule& gen, const script::SchemaTable& schema,
                                           const QuestExportContext& ctx) {
    std::vector<PortFinding> out;
    for (const std::string& type : gen.types) {
        const auto s = schema.find(type);
        if (s == schema.end()) {
            out.push_back({type, "the node catalogue has no schema for " + type + ", so its ports cannot be checked"});
            continue;
        }
        if (s->second.unbound || s->second.ports.empty()) continue;
        const auto witnessed = ctx.quest_ports.find(s->second.typehash);
        for (const script::PortSpec& p : s->second.ports) {
            if (witnessed == ctx.quest_ports.end()) {
                out.push_back({type + "." + p.name, "no Quest module binds the class " + type});
            } else if (std::ranges::find(witnessed->second, p.name) == witnessed->second.end()) {
                out.push_back({type + "." + p.name, "Quest modules bind " + type + " but never its port " + p.name});
            }
        }
    }
    return out;
}

// The DLL inside the PC stock container of `asset`; empty when the PC game files hold none.
std::vector<u8> pc_stock_dll(const QuestExportContext& ctx, u64 asset) {
    if (ctx.pc == nullptr || !ctx.pc->has(kPcStreamingScript, asset)) return {};
    Result<std::vector<u8>> container = ctx.pc->read(kPcStreamingScript, asset);
    if (!container.has_value()) return {};
    const std::vector<u8>& c = container.value();
    if (!script::pc_script_module_id(c, script_called(asset)).has_value()) return {};
    u32 dll_size = 0;
    std::memcpy(&dll_size, c.data() + 16, sizeof dll_size);
    return std::vector<u8>(c.begin() + 20, c.begin() + 20 + dll_size);
}

bool same_as_pc_stock(const QuestExportContext& ctx, u64 asset, std::span<const u8> dll) {
    const std::vector<u8> stock = pc_stock_dll(ctx, asset);
    return !stock.empty() && std::ranges::equal(stock, dll);
}

bool quest_stock_has(const QuestExportContext& ctx, u64 asset) {
    const std::optional<u64> android = platform::retype(kPcStreamingScript, platform::Platform::Android);
    return android && ctx.quest_stock != nullptr && ctx.quest_stock->contains(*android, asset);
}

// Why a module that no graph of this project builds cannot ship on Quest. Its graph name is the map builder's
// "carried/", "rekeyed/" or "button/" label.
std::string unbuilt_reason(const CompiledScript& c, bool quest_has) {
    if (c.graph.starts_with("button/"))
        return "a screen button's copy of a stock script; button edits patch the PC module only. Rebuild the button's "
               "script as a graph";
    if (quest_has)
        return "its script constant edits patch the PC module and cannot be applied to the Quest module, so the stock "
               "Quest script runs without them. Undo the constant edits, or rebuild the script as a graph";
    return "no graph in this project builds it and the Quest game files do not hold it. Open the script's graph in "
           "this project, or remove the script";
}

struct Job {
    const CompiledScript*    pc{};
    keys::MapScopedKey       key;
    std::string              tu;
    script::ScriptModuleId   id{};
    std::vector<PortFinding> ports;
};

// An authored module has no PC container to take an id from (the PC map ships the bare DLL), so the id is built
// from what makes the module unique: its asset and the hash of the C++ it was compiled from.
script::ScriptModuleId module_id(u64 asset, u64 source_hash) {
    script::ScriptModuleId id{};
    std::memcpy(id.data(), &asset, 8);
    std::memcpy(id.data() + 8, &source_hash, 8);
    return id;
}

// What a re-keyed or patched stock script was made from: row 67's origin, else its legacy "rekeyed/<hex>" label.
std::optional<u64> rekey_source(const CompiledScript& c) {
    if (c.origin.scope == ScriptOrigin::Scope::Rekeyed) return c.origin.source_asset;
    return foundation::parse_hex(std::string_view(c.graph).substr(std::string_view("rekeyed/").size()), foundation::k0xHex16Up);
}

// The Quest game's own module of a script the PC export re-keyed for the map's name or changed values in, with the same changes.
Result<std::vector<u8>> renamed_quest_module(const QuestExportContext& ctx, const QuestScriptOptions& opt, const CompiledScript& c) {
    const auto refused = [&](std::string why) { return std::vector{blocking("QUEST.SCRIPT.REKEY", std::move(why), c.graph)}; };
    const std::optional<u64> source = rekey_source(c);
    const std::optional<u64> android = platform::retype(kPcStreamingScript, platform::Platform::Android);
    if (!source || !android || ctx.quest == nullptr || !ctx.quest->has(*android, *source)) return refused("the Quest game does not have this script");
    // The map's value edits are made again in the Quest module; past them, the PC module may differ in names only.
    std::vector<model::ScriptConstEdit> edits;
    if (opt.stage != nullptr && opt.stage->document != nullptr)
        std::ranges::copy_if(opt.stage->document->script_const_edits, std::back_inserter(edits), [&](const model::ScriptConstEdit& e) { return e.asset == *source; });
    std::vector<script::ShippedScript> pc{{*source, c.asset, pc_stock_dll(ctx, *source), 0}};
    if (Status edited = script::apply_script_const_edits(edits, std::span(&*source, 1), {}, opt.stage != nullptr ? opt.stage->map_name : "", pc); !edited.ok())
        return std::vector<Diagnostic>(edited.diagnostics().begin(), edited.diagnostics().end());
    std::optional<HashRenames> renames = renamed_immediates(pc.front().dll, c.dll);
    if (!renames)
        return refused("this map changes it in a way that works on PC only, such as a switched off or redirected screen button");
    if (opt.replace_level && opt.stage != nullptr) {
        std::string_view replaced = *opt.replace_level;
        if (replaced.ends_with(kQuestLevelSuffix)) replaced.remove_suffix(kQuestLevelSuffix.size());
        for (auto& [from, to] : *renames)
            if (to == static_cast<u64>(rad_hash(opt.stage->map_name))) to = static_cast<u64>(rad_hash(replaced));
        std::erase_if(*renames, [](const auto& r) { return r.first == r.second; });
    }
    Result<std::vector<u8>> stock = ctx.quest->read(*android, *source);
    if (!stock.has_value()) return std::vector<Diagnostic>(stock.diagnostics().begin(), stock.diagnostics().end());
    const std::string label = script_label(c);
    Result<std::vector<u8>> elf = std::vector<u8>{};
    if (edits.empty()) {
        Result<script::QuestScriptResource> module = script::unwrap_quest_script(stock.value(), label);
        if (!module.has_value()) return std::vector<Diagnostic>(module.diagnostics().begin(), module.diagnostics().end());
        elf = std::move(module.value().elf);
    } else {
        Result<std::vector<u8>> container = ctx.pc->read(kPcStreamingScript, *source);
        if (!container.has_value()) return container;
        elf = edited_quest_module(container.value(), stock.value(), edits, label);
    }
    if (elf.has_value() && !renames->empty()) elf = rekey_arm64(std::move(elf.value()), *renames, label);
    if (!elf.has_value()) return elf;
    const std::string_view bytes(reinterpret_cast<const char*>(elf.value().data()), elf.value().size());
    return script::wrap_quest_script(module_id(c.asset, script_source_hash(bytes)), elf.value(), label, script::QuestElfCheck::Header);
}

class Step4 {
public:
    Step4(const QuestExportContext& ctx, const QuestScriptOptions& opt, ConversionReport& report, std::string subject)
        : ctx_(ctx), opt_(opt), report_(report), subject_(std::move(subject)) {}

    void dropped(const CompiledScript& c, std::string original, std::string reason) {
        add({Step::Dropped, false, "QS.F4.SCRIPT_DROPPED", c.asset, std::move(original), {}, std::move(reason), kWarnSeverity});
    }
    void renamed(const CompiledScript& c) {
        add({Step::Same, true, "QS.F4.SCRIPT_MODULE", c.asset, script_label(c), script::script_so_file_name(static_cast<Symbol64>(c.asset)),
             "the Quest game's own script, with this map's name and values; no headset run", Severity::Info});
    }
    void program(const CompiledScript& c) {
        add({Step::Same, true, "QS.F4.SCRIPT_MODULE", c.asset, script_label(c), script_called(c.asset),
             "the same script program as on PC, checked against the Quest game's steps; no headset run", Severity::Info});
    }
    void module(const Job& j, std::string reason) {
        add({Step::Same, true, "QS.F4.SCRIPT_MODULE", j.pc->asset, j.pc->graph, script::script_so_file_name(j.key.hash),
             std::move(reason), Severity::Info});
        if (opt_.mutant == detail::ScriptStepMutant::PortWitnessOff) return;
        for (const PortFinding& p : j.ports) {
            add({Step::Same, true, "QS.F4.PORT_UNWITNESSED", j.pc->asset, j.pc->graph, p.port, p.reason, kWarnSeverity});
        }
    }
    std::vector<Diagnostic> take_defects() { return std::move(defects_); }

private:
    static constexpr Severity kWarnSeverity = Severity::Warning;
    struct Entry {
        Step        step;
        bool        unverified;
        const char* rule;
        u64         asset;
        std::string original, replacement, reason;
        Severity    severity;
    };
    void add(Entry e) {
        ConversionEntry entry;
        entry.step = e.step;
        entry.unverified = e.unverified;
        entry.rule = e.rule;
        entry.family = "F4";
        entry.subject = subject_;
        entry.type = script::kScriptResourceType;
        entry.name = e.asset;
        entry.original = std::move(e.original);
        entry.replacement = std::move(e.replacement);
        entry.reason = std::move(e.reason);
        entry.severity = e.severity;
        Status added = report_.add(std::move(entry));
        defects_.insert(defects_.end(), added.diagnostics().begin(), added.diagnostics().end());
    }

    const QuestExportContext& ctx_;
    const QuestScriptOptions& opt_;
    ConversionReport&         report_;
    std::string               subject_;
    std::vector<Diagnostic>   defects_;
};

}  // namespace

std::vector<ScriptObjectRow> script_object_rows(std::span<const CompiledScript> scripts, const script::GraphStore& graphs,
                                                const model::Document& doc) {
    std::vector<ScriptObjectRow> out;
    for (const CompiledScript& c : scripts) {
        const std::shared_ptr<const script::AuthoredGraph> graph = graphs.get(c.graph);
        if (graph == nullptr) continue;
        for (const script::TargetSet& set : graph->target_sets) {
            if (set.kind != script::TargetKind::Objects) continue;
            for (const script::ObjectRow& row : set.rows) {
                if (row.path != set.path) continue;
                if (const model::Actor* a = script::referenced_actor(doc, row.actor)) out.push_back({row.material, a->name});
            }
        }
    }
    std::ranges::sort(out, {}, [](const ScriptObjectRow& o) { return std::tie(o.material, o.name); });
    out.erase(std::ranges::unique(out, {}, [](const ScriptObjectRow& o) { return std::tie(o.material, o.name); }).begin(), out.end());
    return out;
}

std::vector<u64> script_light_ids(std::span<const CompiledScript> scripts, const script::GraphStore& graphs) {
    std::vector<u64> out;
    for (const CompiledScript& c : scripts) {
        const std::shared_ptr<const script::AuthoredGraph> graph = graphs.get(c.graph);
        if (graph == nullptr) continue;
        const auto wired = [&](u32 node, const std::string& port) {
            return std::ranges::any_of(graph->data, [&](const script::DataLink& l) { return l.to == node && l.in_port == port; })
                   || std::ranges::any_of(graph->reads, [&](const script::VariableRead& r) { return r.node == node && r.port == port; });
        };
        for (const script::GraphNode& n : graph->nodes)
            for (const auto& [port, lit] : n.literals) {
                if (lit.type != script::PinType::Symbol || lit.bits == script::kThisLevelBits) continue;
                if (script::port_role(n.type, port) != script::PortRole::LevelLight) continue;
                if (script::bound_port_set(*graph, n.id, port) != nullptr || wired(n.id, port)) continue;
                out.push_back(lit.bits);
            }
    }
    std::ranges::sort(out);
    out.erase(std::ranges::unique(out).begin(), out.end());
    return out;
}

namespace {

// The program goes in as the PC map holds it, but for the name of a level the map takes the place of.
Result<std::vector<u8>> quest_program(const QuestScriptOptions& opt, const CompiledScript& c) {
    std::vector<u8> program = c.program;
    if (program.empty()) {   // the game's script under other names: the PC's loader renames its file, the headset's can't
        const std::optional<u64> source = rekeyed(c) ? rekey_source(c) : std::nullopt;
        if (!source || !opt.changed_program) return std::vector{blocking("QUEST.SCRIPT.PROGRAM", "there is no script program of it", c.graph)};
        Result<std::vector<u8>> made = opt.changed_program(*source, c.dll);
        if (!made.has_value()) return made;
        program = std::move(made.value());
    }
    if (opt.replace_level && opt.stage != nullptr) {
        std::string_view replaced = *opt.replace_level;
        if (replaced.ends_with(kQuestLevelSuffix)) replaced.remove_suffix(kQuestLevelSuffix.size());
        const u64 from = static_cast<u64>(rad_hash(opt.stage->map_name)), to = static_cast<u64>(rad_hash(replaced));
        for (std::size_t at = 0; at + sizeof from <= program.size(); ++at)
            if (std::memcmp(program.data() + at, &from, sizeof from) == 0) std::memcpy(program.data() + at, &to, sizeof to);
    }
    if (std::string why = quest_program_refusal(program); !why.empty()) return std::vector{blocking("QUEST.SCRIPT.PROGRAM", std::move(why), c.graph)};
    return program;
}

Result<std::vector<QuestScriptModule>> build_quest_programs(std::span<const CompiledScript> scripts, const QuestExportContext& ctx,
                                                            const QuestScriptOptions& opt, Step4& step) {
    std::vector<QuestScriptModule> out;
    for (const CompiledScript& c : scripts) {
        if (cancelled(opt)) return std::vector{blocking(std::string(kEmitCancelled), "The Quest export was cancelled.")};
        if (c.program.empty() && quest_stock_has(ctx, c.asset) && same_as_pc_stock(ctx, c.asset, c.dll)) continue;
        Result<std::vector<u8>> program = quest_program(opt, c);
        if (!program.has_value()) {
            step.dropped(c, script_label(c), program.diagnostics().front().message);
            continue;
        }
        // The script's row stays in the package and holds its id and two sizes of 0: the game opens no script from there.
        const std::string_view       bytes(reinterpret_cast<const char*>(program.value().data()), program.value().size());
        const script::ScriptModuleId id = module_id(c.asset, script_source_hash(bytes));
        std::vector<u8>              row(id.begin(), id.end());
        row.resize(row.size() + 2 * sizeof(u32));
        step.program(c);
        out.push_back({c.asset, std::move(row), false, std::move(program.value())});
    }
    if (std::vector<Diagnostic> defects = step.take_defects(); !defects.empty()) return defects;
    return out;
}

}  // namespace

Result<std::vector<QuestScriptModule>> build_quest_scripts(std::span<const CompiledScript> scripts,
                                                           const script::GraphStore& graphs, const QuestExportContext& ctx,
                                                           const QuestScriptOptions& opt, ConversionReport& report) {
    if (scripts.empty()) return std::vector<QuestScriptModule>{};
    if (scripts_as_programs()) {
        Step4 programs(ctx, opt, report, opt.stage != nullptr ? opt.stage->map_name : std::string("this level"));
        return build_quest_programs(scripts, ctx, opt, programs);
    }
    const bool any_graph = std::ranges::any_of(scripts, [&](const CompiledScript& c) { return graphs.get(c.graph) != nullptr; });
    const ScriptStageInput* stage = opt.stage;
    if (any_graph && (stage == nullptr || stage->document == nullptr || stage->catalog == nullptr)) {
        return std::vector{blocking("QUEST.SCRIPT.NO_STAGE",
                                    "The Quest script step was given authored scripts without the PC script stage's input "
                                    "(document, catalogue, map name), so it cannot rebuild them.")};
    }
    Step4 step(ctx, opt, report, stage != nullptr ? stage->map_name : std::string("this level"));

    std::optional<Result<script::NdkToolset>> ndk;
    if (any_graph) {
        ndk = script::find_ndk_toolset(opt.ndk_root);
        // A folder handed in that holds no NDK (a stale ANDROID_NDK_ROOT) must not hide the editor's own copy.
        if (!ndk->has_value() && !opt.ndk_root.empty()) ndk = script::find_ndk_toolset();
    }

    std::vector<Job>               jobs;
    std::vector<QuestScriptModule> out;
    for (const CompiledScript& c : scripts) {
        if (cancelled(opt)) return std::vector{blocking(std::string(kEmitCancelled), "The Quest export was cancelled.")};
        const std::shared_ptr<const script::AuthoredGraph> graph = graphs.get(c.graph);
        if (graph == nullptr) {
            const bool quest_has = quest_stock_has(ctx, c.asset);
            // An unchanged stock-keyed script: Quest ships its own module under the same key, carried by reference.
            if (quest_has && same_as_pc_stock(ctx, c.asset, c.dll)) continue;
            if (rekeyed(c)) {
                // report_missing_scripts already says what the map loses without it.
                if (const std::optional<u64> source = rekey_source(c); source && !scripts_missing_on_quest(std::span(&*source, 1), ctx).empty()) continue;
                Result<std::vector<u8>> renamed = renamed_quest_module(ctx, opt, c);
                if (!renamed.has_value()) {
                    step.dropped(c, script_label(c), renamed.diagnostics().front().message);
                    continue;
                }
                step.renamed(c);
                out.push_back({c.asset, std::move(renamed.value()), true});
                continue;
            }
            step.dropped(c, script_label(c), unbuilt_reason(c, quest_has));
            continue;
        }
        Result<keys::MapScopedKey> key = keys::map_scoped(stage->map_name, c.graph);
        if (!key.has_value() || static_cast<u64>(key.value().hash) != c.asset) {
            return std::vector{blocking("QUEST.SCRIPT.ASSET_MISMATCH",
                                        "Script graph '" + c.graph + "' was built for PC as asset " + script_called(c.asset) +
                                            ", which is not its key under map '" + stage->map_name +
                                            "': the Quest step was given another export's script stage.",
                                        c.graph)};
        }
        const script::TargetSource* targets =
            script::detail::target_set_mutant() == script::detail::TargetSetMutant::QuestNoTargets ? nullptr : stage->targets.get();
        // PC refuses here (it always has the level's data); Quest never refuses, so the part is dropped (GOALFLASH-V3 §17.2).
        if (const auto no_source = script::ship_source_refusal(*graph, targets, c.graph)) {
            if (opt.mutant == detail::ScriptStepMutant::NoSourceBlocks) return std::vector{*no_source};
            const bool lights = std::ranges::any_of(graph->target_sets, [](const script::TargetSet& s) { return s.kind == script::TargetKind::RuntimeLights; });
            step.dropped(c, c.graph, lights ? "Goal flash lights left out on Quest: the level's light list wasn't available to the export"
                                            : "Goal flash objects left out on Quest: the level's materials weren't available to the export");
            continue;
        }
        Result<script::GeneratedModule> gen =
            script::generate(*graph, *stage->catalog, *stage->document, key.value().name, stage->events, targets);
        if (!gen.has_value()) {
            step.dropped(c, c.graph, "the graph no longer generates code (" + first_reason(gen.diagnostics()) +
                                         "). Fix the graph and export again");
            continue;
        }
        const u64 source_hash = script_source_hash(gen.value().cpp);
        if (embedded_source_hash(c.dll) != source_hash) {
            step.dropped(c, c.graph, "the PC module was built from another edit of this graph, so the two platforms would "
                                     "run different scripts. Export again");
            continue;
        }
        if (!ndk->has_value()) {
            if (opt.mutant == detail::ScriptStepMutant::MissingNdkSilent) continue;
            if (opt.mutant == detail::ScriptStepMutant::MissingNdkStops && opt.mode != EmitMode::Plan) {
                return std::vector{blocking("SCR.TOOLCHAIN.NDK_MISSING", script::android_tools_offer(), c.graph)};
            }
            // The level still exports for Quest without this script; the entry carries the offer of the build tools.
            step.dropped(c, c.graph, "SCR.TOOLCHAIN.NDK_MISSING: " + script::android_tools_offer());
            continue;
        }
        jobs.push_back({&c, std::move(key.value()), script_build_source(gen.value().cpp), module_id(c.asset, source_hash),
                        unwitnessed_ports(gen.value(), stage->catalog->schema(), ctx)});
    }

    if (opt.mode == EmitMode::Plan) {
        for (const Job& j : jobs) step.module(j, "planned: built with Android NDK " + ndk->value().version + " at export; no headset run");
    } else if (!jobs.empty()) {
        script::ScriptSoCache& cache = opt.cache != nullptr ? *opt.cache : script::ScriptSoCache::shared();
        const script::NdkToolset& toolset = ndk->value();
        std::vector<script::ScriptSoKey> keys;
        for (const Job& j : jobs) keys.push_back(cache.key(j.tu, toolset, j.key));
        // clang runs out of process; each worker waits on one build at a time.
        std::vector<Result<std::vector<u8>>> built(jobs.size());
        std::atomic<std::size_t>             next{0};
        const std::atomic<bool> never{false};
        const auto work = [&] {
            const script::ScopedToolCancel cancel_tools(opt.cancel != nullptr ? *opt.cancel : never);
            while (!cancelled(opt)) {
                const std::size_t i = next++;
                if (i >= jobs.size()) return;
                built[i] = cache.get_or_build(keys[i], jobs[i].tu);
                script::script_built();
            }
        };
        script::begin_scripts(jobs.size());
        const std::size_t workers = std::min<std::size_t>(jobs.size(), std::max(1u, std::thread::hardware_concurrency()));
        {
            std::vector<std::jthread> pool;
            for (std::size_t w = 1; w < workers; ++w) pool.emplace_back(work);
            work();
        }
        if (cancelled(opt)) return std::vector{blocking(std::string(kEmitCancelled), "The Quest export was cancelled.")};
        std::vector<Diagnostic> out_of_time;
        for (std::size_t i = 0; i < jobs.size(); ++i) {
            const Job& j = jobs[i];
            if (script::script_ran_out_of_time(built[i].diagnostics())) {
                out_of_time.push_back(blocking(std::string(script::kScriptTimedOut),
                                               "The script '" + j.pc->graph + "' ran out of time while it was built for Quest, so no Quest file "
                                                   "was made. Nothing is wrong with your map: export again, best when the PC is less busy.",
                                               j.pc->graph));
                continue;
            }
            if (!built[i].has_value()) {
                step.dropped(*j.pc, j.pc->graph, "the Android build failed (" + first_reason(built[i].diagnostics()) +
                                                     "). Check the graph in the script editor, then export again");
                continue;
            }
            Result<std::vector<u8>> wrapped =
                script::wrap_quest_script(j.id, built[i].value(), j.pc->graph, script::QuestElfCheck::Full);
            if (!wrapped.has_value()) {
                step.dropped(*j.pc, j.pc->graph, "the Android module was refused (" + first_reason(wrapped.diagnostics()) + ")");
                continue;
            }
            out.push_back({j.pc->asset, std::move(wrapped.value())});
            step.module(j, "Android NDK " + toolset.version + ", API " + std::to_string(toolset.api) + "; no headset run");
        }
        if (!out_of_time.empty()) return out_of_time;
    }
    if (std::vector<Diagnostic> defects = step.take_defects(); !defects.empty()) return defects;
    return out;
}

namespace {

// A zip on disk read through miniz without loading it: the Android tools archive is several hundred MB.
class ZipOnDisk final : public script::Archive {
public:
    ~ZipOnDisk() override {
        if (open_) mz_zip_reader_end(&zip_);
        if (file_ != INVALID_HANDLE_VALUE) CloseHandle(file_);
    }
    Status open(const std::filesystem::path& path) {
        file_ = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        LARGE_INTEGER size{};
        if (file_ == INVALID_HANDLE_VALUE || !GetFileSizeEx(file_, &size)) return refuse("could not be opened");
        mz_zip_zero_struct(&zip_);
        zip_.m_pRead = read_at;
        zip_.m_pIO_opaque = this;
        open_ = mz_zip_reader_init(&zip_, static_cast<mz_uint64>(size.QuadPart), 0) != MZ_FALSE;
        if (!open_) return refuse("is not a zip archive, or is cut short");
        const mz_uint count = mz_zip_reader_get_num_files(&zip_);
        entries_.reserve(count);
        for (mz_uint i = 0; i < count; ++i) {
            mz_zip_archive_file_stat stat;
            if (!mz_zip_reader_file_stat(&zip_, i, &stat) || !stat.m_is_supported) return refuse("holds an entry that cannot be read");
            entries_.push_back({stat.m_filename, stat.m_is_directory != MZ_FALSE, stat.m_uncomp_size});
        }
        return {};
    }
    const std::vector<script::ArchiveEntry>& entries() const override { return entries_; }
    Status extract(std::size_t index, const std::filesystem::path& to) override {
        // CREATE_NEW: a second entry with the same place is refused, never written over the first.
        const HANDLE out = CreateFileW(to.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (out == INVALID_HANDLE_VALUE) return refuse("could not be unpacked: " + entries_[index].name + " could not be created");
        const bool ok = mz_zip_reader_extract_to_callback(&zip_, static_cast<mz_uint>(index), write_at, out, 0) != MZ_FALSE;
        CloseHandle(out);
        return ok ? Status{} : refuse("could not be unpacked: " + entries_[index].name + " is damaged, or the drive is full");
    }

private:
    static std::size_t read_at(void* self, mz_uint64 offset, void* to, std::size_t n) {
        OVERLAPPED at{};
        at.Offset = static_cast<DWORD>(offset);
        at.OffsetHigh = static_cast<DWORD>(offset >> 32);
        DWORD got = 0;
        const DWORD want = static_cast<DWORD>(std::min<std::size_t>(n, 1u << 30));
        return ReadFile(static_cast<ZipOnDisk*>(self)->file_, to, want, &got, &at) ? got : 0;
    }
    static std::size_t write_at(void* out, mz_uint64, const void* from, std::size_t n) {
        DWORD wrote = 0;
        return WriteFile(static_cast<HANDLE>(out), from, static_cast<DWORD>(n), &wrote, nullptr) ? wrote : 0;
    }
    static Status refuse(const std::string& why) {
        return Status(std::vector<Diagnostic>{blocking("SCR.TOOLCHAIN.ANDROID_ARCHIVE", "The downloaded archive " + why + ". Nothing was installed.")});
    }

    HANDLE                            file_{INVALID_HANDLE_VALUE};
    mz_zip_archive                    zip_{};
    bool                              open_{};
    std::vector<script::ArchiveEntry> entries_;
};

}  // namespace

bool app_runs_map_scripts() {
    static const bool on = [] {
        const char* value = std::getenv("ECHO_QUEST_MAP_SCRIPTS");
        return value == nullptr || std::string_view(value) != "0";
    }();
    return on;
}

const NeededStep* missing_step(std::span<const NeededStep> steps, const QuestExportContext& game) {
    const auto missing = std::ranges::find_if(steps, [&](const NeededStep& step) { return !game.quest_ports.contains(step.typehash); });
    return missing != steps.end() ? &*missing : nullptr;
}

// The reader script::install_android_tools unpacks with (AndroidToolsSeams::open_archive).
Result<std::unique_ptr<script::Archive>> open_zip_archive(const std::filesystem::path& zip) {
    auto archive = std::make_unique<ZipOnDisk>();
    if (Status opened = archive->open(zip); !opened.ok()) {
        return std::vector<Diagnostic>(opened.diagnostics().begin(), opened.diagnostics().end());
    }
    return std::unique_ptr<script::Archive>(std::move(archive));
}

}  // namespace echo::quest
