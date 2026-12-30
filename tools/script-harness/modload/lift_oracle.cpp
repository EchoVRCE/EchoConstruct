// mod_load --lift-oracle: for each stock script, the C++ lift (es::lift_stock_graph, the editor's "open as
// graph"), the editor's recompile of the imported graph (es::recompile_source), MSVC, and the --literals
// differential of that DLL against the stock one. A script whose lift is not whole is refused, never compared.
//
// mod_load --lift-oracle <corpus-dir> <catalog-dir> <exit-pins.tsv> <work-dir> [--only <asset>]
//          [--mutate literal|link|unread|renumber|reorder|key|window|none|delayinit|exit|external|operator|initialize|extend|value|savevar|savethread|textdefault|listenactor|exttext|sendactor|listengate|shutdown|switch|exprdelay|wire|symbol|negate|fork|multifork|strtext|fparam|exprtext|textwire|evalorder|thendrop] [--verdicts <dir> | --census-cache <dir> [--recheck <percent>]] [--lift-off <kind,...>] [--without <class,...>] [--judge-raw] [--text-corpus boundary] [--out <tsv>] [--jobs N] [--shard K/N]
//          [--blockers-out <tsv>]   (every script's --lift-blockers row, from this pass)
//          [--rename <level>=<level> ...]   (with --only: the edited-script oracle)
//          [--compile-sweep]
//          [--verdicts-out <tsv>]   (data/scripts/lift_verdicts.tsv, the verdicts the editor ships)
//          [--fingerprints <lift_verdicts.tsv> [--sample]]
// --fingerprints judges nothing and needs no compiler: it lifts each script and generates its C++, and fails when a
// script is no longer the one its shipped verdict was given for. --sample takes a fixed part of the corpus.
// --dll-store <dir> [--dll-recheck N] reuses a script DLL whose every compile input is unchanged (dll_store.hpp); the
// differential still runs on each script. --claim-order <census.tsv>: claimed shards take the slowest scripts first.
// --census-cache <dir> reuses a verdict whose inputs are unchanged (the key is in run_lift_oracle); --recheck N
// judges N% of the hits again and fails on a disagreement. --lift-off turns lift kinds off for the run (with
// --only, the kind's must-fail). --mutate a,b,c with --only runs one child per mutant, --jobs at once.
//
// The verdict is functional (design decision: behaviour, not bytes): node numbering and record order are
// not observable by the engine, so our nodes are matched to stock's by structure and compared under
// that renaming; events, routes, variable values, defaults and id-key sets are compared strictly.
// `extend` and `value` mutate the generated C++ instead of the graph, to show that the differential
// evaluates the values data wires carry and does not only compare records and routes.

#include "interpreted.hpp"
#include "dll_store.hpp"
#include "harness.hpp"

#include <echo/assembler/script_stage.hpp>
#include <echo/foundation/keys.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/scripting/dll_cache.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <echo/scripting/lift_switches.hpp>
#include <echo/scripting/proof_ledger.hpp>
#include <echo/scripting/recompile_oracle.hpp>
#include <echo/scripting/script_fingerprint.hpp>
#include <echo/scripting/stock_lift.hpp>

#include <windows.h>

#include "../../../tests/scratch_guard.hpp"
#include "oracle_fingerprint.hpp"

#include <algorithm>
#include <bit>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <set>
#include <tuple>
#include <unordered_map>
#include <optional>
#include <utility>
#include <random>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
namespace es = echo::script;
using echo::u64;

namespace {

struct Row {
    u64         asset{};
    std::string verdict;   // equivalent, differs, refused
    std::string stage;     // lift, codegen, compare, cache, mutation
    double      lift_s{}, gen_s{}, compare_s{};
    std::size_t nodes{}, routes{}, stock_faults{};
    std::string reason;
    std::string raw;          // --judge-raw: what the judged graph carries as Raw (raw_parts); empty when fully typed
    std::string cpp;          // es::generated_cpp_sha256 of the recompile; empty when there is none
    std::string stock_dll;    // es::stock_dll_sha256
    std::string blockers;     // --blockers-out: the lift's lift_blocker_list; empty when the lift is whole
    std::string codegen;      // --blockers-out: es::codegen_refusal_census of a recompile that was refused
    SaveSites   save_sites;   // from a compare that ran, not from the cache
    // An equivalent recompile's proof keys (census door): its census_feature_rows, and the module's key tables.
    std::string                        features;
    std::string                        fragments;   // census_fragment_rows, for the sufficiency check
    std::optional<es::GeneratedModule> proof_keys;
};

std::string hex16(u64 v) {
    char buf[17];
    std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(v));
    return buf;
}

std::string one_line(std::string s, std::size_t cap = 400) {
    for (char& c : s) {
        if (c == '\n' || c == '\r' || c == '\t') c = ' ';
    }
    return s.size() > cap ? s.substr(0, cap) : s;
}

double seconds_since(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

void change_text(es::Literal& lit) {
    if (lit.text.empty()) lit.text = "a";
    else lit.text.back() ^= 1;
    lit.empty_text = false;
}

// `cmptext`: the first text literal a reachable Compare (text) node compares, with its last character changed
// (an empty one becomes "a"): a lift that took the wrong constant. Only a pass that hands the compared input
// that constant, or one beside it, tells the two apart (--text-corpus boundary).
bool change_compared_text(es::AuthoredGraph& g, std::string& site);

// An operator node no input reaches: each of its inputs is a literal, unwired, or another such node.
bool constant_operator(const es::AuthoredGraph& g, const es::NodeCatalog& c, echo::u32 id, int depth = 0) {
    const auto n = std::find_if(g.nodes.begin(), g.nodes.end(), [&](const es::GraphNode& x) { return x.id == id; });
    const es::NodeTypeInfo* t = n == g.nodes.end() ? nullptr : c.find(n->type);
    if (t == nullptr || t->role != es::NodeRole::Operator || depth > 64) return false;
    for (const es::VariableRead& r : g.reads) {
        if (r.node == id) return false;
    }
    for (const es::DataLink& d : g.data) {
        if (d.to == id && !constant_operator(g, c, d.from, depth + 1)) return false;
    }
    return true;
}

// One literal a node holds, changed: the recompiled script must then differ from stock. An arm of a
// select whose condition is constant is skipped, since one of its arms is never taken (stock keeps
// such folded selects, `1.0 >= 0.5 ? ... : ...`).
bool change_one_literal(es::AuthoredGraph& g, const es::NodeCatalog& c, std::string& site) {
    const auto constant_condition = [&](const es::GraphNode& n) {
        if (!n.type.starts_with("Select")) return false;
        if (n.literals.contains("condition")) return true;
        for (const es::DataLink& d : g.data) {
            if (d.to == n.id && d.in_port == "condition") return constant_operator(g, c, d.from);
        }
        return true;
    };
    for (es::GraphNode& n : g.nodes) {
        const bool dead_arms = constant_condition(n);
        for (auto& [port, lit] : n.literals) {
            if (lit.type == es::PinType::Actor) continue;
            if (dead_arms && port != "condition") continue;
            if (lit.type == es::PinType::Text || lit.type == es::PinType::FixedText) change_text(lit);
            else lit.bits ^= 1;
            site = " (node " + hex16(n.id) + " " + n.type + " " + port + ")";
            return true;
        }
    }
    return false;
}

// The first vector variable's starting lanes with one bit of the last lane changed (import_vector_default).
bool change_vector_default(es::AuthoredGraph& g) {
    for (es::GraphVariable& v : g.variables) {
        if (!v.initial_vector || v.initial_vector->empty()) continue;
        v.initial_vector->back() ^= 1;
        return true;
    }
    return false;
}

// The first 2D vector a Set Variable stores whole, with its y lane changed (real2const) or each lane
// landing on the other's offset (real2lane): the recompiled script copies another constant into the
// variable, which the differential must see.
bool change_real2_store(es::AuthoredGraph& g, bool swap_lanes) {
    for (es::GraphNode& n : g.nodes) {
        const auto lit = n.type == es::kSetVariableType ? n.literals.find("value") : n.literals.end();
        if (lit == n.literals.end() || lit->second.type != es::PinType::Real2) continue;
        u64& bits = lit->second.bits;
        if (swap_lanes && (bits >> 32) == (bits & 0xFFFFFFFFull)) continue;
        bits = swap_lanes ? bits << 32 | bits >> 32 : bits ^ u64{1} << 54;
        return true;
    }
    return false;
}

// The first text variable's starting text with its last character changed: the recompiled script
// starts with another text in the variable, which the defaults comparison must see.
bool change_text_default(es::AuthoredGraph& g) {
    for (es::GraphVariable& v : g.variables) {
        if (!v.initial_text || v.initial_text->empty()) continue;
        v.initial_text->back() ^= 1;
        return true;
    }
    return false;
}

// The first text an engine expression's input holds, with its last character changed: the expression's
// Get reads another text, which the differential must see.
bool change_expression_text(es::AuthoredGraph& g, const es::NodeCatalog& c, std::string& site) {
    for (es::GraphNode& n : g.nodes) {
        const es::NodeTypeInfo* t = c.find(n.type);
        if (t == nullptr || !t->is_expression) continue;
        for (auto& [port, lit] : n.literals) {
            if (lit.type != es::PinType::Text && lit.type != es::PinType::FixedText) continue;
            if (lit.text.empty() && !lit.empty_text) continue;
            change_text(lit);
            site = " (node " + hex16(n.id) + " " + n.type + " " + port + ")";
            return true;
        }
    }
    return false;
}

// The first text a Call External Function passes, with its last character changed: the callee is
// handed another text, which the differential must see.
bool change_external_text(es::AuthoredGraph& g) {
    for (es::GraphNode& n : g.nodes) {
        if (n.type != es::kCallExternalType) continue;
        for (auto& [port, lit] : n.literals) {
            if (!es::parse_external_arg_port(port) || (lit.type != es::PinType::Text && lit.type != es::PinType::FixedText)) continue;
            change_text(lit);
            return true;
        }
    }
    return false;
}

// Every text a Call Function hands its callee, each with its last character changed: the callee's parameter
// block must carry the caller's text into the differential.
bool change_call_texts(es::AuthoredGraph& g) {
    bool changed = false;
    for (es::GraphNode& n : g.nodes) {
        if (n.type != es::kCallFunctionType) continue;
        for (auto& [port, lit] : n.literals) {
            if (lit.type != es::PinType::Text && lit.type != es::PinType::FixedText) continue;
            change_text(lit);
            changed = true;
        }
    }
    return changed;
}

// The first Set Function Output written one byte past its parameter: the caller reads its output at the
// declared offset.
bool shift_function_output(es::AuthoredGraph& g) {
    for (es::GraphNode& n : g.nodes) {
        if (n.type != es::kSetFunctionOutputType) continue;
        for (auto& [port, lit] : n.literals) {
            if (port != "output.fparam") continue;
            lit.bits += 1;
            return true;
        }
    }
    return false;
}

// The constant of the first symbol compare (Equal or Not Equal Symbol) changed: the drive must put a
// symbol input on that constant, which its patterned values never are. A compare of a symbol variable
// is taken first, then one of an engine input.
bool change_compared_symbol(es::AuthoredGraph& g, std::string& site) {
    const auto reads_variable = [&](const es::GraphNode& n) {
        return std::any_of(g.reads.begin(), g.reads.end(), [&](const es::VariableRead& r) { return r.node == n.id; });
    };
    for (const bool variable_first : {true, false}) {
        for (es::GraphNode& n : g.nodes) {
            if (n.type != "EqualSymbol" && n.type != "NotEqualSymbol") continue;
            if (variable_first && !reads_variable(n)) continue;
            for (auto& [port, lit] : n.literals) {
                if (lit.type != es::PinType::Symbol) continue;
                lit.bits ^= 1;
                site = " (node " + hex16(n.id) + " " + n.type + " " + port + ")";
                return true;
            }
        }
    }
    return false;
}

// The first wire into a text input is dropped, so the input keeps its default text: the differential must see
// the copied text go missing, and the source expression's evaluation with it.
bool drop_text_wire(es::AuthoredGraph& g, const es::NodeCatalog& catalog) {
    for (auto l = g.data.begin(); l != g.data.end(); ++l) {
        const es::GraphNode* to = g.node(l->to);
        const es::NodeTypeInfo* type = to == nullptr ? nullptr : catalog.find(to->type);
        if (type == nullptr) continue;
        for (const es::CatalogPort& p : type->ports) {
            if (p.output || p.name != l->in_port || (p.type != es::PinType::Text && p.type != es::PinType::FixedText)) continue;
            g.data.erase(l);
            return true;
        }
    }
    return false;
}

// The first actor input rebuilt from a variable's node id copies the whole variable instead
bool whole_actor_read(es::AuthoredGraph& g) {
    for (es::VariableRead& r : g.reads) {
        if (!r.port.ends_with(".nodeid")) continue;
        r.port.resize(r.port.size() - 7);
        return true;
    }
    return false;
}

// The first Send Event that sends as an actor variable's actor sends unaddressed instead: the
// differential must see the event's actor change, in the recorded send whether or not a listener hears it.
bool drop_send_actor(es::AuthoredGraph& g) {
    for (const es::GraphNode& n : g.nodes) {
        if (n.type != es::kSendEventType) continue;
        const auto read = std::find_if(g.reads.begin(), g.reads.end(), [&](const es::VariableRead& r) { return r.node == n.id && r.port == "actor"; });
        if (read == g.reads.end()) continue;
        g.reads.erase(read);
        return true;
    }
    return false;
}

// The first Send Event whose dispatch stock inlined calls event_handler instead: the threads it starts
// are the same, but stock records no send for it, so the differential must see the extra one.
bool call_inlined_send(es::AuthoredGraph& g) {
    for (es::GraphNode& n : g.nodes) {
        if (n.type == es::kSendEventType && n.literals.erase("dispatch.inline") != 0) return true;
    }
    return false;
}

// The first Call External Function stops waiting for its callee (or starts to): the thread no longer
// holds for the call, steps no update group and frees no slot itself.
bool flip_external_wait(es::AuthoredGraph& g) {
    for (es::GraphNode& n : g.nodes) {
        if (n.type != es::kCallExternalType) continue;
        es::Literal& wait = n.literals["wait"];
        wait.type = es::PinType::Bool;
        wait.bits = wait.bits != 0 ? 0 : 1;
        return true;
    }
    return false;
}

// A negated branch made plain: its true and false exits trade places.
// The first clock node reads the other clock: game time and frame time swap.
bool swap_clock(es::AuthoredGraph& g) {
    for (es::GraphNode& n : g.nodes) {
        if (n.type == "GameTime") n.type = "FrameTime";
        else if (n.type == "FrameTime") n.type = "GameTime";
        else continue;
        return true;
    }
    return false;
}

// The first On Event limit above 1 dropped: that listener runs one thread at a time again.
bool drop_listen_limit(es::AuthoredGraph& g) {
    for (es::GraphNode& n : g.nodes) {
        if (n.type != es::kOnEventType) continue;
        for (std::size_t k = 0; k < es::event_count(n); ++k) {
            if (es::listener_limit(n, k) == 1) continue;
            n.literals.erase(es::listener_literal("limit", k));
            return true;
        }
    }
    return false;
}

// The first vector wire reads another vector output of the same expression (position -> forward).
bool retarget_vector_wire(es::AuthoredGraph& g, const es::NodeCatalog& catalog) {
    for (es::DataLink& l : g.data) {
        const std::vector<es::CatalogPort> ports = es::node_ports(g, catalog, l.from);
        const auto is_vector = [](const es::CatalogPort& p) { return p.output && p.type == es::PinType::Vector; };
        const auto out = std::find_if(ports.begin(), ports.end(), [&](const es::CatalogPort& p) { return is_vector(p) && p.name == l.out_port; });
        if (out == ports.end()) continue;
        // a wire joins only equal counts, so a wider sibling would be refused before the differential sees it
        const int numbers = es::vector_numbers(g, catalog, l.from, l.out_port, true);
        for (const es::CatalogPort& p : ports) {
            if (is_vector(p) && p.name != l.out_port && es::vector_numbers(g, catalog, l.from, p.name, true) == numbers) {
                l.out_port = p.name;
                return true;
            }
        }
    }
    return false;
}

bool clear_branch_negate(es::AuthoredGraph& g) {
    for (es::GraphNode& n : g.nodes) {
        if (n.type != es::kBranchType) continue;
        const auto negate = n.literals.find("negate");
        if (negate == n.literals.end() || negate->second.bits == 0) continue;
        n.literals.erase(negate);
        return true;
    }
    return false;
}

// The first Fork made a Pass Through that keeps its exits and their links: every route stays, only the
// new threads are gone, so the body differential alone can see it. `several`: the first Fork that forks
// more than one thread.
bool unfork(es::AuthoredGraph& g, const es::NodeCatalog& catalog, bool several) {
    for (es::GraphNode& n : g.nodes) {
        if (n.type != es::kForkType) continue;
        if (n.exits.empty()) n.exits = catalog.find(es::kForkType)->exits;
        if (several && n.exits.size() < 3) continue;
        n.type = std::string(es::kPassThroughType);
        return true;
    }
    return false;
}

// One operator node's operator changed: a compare swapped for its boundary neighbour (> for >=, < for <=),
// else, with no compare in the graph, an add made a subtract. Both keep the node's ports.
// Skipped, because both sides of the boundary give the same answer there: a compare of an integer turned
// number against a fractional constant (the operand never equals it), and of two unequal constants.
enum class OperatorChange { None, Compare, Arithmetic };
bool boundary_unreachable(const es::AuthoredGraph& g, const es::GraphNode& n) {
    const auto converted = [&](const char* port) {
        for (const es::DataLink& d : g.data) {
            if (d.to != n.id || d.in_port != port) continue;
            for (const es::GraphNode& from : g.nodes) {
                if (from.id == d.from) return from.type == "IntegerToNumber";
            }
        }
        return false;
    };
    const auto constant = [&](const char* port) -> std::optional<echo::u64> {
        const auto lit = n.literals.find(port);
        if (lit == n.literals.end() || (lit->second.type != es::PinType::Real && lit->second.type != es::PinType::Int)) return std::nullopt;
        return lit->second.type == es::PinType::Real ? lit->second.bits & 0xFFFFFFFFu : lit->second.bits;
    };
    const auto fractional = [&](const char* port) {
        const auto bits = constant(port);
        if (!bits || n.literals.at(port).type != es::PinType::Real) return false;
        const float v = std::bit_cast<float>(static_cast<echo::u32>(*bits));
        return std::isfinite(v) && v != std::trunc(v);
    };
    const auto a = constant("a"), b = constant("b");
    if (a && b) return *a != *b;
    return (converted("a") && fractional("b")) || (converted("b") && fractional("a"));
}

OperatorChange change_one_operator(es::AuthoredGraph& g, echo::u32& node) {
    static constexpr std::pair<std::string_view, std::string_view> kCompareSwaps[] = {
        {"GreaterNumber", "GreaterOrEqualNumber"}, {"LessNumber", "LessOrEqualNumber"},
        {"GreaterInteger", "GreaterOrEqualInteger"}, {"LessInteger", "LessOrEqualInteger"},
    };
    static constexpr std::pair<std::string_view, std::string_view> kArithmeticFlips[] = {
        {"AddNumbers", "SubtractNumbers"}, {"AddIntegers", "SubtractIntegers"},
    };
    const auto swap_first = [&](std::span<const std::pair<std::string_view, std::string_view>> pairs) {
        for (es::GraphNode& n : g.nodes) {
            for (const auto& [a, b] : pairs) {
                if (n.type != a && n.type != b) continue;
                if (boundary_unreachable(g, n)) continue;
                n.type = std::string(n.type == a ? b : a);
                node = n.id;
                return true;
            }
        }
        return false;
    };
    return swap_first(kCompareSwaps)      ? OperatorChange::Compare
           : swap_first(kArithmeticFlips) ? OperatorChange::Arithmetic
                                          : OperatorChange::None;
}

// `fparam`: an operator input that reads the enclosing function's parameter reads the next one instead.
bool shift_function_parameter(es::AuthoredGraph& g) {
    for (es::GraphNode& n : g.nodes) {
        for (auto& [port, lit] : n.literals) {
            if (!port.ends_with(".fparam")) continue;
            lit.bits += 8;
            return true;
        }
    }
    return false;
}

// A timeline clip's first curve key moved to another value, or its window started a frame later.
bool change_clip(es::AuthoredGraph& g, bool window) {
    for (es::GraphNode& n : g.nodes) {
        if (!n.clip) continue;
        if (window) {
            n.clip->start_us += 33333;
            n.clip->end_us += 33333;
            return true;
        }
        if (n.clip->curves.empty()) continue;
        n.clip->curves[0].keys[0].value += 0.5f;
        return true;
    }
    return false;
}

// The game's own "no object" (~0) lowered as a plain 0 instead.
bool none_as_zero(es::AuthoredGraph& g) {
    for (es::GraphNode& n : g.nodes) {
        for (auto& [port, lit] : n.literals) {
            if (!lit.game_none) continue;
            lit.game_none = false;
            lit.bits = 0;
            return true;
        }
    }
    return false;
}

// A node that waits for the delayed init (stock's `delayinit`) made to run in the first pass. Only its
// flag is cleared here; drop_delayinit_yields removes the yields its expression inputs still keep.
std::optional<echo::u32> clear_delayinit(es::AuthoredGraph& g) {
    for (es::GraphNode& n : g.nodes) {
        if (!n.delayinit.value_or(false)) continue;
        n.delayinit = false;
        return n.id;
    }
    return std::nullopt;
}

// A delayed node fed by a wire gets the other yield placement: before its first expression input or
// only after it. Either flip changes which expressions stock's scenario 2 evaluates.
bool flip_early_delay(es::AuthoredGraph& g) {
    for (es::GraphNode& n : g.nodes) {
        if (!n.delayinit.value_or(false)) continue;
        const bool fed = std::any_of(g.data.begin(), g.data.end(), [&](const es::DataLink& l) { return l.to == n.id; });
        if (!fed) continue;
        n.delayinit_early = !n.delayinit_early;
        return true;
    }
    return false;
}

// An expression Set Variable's wait flipped. The lift records per write whether stock's body yields
// after the accessor, so the flip must reach the differential. A write that runs at once goes first:
// the `delayinit` class only ever clears a wait.
bool flip_expression_delayinit(es::AuthoredGraph& g, const es::NodeCatalog& c) {
    for (const bool waits : {false, true}) {
        for (es::GraphNode& n : g.nodes) {
            if (!es::set_variable_stores_expression(g, c, n.id) || es::waits_for_delayinit(g, c, n.id) != waits) continue;
            n.delayinit = !waits;
            return true;
        }
    }
    return false;
}

// Every expression input yields on a pending delayed init right after its accessor, so on a node with
// one the flag's own yield before Execute is unreachable and clearing the flag alone changes nothing.
// The node's whole wait goes: every yield in its execute function.
bool drop_delayinit_yields(std::string& cpp, echo::u32 node) {
    char head[96];
    std::snprintf(head, sizeof(head), "extern \"C\" i64 execute_node_%x(EXECUTION_THREAD& t) {\n", node);
    const std::size_t begin = cpp.find(head);
    if (begin == std::string::npos) return false;
    constexpr std::string_view yield = "if (t.needsdelayinit) return -1;";
    for (std::size_t end = cpp.find("\n}\n", begin), at = cpp.find(yield, begin); at < end; at = cpp.find(yield, at)) {
        cpp.erase(at, yield.size());
        end -= yield.size();
    }
    return true;
}

// The first On Initialize demoted to a plain End: its steps no longer run in the initialize pass.
bool demote_initialize(es::AuthoredGraph& g, std::string& site) {
    for (es::GraphNode& n : g.nodes) {
        if (n.type != es::kOnInitializeType) continue;
        n.type = std::string(es::kEndType);
        site = " (node " + hex16(n.id) + ")";
        return true;
    }
    return false;
}

// `extend`: the first sign extension made a zero extension. `value`: the lowest bit of a value a data
// wire carries flipped, whatever its type: the first expression accessor's result (a node input, a
// set-variable value, a branch condition, a listener gate), else the first variable read into a port.
// `strtext`: the same flip in the first accessor returning a string, so its first character changes.
// `boolget`: every expression `Get` hands a flag input over as its raw byte, without stock's `setne`.
// `waitsense`: every Wait Until waits while its condition holds instead of until it does.
bool mutate_source(std::string& cpp, const std::string& mutate) {
    constexpr std::string_view flip = "reinterpret_cast<unsigned char*>(&";
    if (mutate == "boolget") {
        constexpr std::string_view normalised = "= in[slot].bytes[0] != 0;";
        bool planted = false;
        for (std::size_t at = cpp.find(normalised); at != std::string::npos; at = cpp.find(normalised, at)) {
            cpp.replace(at, normalised.size(), "= in[slot].bytes[0];");
            planted = true;
        }
        return planted;
    }
    if (mutate == "waitsense") {
        constexpr std::string_view polled = "_condition(t) ? ";
        constexpr std::string_view unmet = " : -1;";
        bool planted = false;
        for (std::size_t at = cpp.find(polled); at != std::string::npos; at = cpp.find(polled, at + 1)) {
            const std::size_t pin = at + polled.size();
            const std::size_t end = cpp.find(unmet, pin);
            if (end == std::string::npos || cpp.find('\n', pin) < end) continue;
            cpp.replace(pin, end + unmet.size() - pin, "-1 : " + cpp.substr(pin, end - pin) + ";");
            planted = true;
        }
        return planted;
    }
    if (mutate == "tracewidth") {
        // a narrow variable's trace argument read as 8 raw bytes: the members after it land in the int
        constexpr std::string_view narrow = "static_cast<unsigned>(*reinterpret_cast<const unsigned char*>(";
        bool planted = false;
        for (std::size_t at = cpp.find(narrow); at != std::string::npos; at = cpp.find(narrow, at + 1)) {
            cpp.replace(at, narrow.size(), "(*reinterpret_cast<const u64*>(");
            planted = true;
        }
        return planted;
    }
    if (mutate == "actorindex" || mutate == "actornodeid") {
        // an actor stored from a parameter (actorindex) or an expression's node id (actornodeid) without stock's
        // -1 index words; one form per mutant so a script holding both proves each form's words are compared
        constexpr std::string_view fill = R"( copy_bytes(reinterpret_cast<char*>(&)";
        constexpr std::string_view words = R"() + 8, "\xff\xff\xff\xff\xff\xff", 6);)";
        const std::string_view nodeid = mutate == "actorindex"
                                            ? ".nodeid = *reinterpret_cast<const i64*>(static_cast<const char*>(t.functioncalldata)"
                                            : ".nodeid, &v, 8);";
        bool planted = false;
        for (std::size_t at = cpp.find(nodeid); at != std::string::npos; at = cpp.find(nodeid, at + 1)) {
            const std::size_t start = cpp.find(fill, at);
            const std::size_t end = start == std::string::npos ? start : cpp.find(words, start);
            if (end == std::string::npos || cpp.find('\n', at) < end) continue;
            cpp.erase(start, end + words.size() - start);
            planted = true;
        }
        return planted;
    }
    if (mutate == "repeatpark") {
        // a thread parked on a repeat or a for loop saved and loaded without the loop's node buffer and state
        bool planted = false;
        for (const std::string_view call : {"parks_loop_state(static_cast<u64>(t.currentnode))", "parks_loop_state(read_u64(p + 8))"}) {
            for (std::size_t at = cpp.find(call); at != std::string::npos; at = cpp.find(call, at)) {
                cpp.replace(at, call.size(), "false");
                planted = true;
            }
        }
        return planted;
    }
    if (mutate == "actorwhole") {
        // a whole actor copied from a parameter (47c2e4e4) planted in the node-id parameter form: what lowering
        // emitted when it took every actor parameter for a node id
        constexpr std::string_view head = "copy_bytes(&d->actor_";
        constexpr std::string_view from = ", static_cast<const char*>(t.functioncalldata) + ";
        constexpr std::string_view whole = ", 24);";
        bool planted = false;
        for (std::size_t at = cpp.find(head); at != std::string::npos; at = cpp.find(head, at + 1)) {
            const std::size_t line_end = cpp.find('\n', at);
            const std::size_t dst_end = cpp.find(from, at);
            const std::size_t offset_end = dst_end == std::string::npos ? dst_end : cpp.find(whole, dst_end);
            if (offset_end == std::string::npos || line_end < offset_end) continue;
            const std::size_t dst_at = at + head.size() - std::string_view("d->actor_").size();
            const std::string dst = cpp.substr(dst_at, dst_end - dst_at);
            const std::string offset = cpp.substr(dst_end + from.size(), offset_end - dst_end - from.size());
            cpp.replace(at, offset_end + whole.size() - at,
                        dst + ".nodeid = *reinterpret_cast<const i64*>(static_cast<const char*>(t.functioncalldata) + " + offset +
                            "); copy_bytes(reinterpret_cast<char*>(&" + dst + R"() + 8, "\xff\xff\xff\xff\xff\xff", 6);)");
            planted = true;
        }
        return planted;
    }
    if (mutate == "shuffleorder") {
        // the rest of the reshuffle dealt before its opener is drawn: the same steps in the other order
        bool planted = false;
        for (std::size_t at = cpp.find("const unsigned opener = "); at != std::string::npos; at = cpp.find("const unsigned opener = ", at + 1)) {
            const std::size_t opener_line = cpp.rfind('\n', at) + 1;
            const std::size_t deal = cpp.find("NRadUtils::Shuffle(", at);
            const std::size_t ret = cpp.find("return ", at);
            if (deal == std::string::npos || deal > ret) continue;
            const std::size_t deal_line = cpp.rfind('\n', deal) + 1;
            const std::size_t deal_end = cpp.find('\n', deal) + 1;
            const std::string moved = cpp.substr(deal_line, deal_end - deal_line);
            cpp.erase(deal_line, deal_end - deal_line);
            cpp.insert(opener_line, moved);
            at = opener_line + moved.size();
            planted = true;
        }
        return planted;
    }
    if (mutate == "extend") {
        constexpr std::string_view sign_extend = "static_cast<u64>(static_cast<i64>(";
        const std::size_t at = cpp.find(sign_extend);
        if (at == std::string::npos) return false;
        cpp.replace(at, sign_extend.size(), "static_cast<u64>(static_cast<unsigned>(");
        return true;
    }
    constexpr std::string_view accessor = " expression_";
    for (std::size_t at = cpp.find(accessor); at != std::string::npos; at = cpp.find(accessor, at + 1)) {
        const std::size_t line = cpp.rfind('\n', at) + 1;
        const std::size_t open = cpp.find("(EXECUTION_THREAD& t) {\n", at);
        if (cpp.compare(line, 7, "static ") != 0 || open == std::string::npos || cpp.find('\n', at) < open) continue;
        const std::string type = cpp.substr(line + 7, at - line - 7);
        if (mutate == "strtext" && type != "string_t") continue;
        const std::size_t end = cpp.find("\n}\n", open);
        const std::size_t ret = end == std::string::npos ? end : cpp.rfind("\n    return ", end);
        if (ret == std::string::npos || ret < open) return false;
        const std::string result = cpp.substr(ret + 12, end - 1 - (ret + 12));   // without its ';'
        cpp.replace(ret, end - ret, "\n    " + type + " r_ = " + result + "; " + std::string(flip) + "r_)[0] ^= 1; return r_;");
        return true;
    }
    if (mutate == "strtext") return false;
    for (std::size_t at = cpp.find("\n    n.m_"); at != std::string::npos; at = cpp.find("\n    n.m_", at + 1)) {
        const std::size_t eq = cpp.find(" = d->", at);
        const std::size_t eol = cpp.find('\n', at + 1);
        if (eq == std::string::npos || eq > eol) continue;
        const std::string member = cpp.substr(at + 5, eq - at - 5);
        cpp.insert(eol, " " + std::string(flip) + member + ")[0] ^= 1;");
        return true;
    }
    return false;
}

// One of a node's own exit pins (a stock pin its catalogue entry lacks) dropped with the links through it.
bool drop_own_exit(es::AuthoredGraph& g) {
    for (es::GraphNode& n : g.nodes) {
        for (std::size_t i = 0; i < n.exits.size(); ++i) {
            const echo::u32 ordinal = n.exits[i].ordinal;
            const auto through = [&](const es::ExecLink& l) { return l.from == n.id && l.exit == ordinal; };
            if (std::none_of(g.links.begin(), g.links.end(), through)) continue;
            std::erase_if(g.links, through);
            n.exits.erase(n.exits.begin() + static_cast<std::ptrdiff_t>(i));
            return true;
        }
    }
    return false;
}

// The first exit pin a node keeps beyond its catalogue entry (import adds the pins stock leaves by) is
// dropped, with any link through it: the module loses that pin's route.
bool drop_extra_pin(es::AuthoredGraph& g, const es::NodeCatalog& catalog) {
    for (es::GraphNode& n : g.nodes) {
        const es::NodeTypeInfo* entry = catalog.find(n.type);
        if (entry == nullptr) continue;
        for (std::size_t i = 0; i < n.exits.size(); ++i) {
            const echo::u32 ordinal = n.exits[i].ordinal;
            const auto listed = [&](const es::CatalogExit& x) { return x.ordinal == ordinal; };
            if (std::any_of(entry->exits.begin(), entry->exits.end(), listed)) continue;
            std::erase_if(g.links, [&](const es::ExecLink& l) { return l.from == n.id && l.exit == ordinal; });
            n.exits.erase(n.exits.begin() + static_cast<std::ptrdiff_t>(i));
            return true;
        }
    }
    return false;
}

// A text Set Variable stores another text: the first one wired from an expression takes the wire of the
// next one whose source differs, or the first one set from the function's parameter reads 4 bytes on.
bool retarget_text_set(es::AuthoredGraph& g) {
    const auto text_set = [&](const es::GraphNode& n) {
        if (n.type != es::kSetVariableType) return false;
        const auto v = std::find_if(g.variables.begin(), g.variables.end(), [&](const es::GraphVariable& x) { return x.name == n.variable; });
        return v != g.variables.end() && v->kind == es::VarKind::String;
    };
    std::vector<es::DataLink*> wires;
    for (es::DataLink& l : g.data) {
        const es::GraphNode* to = g.node(l.to);
        if (to != nullptr && l.in_port == "value" && text_set(*to)) wires.push_back(&l);
    }
    for (std::size_t i = 1; i < wires.size(); ++i) {
        if (wires[i]->from == wires[0]->from && wires[i]->out_port == wires[0]->out_port) continue;
        wires[0]->from = wires[i]->from;
        wires[0]->out_port = wires[i]->out_port;
        return true;
    }
    for (es::GraphNode& n : g.nodes) {
        const auto param = n.literals.find("value.fparam");
        if (param == n.literals.end() || !text_set(n)) continue;
        param->second.bits += 4;
        return true;
    }
    return false;
}

// A listener folded onto the node it starts loses its actor variable filter, so it hears every sender.
bool drop_listener_actor(es::AuthoredGraph& g) {
    for (const es::GraphEntryFold& f : g.entry_folds) {
        const auto filter = [&](const es::VariableRead& r) { return r.node == f.on_event && r.port == "actor"; };
        if (std::erase_if(g.reads, filter) != 0) return true;
    }
    return false;
}

// An On Event loses its level actor filter, which lower() writes as each listener's actor_const.
bool drop_listener_actor_const(es::AuthoredGraph& g) {
    for (es::GraphNode& n : g.nodes) {
        if (n.type == es::kOnEventType && n.literals.erase("actor") != 0) return true;
    }
    return false;
}

// A Switch's first case that a value can reach (its key is not the ~0 the switch sends to the default
// first) and that leaves elsewhere than the default leaves by the default instead: the differential's pass
// with the variable on that key must see the route change.
bool merge_switch_case(es::AuthoredGraph& g) {
    for (es::GraphNode& n : g.nodes) {
        if (n.type != es::kSwitchType) continue;
        const auto fallback = n.literals.find("default");
        if (fallback == n.literals.end()) continue;
        // Two exits wired to the same nodes are one route: merging them would be an equivalent mutant.
        const auto targets = [&](u64 pin_hash) {
            std::vector<echo::u32> to;
            for (const es::CatalogExit& x : n.exits) {
                if (x.name_hash != pin_hash) continue;
                for (const es::ExecLink& l : g.links)
                    if (l.from == n.id && l.exit == x.ordinal) to.push_back(l.to);
            }
            std::sort(to.begin(), to.end());
            return to;
        };
        const std::vector<echo::u32> default_targets = targets(fallback->second.bits);
        for (std::size_t i = 0, cases = es::switch_case_count(n); i < cases; ++i) {
            const auto key = n.literals.find(es::switch_case_port(i, "key"));
            const auto pin = n.literals.find(es::switch_case_port(i, "pin"));
            if (pin == n.literals.end() || key->second.bits == ~u64{0} || pin->second.bits == fallback->second.bits) continue;
            if (targets(pin->second.bits) == default_targets) continue;
            pin->second.bits = fallback->second.bits;
            return true;
        }
    }
    return false;
}

// An On Event loses the wire into its gate, so every thread its listeners start runs.
bool drop_listener_gate(es::AuthoredGraph& g) {
    const auto gate = [&](const es::DataLink& l) {
        const es::GraphNode* n = g.node(l.to);
        return l.in_port == "shouldexecute" && n != nullptr && n->type == es::kOnEventType;
    };
    const auto it = std::find_if(g.data.begin(), g.data.end(), gate);
    if (it == g.data.end()) return false;
    g.data.erase(it);
    return true;
}

// A While loses what feeds its condition, so it loops until its thread ends as SCRIPTLIFT32's codegen did.
bool drop_while_condition(es::AuthoredGraph& g) {
    const auto is_while = [&](echo::u32 id) {
        const es::GraphNode* n = g.node(id);
        return n != nullptr && n->type == es::kWhileType;
    };
    if (const auto it = std::find_if(g.data.begin(), g.data.end(),
                                     [&](const es::DataLink& l) { return l.in_port == "condition" && is_while(l.to); });
        it != g.data.end()) {
        g.data.erase(it);
        return true;
    }
    const auto read = std::find_if(g.reads.begin(), g.reads.end(),
                                   [&](const es::VariableRead& r) { return r.port == "condition" && is_while(r.node); });
    if (read == g.reads.end()) return false;
    g.reads.erase(read);
    return true;
}

// `bitwise`: one reachable integer And, Or or Xor becomes the next of the three.
bool rotate_one_bitwise(es::AuthoredGraph& g) {
    static constexpr std::string_view kRing[] = {"BitwiseAndIntegers", "BitwiseOrIntegers", "BitwiseXorIntegers"};
    for (es::GraphNode& n : g.nodes) {
        for (std::size_t i = 0; i < std::size(kRing); ++i) {
            if (n.type != kRing[i] || boundary_unreachable(g, n)) continue;
            n.type = std::string(kRing[(i + 1) % std::size(kRing)]);
            return true;
        }
    }
    return false;
}

// `seltext` / `strcat`: one reachable Select (text) with two different arms has them swapped, or one
// Concatenate (text) with two different operands joins them the other way round.
// `settext` asks for one whose result a text Set Variable stores. `veccomp` swaps a vector Set Variable's
// x and y component inputs.
bool swap_two_inputs(es::AuthoredGraph& g, std::string_view type, const std::string& first, const std::string& second,
                     bool into_set_variable = false) {
    const auto stored_by_set_variable = [&](const es::GraphNode& n) {
        return std::any_of(g.data.begin(), g.data.end(), [&](const es::DataLink& l) {
            if (l.from != n.id || l.in_port != "value") return false;
            const auto to = std::find_if(g.nodes.begin(), g.nodes.end(), [&](const es::GraphNode& m) { return m.id == l.to; });
            return to != g.nodes.end() && to->type == es::kSetVariableType;
        });
    };
    for (es::GraphNode& n : g.nodes) {
        if (n.type != type || boundary_unreachable(g, n)) continue;
        if (into_set_variable && !stored_by_set_variable(n)) continue;
        const auto arm = [&](std::string_view port) {
            std::string fed;
            for (const es::DataLink& l : g.data) {
                if (l.to == n.id && l.in_port == port) fed = "wire " + std::to_string(l.from) + " " + l.out_port;
            }
            for (const es::VariableRead& r : g.reads) {
                if (r.node == n.id && r.port == port) fed = "read " + r.variable;
            }
            const auto lit = n.literals.find(std::string(port));
            return fed.empty() ? "text " + (lit == n.literals.end() ? std::string{} : lit->second.text) : fed;
        };
        if (arm(first) == arm(second)) continue;
        const auto swap_port = [&](std::string& port) {
            if (port == first) port = second;
            else if (port == second) port = first;
        };
        for (es::DataLink& l : g.data) {
            if (l.to == n.id) swap_port(l.in_port);
        }
        for (es::VariableRead& r : g.reads) {
            if (r.node == n.id) swap_port(r.port);
        }
        auto one = n.literals.extract(first), two = n.literals.extract(second);
        if (one) n.literals[second] = one.mapped();
        if (two) n.literals[first] = two.mapped();
        return true;
    }
    return false;
}

// `extarg`: an external call loses the wire into an argument its own accessor computes, so the argument is
// passed as its default.
bool drop_external_argument_wire(es::AuthoredGraph& g) {
    const auto it = std::find_if(g.data.begin(), g.data.end(), [&](const es::DataLink& l) {
        const es::GraphNode* n = g.node(l.to);
        return n != nullptr && n->type == es::kCallExternalType && l.in_port.starts_with("arg.") && !boundary_unreachable(g, *n);
    });
    if (it == g.data.end()) return false;
    g.data.erase(it);
    return true;
}

// `imulhi` / `ishr` / `safediv` / `rseed`: one reachable operator node becomes its near twin (Multiply
// (integer), the signed Shift Right, the plain Divide, the thread's start time), as a lowering that lost the
// high half, the zero fill, stock's divide-by-zero rule or the graph's random seed would compute.
bool retype_one_operator(es::AuthoredGraph& g, std::string_view from, std::string_view to) {
    for (es::GraphNode& n : g.nodes) {
        if (n.type != from || boundary_unreachable(g, n)) continue;
        n.type = std::string(to);
        return true;
    }
    return false;
}

bool change_compared_text(es::AuthoredGraph& g, std::string& site) {
    for (es::GraphNode& n : g.nodes) {
        if ((n.type != "CompareText" && n.type != "CompareTextIgnoreCase") || boundary_unreachable(g, n)) continue;
        for (auto& [port, lit] : n.literals) {
            if (lit.type != es::PinType::Text && lit.type != es::PinType::FixedText) continue;
            const bool wired = std::any_of(g.data.begin(), g.data.end(), [&](const es::DataLink& d) { return d.to == n.id && d.in_port == port; });
            if (wired) continue;
            change_text(lit);
            site = " (node " + hex16(n.id) + " " + n.type + " " + port + ")";
            return true;
        }
    }
    return false;
}

// `s0`: one reachable First Character Code (text) reads as 0 in every input it feeds, as an empty text would.
bool zero_first_character(es::AuthoredGraph& g, const es::NodeCatalog& c) {
    for (const es::GraphNode& n : g.nodes) {
        if (n.type != "TextFirstCharacter" || boundary_unreachable(g, n)) continue;
        bool fed = false;
        for (auto it = g.data.begin(); it != g.data.end();) {
            es::GraphNode* to = it->from == n.id ? g.node(it->to) : nullptr;
            const es::NodeTypeInfo* consumer = to == nullptr ? nullptr : c.find(to->type);
            if (consumer == nullptr) {
                ++it;
                continue;
            }
            const auto port = std::find_if(consumer->ports.begin(), consumer->ports.end(),
                                           [&](const es::CatalogPort& p) { return !p.output && p.name == it->in_port; });
            if (port == consumer->ports.end()) {
                ++it;
                continue;
            }
            to->literals[it->in_port] = es::Literal{port->type, 0, {}, false};
            it = g.data.erase(it);
            fed = true;
        }
        if (fed) return true;
    }
    return false;
}

// `exprop`: an engine expression's input computed by an operator chain gets a zero constant instead, as a
// lowering that dropped the chain would leave it (an unset input is refused before the differential).
bool zero_operator_into_expression(es::AuthoredGraph& g, const es::NodeCatalog& c) {
    for (auto it = g.data.begin(); it != g.data.end(); ++it) {
        es::GraphNode* from = g.node(it->from);
        es::GraphNode* to = g.node(it->to);
        const es::NodeTypeInfo* source = from == nullptr ? nullptr : c.find(from->type);
        const es::NodeTypeInfo* consumer = to == nullptr ? nullptr : c.find(to->type);
        if (source == nullptr || consumer == nullptr || source->role != es::NodeRole::Operator || !consumer->is_expression ||
            boundary_unreachable(g, *from)) {
            continue;
        }
        const auto port = std::find_if(consumer->ports.begin(), consumer->ports.end(),
                                       [&](const es::CatalogPort& p) { return !p.output && p.name == it->in_port; });
        if (port == consumer->ports.end()) continue;
        const bool text = port->type == es::PinType::Text || port->type == es::PinType::FixedText;
        to->literals[it->in_port] = es::Literal{port->type, 0, {}, text};
        g.data.erase(it);
        return true;
    }
    return false;
}

// A defect planted in the emitted C++, as a codegen bug would leave it: load_graph forgets one variable
// (`savevar`) or the node each restored thread stands on (`savethread`), or a function shutdown frees its
// threads without running their nodes (`shutdown`). It is planted only where the drive reaches it: a
// variable saved with a value other than a fresh graph's, a running thread, or a shutdown that logged a
// call in stock. Empty when planted, else why there is no site.
std::string plant_code_mutant(std::string& cpp, const std::string& kind, const SaveSites& sites) {
    if (kind == "realdivlog") {
        // the recompiled realdiv logs a zero divisor twice, where the game logs it once
        const std::size_t helper = cpp.find("static float xf_realdiv(");
        const std::size_t at = helper == std::string::npos ? helper : cpp.find("(write_log)(", helper);
        if (at == std::string::npos) return "no realdiv helper";
        const std::size_t line = cpp.rfind('\n', at) + 1, end = cpp.find('\n', at) + 1;
        cpp.insert(end, cpp.substr(line, end - line));
        return {};
    }
    if (kind == "setyield") {
        // a Set Function Output that writes while its accessor still waits on a delayed init
        const std::string yield = "if (t.needsdelayinit) return -1; char* out = static_cast<char*>(t.functioncalldata) + ";
        const std::size_t at = cpp.find(yield);
        if (at == std::string::npos) return "no Set Function Output that yields on a delayed init";
        cpp.erase(at, yield.find("char* out"));
        return {};
    }
    if (kind == "shutdown") {
        if (sites.shutdown_logged == 0) return "no function shutdown logged a call in stock";
        const std::string runs = "            if (execute_node(t) == -1) again = true;\n            else free_thread(t);\n";
        const std::size_t at = cpp.find(runs);
        if (at == std::string::npos) return "no function shutdown that runs its threads";
        cpp.replace(at, runs.size(), "            free_thread(t);\n");
        return {};
    }
    const std::size_t load = cpp.find("static void load_graph(");
    if (load == std::string::npos) return "no load_graph";
    if (sites.threads < 0) return "stock made no save";
    std::size_t at = std::string::npos;
    if (kind == "savevar") {
        for (const echo::u64 key : sites.changed) {
            char test[48];
            std::snprintf(test, sizeof test, "if (key == 0x%016llxULL) ", static_cast<unsigned long long>(key));
            for (std::size_t hit = cpp.find(test, load); hit != std::string::npos && at == std::string::npos;
                 hit = cpp.find(test, hit + 1)) {
                const std::string line = cpp.substr(hit, cpp.find('\n', hit) - hit);
                for (const char* restore : {") copy_bytes(&d->", ") read_text(d->", " = p[8] != 0;"}) {
                    if (line.find(restore) != std::string::npos) at = hit;
                }
            }
            if (at != std::string::npos) break;
        }
        if (at == std::string::npos) return "no variable is saved with a value other than a fresh graph's";
    } else {
        if (sites.threads == 0) return "no thread runs when the graph is saved";
        at = cpp.find("t->currentnode = read_i64(p + 8);", load);
        if (at == std::string::npos) return "no thread restore";
    }
    const std::size_t begin = cpp.rfind('\n', at) + 1;
    cpp.erase(begin, cpp.find('\n', at) + 1 - begin);
    return {};
}

std::map<u64, u64> match_nodes(const es::AuthoredGraph& stock, const es::AuthoredGraph& ours);

// Whether `after` is `before` with its nodes renamed: every exec and data link of `before`, renamed through
// the structural match, is a link of `after`.
bool only_renamed(const es::AuthoredGraph& before, const es::AuthoredGraph& after) {
    const std::map<u64, u64> match = match_nodes(before, after);
    const auto renamed = [&](echo::u32 id) {
        const auto it = match.find(id);
        return it == match.end() ? u64{id} : it->second;
    };
    std::multiset<std::tuple<u64, u64, u64>> want, have;
    for (const es::ExecLink& l : before.links) want.emplace(renamed(l.from), l.exit, renamed(l.to));
    for (const es::ExecLink& l : after.links) have.emplace(l.from, l.exit, l.to);
    std::multiset<std::tuple<u64, std::string, u64, std::string>> want_data, have_data;
    for (const es::DataLink& d : before.data) want_data.emplace(renamed(d.from), d.out_port, renamed(d.to), d.in_port);
    for (const es::DataLink& d : after.data) have_data.emplace(d.from, d.out_port, d.to, d.in_port);
    return want == have && want_data == have_data;
}

// Two exec links from different nodes to different targets trade targets. A trade between nodes in
// symmetric places only renames them, which is not a change of behaviour, so it is passed over.
bool swap_two_links(es::AuthoredGraph& g) {
    for (std::size_t i = 0; i < g.links.size(); ++i) {
        for (std::size_t j = i + 1; j < g.links.size(); ++j) {
            if (g.links[i].to == g.links[j].to || g.links[i].from == g.links[j].from) continue;
            es::AuthoredGraph swapped = g;
            std::swap(swapped.links[i].to, swapped.links[j].to);
            if (only_renamed(g, swapped)) continue;
            g = std::move(swapped);
            return true;
        }
    }
    return false;
}

// Two wires into components of one vector input trade sources, so x reads what y read and y what x read.
bool swap_component_sources(es::AuthoredGraph& g) {
    const auto vector_of = [](const std::string& port) -> std::string_view {
        const bool component = port.size() > 2 && port[port.size() - 2] == '.' && std::string_view("xyzw").find(port.back()) != std::string_view::npos;
        return component ? std::string_view(port).substr(0, port.size() - 2) : std::string_view();
    };
    for (std::size_t i = 0; i < g.data.size(); ++i) {
        for (std::size_t j = i + 1; j < g.data.size(); ++j) {
            es::DataLink& a = g.data[i];
            es::DataLink& b = g.data[j];
            if (a.to != b.to || vector_of(a.in_port).empty() || vector_of(a.in_port) != vector_of(b.in_port)) continue;
            if (a.from == b.from && a.out_port == b.out_port) continue;
            std::swap(a.from, b.from);
            std::swap(a.out_port, b.out_port);
            return true;
        }
    }
    return false;
}

// `evalorder`: a vector component's stock body with two engine leaves of different nodes side by side
// has them swapped. The value is the same; only the order the accessor evaluates the nodes in changes.
bool swap_vector_leaf_order(es::AuthoredGraph& g) {
    for (es::GraphOperatorOrder& o : g.operator_orders) {
        const std::string& port = o.port;
        if (port.size() < 3 || port[port.size() - 2] != '.' || std::string_view("xyzw").find(port.back()) == std::string_view::npos) continue;
        std::vector<std::string> steps;   // steps[0] is the `op:<type>` header, steps[k] the value #k-1
        std::size_t at = 0;
        for (std::size_t semi; (semi = o.body.find(';', at)) != std::string::npos; at = semi + 1) steps.push_back(o.body.substr(at, semi - at));
        steps.push_back(o.body.substr(at));
        const auto leaf_node = [&](std::size_t k) {
            return steps[k].starts_with("port node_") ? steps[k].substr(0, steps[k].find(' ', 10)) : std::string();
        };
        for (std::size_t k = 1; k + 1 < steps.size(); ++k) {
            const std::string a = leaf_node(k), b = leaf_node(k + 1);
            if (a.empty() || b.empty() || a == b) continue;
            std::swap(steps[k], steps[k + 1]);
            const std::string ra = "#" + std::to_string(k - 1), rb = "#" + std::to_string(k);
            for (std::size_t s = k + 2; s < steps.size(); ++s) {
                std::istringstream tokens(steps[s]);
                std::string token, renamed;
                while (tokens >> token) renamed += (renamed.empty() ? "" : " ") + (token == ra ? rb : token == rb ? ra : token);
                steps[s] = renamed;
            }
            o.body = steps[0];
            for (std::size_t s = 1; s < steps.size(); ++s) o.body += ";" + steps[s];
            return true;
        }
    }
    return false;
}

// `thendrop`: the first Evaluate Then loses the wire into its `evaluate` input, so the engine node it kept for its
// effect is no longer evaluated. The value is the same; only the evaluation is gone.
bool drop_then_evaluation(es::AuthoredGraph& g, const es::NodeCatalog& catalog) {
    for (auto l = g.data.begin(); l != g.data.end(); ++l) {
        const es::GraphNode* to = g.node(l->to);
        const es::NodeTypeInfo* type = to == nullptr ? nullptr : catalog.find(to->type);
        if (type == nullptr || type->role != es::NodeRole::Operator || type->steps != std::vector<std::string>{"then 0 1"} || l->in_port != "evaluate") continue;
        g.data.erase(l);
        return true;
    }
    return false;
}

bool has_raw_records(const es::AuthoredGraph& g) {
    return !g.raw_edges.empty() || !g.raw_functions.empty() ||
           std::any_of(g.nodes.begin(), g.nodes.end(), [](const es::GraphNode& n) { return n.raw.has_value(); });
}

// An operator body names each engine-expression leaf `port node_<hex id> <member>`, as lower() writes it.
template <typename Move>
std::string renamed_leaves(const std::string& body, const Move& moved) {
    static constexpr std::string_view kLeaf = "port node_";
    std::string out;
    std::size_t at = 0;
    for (std::size_t leaf = body.find(kLeaf); leaf != std::string::npos; leaf = body.find(kLeaf, at)) {
        const std::size_t digits = leaf + kLeaf.size();
        std::size_t end = digits;
        while (end < body.size() && std::isxdigit(static_cast<unsigned char>(body[end]))) ++end;
        out.append(body, at, digits - at);
        if (end > digits) {
            char id[16];
            std::snprintf(id, sizeof id, "%x", moved(static_cast<echo::u32>(std::stoul(body.substr(digits, end - digits), nullptr, 16))));
            out += id;
        }
        at = end;
    }
    return out.append(body, at, std::string::npos);
}

// Every node id moved through one bijection of u32 (an odd multiplier), consistently everywhere it is
// referenced: only the numbering changes, so the recompile must still count as equivalent.
bool renumber_nodes(es::AuthoredGraph& g) {
    if (g.nodes.empty() || has_raw_records(g)) return false;
    const auto moved = [](echo::u32 id) { return id * 2654435761u ^ 0x9E3779B9u; };
    std::set<u64> node_ids;
    for (const es::GraphNode& n : g.nodes) node_ids.insert(n.id);
    for (es::GraphNode& n : g.nodes) n.id = moved(n.id);
    for (es::ExecLink& l : g.links) l.from = moved(l.from), l.to = moved(l.to);
    for (es::DataLink& d : g.data) d.from = moved(d.from), d.to = moved(d.to);
    for (es::VariableRead& r : g.reads) r.node = moved(r.node);
    for (es::GraphFunction& f : g.functions) f.entry = moved(f.entry);
    for (es::GraphAccessorOrder& a : g.accessor_orders) a.node = moved(a.node);
    for (es::GraphOperatorOrder& a : g.operator_orders) {
        a.node = moved(a.node);
        a.body = renamed_leaves(a.body, moved);
    }
    for (es::PlayLink& p : g.plays) p.from = moved(p.from), p.to = moved(p.to);
    for (es::GraphEntryFold& f : g.entry_folds) f.on_event = moved(f.on_event), f.target = moved(f.target);
    // A counter row names its listener node; its group, and a lone counter's key, are stock's save keys,
    // which are node ids too (the node that starts the listener, the listener itself) or event names.
    const auto moved_if_node = [&](u64& id) {
        if (node_ids.count(id)) id = moved(static_cast<echo::u32>(id));
    };
    for (es::SaveCounter& c : g.save_counters) {
        moved_if_node(c.node);
        moved_if_node(c.group);
        moved_if_node(c.key);
    }
    // Comments share the node id space (next_id()); the bijection keeps the two apart.
    for (es::GraphComment& c : g.comments) c.id = moved(c.id);
    if (g.entry_order) {
        for (u64& e : *g.entry_order) e = moved(static_cast<echo::u32>(e));
    }
    return true;
}

// Drops every variable no node and no read names. The engine still sets and gets each one by name, so
// the differential must catch the loss.
bool drop_unread_variables(es::AuthoredGraph& g) {
    if (has_raw_records(g)) return false;
    std::set<std::string> named;
    for (const es::GraphNode& n : g.nodes) named.insert(n.variable);
    for (const es::VariableRead& r : g.reads) named.insert(r.variable);
    return std::erase_if(g.variables, [&](const es::GraphVariable& v) { return !named.count(v.name); }) > 0;
}

// A number variable splatted into a vector input (import_scalar_splat) loses its .y read, so .y keeps its default.
bool drop_splat_component(es::AuthoredGraph& g) {
    for (auto y = g.reads.begin(); y != g.reads.end(); ++y) {
        if (!y->port.ends_with(".y")) continue;
        const std::string x_port = y->port.substr(0, y->port.size() - 2) + ".x";
        const bool splatted = std::any_of(g.reads.begin(), g.reads.end(), [&](const es::VariableRead& r) {
            return r.node == y->node && r.variable == y->variable && r.port == x_port;
        });
        if (!splatted) continue;
        g.reads.erase(y);
        return true;
    }
    return false;
}

// A vector variable read lane by lane into a vector input (import_vector_lanes) has its x and y lanes swapped.
bool swap_vector_lanes(es::AuthoredGraph& g) {
    for (es::VariableRead& x : g.reads) {
        if (x.component != "x" || !x.port.ends_with(".x")) continue;
        const std::string y_port = x.port.substr(0, x.port.size() - 2) + ".y";
        const auto y = std::find_if(g.reads.begin(), g.reads.end(), [&](const es::VariableRead& r) {
            return r.node == x.node && r.variable == x.variable && r.port == y_port && r.component == "y";
        });
        if (y == g.reads.end()) continue;
        std::swap(x.component, y->component);
        return true;
    }
    return false;
}

// A wire from a 2D vector output moves to a sibling 2D vector output of the same node.
bool retarget_real2_wire(es::AuthoredGraph& g, const es::NodeCatalog& catalog) {
    for (es::DataLink& l : g.data) {
        const es::GraphNode* from = g.node(l.from);
        const es::NodeTypeInfo* e = from != nullptr ? catalog.find(from->type) : nullptr;
        if (e == nullptr) continue;
        const auto is_real2 = [&](const es::CatalogPort& p) { return p.output && p.type == es::PinType::Real2; };
        const bool wired = std::any_of(e->ports.begin(), e->ports.end(), [&](const es::CatalogPort& p) { return is_real2(p) && p.name == l.out_port; });
        if (!wired) continue;
        for (const es::CatalogPort& p : e->ports) {
            if (is_real2(p) && p.name != l.out_port) {
                l.out_port = p.name;
                return true;
            }
        }
    }
    return false;
}

// A Call Function argument computed by a wire (funcall_computed_arg) loses the wire, so the callee gets 0.
bool drop_call_argument_wire(es::AuthoredGraph& g) {
    const auto it = std::find_if(g.data.begin(), g.data.end(), [&](const es::DataLink& l) {
        const es::GraphNode* n = g.node(l.to);
        return n != nullptr && n->type == es::kCallFunctionType && !boundary_unreachable(g, *n);
    });
    if (it == g.data.end()) return false;
    g.data.erase(it);
    return true;
}

// The node, link, data, variable and read records in reverse order: only the record order changes.
bool reorder_records(es::AuthoredGraph& g) {
    if (g.nodes.size() < 2 || has_raw_records(g)) return false;
    std::reverse(g.nodes.begin(), g.nodes.end());
    std::reverse(g.links.begin(), g.links.end());
    std::reverse(g.data.begin(), g.data.end());
    std::reverse(g.variables.begin(), g.variables.end());
    std::reverse(g.reads.begin(), g.reads.end());
    return true;
}

// Stock's node id -> ours, matched by structure rather than by number: each node's own content (type,
// literals, variable, the reads into it, the functions and entry slots it starts), refined by its
// neighbours' through exec and data links until the classes stop splitting. Where a class still holds
// several nodes on both sides (identical nodes in symmetric places), one pair is fixed -- the same id on
// both sides when there is one -- and both graphs are refined again, so the pairs that follow agree with
// its links. What is left pairs in id order. A wrong match only renames, so it can make a difference
// appear but never hide one.
std::map<u64, u64> match_nodes(const es::AuthoredGraph& stock, const es::AuthoredGraph& ours) {
    using Labels = std::map<echo::u32, u64>;
    const auto initial = [](const es::AuthoredGraph& g) {
        std::map<echo::u32, std::string> own;
        for (const es::GraphNode& n : g.nodes) {
            std::string s = n.type + "|" + n.variable + (n.delayinit.value_or(false) ? "|d" : "|-");
            for (const auto& [port, lit] : n.literals) {
                s += "|" + port + "=" + std::to_string(static_cast<int>(lit.type)) + ":" + std::to_string(lit.bits) + ":" + lit.text +
                     (lit.game_none ? ":n" : "");
            }
            // the pin name tells apart End nodes that differ only in the event they raise
            for (const es::CatalogExit& x : n.exits) s += "|x" + std::to_string(x.ordinal) + ":" + std::to_string(x.name_hash);
            if (n.clip) {
                s += "|c" + std::to_string(n.clip->start_us) + ":" + std::to_string(n.clip->end_us) + ":" +
                     std::to_string(n.clip->length_us) + ":" + std::to_string(n.clip->curves.size());
            }
            own[n.id] = s;
        }
        std::multimap<echo::u32, std::string> extra;
        for (const es::VariableRead& r : g.reads) extra.emplace(r.node, "r" + r.variable + "." + r.port);
        for (const es::GraphFunction& f : g.functions) extra.emplace(f.entry, "f" + std::to_string(f.hash) + f.name);
        if (g.entry_order) {
            for (std::size_t i = 0; i < g.entry_order->size(); ++i) {
                extra.emplace(static_cast<echo::u32>((*g.entry_order)[i]), "e" + std::to_string(i));
            }
        }
        Labels label;
        for (auto& [id, s] : own) {
            std::vector<std::string> parts;
            for (auto [at, end] = extra.equal_range(id); at != end; ++at) parts.push_back(at->second);
            std::sort(parts.begin(), parts.end());
            for (const std::string& p : parts) s += "|" + p;
            label[id] = std::hash<std::string>{}(s);
        }
        return label;
    };
    const auto classes = [](const Labels& label) {
        std::set<u64> distinct;
        for (const auto& [id, l] : label) distinct.insert(l);
        return distinct.size();
    };
    const auto step = [](const es::AuthoredGraph& g, const Labels& label) {
        std::map<echo::u32, std::vector<std::string>> around;
        const auto of = [&](echo::u32 id) { const auto it = label.find(id); return it == label.end() ? u64{0} : it->second; };
        for (const es::ExecLink& l : g.links) {
            around[l.from].push_back("o" + std::to_string(l.exit) + ":" + std::to_string(of(l.to)));
            around[l.to].push_back("i" + std::to_string(l.exit) + ":" + std::to_string(of(l.from)));
        }
        for (const es::DataLink& d : g.data) {
            around[d.from].push_back("p" + d.out_port + ">" + d.in_port + ":" + std::to_string(of(d.to)));
            around[d.to].push_back("q" + d.out_port + ">" + d.in_port + ":" + std::to_string(of(d.from)));
        }
        for (const es::PlayLink& p : g.plays) {
            const std::string skip = p.skip_on_fast_forward ? "s" : "-";
            around[p.from].push_back("y" + skip + ":" + std::to_string(of(p.to)));
            around[p.to].push_back("z" + skip + ":" + std::to_string(of(p.from)));
        }
        for (const es::GraphEntryFold& f : g.entry_folds) {
            around[f.on_event].push_back("fo:" + std::to_string(of(f.target)));
            around[f.target].push_back("ft:" + std::to_string(of(f.on_event)));
        }
        Labels next;
        for (const auto& [id, l] : label) {
            std::vector<std::string>& parts = around[id];
            std::sort(parts.begin(), parts.end());
            std::string s = std::to_string(l);
            for (const std::string& p : parts) s += "|" + p;
            next[id] = std::hash<std::string>{}(s);
        }
        return next;
    };
    // Both sides take the same number of rounds, so equal labels keep meaning equal neighbourhoods.
    const auto refine = [&](Labels& a, Labels& b) {
        for (std::size_t round = 0; round <= a.size() + b.size(); ++round) {
            const std::size_t ca = classes(a), cb = classes(b);
            Labels na = step(stock, a), nb = step(ours, b);
            const bool settled = classes(na) == ca && classes(nb) == cb;
            a = std::move(na);
            b = std::move(nb);
            if (settled) break;
        }
    };
    const auto members = [](const Labels& label) {
        std::map<u64, std::vector<echo::u32>> out;
        for (const auto& [id, l] : label) out[l].push_back(id);
        return out;
    };

    Labels a = initial(stock), b = initial(ours);
    refine(a, b);
    for (u64 fixed = 0;; ++fixed) {
        const auto class_a = members(a), class_b = members(b);
        std::optional<std::pair<echo::u32, echo::u32>> pick;
        for (const auto& [l, ids] : class_a) {
            const auto other = class_b.find(l);
            if (ids.size() < 2 || other == class_b.end() || other->second.size() != ids.size()) continue;
            pick = std::pair{ids[0], other->second[0]};
            for (const echo::u32 id : ids) {
                if (std::binary_search(other->second.begin(), other->second.end(), id)) {
                    pick = std::pair{id, id};
                    break;
                }
            }
            break;
        }
        if (!pick) break;
        const u64 mark = std::hash<std::string>{}("fixed" + std::to_string(fixed));
        a[pick->first] ^= mark;
        b[pick->second] ^= mark;
        refine(a, b);
    }

    const auto class_a = members(a), class_b = members(b);
    std::map<u64, u64> out;
    std::set<echo::u32> used;
    for (const auto& [l, ids] : class_a) {
        const auto other = class_b.find(l);
        if (ids.size() == 1 && other != class_b.end() && other->second.size() == 1) {
            out[ids[0]] = other->second[0];
            used.insert(other->second[0]);
        }
    }
    for (const auto& [id, l] : a) {
        if (!out.count(id) && b.count(id) && !used.count(id)) {
            out[id] = id;
            used.insert(id);
        }
    }
    for (const auto& [l, ids] : class_a) {
        const auto other = class_b.find(l);
        if (other == class_b.end()) continue;
        auto theirs = other->second.begin();
        for (const echo::u32 id : ids) {
            if (out.count(id)) continue;
            while (theirs != other->second.end() && used.count(*theirs)) ++theirs;
            if (theirs == other->second.end()) break;
            out[id] = *theirs;
            used.insert(*theirs++);
        }
    }
    return out;
}

// --compile-sweep's graphs for one whole lift: the lift, its renumbered and reordered forms, each of its
// first literals flipped, and each of its first pairs of exec links trading targets.
std::vector<std::pair<std::string, es::AuthoredGraph>> sweep_variants(const es::AuthoredGraph& lifted) {
    constexpr std::size_t kPerKind = 6;
    std::vector<std::pair<std::string, es::AuthoredGraph>> out{{"lift", lifted}};
    if (es::AuthoredGraph g = lifted; renumber_nodes(g)) out.emplace_back("renumber", std::move(g));
    if (es::AuthoredGraph g = lifted; reorder_records(g)) out.emplace_back("reorder", std::move(g));
    std::size_t literals = 0;
    for (std::size_t n = 0; n < lifted.nodes.size() && literals < kPerKind; ++n) {
        for (const auto& [port, lit] : lifted.nodes[n].literals) {
            if (lit.type == es::PinType::Actor || literals == kPerKind) continue;
            es::AuthoredGraph g = lifted;
            g.nodes[n].literals[port].bits ^= 1;
            out.emplace_back("literal " + std::to_string(lifted.nodes[n].id) + "." + port, std::move(g));
            ++literals;
        }
    }
    std::size_t swaps = 0;
    for (std::size_t i = 0; i < lifted.links.size() && swaps < kPerKind; ++i) {
        for (std::size_t j = i + 1; j < lifted.links.size() && swaps < kPerKind; ++j) {
            if (lifted.links[i].to == lifted.links[j].to || lifted.links[i].from == lifted.links[j].from) continue;
            es::AuthoredGraph g = lifted;
            std::swap(g.links[i].to, g.links[j].to);
            out.emplace_back("links " + std::to_string(i) + "<>" + std::to_string(j), std::move(g));
            ++swaps;
        }
    }
    return out;
}

// --blockers-out: one `asset<TAB>blockers` row per script, the --lift-blockers format, from the census's own pass.
void write_blockers(const fs::path& file, const std::vector<Row>& rows) {
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out << "asset\tblockers\tcodegen\n";
    for (const Row& r : rows) out << hex16(r.asset) << '\t' << r.blockers << '\t' << r.codegen << '\n';
}

constexpr const char* kCrashStage = "crash";

void write_rows(const fs::path& file, const std::vector<Row>& rows) {
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out << "asset\tverdict\tstage\tlift_s\tgen_s\tcompare_s\tnodes\troutes\tstock_faults\treason\traw\tcpp\tstock_dll\n";
    for (const Row& r : rows) {
        char times[96];
        std::snprintf(times, sizeof times, "%.3f\t%.3f\t%.3f", r.lift_s, r.gen_s, r.compare_s);
        out << hex16(r.asset) << '\t' << r.verdict << '\t' << r.stage << '\t' << times << '\t' << r.nodes << '\t' << r.routes
            << '\t' << r.stock_faults << '\t' << one_line(r.reason) << '\t' << r.raw << '\t' << r.cpp << '\t' << r.stock_dll << '\n';
    }
}

std::optional<std::vector<Row>> read_rows(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    if (!in) return std::nullopt;
    std::vector<Row> rows;
    std::string line;
    std::getline(in, line);
    while (std::getline(in, line)) {
        std::vector<std::string> f;
        std::stringstream ss(line);
        for (std::string x; std::getline(ss, x, '\t');) f.push_back(x);
        if (f.size() < 9 || f.size() > 13) return std::nullopt;   // empty columns at the end of a line are not split off
        f.resize(13);
        Row r;
        r.asset = std::strtoull(f[0].c_str(), nullptr, 16);
        r.verdict = f[1];
        r.stage = f[2];
        r.lift_s = std::atof(f[3].c_str());
        r.gen_s = std::atof(f[4].c_str());
        r.compare_s = std::atof(f[5].c_str());
        r.nodes = std::strtoull(f[6].c_str(), nullptr, 10);
        r.routes = std::strtoull(f[7].c_str(), nullptr, 10);
        r.stock_faults = std::strtoull(f[8].c_str(), nullptr, 10);
        r.reason = f[9];
        r.raw = f[10];
        r.cpp = f[11];
        r.stock_dll = f[12];
        rows.push_back(std::move(r));
    }
    return rows;
}

// --verdicts-out: the table the editor trusts instead of a compiler (script_fingerprint.hpp), from scripts this run judged.
bool write_verdict_table(const fs::path& file, const std::vector<Row>& rows) {
    std::vector<es::LiftVerdict> verdicts;
    for (const Row& r : rows) {
        if (r.cpp.empty()) continue;
        verdicts.push_back({r.asset, r.stock_dll, r.cpp,
                            r.verdict == "equivalent" ? es::LiftOutcome::Equivalent
                            : r.verdict == "differs"  ? es::LiftOutcome::Differs
                                                      : es::LiftOutcome::Refused});
    }
    const auto toolset = es::find_script_toolset();
    const std::string judged_by = "MSVC " + (toolset.ok() ? toolset.value().version : std::string("unknown")) + ", oracle " + kOracleFingerprint;
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    es::write_lift_verdicts(out, std::move(verdicts), es::script_build_basis(), judged_by);
    out.close();
    if (!out) std::printf("FAIL cannot write %s\n", file.string().c_str());
    return static_cast<bool>(out);
}

// --fingerprints: is each script in `rows` still the one the table's verdict was given for? Returns the exit code.
int compare_fingerprints(const fs::path& table, const std::vector<Row>& rows, bool whole_corpus) {
    std::string problem;
    const es::LiftVerdicts verdicts = es::LiftVerdicts::load(table, &problem);
    if (!problem.empty()) std::printf("FAIL %s: %s\n", table.string().c_str(), problem.c_str());
    std::size_t matched = 0, changed = 0;
    for (const Row& r : rows) {
        const es::LiftVerdict* const judged = verdicts.row(r.asset);
        if (judged == nullptr && r.cpp.empty()) continue;
        const char* const change = judged == nullptr                    ? "opens now, and has no verdict"
                                   : r.cpp.empty()                      ? "no longer opens"
                                   : judged->stock_dll != r.stock_dll   ? "the game's DLL is another one"
                                   : judged->cpp != r.cpp               ? "generates different C++"
                                                                        : nullptr;
        if (change == nullptr) {
            ++matched;
            continue;
        }
        ++changed;
        std::printf("CHANGED %s %s\n", hex16(r.asset).c_str(), change);
    }
    const bool all_found = !whole_corpus || matched + changed >= verdicts.size();
    if (!all_found) std::printf("FAIL the corpus lacks scripts the table has verdicts for\n");
    const bool pass = problem.empty() && all_found && changed == 0 && matched > 0;
    std::printf("LIFT-FINGERPRINTS %s: %zu scripts lifted, %zu as judged, %zu changed%s\n", pass ? "PASS" : "FAIL", rows.size(), matched,
                changed, pass ? "" : "; judge them again with tools/scripts/census_cycle.py <build> <tag> --write-census");
    return pass ? 0 : 1;
}

// The reason a script is not equivalent, cut to its class: the text before the first ':' or '(', with
// every run of digits read as N so counts do not split a class.
std::string reason_class(const Row& r) {
    std::string head;
    for (const char c : r.reason.substr(0, r.reason.find_first_of(":(;"))) {
        const bool digit = c >= '0' && c <= '9';
        if (!digit) {
            head += c;
        } else if (head.empty() || head.back() != 'N') {
            head += 'N';
        }
    }
    while (!head.empty() && head.back() == ' ') head.pop_back();
    return r.stage + ": " + head.substr(0, 120);
}

// What `g` carries as Raw, by sub-kind: `form` nodes (a real engine class the editor has no form for), `op` nodes
// (a body computed by an operator chain), `U=` the UNEMITTED_ flow kinds, and raw functions, variables and exit links.
std::string raw_parts(const es::AuthoredGraph& g) {
    std::size_t form = 0, operator_bodies = 0;
    std::set<std::string> unemitted;
    for (const es::GraphNode& n : g.nodes) {
        if (!n.raw) continue;
        const std::string& tc = n.raw->node.type_class;
        if (tc.rfind("UNEMITTED_", 0) == 0) {
            unemitted.insert(tc.substr(10));
        } else if (std::any_of(n.raw->reasons.begin(), n.raw->reasons.end(),
                               [](const std::string& why) { return why.find("computed by an operator chain") != std::string::npos; })) {
            ++operator_bodies;
        } else {
            ++form;
        }
    }
    std::string out;
    const auto part = [&](const char* name, std::size_t n) {
        if (n != 0) out += (out.empty() ? "" : " ") + std::string(name) + "=" + std::to_string(n);
    };
    part("form", form);
    part("op", operator_bodies);
    part("fn", g.raw_functions.size());
    part("var", g.raw_variables.size());
    part("edge", g.raw_edges.size());
    if (!unemitted.empty()) {
        out += out.empty() ? "U=" : " U=";
        for (const std::string& k : unemitted) out += (out.back() == '=' ? "" : ",") + k;
    }
    return out;
}

void print_census(const std::vector<Row>& rows) {
    std::size_t whole = 0, identical = 0, differs = 0, refused_after_lift = 0, cached = 0, compared = 0;
    double lift_total = 0, gen_total = 0, compare_total = 0, compare_max = 0;
    u64 slowest = 0;
    std::map<std::string, std::size_t> reasons;
    std::size_t raw_judged = 0, raw_identical = 0;
    for (const Row& r : rows) {
        lift_total += r.lift_s;
        if (!r.raw.empty() && r.stage != "lift") {
            ++raw_judged;
            raw_identical += r.verdict == "equivalent";
        }
        if (r.stage == "lift") {
            ++reasons[reason_class(r)];
            continue;
        }
        ++whole;
        gen_total += r.gen_s;
        cached += r.stage == "cache";
        if (r.stage == "compare") {
            ++compared;
            compare_total += r.compare_s;
            if (r.compare_s > compare_max) {
                compare_max = r.compare_s;
                slowest = r.asset;
            }
        }
        if (r.verdict == "equivalent") {
            ++identical;
        } else {
            (r.verdict == "differs" ? differs : refused_after_lift) += 1;
            ++reasons[reason_class(r)];
        }
    }
    std::printf("LIFT-ORACLE census: %zu opened, lift whole %zu, recompile-equivalent %zu (differs %zu, refused after the "
                "lift %zu; %zu verdicts from the cache)\n",
                rows.size(), whole, identical, differs, refused_after_lift, cached);
    if (raw_judged != 0) {
        std::printf("  --judge-raw: %zu judged with Raw parts, %zu of them equivalent; fully typed and equivalent %zu\n", raw_judged,
                    raw_identical, identical - raw_identical);
    }
    std::printf("  cost: lift %.2f s mean over %zu; editor codegen %.3f s mean over %zu; build + differential %.2f s mean "
                "over %zu compared, max %.2f s (%s)\n",
                rows.empty() ? 0.0 : lift_total / rows.size(), rows.size(), whole ? gen_total / whole : 0.0, whole,
                compared ? compare_total / compared : 0.0, compared, compare_max, hex16(slowest).c_str());
    std::vector<std::pair<std::size_t, std::string>> sorted;
    for (const auto& [why, n] : reasons) sorted.emplace_back(n, why);
    std::sort(sorted.rbegin(), sorted.rend());
    for (const auto& [n, why] : sorted) std::printf("  %5zu  %s\n", n, why.c_str());
}

// This exe again with `args`, hidden, its output in `log`.
std::optional<PROCESS_INFORMATION> start_child(const std::vector<std::string>& args, const fs::path& log, DWORD priority = IDLE_PRIORITY_CLASS) {
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring cmd = L"\"" + std::wstring(exe) + L"\"";
    for (const std::string& a : args) cmd += L" \"" + std::wstring(a.begin(), a.end()) + L"\"";
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE log_handle = CreateFileW(log.wstring().c_str(), GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, 0, nullptr);
    if (log_handle == INVALID_HANDLE_VALUE) {
        std::printf("FAIL cannot create %s\n", log.string().c_str());
        return std::nullopt;
    }
    STARTUPINFOW si{};
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = log_handle;
    si.hStdError = log_handle;
    PROCESS_INFORMATION pi{};
    const BOOL started = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, priority | CREATE_NO_WINDOW,
                                        nullptr, nullptr, &si, &pi);
    CloseHandle(log_handle);
    if (!started) {
        std::printf("FAIL %s did not start (error %lu)\n", log.filename().string().c_str(), GetLastError());
        return std::nullopt;
    }
    return pi;
}

// argv from argv[1] on, without the named options and their values.
std::vector<std::string> args_without(int argc, char** argv, std::initializer_list<const char*> dropped) {
    std::vector<std::string> out;
    for (int i = 1; i < argc; ++i) {
        if (std::any_of(dropped.begin(), dropped.end(), [&](const char* d) { return std::strcmp(argv[i], d) == 0; })) {
            ++i;
            continue;
        }
        out.emplace_back(argv[i]);
    }
    return out;
}

// One shard's claim on a script, taken by creating its file: the first shard to ask gets it. Empty when the
// claim directory cannot be written.
std::optional<bool> claim_script(const fs::path& claims, u64 asset) {
    const HANDLE h = CreateFileW((claims / hex16(asset)).wstring().c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        CloseHandle(h);
        return true;
    }
    if (GetLastError() == ERROR_FILE_EXISTS) return false;
    return std::nullopt;
}

std::string sha_of(std::string_view text) {
    return es::container_sha256(std::span(reinterpret_cast<const echo::u8*>(text.data()), text.size()));
}

// The files the lift and the oracle read besides the scripts: the catalogue directory and the exit pins.
std::string census_inputs_digest(const fs::path& catalog_dir, const fs::path& exit_pins) {
    std::vector<fs::path> files{exit_pins};
    for (const auto& e : fs::recursive_directory_iterator(catalog_dir)) {
        if (e.is_regular_file()) files.push_back(e.path());
    }
    std::sort(files.begin() + 1, files.end());
    std::string manifest;
    for (const fs::path& f : files) {
        const std::vector<echo::u8> bytes = read_bytes(f);
        manifest += fs::relative(f, catalog_dir).generic_string() + " " + es::container_sha256(bytes) + "\n";
    }
    return sha_of(manifest);
}

// The flow facts the differential takes straight from the lift rather than through the graph text.
std::string applied_digest(const es::FlowApplied& applied) {
    std::string text;
    for (const es::FlowEvent& e : applied.events) {
        text += hex16(e.name) + " " + e.actor_var + " " + (e.component ? hex16(*e.component) : "-") + " " +
                (e.actor_const ? hex16(*e.actor_const) : "-") + (e.component_var.empty() ? "" : " " + e.component_var) +
                (e.gated ? " gated\n" : "\n");
    }
    for (const u64 b : applied.inlined_branches) text += "inlined " + hex16(b) + "\n";
    return sha_of(text);
}

// The census door: the feature rows of every equivalent recompile become the proof ledger, written to `ledger_out`
// and loaded back the way the editor loads it. Each equivalent script's keys must then be proven, and each rebuilt
// graph this process still holds must report proven. `empty_mutant` writes a ledger with no rows (must-fail).
//
// Before the ledger is written, S3 4.3's sufficiency runs over every equivalent module: a key set whose nodes emit
// differing code names a codegen branch no key records, so every key of that set is dropped and the census fails.
// --fragment-text-dir: each normalized fragment as <dir>/<fragment hash>.txt, to read a sufficiency conflict's two
// sides. Shards write the same names with the same bytes, so a file is written once and renamed into place.
void write_fragment_texts(const fs::path& dir, const std::string& cpp) {
    std::error_code ec;
    fs::create_directories(dir, ec);
    char name[32];
    for (const auto& [node, fragment] : es::node_fragments(cpp)) {
        const std::string text = node == 0 ? es::normalize_module_fragment(fragment) : es::normalize_fragment(fragment);
        std::snprintf(name, sizeof name, "%016llx.txt", static_cast<unsigned long long>(es::fragment_hash(text)));
        const fs::path file = dir / name;
        if (fs::exists(file, ec)) continue;
        const fs::path partial = dir / (std::string(name) + "." + std::to_string(GetCurrentProcessId()));
        std::ofstream(partial, std::ios::binary | std::ios::trunc) << text;
        fs::rename(partial, file, ec);
        if (ec) fs::remove(partial, ec);
    }
}

int write_census_ledger(const std::string& features, const std::string& fragments, const std::vector<Row>& rows,
                        const fs::path& catalog_dir, const fs::path& exit_pins, const fs::path& corpus_scripts,
                        const fs::path& ledger_out, bool empty_mutant) {
    const auto parsed_sources = es::census_ledger_sources(empty_mutant ? std::string() : features);
    if (!parsed_sources.has_value()) {
        std::printf("PROOF-LEDGER FAIL the feature rows do not parse: %s\n", parsed_sources.diagnostics().front().message.c_str());
        return 1;
    }
    const auto sufficiency = es::census_sufficiency(features, fragments);
    if (!sufficiency.has_value()) {
        std::printf("PROOF-SUFFICIENCY FAIL %s\n", sufficiency.diagnostics().front().message.c_str());
        return 1;
    }
    const es::CensusSufficiency& suff = sufficiency.value();
    for (const es::CensusConflict& c : suff.conflicts) {
        std::printf("PROOF-SUFFICIENCY conflict: %s and %s share the keys { %s} but their code differs\n", c.a.c_str(), c.b.c_str(),
                    c.keys.c_str());
    }
    for (const std::string& k : suff.dropped) std::printf("PROOF-SUFFICIENCY dropped %s\n", k.c_str());
    const bool fragments_seen = !fragments.empty() || features.empty();
    std::printf("PROOF-SUFFICIENCY %s: %zu census nodes, %zu key sets held by two or more, %zu conflicting sets, %zu keys dropped "
                "from the ledger%s\n",
                suff.conflicts.empty() && fragments_seen ? "PASS" : "FAIL", suff.samples, suff.shared_sets, suff.conflicts.size(),
                suff.dropped.size(), fragments_seen ? "" : " (no fragment rows: nothing was compared)");
    auto sources = parsed_sources.value();
    for (const std::string& k : suff.dropped) sources.erase(k);

    const es::LedgerStamp stamp{std::string(es::codegen_fingerprint()), std::string(es::oracle_fingerprint()),
                                es::proof_catalog_digest(catalog_dir, exit_pins), es::proof_corpus_digest(corpus_scripts)};
    std::error_code ec;
    fs::create_directories(ledger_out.parent_path(), ec);
    {
        std::ofstream out(ledger_out, std::ios::binary | std::ios::trunc);
        out << es::ProofLedger::text(stamp, sources);
        if (!out) {
            std::printf("PROOF-LEDGER FAIL cannot write %s\n", ledger_out.string().c_str());
            return 1;
        }
    }
    const auto loaded = es::ProofLedger::load(ledger_out, stamp);
    if (!loaded.has_value() || loaded.value().stale()) {
        std::printf("PROOF-LEDGER FAIL %s does not load back fresh\n", ledger_out.string().c_str());
        return 1;
    }
    const es::ProofLedger& ledger = loaded.value();

    std::map<u64, std::vector<std::string>> keys_of;
    std::istringstream lines(features);
    for (std::string line; std::getline(lines, line);) {
        const std::size_t tab1 = line.find('\t'), tab2 = line.find('\t', tab1 + 1);
        if (tab2 != std::string::npos) keys_of[std::strtoull(line.substr(0, tab1).c_str(), nullptr, 16)].push_back(line.substr(tab2 + 1));
    }
    std::size_t equivalent = 0, without_rows = 0, keys_proven = 0, by_others = 0, rebuilt = 0, rebuilt_proven = 0;
    for (const Row& r : rows) {
        if (r.verdict != "equivalent") continue;
        ++equivalent;
        if (r.proof_keys) {
            ++rebuilt;
            const es::ProofReport report = es::proof_report(*r.proof_keys, ledger);
            rebuilt_proven += std::all_of(report.gaps.begin(), report.gaps.end(), [&](const es::ProofGap& g) { return suff.dropped.contains(g.key); });
        }
        const auto it = keys_of.find(r.asset);
        if (it == keys_of.end()) {
            ++without_rows;
            continue;
        }
        const std::string self = "census:" + hex16(r.asset);
        keys_proven += std::all_of(it->second.begin(), it->second.end(), [&](const std::string& k) { return suff.dropped.contains(k) || ledger.proven(k); });
        by_others += std::all_of(it->second.begin(), it->second.end(), [&](const std::string& k) {
            const auto src = ledger.sources(k);
            return std::any_of(src.begin(), src.end(), [&](const std::string& s) { return s != self; });
        });
    }
    std::map<std::string, std::size_t> families;
    std::set<std::string> classes;   // the class a node:, get:, op:, flow: or exit: key names
    for (const auto& [key, src] : sources) {
        const auto parsed = es::parse_feature_key(key);
        if (!parsed.has_value()) continue;
        const es::FeatureKey& k = parsed.value();
        ++families[k.family];
        if (!k.fields.empty() && (k.family == "node" || k.family == "get" || k.family == "op" || k.family == "flow" || k.family == "exit"))
            classes.insert(k.fields.front());
    }
    std::string family_counts;
    for (const auto& [family, n] : families) family_counts += (family_counts.empty() ? "" : ", ") + family + " " + std::to_string(n);

    std::size_t placeable = 0, complete = 0, used = 0;
    if (const auto catalog = es::NodeCatalog::load(catalog_dir, exit_pins); catalog.ok()) {
        for (const es::NodeTypeInfo& t : catalog.value().entries()) {
            const es::Proof p = es::node_type_proof(t, ledger);
            if (p == es::Proof::Unavailable) continue;
            ++placeable;
            complete += p == es::Proof::Proven;
            used += classes.contains(t.bind_class.empty() ? t.name : t.bind_class);
        }
    }
    const bool pass = equivalent > 0 && without_rows == 0 && keys_proven == equivalent && rebuilt_proven == rebuilt &&
                      suff.conflicts.empty() && fragments_seen;
    std::printf("PROOF-LEDGER %s: %zu keys (%s) from %zu equivalent scripts, written to %s and loaded back fresh; %zu of %zu "
                "scripts' keys proven (%zu wrote no rows), %zu of %zu rebuilt graphs report proven; %zu scripts proven by the "
                "other scripts alone (a key the sufficiency check dropped counts as expected-unproven)\n",
                pass ? "PASS" : "FAIL", sources.size(), family_counts.c_str(), equivalent, ledger_out.string().c_str(),
                keys_proven, equivalent, without_rows, rebuilt_proven, rebuilt, by_others);
    std::printf("PROOF-LEDGER node types of %zu placeable: %zu with a complete proven form, %zu with a proven key\n", placeable,
                complete, used);
    return pass ? 0 : 1;
}

// --mutate a,b,c with --only: one child per mutant, at most `jobs` at once, each in its own work directory.
int run_mutant_batch(int argc, char** argv, const std::string& list, unsigned jobs, const fs::path& work) {
    std::vector<std::string> kinds;
    for (std::size_t at = 0; at <= list.size();) {
        const std::size_t comma = (std::min)(list.find(',', at), list.size());
        if (comma > at) kinds.push_back(list.substr(at, comma - at));
        at = comma + 1;
    }
    const std::vector<std::string> common = args_without(argc, argv, {"--mutate", "--jobs", "--out"});
    struct Running { std::string kind; PROCESS_INFORMATION pi; };
    std::vector<Running> running;
    std::vector<std::pair<std::string, DWORD>> exits;
    const auto reap_one = [&] {
        std::vector<HANDLE> handles;
        for (const Running& r : running) handles.push_back(r.pi.hProcess);
        const DWORD at = WaitForMultipleObjects(static_cast<DWORD>(handles.size()), handles.data(), FALSE, INFINITE) - WAIT_OBJECT_0;
        DWORD code = 1;
        GetExitCodeProcess(running[at].pi.hProcess, &code);
        CloseHandle(running[at].pi.hProcess);
        CloseHandle(running[at].pi.hThread);
        exits.emplace_back(running[at].kind, code);
        running.erase(running.begin() + at);
    };
    for (const std::string& kind : kinds) {
        if (running.size() >= (std::max)(1u, (std::min)(jobs, unsigned{MAXIMUM_WAIT_OBJECTS}))) reap_one();
        std::vector<std::string> args = common;
        args[4] = (work / ("m_" + kind)).string();   // argv[5], the work directory
        args.insert(args.end(), {"--mutate", kind});
        const auto pi = start_child(args, work / ("m_" + kind + ".log"));
        if (!pi) return 1;
        running.push_back({kind, *pi});
    }
    while (!running.empty()) reap_one();
    int rc = 0;
    std::sort(exits.begin(), exits.end());
    for (const auto& [kind, code] : exits) {
        std::string verdict = "no MUTANT-CHECK line";
        std::ifstream log(work / ("m_" + kind + ".log"));
        for (std::string line; std::getline(log, line);) {
            if (line.starts_with("MUTANT-CHECK ") || line.starts_with("unknown mutation")) verdict = line;
        }
        std::printf("MUTANT-BATCH %s exit %lu: %s\n", kind.c_str(), code, verdict.c_str());
        if (code != 0) rc = 1;
    }
    std::printf("MUTANT-BATCH %s: %zu mutants, logs in %s\n", rc == 0 ? "PASS" : "FAIL", exits.size(), work.string().c_str());
    return rc;
}

// --lift-off with --only is the kind's must-fail, with no rebuild: the script must be equivalent with every
// kind on and must not be with the named kinds off. Each side is a child in its own work directory, so the
// switch never reaches the baseline.
int run_lift_off_check(int argc, char** argv, const fs::path& work) {
    struct Side { const char* name; std::vector<std::string> args; PROCESS_INFORMATION pi{}; };
    Side sides[2] = {{"on", args_without(argc, argv, {"--lift-off", "--out"})}, {"off", args_without(argc, argv, {"--out"})}};
    sides[1].args.push_back("--lift-off-child");
    for (Side& s : sides) {
        s.args[4] = (work / s.name).string();   // argv[5], the work directory
        s.args.insert(s.args.end(), {"--out", (work / (std::string("lift_") + s.name + ".tsv")).string()});
        const auto pi = start_child(s.args, work / (std::string("lift_") + s.name + ".log"));
        if (!pi) return 1;
        s.pi = *pi;
    }
    std::string verdicts[2];
    for (int k = 0; k < 2; ++k) {
        WaitForSingleObject(sides[k].pi.hProcess, INFINITE);
        CloseHandle(sides[k].pi.hProcess);
        CloseHandle(sides[k].pi.hThread);
        const auto rows = read_rows(work / (std::string("lift_") + sides[k].name + ".tsv"));
        verdicts[k] = rows && rows->size() == 1 ? rows->front().verdict : "no row";
    }
    unsigned long long sites = 0;
    std::ifstream log(work / "lift_off.log");
    bool in_report = false;
    for (std::string line; std::getline(log, line);) {
        if (line.starts_with("LIFT-OFF sites skipped:")) {
            in_report = true;
        } else if (in_report && line.find(' ') != std::string::npos && line.find(' ') == line.rfind(' ')) {
            sites += std::strtoull(line.c_str() + line.find(' ') + 1, nullptr, 10);
        } else {
            in_report = false;
        }
    }
    if (verdicts[0] != "equivalent") {
        std::printf("LIFT-OFF-CHECK FAIL: the script is %s with every kind on, so turning one off proves nothing\n", verdicts[0].c_str());
        return 1;
    }
    if (sites == 0) {
        std::printf("LIFT-OFF-CHECK SKIP (no site): the kinds turned off never fired on this script\n");
        return 3;
    }
    const bool caught = verdicts[1] != "equivalent";
    std::printf("LIFT-OFF-CHECK %s: equivalent with every kind on, %s with %llu sites off (logs lift_on.log, lift_off.log)\n",
                caught ? "PASS" : "FAIL", verdicts[1].c_str(), sites);
    return caught ? 0 : 1;
}

// --sample: script ids are hashes, so every second one crosses all kinds of scripts. The odd ones hold the arena rules.
constexpr bool in_sample(u64 asset) { return asset % 2 == 1; }

struct VerdictTable {
    fs::path write;        // --verdicts-out
    fs::path compare;      // --fingerprints
    bool     sample{};     // --sample
};

// --jobs N: N children of this exe, hidden at low priority, taking scripts from one queue (biggest first);
// their rows are merged.
int run_sharded(int argc, char** argv, unsigned jobs, const fs::path& work, const fs::path& out_tsv, const fs::path& features_out,
                const fs::path& fragments_out, const fs::path& ledger_out, bool ledger_empty_mutant, const fs::path& catalog_dir,
                const fs::path& exit_pins, const fs::path& corpus_scripts, const fs::path& blockers_out, const VerdictTable& table) {
    const bool want_features = !features_out.empty() || !fragments_out.empty() || !ledger_out.empty();
    const fs::path claims = work / "claims";
    if (!echo::test::claim_scratch(claims, {catalog_dir, corpus_scripts})) return 1;
    std::error_code ec;
    std::vector<PROCESS_INFORMATION> children;
    std::vector<fs::path> shard_tsvs;
    for (unsigned k = 0; k < jobs; ++k) {
        const fs::path tsv = work / ("shard_" + std::to_string(k) + ".tsv");
        const fs::path features = work / ("shard_" + std::to_string(k) + ".features.tsv");
        const fs::path fragments = work / ("shard_" + std::to_string(k) + ".fragments.tsv");
        fs::remove(tsv, ec);
        fs::remove(features, ec);
        fs::remove(fragments, ec);
        std::vector<std::string> args =
            args_without(argc, argv, {"--jobs", "--out", "--features-out", "--fragments-out", "--ledger-out", "--ledger-mutant", "--blockers-out", "--verdicts-out"});
        args.insert(args.end(), {"--shard", std::to_string(k) + "/" + std::to_string(jobs), "--claims", claims.string(), "--out", tsv.string()});
        if (!blockers_out.empty()) args.insert(args.end(), {"--blockers-out", (work / ("shard_" + std::to_string(k) + ".blockers.tsv")).string()});
        if (want_features) args.insert(args.end(), {"--features-out", features.string(), "--fragments-out", fragments.string()});
        // At Idle, a build beside it stretched the seconds-long fingerprint check to minutes.
        const auto pi = start_child(args, work / ("shard_" + std::to_string(k) + ".log"),
                                    table.compare.empty() ? IDLE_PRIORITY_CLASS : BELOW_NORMAL_PRIORITY_CLASS);
        if (!pi) return 1;
        children.push_back(*pi);
        shard_tsvs.push_back(tsv);
    }
    int rc = 0;
    std::size_t crashes = 0;
    std::vector<Row> rows;
    for (std::size_t k = 0; k < children.size(); ++k) {
        WaitForSingleObject(children[k].hProcess, INFINITE);
        DWORD code = 1;
        GetExitCodeProcess(children[k].hProcess, &code);
        CloseHandle(children[k].hProcess);
        CloseHandle(children[k].hThread);
        const auto shard = read_rows(shard_tsvs[k]);
        if (code >= 0xC0000000 && !want_features && shard && !shard->empty() && shard->back().stage == kCrashStage) {
            // The other shards take the scripts it had not claimed yet.
            std::printf("CRASH %s ended shard %zu with 0x%08lX; it counts as refused\n", hex16(shard->back().asset).c_str(), k, code);
            ++crashes;
        } else if (code != 0) {
            std::printf("FAIL shard %zu exited %lu; see shard_%zu.log\n", k, code, k);
            rc = 1;
        }
        if (!shard) {
            std::printf("FAIL shard %zu wrote no rows (exit %lu); see shard_%zu.log\n", k, code, k);
            rc = 1;
            continue;
        }
        rows.insert(rows.end(), shard->begin(), shard->end());
    }
    const auto claimed = std::distance(fs::directory_iterator(claims), fs::directory_iterator());
    if (crashes > 0 && (crashes == children.size() || static_cast<std::size_t>(claimed) != rows.size())) {
        std::printf("FAIL scripts were left out after a crash: %zu rows, %zu scripts taken\n", rows.size(), static_cast<std::size_t>(claimed));
        rc = 1;
    }
    std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.asset < b.asset; });
    if (!out_tsv.empty()) write_rows(out_tsv, rows);
    if (!table.compare.empty()) return compare_fingerprints(table.compare, rows, !table.sample) != 0 ? 1 : rc;
    if (!table.write.empty() && rc == 0 && !write_verdict_table(table.write, rows)) rc = 1;
    if (!blockers_out.empty()) {
        std::ofstream merged(blockers_out, std::ios::binary | std::ios::trunc);
        merged << "asset\tblockers\tcodegen\n";
        for (unsigned k = 0; k < jobs; ++k) {
            std::ifstream in(work / ("shard_" + std::to_string(k) + ".blockers.tsv"), std::ios::binary);
            std::string line;
            std::getline(in, line);   // header
            while (std::getline(in, line)) merged << line << '\n';
        }
    }
    print_census(rows);
    if (const auto hits = std::count_if(rows.begin(), rows.end(), [](const Row& r) { return r.stage == "cache"; }); hits > 0) {
        std::printf("CENSUS-CACHE %zu of %zu verdicts from the cache\n", static_cast<std::size_t>(hits), rows.size());
    }
    if (!want_features) return rc;
    std::string features, fragments;
    for (unsigned k = 0; k < jobs; ++k) {
        std::ifstream in(work / ("shard_" + std::to_string(k) + ".features.tsv"), std::ios::binary);
        features.append(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        std::ifstream frag(work / ("shard_" + std::to_string(k) + ".fragments.tsv"), std::ios::binary);
        fragments.append(std::istreambuf_iterator<char>(frag), std::istreambuf_iterator<char>());
    }
    if (!features_out.empty()) std::ofstream(features_out, std::ios::binary | std::ios::trunc) << features;
    if (!fragments_out.empty()) std::ofstream(fragments_out, std::ios::binary | std::ios::trunc) << fragments;
    if (!ledger_out.empty() &&
        write_census_ledger(features, fragments, rows, catalog_dir, exit_pins, corpus_scripts, ledger_out, ledger_empty_mutant) != 0)
        rc = 1;
    return rc;
}

}  // namespace

// A level name, or its hash as 0x-prefixed hex.
u64 level_symbol(std::string_view text) {
    if (text.starts_with("0x") || text.starts_with("0X")) return std::strtoull(std::string(text.substr(2)).c_str(), nullptr, 16);
    return static_cast<u64>(echo::rad_hash(text));
}

// The expected program for a script whose level-name constants were renamed: the stock container with every 8-byte
// occurrence of a renamed hash replaced. Harness only; the product rebuilds the script from its graph.
std::size_t rename_in_bytes(std::vector<echo::u8>& bytes, const std::unordered_map<u64, u64>& renames) {
    std::size_t sites = 0;
    for (std::size_t at = 0; at + sizeof(u64) <= bytes.size(); ++at) {
        u64 v;
        std::memcpy(&v, bytes.data() + at, sizeof v);
        const auto to = renames.find(v);
        if (to == renames.end()) continue;
        std::memcpy(bytes.data() + at, &to->second, sizeof v);
        ++sites;
        at += sizeof(u64) - 1;
    }
    return sites;
}

// One renamed literal of `g` set back to its stock value: a rename the edit skipped.
bool restore_one_rename(es::AuthoredGraph& g, const std::unordered_map<u64, u64>& renames) {
    for (es::GraphNode& n : g.nodes) {
        for (auto& [port, lit] : n.literals) {
            if (lit.type != es::PinType::Symbol) continue;
            for (const auto& [from, to] : renames) {
                if (lit.bits != to) continue;
                lit.bits = from;
                return true;
            }
        }
    }
    return false;
}

int run_lift_oracle(int argc, char** argv) {
    if (argc < 6) {
        std::printf("usage: mod_load --lift-oracle <corpus-dir> <catalog-dir> <exit-pins.tsv> <work-dir> [--only <asset>] "
                    "[--mutate literal|link|unread|renumber|reorder|key|window|none|delayinit|exit|external|operator|initialize|extend|value|savevar|savethread|textdefault|listenactor|exttext|sendactor|listengate|shutdown|switch|exprdelay|wire|symbol|negate|fork|multifork|strtext|fparam|exprtext|textwire|delayearly|nodeid|evalorder|thendrop] [--verdicts <dir> | --census-cache <dir> [--recheck <percent>]] [--lift-off <kind,...>] [--without <class,...>] [--judge-raw] [--text-corpus boundary] [--out <tsv>] [--blockers-out <tsv>] [--jobs N] [--shard K/N] [--features-out <tsv>] [--fragments-out <tsv>] [--ledger-out <tsv> [--ledger-mutant empty] [--recorder-mutant drop_src|drop_tc|drop_out_port|drop_tree|drop_save|drop_pos|drop_rowform]]\n");
        return 2;
    }
    const fs::path corpus = argv[2], exit_pins = argv[4], work = argv[5];
    fs::path catalog_dir = argv[3];
    std::optional<u64> only;
    std::size_t long_frames = 0;
    bool speed = false;
    std::string mutate;
    fs::path verdicts, out_tsv, census_cache, claims, features_out, fragments_out, ledger_out, fragment_text_dir, blockers_out;
    fs::path verdicts_out, fingerprints;
    bool sample = false;
    fs::path dll_store_root, claim_order;   // --dll-store: identical builds reused, never verdicts
    unsigned dll_recheck_percent = 0;
    es::detail::ProofMutant recorder_mutant = es::detail::ProofMutant::None;
    bool ledger_empty_mutant = false;
    std::string expect_verdict;   // --expect, with --only: exit 1 unless the script's verdict is this one
    std::string helper_mutant;    // perturb_all: every helper output perturbed in the lift; skip_coverage: no coverage check
    std::vector<std::string> lift_off;
    unsigned recheck_percent = 0;
    bool lift_off_child = false;
    // --cache-selfcheck re-judges each filed verdict from the census cache; --cache-mutant drop-counts is its must-fail
    bool cache_selfcheck = false, cache_mutant_drop_counts = false;
    std::size_t cache_selfcheck_failed = 0, cache_selfchecked = 0;
    unsigned jobs = 1, shard = 0, shards = 1;
    bool sweep = false;
    bool assumed_pure = false;
    bool expect_pure_reads = false;   // fail unless some call of an assumed-pure class reached a compared record
    bool judge_raw = false;   // judge graphs refused only for their Raw parts; the row's `raw` says what they carry
    std::string text_corpus;   // "boundary": every text input also runs over the 4.7 corpus
    std::set<std::string> without;   // --without: judged against the catalogue with these classes' helper rows left out
    std::unordered_map<u64, u64> renames;
    for (int i = 6; i < argc; ++i) {
        const bool has_value = i + 1 < argc;
        if (std::strcmp(argv[i], "--interpret") == 0 && has_value) {
            if (!interpreted::use(fs::path(argv[++i]).wstring())) return std::printf("no checker library %s\n", argv[i]), 2;
        } else if (std::strcmp(argv[i], "--rename") == 0 && has_value) {
            const std::string_view pair = argv[++i];
            const std::size_t eq = pair.find('=');
            if (eq == std::string_view::npos || eq == 0 || eq + 1 == pair.size()) {
                std::printf("bad --rename %s (want <level>=<level>)\n", argv[i]);
                return 2;
            }
            renames[level_symbol(pair.substr(0, eq))] = level_symbol(pair.substr(eq + 1));
        } else if (std::strcmp(argv[i], "--frames") == 0 && has_value) {
            long_frames = std::strtoull(argv[++i], nullptr, 10);
            set_long_run(long_frames, speed);
        } else if (std::strcmp(argv[i], "--speed") == 0) {
            speed = true;
            set_long_run(long_frames, speed);
        } else if (std::strcmp(argv[i], "--only") == 0 && has_value) {
            only = std::strtoull(argv[++i], nullptr, 16);
        } else if (std::strcmp(argv[i], "--mutate") == 0 && has_value) {
            mutate = argv[++i];
            if (mutate.find(',') == std::string::npos && mutate != "literal" && mutate != "link" && mutate != "unread" && mutate != "renumber" && mutate != "reorder" &&
                mutate != "key" && mutate != "window" && mutate != "none" && mutate != "delayinit" && mutate != "exit" && mutate != "external" &&
                mutate != "operator" && mutate != "initialize" && mutate != "extend" && mutate != "value" &&
                mutate != "savevar" && mutate != "savethread" && mutate != "textdefault" && mutate != "listenactor" && mutate != "listenconst" && mutate != "veccomp" &&
                mutate != "exttext" && mutate != "sendactor" && mutate != "sendinline" && mutate != "listengate" && mutate != "shutdown" && mutate != "switch" && mutate != "exprdelay" &&
                mutate != "wire" && mutate != "symbol" && mutate != "negate" && mutate != "fork" && mutate != "multifork" && mutate != "strtext" && mutate != "fparam" &&
                mutate != "exprtext" && mutate != "cmptext" && mutate != "textwire" && mutate != "delayearly" && mutate != "nodeid" && mutate != "clock" && mutate != "vector" && mutate != "listenlimit" &&
                mutate != "extrapin" && mutate != "textset" && mutate != "whilecond" && mutate != "bitwise" &&
                mutate != "seltext" && mutate != "extarg" && mutate != "exprop" && mutate != "imulhi" && mutate != "ishr" &&
                mutate != "s0" && mutate != "realdivlog" && mutate != "boolget" && mutate != "waitsense" && mutate != "safediv" && mutate != "strcat" && mutate != "rseed" && mutate != "shuffleorder" &&
                mutate != "calltext" && mutate != "setparam" && mutate != "setyield" && mutate != "settext" && mutate != "splat" && mutate != "callarg" && mutate != "vecinit" && mutate != "veclane" && mutate != "real2src" && mutate != "evalorder" && mutate != "thendrop" && mutate != "real2const" && mutate != "real2lane" && mutate != "actorindex" && mutate != "actornodeid" && mutate != "actorwhole" && mutate != "repeatpark" && mutate != "tracewidth") {
                std::printf("unknown mutation %s\n", mutate.c_str());
                return 2;
            }
        } else if (std::strcmp(argv[i], "--compile-sweep") == 0) {
            sweep = true;
        } else if (std::strcmp(argv[i], "--judge-raw") == 0) {
            judge_raw = true;
        } else if (std::strcmp(argv[i], "--assume-pure") == 0 && has_value) {
            if (!assume_pure_call(argv[++i])) {
                std::printf("--assume-pure %s: not in the pure-call table\n", argv[i]);
                return 2;
            }
            assumed_pure = true;
        } else if (std::strcmp(argv[i], "--expect-pure-reads") == 0) {
            expect_pure_reads = true;
        } else if (std::strcmp(argv[i], "--text-corpus") == 0 && has_value) {
            text_corpus = argv[++i];
            if (text_corpus != "boundary") {
                std::printf("unknown text corpus %s (the one corpus is: boundary)\n", text_corpus.c_str());
                return 2;
            }
        } else if (std::strcmp(argv[i], "--without") == 0 && has_value) {
            for (std::string_view rest = argv[++i]; !rest.empty();) {
                const std::size_t comma = (std::min)(rest.find(','), rest.size());
                if (comma > 0) without.emplace(rest.substr(0, comma));
                rest.remove_prefix((std::min)(comma + 1, rest.size()));
            }
        } else if (std::strcmp(argv[i], "--expect") == 0 && has_value) {
            expect_verdict = argv[++i];
        } else if (std::strcmp(argv[i], "--lift-mutant") == 0 && has_value) {
            const std::string lift_mutant = argv[++i];
            if (lift_mutant != "lane_next") {
                std::printf("unknown --lift-mutant %s (lane_next)\n", lift_mutant.c_str());
                return 2;
            }
            es::detail::g_mutant_vector_lane_next = true;
        } else if (std::strcmp(argv[i], "--harness-mutant") == 0 && has_value) {
            const std::string harness_mutant = argv[++i];
            if (!set_harness_mutant(harness_mutant)) {
                std::printf("unknown --harness-mutant %s (short_rebind_block, short_node_block, pure_unwired, cut_early, lost_loop_counters)\n", harness_mutant.c_str());
                return 2;
            }
        } else if (std::strcmp(argv[i], "--helper-mutant") == 0 && has_value) {
            helper_mutant = argv[++i];
            if (helper_mutant != "perturb_all" && helper_mutant != "skip_coverage") {
                std::printf("unknown --helper-mutant %s (perturb_all|skip_coverage)\n", helper_mutant.c_str());
                return 2;
            }
        } else if (std::strcmp(argv[i], "--dll-store") == 0 && has_value) {
            dll_store_root = argv[++i];
        } else if (std::strcmp(argv[i], "--dll-recheck") == 0 && has_value) {
            dll_recheck_percent = static_cast<unsigned>(std::strtoul(argv[++i], nullptr, 10));
        } else if (std::strcmp(argv[i], "--claim-order") == 0 && has_value) {
            claim_order = argv[++i];
        } else if (std::strcmp(argv[i], "--census-cache") == 0 && has_value) {
            census_cache = argv[++i];
        } else if (std::strcmp(argv[i], "--recheck") == 0 && has_value) {
            recheck_percent = static_cast<unsigned>(std::strtoul(argv[++i], nullptr, 10));
        } else if (std::strcmp(argv[i], "--cache-selfcheck") == 0) {
            cache_selfcheck = true;
        } else if (std::strcmp(argv[i], "--cache-mutant") == 0 && has_value && std::strcmp(argv[i + 1], "drop-counts") == 0) {
            cache_mutant_drop_counts = true;
            ++i;
        } else if (std::strcmp(argv[i], "--lift-off-child") == 0) {
            lift_off_child = true;
        } else if (std::strcmp(argv[i], "--claims") == 0 && has_value) {
            claims = argv[++i];
        } else if (std::strcmp(argv[i], "--lift-off") == 0 && has_value) {
            for (std::string_view rest = argv[++i]; !rest.empty();) {
                const std::size_t comma = (std::min)(rest.find(','), rest.size());
                if (comma > 0) lift_off.emplace_back(rest.substr(0, comma));
                rest.remove_prefix((std::min)(comma + 1, rest.size()));
            }
        } else if (std::strcmp(argv[i], "--verdicts") == 0 && has_value) {
            verdicts = argv[++i];
        } else if (std::strcmp(argv[i], "--verdicts-out") == 0 && has_value) {
            verdicts_out = argv[++i];
        } else if (std::strcmp(argv[i], "--fingerprints") == 0 && has_value) {
            fingerprints = argv[++i];
        } else if (std::strcmp(argv[i], "--sample") == 0) {
            sample = true;
        } else if (std::strcmp(argv[i], "--blockers-out") == 0 && has_value) {
            blockers_out = argv[++i];
        } else if (std::strcmp(argv[i], "--features-out") == 0 && has_value) {
            features_out = argv[++i];
        } else if (std::strcmp(argv[i], "--fragment-text-dir") == 0 && has_value) {
            fragment_text_dir = argv[++i];
        } else if (std::strcmp(argv[i], "--fragments-out") == 0 && has_value) {
            fragments_out = argv[++i];
        } else if (std::strcmp(argv[i], "--recorder-mutant") == 0 && has_value) {
            // the census's own must-fail: a recorder that drops a field sufficiency distinguishes
            const std::string name = argv[++i];
            using M = es::detail::ProofMutant;
            const std::map<std::string, M> mutants = {{"drop_src", M::DropSrc},   {"drop_tc", M::DropTc},     {"drop_out_port", M::DropOutPort},
                                                      {"drop_tree", M::DropTree}, {"drop_save", M::DropSave}, {"drop_pos", M::DropPos},
                                                      {"drop_rowform", M::DropRowform}, {"drop_shape", M::DropShape},
                                                      {"plant_branch", M::PlantUnkeyedBranch}, {"drop_order", M::DropOrder},
                                                      {"drop_param_name", M::DropParamName}, {"drop_get", M::DropGet},
                                                      {"drop_lane", M::DropLane}};
            if (!mutants.contains(name)) {
                std::printf("--recorder-mutant takes: drop_src, drop_tc, drop_out_port, drop_tree, drop_save, drop_pos, drop_rowform, drop_shape, plant_branch, drop_order, drop_param_name, drop_get, drop_lane\n");
                return 2;
            }
            recorder_mutant = mutants.at(name);
        } else if (std::strcmp(argv[i], "--ledger-out") == 0 && has_value) {
            ledger_out = argv[++i];
        } else if (std::strcmp(argv[i], "--ledger-mutant") == 0 && has_value) {
            ledger_empty_mutant = std::strcmp(argv[++i], "empty") == 0;
            if (!ledger_empty_mutant) {
                std::printf("--ledger-mutant takes: empty\n");
                return 2;
            }
        } else if (std::strcmp(argv[i], "--out") == 0 && has_value) {
            out_tsv = argv[++i];
        } else if (std::strcmp(argv[i], "--jobs") == 0 && has_value) {
            jobs = static_cast<unsigned>(std::strtoul(argv[++i], nullptr, 10));
        } else if (std::strcmp(argv[i], "--shard") == 0 && has_value) {
            char* slash = nullptr;
            shard = static_cast<unsigned>(std::strtoul(argv[++i], &slash, 10));
            shards = *slash == '/' ? static_cast<unsigned>(std::strtoul(slash + 1, nullptr, 10)) : 0;
            if (shards == 0 || shard >= shards) {
                std::printf("bad --shard %s\n", argv[i]);
                return 2;
            }
        } else {
            std::printf("unknown or incomplete option: %s\n", argv[i]);
            return 2;
        }
    }
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    fs::create_directories(work);
    if (!renames.empty() && (!only || !mutate.empty() || sweep)) {
        std::printf("--rename judges one script: give --only, and no --mutate or --compile-sweep\n");
        return 2;
    }
    set_text_corpus_boundary(text_corpus == "boundary");
    if (sweep && jobs > 1) {
        std::printf("--compile-sweep prints its own summary; run it with --shard K/N instead of --jobs\n");
        return 2;
    }
    if (expect_pure_reads && (!assumed_pure || jobs > 1)) {
        std::printf("--expect-pure-reads counts this process's compares: give it with --assume-pure and without --jobs\n");
        return 2;
    }
    if (!census_cache.empty() && assumed_pure) {
        std::printf("--census-cache keys verdicts on the oracle's sources, not on --assume-pure: give one\n");
        return 2;
    }
    if (!census_cache.empty() && !verdicts.empty()) {
        std::printf("--census-cache and --verdicts key verdicts differently: give one\n");
        return 2;
    }
    if (recheck_percent > 100 || dll_recheck_percent > 100) {
        std::printf("--recheck and --dll-recheck take a percentage, 0 to 100\n");
        return 2;
    }
    if (const std::vector<std::string> unknown = es::set_lift_kinds_off(lift_off); !unknown.empty()) {
        std::printf("--lift-off: no switch named %s (a recognizer kind, or one of:", unknown.front().c_str());
        for (const std::string_view s : es::lift_switch_names()) std::printf(" %.*s", static_cast<int>(s.size()), s.data());
        std::printf(")\n");
        return 2;
    }
    if (mutate.find(',') != std::string::npos) {
        if (!only) {
            std::printf("--mutate with a list runs one script's mutants: give --only\n");
            return 2;
        }
        return run_mutant_batch(argc, argv, mutate, jobs, work);
    }
    // A compile sweep with kinds off is judged by the sweep's own line: it answers "does it compile", not "is it equivalent".
    if (!lift_off.empty() && only && mutate.empty() && renames.empty() && !sweep && !lift_off_child) return run_lift_off_check(argc, argv, work);
    if ((!features_out.empty() || !fragments_out.empty() || !ledger_out.empty()) &&
        (!mutate.empty() || !renames.empty() || sweep || !lift_off.empty())) {
        std::printf("--features-out and --ledger-out take the unmutated census only: no --mutate, --rename, --compile-sweep or --lift-off\n");
        return 2;
    }
    // Both read or write what the editor trusts, so both take the editor's own lift of the scripts and nothing else.
    const bool alters_lift = only || !mutate.empty() || !renames.empty() || sweep || !lift_off.empty() || !without.empty() ||
                             !helper_mutant.empty() || assumed_pure || es::detail::g_mutant_vector_lane_next || !judge_raw;
    if ((!verdicts_out.empty() || !fingerprints.empty()) && (alters_lift || (shards > 1 && claims.empty()))) {
        std::printf("--verdicts-out and --fingerprints need --judge-raw and take the unmutated census only: no --only, --mutate or --shard\n");
        return 2;
    }
    if ((!verdicts_out.empty() && !fingerprints.empty()) || (sample && fingerprints.empty())) {
        std::printf("--sample goes with --fingerprints, which judges nothing and so has no --verdicts-out\n");
        return 2;
    }
    dll_store::configure({dll_store_root, dll_recheck_percent});
    if (claims.empty()) dll_store::trim(1ull << 30);
    if (!without.empty()) {
        if (jobs > 1 || shards > 1) {
            std::printf("--without runs in one process: drop --jobs and --shard\n");
            return 2;
        }
        const fs::path dir = fs::absolute(work) / "catalog_without";
        if (!write_catalog_without(catalog_dir, without, dir)) return 1;
        catalog_dir = dir;
    }
    if (jobs > 1 && shards == 1 && !only)
        return run_sharded(argc, argv, jobs, work, out_tsv, features_out, fragments_out, ledger_out, ledger_empty_mutant, catalog_dir,
                           exit_pins, corpus / "StreamingScriptWin10", blockers_out, {verdicts_out, fingerprints, sample});

    const auto toolset = fingerprints.empty() ? es::find_script_toolset() : echo::Result<es::MsvcToolset>(es::MsvcToolset{});
    if (!toolset.ok()) {
        std::printf("FAIL %s\n", toolset.diagnostics().front().message.c_str());
        return 1;
    }
    wchar_t self[MAX_PATH];
    const DWORD self_len = GetModuleFileNameW(nullptr, self, MAX_PATH);
    const auto harness = self_len > 0 && self_len < MAX_PATH ? es::oracle_harness_version(self) : std::nullopt;
    if (!harness) {
        std::printf("FAIL this executable cannot be read to version its verdicts\n");
        return 1;
    }
    const auto catalog = es::NodeCatalog::load(catalog_dir, exit_pins);
    if (!catalog.ok()) {
        std::printf("FAIL the node catalogue does not load: %s\n", catalog.diagnostics().front().message.c_str());
        return 1;
    }
    const es::SchemaTable schema = load_harness_schema(catalog_dir);
    // H2's execution check stands in for the coverage check where its ledger proves a helper body; a table or ledger
    // that does not load proves nothing
    const auto helper_table = es::load_helper_table(catalog_dir);
    const auto helper_ledger = es::load_helper_ledger(catalog_dir);
    const es::HelperTable helper_rows = helper_table.has_value() ? helper_table.value() : es::HelperTable{};
    const es::HelperLedger helper_verdicts = helper_ledger.has_value() ? helper_ledger.value() : es::HelperLedger{};
    const std::map<u64, fs::path> containers = index_containers(corpus / "StreamingScriptWin10");
    if (containers.empty()) {
        std::printf("FAIL no script containers under %s\n", (corpus / "StreamingScriptWin10").string().c_str());
        return 1;
    }

    // Under a mutation a script counts only if its unmutated recompile is equivalent, so a catch is the
    // mutation's doing and not a difference the script already had.
    std::size_t planted = 0, caught = 0, refused_mutants = 0, baseline_identical = 0, no_site = 0, held = 0;
    std::size_t compare_swaps = 0, arithmetic_flips = 0;
    const bool neutral = mutate == "renumber" || mutate == "reorder";
    std::size_t sweep_scripts = 0, sweep_accepted = 0, sweep_failed = 0, sweep_refused = 0;
    es::ScriptDllCache sweep_cache({work / "sweep_cache"});
    const std::string census_inputs = census_cache.empty() ? std::string() : census_inputs_digest(catalog_dir, exit_pins);
    const u64 recheck_seed = (static_cast<u64>(std::random_device{}()) << 32) | std::random_device{}();
    const auto rechecked = [&](u64 asset) {
        u64 z = asset ^ recheck_seed;   // splitmix64
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
        return recheck_percent > 0 && (z ^ (z >> 31)) % 100 < recheck_percent;
    };
    std::size_t cache_hits = 0, cache_rechecks = 0, cache_mismatches = 0;
    std::vector<Row> rows;
    std::size_t index = 0;
    const bool code_mutant = mutate == "savevar" || mutate == "savethread" || mutate == "shutdown" || mutate == "setyield" || mutate == "realdivlog";
    bool plant_in_code = false;   // judge breaks the emitted load_graph before compiling it
    SaveSites planted_sites;      // where: the baseline save's threads and changed variables
    std::optional<echo::u32> delay_node;   // judge drops this node's delayed-init yields
    std::vector<std::tuple<std::uintmax_t, u64, fs::path>> queue;
    for (const auto& [asset, container] : containers) {
        std::error_code size_error;
        queue.emplace_back(claims.empty() ? 0 : fs::file_size(container, size_error), asset, container);
    }
    // Claimed shards take the slowest scripts first, so they start early and the shards end together: by the seconds
    // the --claim-order census took on each, and the scripts it does not list before all of them, biggest file first.
    std::map<u64, double> previous_seconds;
    if (const auto previous = claim_order.empty() ? std::nullopt : read_rows(claim_order)) {
        for (const Row& r : *previous) previous_seconds[r.asset] = r.lift_s + r.gen_s + r.compare_s;
    }
    if (!claims.empty()) {
        std::stable_sort(queue.begin(), queue.end(), [&](const auto& a, const auto& b) {
            const auto pa = previous_seconds.find(std::get<1>(a)), pb = previous_seconds.find(std::get<1>(b));
            const bool listed_a = pa != previous_seconds.end(), listed_b = pb != previous_seconds.end();
            if (listed_a != listed_b) return listed_b;
            return listed_a ? pa->second > pb->second : std::get<0>(a) > std::get<0>(b);
        });
    }
    for (const auto& [container_size, asset, container] : queue) {
        if (only && asset != *only) continue;
        if (sample && !in_sample(asset)) continue;
        if (claims.empty()) {
            if (index++ % shards != shard) continue;
        } else if (const auto mine = claim_script(claims, asset); !mine) {
            std::printf("FAIL cannot write a claim under %s\n", claims.string().c_str());
            return 1;
        } else if (!*mine) {
            continue;
        }
        Row row;
        row.asset = asset;
        auto t0 = std::chrono::steady_clock::now();
        std::vector<echo::u8> container_bytes = read_bytes(container);
        const std::string container_sha = es::container_sha256(container_bytes);
        row.stock_dll = es::stock_dll_sha256(container_bytes);
        es::detail::g_helper_outputs.clear();
        es::detail::g_helper_perturb = helper_mutant == "perturb_all" ? "*" : "";
        es::StockGraphLift lift = es::lift_stock_graph(std::move(container_bytes), asset, catalog.value(), judge_raw);
        es::detail::g_helper_perturb.clear();
        const std::map<std::string, std::string> helper_outputs = std::exchange(es::detail::g_helper_outputs, {});
        row.lift_s = seconds_since(t0);
        if (!blockers_out.empty() && !lift.reason.empty()) row.blockers = lift_blocker_list(read_bytes(container), asset, catalog.value());
        if (!lift.reason.empty() && !(judge_raw && lift.raw_only)) {
            row.verdict = "refused";
            row.stage = "lift";
            row.reason = lift.reason;
            std::printf("ORACLE %s refused: the lift is not whole: %s\n", hex16(asset).c_str(), one_line(lift.reason, 200).c_str());
            rows.push_back(std::move(row));
            continue;
        }
        if (only) std::ofstream(work / (hex16(asset) + ".graph"), std::ios::binary) << lift.graph;   // kept for inspection
        const auto parsed = es::parse_graph(lift.graph);
        if (!parsed.ok()) {
            row.verdict = "refused";
            row.stage = "codegen";
            row.reason = "the lifted graph text does not parse: " + parsed.diagnostics().front().message;
            rows.push_back(std::move(row));
            continue;
        }
        if (!lift.reason.empty()) row.raw = raw_parts(parsed.value());
        if (!fingerprints.empty()) {
            if (const auto gen = es::recompile_source(parsed.value(), catalog.value(), asset); gen.ok()) row.cpp = es::generated_cpp_sha256(gen.value().cpp);
            row.verdict = "not judged";
            row.stage = "fingerprint";
            rows.push_back(std::move(row));
            continue;
        }
        // Under --census-cache the key holds what the verdict depends on besides the C++: the oracle's sources, the
        // catalogue, the lifted graph and the flow facts the differential reads directly.
        const std::string key_version = (census_cache.empty()
                                             ? *harness
                                             : std::string("census-1 oracle-") + kOracleFingerprint + " inputs-" + census_inputs + " lift-" +
                                                   sha_of(lift.graph) + " applied-" + applied_digest(lift.applied)) +
                                        (text_corpus.empty() ? "" : " text-corpus-" + text_corpus);
        const fs::path& verdict_dir = census_cache.empty() ? verdicts : census_cache;
        if (sweep) {
            // Every graph codegen accepts must compile; a refusal is the earlier, reasoned answer.
            for (auto& [label, graph] : sweep_variants(parsed.value())) {
                const auto gen = es::recompile_source(graph, catalog.value(), asset);
                if (!gen.ok()) {
                    ++sweep_refused;
                    continue;
                }
                ++sweep_accepted;
                const std::string tu = echo::script_build_source(gen.value().cpp);
                const auto key = sweep_cache.key(tu, toolset.value(), echo::keys::map_scoped("lift_sweep", hex16(asset)).value());
                const es::ScriptDllCache::Built built = sweep_cache.get_or_build(key, tu);
                if (built.ok()) continue;
                ++sweep_failed;
                const fs::path kept = work / ("sweep_fail_" + hex16(asset) + "_" + std::to_string(sweep_failed) + ".graph");
                std::ofstream(kept, std::ios::binary) << es::serialize(graph);
                std::printf("SWEEP FAIL %s %s: codegen accepted it and it does not compile: %s: %s (graph kept as %s)\n",
                            hex16(asset).c_str(), label.c_str(), built.diagnostics().front().code.c_str(),
                            one_line(built.diagnostics().front().message, 300).c_str(), kept.filename().string().c_str());
            }
            ++sweep_scripts;
            continue;
        }

        // One verdict: the editor's recompile of `graph`, from the cache when its C++ was judged before.
        // `source_mutation` names a mutation of the generated C++; with no site for it the stage is "no site".
        fs::path stock_container = container;
        bool read_cache = !cache_selfcheck;   // the self-check's first judgement is always a fresh compare
        bool perturbing_helper = false;       // a coverage judgement keeps no proof keys
        const auto judge = [&](const es::AuthoredGraph& graph, bool use_cache, Row& r, const std::string& source_mutation = {}) {
            const auto g0 = std::chrono::steady_clock::now();
            auto gen = es::recompile_source(graph, catalog.value(), asset);
            r.gen_s = seconds_since(g0);
            if (!gen.ok()) {
                r.verdict = "refused";
                r.stage = "codegen";
                r.reason = gen.diagnostics().front().code + ": " + gen.diagnostics().front().message;
                if (!blockers_out.empty() && source_mutation.empty()) r.codegen = es::codegen_refusal_census(graph, catalog.value(), asset);
                return;
            }
            r.cpp = es::generated_cpp_sha256(gen.value().cpp);
            // the recorder mutant re-records from the generated C++, which the compare later consumes
            const std::string unmutated_cpp = recorder_mutant != es::detail::ProofMutant::None ? gen.value().cpp : std::string();
            const bool keep_keys = (!features_out.empty() || !fragments_out.empty() || !ledger_out.empty()) && source_mutation.empty() && !perturbing_helper;
            if (keep_keys && !fragment_text_dir.empty()) write_fragment_texts(fragment_text_dir, gen.value().cpp);
            const auto keep_proof_keys = [&] {
                if (!keep_keys) return;
                es::GeneratedModule keys;
                if (recorder_mutant == es::detail::ProofMutant::None) {
                    keys.feature_keys = gen.value().feature_keys;
                    keys.features = gen.value().features;
                    keys.fragment_hashes = gen.value().fragment_hashes;
                } else {
                    // everything generate() filled, minus only what record_features recomputes: a field copied by
                    // name was lost twice (shapes, entry_folds) and each loss read as the arm's conflict
                    keys = gen.value();
                    keys.cpp = unmutated_cpp;
                    keys.feature_keys.clear();
                    keys.features.clear();
                    keys.fragment_hashes.clear();
                    es::record_features(graph, catalog.value(), keys, recorder_mutant);
                    keys.cpp.clear();
                }
                r.features = es::census_feature_rows(asset, keys);
                r.fragments = es::census_fragment_rows(asset, keys);
                r.proof_keys = std::move(keys);
            };
            if (!source_mutation.empty() && !mutate_source(gen.value().cpp, source_mutation)) {
                r.verdict = "refused";
                r.stage = "no site";
                return;
            }
            if (delay_node && !drop_delayinit_yields(gen.value().cpp, *delay_node)) {
                r.verdict = "refused";
                r.stage = "codegen";
                r.reason = "no execute function for the delayinit mutation's node";
                return;
            }
            if (plant_in_code) {
                if (const std::string none = plant_code_mutant(gen.value().cpp, mutate, planted_sites); !none.empty()) {
                    r.verdict = "refused";
                    r.stage = "codegen";
                    r.reason = "no load_graph site for the " + mutate + " mutation: " + none;
                    return;
                }
            }
            const std::string key = es::recompile_key(asset, gen.value().cpp, container_sha, toolset.value().version, key_version);
            if (interpreted::in_use()) use_cache = false;   // its verdicts are of the compiled script
            std::optional<es::RecompileVerdict> cached;
            if (use_cache && read_cache && !verdict_dir.empty()) {
                // a verdict filed without its counts is judged again, which files them
                if (const auto v = es::read_recompile_verdict(es::recompile_verdict_file(verdict_dir, key));
                    v && v->asset == asset && v->counts) {
                    ++cache_hits;
                    if (!rechecked(asset)) {
                        r.verdict = v->identical ? "equivalent" : "differs";
                        if (v->identical) keep_proof_keys();
                        r.stage = "cache";
                        r.reason = v->detail;
                        if (!cache_mutant_drop_counts) {
                            r.nodes = v->counts->nodes;
                            r.routes = v->counts->routes;
                            r.stock_faults = v->counts->stock_faults;
                        }
                        return;
                    }
                    cached = v;   // judged again below, and the two must agree
                }
            }
            OracleLift subject{lift.lifted, lift.applied, std::move(gen.value().cpp), {}};
            for (const auto& [stock_id, our_id] : match_nodes(parsed.value(), graph)) {
                if (stock_id != our_id) subject.our_ids[stock_id] = our_id;
            }
            if (!claims.empty() && !out_tsv.empty()) {
                // A script that crashes takes this process with it; the file then already holds its row and the ones before.
                Row crashed = row;
                crashed.verdict = "refused";
                crashed.stage = kCrashStage;
                crashed.reason = "the comparison with the game's script crashed";
                rows.push_back(std::move(crashed));
                write_rows(out_tsv, rows);
                rows.pop_back();
            }
            const auto c0 = std::chrono::steady_clock::now();
            const OracleOutcome o = oracle_differential(toolset.value(), schema, asset, stock_container, work, subject);
            r.compare_s = seconds_since(c0);
            r.stage = "compare";
            r.save_sites = o.save_sites;
            r.nodes = o.nodes_compared;
            r.routes = o.routes_compared;
            r.stock_faults = o.stock_faults;
            // A script stock shipped with no node body has no node record to compare; its graph entries and
            // variables still are.
            const bool no_bodies = lift.lifted.nodes.empty();
            const bool identical = o.status == "equal" && !o.defaults_gap && (o.nodes_compared > 0 || no_bodies);
            r.verdict = identical ? "equivalent" : o.status == "equal" || o.status == "differs" ? "differs" : "refused";
            if (identical) keep_proof_keys();
            if (identical && no_bodies) {
                r.reason = "no node bodies in stock or ours; the graph entries and the variables equal";
            } else if (identical) {
                r.reason = std::to_string(o.nodes_compared) + " node records, " + std::to_string(o.routes_compared) +
                           " routes, the graph entries and the variables equal";
            } else if (o.status == "equal") {
                r.reason = o.defaults_gap ? "variable defaults differ" : "no node record compared";
            } else {
                r.reason = o.status + (o.first_difference.empty() ? "" : ": " + o.first_difference);
            }
            if (cached) {
                ++cache_rechecks;
                std::string detail = r.reason;
                std::replace_if(detail.begin(), detail.end(), [](char c) { return c == '\n' || c == '\r'; }, ' ');
                if (cached->identical != identical || cached->detail != detail ||
                    *cached->counts != es::CompareCounts{r.nodes, r.routes, r.stock_faults}) {
                    ++cache_mismatches;
                    std::printf("CACHE-MISMATCH %s: cached %s (%s), judged %s (%s)\n", hex16(asset).c_str(),
                                cached->identical ? "equivalent" : "differs", one_line(cached->detail, 200).c_str(), r.verdict.c_str(),
                                one_line(r.reason, 200).c_str());
                }
            }
            if (use_cache && !verdict_dir.empty() && (r.verdict != "refused")) {
                const es::RecompileVerdict filed{asset, identical, r.reason, es::CompareCounts{r.nodes, r.routes, r.stock_faults}};
                if (!es::write_recompile_verdict(es::recompile_verdict_file(verdict_dir, key), filed)) {
                    std::printf("ORACLE %s: the verdict did not write under %s\n", hex16(asset).c_str(), verdict_dir.string().c_str());
                }
            }
        };

        // A save/load mutant is placed by what the baseline's own save held, so that run is not cached.
        judge(parsed.value(), !code_mutant, row);
        // A nested helper body is proven by the recompile only where the differential observes its outputs: each output
        // that reaches the graph is perturbed in turn, and that recompile must differ. One it cannot see is refused.
        if (row.verdict == "equivalent" && helper_mutant.empty() && !interpreted::in_use()) {
            for (const auto& [output, unperturbable] : helper_outputs) {
                std::string unseen;
                if (!unperturbable.empty()) {
                    unseen = unperturbable;
                } else {
                    es::detail::g_helper_perturb = output;
                    const es::StockGraphLift perturbed = es::lift_stock_graph(read_bytes(container), asset, catalog.value(), judge_raw);
                    es::detail::g_helper_perturb.clear();
                    if (perturbed.graph == lift.graph) continue;   // the output reaches nothing in the graph
                    const auto perturbed_graph = es::parse_graph(perturbed.graph);
                    Row p;
                    if (!perturbed.reason.empty() && !(judge_raw && perturbed.raw_only)) {
                        unseen = "the perturbed lift refused: " + perturbed.reason;
                    } else if (!perturbed_graph.ok()) {
                        unseen = "the perturbed graph does not parse";
                    } else {
                        perturbing_helper = true;
                        judge(perturbed_graph.value(), false, p);
                        perturbing_helper = false;
                        if (p.verdict != "differs") unseen = "perturbed, the recompile is " + p.verdict + " (" + p.reason + ")";
                    }
                }
                if (unseen.empty()) continue;
                const std::string unproven = es::helper_output_ledger_refusal(output, helper_rows, helper_verdicts);
                if (unproven.empty()) continue;
                row.verdict = "refused";
                row.stage = "helper";
                row.reason = "the differential does not observe helper output " + output + ": " + unseen + "; " + unproven;
                row.features = {};
                row.fragments = {};
                row.proof_keys = {};
                break;
            }
        }
        std::printf("ORACLE %s %s (%s, %.1f s): %s\n", hex16(asset).c_str(), row.verdict.c_str(), row.stage.c_str(),
                    row.lift_s + row.gen_s + row.compare_s, one_line(row.reason, 300).c_str());
        if (cache_selfcheck && row.stage == "compare" && row.verdict != "refused" && !code_mutant) {
            // the verdict just filed, read back, must give the census row the compare gave
            Row again;
            again.asset = row.asset;
            read_cache = true;
            judge(parsed.value(), true, again);
            const bool same = again.stage == "cache" && again.verdict == row.verdict && again.reason == row.reason &&
                              again.nodes == row.nodes && again.routes == row.routes && again.stock_faults == row.stock_faults;
            cache_selfcheck_failed += !same;
            ++cache_selfchecked;
            std::printf("CACHE-SELFCHECK %s %s: compare %s %zu %zu %zu, cache (%s) %s %zu %zu %zu\n", same ? "ok" : "FAIL",
                        hex16(asset).c_str(), row.verdict.c_str(), row.nodes, row.routes, row.stock_faults, again.stage.c_str(),
                        again.verdict.c_str(), again.nodes, again.routes, again.stock_faults);
        }
        if (!renames.empty()) {
            // The edited-script oracle: the graph with its level names retyped (the product's own edit) must differ
            // from stock, must equal the stock container with those names replaced, and must differ again from that
            // with one rename skipped. Together: the edit changed those constants and nothing else.
            std::size_t renamed = 0;
            const es::Edit edit = es::rename_symbol_literals(parsed.value(), catalog.value(), renames, renamed);
            std::vector<echo::u8> expected = read_bytes(container);
            const std::size_t sites = rename_in_bytes(expected, renames);
            const fs::path expected_file = work / (hex16(asset) + "_renamed.bin");
            std::ofstream(expected_file, std::ios::binary).write(reinterpret_cast<const char*>(expected.data()), static_cast<std::streamsize>(expected.size()));
            Row vs_stock, vs_expected, skipped;
            if (edit.graph && renamed > 0) {
                judge(*edit.graph, false, vs_stock);
                stock_container = expected_file;
                judge(*edit.graph, false, vs_expected);
                es::AuthoredGraph one_skipped = *edit.graph;
                if (restore_one_rename(one_skipped, renames)) judge(one_skipped, false, skipped);
                stock_container = container;
            }
            const bool pass = row.verdict == "equivalent" && edit.graph && renamed > 0 && vs_stock.verdict == "differs" &&
                              vs_expected.verdict == "equivalent" && skipped.verdict == "differs";
            std::printf("RENAME-ORACLE %s %s: %zu literals renamed, %zu stock sites replaced; ours vs stock %s (%s); ours vs renamed stock "
                        "%s (%s); one rename skipped vs renamed stock %s (%s)%s\n",
                        pass ? "PASS" : "FAIL", hex16(asset).c_str(), renamed, sites, vs_stock.verdict.c_str(), one_line(vs_stock.reason, 200).c_str(),
                        vs_expected.verdict.c_str(), one_line(vs_expected.reason, 200).c_str(), skipped.verdict.c_str(),
                        one_line(skipped.reason, 200).c_str(), edit.graph ? "" : (": " + edit.refusal).c_str());
            return pass ? 0 : 1;
        }
        if (!mutate.empty() && row.verdict == "equivalent") {
            ++baseline_identical;
            es::AuthoredGraph mutated = parsed.value();
            echo::u32 operator_node = 0;
            std::string literal_site;
            const OperatorChange operator_change = mutate == "operator" ? change_one_operator(mutated, operator_node) : OperatorChange::None;
            compare_swaps += operator_change == OperatorChange::Compare;
            arithmetic_flips += operator_change == OperatorChange::Arithmetic;
            const bool source_mutant = mutate == "extend" || mutate == "value" || mutate == "strtext" || mutate == "boolget" || mutate == "waitsense" || mutate == "shuffleorder" || mutate == "actorindex" || mutate == "actornodeid" || mutate == "actorwhole" || mutate == "repeatpark" || mutate == "tracewidth";
            Row m;
            m.asset = asset;
            if (source_mutant) judge(mutated, false, m, mutate);
            std::string probe;
            if (code_mutant) {
                const auto gen = es::recompile_source(mutated, catalog.value(), asset);
                if (gen.ok()) probe = gen.value().cpp;
            }
            std::string site_missing;
            if (code_mutant) site_missing = probe.empty() ? "codegen refused" : plant_code_mutant(probe, mutate, row.save_sites);
            const bool planted_one = source_mutant          ? m.stage != "no site"
                                     : code_mutant          ? site_missing.empty()
                                     : mutate == "literal"  ? change_one_literal(mutated, catalog.value(), literal_site)
                                     : mutate == "link"     ? swap_two_links(mutated)
                                     : mutate == "unread"   ? drop_unread_variables(mutated)
                                     : mutate == "renumber" ? renumber_nodes(mutated)
                                     : mutate == "reorder"  ? reorder_records(mutated)
                                     : mutate == "none"     ? none_as_zero(mutated)
                                     : mutate == "delayinit" ? (delay_node = clear_delayinit(mutated)).has_value()
                                     : mutate == "exit"     ? drop_own_exit(mutated)
                                     : mutate == "external" ? flip_external_wait(mutated)
                                     : mutate == "exttext"  ? change_external_text(mutated)
                                     : mutate == "exprtext" ? change_expression_text(mutated, catalog.value(), literal_site)
                                     : mutate == "cmptext"  ? change_compared_text(mutated, literal_site)
                                     : mutate == "sendactor" ? drop_send_actor(mutated)
                                     : mutate == "sendinline" ? call_inlined_send(mutated)
                                     : mutate == "initialize" ? demote_initialize(mutated, literal_site)
                                     : mutate == "textdefault" ? change_text_default(mutated)
                                     : mutate == "listenactor" ? drop_listener_actor(mutated)
                                     : mutate == "listenconst" ? drop_listener_actor_const(mutated)
                                     : mutate == "listengate" ? drop_listener_gate(mutated)
                                     : mutate == "whilecond" ? drop_while_condition(mutated)
                                     : mutate == "bitwise"  ? rotate_one_bitwise(mutated)
                                     : mutate == "seltext"  ? swap_two_inputs(mutated, "SelectText", "if true", "if false")
                                     : mutate == "strcat"   ? swap_two_inputs(mutated, "ConcatenateText", "a", "b")
                                     : mutate == "veccomp"  ? swap_two_inputs(mutated, es::kSetVariableType, "value.x", "value.y")
                                     : mutate == "settext"  ? swap_two_inputs(mutated, "SelectText", "if true", "if false", true) ||
                                                                  swap_two_inputs(mutated, "ConcatenateText", "a", "b", true)
                                     : mutate == "splat"    ? drop_splat_component(mutated)
                                     : mutate == "veclane"  ? swap_vector_lanes(mutated)
                                     : mutate == "real2src" ? retarget_real2_wire(mutated, catalog.value())
                                     : mutate == "callarg"  ? drop_call_argument_wire(mutated)
                                     : mutate == "vecinit"  ? change_vector_default(mutated)
                                     : mutate == "real2const" ? change_real2_store(mutated, false)
                                     : mutate == "real2lane" ? change_real2_store(mutated, true)
                                     : mutate == "extarg"   ? drop_external_argument_wire(mutated)
                                     : mutate == "exprop"   ? zero_operator_into_expression(mutated, catalog.value())
                                     : mutate == "imulhi"   ? retype_one_operator(mutated, "MultiplyHighInteger", "MultiplyIntegers")
                                     : mutate == "ishr"     ? retype_one_operator(mutated, "ShiftRightUnsignedInteger", "ShiftRightInteger")
                                     : mutate == "safediv"  ? retype_one_operator(mutated, "SafeDivideNumbers", "DivideNumbers")
                                     : mutate == "rseed"    ? retype_one_operator(mutated, "GraphSeed", "ThreadStartTime")
                                     : mutate == "s0"       ? zero_first_character(mutated, catalog.value())
                                     : mutate == "switch"   ? merge_switch_case(mutated)
                                     : mutate == "evalorder" ? swap_vector_leaf_order(mutated)
                                     : mutate == "thendrop" ? drop_then_evaluation(mutated, catalog.value())
                                     : mutate == "exprdelay" ? flip_expression_delayinit(mutated, catalog.value())
                                     : mutate == "wire"     ? swap_component_sources(mutated)
                                     : mutate == "textwire" ? drop_text_wire(mutated, catalog.value())
                                     : mutate == "delayearly" ? flip_early_delay(mutated)
                                     : mutate == "nodeid"   ? whole_actor_read(mutated)
                                     : mutate == "clock"    ? swap_clock(mutated)
                                     : mutate == "vector"   ? retarget_vector_wire(mutated, catalog.value())
                                     : mutate == "listenlimit" ? drop_listen_limit(mutated)
                                     : mutate == "extrapin" ? drop_extra_pin(mutated, catalog.value())
                                     : mutate == "textset"  ? retarget_text_set(mutated)
                                     : mutate == "symbol"   ? change_compared_symbol(mutated, literal_site)
                                     : mutate == "negate"   ? clear_branch_negate(mutated)
                                     : mutate == "fork"     ? unfork(mutated, catalog.value(), false)
                                     : mutate == "multifork" ? unfork(mutated, catalog.value(), true)
                                     : mutate == "fparam"   ? shift_function_parameter(mutated)
                                     : mutate == "calltext" ? change_call_texts(mutated)
                                     : mutate == "setparam" ? shift_function_output(mutated)
                                     : mutate == "operator" ? operator_change != OperatorChange::None
                                                            : change_clip(mutated, mutate == "window");
            if (!planted_one) {
                ++no_site;
                std::printf("MUTANT %s: SKIP (no site for the %s mutation%s)\n", hex16(asset).c_str(), mutate.c_str(),
                            site_missing.empty() ? "" : (": " + site_missing).c_str());
            } else {
                ++planted;
                plant_in_code = code_mutant;
                planted_sites = row.save_sites;
                if (!source_mutant) judge(mutated, false, m);
                plant_in_code = false;
                delay_node.reset();
                // A mutant codegen refuses never reached the differential: counted apart, not as caught.
                const bool differs = m.stage == "compare" && m.verdict == "differs";
                caught += differs;
                refused_mutants += m.verdict == "refused";
                held += m.verdict == "equivalent";
                const char* outcome = neutral ? (m.verdict == "equivalent" ? "held equivalent" : differs ? "BROKE" : "refused")
                                              : (differs ? "caught" : m.verdict == "equivalent" ? "SURVIVED" : "refused");
                const std::string what = operator_change == OperatorChange::Compare      ? " (a compare swapped at its boundary, node " + hex16(operator_node) + ")"
                                         : operator_change == OperatorChange::Arithmetic ? " (an add flipped to a subtract, node " + hex16(operator_node) + ")"
                                                                                         : literal_site;
                std::printf("MUTANT %s %s%s: %s (%s)\n", hex16(asset).c_str(), mutate.c_str(), what.c_str(), outcome, one_line(m.reason, 300).c_str());
            }
        }
        rows.push_back(std::move(row));
    }
    if (sweep) {
        const bool pass = sweep_scripts > 0 && sweep_failed == 0;
        std::printf("COMPILE-SWEEP %s: %zu whole lifts, %zu graphs codegen accepted, %zu compiled, %zu failed to compile, "
                    "%zu refused by codegen\n",
                    pass ? "PASS" : "FAIL", sweep_scripts, sweep_accepted, sweep_accepted - sweep_failed, sweep_failed, sweep_refused);
        return pass ? 0 : 1;
    }
    if (!out_tsv.empty()) write_rows(out_tsv, rows);
    if (!fingerprints.empty()) return claims.empty() ? compare_fingerprints(fingerprints, rows, !sample) : 0;
    if (!verdicts_out.empty() && !write_verdict_table(verdicts_out, rows)) return 1;
    if (!blockers_out.empty()) write_blockers(blockers_out, rows);
    print_census(rows);
    if (const std::string off = es::lift_off_report(); !off.empty()) std::printf("LIFT-OFF sites skipped:\n%s", off.c_str());
    if (expect_pure_reads) {
        const std::size_t compared = pure_calls_compared();
        std::printf("--expect-pure-reads: %zu calls of an assumed-pure class compared as a multiset\n", compared);
        if (compared == 0) {
            std::printf("FAIL --expect-pure-reads: no call of an assumed-pure class reached a compared record\n");
            return 1;
        }
    }
    if (!census_cache.empty()) {
        std::printf("CENSUS-CACHE %zu hits, %zu rechecked, %zu mismatched\n", cache_hits, cache_rechecks, cache_mismatches);
    }
    if (dll_store::enabled()) {
        const dll_store::Counts& s = dll_store::counts();
        std::printf("DLL-STORE %zu hits, %zu built, %zu bypassed, %zu rechecked, %zu mismatched\n", s.hits, s.built, s.bypassed,
                    s.rechecked, s.mismatched);
    }
    if (cache_mismatches > 0) {
        std::printf("FAIL a cached verdict disagrees with a fresh judgement: clear %s and file the key gap\n", census_cache.string().c_str());
        return 1;
    }
    if (dll_store::counts().mismatched > 0) {
        std::printf("FAIL a stored script DLL differs from a fresh build of its key: clear %s and file the key gap\n",
                    dll_store_root.string().c_str());
        return 1;
    }
    if (cache_selfcheck && cache_selfchecked == 0) {
        std::printf("FAIL the cache self-check judged no verdict\n");
        return 1;
    }
    if (cache_selfcheck && cache_selfcheck_failed > 0) {
        std::printf("FAIL %zu verdicts read back from the census cache give another census row than their compare\n",
                    cache_selfcheck_failed);
        return 1;
    }
    if (!features_out.empty() || !fragments_out.empty() || !ledger_out.empty()) {
        std::string features, fragments;
        for (const Row& r : rows) {
            features += r.features;
            fragments += r.fragments;
        }
        if (!features_out.empty()) std::ofstream(features_out, std::ios::binary | std::ios::trunc) << features;
        if (!fragments_out.empty()) std::ofstream(fragments_out, std::ios::binary | std::ios::trunc) << fragments;
        if (!ledger_out.empty())
            return write_census_ledger(features, fragments, rows, catalog_dir, exit_pins, corpus / "StreamingScriptWin10", ledger_out,
                                       ledger_empty_mutant);
    }
    // A mutation no whole lift has a site for proves nothing either way: it is reported as skipped, never as
    // a pass. Once any lift holds a site the check below is mandatory.
    if (!mutate.empty() && planted == 0) {
        std::printf("MUTANT-CHECK SKIP (no site) %s: %zu equivalent before the mutation, none with a site for it\n", mutate.c_str(),
                    baseline_identical);
        return 3;
    }
    if (!mutate.empty() && neutral) {
        // numbering and record order are not behaviour: every planted mutant must stay equivalent
        const bool pass = planted > 0 && held == planted;
        std::printf("MUTANT-CHECK %s %s: %zu equivalent before the mutation, %zu planted, %zu held equivalent, %zu broke, "
                    "%zu refused, %zu with no site\n",
                    pass ? "PASS" : "FAIL", mutate.c_str(), baseline_identical, planted, held, caught, refused_mutants, no_site);
        return pass ? 0 : 1;
    }
    if (!mutate.empty()) {
        const bool pass = caught > 0 && caught + refused_mutants == planted;
        std::printf("MUTANT-CHECK %s %s: %zu equivalent before the mutation, %zu planted, %zu caught by the differential, "
                    "%zu refused before it, %zu survived, %zu with no site\n",
                    pass ? "PASS" : "FAIL", mutate.c_str(), baseline_identical, planted, caught, refused_mutants,
                    planted - caught - refused_mutants, no_site);
        if (mutate == "operator") {
            std::printf("MUTANT-CHECK operator sites: %zu compares swapped at their boundary, %zu arithmetic flips%s\n", compare_swaps,
                        arithmetic_flips, compare_swaps == 0 ? "; no whole lift holds a compare node yet" : "");
        }
        return pass ? 0 : 1;
    }
    if (!expect_verdict.empty()) {
        const auto at = std::find_if(rows.begin(), rows.end(), [&](const Row& r) { return only && r.asset == *only; });
        if (at == rows.end() || at->verdict != expect_verdict) {
            std::printf("FAIL expect: %s is %s, expected %s\n", only ? hex16(*only).c_str() : "(no --only)",
                        at == rows.end() ? "missing" : at->verdict.c_str(), expect_verdict.c_str());
            return 1;
        }
    }
    return rows.empty() && claims.empty() ? 1 : 0;   // a claiming shard may find every script taken
}
