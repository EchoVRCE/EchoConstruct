#include <echo/scripting/lift_facts.hpp>
#include <echo/scripting/lift_switches.hpp>
#include <echo/scripting/script_module.hpp>

#include <algorithm>
#include <map>
#include <unordered_map>
#include <unordered_set>

namespace echo::script {
namespace {

Diagnostic block(std::string code, std::string subject, std::string message) {
    Diagnostic d;
    d.severity = Severity::Blocking;
    d.code = std::move(code);
    d.subject = std::move(subject);
    d.message = std::move(message);
    return d;
}

std::optional<u64> parse_hex64(std::string_view s) noexcept {
    if (s.empty() || s.size() > 16) return std::nullopt;
    u64 v = 0;
    for (const char c : s) {
        u64 d;
        if (c >= '0' && c <= '9') d = static_cast<u64>(c - '0');
        else if (c >= 'a' && c <= 'f') d = static_cast<u64>(c - 'a') + 10;
        else return std::nullopt;
        v = (v << 4) | d;
    }
    return v;
}

constexpr std::string_view kStringReturnBuffer = "STRINGOUTPUT";

struct AccessorPort {
    u64         node{};
    std::string member;   // the port with '.' spelled '_', as the accessor's name spells it
};

// `expression_<node hex>_<member>`
std::optional<AccessorPort> accessor_port(std::string_view proc) {
    constexpr std::string_view kPrefix = "expression_";
    if (!proc.starts_with(kPrefix)) return std::nullopt;
    const std::string_view rest = proc.substr(kPrefix.size());
    const std::size_t cut = rest.find('_');
    if (cut == std::string_view::npos || cut + 1 == rest.size()) return std::nullopt;
    const std::optional<u64> node = parse_hex64(rest.substr(0, cut));
    if (!node) return std::nullopt;
    return AccessorPort{*node, std::string(rest.substr(cut + 1))};
}

std::string member_spelling(std::string_view port) {
    std::string s(port);
    std::replace(s.begin(), s.end(), '.', '_');
    return s;
}

}  // namespace

// `<kind>` is the segment between `variable_` and the FINAL underscore, because the hash that
// follows never contains one and `real3` would otherwise be read as `real` with a stray `3`.
std::optional<ReferentRef> parse_referent(std::string_view raw) {
    ReferentRef r;
    r.name.assign(raw);

    const auto prefixed = [&](std::string_view p) {
        return raw.size() > p.size() && raw.compare(0, p.size(), p) == 0;
    };

    if (prefixed("variable_")) {
        const std::size_t last = raw.rfind('_');
        if (last == std::string_view::npos || last <= 8) return std::nullopt;
        const std::string_view kind = raw.substr(9, last - 9);
        const std::optional<VarKind> vk = var_kind_from_name(kind);
        if (!vk) return std::nullopt;
        if (!parse_hex64(raw.substr(last + 1))) return std::nullopt;
        r.cls = ReferentClass::Variable;
        r.var_kind = *vk;
        return r;
    }

    // The four non-variable object spellings, ENUMERATED from all 567 shipped scripts: event 168,
    // shuffle_idx 114, shuffle_rng 66, shuffle_out 26, toggle 8, limit 7 -- 389 of 32,207 referent
    // mentions. A shuffle object exposes THREE named slots and the whole spelling is kept, because
    // `shuffle_<hex>` alone appears nowhere and a grammar that accepted it would be describing a
    // format that does not exist.
    struct Row { std::string_view prefix; ReferentClass cls; };
    static constexpr Row kRows[] = {
        {"event_", ReferentClass::Event},
        {"shuffle_idx_", ReferentClass::Shuffle},
        {"shuffle_rng_", ReferentClass::Shuffle},
        {"shuffle_out_", ReferentClass::Shuffle},
        {"toggle_", ReferentClass::Toggle},
        {"limit_", ReferentClass::Limit},
    };
    if (prefixed("variabledelegate_")) {
        const std::string_view rest = raw.substr(17);
        const std::size_t cut = rest.find('_');
        if (cut == std::string_view::npos || !parse_hex64(rest.substr(0, cut)) || !parse_hex64(rest.substr(cut + 1))) {
            return std::nullopt;
        }
        r.cls = ReferentClass::VariableDelegate;
        return r;
    }
    for (const Row& row : kRows) {
        if (!prefixed(row.prefix)) continue;
        if (!parse_hex64(raw.substr(row.prefix.size()))) return std::nullopt;
        r.cls = row.cls;
        return r;
    }
    return std::nullopt;
}

std::optional<ParsedLocalName> parse_local_name(std::string_view s) noexcept {
    static constexpr std::string_view kPrefix = "node_";
    static constexpr std::string_view kLambda = "_lambda";
    if (s.size() <= kPrefix.size() || s.compare(0, kPrefix.size(), kPrefix) != 0) {
        return std::nullopt;
    }
    std::string_view rest = s.substr(kPrefix.size());
    bool lambda = false;
    if (rest.size() > kLambda.size() &&
        rest.compare(rest.size() - kLambda.size(), kLambda.size(), kLambda) == 0) {
        rest = rest.substr(0, rest.size() - kLambda.size());
        lambda = true;
    }
    const std::optional<u64> raw = parse_hex64(rest);
    if (!raw) return std::nullopt;
    return ParsedLocalName{NodeId{*raw}, lambda};
}

namespace {

// A local's node: the producer's number when it gave one, else its `node_<hex>` name.
std::optional<ParsedLocalName> local_node(const LiftedLocal& l) {
    if (l.node) return ParsedLocalName{NodeId{*l.node}, false};
    return parse_local_name(l.name);
}

// A body or local in a message: its symbol name, or the node it is when the producer gave only the number.
std::string body_called(const LiftedBody& b) { return b.node ? "of node " + node_name(NodeId{*b.node}) : b.proc; }
std::string local_called(const LiftedLocal& l) { return l.node ? node_name(NodeId{*l.node}) : l.name; }

}  // namespace

Result<ScriptGraph> assemble_graph(const LiftFacts& f) {
    Result<ScriptGraph> out;
    ScriptGraph g;
    g.asset = f.asset;

    const auto refuse = [&](std::string code, std::string message) {
        out.add(block(std::move(code), f.asset, std::move(message)));
    };

    // A "pin otherwise" exit exists in the lift's vocabulary and in ZERO of the 567 shipped scripts.
    // Carrying an untested representation for it would be worse than refusing: the refusal is loud,
    // it names what is missing, and it cannot mis-route a graph in the meantime (s8).
    for (const LiftedDefaultExit& d : f.default_exits) {
        refuse("SCR.LIFT.DEFAULT_EXIT_UNSUPPORTED",
               "node " + hex64(d.from) + " has a `pin otherwise` default exit to " + hex64(d.to) +
                   ". No stock script contains one (0 of 567), so this model has no exercised way "
                   "to place it. Refusing rather than guessing.");
    }

    // ── nodes, from the bodies' frame maps ───────────────────────────────────
    std::unordered_map<u64, std::string> type_class;
    std::unordered_set<u64> has_body;
    // A string accessor returns its text through a STRINGOUTPUT local: the compiler's 64-byte return
    // buffer, filled from the same source the consumer's port is lifted with. It is not a node the
    // author placed, so it is dropped once that source is confirmed (below) and codegen rebuilds the
    // return from the port's own edge.
    std::unordered_map<u64, AccessorPort> return_buffers;
    std::unordered_map<u64, std::vector<std::string>> buffer_feeds;
    type_class.reserve(f.bodies.size() * 2);

    for (const LiftedBody& b : f.bodies) {
        const std::optional<ParsedLocalName> proc = [&]() -> std::optional<ParsedLocalName> {
            if (b.node) return ParsedLocalName{NodeId{*b.node}, false};
            const std::optional<std::string_view> digits = node_body_digits(b.proc);
            if (!digits) return std::nullopt;
            const std::optional<u64> raw = parse_hex64(*digits);
            if (!raw) return std::nullopt;
            return ParsedLocalName{NodeId{*raw}, false};
        }();
        if (proc) has_body.insert(proc->node.raw);

        std::unordered_set<u64> in_body;
        for (const LiftedLocal& l : b.locals) {
            const std::optional<ParsedLocalName> p = local_node(l);
            if (!p) {
                refuse("SCR.LIFT.UNRECOGNISED_LOCAL",
                       "body " + body_called(b) + " declares a local `" + local_called(l) +
                           "` that is neither a node instance (`node_<hex>`) nor a node's lambda "
                           "capture (`node_<hex>_lambda`). An operand this assembly cannot classify "
                           "is refused, never skipped.");
                continue;
            }
            if (p->is_lambda_capture) continue;
            in_body.insert(p->node.raw);

            if (l.type_class == kStringReturnBuffer) {
                const std::optional<AccessorPort> owner = accessor_port(b.proc);
                if (!owner) {
                    refuse("SCR.LIFT.STRING_BUFFER_OUTSIDE_ACCESSOR",
                           "body " + body_called(b) + " declares the string return buffer " + node_name(p->node) +
                               ", and only an `expression_<node>_<port>` accessor returns one.");
                    continue;
                }
                const auto ins = return_buffers.emplace(p->node.raw, *owner);
                if (!ins.second) {
                    refuse("SCR.LIFT.STRING_BUFFER_OUTSIDE_ACCESSOR",
                           "the string return buffer " + node_name(p->node) + " is declared by two accessors.");
                }
                continue;
            }

            const auto ins = type_class.emplace(p->node.raw, l.type_class);
            if (!ins.second && ins.first->second != l.type_class) {
                refuse("SCR.LIFT.TYPE_CLASS_CONFLICT",
                       "node " + node_name(p->node) + " is typed `" + ins.first->second +
                           "` in one body and `" + l.type_class + "` in " + body_called(b) +
                           ". A node instance has one type.");
            }
        }
        // A lambda capture is an 8-byte closure over a node the same body already names. Checked on
        // all 22 corpus-wide occurrences; a capture without its subject would mean the capture is
        // the only evidence of a node, which is not a thing this assembly may infer.
        for (const LiftedLocal& l : b.locals) {
            const std::optional<ParsedLocalName> p = local_node(l);
            if (!p || !p->is_lambda_capture) continue;
            if (in_body.find(p->node.raw) == in_body.end()) {
                refuse("SCR.LIFT.CAPTURE_WITHOUT_SUBJECT",
                       "body " + body_called(b) + " captures node " + node_name(p->node) +
                           " in a lambda but never names the node itself.");
            }
        }
    }

    // ── execution edges ──────────────────────────────────────────────────────
    // Group the raw table by (source, target) and pair the two key encodings inside each group. The
    // grouping is what makes the pairing TOTAL: per (source, target) the ordinal-keyed and
    // hash-keyed counts are equal on 59,269 of 59,269 groups corpus-wide, so no entry is left
    // unpaired and the table this re-emits is the table that was lifted.
    struct KeyPair {
        std::vector<u32> ordinals;
        std::vector<u64> hashes;
    };
    // Ordered by the CANONICAL node order -- signed on both halves -- so the authored edge list this
    // produces is deterministic in the same order the emitted table uses.
    const auto group_less = [](const std::pair<u64, u64>& a, const std::pair<u64, u64>& b) {
        if (a.first != b.first) return signed64_less(a.first, b.first);
        return signed64_less(a.second, b.second);
    };
    std::map<std::pair<u64, u64>, KeyPair, decltype(group_less)> groups(group_less);
    std::unordered_set<u64> endpoints;

    for (const LiftedExitEntry& e : f.exit_table) {
        endpoints.insert(e.from);
        endpoints.insert(e.to);
        KeyPair& kp = groups[{e.from, e.to}];
        if (e.pin_key < kExitPinOrdinalCeiling) kp.ordinals.push_back(static_cast<u32>(e.pin_key));
        else kp.hashes.push_back(e.pin_key);
    }

    for (auto& [key, kp] : groups) {
        if (kp.ordinals.size() != kp.hashes.size()) {
            refuse("SCR.LIFT.PIN_ENCODING_IMBALANCE",
                   "edges from " + hex64(key.first) + " to " + hex64(key.second) + " carry " +
                       std::to_string(kp.ordinals.size()) + " ordinal key(s) and " +
                       std::to_string(kp.hashes.size()) +
                       " name-hash key(s). next_node accepts either key for the same exit pin, so "
                       "the two counts are equal on every one of the 59,269 stock groups; an "
                       "imbalance means one encoding was lost and the edge would half-work "
                       "(06 s6.2.3).");
            continue;
        }
        std::sort(kp.ordinals.begin(), kp.ordinals.end());
        std::sort(kp.hashes.begin(), kp.hashes.end());
        const bool arbitrary = kp.ordinals.size() > 1;
        for (std::size_t i = 0; i < kp.ordinals.size(); ++i) {
            ExecutionEdge e;
            e.from = NodeId{key.first};
            e.to = NodeId{key.second};
            e.pin.has_ordinal = true;
            e.pin.ordinal = kp.ordinals[i];
            e.pin.has_name_hash = true;
            e.pin.name_hash = kp.hashes[i];
            e.pairing_arbitrary = arbitrary;
            g.execution_edges.push_back(std::move(e));
        }
    }

    // ── declare every node anything names ────────────────────────────────────
    for (const u64 raw : endpoints) type_class.try_emplace(raw, std::string{});

    const auto declare_id = [&](NodeId id, std::string_view cls, const char* where) {
        const auto ins = type_class.emplace(id.raw, std::string(cls));
        if (!ins.second && !cls.empty()) {
            if (ins.first->second.empty()) {
                ins.first->second.assign(cls);
            } else if (ins.first->second != cls) {
                refuse("SCR.LIFT.TYPE_CLASS_CONFLICT",
                       "node " + node_name(id) + " is typed `" + ins.first->second + "` and `" +
                           std::string(cls) + "` by " + where + ".");
            }
        }
    };

    const auto declare_from_fact = [&](std::string_view name, std::string_view cls,
                                       const char* where) -> std::optional<NodeId> {
        const std::optional<ParsedLocalName> p = parse_local_name(name);
        if (p && p->is_lambda_capture) {
            refuse("SCR.LIFT.BINDING_ONTO_CAPTURE",
                   std::string(where) + " binds to `" + std::string(name) +
                       "`, a lambda CLOSURE capturing node " + node_name(p->node) +
                       ", not to a node port. Refusing: the closure is a pointer-sized capture and "
                       "the value bound to it is not one it can hold, so this is stack-slot reuse "
                       "rather than a binding.");
            return std::nullopt;
        }
        if (!p) {
            refuse("SCR.LIFT.UNRECOGNISED_NODE_REF",
                   std::string(where) + " names `" + std::string(name) +
                       "`, which is not a node instance spelling.");
            return std::nullopt;
        }
        declare_id(p->node, cls, where);
        return p->node;
    };

    const auto buffer_named = [&](std::string_view name) -> std::optional<u64> {
        const std::optional<ParsedLocalName> p = parse_local_name(name);
        if (!p || p->is_lambda_capture || !return_buffers.contains(p->node.raw)) return std::nullopt;
        return p->node.raw;
    };

    // ── data edges and the bindings that are not edges ───────────────────────
    for (const LiftedDataEdge& e : f.data_edges) {
        if (const std::optional<u64> rb = buffer_named(e.src_node)) {
            refuse("SCR.LIFT.STRING_BUFFER_READ", "a data edge reads the string return buffer " + node_name(NodeId{*rb}) +
                                                      ", which only its accessor's return reads.");
            continue;
        }
        if (const std::optional<u64> rb = buffer_named(e.dst_node)) {
            buffer_feeds[*rb].push_back("data " + e.src_node + "." + e.src_port);
            continue;
        }
        const std::optional<NodeId> src = declare_from_fact(e.src_node, e.src_class, "a data edge");
        const std::optional<NodeId> dst = declare_from_fact(e.dst_node, e.dst_class, "a data edge");
        if (!src || !dst) continue;
        if (e.src_port.empty()) {
            refuse("SCR.DATA.WIRE_WITHOUT_SOURCE_PORT",
                   "a data edge from " + node_name(*src) + " names no source port.");
            continue;
        }
        g.data_edges.push_back({PortRef{*src, e.src_port}, PortRef{*dst, e.dst_port}});
    }

    for (const LiftedDerivedBinding& e : f.derived_bindings) {
        if (const std::optional<u64> rb = buffer_named(e.dst_node)) {
            buffer_feeds[*rb].push_back("derived");
            continue;
        }
        const std::optional<NodeId> dst = declare_from_fact(e.dst_node, {}, "a derived binding");
        if (!dst) continue;
        g.derived_bindings.push_back({PortRef{*dst, e.dst_port}, e.contributors});
    }

    for (const LiftedExpressionRoot& e : f.expression_roots) {
        if (const std::optional<u64> rb = buffer_named(e.dst_node)) {
            buffer_feeds[*rb].push_back("root");
            continue;
        }
        const std::optional<NodeId> dst = declare_from_fact(e.dst_node, {}, "an expression root");
        if (!dst) continue;
        g.expression_roots.push_back({PortRef{*dst, e.dst_port}, e.body});
    }

    for (const LiftedAccessorOrder& e : f.accessor_orders) {
        const std::optional<NodeId> node = declare_from_fact(e.node, {}, "an accessor order");
        if (!node) continue;
        g.accessor_orders.push_back({*node, e.ports});
    }
    for (const TraceCall& c : f.traces) {
        // an expression node has no body of its own: an accessor runs it from its frame
        if (!has_body.contains(c.node) && !type_class.contains(c.node)) {
            refuse("SCR.LIFT.TRACE_NODE", "a write_log trace names node " + hex64(c.node) + ", which no body places.");
            continue;
        }
        g.node_traces.push_back(c);
    }

    for (const LiftedConstant& e : f.constants) {
        if (const std::optional<u64> rb = buffer_named(e.dst_node)) {
            buffer_feeds[*rb].push_back("const " + hex64(e.bits));
            continue;
        }
        // a closure holds only addresses: the literal belongs to a temporary that reuses its stack slot
        const std::optional<ParsedLocalName> local = parse_local_name(e.dst_node);
        if (local && local->is_lambda_capture && !e.is_rdata && !lift_kind_off("literal_over_closure")) continue;
        const std::optional<NodeId> dst = declare_from_fact(e.dst_node, {}, "a literal binding");
        if (!dst) continue;
        g.literal_bindings.push_back({PortRef{*dst, e.dst_port}, ConstValue{e.is_rdata, e.bits}});
    }
    std::map<u64, std::vector<std::pair<std::string, ConstValue>>> accessor_arguments;
    for (const LiftedConstant& e : f.accessor_arguments) {
        const std::optional<NodeId> dst = declare_from_fact(e.dst_node, {}, "an accessor's argument");
        if (dst) accessor_arguments[dst->raw].push_back({e.dst_port, ConstValue{e.is_rdata, e.bits}});
    }

    // ── referents ────────────────────────────────────────────────────────────
    std::map<std::string, ReferentRef> referents;

    const auto resolve_referent = [&](const std::string& raw,
                                      const char* where) -> const ReferentRef* {
        const auto known = referents.find(raw);
        if (known != referents.end()) return &known->second;
        const std::optional<ReferentRef> r = parse_referent(raw);
        if (!r) {
            refuse("SCR.LIFT.UNRECOGNISED_REFERENT",
                   std::string(where) + " names `" + raw +
                       "`, which is neither `variable_<kind>_<hash>` nor one of the four "
                       "non-variable object spellings (event_, shuffle_, toggle_, limit_).");
            return nullptr;
        }
        return &referents.emplace(raw, *r).first->second;
    };

    for (const LiftedVariableEdge& e : f.variable_edges) {
        if (const std::optional<u64> rb = buffer_named(e.dst_node)) {
            buffer_feeds[*rb].push_back("var " + e.var);
            continue;
        }
        const ReferentRef* r = resolve_referent(e.var, "a variable edge");
        const std::optional<NodeId> dst = declare_from_fact(e.dst_node, {}, "a variable edge");
        if (!r || !dst) continue;
        g.variable_port_edges.push_back({*r, PortRef{*dst, e.dst_port}});
    }

    for (const LiftedVariableWrite& e : f.variable_writes) {
        const ReferentRef* r = resolve_referent(e.var, "a variable write");
        if (!r) continue;
        g.variable_writes.push_back({e.body, e.source, *r});
    }

    // An operator's `var` leaf names a variable as an edge does; once the operator supersedes the
    // derived binding that also named it, nothing else may declare it.
    const auto declare_variable_leaves = [&](const std::string& dag) {
        for (std::size_t at = dag.find(";var "); at != std::string::npos; at = dag.find(";var ", at + 1)) {
            const std::size_t from = at + 5;
            resolve_referent(dag.substr(from, dag.find_first_of("; .", from) - from), "an operator's variable leaf");
        }
    };
    for (const ExpressionRoot& e : g.expression_roots) {
        if (e.body.starts_with("op:")) declare_variable_leaves(e.body);
    }
    for (const TraceCall& call : g.node_traces) {
        for (const TraceArg& arg : call.args) {
            if (arg.kind == TraceArg::Kind::Computed) declare_variable_leaves(arg.text);
        }
    }

    // A Place is a fact too. Its referent names are resolved here rather than left as strings, and
    // the node a `port` place names is DECLARED -- otherwise an operand of an unlifted expression
    // could name a node the graph does not carry, which is a drop wearing a nested structure.
    const auto resolve_place = [&](Place& p, const char* where, const auto& self) -> void {
        switch (p.kind) {
            case PlaceKind::Referent: {
                const ReferentRef* r = resolve_referent(p.referent.name, where);
                if (r) p.referent = *r;
                break;
            }
            case PlaceKind::Port:
                declare_id(p.port.node, p.name, where);
                break;
            case PlaceKind::Derived:
                for (Place& c : p.contributors) self(c, where, self);
                break;
            default:
                break;
        }
    };
    for (DerivedBinding& d : g.derived_bindings) {
        for (Place& p : d.contributors) resolve_place(p, "a derived binding's operand", resolve_place);
    }
    for (VariableWriteEdge& w : g.variable_writes) {
        resolve_place(w.source, "a variable write's source", resolve_place);
    }

    // A listener counter is the save stream's (GraphIR::save_counters), not a variable of the graph.
    for (const auto& kv : referents) {
        if (kv.second.cls != ReferentClass::VariableDelegate) g.variables.push_back(ScriptVariable{kv.second, std::nullopt});
    }

    // ── string return buffers: the consumer's port must carry what filled the buffer ──
    for (const auto& [raw, owner] : return_buffers) {
        if (type_class.contains(raw)) {
            refuse("SCR.LIFT.STRING_BUFFER_NAMED", "the string return buffer " + node_name(NodeId{raw}) +
                                                       " is also named as a node by another fact.");
            continue;
        }
        const auto at_port = [&](const std::string& node, const std::string& port) {
            const std::optional<ParsedLocalName> p = parse_local_name(node);
            return p && !p->is_lambda_capture && p->node.raw == owner.node && member_spelling(port) == owner.member;
        };
        std::vector<std::string> port_feeds;
        for (const LiftedDataEdge& e : f.data_edges) {
            if (at_port(e.dst_node, e.dst_port)) port_feeds.push_back("data " + e.src_node + "." + e.src_port);
        }
        for (const LiftedVariableEdge& e : f.variable_edges) {
            if (at_port(e.dst_node, e.dst_port)) port_feeds.push_back("var " + e.var);
        }
        for (const LiftedConstant& e : f.constants) {
            if (at_port(e.dst_node, e.dst_port)) port_feeds.push_back("const " + hex64(e.bits));
        }
        for (const LiftedDerivedBinding& e : f.derived_bindings) {
            if (at_port(e.dst_node, e.dst_port)) port_feeds.push_back("derived");
        }
        for (const LiftedExpressionRoot& e : f.expression_roots) {
            if (at_port(e.dst_node, e.dst_port)) port_feeds.push_back("root");
        }
        // A computed chain (a root) writes one of its arms into the buffer; any other source must be
        // the port's own. A constant is the buffer's initial text (an rdata literal, 18d18df21fc61b61's
        // 0x190a4), which the copy from the port's source overwrites before the return.
        const bool computed = std::find(port_feeds.begin(), port_feeds.end(), "root") != port_feeds.end();
        const auto feeds = buffer_feeds.find(raw);
        bool matched = !port_feeds.empty();
        if (feeds != buffer_feeds.end() && !computed) {
            for (const std::string& feed : feeds->second) {
                if (feed.starts_with("const ")) continue;
                matched &= std::find(port_feeds.begin(), port_feeds.end(), feed) != port_feeds.end();
            }
        }
        if (!matched) {
            const auto listed = [](const std::vector<std::string>& v) {
                std::string s;
                for (const std::string& x : v) s += (s.empty() ? "" : ", ") + x;
                return s.empty() ? std::string("nothing") : s;
            };
            refuse("SCR.LIFT.STRING_BUFFER_UNMATCHED",
                   "the string return buffer " + node_name(NodeId{raw}) + " in the `" + owner.member + "` accessor of " +
                       node_name(NodeId{owner.node}) + " is filled from " +
                       listed(feeds == buffer_feeds.end() ? std::vector<std::string>{} : feeds->second) +
                       " and the port is lifted from " + listed(port_feeds) + ", so dropping it would lose a value.");
        }
    }

    // ── finish ───────────────────────────────────────────────────────────────
    g.nodes.reserve(type_class.size());
    for (const auto& [raw, cls] : type_class) {
        NodeInstance n;
        n.id = NodeId{raw};
        n.type_class = cls;
        n.has_execute_body = has_body.find(raw) != has_body.end();
        if (const auto args = accessor_arguments.find(raw); args != accessor_arguments.end()) n.port_values = std::move(args->second);
        g.nodes.push_back(std::move(n));
    }
    std::sort(g.nodes.begin(), g.nodes.end(),
              [](const NodeInstance& a, const NodeInstance& b) { return node_id_less(a.id, b.id); });

    if (!out.diagnostics().empty()) return out;

    const Status st = validate(g);
    if (!st.ok()) {
        for (const Diagnostic& d : st.diagnostics()) out.add(d);
        return out;
    }
    return Result<ScriptGraph>{std::move(g)};
}

}  // namespace echo::script
