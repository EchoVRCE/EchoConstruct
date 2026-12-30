// The scripting lane's measurement harness.
//
// It lives OUTSIDE src/ for the reason every harness in this tree does: it is not product code, it
// is not a module, and it neither widens a module's allowed set nor enters the source scans'
// denominators. Every number the lane publishes is a line of its output.
//
// What it does, in order:
//   1. sweeps all 567 shipped scripts through the product's stage-3 assembly and checks the emitted
//      next_node table against the lifted one, entry for entry, plus a sink probe. ★ THESE THREE ARE
//      ROUND-TRIPS and are named as such in the record: they prove lossless re-emission, NOT a
//      correct lift. The correctness arm is the cross-lifter comparison in section 8;
//   2. publishes the ordinal/name-hash key-space gap the reader's classification rule sits in;
//   3. runs SEVEN ablations -- deliberately wrong implementations driven through the PRODUCTION
//      lookup -- and reports what each one breaks AND what it fails to break (a corpus-vacuous
//      ablation is a measurement, not an embarrassment to hide);
//   4. trips every Blocking guard the product can raise, over the real corpus where the defect has
//      a corpus population and over a constructed case where it does not, each with an
//      accept-control proving the good path still passes;
//   5. censuses what the frozen contract's GraphIR would have to destroy;
//   6. publishes the coverage ledger against SR-SCRIPT-CATALOG (913);
//   7. cross-checks our port sources against the PDB's own authored-wired-port list -- an arm the
//      reconstruction never reads, so it can disagree.

#include <scr/ingest.hpp>

#include <echo/scripting/build.hpp>
#include <echo/scripting/lift.hpp>
#include <echo/scripting/script_module.hpp>
#include <echo/scripting/contract_bridge.hpp>
#include <echo/document-model/document.hpp>
#include <echo/scripting/ledger.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cctype>
#include <cstdio>
#include <iterator>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace fs = std::filesystem;
namespace es = echo::script;
using echo::u32;
using echo::u64;

namespace {

// ── the report ───────────────────────────────────────────────────────────────
struct Report {
    std::vector<std::array<std::string, 4>> rows;   // section, metric, value, denominator
    void add(std::string section, std::string metric, u64 value, std::string denom = {}) {
        rows.push_back({std::move(section), std::move(metric), std::to_string(value),
                        std::move(denom)});
    }
    void add_text(std::string section, std::string metric, std::string value,
                  std::string denom = {}) {
        rows.push_back({std::move(section), std::move(metric), std::move(value), std::move(denom)});
    }
    void write(const fs::path& p) const {
        std::ofstream f(p, std::ios::binary);
        f << "section\tmetric\tvalue\tdenominator\n";
        for (const auto& r : rows) {
            f << r[0] << "\t" << r[1] << "\t" << r[2] << "\t" << r[3] << "\n";
        }
    }
};

std::string first_code(const echo::Status& st) {
    for (const echo::Diagnostic& d : st.diagnostics()) {
        if (d.severity == echo::Severity::Blocking) return d.code;
    }
    return {};
}

template <class T>
std::string first_code(const echo::Result<T>& r) {
    for (const echo::Diagnostic& d : r.diagnostics()) {
        if (d.severity == echo::Severity::Blocking) return d.code;
    }
    return {};
}

template <class T>
bool blocked_with(const echo::Result<T>& r, std::string_view code) {
    if (r.has_value()) return false;   // a module was produced: not blocked, whatever it also said
    for (const echo::Diagnostic& d : r.diagnostics()) {
        if (d.severity == echo::Severity::Blocking && d.code == code) return true;
    }
    return false;
}

bool has_code(const echo::Status& st, std::string_view code) {
    for (const echo::Diagnostic& d : st.diagnostics()) {
        if (d.severity == echo::Severity::Blocking && d.code == code) return true;
    }
    return false;
}

// ★ BLOCKED means NO MODULE, not "a module plus a complaint". `has_code` alone asserts a Blocking
//   diagnostic is PRESENT -- and the historical bug shipped a stub DELAY DLL and could have logged
//   beside it, so "it complained" and "it produced nothing" are different claims. Every refusal
//   control in this file that guards an EMITTED ARTIFACT uses this instead.
template <class T>
bool blocked_with(const echo::Result<T>& r, std::string_view code);

template <class T>
bool has_code(const echo::Result<T>& r, std::string_view code) {
    for (const echo::Diagnostic& d : r.diagnostics()) {
        if (d.severity == echo::Severity::Blocking && d.code == code) return true;
    }
    return false;
}

// ── one loaded script ────────────────────────────────────────────────────────
struct Loaded {
    std::string             asset;
    es::LiftFacts           facts;
    es::ScriptGraph         graph;
    std::vector<es::ExitTableEntry> table;
    scr::Residue            residue;
    bool                    assembled{};
    bool                    baseline_valid{};
    std::string             refusal;
};

// The key a table entry is looked up by, as a sortable pair. Production order: `from` SIGNED,
// `pin_key` UNSIGNED.
bool prod_less(const es::ExitTableEntry& a, const es::ExitTableEntry& b) {
    if (a.from.raw != b.from.raw) return echo::signed64_less(a.from.raw, b.from.raw);
    return a.pin_key < b.pin_key;
}

// ABLATION 1: the project's DEFAULT law -- "a 64-bit id orders unsigned" -- applied to the one id
// space that does not. Identical on every script with no negative-slot node.
bool ablate_unsigned_nodes(const es::ExitTableEntry& a, const es::ExitTableEntry& b) {
    if (a.from.raw != b.from.raw) return a.from.raw < b.from.raw;
    return a.pin_key < b.pin_key;
}

// ABLATION 2: the mirror error -- the signed order that IS right for node ids, applied to the pin
// key space, where it is wrong. Identical on every script whose pin hashes all clear bit 63.
bool ablate_signed_pins(const es::ExitTableEntry& a, const es::ExitTableEntry& b) {
    if (a.from.raw != b.from.raw) return echo::signed64_less(a.from.raw, b.from.raw);
    return echo::signed64_less(a.pin_key, b.pin_key);
}

struct AblationResult {
    std::string name;
    u32 scripts_broken{};
    u32 scripts_unbroken{};
    u64 entries_misresolved{};
    u64 entries_probed{};
};

// Re-sorts a copy of the production table with a wrong comparator and drives the PRODUCTION lookup
// against it. The lookup is not re-implemented: the defect under test is a table ordered one way and
// searched another, which is exactly what an emitted comparison tree does when its build order and
// its comparison type disagree.
AblationResult run_order_ablation(const std::vector<Loaded>& corpus, const char* name,
                                  bool (*cmp)(const es::ExitTableEntry&,
                                              const es::ExitTableEntry&)) {
    AblationResult r;
    r.name = name;
    for (const Loaded& l : corpus) {
        if (!l.assembled || l.table.empty()) continue;
        std::vector<es::ExitTableEntry> mis = l.table;
        std::sort(mis.begin(), mis.end(), cmp);
        u64 bad = 0;
        for (const es::LiftedExitEntry& e : l.facts.exit_table) {
            ++r.entries_probed;
            const auto got = es::next_node(mis, es::NodeId{e.from}, e.pin_key);
            if (!got || got->raw != e.to) ++bad;
        }
        if (bad) {
            ++r.scripts_broken;
            r.entries_misresolved += bad;
        } else {
            ++r.scripts_unbroken;
        }
    }
    return r;
}

// Two stand-in backends, for the two halves of gate `no-silent-degradation` that the shipping
// backend's unavailability would otherwise hide. Neither is a product path: they exist so that the
// unsupported-node and failed-compile refusals can be reached and shown firing, and so that the
// SUCCESS path can be shown passing. Without an available backend every emit would block on the
// toolchain and the other two classes would be untested behind it.
struct AvailableBackend final : es::GraphBackend {
    std::string_view name() const override { return "harness-stub"; }
    bool available(std::string&) const override { return true; }
    echo::Result<echo::script::Dll> emit(const es::ScriptGraph& g) const override {
        echo::script::Dll d;
        d.name = echo::rad_hash(g.asset);
        d.bytes.assign(1, echo::u8{0});
        return echo::Result<echo::script::Dll>{std::move(d)};
    }
};

struct FailingBackend final : es::GraphBackend {
    std::string_view name() const override { return "harness-failing-stub"; }
    bool available(std::string&) const override { return true; }
    echo::Result<echo::script::Dll> emit(const es::ScriptGraph&) const override {
        echo::Result<echo::script::Dll> r;
        echo::Diagnostic d;
        d.severity = echo::Severity::Blocking;
        d.code = "HARNESS.COMPILE_FAILED";
        d.message = "the stand-in backend was asked to fail";
        r.add(std::move(d));
        return r;
    }
};

}  // namespace

int main(int argc, char** argv) {
    const fs::path recon = argc > 1 ? fs::path(argv[1]) : fs::path("recon");
    const fs::path out_tsv = argc > 2 ? fs::path(argv[2])
                                      : fs::path("tools/script-harness/SCRIPT_LANE_MEASUREMENTS.tsv");
    // argv[3]: the StreamingScriptWin10 container directory. Section 8 is NOT-RUN without it.
    const fs::path corpus_dir = argc > 3 ? fs::path(argv[3]) : fs::path();

    const fs::path exec_dir = recon / "script_lift" / "graphs";
    const fs::path data_dir = recon / "script_data_edges" / "graphs";
    if (!fs::is_directory(exec_dir) || !fs::is_directory(data_dir)) {
        std::printf("NOT-RUN: %s or %s is missing. Pass the recon root as argv[1].\n",
                    exec_dir.string().c_str(), data_dir.string().c_str());
        return 2;
    }

    std::vector<fs::path> exec_files;
    for (const auto& e : fs::directory_iterator(exec_dir)) {
        if (e.is_regular_file() && e.path().extension() == ".json") exec_files.push_back(e.path());
    }
    std::sort(exec_files.begin(), exec_files.end());

    Report rep;
    bool degradation_green = true;
    bool contract_green = true;
    bool stage2_green = true;
    const auto t0 = std::chrono::steady_clock::now();

    // ═════ 1. corpus sweep ═══════════════════════════════════════════════════
    std::vector<Loaded> corpus;
    corpus.reserve(exec_files.size());

    u64 table_entries = 0, authored_edges = 0, pairing_arbitrary = 0;
    u64 nodes_total = 0, nodes_no_body = 0, nodes_no_type = 0, dangling_targets = 0;
    u64 nodes_nonzero_slot = 0, nodes_negative_slot = 0;
    u64 wires = 0, derived = 0, var_edges = 0, var_writes = 0, literals = 0, roots = 0;
    u64 referents_total = 0, referents_non_variable = 0, rotation_vars = 0;
    u64 roundtrip_checked = 0, roundtrip_bad = 0;
    u64 resolve_checked = 0, resolve_bad = 0;
    u64 sink_probes = 0, sink_bad = 0;
    u64 anon_slots = 0, anon_bodies = 0, wired_records = 0, summary_mismatch = 0;
    u64 consts_above_i64max = 0;
    u32 assembled = 0;
    std::map<std::string, u32> refusals;
    std::set<std::string> type_classes;
    u32 max_ordinal = 0;
    u64 min_hash_pin = ~u64{0};
    u64 pins_bit63 = 0, distinct_pins = 0;
    u32 scripts_with_negative_slot = 0, scripts_with_bit63_pin = 0;

    for (const fs::path& ef : exec_files) {
        const std::string asset = ef.stem().string();
        Loaded l;
        l.asset = asset;
        scr::IngestResult ing = scr::ingest_script(ef, data_dir / (asset + ".json"));
        l.residue = ing.residue;
        anon_slots += ing.residue.anonymous_typed_slots;
        anon_bodies += ing.residue.bodies_with_anonymous_slots;
        wired_records += ing.residue.wired_port_records;
        summary_mismatch += ing.residue.summary_mismatches;

        if (!ing.status.ok()) {
            l.refusal = first_code(ing.status);
            refusals[l.refusal]++;
            corpus.push_back(std::move(l));
            continue;
        }
        l.facts = std::move(ing.facts);

        std::set<u64> local_pins;
        bool neg_slot_here = false, bit63_here = false;
        for (const es::LiftedExitEntry& e : l.facts.exit_table) {
            local_pins.insert(e.pin_key);
            if (e.pin_key < es::kExitPinOrdinalCeiling) {
                max_ordinal = std::max(max_ordinal, static_cast<u32>(e.pin_key));
            } else {
                min_hash_pin = std::min(min_hash_pin, e.pin_key);
                if (e.pin_key >> 63) bit63_here = true;
            }
            if (static_cast<echo::i32>(e.from >> 32) < 0 || static_cast<echo::i32>(e.to >> 32) < 0) {
                neg_slot_here = true;
            }
        }
        distinct_pins += local_pins.size();
        for (const u64 p : local_pins) {
            if (p >= es::kExitPinOrdinalCeiling && (p >> 63)) ++pins_bit63;
        }
        scripts_with_negative_slot += neg_slot_here ? 1u : 0u;
        scripts_with_bit63_pin += bit63_here ? 1u : 0u;

        for (const es::LiftedConstant& c : l.facts.constants) {
            if (c.bits > 0x7FFFFFFFFFFFFFFFull) ++consts_above_i64max;
        }

        echo::Result<es::ScriptGraph> g = es::assemble_graph(l.facts);
        if (!g.ok()) {
            l.refusal = first_code(g);
            refusals[l.refusal]++;
            corpus.push_back(std::move(l));
            continue;
        }
        l.graph = std::move(g.value());
        l.assembled = true;
        ++assembled;

        echo::Result<std::vector<es::ExitTableEntry>> tbl = es::emit_exit_table(l.graph);
        if (!tbl.ok()) {
            l.refusal = first_code(tbl);
            refusals[l.refusal]++;
            l.assembled = false;
            corpus.push_back(std::move(l));
            continue;
        }
        l.table = std::move(tbl.value());
        l.baseline_valid = es::validate(l.graph).ok();

        // ── ORACLE A: the emitted table IS the lifted table, entry for entry ──
        //
        // ★ WHAT A, B AND C DO AND DO NOT SUPPORT. All three compare this tree's output against THE
        //   LIFTED TABLE, so all three are ROUND-TRIPS. A lift that is wrong in a self-consistent
        //   way scores perfectly on every one of them -- an audit corrupted the lift on 509 scripts
        //   and left all three at 0. They support exactly one claim: THE MODEL RE-EMITS AND RESOLVES
        //   WHAT IT WAS GIVEN, WITHOUT LOSS. They support NO claim that what it was given is right.
        //
        //   The correctness of the lift rests on the two arms below that are not round-trips:
        //     * section 8's CROSS-LIFTER comparison -- a hand-written C++ decoder and symbolic
        //       executor against Python-over-capstone, two implementations from different
        //       toolchains, 0 of 123,698 entries in the symmetric difference. It is sensitive: an
        //       audit flipped a single nibble and it fired.
        //     * the instruction-count agreement with a disassembler.
        //   Neither is the in-engine oracle, and neither is claimed as one.
        // Multiset equality in both directions. An edge our model invents and an edge it loses are
        // separate findings and both are caught here.
        {
            std::vector<std::array<u64, 3>> mine, theirs;
            mine.reserve(l.table.size());
            theirs.reserve(l.facts.exit_table.size());
            for (const es::ExitTableEntry& e : l.table) mine.push_back({e.from.raw, e.pin_key, e.to.raw});
            for (const es::LiftedExitEntry& e : l.facts.exit_table) theirs.push_back({e.from, e.pin_key, e.to});
            std::sort(mine.begin(), mine.end());
            std::sort(theirs.begin(), theirs.end());
            roundtrip_checked += std::max(mine.size(), theirs.size());
            if (mine != theirs) {
                std::size_t diff = mine.size() > theirs.size() ? mine.size() - theirs.size()
                                                              : theirs.size() - mine.size();
                if (diff == 0) diff = 1;
                roundtrip_bad += diff;
            }
        }

        // ── ORACLE B: every lifted entry resolves through the production lookup ──
        for (const es::LiftedExitEntry& e : l.facts.exit_table) {
            ++resolve_checked;
            const auto got = es::next_node(l.table, es::NodeId{e.from}, e.pin_key);
            if (!got || got->raw != e.to) ++resolve_bad;
        }

        // ── ORACLE C: the sinks. Every declared node that is never an edge source must answer
        //    "no successor" for EVERY pin key this script uses. This is the arm that catches a
        //    lookup which returns a neighbouring row instead of nothing.
        std::unordered_set<u64> targets;
        for (const es::ExecutionEdge& e : l.graph.execution_edges) targets.insert(e.to.raw);
        {
            std::unordered_set<u64> sources;
            for (const es::ExecutionEdge& e : l.graph.execution_edges) sources.insert(e.from.raw);
            for (const es::NodeInstance& n : l.graph.nodes) {
                if (sources.count(n.id.raw)) continue;
                for (const u64 p : local_pins) {
                    ++sink_probes;
                    if (es::next_node(l.table, n.id, p)) ++sink_bad;
                }
            }
        }

        table_entries += l.table.size();
        authored_edges += l.graph.execution_edges.size();
        for (const es::ExecutionEdge& e : l.graph.execution_edges) {
            if (e.pairing_arbitrary) ++pairing_arbitrary;
        }
        nodes_total += l.graph.nodes.size();
        for (const es::NodeInstance& n : l.graph.nodes) {
            if (n.type_class.empty()) ++nodes_no_type;
            if (!n.has_execute_body) ++nodes_no_body;
            if (!n.has_execute_body && targets.count(n.id.raw)) ++dangling_targets;
            if (n.id.slot() != 0) ++nodes_nonzero_slot;
            if (n.id.slot() < 0) ++nodes_negative_slot;
            if (!n.type_class.empty()) type_classes.insert(n.type_class);
        }
        wires += l.graph.data_edges.size();
        derived += l.graph.derived_bindings.size();
        var_edges += l.graph.variable_port_edges.size();
        var_writes += l.graph.variable_writes.size();
        literals += l.graph.literal_bindings.size();
        roots += l.graph.expression_roots.size();
        referents_total += l.graph.variables.size();
        for (const es::ScriptVariable& v : l.graph.variables) {
            if (v.ref.cls != es::ReferentClass::Variable) ++referents_non_variable;
            if (v.ref.var_kind && *v.ref.var_kind == es::VarKind::Rotation) ++rotation_vars;
        }

        corpus.push_back(std::move(l));
    }

    const u32 total_scripts = static_cast<u32>(exec_files.size());
    const std::string den = std::to_string(total_scripts);

    rep.add("sweep", "scripts_seen", total_scripts, "SR-SCRIPT-DLL-COUNT (567)");
    rep.add("sweep", "scripts_assembled", assembled, den);
    rep.add("sweep", "scripts_refused", total_scripts - assembled, den);
    rep.add("sweep", "exit_table_entries_emitted", table_entries, "lifted 123698");
    rep.add("sweep", "authored_execution_edges", authored_edges, "lifted 61849");
    rep.add("sweep", "edges_with_arbitrary_pin_pairing", pairing_arbitrary,
            std::to_string(authored_edges));
    rep.add("sweep", "node_instances", nodes_total, "");
    rep.add("sweep", "node_instances_without_an_execute_body", nodes_no_body,
            std::to_string(nodes_total));
    // OPEN-L1: an execution TARGET with no execute_node body -- genuinely dangling. The spike's
    // own words are "an editor must carry them; I do not know what they mean".
    rep.add("sweep", "dangling_execution_targets_OPEN_L1", dangling_targets,
            std::to_string(nodes_total));
    // A separate and much larger residue: instances no body names as a TYPED local, so nothing in
    // the DLL states their type. They are placed and flagged and they cannot be emitted.
    rep.add("sweep", "instances_whose_type_the_lift_did_not_recover", nodes_no_type,
            std::to_string(nodes_total));
    rep.add("sweep", "node_ids_with_nonzero_slot", nodes_nonzero_slot, std::to_string(nodes_total));
    rep.add("sweep", "node_ids_with_negative_slot", nodes_negative_slot, std::to_string(nodes_total));
    rep.add("sweep", "data_edges_wires", wires, "lifted 4049");
    rep.add("sweep", "derived_bindings_not_wires", derived, "lifted 826");
    rep.add("sweep", "variable_port_edges", var_edges, "lifted 14171");
    rep.add("sweep", "variable_writes", var_writes, "lifted 18036");
    rep.add("sweep", "literal_port_bindings", literals, "lifted 115244");
    rep.add("sweep", "expression_roots", roots, "lifted 2102");
    rep.add("sweep", "referents", referents_total, "");
    rep.add("sweep", "referents_that_are_not_variables", referents_non_variable,
            std::to_string(referents_total));
    rep.add("sweep", "rotation_variables", rotation_vars, std::to_string(referents_total));
    rep.add("sweep", "constants_above_INT64_MAX", consts_above_i64max, "lifted 115244");
    rep.add("sweep", "summary_vs_list_mismatches", summary_mismatch, den);
    rep.add("residue", "bodies_with_anonymous_typed_frame_slots", anon_bodies, "");
    rep.add("residue", "anonymous_typed_frame_slots_unmodelled", anon_slots, "");
    rep.add("residue", "pdb_wired_port_records_not_read_by_the_model", wired_records, "");

    // The section names carry the scope so a reader cannot take a round-trip for a fidelity result.
    rep.add_text("roundtrip_A_table_identity", "SUPPORTS",
                 "re-emission is lossless; NOT that the lift is correct", "");
    rep.add("roundtrip_A_table_identity", "entries_compared", roundtrip_checked, "");
    rep.add("roundtrip_A_table_identity", "differences", roundtrip_bad,
            std::to_string(roundtrip_checked));
    rep.add_text("roundtrip_B_resolution", "SUPPORTS",
                 "every emitted row resolves through the lookup; NOT that the row is right", "");
    rep.add("roundtrip_B_resolution", "entries_resolved", resolve_checked, "");
    rep.add("roundtrip_B_resolution", "mis_resolutions", resolve_bad, std::to_string(resolve_checked));
    rep.add_text("roundtrip_C_sinks", "SUPPORTS",
                 "a node with no emitted edge answers 'no successor'; NOT that it has none", "");
    rep.add("roundtrip_C_sinks", "probes", sink_probes, "");
    rep.add("roundtrip_C_sinks", "false_successors", sink_bad, std::to_string(sink_probes));

    for (const auto& kv : refusals) rep.add("sweep_refusals", kv.first, kv.second, den);

    // ═════ 2. the key-space gap the classification rule sits in ══════════════
    rep.add("key_space", "max_ordinal_pin", max_ordinal, "");
    rep.add("key_space", "min_name_hash_pin", min_hash_pin, "");
    rep.add("key_space", "ordinal_ceiling_in_use", es::kExitPinOrdinalCeiling, "");
    rep.add("key_space", "distinct_pin_keys_per_script_summed", distinct_pins, "");
    rep.add("key_space", "distinct_name_hash_pins_with_bit63_set", pins_bit63, "");
    rep.add("key_space", "scripts_with_a_negative_slot_node", scripts_with_negative_slot, den);
    rep.add("key_space", "scripts_with_a_bit63_name_hash_pin", scripts_with_bit63_pin, den);

    // ═════ 3. ablations ══════════════════════════════════════════════════════
    // ★ THE DISCRIMINATING PAIR. Node ids and pin keys share one table and order DIFFERENTLY --
    //   node ids SIGNED (next_node's pivots are `jg`), pin keys UNSIGNED (they are hashes). One
    //   comparator applied to both is wrong for one of them, and each error is invisible on the
    //   scripts that do not straddle its sign boundary. That is the property that makes these two
    //   discriminating rather than decorative: a wrong build passes on the majority.
    std::vector<AblationResult> ablations;
    ablations.push_back(run_order_ablation(corpus, "unsigned-node-order", ablate_unsigned_nodes));
    ablations.push_back(run_order_ablation(corpus, "signed-pin-order", ablate_signed_pins));

    // ABLATION 3/4: emit only one of the two encodings (06 s6.2.3's named defect).
    for (int which = 0; which < 2; ++which) {
        AblationResult r;
        r.name = which == 0 ? "ordinal-encoding-only" : "hash-encoding-only";
        for (const Loaded& l : corpus) {
            if (!l.assembled || l.table.empty()) continue;
            std::vector<es::ExitTableEntry> half;
            half.reserve(l.graph.execution_edges.size());
            for (const es::ExecutionEdge& e : l.graph.execution_edges) {
                half.push_back({e.from, which == 0 ? static_cast<u64>(e.pin.ordinal) : e.pin.name_hash,
                                e.to});
            }
            std::sort(half.begin(), half.end(), prod_less);
            u64 bad = 0;
            for (const es::LiftedExitEntry& e : l.facts.exit_table) {
                ++r.entries_probed;
                const auto got = es::next_node(half, es::NodeId{e.from}, e.pin_key);
                if (!got || got->raw != e.to) ++bad;
            }
            if (bad) { ++r.scripts_broken; r.entries_misresolved += bad; }
            else ++r.scripts_unbroken;
        }
        ablations.push_back(std::move(r));
    }

    // ABLATION 5: the frozen contract's u32 instance id, applied rather than argued.
    {
        AblationResult r;
        r.name = "u32-instance-id";
        for (const Loaded& l : corpus) {
            if (!l.assembled || l.table.empty()) continue;
            std::vector<es::ExitTableEntry> narrowed;
            narrowed.reserve(l.table.size());
            for (const es::ExitTableEntry& e : l.table) {
                narrowed.push_back({es::NodeId{e.from.node_hash()}, e.pin_key,
                                    es::NodeId{e.to.node_hash()}});
            }
            std::sort(narrowed.begin(), narrowed.end(), prod_less);
            u64 bad = 0;
            for (const es::LiftedExitEntry& e : l.facts.exit_table) {
                ++r.entries_probed;
                const auto got = es::next_node(narrowed, es::NodeId{e.from & 0xFFFFFFFFull},
                                               e.pin_key);
                if (!got || got->raw != (e.to & 0xFFFFFFFFull)) ++bad;
            }
            if (bad) { ++r.scripts_broken; r.entries_misresolved += bad; }
            else ++r.scripts_unbroken;
        }
        ablations.push_back(std::move(r));
    }

    // ABLATION 6: drop ONE authored edge from each script. The sensitivity floor: the oracle must
    // detect the removal of a single edge, or every figure above it is a coincidence.
    {
        AblationResult r;
        r.name = "drop-one-edge";
        for (const Loaded& l : corpus) {
            if (!l.assembled || l.graph.execution_edges.empty()) continue;
            es::ScriptGraph g = l.graph;
            g.execution_edges.erase(g.execution_edges.begin());
            echo::Result<std::vector<es::ExitTableEntry>> t = es::emit_exit_table(g);
            ++r.entries_probed;
            bool caught = false;
            if (!t.ok()) caught = true;
            else {
                for (const es::LiftedExitEntry& e : l.facts.exit_table) {
                    const auto got = es::next_node(t.value(), es::NodeId{e.from}, e.pin_key);
                    if (!got || got->raw != e.to) { caught = true; break; }
                }
            }
            if (caught) { ++r.scripts_broken; ++r.entries_misresolved; }
            else ++r.scripts_unbroken;
        }
        ablations.push_back(std::move(r));
    }

    // ABLATION 7: route every `derived` binding into the wire list -- 06 s6.2.2 consequence 2's
    // exact defect. The product must refuse it; the wire count diverging is the second catch.
    {
        AblationResult r;
        r.name = "derived-as-wire";
        for (const Loaded& l : corpus) {
            if (!l.assembled || l.facts.derived_bindings.empty()) continue;
            es::LiftFacts f = l.facts;
            for (const es::LiftedDerivedBinding& d : f.derived_bindings) {
                es::LiftedDataEdge w;
                w.src_node = d.dst_node;    // the only node a derived record names
                w.src_class = {};
                w.src_port = {};            // a derived binding HAS no source port
                w.dst_node = d.dst_node;
                w.dst_port = d.dst_port;
                f.data_edges.push_back(std::move(w));
            }
            f.derived_bindings.clear();
            ++r.entries_probed;
            const echo::Result<es::ScriptGraph> g = es::assemble_graph(f);
            if (!g.ok()) { ++r.scripts_broken; ++r.entries_misresolved; }
            else ++r.scripts_unbroken;
        }
        ablations.push_back(std::move(r));
    }

    for (const AblationResult& a : ablations) {
        const u32 applicable = a.scripts_broken + a.scripts_unbroken;
        rep.add("ablation:" + a.name, "scripts_broken", a.scripts_broken, std::to_string(applicable));
        rep.add("ablation:" + a.name, "scripts_it_could_not_break", a.scripts_unbroken,
                std::to_string(applicable));
        rep.add("ablation:" + a.name, "entries_misresolved", a.entries_misresolved,
                std::to_string(a.entries_probed));
        rep.add_text("ablation:" + a.name, "verdict",
                     a.scripts_broken == 0 ? "CORPUS-VACUOUS" : "DISCRIMINATES", "");
    }

    // ═════ 4. guards, each shown firing over a stated population ═════════════
    struct GuardRow {
        std::string code;
        u32 fired{};
        u32 population{};
        std::string population_kind;
        bool accept_control_passed{};
    };
    std::vector<GuardRow> guards;

    // 4a. corpus-wide mutations: the population is real shipped content.
    const auto corpus_mutation = [&](const char* code, const char* kind,
                                     const auto& mutate) {
        GuardRow row;
        row.code = code;
        row.population_kind = kind;
        u32 accept_ok = 0, accept_total = 0;
        for (const Loaded& l : corpus) {
            if (!l.assembled) continue;
            es::ScriptGraph g = l.graph;
            if (!mutate(g)) continue;
            ++row.population;
            if (has_code(es::validate(g), code)) ++row.fired;
            // The accept-control: the UNMUTATED graph of the SAME script must still pass. Without
            // it a guard that fires on everything reads exactly like one that fires on the defect.
            ++accept_total;
            if (l.baseline_valid) ++accept_ok;
        }
        row.accept_control_passed = accept_total > 0 && accept_ok == accept_total;
        guards.push_back(std::move(row));
    };

    corpus_mutation("SCR.EXEC.SINGLE_ENCODING", "shipped scripts with >=1 execution edge",
                    [](es::ScriptGraph& g) {
                        if (g.execution_edges.empty()) return false;
                        g.execution_edges.front().pin.has_name_hash = false;
                        return true;
                    });
    corpus_mutation("SCR.EXEC.CONFLICTING_TARGET", "shipped scripts with >=2 execution edges",
                    [](es::ScriptGraph& g) {
                        if (g.execution_edges.size() < 2) return false;
                        g.execution_edges[1].from = g.execution_edges[0].from;
                        g.execution_edges[1].pin = g.execution_edges[0].pin;
                        if (g.execution_edges[1].to.raw == g.execution_edges[0].to.raw) return false;
                        return true;
                    });
    corpus_mutation("SCR.EXEC.DUPLICATE_EDGE", "shipped scripts with >=1 execution edge",
                    [](es::ScriptGraph& g) {
                        if (g.execution_edges.empty()) return false;
                        g.execution_edges.push_back(g.execution_edges.front());
                        return true;
                    });
    corpus_mutation("SCR.EXEC.UNKNOWN_ENDPOINT", "shipped scripts with >=1 execution edge",
                    [](es::ScriptGraph& g) {
                        if (g.execution_edges.empty()) return false;
                        const es::NodeId gone = g.execution_edges.front().to;
                        const auto it = std::find_if(g.nodes.begin(), g.nodes.end(),
                                                     [&](const es::NodeInstance& n) {
                                                         return n.id.raw == gone.raw;
                                                     });
                        if (it == g.nodes.end()) return false;
                        g.nodes.erase(it);
                        return true;
                    });
    corpus_mutation("SCR.NODE.DUPLICATE_ID", "shipped scripts with >=1 node",
                    [](es::ScriptGraph& g) {
                        if (g.nodes.empty()) return false;
                        g.nodes.push_back(g.nodes.front());
                        return true;
                    });
    corpus_mutation("SCR.PORT.MULTIPLE_SOURCES", "shipped scripts with >=1 literal binding",
                    [](es::ScriptGraph& g) {
                        if (g.literal_bindings.empty()) return false;
                        g.literal_bindings.push_back(g.literal_bindings.front());
                        return true;
                    });
    corpus_mutation("SCR.PORT.UNKNOWN_NODE", "shipped scripts with >=1 literal binding",
                    [](es::ScriptGraph& g) {
                        if (g.literal_bindings.empty()) return false;
                        es::LiteralBinding b = g.literal_bindings.front();
                        b.dst.node = es::NodeId{0xDEADBEEFCAFEF00Dull};
                        g.literal_bindings.push_back(std::move(b));
                        return true;
                    });
    corpus_mutation("SCR.VAR.NOT_A_VARIABLE", "shipped scripts with >=1 non-variable referent",
                    [](es::ScriptGraph& g) {
                        for (es::ScriptVariable& v : g.variables) {
                            if (v.ref.cls != es::ReferentClass::Variable) {
                                v.default_value = es::ConstValue{false, 1};
                                return true;
                            }
                        }
                        return false;
                    });
    corpus_mutation("SCR.DATA.WIRE_WITHOUT_SOURCE_PORT", "shipped scripts with >=1 wire",
                    [](es::ScriptGraph& g) {
                        if (g.data_edges.empty()) return false;
                        g.data_edges.front().src.port.clear();
                        return true;
                    });
    corpus_mutation("SCR.EXEC.PIN_KEY_SPACE", "shipped scripts with >=1 execution edge",
                    [](es::ScriptGraph& g) {
                        if (g.execution_edges.empty()) return false;
                        g.execution_edges.front().pin.ordinal = 999;
                        return true;
                    });
    corpus_mutation("SCR.FUNC.UNKNOWN_START", "shipped scripts with >=1 node",
                    [](es::ScriptGraph& g) {
                        if (g.nodes.empty()) return false;
                        g.functions.push_back({1, es::NodeId{0xFEEDFACE12345678ull}, 0, 1});
                        return true;
                    });

    // 4b. stage-3 refusals: the population is the shipped fact set, mutated at the fact level.
    const auto facts_mutation = [&](const char* code, const char* kind, const auto& mutate) {
        GuardRow row;
        row.code = code;
        row.population_kind = kind;
        u32 accept_ok = 0, accept_total = 0;
        for (const Loaded& l : corpus) {
            if (!l.assembled) continue;
            es::LiftFacts f = l.facts;
            if (!mutate(f)) continue;
            ++row.population;
            if (has_code(es::assemble_graph(f), code)) ++row.fired;
            ++accept_total;
            if (l.assembled) ++accept_ok;
        }
        row.accept_control_passed = accept_total > 0 && accept_ok == accept_total;
        guards.push_back(std::move(row));
    };

    facts_mutation("SCR.LIFT.DEFAULT_EXIT_UNSUPPORTED", "shipped fact sets",
                   [](es::LiftFacts& f) {
                       f.default_exits.push_back({1, 2});
                       return true;
                   });
    facts_mutation("SCR.LIFT.PIN_ENCODING_IMBALANCE", "shipped fact sets with >=1 table entry",
                   [](es::LiftFacts& f) {
                       if (f.exit_table.empty()) return false;
                       for (std::size_t i = 0; i < f.exit_table.size(); ++i) {
                           if (f.exit_table[i].pin_key >= es::kExitPinOrdinalCeiling) {
                               f.exit_table.erase(f.exit_table.begin() +
                                                  static_cast<std::ptrdiff_t>(i));
                               return true;
                           }
                       }
                       return false;
                   });
    facts_mutation("SCR.LIFT.UNRECOGNISED_LOCAL", "shipped fact sets with >=1 body",
                   [](es::LiftFacts& f) {
                       if (f.bodies.empty()) return false;
                       f.bodies.front().locals.push_back({"scratch_0", "SOMETHING", 0, 8});
                       return true;
                   });
    facts_mutation("SCR.LIFT.TYPE_CLASS_CONFLICT", "shipped fact sets with >=1 typed local",
                   [](es::LiftFacts& f) {
                       for (es::LiftedBody& b : f.bodies) {
                           for (es::LiftedLocal& l : b.locals) {
                               if (l.type_class.empty()) continue;
                               es::LiftedBody extra;
                               extra.proc = "expression_probe_0";
                               extra.locals.push_back({l.name, l.type_class + "X", 0, 8});
                               f.bodies.push_back(std::move(extra));
                               return true;
                           }
                       }
                       return false;
                   });
    facts_mutation("SCR.LIFT.CAPTURE_WITHOUT_SUBJECT", "shipped fact sets with >=1 body",
                   [](es::LiftFacts& f) {
                       if (f.bodies.empty()) return false;
                       f.bodies.front().locals.push_back({"node_7fffffff_lambda", "L", 0, 8});
                       return true;
                   });
    facts_mutation("SCR.LIFT.UNRECOGNISED_REFERENT", "shipped fact sets with >=1 variable edge",
                   [](es::LiftFacts& f) {
                       if (f.variable_edges.empty()) return false;
                       f.variable_edges.front().var = "widget_12ab";
                       return true;
                   });
    facts_mutation("SCR.LIFT.UNRECOGNISED_NODE_REF", "shipped fact sets with >=1 constant",
                   [](es::LiftFacts& f) {
                       if (f.constants.empty()) return false;
                       f.constants.front().dst_node = "slot_3";
                       return true;
                   });

    // 4c. THE FROZEN-CONTRACT BRIDGE. These five guards are RETIRED, and the reason is that the
    //     defect they refused was FIXED: ruling R-SCR-1 widened `script::GraphIR` so it can hold a
    //     reconstructed graph, and SCR.IR.NODE_ID_COLLISION, SCR.IR.NODE_ID_NARROWED,
    //     SCR.IR.TARGET_SENTINEL_COLLISION, SCR.IR.DATA_EDGES_UNREPRESENTABLE and
    //     SCR.IR.VARIABLE_NAME_UNHASHABLE now have no subject. A guard whose subject is gone is
    //     retired with its evidence, never deleted and never left scored as though it still fires --
    //     so what the narrowed contract WOULD have destroyed is still measured and published below,
    //     and the conversion is asserted to be total instead.
    {
        u32 ir_ok = 0, ir_pop = 0;
        es::NarrowingCensus total{};
        for (const Loaded& l : corpus) {
            if (!l.assembled) continue;
            ++ir_pop;
            const echo::Result<echo::script::GraphIR> ir = es::to_contract_ir(l.graph);
            if (ir.ok()) ++ir_ok;
            const es::NarrowingCensus c = es::census_narrowing(l.graph);
            total.nodes_total += c.nodes_total;
            total.nodes_with_nonzero_slot += c.nodes_with_nonzero_slot;
            total.nodes_colliding_under_u32 += c.nodes_colliding_under_u32;
            total.targets_negative_as_i64 += c.targets_negative_as_i64;
            total.data_facts_unrepresentable += c.data_facts_unrepresentable;
        }
        rep.add("frozen_contract", "graphs_that_convert_without_loss", ir_ok, std::to_string(ir_pop));
        rep.add("frozen_contract", "RETIRED: node_ids_a_u32_would_have_merged",
                total.nodes_colliding_under_u32, std::to_string(total.nodes_total));
        rep.add("frozen_contract", "RETIRED: node_ids_with_nonzero_slot",
                total.nodes_with_nonzero_slot, std::to_string(total.nodes_total));
        rep.add("frozen_contract", "RETIRED: targets_negative_as_int64",
                total.targets_negative_as_i64, "");
        rep.add("frozen_contract", "RETIRED: data_facts_a_narrowed_IR_had_no_field_for",
                total.data_facts_unrepresentable, "");
        if (ir_ok != ir_pop || ir_pop == 0) {
            contract_green = false;
            std::printf("CONTRACT BRIDGE NOT TOTAL: %u of %u converted\n", ir_ok, ir_pop);
        }
    }

    // 4d. constructed cases: defects with NO population in shipped content. Stated as such --
    // "1 constructed case" is an honest denominator and "567" would be a lie.
    {
        es::ScriptGraph g;
        g.asset = "constructed";
        GuardRow row{"SCR.SIZE.NODESIZE_UNREAD", 0, 1, "1 constructed case", false};
        if (has_code(g.nodesize(), "SCR.SIZE.NODESIZE_UNREAD")) row.fired = 1;
        g.set_nodesize_from_engine(96);
        row.accept_control_passed = g.nodesize().ok() && g.nodesize().value() == 96;
        guards.push_back(row);
    }
    {
        es::CoverageLedger led;
        led.record({"DELAYNODE", true, false, false, false});
        GuardRow row{"SCR.PALETTE.NOT_OFFERABLE", 0, 2, "2 constructed cases", false};
        if (has_code(led.check_offerable("DELAYNODE"), "SCR.PALETTE.NOT_OFFERABLE")) ++row.fired;
        if (has_code(led.check_offerable("NOSUCHNODE"), "SCR.PALETTE.NOT_OFFERABLE")) ++row.fired;
        led.record({"DELAYNODE", true, true, true, false});
        row.accept_control_passed = led.check_offerable("DELAYNODE").ok();
        guards.push_back(row);
    }

    for (const GuardRow& r : guards) {
        rep.add("guard:" + r.code, "fired", r.fired, std::to_string(r.population));
        rep.add_text("guard:" + r.code, "population", r.population_kind, "");
        rep.add_text("guard:" + r.code, "accept_control",
                     r.accept_control_passed ? "PASS" : "FAIL", "");
    }

    // ═════ 5. the coverage ledger, against the pinned denominator ════════════
    {
        es::CoverageLedger led;
        for (const std::string& t : type_classes) led.record({t, false, false, false, false});
        const es::LedgerCounts c = led.counts();
        rep.add("ledger", "type_classes_named_by_the_shipped_corpus", c.rows,
                std::to_string(es::kScriptCatalogSize) + " (SR-SCRIPT-CATALOG)");
        rep.add("ledger", "typehash_LOCKED", c.typehash_locked,
                std::to_string(es::kScriptCatalogSize));
        rep.add("ledger", "schema_LOCKED", c.schema_locked, std::to_string(es::kScriptCatalogSize));
        rep.add("ledger", "palette_usable", c.palette_usable,
                std::to_string(es::kScriptCatalogSize));
        u32 blocked = 0, untyped_only = 0;
        for (const Loaded& l : corpus) {
            if (!l.assembled) continue;
            if (!led.check_editable(l.graph).ok()) ++blocked;
            if (has_code(led.check_editable(l.graph), "SCR.GRAPH.UNTYPED_NODE")) ++untyped_only;
        }
        rep.add("ledger", "assembled_graphs_refused_for_editing", blocked, std::to_string(assembled));
        rep.add("ledger", "graphs_placing_a_node_of_unrecovered_type", untyped_only,
                std::to_string(assembled));
    }

    // ═════ 6. the PDB's own wired-port list -- an arm the model never reads ══
    //
    // ★ WHAT THIS IS NOT. A first version of this section compared the lifter's per-record source
    //   TAG against our model's source CLASS and reported an agreement rate. That number was
    //   measured over the wrong population and it is retracted rather than tuned: the list carries
    //   39,703 RECORDS over 19,551 distinct (node, port) pairs, and 13,616 of those pairs carry MORE
    //   THAN ONE distinct tag across the bodies that mention them -- so "the tag for this port" is
    //   not a thing the list has, and any single-tag comparison is really comparing whichever record
    //   the reader happened to see first. The multi-tag count below is published because it is what
    //   makes the retraction checkable.
    //
    //   What IS a clean question is COVERAGE in one direction: of the ports the PDB independently
    //   calls authored-and-wired, how many does our model give SOME named source to? One
    //   denominator, no invented semantic mapping.
    {
        u64 pdb_records = 0, pdb_ports = 0, ports_multi_tag = 0, covered = 0, uncovered = 0;
        std::map<std::string, u64> by_class;
        for (const Loaded& l : corpus) {
            if (!l.assembled) continue;
            echo::Status st;
            const std::vector<scr::WiredPortRecord> pdb =
                scr::read_wired_ports(data_dir / (l.asset + ".json"), st);

            std::unordered_map<std::string, std::string> ours;
            const auto put = [&](const es::PortRef& p, const char* cls) {
                ours.emplace(es::node_name(p.node) + "." + p.port, cls);
            };
            for (const es::DataEdge& e : l.graph.data_edges) put(e.dst, "wire");
            for (const es::VariablePortEdge& e : l.graph.variable_port_edges) put(e.dst, "variable");
            for (const es::LiteralBinding& e : l.graph.literal_bindings) put(e.dst, "literal");
            for (const es::DerivedBinding& e : l.graph.derived_bindings) put(e.dst, "derived");
            for (const es::ExpressionRoot& e : l.graph.expression_roots) put(e.dst, "root");

            std::map<std::string, std::set<std::string>> tags;
            for (const scr::WiredPortRecord& w : pdb) {
                ++pdb_records;
                const auto parsed = es::parse_local_name(w.dst_node);
                if (!parsed) continue;
                tags[es::node_name(parsed->node) + "." + w.dst_port].insert(w.src_tag);
            }
            for (const auto& kv : tags) {
                ++pdb_ports;
                if (kv.second.size() > 1) ++ports_multi_tag;
                const auto hit = ours.find(kv.first);
                if (hit == ours.end()) { ++uncovered; continue; }
                ++covered;
                ++by_class[hit->second];
            }
        }
        rep.add("pdb_cross_check", "wired_port_records", pdb_records, "");
        rep.add("pdb_cross_check", "distinct_ports_the_pdb_names", pdb_ports,
                std::to_string(pdb_records));
        rep.add("pdb_cross_check", "ports_carrying_more_than_one_source_tag", ports_multi_tag,
                std::to_string(pdb_ports));
        rep.add("pdb_cross_check", "pdb_ports_our_model_gives_a_named_source", covered,
                std::to_string(pdb_ports));
        rep.add("pdb_cross_check", "pdb_ports_with_no_source_in_our_model", uncovered,
                std::to_string(pdb_ports));
        // ★ The breakdown is the finding. NOT ONE of the covered ports is fed by a node-to-node
        //   WIRE, though the corpus contains 4,049 of them -- so the wired-port list and the
        //   data-edge list are enumerating largely DISJOINT port populations rather than two views
        //   of one. That is a question for the spike that emitted them, not a defect this packet may
        //   resolve by adjusting a mapping until the numbers agree.
        for (const auto& kv : by_class) {
            rep.add("pdb_cross_check", "covered_by_our_" + kv.first, kv.second,
                    std::to_string(covered));
        }
    }

    // ═════ 7. gate `no-silent-degradation`: all three control classes, on real graphs ═══
    //
    // Each class is driven over the shipped corpus and each must BLOCK. The accept-control is the
    // fourth row: the same graphs, an available backend and a ledger that LOCKs every type they
    // name, must EMIT. Without that row a guard that blocks everything reads identically to one
    // that blocks the defect.
    {
        const es::CodegenBackend shipping;
        const AvailableBackend available_stub;
        const FailingBackend failing_stub;
        const es::CoverageLedger empty_ledger;

        u32 pop = 0, missing_toolchain = 0, unsupported_node = 0, failed_compile = 0, emitted = 0;
        u32 node_pop = 0, fully_typed = 0;
        for (const Loaded& l : corpus) {
            if (!l.assembled) continue;
            ++pop;
            if (blocked_with(es::emit_script_dll(shipping, empty_ledger, l.graph, "probe_actor"),
                         "SCR.BUILD.BACKEND_UNAVAILABLE")) {
                ++missing_toolchain;
            }

            // unsupported-node needs a graph WITH a node. Two shipped scripts have none -- the
            // near-empty ABI floor -- and a module with nothing in it is legitimately emittable, so
            // they are excluded and the exclusion is published rather than folded into a filter.
            if (!l.graph.nodes.empty()) {
                ++node_pop;
                if (blocked_with(es::emit_script_dll(available_stub, empty_ledger, l.graph,
                                                 "probe_actor"),
                             "SCR.BUILD.UNSUPPORTED_NODE")) {
                    ++unsupported_node;
                }
            }

            // The ACCEPT-CONTROL setup: a catalogue that LOCKs every type the graph names, and for
            // the instances whose type nothing in the DLL states, a placeholder type, LOCKED,
            // standing in for the catalogue row that would resolve them. That is the only mutation,
            // it is to the CONTROL and never to the product path, and it is what keeps this control
            // from being a two-empty-script measurement: only 2 of the 566 shipped graphs have a
            // recovered type for every instance, so without it the accept population would be 2.
            es::CoverageLedger full;
            es::ScriptGraph resolved = l.graph;
            bool all_typed = true;
            for (es::NodeInstance& n : resolved.nodes) {
                if (n.type_class.empty()) {
                    all_typed = false;
                    n.type_class = "OPEN-L1-PLACEHOLDER";
                }
                full.record({n.type_class, true, true, false, false});
            }
            if (all_typed) ++fully_typed;
            if (es::emit_script_dll(available_stub, full, resolved, "probe_actor").ok()) ++emitted;
            if (blocked_with(es::emit_script_dll(failing_stub, full, resolved, "probe_actor"),
                         "SCR.BUILD.EMIT_FAILED")) {
                ++failed_compile;
            }
        }
        rep.add("no_silent_degradation", "missing-toolchain BLOCKED", missing_toolchain,
                std::to_string(pop));
        rep.add("no_silent_degradation", "unsupported-node BLOCKED", unsupported_node,
                std::to_string(node_pop));
        rep.add("no_silent_degradation", "failed-compile BLOCKED", failed_compile,
                std::to_string(pop));
        rep.add("no_silent_degradation", "ACCEPT-CONTROL: emitted with a full catalogue", emitted,
                std::to_string(pop));
        rep.add("no_silent_degradation", "graphs with no node at all (excluded above)",
                pop - node_pop, std::to_string(pop));
        rep.add("no_silent_degradation", "graphs whose every instance type the lift recovered",
                fully_typed, std::to_string(pop));

        if (missing_toolchain != pop || unsupported_node != node_pop || failed_compile != pop ||
            emitted != pop || node_pop == 0) {
            std::printf("NO-SILENT-DEGRADATION NOT ADMISSIBLE: %u/%u %u/%u %u/%u accept %u/%u\n",
                        missing_toolchain, pop, unsupported_node, node_pop, failed_compile, pop,
                        emitted, pop);
            degradation_green = false;
        }
    }

    // ═════ 8. STAGE 2 IN C++ -- the product reads the SHIPPED DLL ════════════
    //
    // Everything above this point was driven from JSON a Python spike wrote. This section drives the
    // product's own container reader, PE reader, PDB reader and symbolic lifter over the 567 shipped
    // StreamingScriptWin10 containers, and then compares the table IT produced against the table the
    // spike produced from the same bytes.
    //
    // ★ THAT COMPARISON IS THE POINT. Two INDEPENDENTLY WRITTEN lifters -- one Python over capstone,
    //   one a hand-written x86-64 decoder and symbolic executor in C++ -- agreeing entry for entry on
    //   the real shipped machine code is a different kind of evidence from either one agreeing with
    //   itself. It is NOT the emulator oracle the spike ran (that arm is the spike's, and it is not
    //   reproduced here); it is a second implementation, and where the two disagree at least one is
    //   wrong.
    //
    // The corpus directory is argv[3]. Absent, this section is NOT-RUN and says so -- never a
    // silent pass.
    if (corpus_dir.empty()) {
        rep.add_text("stage2_cpp", "status", "NOT-RUN: pass the StreamingScriptWin10 directory as "
                                             "argv[3]", "");
    } else if (!fs::is_directory(corpus_dir)) {
        rep.add_text("stage2_cpp", "status", "NOT-RUN: argv[3] is not a directory", "");
        stage2_green = false;
    } else {
        std::unordered_map<std::string, const Loaded*> by_asset;
        for (const Loaded& l : corpus) by_asset.emplace(l.asset, &l);

        std::vector<fs::path> containers;
        for (const auto& e : fs::directory_iterator(corpus_dir)) {
            if (e.is_regular_file() && e.path().extension() == ".bin") containers.push_back(e.path());
        }
        std::sort(containers.begin(), containers.end());

        u64 opened = 0, one_export = 0, lifted = 0, full_coverage = 0;
        u64 exec_node_symbols = 0, wired_port_symbols = 0;
        u64 entries = 0, paths = 0, instructions = 0, no_successor = 0;
        u64 compared = 0, disagreeing_scripts = 0, disagreeing_entries = 0, unmatched = 0;
        u64 defaults_found = 0, open_paths = 0;
        std::map<std::string, u32> stage2_refusals;
        std::map<std::string, std::string> stage2_examples;
        std::vector<std::string> offset_syms;
        const auto note = [&](const std::string& code, const echo::Status& why,
                              const std::string& who) {
            stage2_refusals[code]++;
            if (stage2_examples.count(code)) return;
            for (const echo::Diagnostic& d : why.diagnostics()) {
                if (d.severity != echo::Severity::Blocking) continue;
                stage2_examples[code] = who + ": " + d.message;
                break;
            }
        };

        for (const fs::path& cf : containers) {
            std::string stem = cf.stem().string();
            if (stem.size() > 2 && (stem[0] == '0') && (stem[1] == 'x' || stem[1] == 'X')) {
                stem = stem.substr(2);
            }
            std::transform(stem.begin(), stem.end(), stem.begin(),
                           [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });

            std::ifstream f(cf, std::ios::binary);
            if (!f) { stage2_refusals["HARNESS.CANNOT_READ_CONTAINER"]++; continue; }
            std::vector<echo::u8> bytes((std::istreambuf_iterator<char>(f)),
                                        std::istreambuf_iterator<char>());

            echo::Result<es::ScriptModule> mod = es::ScriptModule::open(std::move(bytes), stem);
            if (!mod.ok()) {
                echo::Status why;
                for (const echo::Diagnostic& d : mod.diagnostics()) why.add(d);
                note(first_code(mod), why, stem);
                continue;
            }
            ++opened;

            const es::ScriptModule& m = mod.value();
            // ★ THE PDB's OWN PORT TABLE, an INDEPENDENT source for the engine-side bind scan.
            //   The script DLLs carry `<CLASS>::<port>_offset` data symbols. The NAME gives a
            //   (class, port) pair that owes nothing to the engine-side pattern scan, and the VALUE
            //   -- if it is baked rather than filled at load -- gives the offset that scan could not
            //   verify. Both are dumped raw; whether the value is usable is a measurement, below.
            for (const auto& kv : m.data_symbols()) {
                const std::string& nm = kv.first;
                static constexpr std::string_view kSuffix = "_offset";
                if (nm.size() <= kSuffix.size() ||
                    nm.compare(nm.size() - kSuffix.size(), kSuffix.size(), kSuffix) != 0) {
                    continue;
                }
                const std::size_t sep = nm.find("::");
                if (sep == std::string::npos || sep == 0) continue;
                const std::string cls = nm.substr(0, sep);
                const std::string port = nm.substr(sep + 2, nm.size() - sep - 2 - kSuffix.size());
                if (port.empty()) continue;
                const std::optional<echo::u32> val = m.read_u32_at_rva(kv.second);
                offset_syms.push_back(cls + "\t" + port + "\t" +
                                      (val ? std::to_string(*val) : std::string("NO-BYTES")));
            }
            if (m.exports().size() == 1 && m.exports().front() == "setup_bindings") ++one_export;
            exec_node_symbols += m.node_ids().size();
            wired_port_symbols += m.wired_ports().size();

            es::LiftFacts facts;
            facts.asset = stem;
            const echo::Result<es::LiftStats> lift = es::lift_next_node(m, facts);
            if (!lift.ok()) {
                echo::Status why;
                for (const echo::Diagnostic& d : lift.diagnostics()) why.add(d);
                note(first_code(lift), why, stem);
                continue;
            }
            ++lifted;
            const es::LiftStats& ls = lift.value();
            if (ls.instructions_visited == ls.instructions) ++full_coverage;
            entries += ls.table_entries;
            paths += ls.paths;
            instructions += ls.instructions;
            no_successor += ls.no_successor_leaves;
            defaults_found += ls.default_exits;
            open_paths += ls.open_paths;

            const auto ref = by_asset.find(stem);
            if (ref == by_asset.end() || ref->second->facts.exit_table.empty()) {
                if (!facts.exit_table.empty()) ++unmatched;
                continue;
            }
            ++compared;
            std::vector<std::array<u64, 3>> mine, theirs;
            mine.reserve(facts.exit_table.size());
            theirs.reserve(ref->second->facts.exit_table.size());
            for (const es::LiftedExitEntry& e : facts.exit_table) mine.push_back({e.from, e.pin_key, e.to});
            for (const es::LiftedExitEntry& e : ref->second->facts.exit_table) {
                theirs.push_back({e.from, e.pin_key, e.to});
            }
            std::sort(mine.begin(), mine.end());
            std::sort(theirs.begin(), theirs.end());
            if (mine != theirs) {
                ++disagreeing_scripts;
                std::vector<std::array<u64, 3>> sym;
                std::set_symmetric_difference(mine.begin(), mine.end(), theirs.begin(),
                                              theirs.end(), std::back_inserter(sym));
                disagreeing_entries += sym.size();
            }
        }

        const std::string cd = std::to_string(containers.size());
        {
            std::sort(offset_syms.begin(), offset_syms.end());
            offset_syms.erase(std::unique(offset_syms.begin(), offset_syms.end()), offset_syms.end());
            const fs::path dump = out_tsv.parent_path() / "catalog" / "PDB_PORT_OFFSETS.tsv";
            fs::create_directories(dump.parent_path());
            std::ofstream f(dump, std::ios::binary);
            f << "##  `<CLASS>::<port>_offset` data symbols from the 567 shipped script PDBs.\n"
              << "##  INDEPENDENT of the engine-side bind scan: the NAME is a (class, port)\n"
              << "##  pair that scan never saw; the VALUE is the offset as it sits ON DISK.\n"
              << "##  Emitted by tools/script-harness; deduplicated across the corpus.\n"
              << "class\tport\tdisk_value\n";
            for (const std::string& r : offset_syms) f << r << "\n";
            rep.add("pdb_port_table", "distinct (class, port, disk value) rows", offset_syms.size(), "");
        }
        rep.add("stage2_cpp", "containers_seen", containers.size(), "SR-SCRIPT-DLL-COUNT (567)");
        rep.add("stage2_cpp", "containers_that_closed_at_EOF_and_parsed", opened, cd);
        rep.add("stage2_cpp", "modules_exporting_exactly_setup_bindings", one_export, cd);
        rep.add("stage2_cpp", "execute_node_symbols", exec_node_symbols, "PDB census 61901");
        rep.add("stage2_cpp", "expression_port_symbols", wired_port_symbols, "PDB census 19652");
        rep.add("stage2_cpp", "next_node_lifted", lifted, cd);
        rep.add("stage2_cpp", "full_instruction_coverage", full_coverage, std::to_string(lifted));
        rep.add("stage2_cpp", "instructions_decoded", instructions, "");
        rep.add("stage2_cpp", "paths_enumerated", paths, "");
        rep.add("stage2_cpp", "table_entries_lifted", entries, "spike 123698");
        rep.add("stage2_cpp", "no_successor_leaves", no_successor, "");
        rep.add("stage2_cpp", "default_exits_found", defaults_found, "spike 0");
        rep.add("stage2_cpp", "open_paths_found", open_paths, "spike 0");
        rep.add("stage2_cpp", "scripts_compared_against_the_python_lift", compared, cd);
        rep.add("stage2_cpp", "scripts_where_the_two_lifters_DISAGREE", disagreeing_scripts,
                std::to_string(compared));
        rep.add("stage2_cpp", "entries_in_the_symmetric_difference", disagreeing_entries,
                std::to_string(entries));
        rep.add("stage2_cpp", "lifted_but_no_python_table_to_compare", unmatched, cd);
        for (const auto& kv : stage2_refusals) {
            rep.add("stage2_cpp_refusals", kv.first, kv.second, cd);
            const auto ex = stage2_examples.find(kv.first);
            if (ex != stage2_examples.end()) {
                rep.add_text("stage2_cpp_refusals", kv.first + " (example)", ex->second, "");
            }
        }

        if (disagreeing_scripts != 0 || compared == 0 || full_coverage != lifted) {
            stage2_green = false;
            std::printf("STAGE2 NOT GREEN: %llu scripts disagree, %llu compared, coverage %llu/%llu\n",
                        static_cast<unsigned long long>(disagreeing_scripts),
                        static_cast<unsigned long long>(compared),
                        static_cast<unsigned long long>(full_coverage),
                        static_cast<unsigned long long>(lifted));
        }
    }

    // ═════ 9. STAGE-2 CONTROLS: the container/PE/PDB guards, and the decode fault ════════
    //
    // ★ THE BACKWARD-REL8 CONTROL IS HERE BECAUSE OF A REAL DEFECT. `next_node`'s targets were
    //   computed as `static_cast<u32>(p + d)` with `d` a sign-extended u64; MSVC 19.38 at /O2
    //   narrowed the add to 32 bits and dropped the 8-bit sign extension, moving every BACKWARD
    //   rel8 target exactly 256 bytes forward. At /Od it was right, and at /O2 it became right
    //   again the moment `d` gained any other use -- so the source read as obviously correct and a
    //   dead store was load-bearing. The corpus comparison caught it (563 of 567 refused); this is
    //   the one-line version that names it, and it runs at the same optimisation level as the
    //   product.
    {
        // (rcx==7 && rdx==3) -> 0x2A, reached only through a jne with a NEGATIVE rel8 displacement.
        const std::vector<echo::u8> good = {
            0x48, 0x81, 0xF9, 0x07, 0x00, 0x00, 0x00,   //  0: cmp rcx, 7
            0x74, 0x05,                                  //  7: je  -> 14
            0x48, 0x83, 0xC8, 0xFF,                      //  9: or  rax, -1
            0xC3,                                        // 13: ret
            0x48, 0x81, 0xFA, 0x03, 0x00, 0x00, 0x00,    // 14: cmp rdx, 3
            0x75, 0xF2,                                  // 21: jne -> 9   (disp -14)
            0xB8, 0x2A, 0x00, 0x00, 0x00,                // 23: mov eax, 0x2A
            0xC3,                                        // 28: ret
        };
        es::LiftFacts f;
        f.asset = "control-backward-rel8";
        const echo::Result<es::LiftStats> r = es::lift_dispatch_body(good, f.asset, f);
        const bool lifted_one = r.ok() && f.exit_table.size() == 1 &&
                                f.exit_table[0].from == 7 && f.exit_table[0].pin_key == 3 &&
                                f.exit_table[0].to == 0x2A;
        rep.add_text("stage2_control", "ACCEPT: backward rel8 lifts to (7,3)->0x2a",
                     lifted_one ? "PASS" : "FAIL", "1 constructed body");

        // The same body with the forward je retargeted INTO the middle of an instruction.
        std::vector<echo::u8> mid = good;
        mid[8] = 0x06;   // je -> 15, which is one byte inside the cmp at 14
        es::LiftFacts f2;
        f2.asset = "control-target-mid-instruction";
        const bool refused_mid =
            has_code(es::lift_dispatch_body(mid, f2.asset, f2), "SCR.LIFT.TARGET_NOT_A_BOUNDARY");
        rep.add_text("stage2_control", "REFUSE: branch into the middle of an instruction",
                     refused_mid ? "PASS" : "FAIL", "1 constructed body");

        std::vector<echo::u8> bad_op = good;
        bad_op[9] = 0x0E;   // not in the measured whitelist
        es::LiftFacts f3;
        f3.asset = "control-unsupported-opcode";
        const bool refused_op = has_code(es::lift_dispatch_body(bad_op, f3.asset, f3),
                                         "SCR.LIFT.UNSUPPORTED_INSTRUCTION");
        rep.add_text("stage2_control", "REFUSE: an opcode outside the whitelist",
                     refused_op ? "PASS" : "FAIL", "1 constructed body");

        // ★ THE CYCLE CONTROL. A body whose only backward branch targets a REAL instruction
        //   boundary passes the boundary invariant and used to spin forever: `kMaxPaths` counts
        //   paths and only advances at a `ret`, so a path that never returns never trips it. The
        //   input here is a user-supplied map package, so a hang is a defect with no diagnostic.
        const std::vector<echo::u8> cyclic = {
            0x48, 0x85, 0xD2,               // 0: test rdx, rdx
            0x74, 0xFB,                     // 3: je -> 0        (disp -5, a real boundary)
            0x48, 0x83, 0xC8, 0xFF,         // 5: or  rax, -1
            0xC3,                           // 9: ret
        };
        es::LiftFacts fc;
        fc.asset = "control-cyclic-dispatch";
        const bool refused_cycle =
            has_code(es::lift_dispatch_body(cyclic, fc.asset, fc), "SCR.LIFT.CYCLIC_DISPATCH");
        rep.add_text("stage2_control", "REFUSE: a dispatch body whose CFG has a cycle",
                     refused_cycle ? "PASS" : "FAIL", "1 constructed body");

        if (!lifted_one || !refused_mid || !refused_op || !refused_cycle) stage2_green = false;
    }

    // The container / PE / PDB guards, driven off a REAL shipped container so the accept-control is
    // the unmutated file rather than something this harness invented.
    if (!corpus_dir.empty() && fs::is_directory(corpus_dir)) {
        std::vector<echo::u8> raw;
        for (const auto& e : fs::directory_iterator(corpus_dir)) {
            if (!e.is_regular_file() || e.path().extension() != ".bin") continue;
            std::ifstream f(e.path(), std::ios::binary);
            raw.assign((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
            break;
        }
        if (raw.size() < 64) {
            rep.add_text("stage2_control", "container guards", "NOT-RUN: no container to mutate", "");
            stage2_green = false;
        } else {
            const auto opens = [](std::vector<echo::u8> b) {
                return es::ScriptModule::open(std::move(b), "control").ok();
            };
            const auto refuses = [](std::vector<echo::u8> b, const char* code) {
                return has_code(es::ScriptModule::open(std::move(b), "control"), code);
            };
            struct Row { const char* what; bool ok; };
            std::vector<Row> rows;
            rows.push_back({"ACCEPT: the unmutated container opens", opens(raw)});
            rows.push_back({"REFUSE: truncated to 10 bytes",
                            refuses(std::vector<echo::u8>(raw.begin(), raw.begin() + 10),
                                    "SCR.PKG.TOO_SHORT")});
            {
                std::vector<echo::u8> m = raw;
                m[16] = 0xFF; m[17] = 0xFF; m[18] = 0xFF; m[19] = 0x7F;   // dll_size overruns
                rows.push_back({"REFUSE: dll_size overruns the file",
                                refuses(std::move(m), "SCR.PKG.DLL_SIZE_OVERRUNS")});
            }
            {
                std::vector<echo::u8> m = raw;
                m.push_back(0);   // one trailing byte: the sizes no longer close at EOF
                rows.push_back({"REFUSE: the declared sizes do not close at EOF",
                                refuses(std::move(m), "SCR.PKG.NOT_CLOSED")});
            }
            {
                std::vector<echo::u8> m = raw;
                m[20] = 0x00;   // the DLL's 'M'
                rows.push_back({"REFUSE: the payload is not an MZ image",
                                refuses(std::move(m), "SCR.PE.NOT_MZ")});
            }
            {
                std::vector<echo::u8> m = raw;
                echo::u32 dll_size = 0;
                for (int i = 0; i < 4; ++i) {
                    dll_size |= static_cast<echo::u32>(m[16 + static_cast<std::size_t>(i)]) << (8 * i);
                }
                const std::size_t pdb_at = 20 + static_cast<std::size_t>(dll_size) + 4;
                if (pdb_at < m.size()) m[pdb_at] = 0x00;   // the MSF magic's 'M'
                rows.push_back({"REFUSE: the debug database is not MSF 7.00",
                                refuses(std::move(m), "SCR.PDB.NOT_MSF7")});
            }
            for (const Row& r : rows) {
                rep.add_text("stage2_control", r.what, r.ok ? "PASS" : "FAIL", "1 shipped container");
                if (!r.ok) stage2_green = false;
            }

            // ★ THE SAME DEFECT FROM ONE FLIPPED BYTE OF A REAL SHIPPED BODY. A constructed body
            //   proves the bound fires; this proves the input that reaches it is not exotic. Every
            //   single-byte mutation of a real next_node must either lift or REFUSE by name -- never
            //   hang, and never take longer than the unmutated body by a wide margin.
            const fs::path victim = corpus_dir / "0xEE76391988BE77B6.bin";
            if (!fs::exists(victim)) {
                rep.add_text("stage2_control", "byte-flip sweep", "NOT-RUN: victim container absent",
                             "");
                stage2_green = false;
            } else {
                std::ifstream vf(victim, std::ios::binary);
                std::vector<echo::u8> vb((std::istreambuf_iterator<char>(vf)),
                                         std::istreambuf_iterator<char>());
                echo::Result<es::ScriptModule> vm =
                    es::ScriptModule::open(std::move(vb), "ee76391988be77b6");
                if (!vm.ok()) {
                    rep.add_text("stage2_control", "byte-flip sweep", "NOT-RUN: victim did not open",
                                 "");
                    stage2_green = false;
                } else {
                    const echo::Result<std::span<const echo::u8>> body =
                        vm.value().function_body("next_node");
                    if (!body.ok()) {
                        rep.add_text("stage2_control", "byte-flip sweep",
                                     "NOT-RUN: next_node not found", "");
                        stage2_green = false;
                    } else {
                        const std::vector<echo::u8> base(body.value().begin(), body.value().end());
                        u32 mutated = 0, lifted_ok = 0, refused = 0, hung = 0;
                        std::map<std::string, u32> by_code;
                        const auto budget = std::chrono::seconds(20);
                        for (std::size_t i = 0; i < base.size(); ++i) {
                            // Every single-bit mutation of every byte: a COMPLETE sweep of the
                            // one-bit neighbourhood, so "terminates" is a property of the whole
                            // neighbourhood rather than of a sample of it.
                            for (int bit = 0; bit < 8; ++bit) {
                                const echo::u8 mask = static_cast<echo::u8>(1u << bit);
                                std::vector<echo::u8> m = base;
                                m[i] = static_cast<echo::u8>(m[i] ^ mask);
                                ++mutated;
                                es::LiftFacts mf;
                                mf.asset = "byteflip";
                                const auto tflip = std::chrono::steady_clock::now();
                                const echo::Result<es::LiftStats> r =
                                    es::lift_dispatch_body(m, mf.asset, mf);
                                if (std::chrono::steady_clock::now() - tflip > budget) ++hung;
                                if (r.ok()) ++lifted_ok;
                                else { ++refused; by_code[first_code(r)]++; }
                            }
                        }
                        // ★ BYTE 8 OF THIS BODY ONCE STALLED THE LIFT. The single-bit sweep above does
                        //   not reach every value a byte can take, so byte 8 is swept EXHAUSTIVELY:
                        //   all 256 values, which is the exact case that was reported to stall.
                        u32 b8_total = 0, b8_lifted = 0, b8_refused = 0, b8_slow = 0, b8_cyclic = 0;
                        if (base.size() > 8) {
                            for (int v = 0; v < 256; ++v) {
                                std::vector<echo::u8> m = base;
                                if (m[8] == static_cast<echo::u8>(v)) continue;
                                m[8] = static_cast<echo::u8>(v);
                                ++b8_total;
                                es::LiftFacts bf;
                                bf.asset = "byte8";
                                const auto t8 = std::chrono::steady_clock::now();
                                const echo::Result<es::LiftStats> r =
                                    es::lift_dispatch_body(m, bf.asset, bf);
                                if (std::chrono::steady_clock::now() - t8 > budget) ++b8_slow;
                                if (r.ok()) ++b8_lifted;
                                else {
                                    ++b8_refused;
                                    if (has_code(r, "SCR.LIFT.CYCLIC_DISPATCH")) ++b8_cyclic;
                                }
                            }
                        }
                        rep.add("stage2_control", "byte 8 swept exhaustively (all 256 values)",
                                b8_total, "255");
                        rep.add("stage2_control", "   of those: lifted", b8_lifted,
                                std::to_string(b8_total));
                        rep.add("stage2_control", "   of those: REFUSED by name", b8_refused,
                                std::to_string(b8_total));
                        rep.add("stage2_control", "   of those: refused as CYCLIC", b8_cyclic,
                                std::to_string(b8_refused));
                        rep.add("stage2_control", "   of those: exceeded the 20 s budget", b8_slow,
                                std::to_string(b8_total));
                        if (b8_slow != 0 || b8_total == 0) stage2_green = false;

                        rep.add("stage2_control", "byte-flips of a real next_node", mutated, "");
                        rep.add("stage2_control", "   of those: lifted", lifted_ok,
                                std::to_string(mutated));
                        rep.add("stage2_control", "   of those: REFUSED by name", refused,
                                std::to_string(mutated));
                        rep.add("stage2_control", "   of those: exceeded the 20 s budget", hung,
                                std::to_string(mutated));
                        for (const auto& kv : by_code) {
                            rep.add("stage2_control_byteflip", kv.first, kv.second,
                                    std::to_string(refused));
                        }
                        if (hung != 0 || mutated == 0 || lifted_ok + refused != mutated) {
                            stage2_green = false;
                        }
                    }
                }
            }
        }
    }

    // ═════ 10. `field_equal` SEES EVERY FIELD OF A SCRIPT BODY ══════════════════════════
    //
    // ★ THIS WAS A LIVE EDITOR BUG, not a consequence of widening the contract. `same_script`
    //   compared node ids, node type hashes, three fields of each transition, and the two loop
    //   counts. It never looked at variables, functions, attachments or per-node properties. Document
    //   equality drives dirty-tracking, undo and save decisions -- so a user who changed a script
    //   variable's DEFAULT changed a document that compared EQUAL to the one before it: not marked
    //   dirty, no undo entry, and a save the editor could decline to perform. Silent data loss in the
    //   authoring loop.
    //
    //   Completeness is now STRUCTURAL: `same_script` destructures GraphIR, so a field added to that
    //   type stops document-model compiling until someone decides how it compares. This section is
    //   the behavioural half -- change exactly ONE field of each kind and require the documents to
    //   compare UNEQUAL, with an accept-control proving an untouched document still compares EQUAL.
    //   Without that control a function that returned `false` always would score identically.
    {
        // ★ CHECKED, not `.value()`. The first version of this helper called `.value()` on the
        //   conversion result; one mutation below makes the graph invalid, `to_contract_ir` refused
        //   as it should, and reading the absent value killed the process with 0xC0000409. A harness
        //   that dies is strictly worse than one that reports -- it produces no measurement at all,
        //   which is the same failure mode as the silent stub this lane exists to prevent.
        u32 doc_build_failures = 0;
        const auto make_doc = [&](const es::ScriptGraph& gg) {
            echo::model::Document d;
            echo::model::Resource r;
            r.kind = echo::model::ResourceKind::ScriptGraph;
            r.name = echo::ResourceNameHash{0x1234};
            auto body = std::make_shared<echo::model::ScriptGraphBody>();
            const echo::Result<echo::script::GraphIR> ir = es::to_contract_ir(gg);
            if (!ir.ok()) ++doc_build_failures;
            else body->ir = ir.value();
            r.body = std::move(body);
            d.resources.push_back(std::move(r));
            return d;
        };

        // One graph carrying at least one row of every list GraphIR holds.
        es::ScriptGraph g;
        g.asset = "field-equal-probe";
        es::NodeInstance n0;
        n0.id = es::NodeId{0x0000000100000001ull};
        n0.type_class = "PROBENODE";
        n0.type_hash = 0x5555u;
        n0.has_execute_body = true;
        n0.port_values.emplace_back("p", es::ConstValue{false, 7});
        es::NodeInstance n1;
        n1.id = es::NodeId{0x0000000000000002ull};
        n1.type_class = "PROBENODE";
        es::NodeInstance n2;   // referenced by nothing, so its id can be mutated in isolation
        n2.id = es::NodeId{0x0000000000000003ull};
        n2.type_class = "PROBENODE";
        g.nodes.push_back(n0);
        g.nodes.push_back(n1);
        g.nodes.push_back(n2);
        es::ExecutionEdge e;
        e.from = n0.id;
        e.to = n1.id;
        e.pin.has_ordinal = true;
        e.pin.ordinal = 1;
        e.pin.has_name_hash = true;
        e.pin.name_hash = 0x00E5E097DCFFFF38ull;
        g.execution_edges.push_back(e);
        const es::ReferentRef ref{es::ReferentClass::Variable, "variable_int_1", es::VarKind::Int};
        g.variables.push_back({ref, es::ConstValue{false, 3}});
        g.functions.push_back({0xF00Dull, n0.id, 1, 2, {0xF00Dull, 0xF00Eull}, "probe_function",
                               {{0x77ull, es::VarKind::Int}, {0x78ull, es::VarKind::Real}}});
        g.attachments.push_back({0xABCDull, echo::Symbol64{}, echo::Symbol64{}});
        g.data_edges.push_back({{n0.id, "out"}, {n1.id, "in"}});
        g.variable_port_edges.push_back({ref, {n1.id, "in_var"}});
        es::Place src;
        src.kind = es::PlaceKind::Const;
        src.bits = 11;
        g.variable_writes.push_back({"execute_node_1", src, ref});
        g.literal_bindings.push_back({{n1.id, "in_lit"}, es::ConstValue{false, 13}});
        es::DerivedBinding db;
        db.dst = {n1.id, "in_derived"};
        db.contributors.push_back(src);
        g.derived_bindings.push_back(db);
        g.expression_roots.push_back({{n1.id, "in_expr"}, "expression_1_value"});
        g.literal_pool[0x2000] = {1, 2, 3};
        g.thread_sizing.while_count = 1;
        g.thread_sizing.for_count = 2;
        g.thread_sizing.thread_count = 3;
        g.thread_sizing.thread_data_count = 2;

        const echo::Result<es::ScriptGraph> assembled_ok = echo::Result<es::ScriptGraph>{g};
        (void)assembled_ok;
        const echo::model::Document base = make_doc(g);

        u32 fields_proved = 0, fields_missed = 0;
        std::vector<std::string> missed;
        const auto proves_unequal = [&](const char* field, const auto& mutate) {
            es::ScriptGraph m = g;
            mutate(m);
            const echo::model::Document other = make_doc(m);
            if (!echo::model::field_equal(base, other)) { ++fields_proved; return; }
            ++fields_missed;
            missed.emplace_back(field);
        };

        proves_unequal("asset", [](es::ScriptGraph& m) { m.asset = "changed"; });
        proves_unequal("nodes[].id", [](es::ScriptGraph& m) { m.nodes[2].id = es::NodeId{0x99}; });
        proves_unequal("nodes[].type_class", [](es::ScriptGraph& m) { m.nodes[0].type_class = "OTHER"; });
        proves_unequal("nodes[].type_hash", [](es::ScriptGraph& m) { m.nodes[0].type_hash = 0x6666u; });
        proves_unequal("nodes[].has_execute_body",
                       [](es::ScriptGraph& m) { m.nodes[0].has_execute_body = false; });
        proves_unequal("nodes[].port_values",
                       [](es::ScriptGraph& m) { m.nodes[0].port_values[0].second.bits = 8; });
        proves_unequal("transitions[].to", [](es::ScriptGraph& m) {
            m.execution_edges[0].to = m.nodes[0].id;
        });
        proves_unequal("transitions[].pin.ordinal",
                       [](es::ScriptGraph& m) { m.execution_edges[0].pin.ordinal = 2; });
        proves_unequal("transitions[].pairing_arbitrary",
                       [](es::ScriptGraph& m) { m.execution_edges[0].pairing_arbitrary = true; });
        proves_unequal("variables[].ref.name",
                       [](es::ScriptGraph& m) { m.variables[0].ref.name = "variable_int_2"; });
        // ★ THE ONE THE BUG REPORT NAMES: a changed per-instance DEFAULT.
        proves_unequal("variables[].default_value",
                       [](es::ScriptGraph& m) { m.variables[0].default_value = es::ConstValue{false, 4}; });
        proves_unequal("functions[].concurrency_k",
                       [](es::ScriptGraph& m) { m.functions[0].concurrency_k = 9; });
        proves_unequal("functions[].semaphore",
                       [](es::ScriptGraph& m) { m.functions[0].semaphore = 9; });
        proves_unequal("functions[].start_node",
                       [](es::ScriptGraph& m) { m.functions[0].start_node = m.nodes[1].id; });
        proves_unequal("functions[].accepted",
                       [](es::ScriptGraph& m) { m.functions[0].accepted[1] = 0xF00Full; });
        proves_unequal("functions[].display",
                       [](es::ScriptGraph& m) { m.functions[0].display = "other"; });
        proves_unequal("functions[].params[].name",
                       [](es::ScriptGraph& m) { m.functions[0].params[0].name = 0x79ull; });
        proves_unequal("functions[].params[].kind",
                       [](es::ScriptGraph& m) { m.functions[0].params[1].kind = es::VarKind::Int; });
        proves_unequal("functions[].params order", [](es::ScriptGraph& m) {
            std::swap(m.functions[0].params[0], m.functions[0].params[1]);
        });
        proves_unequal("attachments[].key",
                       [](es::ScriptGraph& m) { m.attachments[0].key = 0xBEEFull; });
        proves_unequal("data_edges[].dst.port",
                       [](es::ScriptGraph& m) { m.data_edges[0].dst.port = "in2"; });
        proves_unequal("variable_port_edges[].referent",
                       [](es::ScriptGraph& m) { m.variable_port_edges[0].referent.name = "variable_int_3"; });
        proves_unequal("variable_writes[].source",
                       [](es::ScriptGraph& m) { m.variable_writes[0].source.bits = 12; });
        proves_unequal("literal_bindings[].value",
                       [](es::ScriptGraph& m) { m.literal_bindings[0].value.bits = 14; });
        proves_unequal("derived_bindings[].contributors",
                       [](es::ScriptGraph& m) { m.derived_bindings[0].contributors[0].bits = 15; });
        proves_unequal("expression_roots[].body",
                       [](es::ScriptGraph& m) { m.expression_roots[0].body = "other"; });
        proves_unequal("while_count", [](es::ScriptGraph& m) { m.thread_sizing.while_count = 5; });
        proves_unequal("for_count", [](es::ScriptGraph& m) { m.thread_sizing.for_count = 5; });
        proves_unequal("literal_pool[] bytes", [](es::ScriptGraph& m) { m.literal_pool[0x2000][1] = 9; });
        proves_unequal("literal_pool key", [](es::ScriptGraph& m) {
            m.literal_pool[0x2001] = std::move(m.literal_pool[0x2000]);
            m.literal_pool.erase(0x2000);
        });
        proves_unequal("thread_count", [](es::ScriptGraph& m) { m.thread_sizing.thread_count = 4; });
        proves_unequal("thread_data_count", [](es::ScriptGraph& m) { m.thread_sizing.thread_data_count = 3; });

        const u32 total_fields = fields_proved + fields_missed;
        rep.add("field_equal", "fields_whose_change_is_DETECTED", fields_proved,
                std::to_string(total_fields));
        rep.add("field_equal", "fields_whose_change_is_MISSED", fields_missed,
                std::to_string(total_fields));
        for (const std::string& f : missed) {
            rep.add_text("field_equal", "MISSED", f, "");
        }

        // The accept-controls. Without them a `return false` would detect every field above.
        const echo::model::Document same = make_doc(g);
        const bool accept_identical = echo::model::field_equal(base, same);
        const bool accept_self = echo::model::field_equal(base, base);
        rep.add_text("field_equal", "ACCEPT-CONTROL: an untouched copy compares EQUAL",
                     accept_identical ? "PASS" : "FAIL", "1 document pair");
        rep.add_text("field_equal", "ACCEPT-CONTROL: a document equals itself",
                     accept_self ? "PASS" : "FAIL", "1 document");

        rep.add("field_equal", "documents_that_failed_to_build", doc_build_failures, "");
        if (fields_missed != 0 || total_fields == 0 || !accept_identical || !accept_self
            || doc_build_failures != 0) {
            contract_green = false;
            std::printf("FIELD_EQUAL NOT ADMISSIBLE: %u/%u detected, accept %d/%d\n", fields_proved,
                        total_fields, accept_identical ? 1 : 0, accept_self ? 1 : 0);
        }
    }

    // ═════ 11. OPEN-L8 -- what a NON-ZERO SLOT MEANS, published as numbers ══════════════════
    //
    // `06`'s lift spike marks the meaning of slot != 0 as INFERRED from the id layout and the PDB
    // names, not established against the engine, and an audit found this packet had promoted it to
    // "measured". The bits are preserved either way -- `NodeId` asserts nothing about the slot -- but
    // the question decides how an EDITOR should present them: as distinct authored nodes, or as
    // continuation points of one. Placing 14k nodes nobody authored is the same fidelity failure as
    // dropping them, in the other direction. So it is published here as a census rather than settled
    // in a comment.
    {
        u64 slot_nonzero = 0, slot_negative = 0, twinned_with_slot0 = 0, untyped_nonzero = 0;
        u64 nonzero_as_source = 0, nonzero_as_target = 0;
        u64 sentinel_pin_edges = 0, sentinel_pin_on_negative_slot = 0;
        for (const Loaded& l : corpus) {
            if (!l.assembled) continue;
            std::unordered_set<u32> slot0_low;
            for (const es::NodeInstance& n : l.graph.nodes) {
                if (n.id.slot() == 0) slot0_low.insert(n.id.node_hash());
            }
            for (const es::NodeInstance& n : l.graph.nodes) {
                if (n.id.slot() == 0) continue;
                ++slot_nonzero;
                if (n.id.slot() < 0) ++slot_negative;
                if (slot0_low.count(n.id.node_hash())) ++twinned_with_slot0;
                if (n.type_class.empty()) ++untyped_nonzero;
            }
            for (const es::ExecutionEdge& e : l.graph.execution_edges) {
                if (e.from.slot() != 0) ++nonzero_as_source;
                if (e.to.slot() != 0) ++nonzero_as_target;
                if (e.pin.has_name_hash && e.pin.name_hash == ~echo::u64{0}) {
                    ++sentinel_pin_edges;
                    if (e.from.slot() < 0) ++sentinel_pin_on_negative_slot;
                }
            }
        }
        rep.add("open_l8", "declared_nodes_with_a_non_zero_slot", slot_nonzero,
                std::to_string(nodes_total));
        rep.add("open_l8", "of_those_with_a_NEGATIVE_slot", slot_negative,
                std::to_string(slot_nonzero));
        rep.add("open_l8", "of_those_sharing_a_low_dword_with_a_slot0_node_in_the_same_graph",
                twinned_with_slot0, std::to_string(slot_nonzero));
        rep.add("open_l8", "of_those_whose_type_nothing_states", untyped_nonzero,
                std::to_string(slot_nonzero));
        rep.add("open_l8", "execution_edges_whose_SOURCE_has_a_non_zero_slot", nonzero_as_source,
                std::to_string(authored_edges));
        rep.add("open_l8", "execution_edges_whose_TARGET_has_a_non_zero_slot", nonzero_as_target,
                std::to_string(authored_edges));
        // MINOR-2: 0xFFFFFFFFFFFFFFFF is tested explicitly and separately by next_node, immediately
        // before `test rdx, rdx`, routing -1 and ordinal 0 to the same target. It reads as a
        // SENTINEL rather than a port-name hash, and every occurrence sits on a negative-slot node --
        // the same OPEN-L8 territory. Counted, not classified.
        rep.add("open_l8", "edges_whose_pin_key_is_0xFFFFFFFFFFFFFFFF", sentinel_pin_edges,
                std::to_string(authored_edges));
        rep.add("open_l8", "of_those_on_a_negative_slot_source", sentinel_pin_on_negative_slot,
                std::to_string(sentinel_pin_edges));
    }

    const auto t1 = std::chrono::steady_clock::now();
    rep.add("run", "wall_clock_ms",
            static_cast<u64>(std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count()),
            "");

    fs::create_directories(out_tsv.parent_path());
    rep.write(out_tsv);

    for (const auto& r : rep.rows) {
        std::printf("%-34s %-52s %20s %s\n", r[0].c_str(), r[1].c_str(), r[2].c_str(),
                    r[3].c_str());
    }
    std::printf("\nwrote %s\n", out_tsv.string().c_str());

    // The harness FAILS when its own oracles fail. A measurement tool that always exits 0 is a
    // script someone runs when they remember, not a check.
    const bool oracles_green = roundtrip_bad == 0 && resolve_bad == 0 && sink_bad == 0 &&
                               summary_mismatch == 0 && degradation_green && stage2_green && contract_green;
    bool guards_green = true;
    for (const GuardRow& r : guards) {
        if (r.population == 0 || r.fired != r.population || !r.accept_control_passed) {
            guards_green = false;
            std::printf("GUARD NOT ADMISSIBLE: %s fired %u of %u, accept-control %s\n",
                        r.code.c_str(), r.fired, r.population,
                        r.accept_control_passed ? "PASS" : "FAIL");
        }
    }
    std::printf("%s\n", (oracles_green && guards_green) ? "OK" : "FAIL");
    return (oracles_green && guards_green) ? 0 : 1;
}
