#include <echo/assembler/script_stage.hpp>

#include <echo/codecs/emitters.hpp>
#include <echo/document-model/minted_name.hpp>
#include <echo/document-model/nested_access.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/scripting/client_program.hpp>
#include <echo/scripting/host_check.hpp>
#include <echo/scripting/save_budget.hpp>

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <map>
#include <optional>
#include <set>

namespace echo {
namespace {

Diagnostic blocking(std::string code, std::string message, std::string subject = {}) {
    return {Severity::Blocking, std::move(code), std::move(message), std::move(subject), {}};
}

template <class T>
void forward(const T& result, std::vector<Diagnostic>& out, std::string_view graph) {
    for (Diagnostic d : result.diagnostics()) {
        if (d.severity != Severity::Blocking) continue;
        if (!graph.empty()) d.message = "Script graph '" + std::string(graph) + "': " + d.message;
        out.push_back(std::move(d));
    }
}

constexpr std::string_view kSourceMarker = "EMK2-GRAPH-SOURCE:";

script::ScriptDllCache& cache_of(const ScriptStageInput& in) {
    return in.cache != nullptr ? *in.cache : script::ScriptDllCache::shared();
}

struct PreparedScript {
    std::string              graph;
    u64                      asset{};
    script::ScriptDllKey     key;
    std::string              tu;
    std::vector<std::string> types;
    std::vector<UncheckedPart> unchecked;
    u64                      save_bound{};
};

std::set<std::string> attached_graphs(const ScriptStageInput& in, std::vector<Diagnostic>& refused) {
    std::set<std::string> used;
    for (const script::Attached& a : script::attached_scripts(*in.document, *in.graphs, in.map_name)) {
        if (a.graph) used.insert(*a.graph);
    }
    const Status named = verify_script_map_name(*in.document, in.graphs, in.map_name, in.game_script);
    refused.insert(refused.end(), named.diagnostics().begin(), named.diagnostics().end());
    return used;
}

bool lists(std::string_view list, std::string_view why) {
    for (std::size_t at = 0; at <= list.size();) {
        const std::size_t end = std::min(list.find(',', at), list.size());
        if (list.substr(at, end - at) == why) return true;
        at = end + 1;
    }
    return false;
}

std::vector<UncheckedPart> proof_parts(const ScriptStageInput& in, const std::string& graph_name, const script::AuthoredGraph& g,
                                       const script::GeneratedModule& module) {
    std::vector<UncheckedPart> out;
    if (!in.proof) {
        for (const script::GraphNode& n : g.nodes) out.push_back({graph_name, n.id, n.type, {}, "no_ledger"});
        std::ranges::sort(out, {}, &UncheckedPart::node);
        return out;
    }
    std::map<u32, UncheckedPart> by_node;
    for (ScriptProofGap& gap : in.proof(g, module)) {
        auto [it, fresh] = by_node.try_emplace(gap.node);
        UncheckedPart& part = it->second;
        if (fresh) {
            std::string type = "script";
            if (gap.node != 0) {
                const auto node = std::ranges::find(g.nodes, gap.node, &script::GraphNode::id);
                type = node != g.nodes.end() ? node->type : std::string("unknown");
            }
            part = {graph_name, gap.node, std::move(type), {}, gap.why};
        } else if (!lists(part.why, gap.why)) {
            part.why += "," + gap.why;
        }
        if (!gap.key.empty() && std::ranges::find(part.keys, gap.key) == part.keys.end()) part.keys.push_back(std::move(gap.key));
    }
    for (auto& [node, part] : by_node) out.push_back(std::move(part));
    return out;
}

// A module whose save could outgrow the engine's buffer still exports, as an unchecked part of the script as a whole,
// so every Play and Export surface names it.
std::vector<UncheckedPart> parts_of(const ScriptStageInput& in, const std::string& graph_name, const script::AuthoredGraph& g,
                                    const script::GeneratedModule& module, u64 save_bound) {
    std::vector<UncheckedPart> out = proof_parts(in, graph_name, g, module);
    if (save_bound <= script::kSaveBufferBytes) return out;
    std::string key = "save_bound=" + std::to_string(save_bound);
    if (!out.empty() && out.front().node == 0) {
        out.front().why += ",save_budget";
        out.front().keys.push_back(std::move(key));
    } else {
        out.insert(out.begin(), UncheckedPart{graph_name, 0, "script", {std::move(key)}, "save_budget"});
    }
    return out;
}

std::optional<script::SaveLayout> module_save_layout(const ScriptStageInput& in, const script::AuthoredGraph& g, std::string_view asset) {
    Result<script::SaveLayout> layout = script::save_layout(g, *in.catalog, *in.document, asset, in.events);
    if (!layout.has_value()) return std::nullopt;
    return std::move(layout.value());
}

struct GeneratedScript {
    keys::MapScopedKey         key;
    script::GeneratedModule    module;
    std::vector<UncheckedPart> unchecked;
    u64                        save_bound{};
};

Result<GeneratedScript> generate_script(const ScriptStageInput& in, const std::string& name) {
    std::vector<Diagnostic> refused;
    const std::shared_ptr<const script::AuthoredGraph> graph = in.graphs->get(name);
    if (graph == nullptr) {
        return std::vector{blocking("SCR.STAGE.INPUT", "There is no script graph named '" + name + "'.", name)};
    }
    Result<keys::MapScopedKey> key = keys::map_scoped(in.map_name, name);
    if (!key.has_value()) {
        forward(key, refused, name);
        return refused;
    }
    Result<script::GeneratedModule> gen = script::generate(*graph, *in.catalog, *in.document, key.value().name, in.events, in.targets.get());
    if (!gen.has_value()) {
        forward(gen, refused, name);
        return refused;
    }
    const std::optional<script::SaveLayout> layout = module_save_layout(in, *graph, key.value().name);
    if (!layout) {
        return std::vector{blocking("SCR.CODEGEN.SAVE_BUDGET", "Script graph '" + name + "': its save layout cannot be counted.", name)};
    }
    const u64 save_floor = script::save_floor(*layout), save_bound = script::save_bound(*layout);
    if (save_floor > script::kSaveBufferBytes) {
        return std::vector{blocking("SCR.CODEGEN.SAVE_BUDGET",
                                    "Script graph '" + name + "' saves at least " + std::to_string(save_floor) +
                                        " bytes even with nothing running, over the game's " +
                                        std::to_string(script::kSaveBufferBytes) +
                                        "-byte save buffer: the game would refuse it at every checkpoint. Remove variables.",
                                    name)};
    }
    std::vector<UncheckedPart> unchecked = parts_of(in, name, *graph, gen.value(), save_bound);
    return GeneratedScript{std::move(key.value()), std::move(gen.value()), std::move(unchecked), save_bound};
}

Result<PreparedScript> prepare_script(const ScriptStageInput& in, const script::MsvcToolset& toolset,
                                      script::ScriptDllCache& cache, const std::string& name) {
    Result<GeneratedScript> generated = generate_script(in, name);
    if (!generated.has_value()) return std::vector<Diagnostic>(generated.diagnostics().begin(), generated.diagnostics().end());
    GeneratedScript& made = generated.value();
    std::string      tu = script_build_source(made.module.cpp);
    if (in.mutant == detail::ScriptStageMutant::StubDebugNames) {
        constexpr std::string_view debug_names = "static int script_debug_names(i64 type, char*** names, int* count) {\n";
        if (const std::size_t at = tu.find(debug_names); at != std::string::npos) {
            tu.insert(at + debug_names.size(), "    if (type != 1) return 0;\n");
        }
    }
    script::ScriptDllKey dll_key = cache.key(tu, toolset, made.key);
    return PreparedScript{name, static_cast<u64>(made.key.hash), std::move(dll_key), std::move(tu),
                          std::move(made.module.types), std::move(made.unchecked), made.save_bound};
}

}  // namespace

u64 script_source_hash(std::string_view generated_cpp) {
    u64 h = 0xcbf29ce484222325ull;
    for (const char c : generated_cpp) {
        h ^= static_cast<u8>(c);
        h *= 0x100000001b3ull;
    }
    return h;
}

// Plain data, not exported: setup_bindings stays the module's only export. /OPT:NOREF keeps it.
std::string script_build_source(std::string_view generated_cpp) {
    char hash[17];
    std::snprintf(hash, sizeof hash, "%016llx", static_cast<unsigned long long>(script_source_hash(generated_cpp)));
    std::string out(generated_cpp);
    out += "\nextern \"C\" const char emk2_graph_source[] = \"";
    out += kSourceMarker;
    out += hash;
    out += "\";\n";
    return out;
}

std::optional<u64> embedded_source_hash(std::span<const u8> dll) {
    const std::string_view bytes(reinterpret_cast<const char*>(dll.data()), dll.size());
    const std::size_t at = bytes.find(kSourceMarker);
    if (at == std::string_view::npos || bytes.size() - at < kSourceMarker.size() + 16) return std::nullopt;
    const char* first = bytes.data() + at + kSourceMarker.size();
    u64 hash = 0;
    const auto [end, ec] = std::from_chars(first, first + 16, hash, 16);
    if (ec != std::errc{} || end != first + 16) return std::nullopt;
    return hash;
}

Result<std::vector<CompiledScript>> compile_scripts(const ScriptStageInput& in) {
    std::vector<Diagnostic> refused;
    if (in.document == nullptr || in.graphs == nullptr || in.catalog == nullptr) {
        return std::vector{blocking("SCR.STAGE.INPUT", "The script stage was run without a document, graphs or catalogue.")};
    }
    const std::set<std::string> used = attached_graphs(in, refused);
    if (!refused.empty()) return refused;
    if (used.empty()) return std::vector<CompiledScript>{};

    Result<script::MsvcToolset> toolset = script::find_script_toolset(in.toolset);
    if (!toolset.has_value()) {
        refused.push_back(blocking("SCR.TOOLCHAIN.MISSING",
                                   "This map has scripts, so exporting it needs the script compiler. Everything "
                                   "else in the editor keeps working without it.\n\n" +
                                       toolset.diagnostics().front().message));
        return refused;
    }

    script::ScriptDllCache& cache = cache_of(in);
    struct Pending {
        PreparedScript                                    prepared;
        std::shared_future<script::ScriptDllCache::Built> dll;
    };
    std::vector<Pending> pending;
    for (const std::string& name : used) {
        if (const std::shared_ptr<const script::AuthoredGraph> graph = in.graphs->get(name)) {
            if (const auto no_source = script::ship_source_refusal(*graph, in.targets.get(), name)) {
                refused.push_back(*no_source);
                continue;
            }
        }
        Result<PreparedScript> prepared = prepare_script(in, toolset.value(), cache, name);
        if (!prepared.has_value()) {
            forward(prepared, refused, {});
            continue;
        }
        std::shared_future<script::ScriptDllCache::Built> dll = cache.submit(prepared.value().key, std::move(prepared.value().tu));
        pending.push_back({std::move(prepared.value()), std::move(dll)});
    }

    std::vector<CompiledScript> out;
    script::begin_scripts(pending.size());
    for (const Pending& p : pending) {
        const std::string& name = p.prepared.graph;
        // The cache compiles on threads of its own and finishes there, so the next export has the module.
        while (p.dll.wait_for(std::chrono::milliseconds(50)) != std::future_status::ready)
            if (script::tool_cancelled()) return std::vector{blocking("SCR.STAGE.CANCELLED", "The export was cancelled.")};
        script::script_built();
        const script::ScriptDllCache::Built& built = p.dll.get();
        if (!built.has_value()) {
            forward(built, refused, name);
            continue;
        }
        if (Status pe = script::pe_validate(built.value(), name); !pe.ok()) {
            forward(pe, refused, name);
            continue;
        }
        if (!cache.host_checked(p.prepared.key)) {
            const std::filesystem::path dll = cache.dll_path(p.prepared.key);
            Status checked = in.host_check ? in.host_check(dll, p.prepared.types) : script::script_host_check(dll, p.prepared.types);
            if (!checked.ok()) {
                forward(checked, refused, name);
                continue;
            }
            // Not recording the pass only means the check runs again on the next export.
            (void)cache.record_host_check(p.prepared.key);
        }
        std::vector<UncheckedPart> unchecked;
        if (in.mutant != detail::ScriptStageMutant::DropsUnchecked) unchecked = p.prepared.unchecked;
        out.push_back({name, p.prepared.asset, built.value(), std::move(unchecked), p.prepared.save_bound});
    }
    cache.trim();
    if (!refused.empty()) return refused;
    return out;
}

Result<std::vector<u8>> script_program(const script::GeneratedModule& module, const script::AuthoredGraph& graph, const script::NodeCatalog& catalog) {
    const Result<std::string> bytes = script::client_script_file(module, graph, catalog);
    if (!bytes.has_value()) return std::vector<Diagnostic>(bytes.diagnostics().begin(), bytes.diagnostics().end());
    return std::vector<u8>(bytes.value().begin(), bytes.value().end());
}

Result<CompiledScript> build_script_program(const ScriptStageInput& in, const std::string& name) {
    if (in.document == nullptr || in.graphs == nullptr || in.catalog == nullptr) {
        return std::vector{blocking("SCR.STAGE.INPUT", "The script stage was run without a document, graphs or catalogue.")};
    }
    const std::shared_ptr<const script::AuthoredGraph> graph = in.graphs->get(name);
    if (graph != nullptr) {
        if (const auto no_source = script::ship_source_refusal(*graph, in.targets.get(), name)) return std::vector{*no_source};
    }
    std::vector<Diagnostic> refused;
    Result<GeneratedScript> generated = generate_script(in, name);   // refuses a graph that isn't there
    if (!generated.has_value()) {
        forward(generated, refused, {});
        return refused;
    }
    GeneratedScript&        made = generated.value();
    Result<std::vector<u8>> program = script_program(made.module, *graph, *in.catalog);
    if (!program.has_value()) {
        forward(program, refused, name);
        return refused;
    }
    CompiledScript script{name, static_cast<u64>(made.key.hash), {}, {}, made.save_bound};
    if (in.mutant != detail::ScriptStageMutant::DropsUnchecked) script.unchecked = std::move(made.unchecked);
    script.program = std::move(program.value());
    return script;
}

Result<std::vector<CompiledScript>> build_script_programs(const ScriptStageInput& in) {
    if (in.document == nullptr || in.graphs == nullptr || in.catalog == nullptr) {
        return std::vector{blocking("SCR.STAGE.INPUT", "The script stage was run without a document, graphs or catalogue.")};
    }
    std::vector<Diagnostic>     refused;
    const std::set<std::string> used = attached_graphs(in, refused);
    if (!refused.empty()) return refused;
    std::vector<CompiledScript> out;
    for (const std::string& name : used) {
        if (script::tool_cancelled()) return std::vector{blocking("SCR.STAGE.CANCELLED", "The export was cancelled.")};
        Result<CompiledScript> script = build_script_program(in, name);
        if (script.has_value()) out.push_back(std::move(script.value()));
        else forward(script, refused, {});
    }
    if (!refused.empty()) return refused;
    return out;
}

std::vector<UncheckedPart> graph_unchecked_parts(const ScriptStageInput& in, const std::string& graph_name,
                                                 const script::AuthoredGraph& g, const script::GeneratedModule& module) {
    Result<keys::MapScopedKey> key = keys::map_scoped(in.map_name, graph_name);
    const std::optional<script::SaveLayout> layout =
        key.has_value() ? module_save_layout(in, g, key.value().name) : std::nullopt;
    return parts_of(in, graph_name, g, module, layout ? script::save_bound(*layout) : 0);
}

std::vector<UncheckedPart> unchecked_parts(const ScriptStageInput& in) {
    std::vector<UncheckedPart> out;
    if (in.document == nullptr || in.graphs == nullptr || in.catalog == nullptr) return out;
    std::vector<Diagnostic> refused;
    for (const std::string& name : attached_graphs(in, refused)) {
        const std::shared_ptr<const script::AuthoredGraph> graph = in.graphs->get(name);
        if (graph == nullptr) continue;
        Result<keys::MapScopedKey> key = keys::map_scoped(in.map_name, name);
        if (!key.has_value()) continue;
        Result<script::GeneratedModule> gen = script::generate(*graph, *in.catalog, *in.document, key.value().name, in.events, in.targets.get());
        if (!gen.has_value()) continue;
        const std::optional<script::SaveLayout> layout = module_save_layout(in, *graph, key.value().name);
        const u64 save_bound = layout ? script::save_bound(*layout) : 0;
        for (UncheckedPart& part : parts_of(in, name, *graph, gen.value(), save_bound)) out.push_back(std::move(part));
    }
    return out;
}

std::vector<std::string> script_report_lines(std::span<const CompiledScript> scripts) {
    std::vector<std::string> out;
    for (const CompiledScript& s : scripts) {
        out.push_back("scripts: " + s.graph + " tier=" + (s.unchecked.empty() ? "proven-parts" : "unchecked") +
                      " parts=" + std::to_string(s.unchecked.size()) + " save_bound=" + std::to_string(s.save_bound));
        for (const UncheckedPart& p : s.unchecked) {
            std::string line = "  unchecked: node " + std::to_string(p.node) + " (" + p.type + ") why=" + p.why;
            for (std::size_t i = 0; i < p.keys.size(); ++i) line += (i == 0 ? " keys=" : ",") + p.keys[i];
            out.push_back(std::move(line));
        }
    }
    return out;
}

Result<std::shared_future<script::ScriptDllCache::Built>> prebuild_script(const ScriptStageInput& in,
                                                                          const script::MsvcToolset& toolset,
                                                                          std::string_view graph) {
    if (in.document == nullptr || in.graphs == nullptr || in.catalog == nullptr) {
        return std::vector{blocking("SCR.STAGE.INPUT", "The script pre-build was run without a document, graphs or catalogue.")};
    }
    script::ScriptDllCache& cache = cache_of(in);
    Result<PreparedScript> prepared = prepare_script(in, toolset, cache, std::string(graph));
    if (!prepared.has_value()) {
        std::vector<Diagnostic> refused;
        forward(prepared, refused, {});
        return refused;
    }
    return cache.submit(prepared.value().key, std::move(prepared.value().tu));
}

Status verify_script_hosts(const model::Document& doc, const script::GraphStore* graphs, std::string_view map_name) {
    const std::optional<ActorId> root = script::level_root(doc);
    if (graphs == nullptr || !root) return Status{};
    const model::Actor* owner = model::find_actor(doc, *root);
    if (owner == nullptr) return Status{};
    std::set<std::string> on_owner;
    for (const script::Attached& a : script::attached_scripts(doc, *graphs, map_name)) {
        if (a.graph && a.actor == *root) on_owner.insert(*a.graph);
    }
    char nodeid[24];
    std::snprintf(nodeid, sizeof nodeid, "0x%016llX", static_cast<unsigned long long>(owner->nodeid));
    std::vector<Diagnostic> refused;
    for (const std::string& graph : on_owner) {
        refused.push_back(blocking("SCR.EXPORT.HOST_LEVEL_OWNER",
                                   "Script graph '" + graph + "' is attached to the level's owner object " + nodeid +
                                       ". The game never runs scripts on that object, so the graph would load and do nothing. "
                                       "Detach it and use \"Attach to level\", which puts it on the level's game-rules object.",
                                   nodeid));
    }
    return refused.empty() ? Status{} : Status(std::move(refused));
}

std::optional<std::string> crossed_override_row(const script::AuthoredGraph& g, script::VarKind row_kind, u64 row_id, u64 row_name) {
    if (row_id == 0) return std::nullopt;   // key-0 variables lead the chain in stock and in codegen alike
    const script::GraphVariable* named = nullptr;
    const script::GraphVariable* keyed = nullptr;
    for (const script::GraphVariable& v : g.variables) {
        if (v.kind != row_kind) continue;
        const u64 hash = v.hash != 0 ? v.hash : static_cast<u64>(rad_hash(v.name));
        if (hash == row_name) named = &v;
        if (v.id_key == row_id) keyed = &v;
    }
    if (named == nullptr || keyed == nullptr || named == keyed) return std::nullopt;
    return "a row names variable '" + named->name + "' but carries the id of variable '" + keyed->name +
           "', so which one the game sets would depend on the script's internal order";
}

Status verify_script_rows(const model::Document& doc, const script::GraphStore* graphs, std::string_view map_name) {
    if (graphs == nullptr) return Status{};
    static constexpr std::pair<std::string_view, script::VarKind> kTables[] = {
        {"actordata", script::VarKind::Actor}, {"intdata", script::VarKind::Int},     {"realdata", script::VarKind::Real},   {"real2data", script::VarKind::Real2},
        {"real3data", script::VarKind::Real3}, {"real4data", script::VarKind::Real4}, {"flagdata", script::VarKind::Flag},   {"stringdata", script::VarKind::String},
    };
    std::vector<Diagnostic> refused;
    for (const script::Attached& a : script::attached_scripts(doc, *graphs, map_name)) {
        if (!a.graph) continue;
        const std::shared_ptr<const script::AuthoredGraph> graph = graphs->get(*a.graph);
        const model::Actor* actor = model::find_actor(doc, a.actor);
        const model::ComponentInstance* row = actor != nullptr ? model::find_component(*actor, a.instance) : nullptr;
        if (graph == nullptr || row == nullptr) continue;
        for (const auto& [table, kind] : kTables) {
            const Result<model::NestedFieldRef> id = model::NestedAccess::resolve(row->system, table, "id");
            const Result<model::NestedFieldRef> name = model::NestedAccess::resolve(row->system, table, "name");
            if (!id.ok() || !name.ok()) {
                refused.push_back(blocking("SCR.EXPORT.VAR_ROWS", "This build cannot read the script table '" + std::string(table) +
                                                                      "', so script graph '" + *a.graph + "' was not exported.", *a.graph));
                return Status(std::move(refused));
            }
            const auto ids = model::NestedAccess::read(*row, id.value());
            const auto names = model::NestedAccess::read(*row, name.value());
            const auto bits = [](const model::FieldValue* v) -> u64 {
                if (v == nullptr) return 0;
                if (const auto* s = std::get_if<Symbol64>(&v->v)) return static_cast<u64>(*s);
                if (const auto* r = std::get_if<u64>(&v->v)) return *r;
                return 0;
            };
            for (std::size_t r = 0; r < ids.size() && r < names.size(); ++r) {
                if (const auto why = crossed_override_row(*graph, kind, bits(ids[r]), bits(names[r]))) {
                    refused.push_back(blocking("SCR.EXPORT.VAR_ID_CROSSED",
                                               "Script graph '" + *a.graph + "' on " + (actor->name.empty() ? "an object" : "'" + persistence::shown_actor_name(actor->name) + "'") +
                                                   ": " + *why + ". Give the row the variable's own id, or 0.",
                                               *a.graph));
                }
            }
        }
    }
    return refused.empty() ? Status{} : Status(std::move(refused));
}

std::vector<ScriptOfAnotherName> scripts_of_another_name(const model::Document& doc, const script::GraphStore& graphs, std::string_view map_name,
                                                         bool (*game_script)(u64 asset)) {
    std::map<Symbol64, std::vector<std::string>> by_row_name;
    for (const std::string& name : graphs.names()) {
        if (const std::shared_ptr<const script::AuthoredGraph> g = graphs.get(name)) by_row_name[script::graph_component_name(name, *g)].push_back(name);
    }
    std::vector<ScriptOfAnotherName> out;
    for (script::Attached& a : script::attached_scripts(doc, graphs, map_name)) {
        // A game script in a slot a graph also names (gamemode_script): a kit took the slot over, nothing was renamed.
        if (a.graph || (game_script != nullptr && game_script(a.asset))) continue;
        if (const auto it = by_row_name.find(a.instance); it != by_row_name.end()) out.push_back({std::move(a), it->second});
    }
    return out;
}

Status verify_script_map_name(const model::Document& doc, const script::GraphStore* graphs, std::string_view map_name, bool (*game_script)(u64 asset)) {
    if (graphs == nullptr) return Status{};
    std::vector<Diagnostic> refused;
    for (const ScriptOfAnotherName& lost : scripts_of_another_name(doc, *graphs, map_name, game_script)) {
        for (const std::string& name : lost.graphs) {
            refused.push_back(blocking("SCR.STAGE.MAP_RENAMED",
                                       "Script graph '" + name + "' belongs to another name of this map, so as '" + std::string(map_name) +
                                           "' the object would look for a script the map does not carry. Give the map the name '" +
                                           std::string(map_name) + "', or save it and open it again: the editor then links its scripts.",
                                       name));
        }
    }
    return refused.empty() ? Status{} : Status(std::move(refused));
}

Status verify_compiled_scripts(const ScriptStageInput& in, std::span<const CompiledScript> compiled) {
    if (in.document == nullptr || in.graphs == nullptr || in.catalog == nullptr) {
        return Status(std::vector{blocking("SCR.STAGE.INPUT", "The script check was run without a document, graphs or catalogue.")});
    }
    std::set<std::string> attached;
    for (const script::Attached& a : script::attached_scripts(*in.document, *in.graphs, in.map_name)) {
        if (a.graph) attached.insert(*a.graph);
    }
    std::vector<Diagnostic> refused;
    for (const std::string& name : attached) {
        Result<keys::MapScopedKey> key = keys::map_scoped(in.map_name, name);
        if (!key.has_value()) {
            forward(key, refused, name);
            continue;
        }
        const auto shipped = std::ranges::find(compiled, static_cast<u64>(key.value().hash), &CompiledScript::asset);
        if (shipped == compiled.end()) {
            refused.push_back(blocking("SCR.EXPORT.SCRIPT_MISSING",
                                       "Script graph '" + name + "' is attached in this map, and no compiled script was "
                                       "built for it, so the object would load nothing. Export again from the editor.",
                                       name));
            continue;
        }
        if (const auto no_source = script::ship_source_refusal(*in.graphs->get(name), in.targets.get(), name)) {
            refused.push_back(*no_source);
            continue;
        }
        Result<script::GeneratedModule> gen =
            script::generate(*in.graphs->get(name), *in.catalog, *in.document, key.value().name, in.events, in.targets.get());
        if (!gen.has_value()) {
            forward(gen, refused, name);
            continue;
        }
        bool current = false;
        if (shipped->program.empty()) {
            current = embedded_source_hash(shipped->dll) == script_source_hash(gen.value().cpp);
        } else {
            const Result<std::vector<u8>> program = script_program(gen.value(), *in.graphs->get(name), *in.catalog);
            current = program.has_value() && program.value() == shipped->program;
        }
        if (!current) {
            refused.push_back(blocking("SCR.EXPORT.SCRIPT_STALE",
                                       "Script graph '" + name + "' changed after its script was built, so the map "
                                       "would run an older version of it. Export again to build the current graph.",
                                       name));
        }
    }
    return refused.empty() ? Status{} : Status(std::move(refused));
}

}  // namespace echo
