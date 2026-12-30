#include <echo/foundation/primitives.hpp>
#include <echo/scripting/proof_ledger.hpp>

#include <echo/scripting/server_inputs.hpp>
#include <echo/scripting/stock_lift.hpp>

#include "codegen_fingerprint.hpp"
#include "oracle_fingerprint.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <iterator>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <sstream>
#include <thread>

namespace echo::script {
namespace {

using detail::ProofMutant;

Diagnostic ledger_error(std::string message) {
    return {Severity::Blocking, "SCR.PROOF.LEDGER", std::move(message), {}, {}};
}

std::vector<std::string> split(std::string_view s, char sep) {
    std::vector<std::string> out;
    std::size_t at = 0;
    while (true) {
        const std::size_t next = s.find(sep, at);
        out.emplace_back(s.substr(at, next == std::string_view::npos ? std::string_view::npos : next - at));
        if (next == std::string_view::npos) return out;
        at = next + 1;
    }
}

// Fields per family after the family name (grammar S3 4.3); op takes its opcode and an optional operand list.
int field_count(std::string_view family) {
    static const std::map<std::string_view, int> counts = {
        {"node", 3}, {"in", 4}, {"exit", 3}, {"get", 1}, {"getin", 3}, {"op", 2}, {"flow", 4}, {"fin", 4},
        {"var", 3}, {"event", 3}, {"save", 1}, {"global", 1}, {"raw", 1}, {"tree", 2}, {"trace", 2}, {"shape", 2}};
    const auto it = counts.find(family);
    return it == counts.end() ? -1 : it->second;
}

// The node's flow position: a listener's entry, inside a function, inside a loop body, else thread (4.3's order).
using IncomingLinks = std::unordered_map<u32, std::vector<const ExecLink*>>;

// Every node's flow position at once. Walking back from a node through ordinary nodes (a loop's body links back to
// the loop, so the walk stops at loops) gives "fn" when it meets a function entry, else "loop" when it meets a loop's
// body exit, else "thread"; a direct On Event gives "listen". One forward flood from the nodes those links enter is
// linear, where a walk back per node was quadratic on long chains.
std::unordered_map<u32, std::string_view> flow_positions(const AuthoredGraph& g, const IncomingLinks& incoming) {
    std::unordered_map<u32, const GraphNode*> by_id;
    by_id.reserve(g.nodes.size());
    for (const GraphNode& n : g.nodes) by_id.emplace(n.id, &n);
    const auto type_of = [&](u32 id) -> const std::string* {
        const auto it = by_id.find(id);
        return it == by_id.end() ? nullptr : &it->second->type;
    };
    std::unordered_map<u32, std::vector<u32>> onward;
    std::vector<u32> fn_seeds, loop_seeds;
    for (const auto& [to, links] : incoming) {
        for (const ExecLink* l : links) {
            const std::string* from = type_of(l->from);
            if (from == nullptr) continue;
            if (*from == kFunctionEntryType) fn_seeds.push_back(to);
            else if (*from == kWhileType || *from == kForLoopType || *from == kRepeatType) {
                if (l->exit == 0) loop_seeds.push_back(to);
            } else {
                onward[l->from].push_back(to);
            }
        }
    }
    const auto flood = [&](std::vector<u32> todo) {
        std::unordered_set<u32> reached(todo.begin(), todo.end());
        while (!todo.empty()) {
            const u32 at = todo.back();
            todo.pop_back();
            const auto next = onward.find(at);
            if (next == onward.end()) continue;
            for (const u32 to : next->second) {
                if (reached.insert(to).second) todo.push_back(to);
            }
        }
        return reached;
    };
    const std::unordered_set<u32> in_fn = flood(fn_seeds);
    const std::unordered_set<u32> in_loop = flood(loop_seeds);
    std::unordered_map<u32, std::string_view> out;
    out.reserve(g.nodes.size());
    for (const GraphNode& n : g.nodes) {
        bool listen = false;
        if (const auto into = incoming.find(n.id); into != incoming.end()) {
            for (const ExecLink* l : into->second) {
                const std::string* from = type_of(l->from);
                listen = listen || (from != nullptr && *from == kOnEventType);
            }
        }
        out.emplace(n.id, listen ? "listen" : in_fn.contains(n.id) ? "fn" : in_loop.contains(n.id) ? "loop" : "thread");
    }
    return out;
}

// A key field never holds ':'; an external call's ports are named `arg<n>:<function hash>`.
std::string key_port(std::string_view name) {
    std::string out(name);
    std::replace(out.begin(), out.end(), ':', '@');
    return out;
}

// The producer's output port and its pin type: lowering reads that port, and a Vector output splits into components.
std::string wired_output(const AuthoredGraph& g, const NodeCatalog& c, const DataLink& wire) {
    std::string type = "-";
    for (const CatalogPort& p : node_ports(g, c, wire.from)) {
        if (p.output && p.name == wire.out_port) type = std::to_string(p.type_code);
    }
    return key_port(wire.out_port) + "@" + type;
}

struct InputForm { std::string src, yld; };

InputForm input_form(const AuthoredGraph& g, const NodeCatalog& c, const GraphNode& n, const CatalogPort& p, bool into_node,
                     ProofMutant mutant) {
    InputForm f{"unset", "n"};
    bool expression = false;
    const auto wire = std::find_if(g.data.begin(), g.data.end(), [&](const DataLink& l) { return l.to == n.id && l.in_port == p.name; });
    const auto read = std::find_if(g.reads.begin(), g.reads.end(), [&](const VariableRead& r) { return r.node == n.id && r.port == p.name; });
    const auto lit = n.literals.find(p.name);
    if (wire != g.data.end()) {
        const GraphNode* from = g.node(wire->from);
        const NodeTypeInfo* ft = from ? c.find(from->type) : nullptr;
        // graph_commands lowers a Get Variable wired into an engine node or operator exactly as a variable read on
        // that port (a variable port edge, or a `var` leaf); only into an intrinsic is it an accessor of its own
        const bool get_variable = ft && ft->role == NodeRole::GetVariable;
        if (get_variable) {
            f.src = into_node && mutant != ProofMutant::GetVariableAsWire ? "var" : "plain";
        } else if (ft && ft->role == NodeRole::FunctionEntry) {
            f.src = "param";
        } else {
            expression = true;
            f.src = mutant == ProofMutant::DropOutPort ? "expr" : "expr@" + wired_output(g, c, *wire);
        }
    } else if (read != g.reads.end()) {
        f.src = read->port.ends_with(".nodeid") ? "varactor" : "var";
    } else if (lit != n.literals.end()) {
        const bool text = p.type_code == 5 || p.type_code == 6;
        const bool empty = text ? lit->second.text.empty() && !lit->second.empty_text : lit->second.bits == 0 && !lit->second.game_none;
        f.src = empty ? "lit0" : text ? "pool" : "lit";
        // codegen_vars: a fixed text over 63 characters copies 63 and stores its own terminator
        if (!empty && p.type_code == 6 && lit->second.text.size() > 63) f.src = "poolx";
        if (mutant == ProofMutant::KeyIncludesLiteralValue) f.src += "=" + (text ? lit->second.text : std::to_string(lit->second.bits));
    }
    // codegen_expr.cpp emit_accessor: an accessor that computes yields on a delayed init; a plain read into a game
    // node does not, into an intrinsic it does
    const bool accessor = expression || f.src == "plain" || f.src == "param";
    f.yld = (expression || (accessor && !into_node)) ? "y" : "n";
    return f;
}

// The variable machinery of one read, by the variable's kind. A read has no flow position and never waits by
// itself: the reading port's own `in:`/`op:`/`fin:` key holds the read's code.
std::string var_read_key(const AuthoredGraph& g, std::string_view variable) {
    std::string kind = "-";
    for (const GraphVariable& v : g.variables) {
        if (!variable.empty() && v.name == variable) kind = "k" + std::to_string(static_cast<int>(v.kind));
    }
    return "var:" + kind + ":read:d0";
}

bool is_intrinsic(NodeRole r) { return r != NodeRole::Bind && r != NodeRole::Expression && r != NodeRole::Operator; }

// The On Events lower() folded into the node they lead to, as lower() reports them: the folded one emits no
// node, its target carries the listener.
struct EntryFolds { std::set<u32> on_events, targets; };

EntryFolds entry_folds(const GeneratedModule& module) {
    EntryFolds out;
    for (const GeneratedModule::EntryFold& f : module.entry_folds) {
        out.on_events.insert(f.on_event);
        out.targets.insert(f.target);
    }
    return out;
}

// A lowered root's `op:` body with each value numbered by first use, so a value shared by two steps stays shared.
// A leaf names its producer's class: the body's step order is the order the leaves are evaluated in.
std::string canonical_root_body(const AuthoredGraph& g, const NodeCatalog& c, std::string_view body, bool keep_lane) {
    std::map<std::string, std::size_t, std::less<>> values;
    const auto number = [&](const std::string& v) { return "v" + std::to_string(values.try_emplace(v, values.size()).first->second); };
    std::string out;
    for (const std::string& step : split(body, ';')) {
        const std::vector<std::string> t = split(step, ' ');
        std::string canon = step;
        if (t[0] == "port" && t.size() == 3 && t[1].starts_with("node_")) {
            const GraphNode* leaf = g.node(static_cast<u32>(std::strtoul(t[1].c_str() + 5, nullptr, 16)));
            const NodeTypeInfo* info = leaf ? c.find(leaf->type) : nullptr;
            const std::string cls = info == nullptr ? "?" : info->bind_class.empty() ? info->name : info->bind_class;
            canon = "port " + cls + "/" + number(t[1]) + " " + t[2];
        } else if (t.size() == 2 && (t[0] == "q" || t[0] == "f" || t[0] == "i" || t[0] == "s")) {
            canon = t[0] + " " + number(step);
        } else if (t.size() == 2 && t[0] == "var") {
            // the variable is a value; the lane it reads (`var <member>.y`) is code
            const std::size_t lane = t[1].find('.');
            canon = "var " + number(step) + (lane == std::string::npos || !keep_lane ? "" : t[1].substr(lane));
        } else if (t[0] == "fparam" && t.size() == 3) {
            canon = t[0] + " " + t[1] + " " + number(step);
        }
        out += canon + ";";
    }
    return out;
}

std::string star_if(bool drop, std::string v) { return drop ? "*" : std::move(v); }

// The node's own keys, without what its producers contribute.
std::vector<std::string> own_keys(const AuthoredGraph& g, const NodeCatalog& c, const std::unordered_map<u32, std::string_view>& positions,
                                  const EntryFolds& folds, const GraphNode& n, ProofMutant m) {
    std::vector<std::string> keys;
    const NodeTypeInfo* info = c.find(n.type);
    if (info == nullptr || n.type == kRawType) {
        keys.push_back("raw:" + n.type);
        return keys;
    }
    const std::string cls = info->bind_class.empty() ? info->name : info->bind_class;
    const bool played = std::any_of(g.plays.begin(), g.plays.end(), [&](const PlayLink& p) { return p.to == n.id; });
    // a folded On Event emits no node and its target holds the listener; a clip or a played step runs inside
    // its player, with no execute_node of its own
    const std::string pos = star_if(m == ProofMutant::DropPos, folds.on_events.count(n.id) ? "fold" :
                                                               folds.targets.count(n.id) ? "foldat" :
                                                               n.clip.has_value() ? "clip" :
                                                               played ? "step" : std::string(positions.at(n.id)));
    const bool waits = waits_for_delayinit(g, c, n.id);
    const std::string delay = star_if(m == ProofMutant::DropDelay, !waits ? "d0" : n.delayinit_early ? "de" : "d1");
    const bool intrinsic = is_intrinsic(info->role);

    std::vector<std::string> operands;
    for (const CatalogPort& p : node_ports(g, c, n.id)) {
        if (p.output) continue;
        const InputForm f = input_form(g, c, n, p, !intrinsic, m);
        const std::string src = star_if(m == ProofMutant::DropSrc, f.src);
        const std::string yld = star_if(m == ProofMutant::DropYld, f.yld);
        const std::string tc = star_if(m == ProofMutant::DropTc, std::to_string(p.type_code));
        if (info->role == NodeRole::Operator) operands.push_back(src);
        else if (intrinsic) keys.push_back("fin:" + cls + "." + key_port(p.name) + ":" + tc + ":" + src + ":" + yld);
        else keys.push_back("in:" + cls + "." + key_port(p.name) + ":" + tc + ":" + src + ":" + yld);
    }
    if (info->role == NodeRole::Bind) {
        keys.insert(keys.begin(), "node:" + cls + ":" + pos + ":" + delay);
    } else if (info->role == NodeRole::Expression) {
        keys.insert(keys.begin(), "get:" + cls);
    } else if (info->role == NodeRole::Operator) {
        std::string list;
        for (const std::string& o : operands) list += (list.empty() ? "" : ",") + o;
        keys.insert(keys.begin(), "op:" + cls + ":" + (list.empty() ? "-" : list));
    } else if (info->role == NodeRole::GetVariable) {
        keys.insert(keys.begin(), var_read_key(g, n.variable));
    } else {
        // a Play Timeline's step list is one row per step it plays
        std::string variant = info->role == NodeRole::PlayTimeline
                                  ? "p" + std::to_string(std::count_if(g.plays.begin(), g.plays.end(), [&](const PlayLink& p) { return p.from == n.id; }))
                                  : "-";
        for (const GraphVariable& v : g.variables) {
            if (!n.variable.empty() && v.name == n.variable) variant = "k" + std::to_string(static_cast<int>(v.kind));
        }
        keys.insert(keys.begin(), "flow:" + cls + ":" + variant + ":" + pos + ":" + delay);
    }
    const bool stubless = (info->role == NodeRole::End && n.exits.empty()) || n.clip.has_value() || played;
    for (const CatalogExit& e : node_exits(n, *info)) {
        const bool linked = std::any_of(g.links.begin(), g.links.end(), [&](const ExecLink& l) { return l.from == n.id && l.exit == e.ordinal; });
        // A linked exit, an exit to End and an unlinked one routed to the lowering's stub End emit the same
        // `if (pin == ...) return <target>;` rows (proof_tests' exit_node / exit_end / delay_lit). An unlinked exit the
        // lowering gives no stub (a clip, a played step, an exit stock left open) emits none: `open`.
        const bool open = !linked && (stubless || std::find(n.open_exits.begin(), n.open_exits.end(), e.ordinal) != n.open_exits.end());
        const std::string row = open ? "open" : "row";
        keys.push_back("exit:" + cls + ":" + std::to_string(e.ordinal) + ":" + star_if(m == ProofMutant::DropRowform, row));
    }
    return keys;
}

// N1: a wired input's accessor inlines its producers, so their keys belong to the consumer too, once per path: not
// their exit rows nor a read's variable machinery, and of a node row only its class (`get:`), since the consumer
// calls the producer's code but not at the producer's position or delay.
using IncomingData = std::unordered_map<u32, std::vector<const DataLink*>>;

void add_closure(const IncomingData& feeds, const std::map<u32, std::vector<std::string>>& own, u32 node, int depth,
                 std::vector<std::string>& out, bool producer_class) {
    if (depth > 64) return;
    const auto in = feeds.find(node);
    if (in == feeds.end()) return;
    for (const DataLink* link : in->second) {
        const DataLink& l = *link;
        const auto it = own.find(l.from);
        if (it == own.end()) continue;
        for (const std::string& k : it->second) {
            if (k.starts_with("node:")) {
                if (producer_class) out.push_back("get:" + split(k, ':')[1]);
            }
            else if (!k.starts_with("exit:") && !k.starts_with("var:")) out.push_back(k);
        }
        add_closure(feeds, own, l.from, depth + 1, out, producer_class);
    }
}

bool is_ident(char ch) { return std::isalnum(static_cast<unsigned char>(ch)) || ch == '_'; }
bool is_hex(char ch) { return std::isxdigit(static_cast<unsigned char>(ch)) != 0; }

// The hex id inside a symbol name: execute_node_<hex>, expression_<hex>_<port>, node_<hex>, while_<hex>_count__,
// forloop_<hex>_count__.
std::string normalize_identifier(std::string_view id) {
    // an rdata pool label, numbered in emission order (the value it holds is the literal's)
    for (std::string_view pool : {"lit_", "xlit_"}) {
        if (id.starts_with(pool) && id.size() > pool.size() &&
            std::all_of(id.begin() + static_cast<std::ptrdiff_t>(pool.size()), id.end(), [](char ch) { return std::isdigit(static_cast<unsigned char>(ch)) != 0; }))
            return std::string(pool) + "#";
    }
    // a producer's node id spelled inside a local's name: k_0x<16 hex>ULL_..., in_0x...ULL, ob_0x...ULL
    if (const std::size_t p = id.find("0x"); p != std::string_view::npos && id.size() >= p + 21 && id.substr(p + 18, 3) == "ULL" &&
                                              std::all_of(id.begin() + static_cast<std::ptrdiff_t>(p) + 2, id.begin() + static_cast<std::ptrdiff_t>(p) + 18, is_hex))
        return std::string(id.substr(0, p)) + "0x#" + normalize_identifier(id.substr(p + 18));
    // ... and a callee function's name hash in its parameter block's struct name, funcdata_<16 hex>. wait_ and repeat_
    // are the thread-data counters codegen_flow names after their node (join_counter, repeat_counter), limit_ the data's own
    for (std::string_view prefix : {"execute_node_", "expression_", "node_", "while_", "forloop_", "funcdata_", "wait_", "repeat_", "limit_"}) {
        if (!id.starts_with(prefix)) continue;
        std::size_t end = prefix.size();
        while (end < id.size() && is_hex(id[end])) ++end;
        if (end == prefix.size() || (end < id.size() && id[end] != '_')) continue;
        return std::string(prefix) + "#" + std::string(id.substr(end));
    }
    return std::string(id);
}

std::size_t number_end(std::string_view s, std::size_t at) {
    std::size_t i = at;
    if (s.substr(i, 2) == "0x" || s.substr(i, 2) == "0X") {
        i += 2;
        while (i < s.size() && is_hex(s[i])) ++i;
    } else {
        while (i < s.size() && (std::isdigit(static_cast<unsigned char>(s[i])) || s[i] == '.' || s[i] == 'e' ||
                                ((s[i] == '-' || s[i] == '+') && (s[i - 1] == 'e')))) ++i;
    }
    while (i < s.size() && (s[i] == 'u' || s[i] == 'U' || s[i] == 'l' || s[i] == 'L' || s[i] == 'f')) ++i;
    return i;
}

}  // namespace

std::string_view codegen_fingerprint() { return kCodegenFingerprint; }
std::string_view oracle_fingerprint() { return kOracleFingerprint; }

std::string_view proof_name(Proof p) noexcept {
    switch (p) {
    case Proof::Proven: return "proven";
    case Proof::Unchecked: return "unchecked";
    case Proof::EngineRead: return "engine-read";
    case Proof::Unavailable: return "unavailable";
    }
    return "unchecked";
}

Result<FeatureKey> parse_feature_key(std::string_view key) {
    for (char ch : key) {
        if (static_cast<unsigned char>(ch) <= ' ' || static_cast<unsigned char>(ch) > '~')
            return std::vector<Diagnostic>{ledger_error("A proof key holds a space, a tab or a non-ASCII byte: " + std::string(key))};
    }
    const std::size_t colon = key.find(':');
    FeatureKey k;
    k.family = std::string(key.substr(0, colon));
    const int want = field_count(k.family);
    if (colon == std::string_view::npos || want < 0)
        return std::vector<Diagnostic>{ledger_error("Not a proof key family: " + std::string(key))};
    k.fields = split(key.substr(colon + 1), ':');
    const bool ok = k.family == "op" ? (k.fields.size() == 1 || k.fields.size() == 2) : static_cast<int>(k.fields.size()) == want;
    if (!ok || std::any_of(k.fields.begin(), k.fields.end(), [](const std::string& f) { return f.empty(); }))
        return std::vector<Diagnostic>{ledger_error("A " + k.family + ": key takes " + std::to_string(want) + " fields: " + std::string(key))};
    return k;
}

std::string print_feature_key(const FeatureKey& k) {
    std::string s = k.family;
    for (const std::string& f : k.fields) s += ":" + f;
    return s;
}

std::string normalize_fragment(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    std::size_t i = 0;
    while (i < s.size()) {
        const char ch = s[i];
        if (ch == '"') {
            // a text literal's value (the pool's text); escapes stay inside
            std::size_t j = i + 1;
            while (j < s.size() && s[j] != '"') j += s[j] == '\\' ? 2 : 1;
            out += "\"#\"";
            i = std::min(j + 1, s.size());
        } else if (const std::size_t via = s.substr(i, 3) == "d->" ? 3 : s.substr(i, 13) == "graph->data->" ? 13 : 0;
                   via != 0 && (i == 0 || !is_ident(s[i - 1]))) {
            // a module member's name: a variable's or a node's data, named after the user's variable or the node id,
            // whether read through the module's `d` or through a thread's `t.graph->data`
            std::size_t j = i + via;
            while (j < s.size() && is_ident(s[j])) ++j;
            out += std::string(s.substr(i, via)) + "#";
            i = j;
        } else if (is_ident(ch) && !std::isdigit(static_cast<unsigned char>(ch))) {
            std::size_t j = i;
            while (j < s.size() && is_ident(s[j])) ++j;
            out += normalize_identifier(s.substr(i, j - i));
            i = j;
        } else if (std::isdigit(static_cast<unsigned char>(ch))) {
            const std::size_t j = number_end(s, i);
            const std::string_view num = s.substr(i, j - i);
            std::size_t k = out.size();
            while (k > 0 && out[k - 1] == ' ') --k;
            const bool negated = k > 0 && out[k - 1] == '-';
            std::size_t before = negated ? k - 1 : k;
            while (before > 0 && out[before - 1] == ' ') --before;
            const char prev = before > 0 ? out[before - 1] : '\0';
            std::size_t hex_digits = 0;
            if (num.starts_with("0x") || num.starts_with("0X")) {
                while (2 + hex_digits < num.size() && is_hex(num[2 + hex_digits])) ++hex_digits;
            }
            // listed positions: a value right of `=` (a member fill or a constant), a 16-digit hash or id, the
            // operand of a value cast (static_cast<i64>(<id>), bit_cast<float>(<bits>))
            const bool fill = prev == '=' && (before < 2 || (out[before - 2] != '=' && out[before - 2] != '!' &&
                                                             out[before - 2] != '<' && out[before - 2] != '>'));
            const bool cast_operand = prev == '(' && before >= 2 && out[before - 2] == '>';
            const bool pool_length = prev == ',' && std::string_view(out).substr(0, before).ends_with("lit_#,");
            // a text literal's byte length after it, and the terminator index a copied text writes
            const bool text_length = (prev == ',' && std::string_view(out).substr(0, before).ends_with("\"#\",")) ||
                                     (prev == '[' && std::string_view(out).substr(0, before).ends_with(".data["));
            // an operator tree's float constant, xf_bits(<bits>), and a function parameter's offset in the call's block
            const bool float_bits = prev == '(' && std::string_view(out).substr(0, before).ends_with("xf_bits(");
            const bool param_offset = prev == '+' && std::string_view(out).substr(0, before).ends_with("functioncalldata) +");
            if (fill || hex_digits == 16 || cast_operand || pool_length || text_length || float_bits || param_offset) {
                if (negated) out.resize(k - 1);
                out += "#";
            } else {
                out += num;
            }
            i = j;
        } else {
            out += ch;
            ++i;
        }
    }
    return out;
}

std::map<u32, std::string> node_fragments(std::string_view cpp) {
    std::map<u32, std::string> out;
    const auto id_after = [](std::string_view s, std::size_t at) -> std::optional<u32> {
        std::size_t end = at;
        while (end < s.size() && is_hex(s[end])) ++end;
        if (end == at || end - at > 8) return std::nullopt;
        return static_cast<u32>(std::stoul(std::string(s.substr(at, end - at)), nullptr, 16));
    };
    std::size_t at = 0;
    while (at < cpp.size()) {
        std::size_t eol = cpp.find('\n', at);
        if (eol == std::string_view::npos) eol = cpp.size();
        const std::string_view line = cpp.substr(at, eol - at);
        std::optional<u32> owner;
        bool function = false;
        if (line.starts_with("static void save_graph(") || line.starts_with("static void load_graph(")) {
            owner = 0;
            function = true;
        } else if ((line.starts_with("static ") || line.starts_with("extern \"C\" ")) && line.ends_with("{")) {
            for (std::string_view prefix : {"execute_node_", "expression_"}) {
                const std::size_t p = line.find(prefix);
                if (p != std::string_view::npos && (p == 0 || !is_ident(line[p - 1]))) {
                    owner = id_after(line, p + prefix.size());
                    function = true;
                    break;
                }
            }
        }
        if (!owner) {
            // a next_node group: `} else if (from == static_cast<i64>(0x...)) {` then its pin rows
            constexpr std::string_view group = "from == static_cast<i64>(0x";
            const std::size_t p = line.find(group);
            if (p != std::string_view::npos) {
                const std::string_view hex = line.substr(p + group.size());
                std::size_t end = 0;
                while (end < hex.size() && is_hex(hex[end])) ++end;
                // ids above 32 bits are codegen's own synthesized nodes (an implicit End), not graph nodes
                const u64 id = end > 0 ? std::stoull(std::string(hex.substr(0, end)), nullptr, 16) : ~u64{0};
                if (id <= 0xffffffffull) owner = static_cast<u32>(id);
            }
        }
        if (!owner) {
            at = eol + 1;
            continue;
        }
        std::string& frag = out[*owner];
        std::size_t next = eol + 1;
        if (function) {
            // the definition runs to the first line that is a lone `}`
            const std::size_t close = cpp.find("\n}\n", eol);
            const std::size_t stop = close == std::string_view::npos ? cpp.size() : close + 3;
            frag += cpp.substr(at, stop - at);
            next = stop;
        } else {
            const std::size_t close = cpp.find("return -1;", eol);
            const std::size_t stop = close == std::string_view::npos ? cpp.size() : cpp.find('\n', close) + 1;
            // the rows' indent is the comparison tree's depth, a function of the module's node count
            frag += "next_node:\n";
            for (const std::string& row : split(cpp.substr(eol + 1, stop - eol - 1), '\n')) {
                const std::size_t first = row.find_first_not_of(' ');
                if (first != std::string::npos) frag += row.substr(first) + "\n";
            }
            next = stop;
        }
        at = next;
    }
    return out;
}

std::string normalize_module_fragment(std::string_view fragment) {
    std::vector<std::string> lines;
    for (const std::string& raw : split(normalize_fragment(fragment), '\n')) {
        std::string line;
        for (std::size_t i = 0; i < raw.size();) {
            if (std::isdigit(static_cast<unsigned char>(raw[i])) && (i == 0 || !is_ident(raw[i - 1]))) {
                line += '#';
                i = number_end(raw, i);
            } else {
                line += raw[i++];
            }
        }
        lines.push_back(std::move(line));
    }
    // A run of one-line `if (<entry test>) <store>;` rows at one depth holds one row per saved entry, each testing its
    // own key or sentinel, so the run's order is the entries' order: a value, sorted like the counts above.
    const auto entry_row = [](const std::string& l) {
        const std::size_t first = l.find_first_not_of(' ');
        return first != std::string::npos && l.compare(first, 4, "if (") == 0 && !l.ends_with("{");
    };
    for (std::size_t at = 0; at < lines.size();) {
        std::size_t end = at;
        const std::size_t depth = lines[at].find_first_not_of(' ');
        while (end < lines.size() && entry_row(lines[end]) && lines[end].find_first_not_of(' ') == depth) ++end;
        if (end - at > 1) std::sort(lines.begin() + static_cast<std::ptrdiff_t>(at), lines.begin() + static_cast<std::ptrdiff_t>(end));
        at = end > at ? end : at + 1;
    }
    std::set<std::string> seen;
    std::string out;
    for (const std::string& line : lines) {
        if (seen.insert(line).second) out += line + "\n";
    }
    return out;
}

u64 fragment_hash(std::string_view normalized) {
    u64 h = 0xcbf29ce484222325ull;
    for (char ch : normalized) h = (h ^ static_cast<unsigned char>(ch)) * 0x100000001b3ull;
    return h;
}

void record_features(const AuthoredGraph& g, const NodeCatalog& c, GeneratedModule& out, ProofMutant mutant) {
    std::map<u32, std::vector<std::string>> own;
    IncomingLinks incoming;
    for (const ExecLink& l : g.links) incoming[l.to].push_back(&l);
    IncomingData feeds;
    for (const DataLink& l : g.data) feeds[l.to].push_back(&l);
    const EntryFolds folds = entry_folds(out);
    const std::unordered_map<u32, std::string_view> positions = flow_positions(g, incoming);
    for (const GraphNode& n : g.nodes) own[n.id] = own_keys(g, c, positions, folds, n, mutant);
    for (const GeneratedModule::RootBody& r : out.root_bodies) {
        const GraphNode* n = g.node(r.node);
        const NodeTypeInfo* info = n ? c.find(n->type) : nullptr;
        if (info == nullptr || mutant == ProofMutant::DropTree) continue;
        char hash[17];
        std::snprintf(hash, sizeof hash, "%016llx", static_cast<unsigned long long>(fragment_hash(canonical_root_body(g, c, r.body, mutant != ProofMutant::DropLane))));
        const std::string cls = info->bind_class.empty() ? info->name : info->bind_class;
        own[r.node].push_back("tree:" + cls + "." + key_port(r.port) + ":" + hash);
    }
    for (const GeneratedModule::NodeShape& s : out.shapes) {
        const GraphNode* n = s.node <= 0xffffffffull ? g.node(static_cast<u32>(s.node)) : nullptr;
        const NodeTypeInfo* info = n ? c.find(n->type) : nullptr;
        if (info == nullptr || mutant == ProofMutant::DropShape) continue;
        if ((mutant == ProofMutant::DropOrder && s.choice.starts_with("order=")) ||
            (mutant == ProofMutant::DropParamName && s.choice.starts_with("param="))) continue;
        own[n->id].push_back("shape:" + (info->bind_class.empty() ? info->name : info->bind_class) + ":" + s.choice);
    }
    // a node's write_log calls are emitted text and arguments, so the whole call list is one key
    std::map<u32, std::string> traced;
    for (const TraceCall& call : g.node_traces) {
        if (call.node > 0xffffffffull) continue;
        std::string& text = traced[static_cast<u32>(call.node)];
        text += (!call.accessor.empty() ? "head:" + call.accessor + "|" : std::string(call.after_inputs ? "post|" : "pre|")) +
                std::to_string(call.level) + "|" + call.format;
        for (const TraceArg& a : call.args) {
            text += "|" + std::to_string(static_cast<int>(a.kind)) + ":" + a.text + ":" + std::to_string(a.value);
            if (a.width != 8) text += "/" + std::to_string(a.width);
        }
        text += "\n";
    }
    for (const auto& [node, text] : traced) {
        const GraphNode* n = g.node(node);
        const NodeTypeInfo* info = n ? c.find(n->type) : nullptr;
        if (info == nullptr) continue;
        char hash[17];
        std::snprintf(hash, sizeof hash, "%016llx", static_cast<unsigned long long>(fragment_hash(text)));
        own[node].push_back("trace:" + (info->bind_class.empty() ? info->name : info->bind_class) + ":" + hash);
    }
    std::map<std::string, u32, std::less<>> interned;
    const auto use = [&](u32 node, const std::string& key) {
        if (mutant == ProofMutant::DropSave && key.starts_with("save:")) return;
        const auto [it, added] = interned.try_emplace(key, static_cast<u32>(out.feature_keys.size()));
        if (added) out.feature_keys.push_back(key);
        out.features.push_back({node, it->second});
    };
    for (const GraphNode& n : g.nodes) {
        std::vector<std::string> keys = own[n.id];
        if (mutant != ProofMutant::NoClosure) add_closure(feeds, own, n.id, 0, keys, mutant != ProofMutant::DropGet);
        for (const std::string& k : keys) use(n.id, k);
    }
    const auto has = [&](std::string_view type) {
        return std::any_of(g.nodes.begin(), g.nodes.end(), [&](const GraphNode& n) { return n.type == type; });
    };
    // a variable read placed on a port has no node of its own; its machinery is the script's, like a Get Variable's
    for (const VariableRead& r : g.reads) use(0, var_read_key(g, r.variable));
    use(0, "save:threads");
    if (has(kWhileType) || has(kForLoopType) || has(kRepeatType)) use(0, "global:threaddata");
    if (has(kForLoopType)) use(0, "save:forloop_threads");
    if (has(kCallFunctionType)) use(0, "save:parked_call");
    if (has(kCallExternalType)) use(0, "save:parked_external");
    for (const std::string& k : out.save_keys) use(0, k);
    std::set<std::string_view> planted;
    for (const auto& [node, fragment] : node_fragments(out.cpp)) {
        std::string normalized = node == 0 ? normalize_module_fragment(fragment) : normalize_fragment(fragment);
        if (mutant == ProofMutant::PlantUnkeyedBranch && node != 0) {
            const GraphNode* n = g.node(node);
            const NodeTypeInfo* info = n ? c.find(n->type) : nullptr;
            if (info != nullptr && planted.insert(info->name).second) normalized += "planted_branch();\n";
        }
        out.fragment_hashes.emplace_back(node, fragment_hash(normalized));
    }
}

std::vector<SufficiencySample> sufficiency_samples(std::string_view label, const GeneratedModule& m) {
    std::map<u32, std::vector<std::string>> keys;
    for (const FeatureUse& f : m.features) {
        if (f.node != 0) keys[f.node].push_back(m.feature_keys[f.key]);
    }
    const std::map<u32, std::string> fragments = node_fragments(m.cpp);
    std::vector<SufficiencySample> out;
    for (auto& [node, k] : keys) {
        std::sort(k.begin(), k.end());
        const auto f = fragments.find(node);
        out.push_back({std::string(label), node, std::move(k), f == fragments.end() ? std::string() : normalize_fragment(f->second)});
    }
    return out;
}

std::vector<SufficiencyConflict> sufficiency_conflicts(std::span<const SufficiencySample> samples) {
    std::map<std::string, const SufficiencySample*> first;
    std::set<std::string> reported;
    std::vector<SufficiencyConflict> out;
    for (const SufficiencySample& s : samples) {
        std::string set;
        for (const std::string& k : s.keys) set += k + " ";
        const auto [it, added] = first.try_emplace(set, &s);
        if (!added && it->second->fragment != s.fragment && reported.insert(set).second) out.push_back({set, it->second, &s});
    }
    return out;
}

Result<ProofLedger> ProofLedger::parse(std::string_view text, const LedgerStamp& expected, ProofMutant mutant) {
    ProofLedger l;
    std::map<std::string, std::string> header;
    bool saw_header = false;
    for (std::string line : split(text, '\n')) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        if (line.starts_with("## ")) {
            const std::vector<std::string> words = split(std::string_view(line).substr(3), ' ');
            for (std::size_t k = 0; k + 1 < words.size(); k += 2) header[words[k]] = words[k + 1];
            saw_header = true;
            continue;
        }
        if (line.starts_with("#") || line == "key\tsources\tfirst_source") continue;
        const std::vector<std::string> cells = split(line, '\t');
        if (cells.size() != 3) return std::vector<Diagnostic>{ledger_error("A ledger row needs key, sources, first_source: " + line)};
        if (const Result<FeatureKey> k = parse_feature_key(cells[0]); !k.has_value())
            return std::vector<Diagnostic>(k.diagnostics().begin(), k.diagnostics().end());
        std::vector<std::string>& src = l.sources_[cells[0]];
        for (std::string& s : split(cells[1], ',')) {
            if (!s.empty() && std::find(src.begin(), src.end(), s) == src.end()) src.push_back(std::move(s));
        }
    }
    if (!saw_header) return std::vector<Diagnostic>{ledger_error("The ledger has no `## codegen_fingerprint ...` header.")};
    std::vector<std::string> moved;
    if (header["codegen_fingerprint"] != expected.codegen_fingerprint && mutant != ProofMutant::LedgerIgnoresFingerprint)
        moved.push_back("the code generator");
    if (header["oracle_fingerprint"] != expected.oracle_fingerprint && mutant != ProofMutant::LedgerIgnoresOracle)
        moved.push_back("the lift oracle");
    if (header["catalog_digest"] != expected.catalog_digest && mutant != ProofMutant::LedgerIgnoresCatalogDigest)
        moved.push_back("the node catalogue");
    if (header["corpus_digest"] != expected.corpus_digest && mutant != ProofMutant::LedgerIgnoresCorpus)
        moved.push_back("the game's scripts");
    l.stale_ = !moved.empty();
    for (std::size_t i = 0; i < moved.size(); ++i) {
        l.stale_reason_ += (i == 0 ? "" : i + 1 == moved.size() ? " and " : ", ") + moved[i];
    }
    if (l.stale_) l.stale_reason_ += " changed since the census";
    return l;
}

std::optional<LedgerStamp> ProofLedger::stamp_of(std::string_view text) {
    std::string_view first = text.substr(0, text.find('\n'));
    if (first.ends_with('\r')) first.remove_suffix(1);
    if (!first.starts_with("## ")) return std::nullopt;
    std::map<std::string, std::string> header;
    const std::vector<std::string> words = split(first.substr(3), ' ');
    for (std::size_t k = 0; k + 1 < words.size(); k += 2) header[words[k]] = words[k + 1];
    LedgerStamp s{header["codegen_fingerprint"], header["oracle_fingerprint"], header["catalog_digest"], header["corpus_digest"]};
    if (s.codegen_fingerprint.empty() || s.oracle_fingerprint.empty() || s.catalog_digest.empty() || s.corpus_digest.empty())
        return std::nullopt;
    return s;
}

std::optional<LedgerStamp> ProofLedger::stamp_of_file(const std::filesystem::path& tsv) {
    std::ifstream in(tsv, std::ios::binary);
    std::string first;
    std::getline(in, first);
    return stamp_of(first);
}

Result<ProofLedger> ProofLedger::load(const std::filesystem::path& tsv, const LedgerStamp& expected, ProofMutant mutant) {
    std::ifstream in(tsv, std::ios::binary);
    if (!in) return none();
    std::ostringstream text;
    text << in.rdbuf();
    return parse(text.str(), expected, mutant);
}

ProofLedger ProofLedger::none() { return ProofLedger{}; }

u64 ProofLedger::next_generation() noexcept {
    static std::atomic<u64> next{1};
    return next.fetch_add(1, std::memory_order_relaxed);
}

bool ProofLedger::proven(std::string_view key) const noexcept {
    return !stale_ && sources_.find(key) != sources_.end();
}

std::span<const std::string> ProofLedger::sources(std::string_view key) const {
    const auto it = sources_.find(key);
    if (it == sources_.end()) return {};
    return it->second;
}

std::vector<std::string_view> ProofLedger::keys_with_prefix(std::string_view prefix) const {
    std::vector<std::string_view> out;
    if (stale_) return out;
    for (auto it = sources_.lower_bound(prefix); it != sources_.end() && it->first.starts_with(prefix); ++it) out.push_back(it->first);
    return out;
}

std::vector<std::string_view> ProofLedger::keys_of_form(std::string_view part) const {
    std::vector<std::string_view> out;
    if (stale_) return out;
    for (const std::string& alternative : split(part, '|')) {
        if (alternative.ends_with(':')) {
            const std::vector<std::string_view> keys = keys_with_prefix(alternative);
            out.insert(out.end(), keys.begin(), keys.end());
        } else if (const auto it = sources_.find(alternative); it != sources_.end()) {
            out.push_back(it->first);
        }
    }
    return out;
}

std::string ProofLedger::text(const LedgerStamp& stamp, const std::map<std::string, std::vector<std::string>, std::less<>>& sources) {
    std::string out = "## codegen_fingerprint " + stamp.codegen_fingerprint + " oracle_fingerprint " + stamp.oracle_fingerprint +
                      " catalog_digest " + stamp.catalog_digest + " corpus_digest " + stamp.corpus_digest + "\nkey\tsources\tfirst_source\n";
    for (const auto& [key, src] : sources) {
        std::string list;
        for (const std::string& s : src) list += (list.empty() ? "" : ",") + s;
        out += key + "\t" + list + "\t" + (src.empty() ? std::string("-") : src.front()) + "\n";
    }
    return out;
}

ProofReport proof_report(const GeneratedModule& m, const ProofLedger& ledger, ProofMutant mutant) {
    ProofReport r;
    r.features = m.features.size();
    std::set<u32> typed_proven;   // ProvenOnType: nodes whose class key alone is taken as the proof
    if (mutant == ProofMutant::ProvenOnType) {
        for (const FeatureUse& f : m.features) {
            const std::string& k = m.feature_keys[f.key];
            if ((k.starts_with("node:") || k.starts_with("get:")) && ledger.proven(k)) typed_proven.insert(f.node);
        }
    }
    std::set<std::pair<u32, u32>> seen;
    for (const FeatureUse& f : m.features) {
        if (!seen.insert({f.node, f.key}).second || typed_proven.contains(f.node)) continue;
        const std::string& k = m.feature_keys[f.key];
        if (k.starts_with("raw:")) r.gaps.push_back({f.node, k, "raw"});
        else if (ledger.stale()) r.gaps.push_back({f.node, k, "stale"});
        else if (!ledger.proven(k)) r.gaps.push_back({f.node, k, "no_proof"});
    }
    r.tier = r.gaps.empty() ? Proof::Proven : Proof::Unchecked;
    return r;
}

namespace {
std::string type_class(const NodeTypeInfo& t) { return t.bind_class.empty() ? t.name : t.bind_class; }
}  // namespace

std::vector<std::string> complete_form_prefixes(const NodeTypeInfo& t) {
    const std::string cls = type_class(t);
    const bool intrinsic = is_intrinsic(t.role);
    std::string read_of_any_kind;   // a Get Variable: a read of a variable of some kind
    for (int kind = 0; kind <= static_cast<int>(VarKind::Rotation); ++kind) {
        read_of_any_kind += (kind == 0 ? "" : "|") + std::string("var:k") + std::to_string(kind) + ":read:d0";
    }
    std::vector<std::string> out{t.role == NodeRole::Bind ? "node:" + cls + ":" : t.role == NodeRole::Expression ? "get:" + cls :
                                 t.role == NodeRole::Operator ? "op:" + cls + ":" :
                                 t.role == NodeRole::GetVariable ? read_of_any_kind :
                                 "flow:" + cls + ":"};
    if (t.role != NodeRole::Operator) {
        for (const CatalogPort& p : t.ports) {
            if (!p.output && server_input(t.name, p.name) == nullptr) out.push_back((intrinsic ? "fin:" : "in:") + cls + "." + key_port(p.name) + ":");
        }
    }
    if (!t.exits.empty()) out.push_back("exit:" + cls + ":" + std::to_string(t.exits.front().ordinal) + ":");
    return out;
}

Proof node_type_proof(const NodeTypeInfo& t, const ProofLedger& ledger) {
    if (!t.unsupported.empty()) return Proof::Unavailable;
    for (const std::string& prefix : complete_form_prefixes(t)) {
        if (ledger.keys_of_form(prefix).empty()) return Proof::Unchecked;
    }
    return Proof::Proven;
}

std::vector<std::string> proven_forms(const NodeTypeInfo& t, const ProofLedger& ledger) {
    std::vector<std::string> out;
    const std::string cls = type_class(t);
    const std::string family = is_intrinsic(t.role) ? "fin:" : "in:";
    for (const CatalogPort& p : t.ports) {
        if (p.output) continue;
        std::set<std::string> srcs;
        for (std::string_view k : ledger.keys_with_prefix(family + cls + "." + key_port(p.name) + ":")) {
            const Result<FeatureKey> parsed = parse_feature_key(k);
            if (parsed.has_value()) srcs.insert(parsed.value().fields[parsed.value().fields.size() - 2]);
        }
        if (srcs.empty()) continue;
        std::string line = p.name + ":";
        for (const std::string& s : srcs) line += (line.back() == ':' ? " " : ",") + s;
        out.push_back(line);
    }
    return out;
}

std::string census_feature_rows(u64 asset, const GeneratedModule& m) {
    char id[17];
    std::snprintf(id, sizeof id, "%016llx", static_cast<unsigned long long>(asset));
    std::set<std::pair<u32, u32>> seen;
    std::string out;
    for (const FeatureUse& f : m.features) {
        if (!seen.insert({f.node, f.key}).second) continue;
        out += std::string(id) + "\t" + std::to_string(f.node) + "\t" + m.feature_keys[f.key] + "\n";
    }
    return out;
}

Result<std::map<std::string, std::vector<std::string>, std::less<>>> census_ledger_sources(std::string_view rows) {
    std::map<std::string, std::set<std::string>, std::less<>> by_key;
    for (std::string line : split(rows, '\n')) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        const std::vector<std::string> cells = split(line, '\t');
        const bool well_formed = cells.size() == 3 && cells[0].size() == 16 &&
                                 cells[0].find_first_not_of("0123456789abcdef") == std::string::npos && !cells[1].empty() &&
                                 cells[1].find_first_not_of("0123456789") == std::string::npos;
        if (!well_formed) return std::vector<Diagnostic>{ledger_error("A census feature row needs asset, node, key: " + line)};
        if (const Result<FeatureKey> k = parse_feature_key(cells[2]); !k.has_value())
            return std::vector<Diagnostic>(k.diagnostics().begin(), k.diagnostics().end());
        by_key[cells[2]].insert("census:" + cells[0]);
    }
    std::map<std::string, std::vector<std::string>, std::less<>> sources;
    for (auto& [key, src] : by_key) sources.emplace(key, std::vector<std::string>(src.begin(), src.end()));
    return sources;
}

std::string census_fragment_rows(u64 asset, const GeneratedModule& m) {
    std::string out;
    char row[64];
    for (const auto& [node, hash] : m.fragment_hashes) {
        std::snprintf(row, sizeof row, "%016llx\t%u\t%016llx\n", static_cast<unsigned long long>(asset), node,
                      static_cast<unsigned long long>(hash));
        out += row;
    }
    return out;
}

Result<CensusSufficiency> census_sufficiency(std::string_view feature_rows, std::string_view fragment_rows) {
    const auto rows_of = [](std::string_view text, std::string_view what, auto&& each) -> std::optional<Diagnostic> {
        for (std::string line : split(text, '\n')) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty()) continue;
            std::vector<std::string> cells = split(line, '\t');
            if (cells.size() != 3) return ledger_error("A census " + std::string(what) + " row needs asset, node and a value: " + line);
            each(cells[0] + ":" + cells[1], cells[1] == "0", std::move(cells[2]));
        }
        return std::nullopt;
    };
    std::map<std::string, std::vector<std::string>> keys;   // `<asset>:<node>` -> its keys
    if (auto bad = rows_of(feature_rows, "feature", [&](std::string id, bool module, std::string key) {
            // the module's group is its save and thread-data machinery; its variable reads are the ports' code
            if (!module || key.starts_with("save:") || key.starts_with("global:")) keys[id].push_back(std::move(key));
        }))
        return std::vector<Diagnostic>{*bad};
    std::unordered_map<std::string, std::string> fragment;
    if (auto bad = rows_of(fragment_rows, "fragment", [&](std::string id, bool, std::string hash) { fragment[id] = std::move(hash); }))
        return std::vector<Diagnostic>{*bad};

    CensusSufficiency r;
    std::map<std::string, std::pair<std::string, std::string>> first;   // key set -> (sample, fragment hash)
    std::set<std::string> shared, conflicting;
    for (auto& [id, k] : keys) {
        std::sort(k.begin(), k.end());
        std::string set;
        for (const std::string& key : k) set += key + " ";
        const auto f = fragment.find(id);
        const std::string hash = f == fragment.end() ? "-" : f->second;
        ++r.samples;
        const auto [it, added] = first.try_emplace(set, id, hash);
        if (added) continue;
        if (shared.insert(set).second) ++r.shared_sets;
        if (it->second.second != hash && conflicting.insert(set).second) {
            r.conflicts.push_back({set, it->second.first, id});
            r.dropped.insert(k.begin(), k.end());
        }
    }
    return r;
}

std::string proof_catalog_digest(const std::filesystem::path& catalog_dir, const std::filesystem::path& exit_pins) {
    namespace fs = std::filesystem;
    std::vector<std::pair<std::string, fs::path>> files;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(catalog_dir, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->is_regular_file()) files.emplace_back(echo::generic_path_utf8(fs::relative(it->path(), catalog_dir)), it->path());
    }
    std::sort(files.begin(), files.end());
    files.emplace_back("exit_pins/" + echo::generic_path_utf8(exit_pins.filename()), exit_pins);
    std::string manifest;
    for (const auto& [name, file] : files) {
        std::ifstream in(file, std::ios::binary);
        const std::string bytes{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
        manifest += name + " " + container_sha256(std::span(reinterpret_cast<const u8*>(bytes.data()), bytes.size())) + "\n";
    }
    return container_sha256(std::span(reinterpret_cast<const u8*>(manifest.data()), manifest.size()));
}

namespace {

struct CachedDigest {
    std::uintmax_t size{};
    i64            write_time{};
    std::string    sha256;
};

std::string utf8_key(const std::filesystem::path& p) {
    const std::u8string s = p.generic_u8string();
    return {reinterpret_cast<const char*>(s.data()), s.size()};
}

// Rows: <size>\t<write time>\t<sha256>\t<utf-8 path>. A row that does not parse is dropped and its file rehashed.
std::map<std::string, CachedDigest> read_digest_cache(const std::filesystem::path& file) {
    std::map<std::string, CachedDigest> cache;
    std::ifstream in(file, std::ios::binary);
    for (std::string line; std::getline(in, line);) {
        const std::size_t t1 = line.find('\t');
        const std::size_t t2 = t1 == std::string::npos ? t1 : line.find('\t', t1 + 1);
        const std::size_t t3 = t2 == std::string::npos ? t2 : line.find('\t', t2 + 1);
        if (t3 == std::string::npos || t3 - t2 - 1 != 64 || t3 + 1 == line.size()) continue;
        cache[line.substr(t3 + 1)] = {std::strtoull(line.c_str(), nullptr, 10), std::strtoll(line.c_str() + t1 + 1, nullptr, 10),
                                      line.substr(t2 + 1, 64)};
    }
    return cache;
}

// Best effort: the cache only saves time. A per-thread temporary keeps the editor's two callers (the ledger load and
// the census job) from writing into one file.
void write_digest_cache(const std::filesystem::path& file, const std::map<std::string, CachedDigest>& cache) {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    fs::path temp = file;
    temp += "." + std::to_string(std::hash<std::thread::id>{}(std::this_thread::get_id())) + ".tmp";
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        for (const auto& [path, d] : cache) out << d.size << '\t' << d.write_time << '\t' << d.sha256 << '\t' << path << '\n';
        if (!out) {
            out.close();
            fs::remove(temp, ec);
            return;
        }
    }
    fs::rename(temp, file, ec);
    if (ec) fs::remove(temp, ec);
}

}  // namespace

std::string proof_corpus_digest(const std::filesystem::path& scripts_dir, const std::filesystem::path& cache_file,
                                CorpusDigestCount* count, ProofMutant mutant) {
    namespace fs = std::filesystem;
    struct Entry { std::string name; fs::path path; std::uintmax_t size; i64 write_time; };
    std::vector<Entry> files;
    std::error_code ec;
    for (fs::directory_iterator it(scripts_dir, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code fec;
        if (!it->is_regular_file(fec)) continue;
        const std::uintmax_t size = it->file_size(fec);
        const i64 write_time = it->last_write_time(fec).time_since_epoch().count();
        files.push_back({echo::generic_path_utf8(it->path().filename()), it->path(), fec ? 0 : size, fec ? 0 : write_time});
    }
    std::sort(files.begin(), files.end(), [](const Entry& a, const Entry& b) { return a.name < b.name; });
    CorpusDigestCount counted{files.size()};
    std::string manifest;
    if (mutant == ProofMutant::CorpusSizeOnly) {
        for (const Entry& f : files) manifest += f.name + " " + std::to_string(f.size) + "\n";
    } else {
        std::map<std::string, CachedDigest> cache = cache_file.empty() ? std::map<std::string, CachedDigest>{} : read_digest_cache(cache_file);
        bool cache_changed = false;
        const std::string dir_prefix = utf8_key(fs::absolute(scripts_dir, ec)) + "/";
        std::set<std::string> seen;
        for (const Entry& f : files) {
            const std::string key = dir_prefix + f.name;
            seen.insert(key);
            const auto hit = cache.find(key);
            if (hit != cache.end() && hit->second.size == f.size && hit->second.write_time == f.write_time) {
                manifest += f.name + " " + hit->second.sha256 + "\n";
                continue;
            }
            std::ifstream in(f.path, std::ios::binary);
            const std::string bytes{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
            ++counted.hashed;
            counted.bytes_hashed += bytes.size();
            // A file read short or not at all never matches a ledger built from its bytes, and is not cached.
            if (in.bad() || bytes.size() != f.size) {
                manifest += f.name + " unreadable\n";
                continue;
            }
            const std::string sha = container_sha256(std::span(reinterpret_cast<const u8*>(bytes.data()), bytes.size()));
            manifest += f.name + " " + sha + "\n";
            cache[key] = {f.size, f.write_time, sha};
            cache_changed = true;
        }
        for (auto it = cache.lower_bound(dir_prefix); it != cache.end() && it->first.starts_with(dir_prefix);) {
            const bool gone = !seen.contains(it->first) && it->first.find('/', dir_prefix.size()) == std::string::npos;
            if (gone) cache_changed = true;
            it = gone ? cache.erase(it) : std::next(it);
        }
        if (cache_changed && !cache_file.empty()) write_digest_cache(cache_file, cache);
    }
    if (count) *count = counted;
    return container_sha256(std::span(reinterpret_cast<const u8*>(manifest.data()), manifest.size()));
}

std::filesystem::path proof_corpus_digest_cache_file(const std::filesystem::path& data_root) {
    return data_root / "proof" / "corpus_digests.tsv";
}

std::filesystem::path proven_features_file(const std::filesystem::path& data_root) {
    return data_root / "proof" / "proven_features.tsv";
}

}  // namespace echo::script
