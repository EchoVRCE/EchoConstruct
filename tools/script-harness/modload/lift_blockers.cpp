// mod_load --lift-blockers <corpus-dir> <catalog-dir> <exit-pins.tsv> <out.tsv> [--only <asset>] [--bodies] [--lift-off <kind,...>] [--node-types <out.tsv>] [--without <class,...> | --without-each-pass] [--same graphs|node-types]
//   [--rerender-off <kind> --expect-changed <asset,...>] [--lift-mutant store_full_xmm]
//
// Every reason each stock script's lift is not whole, not just the first: the lift runs past each
// stage that refuses (unrecognized bodies and unread listeners are noted, then left out) so the later
// stages still report. One row per script: `asset<TAB>blocker=count,...`, the blocker classes sorted;
// an empty list means the lift is whole. --bodies instead writes one row per unrecognized body and per
// body of a kind the editor may carry raw: `asset fn kind class references writes`, for ranking what blocks. Census only: a refused stage's later findings are what the
// lift would see with that stage's parts dropped, which is what each capability's unlock count needs.
#include "harness.hpp"

#include <echo/scripting/data_edges.hpp>
#include <echo/scripting/flow_facts.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <echo/scripting/graph_import.hpp>
#include <echo/scripting/helper_classes.hpp>
#include <echo/scripting/lift.hpp>
#include <echo/scripting/lift_facts.hpp>
#include <echo/scripting/lift_switches.hpp>
#include <echo/scripting/op_lift.hpp>
#include <echo/scripting/script_module.hpp>
#include <echo/scripting/stock_lift.hpp>
#include <echo/scripting/timeline_clips.hpp>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <string>

#include "../../../tests/scratch_guard.hpp"

namespace fs = std::filesystem;
namespace es = echo::script;

namespace {

bool g_print_reasons = false;   // --reasons: every raw node's importer sentences on stdout
bool g_node_types = false;      // --node-types: each imported graph's node-type multiset, for the re-render diff (4.8)
std::map<echo::u64, std::string> g_node_type_rows;

std::map<std::string, long> node_type_counts(std::string_view row) {
    std::map<std::string, long> counts;
    for (std::string_view rest = row; !rest.empty();) {
        const std::size_t comma = (std::min)(rest.find(','), rest.size());
        const std::string_view item = rest.substr(0, comma);
        if (const std::size_t eq = item.rfind('='); eq != std::string_view::npos)
            counts[std::string(item.substr(0, eq))] += std::strtol(std::string(item.substr(eq + 1)).c_str(), nullptr, 10);
        rest.remove_prefix((std::min)(comma + 1, rest.size()));
    }
    return counts;
}

std::string node_type_delta(std::string_view before, std::string_view after) {
    std::map<std::string, long> delta = node_type_counts(after);
    for (const auto& [type, n] : node_type_counts(before)) delta[type] -= n;
    std::string out;
    for (const auto& [type, n] : delta) {
        if (n != 0) out += (out.empty() ? "" : " ") + type + (n > 0 ? "+" : "") + std::to_string(n);
    }
    return out;
}
bool g_dump_graph = false;      // --graph: also the applied graph's nodes and edges
bool g_keep_import = false;     // --without: the last imported graph, kept for the comparison
std::string g_import_text, g_import_types;
std::map<echo::u64, std::set<std::string>> g_placeholder_helpers;   // asset -> helper classes left with no named cause
std::set<echo::u64> g_helper_assets;                                 // assets with at least one surviving helper node

std::string hex16(echo::u64 v) {
    char buf[17];
    std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(v));
    return buf;
}

std::string trimmed_class(std::string_view s, std::size_t cap = 70) {
    std::string out(s.substr(0, s.find_first_of("(;")));
    while (!out.empty() && (out.back() == ' ' || out.back() == ':' || out.back() == ',')) out.pop_back();
    if (out.size() > cap) out.resize(cap);
    for (char& c : out) {
        if (c == '\t' || c == '\n' || c == '\r' || c == ',' || c == '=') c = ' ';
    }
    return out;
}

// The class of one importer sentence: the node class it names, or the port it cannot carry.
std::string raw_reason_class(const std::string& why) {
    if (why.find("computed by an operator chain") != std::string::npos) return "RAW:operator-chain";
    if (const std::size_t a = why.find("is a '"); a != std::string::npos) {
        const std::size_t b = why.find('\'', a + 6);
        return "RAW:" + why.substr(a + 6, b - a - 6);
    }
    if (const std::size_t a = why.find("sets '"); a != std::string::npos) {
        const std::size_t b = why.find('\'', a + 6);
        return "RAW:sets " + why.substr(a + 6, b - a - 6);
    }
    std::string_view rest = why;
    if (rest.starts_with("0x")) rest.remove_prefix(std::min(rest.size(), rest.find(' ') + 1));
    if (rest.starts_with("(")) rest.remove_prefix(std::min(rest.size(), rest.find(") ") + 2));
    if (rest.starts_with("is a ")) return "RAW:class " + trimmed_class(rest.substr(5, rest.find(',') - 5));
    if (rest.starts_with("reads 0x")) return "RAW:reads a node that is not an editor node";
    if (rest.starts_with("-> '")) return "RAW:port " + trimmed_class(rest.substr(rest.find("' ") + 2));
    return "RAW:" + trimmed_class(rest);
}

std::map<std::string, std::size_t> blockers_of(std::vector<echo::u8> container, echo::u64 asset, const es::NodeCatalog& catalog) {
    std::map<std::string, std::size_t> out;
    auto opened = es::ScriptModule::open(std::move(container), es::hex64(asset));
    if (!opened.has_value()) {
        ++out["OPEN"];
        return out;
    }
    const es::ScriptModule& m = opened.value();
    es::FlowFacts flow = es::lift_flow_facts(m);
    std::set<std::string> unrecognized_ids;
    for (const std::string& fn : flow.nodes.unrecognized) {
        ++out["BODY:unrecognized"];
        unrecognized_ids.insert(fn.substr(fn.rfind('_') + 1));
        if (g_print_reasons) {
            const auto cls = m.node_classes().find(std::strtoull(fn.c_str() + fn.rfind('_') + 1, nullptr, 16));
            std::printf("UNRECOGNIZED %s %s %s\n", hex16(asset).c_str(), fn.c_str(),
                        cls == m.node_classes().end() ? "-" : cls->second.c_str());
        }
    }
    for (const std::string& r : flow.header.residue) ++out["ENTRY:" + trimmed_class(r)];
    for (const std::string& r : flow.table_residue) ++out["TABLE:" + trimmed_class(r)];
    for (const std::string& e : es::unmodelled_entries(m)) ++out["ENTRYCODE:" + trimmed_class(e)];
    flow.nodes.unrecognized.clear();
    flow.nodes.reason.clear();
    flow.header.residue.clear();
    flow.table_residue.clear();

    es::LiftFacts facts;
    facts.asset = hex16(asset);
    if (const auto exits = es::lift_next_node(m, facts); !exits.has_value()) {
        ++out["EXIT:" + trimmed_class(exits.diagnostics().front().message)];
        return out;
    }
    std::string why;
    const es::OperatorLift ops = es::lift_operators(m, catalog.expression_inputs());
    if (!es::add_data_facts(es::lift_data_edges(m), &ops, facts, why)) {
        ++out["DATA:" + trimmed_class(why)];
        return out;
    }
    // A SPAWN_WAIT that starts a timeline (execute_timeline_<id>) names no graph node: noted, dropped, applied again.
    std::set<std::string> dropped_ids;
    std::optional<es::TimelineLift> clips;
    std::optional<es::ScriptGraph> applied_graph;
    for (int attempt = 0; attempt < 256 && !applied_graph; ++attempt) {
        auto assembled = es::assemble_graph(facts);
        if (!assembled.has_value()) {
            ++out["ASSEMBLE:" + trimmed_class(assembled.diagnostics().front().message)];
            return out;
        }
        es::FlowApplied applied;
        if (es::apply_flow_facts(assembled.value(), flow, applied, why)) {
            applied_graph = std::move(assembled.value());
            break;
        }
        const std::size_t at = why.find("starts a thread at ");
        const std::size_t body = why.find("body execute_node_");
        if (at == std::string::npos || body == std::string::npos) {
            ++out["APPLY:" + trimmed_class(why.substr(0, why.find(" body ")))];
            return out;
        }
        const std::string target = hex16(std::strtoull(why.c_str() + at + 19, nullptr, 16)).substr(8);
        std::string holder = "no symbol";
        for (const auto& [name, rva] : m.symbols()) {
            if (name.ends_with("_" + target) || name.find("_" + target + "_") != std::string::npos) holder = name.substr(0, name.find(target));
        }
        if (holder == "execute_timeline_") {
            if (!clips) clips = es::lift_timeline_clips(m);
            const bool read = std::any_of(clips->clips.begin(), clips->clips.end(), [&](const es::TimelineClip& c) { return hex16(c.id).substr(8) == target; });
            ++out[read ? "TIMELINE:clip read, no editor form or codegen yet" : "TIMELINE:clip refused by lift_timeline_clips"];
        } else {
            ++out["APPLY:SPAWN_WAIT target " + holder];
        }
        const std::string fn = why.substr(body + 5, why.find(' ', body + 5) - body - 5);
        std::erase_if(flow.nodes.nodes, [&](const es::FlowNodeRow& r) { return r.fn == fn; });
        dropped_ids.insert(fn.substr(fn.rfind('_') + 1));
    }
    if (!applied_graph) {
        ++out["APPLY:too many"];
        return out;
    }
    es::ScriptGraph& g = *applied_graph;
    if (g_print_reasons) {
        for (const es::DerivedBinding& d : g.derived_bindings) {
            const std::string proc = "expression_" + hex16(d.dst.node.raw).substr(8) + "_" + d.dst.port;
            const auto unlifted = ops.unlifted.find(proc);
            std::printf("DERIVED %s %s %s %zu contributors%s%s\n", hex16(asset).c_str(), hex16(d.dst.node.raw).c_str(), d.dst.port.c_str(),
                        d.contributors.size(), unlifted == ops.unlifted.end() ? "" : " UNLIFTED: ",
                        unlifted == ops.unlifted.end() ? "" : unlifted->second.c_str());
        }
        for (const es::ExpressionRoot& r : g.expression_roots) {
            const auto unlifted = ops.unlifted.find(r.body);
            std::printf("ROOT %s %s %s %s%s%s\n", hex16(asset).c_str(), hex16(r.dst.node.raw).c_str(), r.dst.port.c_str(), r.body.c_str(),
                        unlifted == ops.unlifted.end() ? "" : " UNLIFTED: ", unlifted == ops.unlifted.end() ? "" : unlifted->second.c_str());
        }
        if (g_dump_graph) {
            for (const es::NodeInstance& n : g.nodes) {
                std::printf("NODE %s %s", hex16(n.id.raw).c_str(), n.type_class.c_str());
                for (const auto& [port, v] : n.port_values) std::printf(" %s=%s%llx", port.c_str(), v.is_rdata ? "r:" : "", static_cast<unsigned long long>(v.bits));
                std::printf("\n");
            }
            for (const es::ExecutionEdge& t : g.execution_edges) {
                std::printf("EXEC %s %u/%016llx -> %s\n", hex16(t.from.raw).c_str(), t.pin.ordinal,
                            static_cast<unsigned long long>(t.pin.name_hash), hex16(t.to.raw).c_str());
            }
            for (const es::VariablePortEdge& e : g.variable_port_edges) {
                std::printf("VARIN %s -> %s.%s\n", e.referent.name.c_str(), hex16(e.dst.node.raw).c_str(), e.dst.port.c_str());
            }
            for (const es::DataEdge& e : g.data_edges) {
                std::printf("DATA %s.%s -> %s.%s\n", hex16(e.src.node.raw).c_str(), e.src.port.c_str(), hex16(e.dst.node.raw).c_str(), e.dst.port.c_str());
            }
            for (const es::VariableWriteEdge& w : g.variable_writes) {
                std::printf("VARW %s %s <- %s %s\n", w.body.c_str(), w.referent.name.c_str(),
                            std::string(es::place_kind_name(w.source.kind)).c_str(), w.source.name.c_str());
            }
        }
    }
    es::fill_literal_pool(g, catalog.schema(), m);
    if (!clips) clips = es::lift_timeline_clips(m);
    for (const std::string& problem : es::carry_timeline_clips(g, *clips)) ++out["TIMELINE:" + trimmed_class(problem)];
    auto imported = es::import_stock_graph(g, catalog, "stock_" + hex16(asset));
    if (!imported.has_value()) {
        ++out["IMPORT:" + trimmed_class(imported.diagnostics().front().message)];
        return out;
    }
    for (const es::ImportRefusal& r : imported.value().refusals) ++out["REFUSE:" + r.code];
    const es::AuthoredGraph& ag = imported.value().graph;
    if (g_node_types || g_keep_import) {
        std::map<std::string, std::size_t> types;
        for (const es::GraphNode& n : ag.nodes) ++types[n.raw ? "RAW:" + n.raw->node.type_class : n.type];
        std::string row;
        for (const auto& [type, count] : types) row += (row.empty() ? "" : ",") + type + "=" + std::to_string(count);
        if (g_keep_import) {
            g_import_text = es::serialize(ag);
            g_import_types = row;
        }
        if (g_node_types) g_node_type_rows[asset] = std::move(row);
    }
    if (g_print_reasons) {
        for (const es::ImportRefusal& r : imported.value().refusals)
            if (r.node == 0) std::printf("REFUSAL %s %s: %s\n", hex16(asset).c_str(), r.code.c_str(), r.sentence.c_str());
        for (const auto& f : ag.raw_functions)
            std::printf("RAWFUNC %s %s '%s' accepted=%zu%s start=%s\n", hex16(asset).c_str(), hex16(f.name_hash).c_str(), f.display.c_str(),
                        f.accepted.size(), !f.accepted.empty() && f.accepted.front() == f.name_hash ? "" : " (not its own hash first)",
                        hex16(f.start_node.raw).c_str());
    }
    for (const es::GraphNode& n : ag.nodes) {
        if (!n.raw) continue;
        const std::string id = hex16(n.raw->node.id.raw);
        bool from_unrecognized = false;
        for (const std::string& u : unrecognized_ids) from_unrecognized |= id.find(u) != std::string::npos;
        for (const std::string& u : dropped_ids) from_unrecognized |= id.find(u) != std::string::npos;
        if (from_unrecognized) continue;
        if (n.raw->node.type_class.starts_with("UNEMITTED_")) {
            std::string unread_because;
            for (const es::FlowNodeRow& row : flow.nodes.nodes) {
                if (!row.fn.ends_with("_" + id.substr(id.find_first_not_of('0')))) continue;
                for (const auto& [key, value] : row.fields) {
                    if (key.ends_with("_why")) unread_because += " " + key + "=" + value.text();
                }
            }
            std::printf("UNEMITTED %s %s %s%s\n", hex16(asset).c_str(), n.raw->node.type_class.c_str(), id.c_str(), unread_because.c_str());
        }
        if (n.raw->reasons.empty()) ++out["RAW:?"];
        // A helper class keeps the importer's placeholder sentence; its census line names why it survived instead.
        // Class HELPER/<trimmed reason> (trimmed_class: cut at the first '(' or ';', capped at 70 characters), or
        // HELPER/none <CLASS> when nothing names a cause: taken from the catalogue entry, so no cap can hide a helper.
        const es::NodeTypeInfo* entry = catalog.find(n.raw->node.type_class);
        const bool helper = entry != nullptr && !entry->module_class.empty();
        const std::string placeholder = helper ? entry->name + ": " + entry->unsupported : std::string();
        const std::string cause = helper ? es::helper_survival_cause(facts, ops, n.raw->node.id, entry->friendly) : std::string();
        std::set<std::string> classes;
        for (const std::string& r : n.raw->reasons) {
            if (helper && r == placeholder) {
                g_helper_assets.insert(asset);
                if (cause.empty()) {
                    g_placeholder_helpers[asset].insert(entry->name);
                    classes.insert("HELPER/none " + entry->name);
                    if (g_print_reasons) std::printf("REASON %s %s %s: %s\n", hex16(asset).c_str(), id.c_str(), n.raw->node.type_class.c_str(), r.c_str());
                    continue;
                } else {
                    classes.insert("HELPER/" + trimmed_class(cause.substr(cause.find(": ") + 2)));
                    if (g_print_reasons) std::printf("CAUSE %s %s RAW:%s\n", hex16(asset).c_str(), id.c_str(), cause.c_str());
                    continue;
                }
            }
            classes.insert(raw_reason_class(r));
            if (g_print_reasons) std::printf("REASON %s %s %s: %s\n", hex16(asset).c_str(), id.c_str(), n.raw->node.type_class.c_str(), r.c_str());
        }
        for (const std::string& c : classes) ++out[c];
    }
    if (!ag.raw_functions.empty()) out["RAW_FUNCTION"] += ag.raw_functions.size();
    if (!ag.raw_variables.empty()) out["RAW_VARIABLE"] += ag.raw_variables.size();
    if (!ag.raw_edges.empty()) out["RAW_EDGE"] += ag.raw_edges.size();
    return out;
}

}  // namespace

std::string lift_blocker_list(std::vector<echo::u8> container, echo::u64 asset, const es::NodeCatalog& catalog) {
    std::string list;
    for (const auto& [what, n] : blockers_of(std::move(container), asset, catalog))
        list += (list.empty() ? "" : ",") + what + "=" + std::to_string(n);
    return list;
}

struct WithoutCounts {
    std::size_t holding = 0, compared = 0, one_side = 0, graphs_differ = 0, types_differ = 0;
    std::size_t differ(const std::string& same) const { return one_side + (same == "graphs" ? graphs_differ : types_differ); }
};

// Each script holding one of the classes is imported with both catalogues and the two graphs compared (the re-render
// diff of 4.8, in one run). imports_with keeps the full catalogue's imports across calls.
WithoutCounts compare_without(const std::map<echo::u64, fs::path>& containers, std::optional<echo::u64> only,
                              const es::NodeCatalog& with_rows, const es::NodeCatalog& without_rows,
                              const std::set<std::string>& without, const fs::path& out_tsv,
                              std::map<echo::u64, std::pair<std::string, std::string>>& imports_with) {
    const auto import_with = [](const fs::path& container, echo::u64 asset, const es::NodeCatalog& c) {
        g_import_text.clear();
        g_import_types.clear();
        blockers_of(read_bytes(container), asset, c);
        return std::pair{g_import_text, g_import_types};
    };
    WithoutCounts n;
    for (const auto& [asset, container] : containers) {
        if (only && asset != *only) continue;
        auto opened = es::ScriptModule::open(read_bytes(container), es::hex64(asset));
        if (!opened.has_value()) continue;
        bool holds = false;
        for (const auto& [id, cls] : opened.value().node_classes()) holds |= without.contains(cls);
        if (!holds) continue;
        ++n.holding;
        auto cached = imports_with.find(asset);
        if (cached == imports_with.end()) cached = imports_with.emplace(asset, import_with(container, asset, with_rows)).first;
        const auto& [text, types] = cached->second;
        const auto [text_without, types_without] = import_with(container, asset, without_rows);
        if (text.empty() && text_without.empty()) continue;
        if (text.empty() || text_without.empty()) {
            ++n.one_side;
            std::printf("DIFF %s imports only %s\n", hex16(asset).c_str(), text.empty() ? "without those rows" : "with those rows");
            continue;
        }
        ++n.compared;
        if (types != types_without) {
            ++n.types_differ;
            std::printf("DIFF %s node types: with %s; without %s\n", hex16(asset).c_str(), types.c_str(), types_without.c_str());
        }
        if (text != text_without) {
            ++n.graphs_differ;
            const fs::path dir = fs::absolute(out_tsv).parent_path();
            std::ofstream(dir / (hex16(asset) + ".with.graph"), std::ios::binary) << text;
            std::ofstream(dir / (hex16(asset) + ".without.graph"), std::ios::binary) << text_without;
            std::printf("DIFF %s graph text (both written beside %s)\n", hex16(asset).c_str(), out_tsv.string().c_str());
        }
    }
    return n;
}

int without_verdict(const std::string& names, const WithoutCounts& n, const std::string& same) {
    std::printf("WITHOUT %s: %zu scripts hold them, %zu import with both catalogues, %zu with one only; graphs differ in %zu, node types differ in %zu\n",
                names.c_str(), n.holding, n.compared, n.one_side, n.graphs_differ, n.types_differ);
    if (n.compared == 0) {
        std::printf("FAIL without.nothing: no script holding %s imports, so nothing was compared\n", names.c_str());
        return 1;
    }
    if (const std::size_t differ = n.differ(same); differ > 0) {
        std::printf("FAIL without.%s: %zu scripts import differently without the rows of %s\n", same.c_str(), differ, names.c_str());
        return 1;
    }
    std::printf("PASS without.%s\n", same.c_str());
    return 0;
}

bool write_catalog_without(const fs::path& catalog_dir, const std::set<std::string>& without, const fs::path& dir) {
    std::error_code ec;
    if (!echo::test::claim_scratch(dir, {catalog_dir})) return false;
    fs::copy(catalog_dir, dir, fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
    if (ec) {
        std::printf("FAIL --without: cannot copy %s: %s\n", catalog_dir.string().c_str(), ec.message().c_str());
        return false;
    }
    std::set<std::string> rows_seen;
    for (const char* table : {"HELPER_CLASSES.tsv", "HELPER_LEDGER.tsv"}) {
        const bool ledger = std::strcmp(table, "HELPER_LEDGER.tsv") == 0;
        std::ifstream in(catalog_dir / table, std::ios::binary);
        std::vector<std::string> kept, sealed_over;
        std::string line;
        bool header = false;
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            const std::string cls = line.substr(0, line.find('\t'));
            if (without.contains(cls)) {
                rows_seen.insert(cls);
                continue;
            }
            kept.push_back(line);
            if (line.empty() || line.starts_with('#')) continue;
            if (!header && line == es::kHelperLedgerHeader) header = true;
            else sealed_over.push_back(line);
        }
        // the kept verdicts are still the regenerated ones; the old seal over all of them would mark every one damaged
        const bool reseal = ledger && !es::lift_kind_off("without_ledger_reseal");
        std::string text;
        for (const std::string& k : kept) text += (reseal && k.starts_with("# seal ") ? "# seal " + es::ledger_seal(sealed_over) : k) + '\n';
        std::ofstream(dir / table, std::ios::binary) << text;
    }
    for (const std::string& cls : without) {
        if (!rows_seen.contains(cls)) {
            std::printf("FAIL --without: %s has no row in %s\n", cls.c_str(), (catalog_dir / "HELPER_CLASSES.tsv").string().c_str());
            return false;
        }
    }
    const auto is_sealed = [](const auto& l) { return l.ok() && l.diagnostics().empty() && l.value().sealed; };
    if (is_sealed(es::load_helper_ledger(catalog_dir)) && !is_sealed(es::load_helper_ledger(dir))) {
        std::printf("FAIL without.ledger_sealed: the ledger without the rows of those classes is not sealed, so every other verdict would read as damaged\n");
        return false;
    }
    return true;
}

// --without-each-pass: the class to leave out is chosen by a rule, not by name, so a lift change that makes one class's
// rows idle moves the choice on instead of disarming the must-fail: the first class (ledger order) with a Pass verdict in
// the sealed ledger whose rows change an import. None changing is its own failure, never the without.<same> one.
int run_without_each_pass(const fs::path& catalog_dir, const fs::path& exit_pins, const std::map<echo::u64, fs::path>& containers,
                          std::optional<echo::u64> only, const es::NodeCatalog& catalog, const std::string& same, const fs::path& out_tsv) {
    const auto ledger = es::load_helper_ledger(catalog_dir);
    if (!ledger.ok() || !ledger.value().sealed) {
        std::printf("FAIL without.each_pass: %s has no sealed ledger, so no class has a Pass verdict\n", catalog_dir.string().c_str());
        return 1;
    }
    std::vector<std::string> passing;
    for (const es::HelperVerdict& v : ledger.value().rows) {
        if (v.exec == es::HelperVerdictKind::Pass && v.structure == es::HelperVerdictKind::Pass && std::ranges::find(passing, v.cls) == passing.end())
            passing.push_back(v.cls);
    }
    const fs::path dir = fs::absolute(out_tsv).parent_path() / "catalog_without";
    std::map<echo::u64, std::pair<std::string, std::string>> imports_with;
    for (const std::string& cls : passing) {
        const std::set<std::string> one{cls};
        if (!write_catalog_without(catalog_dir, one, dir)) return 1;
        const auto loaded = es::NodeCatalog::load(dir, exit_pins);
        if (!loaded.ok()) {
            std::printf("FAIL --without: the catalogue without %s does not load: %s\n", cls.c_str(), loaded.diagnostics().front().message.c_str());
            return 1;
        }
        const WithoutCounts n = compare_without(containers, only, catalog, loaded.value(), one, out_tsv, imports_with);
        if (n.compared == 0 || n.differ(same) == 0) {
            std::printf("UNCHANGED %s: %zu scripts hold it, %zu compared\n", cls.c_str(), n.holding, n.compared);
            continue;
        }
        std::printf("CHOSEN %s: of the %zu classes with a Pass verdict, the first whose rows change an import\n", cls.c_str(), passing.size());
        return without_verdict(cls, n, same);
    }
    std::printf("FAIL without.each_pass: none of the %zu classes with a Pass verdict in the sealed ledger imports differently without its rows\n", passing.size());
    return 1;
}

int run_lift_blockers(int argc, char** argv) {
    if (argc < 6) {
        std::printf("usage: mod_load --lift-blockers <corpus-dir> <catalog-dir> <exit-pins.tsv> <out.tsv> [--only <asset>] [--symbols <text>] [--timelines] [--reasons] [--graph] [--expect-cause <asset,...>] [--expect-whole <asset,...>] [--node-types <out.tsv>] [--without <class,...> | --without-each-pass] [--same graphs|node-types] [--rerender-off <kind> --expect-changed <asset,...>] [--lift-mutant store_full_xmm]\n");
        return 2;
    }
    const fs::path corpus = argv[2], catalog_dir = argv[3], exit_pins = argv[4], out_tsv = argv[5];
    std::optional<echo::u64> only;
    std::string symbols;
    bool timelines = false, bodies = false;
    std::vector<std::string> lift_off;
    std::vector<echo::u64> expect_cause, expect_whole, expect_changed;
    std::string rerender_off;
    std::map<echo::u64, std::string> lists;
    fs::path node_types_tsv;
    std::set<std::string> without;
    bool without_each_pass = false;
    std::string same;
    for (int i = 6; i < argc; ++i) {
        if (std::strcmp(argv[i], "--only") == 0 && i + 1 < argc) {
            only = std::strtoull(argv[++i], nullptr, 16);
        } else if (std::strcmp(argv[i], "--symbols") == 0 && i + 1 < argc) {
            symbols = argv[++i];
        } else if (std::strcmp(argv[i], "--timelines") == 0) {
            timelines = true;
        } else if (std::strcmp(argv[i], "--bodies") == 0) {
            bodies = true;
        } else if (std::strcmp(argv[i], "--reasons") == 0) {
            g_print_reasons = true;
        } else if (std::strcmp(argv[i], "--graph") == 0) {
            g_print_reasons = g_dump_graph = true;
        } else if (std::strcmp(argv[i], "--without") == 0 && i + 1 < argc) {
            for (std::string_view rest = argv[++i]; !rest.empty();) {
                const std::size_t comma = (std::min)(rest.find(','), rest.size());
                if (comma > 0) without.emplace(rest.substr(0, comma));
                rest.remove_prefix((std::min)(comma + 1, rest.size()));
            }
        } else if (std::strcmp(argv[i], "--without-each-pass") == 0) {
            without_each_pass = true;
        } else if (std::strcmp(argv[i], "--same") == 0 && i + 1 < argc) {
            same = argv[++i];
        } else if (std::strcmp(argv[i], "--node-types") == 0 && i + 1 < argc) {
            g_node_types = true;
            node_types_tsv = argv[++i];
        } else if ((std::strcmp(argv[i], "--expect-cause") == 0 || std::strcmp(argv[i], "--expect-whole") == 0 ||
                    std::strcmp(argv[i], "--expect-changed") == 0) && i + 1 < argc) {
            std::vector<echo::u64>& into = std::strcmp(argv[i], "--expect-cause") == 0   ? expect_cause
                                           : std::strcmp(argv[i], "--expect-whole") == 0 ? expect_whole
                                                                                        : expect_changed;
            for (std::string_view rest = argv[++i]; !rest.empty();) {
                const std::size_t comma = (std::min)(rest.find(','), rest.size());
                if (comma > 0) into.push_back(std::strtoull(std::string(rest.substr(0, comma)).c_str(), nullptr, 16));
                rest.remove_prefix((std::min)(comma + 1, rest.size()));
            }
        } else if (std::strcmp(argv[i], "--rerender-off") == 0 && i + 1 < argc) {
            rerender_off = argv[++i];
            g_node_types = true;
        } else if (std::strcmp(argv[i], "--lift-mutant") == 0 && i + 1 < argc && std::strcmp(argv[i + 1], "store_full_xmm") == 0) {
            es::detail::g_mutant_store_full_xmm = true;
            ++i;
        } else if (std::strcmp(argv[i], "--lift-off") == 0 && i + 1 < argc) {
            for (std::string_view rest = argv[++i]; !rest.empty();) {
                const std::size_t comma = (std::min)(rest.find(','), rest.size());
                if (comma > 0) lift_off.emplace_back(rest.substr(0, comma));
                rest.remove_prefix((std::min)(comma + 1, rest.size()));
            }
        } else {
            std::printf("unknown or incomplete option: %s\n", argv[i]);
            return 2;
        }
    }
    if (const std::vector<std::string> unknown = es::set_lift_kinds_off(lift_off); !unknown.empty()) {
        std::printf("--lift-off: no switch named %s\n", unknown.front().c_str());
        return 2;
    }
    const auto catalog = es::NodeCatalog::load(catalog_dir, exit_pins);
    if (!catalog.ok()) {
        std::printf("FAIL the node catalogue does not load: %s\n", catalog.diagnostics().front().message.c_str());
        return 1;
    }
    const bool comparing = !without.empty() || without_each_pass;
    if (comparing == same.empty() || (!same.empty() && same != "graphs" && same != "node-types") || (!without.empty() && without_each_pass)) {
        std::printf("--without <class,...> or --without-each-pass goes with --same graphs|node-types\n");
        return 2;
    }
    // --without: the same catalogue with those classes' rows (and their verdicts) left out
    g_keep_import = comparing;
    std::optional<es::NodeCatalog> catalog_without;
    if (!without.empty()) {
        const fs::path dir = fs::absolute(out_tsv).parent_path() / "catalog_without";
        if (!write_catalog_without(catalog_dir, without, dir)) return 1;
        auto loaded = es::NodeCatalog::load(dir, exit_pins);
        if (!loaded.ok()) {
            std::printf("FAIL --without: the catalogue without those rows does not load: %s\n", loaded.diagnostics().front().message.c_str());
            return 1;
        }
        catalog_without = std::move(loaded.value());
    }
    const std::map<echo::u64, fs::path> containers = index_containers(corpus / "StreamingScriptWin10");
    if (containers.empty()) {
        std::printf("FAIL no script containers under %s\n", (corpus / "StreamingScriptWin10").string().c_str());
        return 1;
    }
    std::ofstream out(out_tsv, std::ios::binary);
    out << "asset\tblockers\n";
    if (without_each_pass) return run_without_each_pass(catalog_dir, exit_pins, containers, only, catalog.value(), same, out_tsv);
    if (catalog_without) {
        std::string names;
        for (const std::string& cls : without) names += (names.empty() ? "" : ",") + cls;
        std::map<echo::u64, std::pair<std::string, std::string>> imports_with;
        return without_verdict(names, compare_without(containers, only, catalog.value(), *catalog_without, without, out_tsv, imports_with), same);
    }
    std::size_t whole = 0, rows = 0;
    std::size_t clips = 0, refused = 0, curves = 0;
    std::map<std::string, std::size_t> refusals;
    for (const auto& [asset, container] : containers) {
        if (only && asset != *only) continue;
        // --timelines: every clip lift_timeline_clips reads, one row per clip, curve and refusal.
        if (timelines) {
            auto opened = es::ScriptModule::open(read_bytes(container), es::hex64(asset));
            if (!opened.has_value()) continue;
            const es::TimelineLift lift = es::lift_timeline_clips(opened.value());
            for (const std::string& row : es::timeline_clip_rows(lift)) out << hex16(asset) << '\t' << row << '\n';
            clips += lift.clips.size();
            refused += lift.refused.size();
            for (const auto& c : lift.clips) curves += c.curves.size();
            for (const auto& [proc, why] : lift.refused) {
                const std::size_t cut = why.find(' ');
                ++refusals[cut == std::string::npos ? why : why.substr(cut + 1, 60)];
            }
            continue;
        }
        // --symbols: the procedures whose name holds the text, with their RVAs, and the module's DLL
        // written beside out.tsv for a disassembler.
        if (!symbols.empty()) {
            auto opened = es::ScriptModule::open(read_bytes(container), es::hex64(asset));
            if (!opened.has_value()) continue;
            const auto dll = opened.value().dll();
            std::ofstream(out_tsv.parent_path() / (hex16(asset) + ".dll"), std::ios::binary)
                .write(reinterpret_cast<const char*>(dll.data()), static_cast<std::streamsize>(dll.size()));
            for (const auto& [name, rva] : opened.value().symbols()) {
                if (name.find(symbols) != std::string::npos) std::printf("SYM %s %x %s\n", hex16(asset).c_str(), static_cast<unsigned>(rva), std::string(name).c_str());
            }
            continue;
        }
        if (bodies) {
            auto opened = es::ScriptModule::open(read_bytes(container), es::hex64(asset));
            if (!opened.has_value()) continue;
            const es::ScriptModule& m = opened.value();
            const es::FlowFacts flow = es::lift_flow_facts(m);
            const es::DataEdgeLift edges = es::lift_data_edges(m);
            const auto row = [&](const std::string& fn, const std::string& kind, const es::FlowNodeRow* facts = nullptr) {
                const std::uint64_t id = std::strtoull(fn.c_str() + fn.rfind('_') + 1, nullptr, 16);
                const auto cls = m.node_classes().find(id);
                out << hex16(asset) << '\t' << fn << '\t' << kind << '\t' << (cls == m.node_classes().end() ? "-" : cls->second) << '\t';
                for (const std::string& s : es::body_references(m, fn)) out << s << ' ';
                out << '\t';
                for (const es::VariableWriteRow& w : edges.variable_writes) {
                    if (w.proc == fn) out << w.var << '=' << w.source << ' ';
                }
                out << '\t';
                if (facts != nullptr) {
                    for (const auto& [field, value] : facts->fields) out << field << '=' << value << ' ';
                }
                out << '\n';
            };
            for (const std::string& fn : flow.nodes.unrecognized) row(fn, "UNRECOGNIZED");
            for (const es::FlowNodeRow& r : flow.nodes.nodes) {
                if (r.kind == "EXPR_DEP" || r.kind == "FUNCTION_OUTPUT" || r.kind == "SPAWN" || r.kind == "TIMED" || r.kind == "FUNCALL") row(r.fn, r.kind, &r);
            }
            continue;
        }
        const std::string list = lift_blocker_list(read_bytes(container), asset, catalog.value());
        out << hex16(asset) << '\t' << list << '\n';
        whole += list.empty();
        lists[asset] = list;
        ++rows;
    }
    if (timelines) {
        std::printf("TIMELINES: %zu clips read (%zu curves), %zu refused\n", clips, curves, refused);
        for (const auto& [why, n] : refusals) std::printf("  %5zu  %s\n", n, why.c_str());
        return out ? 0 : 1;
    }
    std::printf("LIFT-BLOCKERS: %zu scripts, %zu with no blocker\n", rows, whole);
    if (!node_types_tsv.empty()) {
        std::ofstream types(node_types_tsv, std::ios::binary);
        types << "asset\tnode_types\n";
        for (const auto& [asset, row] : g_node_type_rows) types << hex16(asset) << '\t' << row << '\n';
        if (!types) {
            std::printf("FAIL --node-types: cannot write %s\n", node_types_tsv.string().c_str());
            return 1;
        }
        std::printf("NODE-TYPES: %zu imported graphs written to %s\n", g_node_type_rows.size(), node_types_tsv.string().c_str());
    }
    // --expect-cause: every helper node of these scripts must carry a named cause (census attribution).
    bool attributed = true;
    for (const echo::u64 asset : expect_cause) {
        if (!g_helper_assets.contains(asset)) {
            std::printf("FAIL attrib.line: %s has no surviving helper node to attribute\n", hex16(asset).substr(0, 8).c_str());
            attributed = false;
        }
        for (const std::string& cls : g_placeholder_helpers[asset]) {
            std::printf("FAIL attrib.line: %s names 'helper class %s' instead of its cause\n", hex16(asset).substr(0, 8).c_str(), cls.c_str());
            attributed = false;
        }
    }
    // --expect-whole: these scripts must lift with no blocker at all
    for (const echo::u64 asset : expect_whole) {
        const auto got = lists.find(asset);
        if (got == lists.end()) {
            std::printf("FAIL lifted: %s was not lifted\n", hex16(asset).substr(0, 8).c_str());
            attributed = false;
        } else if (!got->second.empty()) {
            std::printf("FAIL lifted: %s keeps blockers: %s\n", hex16(asset).substr(0, 8).c_str(), got->second.substr(0, 300).c_str());
            attributed = false;
        } else {
            std::printf("WHOLE %s\n", hex16(asset).substr(0, 8).c_str());
        }
    }
    // --rerender-off (design 4.8): every script imported again with that switch off. The scripts whose imported
    // node-type multiset changes must be exactly --expect-changed.
    if (!rerender_off.empty()) {
        std::map<echo::u64, std::string> on_types;
        on_types.swap(g_node_type_rows);
        std::vector<std::string> off = lift_off;
        off.push_back(rerender_off);
        if (const std::vector<std::string> unknown = es::set_lift_kinds_off(off); !unknown.empty()) {
            std::printf("--rerender-off: no switch named %s\n", unknown.front().c_str());
            return 2;
        }
        for (const auto& [asset, list] : lists) (void)lift_blocker_list(read_bytes(containers.at(asset)), asset, catalog.value());
        es::set_lift_kinds_off(lift_off);
        std::set<echo::u64> changed;
        for (const auto& [asset, row] : on_types) {
            const auto at = g_node_type_rows.find(asset);
            if (at == g_node_type_rows.end() || at->second != row) changed.insert(asset);
        }
        for (const auto& [asset, row] : g_node_type_rows) {
            if (!on_types.contains(asset)) changed.insert(asset);
        }
        for (const echo::u64 asset : changed) {
            const auto before = g_node_type_rows.find(asset);
            const auto after = on_types.find(asset);
            std::printf("RERENDER %s %s%s%s\n", hex16(asset).c_str(),
                        node_type_delta(before == g_node_type_rows.end() ? "" : before->second, after == on_types.end() ? "" : after->second).c_str(),
                        before == g_node_type_rows.end() ? " (imports only with the switch on)" : "",
                        after == on_types.end() ? " (imports only with the switch off)" : "");
        }
        const std::set<echo::u64> expected(expect_changed.begin(), expect_changed.end());
        for (const echo::u64 asset : expected) {
            if (!changed.contains(asset)) {
                std::printf("FAIL rerender: %s keeps its imported node types with %s off\n", hex16(asset).c_str(), rerender_off.c_str());
                attributed = false;
            }
        }
        for (const echo::u64 asset : changed) {
            if (!expected.contains(asset)) {
                std::printf("FAIL rerender: %s changes its imported node types with %s off but is not expected to\n", hex16(asset).c_str(),
                            rerender_off.c_str());
                attributed = false;
            }
        }
        std::printf("RERENDER: %zu of %zu imported graphs change with %s off\n", changed.size(), on_types.size(), rerender_off.c_str());
    }
    return out && attributed ? 0 : 1;
}
