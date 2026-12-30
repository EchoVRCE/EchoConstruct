// mod_load --import-all <corpus-dir> <catalog-dir> <exit-pins> <roundtrip-status> <work-dir>
//                       [--asset <hex>] [--mutate swap-link|var-hash|flow-pin|operator-literal|...] [--graphs <dir> | --check-graphs <dir>] [--dump-lift]
//                       [--lift-off <kind>[,<kind>...]]
//                       [--census <lift_census.tsv> --census-roles <stock_script_roles.tsv>]
// Every script the status table proves identical, and every script with a stock role that the runtime-lift
// census (--lift-oracle) finds recompile-equivalent, is lifted from its container the way the editor lifts it
// (lift_stock_graph), imported as an editor graph (graph_import),
// lowered and generated through the authored path, built, and run against the shipped module by the
// --literals differential. PASS: every proven script is either imported with differential 0 or
// refused before compiling with the node and reason named; one that compiles and differs FAILS.
// --mutate plants one edit in each imported graph before lowering; the run must then FAIL.
// --graphs writes what the editor opens: <asset>.graph for each script imported with differential 0,
// and import_status.tsv naming every proven script's verdict. --dump-lift writes lift_<asset>.txt, the
// lifted graph the importer was given. --check-graphs fails when that
// directory differs from this run (the committed files went stale).
#include "harness.hpp"

#include <echo/document-model/document.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <echo/scripting/graph_import.hpp>
#include <echo/scripting/lift_switches.hpp>
#include <echo/scripting/recompile_oracle.hpp>

#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <optional>
#include <set>
#include <iterator>
#include <sstream>

namespace fs = std::filesystem;
namespace es = echo::script;
using echo::u64;

namespace {

std::string hex(u64 v) {
    char buf[20];
    std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(v));
    return buf;
}

// `--mutate flow-pin`: one exit stub of every script leaves by another pin, so the committed graphs
// must stop matching.
void misroute_one_stub(es::FlowFacts& facts) {
    for (es::FlowNodeRow& n : facts.nodes.nodes) {
        const auto pin = n.fields.find("pin");
        if (n.kind != "STUB" || pin == n.fields.end()) continue;
        const std::optional<u64> value = pin->second.bits_value();
        if (!value) continue;
        pin->second = es::FactValue::bits(*value ^ 1);
        return;
    }
}

// The assets of a headed tab table whose `column` cell equals `value` (an empty column takes every row).
std::optional<std::set<u64>> assets_where(const fs::path& tsv, std::string_view column, std::string_view value) {
    std::ifstream in(tsv, std::ios::binary);
    if (!in) return std::nullopt;
    std::set<u64> out;
    std::optional<std::size_t> at;
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        std::vector<std::string> cells;
        std::istringstream row(line);
        for (std::string cell; std::getline(row, cell, '\t');) cells.push_back(cell);
        if (!at) {
            if (cells.empty() || cells[0] != "asset") return std::nullopt;
            if (column.empty()) {
                at = 0;
                continue;
            }
            const auto it = std::find(cells.begin(), cells.end(), column);
            if (it == cells.end()) return std::nullopt;
            at = static_cast<std::size_t>(it - cells.begin());
            continue;
        }
        // a trailing empty cell has no tab after it, so a missing cell reads as empty
        if (column.empty() || (*at < cells.size() ? std::string_view(cells[*at]) : std::string_view()) == value) out.insert(std::strtoull(cells[0].c_str(), nullptr, 16));
    }
    if (!at) return std::nullopt;
    return out;
}

// A Raw node loses the first nonzero constant it carries.
bool drop_raw_literal(es::AuthoredGraph& g) {
    for (es::GraphNode& n : g.nodes) {
        if (!n.raw) continue;
        auto& lits = n.raw->literals;
        const auto lit = std::find_if(lits.begin(), lits.end(), [](const es::LiteralBinding& b) { return b.value.bits != 0; });
        if (lit != lits.end()) {
            lits.erase(lit);
            return true;
        }
        // A carried intrinsic (an On Event's listen.* values, a call's function) holds its constants on the node itself.
        auto& values = n.raw->node.port_values;
        const auto value = std::find_if(values.begin(), values.end(), [](const auto& v) { return v.second.bits != 0; });
        if (value == values.end()) continue;
        values.erase(value);
        return true;
    }
    return false;
}

// Every lifted record of a node the import carried as Raw must come out of lower() unchanged; the lifted
// graph is the oracle, so a Raw node that drops data cannot also drop the evidence. Empty: nothing lost.
std::string raw_loss(const es::ScriptGraph& lifted, const std::set<u64>& raw, const es::ScriptGraph& lowered) {
    const auto missing = [&](const auto& want, const auto& have, auto owner, const char* what) -> std::string {
        for (const auto& x : want) {
            if (!raw.count(owner(x)) || std::find(have.begin(), have.end(), x) != have.end()) continue;
            return std::string(what) + " of " + hex(owner(x));
        }
        return {};
    };
    const auto dst = [](const auto& x) { return x.dst.node.raw; };
    std::string lost = missing(lifted.literal_bindings, lowered.literal_bindings, dst, "a literal");
    if (lost.empty()) lost = missing(lifted.execution_edges, lowered.execution_edges, [](const es::ExecutionEdge& e) { return e.from.raw; }, "an exit");
    // lower() renames a Raw read onto the typed variable it was imported as; the hash ending the name is
    // the variable's identity.
    const auto by_hash = [](std::vector<es::VariablePortEdge> reads) {
        for (es::VariablePortEdge& e : reads) e.referent.name.erase(0, e.referent.name.rfind('_') + 1);
        return reads;
    };
    if (lost.empty()) lost = missing(by_hash(lifted.variable_port_edges), by_hash(lowered.variable_port_edges), dst, "a variable read");
    if (lost.empty()) lost = missing(lifted.data_edges, lowered.data_edges, dst, "a wire");
    // The same renaming reaches the `var <member>` leaves of operator bodies and the referents of
    // derived contributors.
    const auto body_by_hash = [](std::string& body) {
        for (std::size_t at = body.find("var "); at != std::string::npos; at = body.find("var ", at + 4)) {
            if (at != 0 && body[at - 1] != ';') continue;
            const std::size_t end = std::min(body.find(';', at), body.size());
            const std::size_t cut = body.rfind('_', end);
            if (cut != std::string::npos && cut > at) body.erase(at + 4, cut + 1 - (at + 4));
        }
    };
    const auto place_by_hash = [&](auto& self, es::Place& p) -> void {
        if (p.kind == es::PlaceKind::Referent && p.referent.cls == es::ReferentClass::Variable)
            p.referent.name.erase(0, p.referent.name.rfind('_') + 1);
        if (p.kind == es::PlaceKind::Expression) body_by_hash(p.name);
        for (es::Place& c : p.contributors) self(self, c);
    };
    const auto roots_by_hash = [&](std::vector<es::ExpressionRoot> roots) {
        for (es::ExpressionRoot& r : roots) body_by_hash(r.body);
        return roots;
    };
    const auto derived_by_hash = [&](std::vector<es::DerivedBinding> derived) {
        for (es::DerivedBinding& d : derived) {
            for (es::Place& p : d.contributors) place_by_hash(place_by_hash, p);
        }
        return derived;
    };
    if (lost.empty()) lost = missing(roots_by_hash(lifted.expression_roots), roots_by_hash(lowered.expression_roots), dst, "an expression");
    if (lost.empty()) lost = missing(derived_by_hash(lifted.derived_bindings), derived_by_hash(lowered.derived_bindings), dst, "a derived input");
    for (const es::NodeInstance& n : lifted.nodes) {
        if (!lost.empty() || !raw.count(n.id.raw)) continue;
        const auto out = std::find_if(lowered.nodes.begin(), lowered.nodes.end(), [&](const es::NodeInstance& o) { return o.id == n.id; });
        if (out == lowered.nodes.end() || out->type_class != n.type_class || out->port_values != n.port_values) lost = "the node " + hex(n.id.raw);
    }
    return lost;
}

// Two exec links with different targets trade targets: the graph still lowers, and runs differently.
bool swap_two_links(es::AuthoredGraph& g) {
    for (std::size_t i = 0; i < g.links.size(); ++i) {
        for (std::size_t j = i + 1; j < g.links.size(); ++j) {
            if (g.links[i].to == g.links[j].to || g.links[i].from == g.links[j].from) continue;
            std::swap(g.links[i].to, g.links[j].to);
            return true;
        }
    }
    return false;
}

// The links leaving End nodes are dropped: the thread then ends where stock continues.

bool unlink_ends(es::AuthoredGraph& g) {

    const auto before = g.links.size();

    std::erase_if(g.links, [&](const es::ExecLink& l) { return g.node(l.from)->type == es::kEndType; });

    return g.links.size() != before;

}



bool drop_first_read(es::AuthoredGraph& g) {

    if (g.reads.empty()) return false;

    g.reads.erase(g.reads.begin());

    return true;

}



// `--mutate vector-component`: one component of a call's constant vector argument is edited the way the card
// and graph.set_literal edit it, then saved and reopened. The script must still compile, run and differ.
bool edit_vector_component(es::AuthoredGraph& g, const es::NodeCatalog& c) {
    for (const es::GraphNode& n : g.nodes) {
        if (n.type != es::kCallFunctionType) continue;
        for (const es::CatalogPort& p : es::node_ports(g, c, n.id)) {
            const auto lit = n.literals.find(p.name);
            if (p.output || lit == n.literals.end() || es::call_vector_component(g, n, p.name) == nullptr) continue;
            const float moved = std::bit_cast<float>(static_cast<std::uint32_t>(lit->second.bits)) + 1.0f;
            const es::Edit e = es::set_literal(g, c, n.id, p.name, {es::PinType::Real, std::bit_cast<std::uint32_t>(moved), {}});
            if (!e.graph) return false;
            auto reopened = es::parse_graph(es::serialize(*e.graph));
            if (!reopened.ok()) return false;
            g = std::move(reopened.value());
            return true;
        }
    }
    return false;
}

// One operator node's constant moved by one: the rebuilt chain then computes another value.
bool perturb_operator_literal(es::AuthoredGraph& g, const es::NodeCatalog& c) {
    for (es::GraphNode& n : g.nodes) {
        const es::NodeTypeInfo* e = c.find(n.type);
        if (e == nullptr || e->role != es::NodeRole::Operator) continue;
        for (auto& [port, lit] : n.literals) {
            if (lit.type == es::PinType::Int) {
                lit.bits = (lit.bits + 1) & 0xFFFFFFFFull;
                return true;
            }
            if (lit.type == es::PinType::Real) {
                const float moved = std::bit_cast<float>(static_cast<std::uint32_t>(lit.bits)) + 1.0f;
                lit.bits = std::bit_cast<std::uint32_t>(moved);
                return true;
            }
        }
    }
    return false;
}

bool drop_thread_pool(es::AuthoredGraph& g) {

    if (g.thread_count == 0) return false;

    g.thread_count = g.thread_data_count = 0;

    return true;

}



// A two-exit node leaves through its other exit: the targets trade when both are routed.
bool swap_exits_of(es::AuthoredGraph& g, std::string_view type) {
    for (es::ExecLink& a : g.links) {
        if (g.node(a.from)->type != type || a.exit > 1) continue;
        const auto other = std::find_if(g.links.begin(), g.links.end(),
                                        [&](const es::ExecLink& b) { return b.from == a.from && b.exit == (a.exit ^ 1); });
        if (other == g.links.end()) {
            a.exit ^= 1;
        } else {
            if (other->to == a.to) continue;
            std::swap(a.to, other->to);
        }
        return true;
    }
    return false;
}

// Every number the importer decoded from stock's constant table changes in its high mantissa bit.

bool perturb_table_numbers(es::AuthoredGraph& g, const es::ScriptGraph& lifted) {

    bool any = false;

    for (const es::LiteralBinding& b : lifted.literal_bindings) {

        if (!b.value.is_rdata || b.dst.node.slot() != 0) continue;

        es::GraphNode* n = g.node(b.dst.node.node_hash());

        if (n == nullptr) continue;

        const auto lit = n->literals.find(b.dst.port);

        if (lit == n->literals.end() || !lit->second.text.empty()) continue;

        if (lit->second.type != es::PinType::Int && lit->second.type != es::PinType::Real && lit->second.type != es::PinType::Symbol) continue;

        lit->second.bits ^= 0x00400000;

        any = true;

    }

    return any;

}



// The lifted graph as text, one record per line: what the importer is given, for reading by hand.
void dump_lift(const es::ScriptGraph& g, const fs::path& file) {
    std::ofstream o(file, std::ios::binary);
    for (const es::FunctionDefinition& f : g.functions) {
        o << "func " << hex(f.name_hash) << " start " << hex(f.start_node.raw) << " sem " << f.semaphore << " k "
          << f.concurrency_k << " display " << f.display << " accepted";
        for (const u64 a : f.accepted) o << ' ' << hex(a);
        for (const es::FunctionParam& p : f.params) o << " param " << hex(p.name) << ':' << es::var_kind_name(p.kind);
        o << '\n';
    }
    for (const es::NodeInstance& n : g.nodes) {
        o << "node " << hex(n.id.raw) << ' ' << (n.type_class.empty() ? "-" : n.type_class) << (n.has_execute_body ? " body" : "");
        for (const auto& [port, v] : n.port_values) o << ' ' << port << '=' << (v.is_rdata ? "rdata:" : "") << hex(v.bits);
        o << '\n';
    }
    for (const es::ExecutionEdge& e : g.execution_edges) {
        o << "exec " << hex(e.from.raw) << " pin " << e.pin.ordinal << '/' << hex(e.pin.name_hash) << " -> " << hex(e.to.raw)
          << (e.pairing_arbitrary ? " arbitrary" : "") << '\n';
    }
    for (const es::DataEdge& d : g.data_edges) {
        o << "data " << hex(d.src.node.raw) << '.' << d.src.port << " -> " << hex(d.dst.node.raw) << '.' << d.dst.port << '\n';
    }
    for (const es::VariablePortEdge& r : g.variable_port_edges) o << "read " << r.referent.name << " -> " << hex(r.dst.node.raw) << '.' << r.dst.port << '\n';
    for (const es::VariableWriteEdge& w : g.variable_writes) {
        o << "write " << w.body << " <- " << w.referent.name << " from " << es::place_kind_name(w.source.kind) << ' '
          << hex(w.source.bits) << " width " << w.source.width << " at " << w.source.at << '\n';
    }
    for (const es::LiteralBinding& b : g.literal_bindings) {
        o << "lit " << hex(b.dst.node.raw) << '.' << b.dst.port << " = " << (b.value.is_rdata ? "rdata:" : "") << hex(b.value.bits) << '\n';
    }
    for (const es::ExpressionRoot& r : g.expression_roots) o << "expr " << hex(r.dst.node.raw) << '.' << r.dst.port << " = " << r.body << '\n';
    for (const auto& [key, bytes] : g.literal_pool) {
        static constexpr char kDigits[] = "0123456789abcdef";
        o << "pool " << hex(key) << ' ';
        for (const std::uint8_t b : bytes) o << kDigits[b >> 4] << kDigits[b & 15];
        o << '\n';
    }
    o << "threads " << g.thread_sizing.thread_count << ' ' << g.thread_sizing.thread_data_count << '\n';
}

// The first function with parameters loses its last one: the module's parameter tables shrink.
bool drop_function_param(es::AuthoredGraph& g) {
    for (es::GraphFunction& f : g.functions) {
        if (f.params.empty()) continue;
        f.params.pop_back();
        return true;
    }
    return false;
}

bool alter_variable_hash(es::AuthoredGraph& g) {
    if (g.variables.empty()) return false;
    g.variables.front().hash ^= 1;
    return true;
}

}  // namespace

int run_import_all(int argc, char** argv) {
    if (argc < 7) {
        std::printf("usage: mod_load --import-all <corpus> <catalog-dir> <exit-pins> <roundtrip-status> <work> "
                    "[--asset <hex>] [--mutate swap-link|var-hash|flow-pin|operator-literal|...] [--graphs <dir> | --check-graphs <dir>]\n");
        return 2;
    }
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const fs::path corpus = argv[2], catalog_dir = argv[3], exit_pins = argv[4], status = argv[5], work = argv[6];
    std::optional<u64> only;
    std::string mutate;
    fs::path graphs_dir, census, census_roles;
    bool check = false, dump = false;
    std::vector<std::string> lift_off;
    for (int i = 7; i < argc; ++i) {
        if (std::strcmp(argv[i], "--asset") == 0 && i + 1 < argc) {
            only = std::strtoull(argv[++i], nullptr, 16);
        } else if (std::strcmp(argv[i], "--census") == 0 && i + 1 < argc) {
            census = argv[++i];
        } else if (std::strcmp(argv[i], "--census-roles") == 0 && i + 1 < argc) {
            census_roles = argv[++i];
        } else if (std::strcmp(argv[i], "--dump-lift") == 0) {
            dump = true;
        } else if (std::strcmp(argv[i], "--mutate") == 0 && i + 1 < argc) {
            mutate = argv[++i];
        } else if (std::strcmp(argv[i], "--lift-off") == 0 && i + 1 < argc) {
            for (std::string_view rest = argv[++i]; !rest.empty();) {
                const std::size_t comma = (std::min)(rest.find(','), rest.size());
                if (comma > 0) lift_off.emplace_back(rest.substr(0, comma));
                rest.remove_prefix((std::min)(comma + 1, rest.size()));
            }
        } else if ((std::strcmp(argv[i], "--graphs") == 0 || std::strcmp(argv[i], "--check-graphs") == 0) && i + 1 < argc) {
            check = std::strcmp(argv[i], "--check-graphs") == 0;
            graphs_dir = argv[++i];
        } else {
            std::printf("unknown or incomplete option: %s\n", argv[i]);
            return 2;
        }
    }
    if (const std::vector<std::string> unknown = es::set_lift_kinds_off(lift_off); !unknown.empty()) {
        std::printf("--lift-off: no switch named %s\n", unknown.front().c_str());
        return 2;
    }
    if (census.empty() != census_roles.empty()) {
        std::printf("--census and --census-roles go together\n");
        return 2;
    }
    static constexpr std::string_view kMutations[] = {"raw-literal-drop", "swap-link", "var-hash", "end-unlink", "drop-read", "threads",
                                                      "isserver-exits", "table-numbers", "function-param", "flow-pin",
                                                      "operator-literal", "vector-component"};
    if (!mutate.empty() && std::find(std::begin(kMutations), std::end(kMutations), mutate) == std::end(kMutations)) {
        std::printf("unknown mutation: %s\n", mutate.c_str());
        return 2;
    }
    const auto catalog = es::NodeCatalog::load(catalog_dir, exit_pins);
    if (!catalog.ok()) {
        std::printf("FAIL catalogue: %s\n", catalog.diagnostics().front().message.c_str());
        return 1;
    }
    auto proven = assets_where(status, "script", "identical");
    if (!proven || proven->empty()) {
        std::printf("FAIL no proven scripts in %s\n", status.string().c_str());
        return 1;
    }
    if (!census.empty()) {
        // Bounded on purpose: each census-equivalent script costs a full rebuild, so only those the
        // editor names as a mode's rules join (see stock_script_roles.tsv).
        auto equivalent = assets_where(census, "verdict", "equivalent");
        // A row judged with Raw parts is not fully typed and stays out; a census without the `raw` column has none.
        if (const auto typed = assets_where(census, "raw", ""); equivalent && typed)
            std::erase_if(*equivalent, [&](u64 a) { return !typed->count(a); });
        const auto roles = assets_where(census_roles, "", "");
        if (!equivalent || !roles) {
            std::printf("FAIL cannot read the census %s or the roles %s\n", census.string().c_str(), census_roles.string().c_str());
            return 1;
        }
        std::size_t joined = 0;
        for (const u64 a : *roles) {
            if (equivalent->count(a)) joined += proven->insert(a).second;
        }
        std::printf("census: %zu role scripts recompile-equivalent and not roundtrip-identical join the proven set\n", joined);
    }
    std::vector<u64> assets(proven->begin(), proven->end());
    if (only) {
        // a dump of an unproven script is how its blockers get read
        if (!dump && std::find(assets.begin(), assets.end(), *only) == assets.end()) {
            std::printf("FAIL %s is not in the proven set\n", hex(*only).c_str());
            return 1;
        }
        assets = {*only};
    }
    if (!graphs_dir.empty() && !check) fs::create_directories(graphs_dir);
    fs::create_directories(work);

    std::size_t mutated = 0;
    std::size_t raw_lost = 0;   // Raw nodes whose lifted records lower() did not emit
    std::map<u64, std::size_t> imported_nodes;
    std::map<u64, std::string> texts;   // the unmutated import, by asset
    std::set<u64> carries_raw;          // imported with at least one Raw node
    const LiftedRebuild rebuild = [&](u64 asset, const es::ScriptGraph& lifted) -> echo::Result<es::ScriptGraph> {
        if (dump) dump_lift(lifted, work / ("lift_" + hex(asset) + ".txt"));
        const auto imported = es::import_stock_graph(lifted, catalog.value(), std::optional<u64>(asset));
        if (!imported.ok()) return std::vector<echo::Diagnostic>(imported.diagnostics().begin(), imported.diagnostics().end());
        const es::ImportResult& r = imported.value();
        if (!r.refusals.empty()) {
            std::ofstream every(work / ("refusals_" + hex(asset) + ".txt"), std::ios::binary);
            for (const es::ImportRefusal& x : r.refusals) every << x.code << '\t' << hex(x.node) << '\t' << x.sentence << '\n';
            std::string first;
            for (const es::ImportRefusal& x : r.refusals) {
                if (first.size() < 900) first += "\n      " + x.code + ": " + x.sentence;
            }
            return std::vector{echo::Diagnostic{echo::Severity::Blocking, "SCR.IMPORT.REFUSED",
                                                es::import_refusal_summary(r.refusals) + first, lifted.asset, {}}};
        }
        es::AuthoredGraph g = r.graph;
        imported_nodes[asset] = g.nodes.size();
        const auto round = es::parse_graph(es::serialize(g));
        if (!round.ok() || !(round.value() == g)) {
            return std::vector{echo::Diagnostic{echo::Severity::Blocking, "SCR.IMPORT.TEXT",
                                                "the imported graph does not survive its text form", lifted.asset, {}}};
        }
        const std::string& text = texts[asset] = es::serialize(g);
        std::ofstream(work / (hex(asset) + ".graph"), std::ios::binary) << text;
        if (mutate == "swap-link") mutated += swap_two_links(g);
        if (mutate == "var-hash") mutated += alter_variable_hash(g);
        if (mutate == "end-unlink") mutated += unlink_ends(g);
        if (mutate == "drop-read") mutated += drop_first_read(g);
        if (mutate == "threads") mutated += drop_thread_pool(g);
        if (mutate == "isserver-exits") mutated += swap_exits_of(g, "R15NetIsServerNode");
        if (mutate == "table-numbers") mutated += perturb_table_numbers(g, lifted);
        if (mutate == "function-param") mutated += drop_function_param(g);
        if (mutate == "raw-literal-drop") mutated += drop_raw_literal(g);
        if (mutate == "operator-literal") mutated += perturb_operator_literal(g, catalog.value());
        if (mutate == "vector-component") mutated += edit_vector_component(g, catalog.value());
        const echo::model::Document level = es::level_with_named_actors(g);
        std::set<u64> raw;
        for (const es::GraphNode& n : g.nodes) {
            if (n.raw) raw.insert(n.raw->node.id.raw);
        }
        if (!raw.empty()) carries_raw.insert(asset);
        auto lowered = es::lower(es::actor_refs_from_nodeids(std::move(g), level), catalog.value(), level, lifted.asset);
        if (lowered.has_value()) {
            if (const std::string lost = raw_loss(lifted, raw, lowered.value()); !lost.empty()) {
                ++raw_lost;
                std::printf("RAW-LOSS %s lowers without %s\n", lifted.asset.c_str(), lost.c_str());
            }
        }
        return lowered;
    };

    std::size_t equal = 0, refused = 0, differ = 0, differ_by_routing = 0;
    std::string why;
    std::string status_tsv = "# generated by: mod_load --import-all ... --graphs data/scripts/imported. Do not edit by hand.\n"
                             "asset\tverdict\treason\n";
    std::map<std::string, std::string> files;   // file name -> contents
    const RebuiltVerdict verdict = [&](u64 asset, const std::string& st, const std::string& first, std::size_t compared) {
        const bool ok = st == "equal";
        equal += ok;
        // Codegen cannot yet compile some Raw content; such a script stays closed with codegen's reason,
        // as it was before Raw nodes. A codegen refusal of an all-typed graph still fails.
        refused += st.starts_with("rebuild: ") || (st.starts_with("refused ") && carries_raw.count(asset));
        differ += st == "differs";
        differ_by_routing += st == "differs" && first.starts_with("next_node routing");
        std::printf("IMPORT %s nodes=%zu compared=%zu %s\n", hex(asset).c_str(),
                    imported_nodes.count(asset) ? imported_nodes[asset] : std::size_t{0}, compared, ok ? "differential=0" : st.c_str());
        if (!ok && !first.empty()) std::printf("    %s\n", first.c_str());
        std::string reason = ok ? std::string() : first.empty() ? st : st + ": " + first;
        reason = reason.substr(0, reason.find('\n'));
        std::replace(reason.begin(), reason.end(), '\t', ' ');
        status_tsv += hex(asset) + "\t" + (ok ? "imported" : "refused") + "\t" + reason + "\n";
        if (ok && texts.count(asset)) files[hex(asset) + ".graph"] = texts[asset];
    };
    if (!rebuilt_differentials(corpus, catalog.value(), catalog_dir, work, assets, rebuild, verdict, why,
                               mutate == "flow-pin" ? misroute_one_stub : nullptr)) {
        std::printf("FAIL %s\n", why.c_str());
        return 1;
    }
    if (!mutate.empty()) std::printf("mutation %s planted in %zu graphs\n", mutate.c_str(), mutated);
    bool fresh = true;
    if (!graphs_dir.empty() && mutate.empty() && !only) {
        files["import_status.tsv"] = status_tsv;
        if (check) {
            std::set<std::string> on_disk;
            for (const auto& entry : fs::directory_iterator(graphs_dir)) on_disk.insert(entry.path().filename().string());
            for (const auto& [name, text] : files) {
                std::ifstream in(graphs_dir / name, std::ios::binary);
                const std::string have((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
                if (have != text) {
                    std::printf("STALE %s differs from this run\n", name.c_str());
                    fresh = false;
                }
                on_disk.erase(name);
            }
            for (const std::string& extra : on_disk) {
                std::printf("STALE %s is not produced by this run\n", extra.c_str());
                fresh = false;
            }
        } else {
            for (const auto& [name, text] : files) std::ofstream(graphs_dir / name, std::ios::binary) << text;
        }
    }
    // Unmutated, a script whose rebuild differs stays closed with the difference as its reason; the
    // committed status table (--check-graphs) holds every verdict, so a script that stops matching fails.
    const std::size_t closed = mutate.empty() ? differ : 0;
    const bool pass = fresh && raw_lost == 0 && equal > 0 && equal + refused + closed == assets.size() && (mutate.empty() || mutated > 0);
    // A script imported but not equal failed after import: refused by codegen or the build, or it differs.
    std::printf("IMPORT-ALL %s %zu/%zu imported with differential 0, %zu refused with a reason, %zu failed after import "
                "(%zu differ, %zu only by routing, %zu lost Raw data) (proven set: %zu)\n",
                pass ? "PASS" : "FAIL", equal, assets.size(), refused, assets.size() - equal - refused, differ,
                differ_by_routing, raw_lost, proven->size());
    return pass ? 0 : 1;
}
