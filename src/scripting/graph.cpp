#include <echo/scripting/graph.hpp>

#include <echo/scripting/codegen.hpp>
#include <echo/scripting/lift_switches.hpp>

#include <algorithm>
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

// The one ordering for a next_node table row. `from` is a node id and orders SIGNED; `pin_key` is a
// port-name hash or a small ordinal and orders UNSIGNED. Both halves of that sentence were measured
// and neither is the project's default for a 64-bit id.
bool entry_less(const ExitTableEntry& a, const ExitTableEntry& b) noexcept {
    if (a.from.raw != b.from.raw) return signed64_less(a.from.raw, b.from.raw);
    return a.pin_key < b.pin_key;
}

}  // namespace

std::string hex64(u64 v) {
    static constexpr char kDigits[] = "0123456789abcdef";
    char buf[18] = {'0', 'x'};
    int n = 2;
    bool started = false;
    for (int shift = 60; shift >= 0; shift -= 4) {
        const char c = kDigits[(v >> shift) & 0xF];
        if (!started && c == '0' && shift != 0) continue;
        started = true;
        buf[n++] = c;
    }
    return std::string(buf, static_cast<std::size_t>(n));
}

std::string node_name(NodeId id) { return hex64(id.raw); }

bool node_id_less(NodeId a, NodeId b) noexcept { return signed64_less(a.raw, b.raw); }

bool var_kind_authorable_per_instance(VarKind k) noexcept { return k != VarKind::Rotation; }

std::string_view var_kind_name(VarKind k) noexcept {
    switch (k) {
        case VarKind::Actor:        return "actor";
        case VarKind::Flag:         return "flag";
        case VarKind::Real:         return "real";
        case VarKind::Int:          return "int";
        case VarKind::Symbol:       return "symbol";
        case VarKind::String:       return "string";
        case VarKind::Real3:        return "real3";
        case VarKind::Real4:        return "real4";
        case VarKind::Real2:        return "real2";
        case VarKind::SoundSymbol:  return "soundsymbol";
        case VarKind::AssetElement: return "assetelement";
        case VarKind::Bool:         return "bool";
        case VarKind::Rotation:     return "rotation";
    }
    return {};
}

std::optional<VarKind> var_kind_from_name(std::string_view s) noexcept {
    static constexpr VarKind kAll[] = {
        VarKind::Actor, VarKind::Flag, VarKind::Real, VarKind::Int, VarKind::Symbol,
        VarKind::String, VarKind::Real3, VarKind::Real4, VarKind::Real2, VarKind::SoundSymbol,
        VarKind::AssetElement, VarKind::Bool, VarKind::Rotation,
    };
    for (VarKind k : kAll) {
        if (var_kind_name(k) == s) return k;
    }
    return std::nullopt;
}

std::string_view referent_class_name(ReferentClass c) noexcept {
    switch (c) {
        case ReferentClass::Variable: return "variable";
        case ReferentClass::Event:    return "event";
        case ReferentClass::Shuffle:  return "shuffle";
        case ReferentClass::Toggle:   return "toggle";
        case ReferentClass::Limit:    return "limit";
        case ReferentClass::VariableDelegate: return "variable delegate";
    }
    return {};
}

std::string_view place_kind_name(PlaceKind k) noexcept {
    switch (k) {
        case PlaceKind::Const:      return "const";
        case PlaceKind::RData:      return "rdata";
        case PlaceKind::Referent:   return "var";
        case PlaceKind::Expression: return "expr";
        case PlaceKind::Port:       return "port";
        case PlaceKind::Derived:    return "derived";
        case PlaceKind::Unknown:    return "unknown";
        case PlaceKind::Conflict:   return "conflict";
        case PlaceKind::Param:      return "fparam";
    }
    return {};
}

std::optional<PlaceKind> place_kind_from_tag(std::string_view tag) noexcept {
    // `node` and `port` are the same layout under two spellings: the wired-port channel writes
    // `node`, the derived channel writes `port`. Recorded rather than normalised upstream, because
    // a reader that silently accepted an unknown tag is what this function exists to prevent.
    if (tag == "node") return PlaceKind::Port;
    static constexpr PlaceKind kAll[] = {
        PlaceKind::Const, PlaceKind::RData, PlaceKind::Referent, PlaceKind::Expression,
        PlaceKind::Port, PlaceKind::Derived, PlaceKind::Unknown, PlaceKind::Conflict, PlaceKind::Param,
    };
    for (PlaceKind k : kAll) {
        if (place_kind_name(k) == tag) return k;
    }
    return std::nullopt;
}

Result<u32> ScriptGraph::nodesize() const {
    if (nodesize_) return Result<u32>{*nodesize_};
    Result<u32> r;
    r.add(block("SCR.SIZE.NODESIZE_UNREAD", asset,
                "nodesize was read before the engine supplied it. The engine writes graph->nodesize "
                "after setup_bindings and it must be read from there, never baked (06 S1); a "
                "hard-coded value is silent heap corruption."));
    return r;
}

namespace {

// Stock's compiler hands a type-code 5 text port its literal and ignores a wired variable (codegen_vars),
// so that pair alone may share a sink. Any other pair, and any other port kind, keeps one source.
bool literal_beside_ignored_variable(const ScriptGraph& g, const SchemaTable* schema, const PortRef& dst,
                                     std::string_view first, std::string_view second) {
    const bool pair = (first == "variable" && second == "literal") || (first == "literal" && second == "variable");
    if (!pair || schema == nullptr || lift_kind_off("codegen_text_port_literal_wins")) return false;
    const auto node = std::find_if(g.nodes.begin(), g.nodes.end(), [&](const NodeInstance& n) { return n.id == dst.node; });
    if (node == g.nodes.end()) return false;
    const auto type = schema->find(node->type_class);
    if (type == schema->end()) return false;
    return std::any_of(type->second.ports.begin(), type->second.ports.end(), [&](const PortSpec& p) {
        return p.type_code == 5 && (p.name == dst.port || port_member(p.name) == dst.port);
    });
}

Status validate_graph(const ScriptGraph& g, const SchemaTable* schema) {
    Status st;

    std::unordered_set<u64> declared;
    declared.reserve(g.nodes.size() * 2);
    for (const NodeInstance& n : g.nodes) {
        if (!declared.insert(n.id.raw).second) {
            st.add(block("SCR.NODE.DUPLICATE_ID", g.asset,
                         "node " + node_name(n.id) + " is declared twice. Node ids are "
                         "(int32 slot) << 32 | (uint32 hash) and are unique per graph; two "
                         "instances sharing one id is the shape a 32-bit truncation produces."));
        }
    }

    const auto require_node = [&](NodeId id, const char* code, const std::string& where) {
        if (declared.find(id.raw) == declared.end()) {
            st.add(block(code, g.asset,
                         where + " names node " + node_name(id) +
                             ", which this graph does not declare. A node an edge reaches must be "
                             "placed -- flagged if its type is unknown -- never absent."));
        }
    };

    std::unordered_map<u64, std::unordered_map<u64, u64>> routed;
    routed.reserve(g.execution_edges.size());

    for (const ExecutionEdge& e : g.execution_edges) {
        const std::string where = "execution edge from " + node_name(e.from);

        if (!e.pin.complete()) {
            st.add(block("SCR.EXEC.SINGLE_ENCODING", g.asset,
                         where + " to " + node_name(e.to) + " carries only its " +
                             (e.pin.has_ordinal ? "ordinal" : "name-hash") +
                             " key. next_node accepts either key for the same exit pin and every "
                             "one of the 48,425 stock source nodes emits both; an edge with one key "
                             "resolves through one call path and dead-ends through the other "
                             "(06 s6.2.3)."));
        }
        if (e.pin.has_ordinal && e.pin.ordinal >= kExitPinOrdinalCeiling) {
            st.add(block("SCR.EXEC.PIN_KEY_SPACE", g.asset,
                         where + " has ordinal " + hex64(e.pin.ordinal) +
                             ", at or above the ordinal ceiling. An ordinal there is "
                             "indistinguishable from a name hash in the single-field table key."));
        }
        if (e.pin.has_name_hash && e.pin.name_hash < kExitPinOrdinalCeiling) {
            st.add(block("SCR.EXEC.PIN_KEY_SPACE", g.asset,
                         where + " has name hash " + hex64(e.pin.name_hash) +
                             ", below the ordinal ceiling. It would be read back as an ordinal."));
        }

        require_node(e.from, "SCR.EXEC.UNKNOWN_ENDPOINT", where);
        require_node(e.to, "SCR.EXEC.UNKNOWN_ENDPOINT", where + " to " + node_name(e.to));

        auto& per_node = routed[e.from.raw];
        const auto claim = [&](u64 key) {
            const auto ins = per_node.emplace(key, e.to.raw);
            if (ins.second) return;
            if (ins.first->second != e.to.raw) {
                st.add(block("SCR.EXEC.CONFLICTING_TARGET", g.asset,
                             where + " routes exit key " + hex64(key) + " to both " +
                                 hex64(ins.first->second) + " and " + node_name(e.to) +
                                 ". next_node is a function of (node, pin)."));
                return;
            }
            // AGREEING on the target does not make two edges one. next_node would emit the row
            // twice, and an editor showing two wires where the graph has one is a model that can
            // drift from what it emits. No lifted graph can produce this -- the table is keyed by
            // (node, pin) -- so its population is the authoring path.
            st.add(block("SCR.EXEC.DUPLICATE_EDGE", g.asset,
                         where + " claims exit key " + hex64(key) +
                             " twice, both times to " + node_name(e.to) +
                             ". One exit pin carries one edge."));
        };
        if (e.pin.has_ordinal) claim(e.pin.ordinal);
        if (e.pin.has_name_hash) claim(e.pin.name_hash);
    }

    // An input port has ONE source. Measured across the whole shipped corpus: of the 136,392
    // distinct (node, port) sinks, ZERO are claimed by more than one source class and ZERO are
    // claimed twice within a class. That is what makes this a law rather than a preference, and it
    // is the check a `derived` binding smuggled into the wire list trips.
    std::unordered_map<std::string, const char*> sink_owner;
    sink_owner.reserve(g.data_edges.size() + g.variable_port_edges.size() +
                       g.literal_bindings.size() + g.derived_bindings.size() +
                       g.expression_roots.size());

    const auto claim_sink = [&](const PortRef& dst, const char* owner) {
        require_node(dst.node, "SCR.PORT.UNKNOWN_NODE", std::string(owner) + " binding");
        std::string key = node_name(dst.node) + "." + dst.port;
        const auto ins = sink_owner.emplace(std::move(key), owner);
        if (ins.second) return;
        if (literal_beside_ignored_variable(g, schema, dst, ins.first->second, owner)) {
            ins.first->second = "text literal over a variable";
        } else {
            st.add(block("SCR.PORT.MULTIPLE_SOURCES", g.asset,
                         "input port " + node_name(dst.node) + "." + dst.port +
                             " is fed by both a " + ins.first->second + " and a " + owner +
                             ". An input port has exactly one source."));
        }
    };

    for (const DataEdge& e : g.data_edges) {
        // A wire names a real upstream PORT. A `derived` binding does not -- it names contributing
        // places and no combining operation -- so a derived record routed into this list arrives
        // with no source port, and it is refused here rather than drawn as a wire the graph does
        // not contain (06 s6.2.2 consequence 2).
        if (e.src.port.empty()) {
            st.add(block("SCR.DATA.WIRE_WITHOUT_SOURCE_PORT", g.asset,
                         "a data edge into " + node_name(e.dst.node) + "." + e.dst.port +
                             " names no source port. A binding whose combining operation was not "
                             "lifted is a derived binding, not a wire, and may never be displayed "
                             "as one."));
        }
        require_node(e.src.node, "SCR.PORT.UNKNOWN_NODE", "data edge source");
        claim_sink(e.dst, "wire");
    }
    for (const VariablePortEdge& e : g.variable_port_edges) claim_sink(e.dst, "variable");
    for (const LiteralBinding& e : g.literal_bindings) claim_sink(e.dst, "literal");
    for (const DerivedBinding& e : g.derived_bindings) claim_sink(e.dst, "derived binding");
    for (const ExpressionRoot& e : g.expression_roots) claim_sink(e.dst, "expression root");

    std::unordered_set<u64> ordered_nodes;
    for (const AccessorOrder& o : g.accessor_orders) {
        require_node(o.node, "SCR.PORT.UNKNOWN_NODE", "accessor order");
        const std::unordered_set<std::string> distinct(o.ports.begin(), o.ports.end());
        if (!ordered_nodes.insert(o.node.raw).second || distinct.size() != o.ports.size()) {
            st.add(block("SCR.PORT.ACCESSOR_ORDER", g.asset,
                         node_name(o.node) + "'s accessor order is given twice or names a port twice."));
        }
    }

    for (const ScriptVariable& v : g.variables) {
        if (!v.default_value) continue;
        if (v.ref.cls != ReferentClass::Variable) {
            st.add(block("SCR.VAR.NOT_A_VARIABLE", g.asset,
                         v.ref.name + " is a `" +
                             std::string(referent_class_name(v.ref.cls)) +
                             "` object, not a variable, and carries a per-instance default. The "
                             "twelve CScriptCRWin10 tables author variables only."));
            continue;
        }
        // A variable's default is initialize_graph's store, which the module emits for a rotation as for any
        // kind (613c0c2d: 0, 0, 1, 0). What CScriptCRWin10 cannot hold is a per-instance value, and the editor
        // never offers one: add_variable refuses the kind and import keeps the variable Raw.
        if (v.ref.var_kind && !var_kind_authorable_per_instance(*v.ref.var_kind) && lift_kind_off("rotation_module_default")) {
            st.add(block("SCR.VAR.ROTATION_NOT_AUTHORABLE", g.asset,
                         "variable " + v.ref.name + " is a `" +
                             std::string(var_kind_name(*v.ref.var_kind)) +
                             "` and carries a per-instance default. CScriptCRWin10 has no table for "
                             "that kind, so the default cannot be emitted and the field must not be "
                             "offered (06 s6.2.4)."));
        }
    }

    for (const FunctionDefinition& f : g.functions) {
        // Node 0 is a FunctionDef whose exit is unconnected: the shipped call starts its thread there
        // and the thread retires on its first step.
        if (f.start_node.raw != 0) require_node(f.start_node, "SCR.FUNC.UNKNOWN_START", "function " + hex64(f.name_hash));
        if (f.full_k != 0) require_node(f.full_start, "SCR.FUNC.UNKNOWN_START", "function " + hex64(f.name_hash) + " once it is full");
    }

    return st;
}

}  // namespace

Status validate(const ScriptGraph& g) { return validate_graph(g, nullptr); }
Status validate(const ScriptGraph& g, const SchemaTable& schema) { return validate_graph(g, &schema); }

Result<std::vector<ExitTableEntry>> emit_exit_table(const ScriptGraph& g) {
    Result<std::vector<ExitTableEntry>> out;

    const Status st = validate(g);
    if (!st.ok()) {
        for (const Diagnostic& d : st.diagnostics()) out.add(d);
        return out;
    }

    std::vector<ExitTableEntry> rows;
    rows.reserve(g.execution_edges.size() * 2);
    for (const ExecutionEdge& e : g.execution_edges) {
        rows.push_back({e.from, static_cast<u64>(e.pin.ordinal), e.to});
        rows.push_back({e.from, e.pin.name_hash, e.to});
    }
    std::sort(rows.begin(), rows.end(), entry_less);

    return Result<std::vector<ExitTableEntry>>{std::move(rows)};
}

std::optional<NodeId> next_node(std::span<const ExitTableEntry> table, NodeId from,
                                u64 pin_key) noexcept {
    const ExitTableEntry probe{from, pin_key, NodeId{}};
    const auto it = std::lower_bound(table.begin(), table.end(), probe, entry_less);
    if (it == table.end() || it->from.raw != from.raw || it->pin_key != pin_key) return std::nullopt;
    return it->to;
}

}  // namespace echo::script
