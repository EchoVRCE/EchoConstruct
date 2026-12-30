#include <span>
#include <echo/scripting/custom_step.hpp>
#include <echo/scripting/graph_import.hpp>
#include <echo/scripting/graph_layout.hpp>
#include <echo/scripting/lift_switches.hpp>
#include <echo/scripting/script_module.hpp>
#include <echo/scripting/timeline_clips.hpp>

#include "codegen_internal.hpp"

#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <map>
#include <cstdio>
#include <set>
#include <sstream>

namespace echo::script {
namespace {

// A call's argument port, as the flow lift and the lowering spell it: all 16 digits.
std::string argument_port(u64 param) {
    char buf[24];
    std::snprintf(buf, sizeof buf, "arg.%016llx", static_cast<unsigned long long>(param));
    return buf;
}

std::string clip_body(NodeId id) {
    return "execute_timeline_" + hex64(id.raw).substr(2) + "_node";
}

struct Importer {
    const ScriptGraph& in;
    const NodeCatalog& catalog;
    const std::set<u64>& raw_nodes;             // lifted ids carried as Raw nodes this pass
    const std::set<u64>& raw_function_hashes;   // functions carried verbatim this pass
    const std::map<u64, std::vector<std::string>>& raw_reasons;
    ImportResult       result;
    std::map<u64, u32> editor_ids;              // lifted id -> editor id, for every node the graph keeps
    std::map<u32, u64> lifted_ids;              // the reverse of editor_ids
    std::map<u64, std::vector<std::string>> node_reasons;   // this pass's refusals, by lifted node
    std::set<u64>      refused_functions;
    std::map<std::string, const NodeTypeInfo*, std::less<>> by_class;   // bind_class -> entry
    std::map<std::string, std::string, std::less<>>         var_names; // lifted member -> graph name
    std::set<u32>                                           imported;  // authored ids
    std::set<u64>                                           var_refs;  // canvas variable names, compiled to nothing
    std::set<u64>                                           inlined_operands;   // compiled into a reader's accessor
    std::set<u64>                                           consumed_writes;
    std::vector<const FunctionDefinition*>                  function_defs;   // parallel to result.graph.functions
    std::vector<PlayLink>                                   pending_plays;   // kept once their node is
    struct StoredOutput { u32 call; std::string port; std::string variable; };
    std::vector<StoredOutput>                               stored_outputs;   // a call output copied into a variable
    struct ReturnedOutput { u32 call; std::string port; std::string_view node_type; u64 offset; };
    std::vector<ReturnedOutput>                             returned_outputs;   // a call output its own function returns

    void refuse(u64 node, std::string code, std::string sentence) {
        node_reasons[node].push_back(sentence);
        result.refusals.push_back({node, std::move(code), std::move(sentence)});
    }
    void refuse_function(u64 hash, std::string sentence) {
        refused_functions.insert(hash);
        result.refusals.push_back({0, "SCR.IMPORT.FUNCTION", std::move(sentence)});
    }

    static u32 alias32(u64 raw) {
        u32 h = 2166136261u;
        for (int i = 0; i < 8; ++i) {
            h ^= static_cast<u8>(raw >> (8 * i));
            h *= 16777619u;
        }
        return h & 0x7FFFFFFFu;
    }

    // A typed node keeps its slot-0 hash as its id; a Raw node, and a typed node outside slot 0 (whose hash
    // a slot-0 node may hold), gets an alias of its full id, probed past every id already taken so links
    // stay unambiguous.
    void assign_editor_ids() {
        std::set<u32>& taken = taken_ids;
        const auto kept_typed = [&](const NodeInstance& n) {
            return !raw_nodes.count(n.id.raw) && !is_exit_stub(n) && !var_refs.count(n.id.raw) && !inlined_operands.count(n.id.raw);
        };
        for (const NodeInstance& n : in.nodes) {
            if (n.id.slot() != 0 || !kept_typed(n)) continue;
            editor_ids.emplace(n.id.raw, n.id.node_hash());
            taken.insert(n.id.node_hash());
        }
        const auto alias = [&](const NodeInstance& n) {
            u32 id = alias32(n.id.raw);
            while (id == 0 || taken.count(id)) id = (id + 1) & 0x7FFFFFFFu;
            taken.insert(id);
            editor_ids.emplace(n.id.raw, id);
        };
        for (const NodeInstance& n : in.nodes) {
            if (raw_nodes.count(n.id.raw) && !editor_ids.count(n.id.raw)) alias(n);
        }
        if (!lift_kind_off("import_node_slot")) {
            for (const NodeInstance& n : in.nodes) {
                if (n.id.slot() != 0 && kept_typed(n) && !editor_ids.count(n.id.raw)) alias(n);
            }
        }
        for (const auto& [lifted, editor] : editor_ids) lifted_ids.emplace(editor, lifted);
    }
    u32 editor_id(NodeId lifted) const {
        const auto it = editor_ids.find(lifted.raw);
        return it == editor_ids.end() ? 0 : it->second;
    }
    NodeId lifted_id(u32 editor) const {
        const auto it = lifted_ids.find(editor);
        return it == lifted_ids.end() ? NodeId{editor} : NodeId{it->second};
    }

    GraphNode raw_node(const NodeInstance& n) const {
        RawNodeRecord r;
        r.node = n;
        const std::string body = "execute_node_" + hex64(n.id.raw).substr(2);
        for (const ExecutionEdge& e : in.execution_edges) if (e.from == n.id) r.exits.push_back(e);
        for (const LiteralBinding& b : in.literal_bindings) if (b.dst.node == n.id) r.literals.push_back(b);
        for (const VariablePortEdge& v : in.variable_port_edges) if (v.dst.node == n.id) r.var_reads.push_back(v);
        for (const VariableWriteEdge& w : in.variable_writes) if (w.body == body || w.body == clip_body(n.id)) r.var_writes.push_back(w);
        for (const DataEdge& d : in.data_edges) if (d.dst.node == n.id) r.data_in.push_back(d);
        for (const ExpressionRoot& x : in.expression_roots) if (x.dst.node == n.id) r.expr_roots.push_back(x);
        for (const DerivedBinding& d : in.derived_bindings) if (d.dst.node == n.id) r.derived.push_back(d);
        const auto order = std::find_if(in.accessor_orders.begin(), in.accessor_orders.end(), [&](const AccessorOrder& o) { return o.node == n.id; });
        if (order != in.accessor_orders.end()) r.accessor_order = *order;
        if (const auto why = raw_reasons.find(n.id.raw); why != raw_reasons.end()) r.reasons = why->second;
        GraphNode g;
        g.id = editor_ids.at(n.id.raw);
        g.type = std::string(kRawType);
        g.raw = std::move(r);
        return g;
    }

    const NodeTypeInfo* intrinsic(std::string_view name) const { return catalog.find(name); }

    static std::optional<u64> trailing_hash(std::string_view name) {
        const std::size_t cut = name.rfind('_');
        if (cut == std::string_view::npos || cut + 1 >= name.size()) return std::nullopt;
        u64 v{};
        const auto [end, ec] = std::from_chars(name.data() + cut + 1, name.data() + name.size(), v, 16);
        if (ec != std::errc{} || end != name.data() + name.size()) return std::nullopt;
        return v;
    }

    // A string variable's pooled default as the editor's starting text: its 64 bytes are a text, a
    // terminator and zeros. Anything else stays raw.
    std::optional<std::string> default_text(u64 pool_key) const {
        const auto bytes = in.literal_pool.find(pool_key);
        if (bytes == in.literal_pool.end() || bytes->second.size() != kMaxVariableText + 1) return std::nullopt;
        const auto end = std::find(bytes->second.begin(), bytes->second.end(), u8{0});
        if (end == bytes->second.begin() || end == bytes->second.end() || !std::all_of(end, bytes->second.end(), [](u8 c) { return c == 0; })) return std::nullopt;
        return std::string(bytes->second.begin(), end);
    }

    // A vector variable's pooled default, kept as its lanes when the entry is exactly the member's width.
    std::optional<std::vector<u8>> default_lanes(VarKind kind, u64 pool_key) const {
        const auto bytes = in.literal_pool.find(pool_key);
        if (kind == VarKind::AssetElement && lift_kind_off("import_assetelement_default")) return std::nullopt;
        const std::size_t width = initial_bytes_size(kind);
        if (width == 0 || bytes == in.literal_pool.end() || bytes->second.size() != width) return std::nullopt;
        return bytes->second;
    }

    // "variable_real_9a3f..." -> "real_9a3f1c20": the kind word and the hash's first 8 digits, which
    // is unique in every proven script; a clash falls back to the whole hash.
    void import_variables() {
        std::set<std::string> taken;
        for (const ScriptVariable& v : in.variables) {
            const std::string& member = v.ref.name;
            const auto hash = trailing_hash(member);
            if (v.ref.cls != ReferentClass::Variable || !v.ref.var_kind || !hash) {
                result.graph.raw_variables.push_back(v);
                continue;
            }
            // A rotation has no per-instance table, which is the instance editor's business; as a variable of the
            // graph it lowers like any other, its table default as four starting lanes.
            if (!var_kind_authorable_per_instance(*v.ref.var_kind) && lift_kind_off("import_rotation_variable")) {
                result.graph.raw_variables.push_back(v);
                continue;
            }
            std::optional<std::string> initial_text;
            std::optional<std::vector<u8>> initial_vector;
            if (v.default_value && v.default_value->is_rdata) {
                if (*v.ref.var_kind == VarKind::String) {
                    initial_text = default_text(v.default_value->bits);
                } else if (*v.ref.var_kind == VarKind::Rotation && detail::g_import_mutant == "rotation-table-default") {
                    initial_vector.emplace();
                } else if (!lift_kind_off("import_vector_default")) {
                    initial_vector = default_lanes(*v.ref.var_kind, v.default_value->bits);
                }
                if (!initial_text && !initial_vector) {
                    result.graph.raw_variables.push_back(v);
                    continue;
                }
            }
            std::string word(var_kind_name(*v.ref.var_kind));
            std::transform(word.begin(), word.end(), word.begin(), [](char c) { return static_cast<char>(std::tolower(c)); });
            const std::string full = hex64(*hash).substr(2);
            std::string name = word + "_" + full.substr(0, 8);
            if (!taken.insert(name).second) {
                name = word + "_" + full;
                taken.insert(name);
            }
            GraphVariable gv{name, *v.ref.var_kind, *hash};
            if (initial_text) {
                gv.initial_text = std::move(initial_text);
            } else if (initial_vector) {
                gv.initial_vector = std::move(initial_vector);
            } else if (v.default_value) {
                gv.initial = v.default_value->bits;
            }
            gv.id_key = v.id_key;
            var_names[member] = name;
            result.graph.variables.push_back(std::move(gv));
        }
    }

    static std::string lower_word(std::string_view word) {
        std::string out(word);
        std::transform(out.begin(), out.end(), out.begin(), [](char c) { return static_cast<char>(std::tolower(c)); });
        return out;
    }

    // A function keeps its display name and every hash the module keys it and its parameters by;
    // which Function node is its entry is settled once the nodes are in (assign_function_entries).
    void import_functions() {
        std::set<std::string> taken;
        for (const FunctionDefinition& f : in.functions) {
            if (f.accepted.empty() || f.accepted.front() != f.name_hash || raw_function_hashes.count(f.name_hash)) {
                result.graph.raw_functions.push_back(f);
                continue;
            }
            GraphFunction gf;
            gf.name = f.display.empty() ? "function_" + hex64(f.name_hash).substr(2, 8) : f.display;
            if (!taken.insert(gf.name).second) {
                gf.name += "_" + hex64(f.name_hash).substr(2);
                taken.insert(gf.name);
            }
            gf.hash = f.name_hash;
            gf.aliases.assign(f.accepted.begin() + 1, f.accepted.end());
            gf.semaphore = f.semaphore;
            gf.concurrency = f.concurrency_k;
            gf.full_concurrency = f.full_k;
            std::set<std::string> params;
            for (const FunctionParam& p : f.params) {
                const std::string word = lower_word(var_kind_name(p.kind));
                std::string name = word + "_" + hex64(p.name).substr(2, 8);
                if (!params.insert(name).second) name = word + "_" + hex64(p.name).substr(2);
                gf.params.push_back({name, p.kind, p.name, p.actor_name});
            }
            result.graph.functions.push_back(std::move(gf));
            function_defs.push_back(&f);
        }
    }

    // Stock routes an entry's second exit nowhere when its function starts somewhere: then the entry is the
    // unrouted-into node whose default exit leads to a function's start.
    bool is_function_entry(const NodeInstance& n) const {
        bool second_exit = false, routed_into = false, starts_function = false;
        for (const ExecutionEdge& e : in.execution_edges) {
            if (e.from == n.id && e.pin.name_hash == kFunctionEntrySecondExitHash) second_exit = true;
            if (e.to == n.id) routed_into = true;
            if (e.from == n.id && e.pin.name_hash == kDefaultExitHash) {
                starts_function = starts_function || std::any_of(in.functions.begin(), in.functions.end(), [&](const FunctionDefinition& f) {
                    return f.start_node.raw != 0 && f.start_node == e.to;
                });
            }
        }
        return second_exit || (starts_function && !routed_into && !lift_kind_off("import_function_entry_by_start"));
    }

    // Stock gives a state's five functions (enter, exit, update, pause, resume) an entry each beside the state node, in
    // the slots counted down from the last: its one unnamed pin leads to where the function starts, or to the node's own end.
    bool is_state_function_entry(const NodeInstance& n) const {
        if (n.id.slot() < -5 || n.id.slot() >= 0 || lift_kind_off("import_state_function_entry")) return false;
        const ExecutionEdge* only = nullptr;
        for (const ExecutionEdge& e : in.execution_edges) {
            if (e.to == n.id || (e.from == n.id && only != nullptr)) return false;
            if (e.from == n.id) only = &e;
        }
        return only != nullptr && only->pin.name_hash == ~u64{0} && starts_a_function(only->to);
    }
    bool starts_a_function(NodeId start) const {
        return std::any_of(in.functions.begin(), in.functions.end(), [&](const FunctionDefinition& f) { return f.start_node == start; });
    }

    // A function that starts somewhere owns the entry routing its default exit there; the entries of
    // functions with no start (start 0) route that exit into their own stub and are interchangeable,
    // since nothing reads which one belongs to which.
    void assign_function_entries() {
        std::map<u64, std::vector<u32>> by_start;
        std::vector<u32> empty;
        for (const GraphNode& g : result.graph.nodes) {
            if (g.type != kFunctionEntryType) continue;
            const auto first = std::find_if(in.execution_edges.begin(), in.execution_edges.end(), [&](const ExecutionEdge& e) {
                return e.from == lifted_id(g.id) && e.pin.name_hash == (g.exits.empty() ? kDefaultExitHash : g.exits.front().name_hash);
            });
            if (first == in.execution_edges.end()) {
                refuse(lifted_id(g.id).raw, "SCR.IMPORT.FUNCTION", node_name(lifted_id(g.id)) + " is a function entry with no first exit.");
            } else if (first->to.slot() == 1 && (g.exits.empty() || !starts_a_function(first->to))) {
                empty.push_back(g.id);
            } else {
                by_start[first->to.raw].push_back(g.id);
            }
        }
        // functions that start at one node are as interchangeable as their entries
        std::map<u64, std::size_t> starting;
        for (const FunctionDefinition* f : function_defs) ++starting[f->start_node.raw];
        std::set<u64> shared;
        for (const auto& [start, owners] : by_start) {
            if (owners.size() == starting[start]) shared.insert(start);
        }
        std::size_t next_empty = 0;
        for (std::size_t i = 0; i < function_defs.size(); ++i) {
            const FunctionDefinition& f = *function_defs[i];
            std::vector<u32>* owners = f.start_node.raw == 0 ? nullptr : &by_start[f.start_node.raw];
            if (owners != nullptr && !owners->empty() && (owners->size() == 1 || shared.contains(f.start_node.raw))) {
                const u32 entry = owners->front();
                result.graph.functions[i].entry = entry;
                result.graph.functions[i].starts_at_end = f.start_node.slot() == 1;
                owners->erase(owners->begin());
                const bool full_start_led_to = std::any_of(in.execution_edges.begin(), in.execution_edges.end(), [&](const ExecutionEdge& e) {
                    return e.from == lifted_id(entry) && e.pin.name_hash == kFunctionEntrySecondExitHash && e.to == f.full_start;
                });
                if (f.full_k != 0 && !full_start_led_to) {
                    refuse_function(f.name_hash, "Script function " + hex64(f.name_hash) +
                                                     " starts elsewhere once it is full, and its entry node's second exit does not lead there.");
                }
            } else if (owners == nullptr && next_empty < empty.size()) {
                result.graph.functions[i].entry = empty[next_empty++];
            } else if (owners == nullptr) {
                // starts nowhere and stock holds no entry node for it: entry stays 0, which lower() writes back as start 0
            } else {
                refuse_function(f.name_hash,
                       "Script function " + hex64(f.name_hash) + " has no single entry node that leads to where it starts.");
            }
        }
        const auto unowned = [&](u32 id) {
            refuse(lifted_id(id).raw, "SCR.IMPORT.FUNCTION", node_name(lifted_id(id)) + " is a function entry that starts no imported function.");
        };
        for (std::size_t i = next_empty; i < empty.size(); ++i) unowned(empty[i]);
        for (const auto& [start, owners] : by_start) {
            for (const u32 id : owners) unowned(id);
        }
    }

    static std::optional<PinType> argument_type(VarKind k) {
        switch (k) {
            case VarKind::Int:    return PinType::Int;
            case VarKind::Real:   return PinType::Real;
            case VarKind::Flag:
            case VarKind::Bool:   return PinType::Bool;
            case VarKind::Symbol: return PinType::Symbol;
            default:              return std::nullopt;
        }
    }

    // A call into another actor's script function: the actor variable, the function and wait flags,
    // and each argument by position and parameter hash, set to a value or read from a variable.
    bool import_external_call(const NodeInstance& n, GraphNode& g) {
        const auto count = port_value(n, "external.count");
        std::vector<std::string> arg_ports;
        for (u64 k = 0; count && k < *count; ++k) {
            const std::string port = "external.arg." + std::to_string(k);
            const auto name = port_value(n, port + ".name");
            if (!name) break;
            arg_ports.push_back(external_arg_port(k, *name));
        }
        if (!count || arg_ports.size() != *count) {
            refuse(n.id.raw, "SCR.IMPORT.PARAMETER", node_name(n.id) + " (FLOW_CALLEXTERNAL) lists its arguments incompletely.");
            return false;
        }
        // each output by position and name; the variable it is copied into is a read on that port
        const u64 output_count = port_value(n, "external.out.count").value_or(0);
        std::vector<std::string> out_ports;
        for (u64 k = 0; k < output_count; ++k) {
            const auto name = port_value(n, "external.out." + std::to_string(k) + ".name");
            if (!name) break;
            out_ports.push_back(external_out_port(k, *name));
        }
        if (out_ports.size() != output_count || (output_count != 0 && port_value(n, "external.wait") != 1u)) {
            refuse(n.id.raw, "SCR.IMPORT.PARAMETER", node_name(n.id) + " (FLOW_CALLEXTERNAL) lists its outputs incompletely, or without waiting for the call.");
            return false;
        }
        std::vector<bool> output_read(out_ports.size());
        std::map<std::string, std::string> component_inputs;   // `params_<k>_<kind>value.<axis>` to the editor's port
        g.type = std::string(kCallExternalType);
        for (const auto& [port, v] : n.port_values) {
            const bool text_arg = port.starts_with("external.arg.") && port_value(n, port + ".size") == kMaxVariableText + 1;
            if (v.is_rdata != text_arg) {
                refuse(n.id.raw, "SCR.IMPORT.PARAMETER", node_name(n.id) + " (FLOW_CALLEXTERNAL) " +
                                     (text_arg ? "passes a text without its bytes on '" : "holds pooled bytes on '") + port + "'.");
                return false;
            }
            if (text_arg) {
                const std::size_t k = std::strtoul(port.c_str() + 13, nullptr, 10);
                const auto bytes = in.literal_pool.find(v.bits);
                if (k >= arg_ports.size() || bytes == in.literal_pool.end() || bytes->second.size() > kMaxVariableText ||
                    std::find(bytes->second.begin(), bytes->second.end(), u8{0}) != bytes->second.end()) {
                    refuse(n.id.raw, "SCR.IMPORT.PARAMETER", node_name(n.id) + " (FLOW_CALLEXTERNAL) passes '" + port + "', which is not a text of at most 63 characters.");
                    return false;
                }
                Literal lit{PinType::FixedText, 0, std::string(bytes->second.begin(), bytes->second.end())};
                lit.empty_text = lit.text.empty();
                g.literals[arg_ports[k]] = std::move(lit);
                continue;
            }
            if (port == "external.function") g.literals["function"] = Literal{PinType::Symbol, v.bits, {}};
            else if (port == "external.wait") g.literals["wait"] = Literal{PinType::Bool, v.bits != 0 ? 1u : 0u, {}};
            else if (port == "external.target") g.literals["target"] = Literal{PinType::Int, v.bits, {}};
            else if (port == "external.flag" && !lift_kind_off("import_external_target_read")) g.literals["flag"] = Literal{PinType::Bool, v.bits != 0 ? 1u : 0u, {}};
            else if (port == "external.actor") g.literals["actor"] = Literal{PinType::Actor, v.bits, {}, false, v.bits == kMissingActor};
            else if (port == "external.actor.nodefparam") g.literals["actor.nodefparam"] = Literal{PinType::Int, v.bits, {}};
            else if (port == "external.actor.fparam") g.literals["actor.fparam"] = Literal{PinType::Int, v.bits, {}};
            else if (port == "external.count" || port == "external.out.count" || port.ends_with(".name") || port.ends_with(".size") || port.ends_with(".expression")) continue;
            else if (port.starts_with("external.arg.") && port.ends_with(".components")) {
                // a vector argument by component; the mark keeps its kind
                const std::size_t k = std::strtoul(port.c_str() + 13, nullptr, 10);
                const VarKind kind = static_cast<VarKind>(v.bits);
                const std::string input = detail::vector_param_input(k, kind);
                if (k >= arg_ports.size() || input.empty()) {
                    refuse(n.id.raw, "SCR.IMPORT.PARAMETER", node_name(n.id) + " (FLOW_CALLEXTERNAL) computes '" + port + "', which is not a vector argument.");
                    return false;
                }
                g.literals[arg_ports[k] + ".vector"] = Literal{PinType::Int, v.bits, {}};
                for (const char axis : vector_components(kind)) component_inputs[input + "." + axis] = arg_ports[k] + "." + axis;
            } else if (port.starts_with("external.arg.")) {
                const std::size_t k = std::strtoul(port.c_str() + 13, nullptr, 10);
                const auto size = port_value(n, port + ".size");
                const PinType type = size == 1u ? PinType::Bool : size == 8u ? PinType::Symbol : PinType::Int;
                if (k >= arg_ports.size() || !(size == 1u || size == 4u || size == 8u)) {
                    refuse(n.id.raw, "SCR.IMPORT.PARAMETER", node_name(n.id) + " (FLOW_CALLEXTERNAL) sets '" + port + "', which is not an argument.");
                    return false;
                }
                g.literals[arg_ports[k]] = Literal{type, v.bits, {}};
            } else {
                refuse(n.id.raw, "SCR.IMPORT.PARAMETER", node_name(n.id) + " (FLOW_CALLEXTERNAL) sets '" + port + "', which Call External Function does not carry.");
                return false;
            }
        }
        std::vector<bool> wired(arg_ports.size());
        // Stock's params input of a computed argument against the type its accessor returns. A flag argument
        // comes in on `params_<k>_flagvalue` with a bool's type code; the `.flag` mark keeps that input.
        const auto takes = [&](std::size_t k, const detail::ExternalParamKind& input, const detail::ExternalParamKind& kind) {
            if (input.word != kind.word && (lift_kind_off("import_external_flag_arg") || !detail::carries_type_code(input, kind.type_code))) return false;
            if (input.word != kind.word) g.literals[arg_ports[k] + ".flag"] = Literal{PinType::Bool, 1, {}};
            return true;
        };
        // A computed value on a bodiless node that nothing consumes is what stock's accessor inlined in
        // 91671f1e and 9ec2d006 while the lift named only a variable it reads; the read alone is not that accessor.
        const bool orphan_value = std::any_of(in.expression_roots.begin(), in.expression_roots.end(), [&](const ExpressionRoot& r) {
            return std::any_of(in.nodes.begin(), in.nodes.end(), [&](const NodeInstance& x) { return x.id == r.dst.node && x.type_class == "FLOW_NOBODY"; });
        });
        // A target held in a symbol variable: the lift also names that read on the node's `component`, which
        // FLOW_CALLEXTERNAL's code never reads; the editor keeps the one read on 'target'.
        const VariablePortEdge* target_read = nullptr;
        for (const VariablePortEdge& r : in.variable_port_edges) {
            if (r.dst.node == n.id && r.dst.port == "external.target" && !lift_kind_off("import_external_target_read")) target_read = &r;
        }
        for (const VariablePortEdge& r : in.variable_port_edges) {
            if (r.dst.node != n.id || (r.dst.port.starts_with("listen.") && listener_entries.count(n.id.raw))) continue;
            const std::string* var = variable_of(r.referent);
            if (target_read != nullptr && var != nullptr && variable_of(target_read->referent) == var) {
                if (&r == target_read) result.graph.reads.push_back({*var, g.id, "target"});
                if (&r == target_read || r.dst.port == "component") continue;
            }
            // an argument the call's own accessor reads from a variable: the read, marked `.accessor`, lowers back
            // onto stock's params input
            if (const auto input = detail::parse_external_param_input(r.dst.port); input && var != nullptr && !orphan_value && !lift_kind_off("import_external_arg_read")) {
                const std::size_t k = input->first;
                const auto code = port_value(n, "external.arg." + std::to_string(k) + ".expression");
                const detail::ExternalParamKind* kind = code ? detail::external_param_kind(static_cast<int>(*code)) : nullptr;
                const auto v = std::find_if(result.graph.variables.begin(), result.graph.variables.end(), [&](const GraphVariable& x) { return x.name == *var; });
                if (k < arg_ports.size() && !wired[k] && kind != nullptr && v != result.graph.variables.end() &&
                    variable_type_code(v->kind) == kind->type_code && takes(k, *input->second, *kind)) {
                    result.graph.reads.push_back({*var, g.id, arg_ports[k]});
                    g.literals[arg_ports[k] + ".accessor"] = Literal{PinType::Bool, 1, {}};
                    wired[k] = true;
                    continue;
                }
            }
            if (constexpr std::string_view out = "external.out."; r.dst.port.starts_with(out)) {
                std::size_t output = out_ports.size();
                const char* digits = r.dst.port.data() + out.size();
                const char* end = r.dst.port.data() + r.dst.port.size();
                if (var == nullptr || std::from_chars(digits, end, output).ptr != end || output >= out_ports.size() || output_read[output]) {
                    refuse(n.id.raw, "SCR.IMPORT.VARIABLE", node_name(n.id) + " copies an output into '" + r.referent.name + "' on '" + r.dst.port +
                                                                "', which Call External Function cannot show.");
                    return false;
                }
                output_read[output] = true;
                result.graph.reads.push_back({*var, g.id, out_ports[output]});
                continue;
            }
            const std::size_t k = r.dst.port.starts_with("external.arg.") ? std::strtoul(r.dst.port.c_str() + 13, nullptr, 10) : arg_ports.size();
            const bool actor = r.dst.port == "external.actor";
            if (var == nullptr || (!actor && k >= arg_ports.size())) {
                refuse(n.id.raw, "SCR.IMPORT.VARIABLE", node_name(n.id) + " reads '" + r.referent.name + "' on '" + r.dst.port +
                                                            "', which Call External Function cannot show.");
                return false;
            }
            result.graph.reads.push_back({*var, g.id, actor ? std::string("actor") : arg_ports[k]});
        }
        // an argument the call's own accessor computes: a wire into stock's params input
        bool actor_wired = false;
        for (const DataEdge& d : in.data_edges) {
            if (d.dst.node != n.id) continue;
            // the actor its own accessor computes from another node's output
            if (d.dst.port == "actor" && port_value(n, "external.actor.expression") == 1u) {
                const auto src = editor_ids.find(d.src.node.raw);
                if (actor_wired || var_refs.count(d.src.node.raw) || src == editor_ids.end() || raw_nodes.count(d.src.node.raw)) {
                    refuse(n.id.raw, "SCR.IMPORT.WIRE", node_name(n.id) + " takes its actor from " + node_name(d.src.node) + ", which is not an editor node.");
                    return false;
                }
                actor_wired = true;
                result.graph.data.push_back({src->second, source_port(d), g.id, "actor"});
                continue;
            }
            const auto input = detail::parse_external_param_input(d.dst.port);
            const auto code = input ? port_value(n, "external.arg." + std::to_string(input->first) + ".expression") : std::nullopt;
            const detail::ExternalParamKind* kind = code ? detail::external_param_kind(static_cast<int>(*code)) : nullptr;
            if (kind == nullptr || input->first >= arg_ports.size() || wired[input->first] || !takes(input->first, *input->second, *kind)) {
                refuse(n.id.raw, "SCR.IMPORT.WIRE", node_name(n.id) + " -> '" + d.dst.port + "' is not an argument its call computes.");
                return false;
            }
            const auto src = editor_ids.find(d.src.node.raw);
            if (var_refs.count(d.src.node.raw) || src == editor_ids.end() || raw_nodes.count(d.src.node.raw)) {
                refuse(n.id.raw, "SCR.IMPORT.WIRE", node_name(n.id) + " reads " + node_name(d.src.node) + ", which is not an editor node.");
                return false;
            }
            wired[input->first] = true;
            result.graph.data.push_back({src->second, source_port(d), g.id, arg_ports[input->first]});
        }
        // an argument that is the calling function's own parameter: a lone `fparam` leaf on the params input
        std::vector<const ExpressionRoot*> parameter_roots;
        for (const ExpressionRoot& r : in.expression_roots) {
            if (const auto component = r.dst.node == n.id ? component_inputs.extract(r.dst.port) : decltype(component_inputs)::node_type{}; !component.empty()) {
                ExpressionRoot lane = r;
                lane.dst.port = component.mapped();
                if (const std::string why = import_operator_root(g, lane, PinType::Real); !why.empty()) {
                    refuse(n.id.raw, "SCR.IMPORT.OPERATOR", node_name(n.id) + " -> '" + lane.dst.port + "' is computed by an operator chain " + why);
                    return false;
                }
                parameter_roots.push_back(&r);
                continue;
            }
            const auto input = r.dst.node == n.id ? detail::parse_external_param_input(r.dst.port) : std::nullopt;
            const auto code = input ? port_value(n, "external.arg." + std::to_string(input->first) + ".expression") : std::nullopt;
            const detail::ExternalParamKind* kind = code ? detail::external_param_kind(static_cast<int>(*code)) : nullptr;
            if (kind == nullptr || input->first >= arg_ports.size() || wired[input->first] || r.body.size() < 4 || !takes(input->first, *input->second, *kind)) continue;
            const std::string t = r.body.substr(3, 1);
            const std::string prefix = "op:" + t + ";fparam " + t + " ";
            u64 offset{};
            const char* digits = r.body.data() + prefix.size();
            const char* end = r.body.data() + r.body.size();
            static constexpr PinType kPins[] = {PinType::Int, PinType::Real, PinType::Symbol, PinType::SoundSymbol, PinType::Bool, PinType::Text, PinType::FixedText, PinType::Actor, PinType::Vector};
            if (!r.body.starts_with(prefix) || std::from_chars(digits, end, offset).ptr != end || digits == end) {
                // any other chain: its operator nodes feed the argument, and lower() puts it back on the params input
                if (!detail::is_operator_body(r.body) || lift_kind_off("import_external_arg_chain")) continue;
                ExpressionRoot arg = r;
                arg.dst.port = arg_ports[input->first];
                if (const std::string why = import_operator_root(g, arg, kPins[kind->type_code]); !why.empty()) {
                    refuse(n.id.raw, "SCR.IMPORT.OPERATOR", node_name(n.id) + " -> '" + arg.dst.port + "' is computed by an operator chain " + why);
                    return false;
                }
                wired[input->first] = true;
                parameter_roots.push_back(&r);
                continue;
            }
            g.literals[arg_ports[input->first] + ".fparam"] = Literal{kPins[kind->type_code], offset, {}};
            wired[input->first] = true;
            parameter_roots.push_back(&r);
        }
        if (!component_inputs.empty()) {
            refuse(n.id.raw, "SCR.IMPORT.WIRE", node_name(n.id) + " leaves out a component of a vector argument.");
            return false;
        }
        // the actor is the calling function's own actor parameter: the node's actor accessor is that lone leaf
        if (const auto actor_param = port_value(n, "external.actor.fparam")) {
            const std::string actor_leaf = "op:a;fparam a " + std::to_string(*actor_param);
            for (const ExpressionRoot& r : in.expression_roots) {
                if (r.dst.node == n.id && r.dst.port == "actor" && r.body == actor_leaf) parameter_roots.push_back(&r);
            }
        }
        // the actor is the node a symbol variable names, which the call reads itself: the accessor nothing calls
        // makes the same actor of that variable
        for (const VariablePortEdge& read : in.variable_port_edges) {
            if (read.dst.node != n.id || read.dst.port != "external.actor" || lift_kind_off("import_external_actor_variable")) continue;
            const std::string named = "op:a;q ffffffffffffffff;i ffffffff;i 0000ffff;var " + read.referent.name + ";actor #0 #1 #2 #3";
            for (const ExpressionRoot& r : in.expression_roots) {
                if (r.dst.node == n.id && r.dst.port == "actor" && r.body == named) parameter_roots.push_back(&r);
            }
        }
        if (port_value(n, "external.actor.expression") && !actor_wired) {
            refuse(n.id.raw, "SCR.IMPORT.WIRE", node_name(n.id) + " computes its actor by a chain the editor cannot show.");
            return false;
        }
        if (std::find(output_read.begin(), output_read.end(), false) != output_read.end()) {
            refuse(n.id.raw, "SCR.IMPORT.VARIABLE", node_name(n.id) + " (FLOW_CALLEXTERNAL) has an output that is copied into no variable.");
            return false;
        }
        for (std::size_t k = 0; k < arg_ports.size(); ++k) {
            if (!wired[k] && port_value(n, "external.arg." + std::to_string(k) + ".expression")) {
                refuse(n.id.raw, "SCR.IMPORT.WIRE", node_name(n.id) + " computes argument " + std::to_string(k) + " by a chain the editor cannot show.");
                return false;
            }
        }
        const bool computed = std::any_of(in.expression_roots.begin(), in.expression_roots.end(), [&](const ExpressionRoot& r) {
                                  return r.dst.node == n.id && std::find(parameter_roots.begin(), parameter_roots.end(), &r) == parameter_roots.end();
                              }) ||
                              std::any_of(in.derived_bindings.begin(), in.derived_bindings.end(), [&](const DerivedBinding& d) { return d.dst.node == n.id; });
        if (computed) {
            refuse(n.id.raw, "SCR.IMPORT.WIRE", node_name(n.id) + " passes an argument computed by an operator chain, which an external call cannot take.");
            return false;
        }
        return true;
    }

    // A call's arguments are its parameter ports: a constant, a variable, or (".fparam") the byte
    // offset of the caller's own parameter it copies.
    bool import_call(const NodeInstance& n, GraphNode& g) {
        const auto callee = port_value(n, "call.function");
        const auto fn = std::find_if(result.graph.functions.begin(), result.graph.functions.end(),
                                     [&](const GraphFunction& f) { return callee && f.hash == *callee; });
        if (fn == result.graph.functions.end()) {
            refuse(n.id.raw, "SCR.IMPORT.FUNCTION", node_name(n.id) + " calls a function that was not imported.");
            return false;
        }
        const auto param_of = [&](std::string_view port) -> const FunctionParamDecl* {
            for (const FunctionParamDecl& p : fn->params) {
                if (port == argument_port(p.hash)) return &p;
            }
            return nullptr;
        };
        g.type = std::string(kCallFunctionType);
        g.variable = fn->name;
        // parameter index -> the kind its params accessor computes, from `arg.<hash>.expression`
        std::map<std::size_t, const detail::ExternalParamKind*> computed_args;
        std::map<std::string, std::string> component_inputs;   // stock's params input of a computed component -> the argument's port
        for (const auto& [port, v] : n.port_values) {
            if (port == "call.function") continue;
            if (port.starts_with("out.") && port.ends_with(".fparam") && !lift_kind_off("call_output_param")) {
                // the output the function this call sits in returns as its own once the call returns
                const auto out = std::find_if(fn->params.begin(), fn->params.end(), [&](const FunctionParamDecl& p) {
                    return "out" + argument_port(p.hash).substr(3) + ".fparam" == port;
                });
                const auto scalar = out == fn->params.end() ? std::end(kScalarFunctionOutputs)
                                                            : std::find_if(std::begin(kScalarFunctionOutputs), std::end(kScalarFunctionOutputs),
                                                                           [&](const ScalarFunctionOutput& s) { return s.op_type == kind_char(out->kind); });
                const auto vector = out == fn->params.end() || out->kind == VarKind::Real4
                                        ? std::end(kVectorFunctionOutputs)
                                        : std::find_if(std::begin(kVectorFunctionOutputs), std::end(kVectorFunctionOutputs),
                                                       [&](const VectorFunctionOutput& o) { return o.kind == out->kind; });
                if (vector != std::end(kVectorFunctionOutputs) && !v.is_rdata &&
                    !lift_kind_off(out->kind == VarKind::Real2 ? "call_output_real2" : "call_output_real3")) {
                    returned_outputs.push_back({g.id, out->name, vector->node_type, v.bits});
                    continue;
                }
                if (out != fn->params.end() && out->kind == VarKind::String && !v.is_rdata && !lift_kind_off("call_output_text")) {
                    returned_outputs.push_back({g.id, out->name, kSetFunctionOutputType, v.bits});
                    continue;
                }
                if (v.is_rdata || scalar == std::end(kScalarFunctionOutputs)) {
                    refuse(n.id.raw, "SCR.IMPORT.PARAMETER", node_name(n.id) + " (FLOW_CALLFUNCTION) returns '" + port +
                                                                 "', which is not a number, flag, symbol, vector or text output of '" + fn->name + "'.");
                    return false;
                }
                returned_outputs.push_back({g.id, out->name, scalar->node_type, v.bits});
                continue;
            }
            if (port.ends_with(".expression")) {
                const FunctionParamDecl* p = param_of(std::string_view(port).substr(0, port.size() - 11));
                const detail::ExternalParamKind* kind = detail::external_param_kind(static_cast<int>(v.bits));
                const detail::ExternalParamKind* own = p ? detail::param_kind(p->kind) : nullptr;
                if (kind == nullptr || own == nullptr || v.is_rdata || std::string_view(detail::member_type(own->type_code)) != detail::member_type(kind->type_code)) {
                    refuse(n.id.raw, "SCR.IMPORT.PARAMETER", node_name(n.id) + " (FLOW_CALLFUNCTION) computes '" + port + "', which no argument of '" +
                                                                 fn->name + "' can take.");
                    return false;
                }
                computed_args[static_cast<std::size_t>(p - fn->params.data())] = own;
                continue;
            }
            if (port.ends_with(".components")) {
                // a vector argument computed by component: each comes in on `params_<k>_<kind>value.<axis>`
                const FunctionParamDecl* p = param_of(std::string_view(port).substr(0, port.size() - 11));
                const std::string input = p ? detail::vector_param_input(static_cast<std::size_t>(p - fn->params.data()), p->kind) : std::string();
                if (input.empty()) {
                    refuse(n.id.raw, "SCR.IMPORT.PARAMETER", node_name(n.id) + " (FLOW_CALLFUNCTION) computes '" + port + "', which no vector argument of '" +
                                                                 fn->name + "' can take.");
                    return false;
                }
                for (const char axis : vector_components(p->kind)) component_inputs[input + "." + axis] = p->name + "." + axis;
                if (v.bits == detail::kSeparateDivides) g.literals[p->name + ".separate"] = Literal{PinType::Bool, 1, {}};
                continue;
            }
            // one component of a constant vector argument, the float's bits (`arg.<hash>.x`)
            if (const std::size_t dot = port.size() - 2; port.size() > 2 && port[dot] == '.') {
                const FunctionParamDecl* p = param_of(std::string_view(port).substr(0, dot));
                if (p != nullptr && !v.is_rdata && vector_components(p->kind).find(port.back()) != std::string_view::npos) {
                    g.literals[p->name + port.substr(dot)] = Literal{PinType::Real, v.bits, {}};
                    continue;
                }
            }
            const bool from_caller = port.ends_with(".fparam");
            // an actor variable's nodeid passed as the argument; the variable arrives as the port's read
            const bool nodeid = port.ends_with(".nodeid");
            const FunctionParamDecl* p = param_of(from_caller || nodeid ? std::string_view(port).substr(0, port.size() - 7) : std::string_view(port));
            const auto type = p ? argument_type(p->kind) : std::nullopt;
            if (nodeid && p != nullptr && !v.is_rdata && v.bits == 1) {
                g.literals[p->name + ".nodeid"] = Literal{PinType::Int, 1, {}};
                continue;
            }
            if (v.is_rdata && p != nullptr && !nodeid && !from_caller && p->kind == VarKind::String) {
                const auto bytes = in.literal_pool.find(v.bits);
                if (bytes == in.literal_pool.end() || bytes->second.size() > kMaxVariableText ||
                    std::find(bytes->second.begin(), bytes->second.end(), u8{0}) != bytes->second.end()) {
                    refuse(n.id.raw, "SCR.IMPORT.PARAMETER", node_name(n.id) + " (FLOW_CALLFUNCTION) passes '" + port + "', which is not a text of at most 63 characters.");
                    return false;
                }
                Literal lit{PinType::FixedText, 0, std::string(bytes->second.begin(), bytes->second.end())};
                lit.empty_text = lit.text.empty();
                g.literals[p->name] = std::move(lit);
                continue;
            }
            if (v.is_rdata || p == nullptr || nodeid || (!from_caller && !type)) {
                refuse(n.id.raw, "SCR.IMPORT.PARAMETER", node_name(n.id) + " (FLOW_CALLFUNCTION) sets '" + port + "', which no argument of '" +
                                                             fn->name + "' carries.");
                return false;
            }
            if (from_caller) g.literals[p->name + ".fparam"] = Literal{PinType::Int, v.bits, {}};
            else g.literals[p->name] = Literal{*type, v.bits, {}};
        }
        // The accessor lift sees a variable argument again as `params_<k>_...`; it is the same store.
        const auto same_argument = [&](const VariablePortEdge& r) {
            if (!r.dst.port.starts_with("params_")) return false;
            const std::size_t k = std::strtoul(r.dst.port.c_str() + 7, nullptr, 10);
            if (k >= fn->params.size()) return false;
            const std::string arg = argument_port(fn->params[k].hash);
            return std::any_of(in.variable_port_edges.begin(), in.variable_port_edges.end(), [&](const VariablePortEdge& o) {
                return o.dst.node == n.id && o.dst.port == arg && o.referent == r.referent;
            });
        };
        for (const VariablePortEdge& r : in.variable_port_edges) {
            if (r.dst.node != n.id || same_argument(r)) continue;
            if (moves_to_on_event(n, r, "import_call_listener")) continue;
            if (r.dst.port.starts_with("out.") && !lift_kind_off("call_output_store")) {
                // the output the call copies into a variable once it returns: a Set Variable on its output pin
                const auto out = std::find_if(fn->params.begin(), fn->params.end(),
                                              [&](const FunctionParamDecl& p) { return "out" + argument_port(p.hash).substr(3) == r.dst.port; });
                const std::string* var = variable_of(r.referent);
                const GraphVariable* gv = var ? graph_variable(*var) : nullptr;
                if (out == fn->params.end() || gv == nullptr || gv->kind != out->kind) {
                    refuse(n.id.raw, "SCR.IMPORT.VARIABLE", node_name(n.id) + " stores '" + r.dst.port + "' in '" + r.referent.name +
                                                                "', which is not an output of '" + fn->name + "' and a variable of its kind.");
                    return false;
                }
                stored_outputs.push_back({g.id, out->name, *var});
                continue;
            }
            const FunctionParamDecl* p = param_of(r.dst.port);
            const std::string* var = variable_of(r.referent);
            if (p == nullptr || var == nullptr) {
                refuse(n.id.raw, "SCR.IMPORT.VARIABLE", node_name(n.id) + " passes '" + r.referent.name + "' to '" + r.dst.port +
                                                            "', which is not an imported variable and argument.");
                return false;
            }
            result.graph.reads.push_back({*var, g.id, p->name});
        }
        // a computed argument is a wire (or operator chain) into the parameter's port; stock's
        // accessor on `params_<k>_<kind>value` evaluates it
        const auto computed_input = [&](const PortRef& dst) -> const FunctionParamDecl* {
            const auto input = detail::parse_external_param_input(dst.port);
            const auto kind = input ? computed_args.find(input->first) : computed_args.end();
            if (kind == computed_args.end() || kind->second->word != input->second->word) return nullptr;
            return &fn->params[input->first];
        };
        std::set<std::size_t> wired;
        for (const DataEdge& d : in.data_edges) {
            if (d.dst.node != n.id) continue;
            const FunctionParamDecl* p = computed_input(d.dst);
            if (p == nullptr || !wired.insert(static_cast<std::size_t>(p - fn->params.data())).second) {
                refuse(n.id.raw, "SCR.IMPORT.WIRE", node_name(n.id) + " -> '" + d.dst.port + "' is not an argument its call computes.");
                return false;
            }
            const auto src = editor_ids.find(d.src.node.raw);
            if (var_refs.count(d.src.node.raw) || src == editor_ids.end() || raw_nodes.count(d.src.node.raw)) {
                refuse(n.id.raw, "SCR.IMPORT.WIRE", node_name(n.id) + " reads " + node_name(d.src.node) + ", which is not an editor node.");
                return false;
            }
            result.graph.data.push_back({src->second, source_port(d), g.id, p->name});
        }
        for (const ExpressionRoot& lifted : in.expression_roots) {
            if (lifted.dst.node != n.id) continue;
            if (const auto component = component_inputs.extract(lifted.dst.port); !component.empty()) {
                ExpressionRoot r = lifted;
                r.dst.port = component.mapped();
                if (const std::string why = import_operator_root(g, r, PinType::Real); !why.empty()) {
                    refuse(n.id.raw, "SCR.IMPORT.OPERATOR", node_name(n.id) + " -> '" + r.dst.port + "' is computed by an operator chain " + why);
                    return false;
                }
                continue;
            }
            const FunctionParamDecl* p = computed_input(lifted.dst);
            if (p == nullptr || !wired.insert(static_cast<std::size_t>(p - fn->params.data())).second) {
                refuse(n.id.raw, "SCR.IMPORT.WIRE", node_name(n.id) + " -> '" + lifted.dst.port + "' is not an argument its call computes.");
                return false;
            }
            ExpressionRoot r = lifted;
            r.dst.port = p->name;
            if (const std::string why = import_operator_root(g, r); !why.empty()) {
                refuse(n.id.raw, "SCR.IMPORT.OPERATOR", node_name(n.id) + " -> '" + p->name + "' is computed by an operator chain " + why);
                return false;
            }
        }
        if (wired.size() != computed_args.size() || !component_inputs.empty()) {
            refuse(n.id.raw, "SCR.IMPORT.WIRE", node_name(n.id) + " computes an argument by a chain the editor cannot show.");
            return false;
        }
        if (std::any_of(in.derived_bindings.begin(), in.derived_bindings.end(), [&](const DerivedBinding& d) { return d.dst.node == n.id; })) {
            refuse(n.id.raw, "SCR.IMPORT.WIRE", node_name(n.id) + " passes an argument assembled from several values, which a call cannot take.");
            return false;
        }
        return true;
    }

    const std::string* variable_of(const ReferentRef& r) {
        const auto it = var_names.find(r.name);
        return it == var_names.end() ? nullptr : &it->second;
    }

    bool has_port_value(const NodeInstance& n, std::string_view port) const {
        return std::any_of(n.port_values.begin(), n.port_values.end(), [&](const auto& p) { return p.first == port; });
    }
    std::optional<u64> port_value(const NodeInstance& n, std::string_view port) const {
        for (const auto& [name, v] : n.port_values) {
            if (name == port && !v.is_rdata) return v.bits;
        }
        return std::nullopt;
    }
    // Every parameter a lowered intrinsic would not write is a behaviour the import would drop.
    // A lifted FLOW_CUSTOMSTEP: its lines' settings and set values as literals, what feeds them as wires and reads.
    bool import_custom_step(const NodeInstance& n, GraphNode& g) {
        g.type = std::string(kCustomStepType);
        const auto refuse_line = [&](const std::string& port) {
            refuse(n.id.raw, "SCR.IMPORT.PARAMETER", node_name(n.id) + " (Custom Step) has '" + port + "', which no line of a step takes.");
            return false;
        };
        for (const auto& [port, v] : n.port_values) {
            const auto at = parse_step_line_port(port);
            if (!at) return refuse_line(port);
            if (is_step_line_setting(at->field)) {
                if (v.is_rdata) return refuse_line(port);
                g.literals[port] = Literal{at->field == "target" ? PinType::Symbol : PinType::Int, v.bits, {}};
                continue;
            }
            const bool part = at->field.size() > 2 && at->field[at->field.size() - 2] == '.';
            const std::optional<u64> kind = port_value(n, port + ".type").has_value() ? port_value(n, port + ".type")
                                          : at->field == "value" ? port_value(n, step_line_port(at->line, "type")) : std::nullopt;
            const std::optional<PinType> pin = part ? std::optional{PinType::Real}
                                             : at->field == "actor" || kind == static_cast<u64>(VarKind::Actor) ? std::optional{PinType::Actor}
                                             : kind == static_cast<u64>(VarKind::String) ? std::optional{PinType::FixedText}
                                             : kind ? argument_type(static_cast<VarKind>(*kind)) : std::nullopt;
            if (!pin) return refuse_line(port);
            if (v.is_rdata) {
                const auto text = in.literal_pool.find(v.bits);
                if (*pin != PinType::FixedText || text == in.literal_pool.end()) return refuse_line(port);
                g.literals[port] = Literal{*pin, 0, std::string(text->second.begin(), text->second.end()), text->second.empty()};
            } else {
                g.literals[port] = *pin == PinType::Actor ? actor_literal(v.bits) : Literal{*pin, v.bits, {}};
            }
        }
        for (const ExecutionEdge& t : in.execution_edges) {
            if (t.from != n.id || !t.pin.has_ordinal || !t.pin.has_name_hash) continue;
            const bool known = std::any_of(g.exits.begin(), g.exits.end(), [&](const CatalogExit& x) { return x.ordinal == t.pin.ordinal; });
            if (!known) g.exits.push_back({t.pin.ordinal, t.pin.name_hash});
        }
        std::sort(g.exits.begin(), g.exits.end(), [](const CatalogExit& a, const CatalogExit& b) { return a.ordinal < b.ordinal; });
        const std::size_t before = result.refusals.size();
        for (const VariablePortEdge& r : in.variable_port_edges) {
            if (r.dst.node != n.id) continue;
            const std::string* var = parse_step_line_port(r.dst.port) ? variable_of(r.referent) : nullptr;
            if (var == nullptr) return refuse_line(r.dst.port);
            result.graph.reads.push_back({*var, g.id, r.dst.port});
        }
        import_wires(n, g, [](const std::string& port) { return parse_step_line_port(port).has_value(); });
        return result.refusals.size() == before;
    }

    // A lifted FLOW_SWITCH as a Switch: its case table as literals, its variable read on `value`.
    bool import_switch(const NodeInstance& n, GraphNode& g) {
        const std::optional<u64> count = port_value(n, "switch.count");
        const std::optional<u64> fallback = port_value(n, "switch.default");
        const bool on_accessor = port_value(n, "value.expression") == 1u;
        if (!count || !fallback || *count == 0 || n.port_values.size() != 2 + 2 * *count + (on_accessor ? 1 : 0)) {
            refuse(n.id.raw, "SCR.IMPORT.PARAMETER", node_name(n.id) + " (FLOW_SWITCH) is not a whole case table.");
            return false;
        }
        g.type = std::string(kSwitchType);
        g.literals["default"] = Literal{PinType::Symbol, *fallback, {}};
        for (u64 i = 0; i < *count; ++i) {
            const std::optional<u64> key = port_value(n, "switch.key." + std::to_string(i));
            const std::optional<u64> pin = port_value(n, "switch.pin." + std::to_string(i));
            if (!key || !pin) {
                refuse(n.id.raw, "SCR.IMPORT.PARAMETER", node_name(n.id) + " (FLOW_SWITCH) lacks case " + std::to_string(i) + ".");
                return false;
            }
            g.literals[switch_case_port(i, "key")] = Literal{PinType::Symbol, *key, {}};
            g.literals[switch_case_port(i, "pin")] = Literal{PinType::Symbol, *pin, {}};
        }
        // Its exits are its own pins: those it routes keep the lifted ordinal, the rest (the thread ends
        // there) take the next free one.
        std::set<u64> pins{*fallback};
        for (u64 i = 0; i < *count; ++i) pins.insert(*port_value(n, "switch.pin." + std::to_string(i)));
        for (const ExecutionEdge& t : in.execution_edges) {
            if (t.from != n.id || !t.pin.has_ordinal || !t.pin.has_name_hash || !pins.count(t.pin.name_hash)) continue;
            const bool known = std::any_of(g.exits.begin(), g.exits.end(), [&](const CatalogExit& x) {
                return x.ordinal == t.pin.ordinal || x.name_hash == t.pin.name_hash;
            });
            if (!known) g.exits.push_back({t.pin.ordinal, t.pin.name_hash});
        }
        u32 next = 0;
        for (const CatalogExit& x : g.exits) next = std::max(next, x.ordinal + 1);
        for (const u64 pin : pins) {
            if (std::none_of(g.exits.begin(), g.exits.end(), [&](const CatalogExit& x) { return x.name_hash == pin; })) g.exits.push_back({next++, pin});
        }
        std::sort(g.exits.begin(), g.exits.end(), [](const CatalogExit& a, const CatalogExit& b) { return a.ordinal < b.ordinal; });
        if (on_accessor) {
            // the accessor's source wired into `condition` is the Switch's `value`
            const std::size_t before = result.graph.data.size();
            import_wires(n, g, [](const std::string& port) { return port == "condition"; });
            for (std::size_t i = before; i < result.graph.data.size(); ++i) {
                if (result.graph.data[i].to == g.id && result.graph.data[i].in_port == "condition") result.graph.data[i].in_port = "value";
            }
        }
        // The data lift names the switched member by the stock class's `condition` port, the flow facts by
        // `value`, which codegen reads: one variable on both is one read.
        const auto on_value = [&](const VariablePortEdge& r) {
            return std::any_of(in.variable_port_edges.begin(), in.variable_port_edges.end(), [&](const VariablePortEdge& o) {
                return o.dst.node == n.id && o.dst.port == "value" && o.referent == r.referent;
            });
        };
        for (const VariablePortEdge& r : in.variable_port_edges) {
            if (r.dst.node != n.id || (r.dst.port == "condition" && on_value(r)) || moves_to_on_event(n, r, "import_switch_listener")) continue;
            const std::string* var = r.dst.port == "value" ? variable_of(r.referent) : nullptr;
            if (var == nullptr) {
                refuse(n.id.raw, "SCR.IMPORT.VARIABLE", node_name(n.id) + " reads '" + r.referent.name + "' on '" + r.dst.port +
                                                          "', which Switch cannot show.");
                return false;
            }
            result.graph.reads.push_back({*var, g.id, "value"});
        }
        return true;
    }

    // The engine never evaluates a bodiless node, but stock still wires values into some. The Pass Through keeps
    // each wire, operator chain and variable read on an input of that name, so the graph shows them and lowers them
    // back; a constant has no type to hold it by, so it is refused.
    bool hold_inputs(const NodeInstance& n, GraphNode& g) {
        if (lift_kind_off("import_nobody_inputs")) return true;
        const auto first_into = [&](const auto& rows) -> const std::string* {
            const auto r = std::find_if(rows.begin(), rows.end(), [&](const auto& x) { return x.dst.node == n.id; });
            return r == rows.end() ? nullptr : &r->dst.port;
        };
        for (const std::string* port : {first_into(in.literal_bindings), first_into(in.derived_bindings)}) {
            if (port == nullptr) continue;
            refuse(n.id.raw, "SCR.IMPORT.WIRE", node_name(n.id) + " (FLOW_NOBODY) holds a constant on '" + *port + "', which Pass Through keeps only as a wire or a read.");
            return false;
        }
        import_wires(n, g, [](const std::string&) { return true; });
        std::erase_if(g.literals, [](const auto& l) { return l.first.ends_with(".accessor"); });
        for (const VariablePortEdge& r : in.variable_port_edges) {
            if (r.dst.node != n.id || moves_to_on_event(n, r, "import_nobody_listener")) continue;
            const std::string* var = variable_of(r.referent);
            if (var == nullptr) {
                refuse(n.id.raw, "SCR.IMPORT.VARIABLE", node_name(n.id) + " reads '" + r.referent.name + "', which was not imported.");
                continue;
            }
            result.graph.reads.push_back({*var, g.id, r.dst.port});
        }
        if (!g.literals.empty()) {
            refuse(n.id.raw, "SCR.IMPORT.WIRE", node_name(n.id) + " (FLOW_NOBODY) holds a constant on '" + g.literals.begin()->first + "', which Pass Through keeps only as a wire or a read.");
            return false;
        }
        return true;
    }

    // Stock hands an input's constant to the accessor that computes the input; import_operator_root puts it where the
    // accessor uses it (accessor_argument), so the node itself carries none.
    bool only_an_accessor_argument(const NodeInstance& n, std::string_view port) const {
        const auto into = [&](const auto& x) { return x.dst.node == n.id && x.dst.port == port; };
        return !lift_kind_off("import_accessor_argument") &&
               (std::any_of(in.data_edges.begin(), in.data_edges.end(), into) || std::any_of(in.expression_roots.begin(), in.expression_roots.end(), into));
    }
    // The constant of the step's input whose accessor evaluates `into`; nullopt when it is not one constant.
    std::optional<u64> accessor_argument(const PortRef& into, int depth = 0) const {
        const auto n = lifted_by_id.find(into.node.raw);
        if (n == lifted_by_id.end() || depth > 32) return std::nullopt;
        if (n->second->has_execute_body) return port_value(*n->second, into.port);
        std::set<std::optional<u64>> found;
        for (const DataEdge& d : in.data_edges) {
            if (d.src.node == into.node) found.insert(accessor_argument(d.dst, depth + 1));
        }
        const std::string read = "port node_" + hex64(into.node.raw).substr(2) + " ";
        for (const ExpressionRoot& r : in.expression_roots) {
            if (r.body.find(read) != std::string::npos) found.insert(accessor_argument(r.dst, depth + 1));
        }
        return found.size() == 1 ? *found.begin() : std::nullopt;
    }

    bool only_port_values(const NodeInstance& n, std::initializer_list<std::string_view> allowed) {
        return only_port_values(n, std::span<const std::string_view>(allowed.begin(), allowed.size()));
    }
    bool only_port_values(const NodeInstance& n, std::span<const std::string_view> allowed) {
        for (const auto& [name, v] : n.port_values) {
            if (std::find(allowed.begin(), allowed.end(), name) != allowed.end() || only_an_accessor_argument(n, name)) continue;
            refuse(n.id.raw, "SCR.IMPORT.PARAMETER",
                   node_name(n.id) + " (" + n.type_class + ") sets '" + name + "', which no editor node carries yet.");
            return false;
        }
        return true;
    }

    // The PDB's `<CLASS>::<port>_offset` symbols spell a dotted wire name with '_' (animspec.layer ->
    // animspec_layer), so the lift does too; the editor node carries the catalogue's name.
    std::string catalog_port(const std::string& type_class, const std::string& port, bool output) const {
        const auto e = by_class.find(type_class);
        if (e == by_class.end()) return port;
        for (const CatalogPort& p : e->second->ports) {
            if (p.output == output && p.name == port) return port;
        }
        // a lifted name is a member path whose last lane may keep its dot (`effectparams_0_real3value.x`)
        const std::string member = lift_kind_off("import_member_path_lane") ? port : port_member(port);
        for (const CatalogPort& p : e->second->ports) {
            if (p.output == output && port_member(p.name) == member) return p.name;
        }
        return port;
    }
    // A whole vector input (`color`) the catalogue lists only as components. A number variable bound to it is
    // splatted by stock's bind (color.x = var, then color.y and color.z copy it); a real2/real3/real4 variable of
    // the input's width is copied lane by lane, and a wider one gives its leading lanes (676dd8d2's real4 into a
    // 3-lane color: the accessor stores x, y and z and drops w). Either way the variable is read into each component.
    struct ComponentRead {
        std::string port;
        std::string component;   // the variable's lane; empty: the whole number variable
    };
    // An asset element variable bound to an input goes in as its four ids. The lift names the whole input
    // (`stringid`) and each id's own (`stringid_asset_name`), one read of the variable under five names.
    std::vector<ComponentRead> asset_element_reads(const NodeInstance& n, const NodeTypeInfo& e, const std::string& port) const {
        const auto listed = [&](const std::string& name) {
            return std::any_of(e.ports.begin(), e.ports.end(), [&](const CatalogPort& p) { return !p.output && p.name == name && p.type == PinType::Symbol; });
        };
        std::vector<ComponentRead> whole;
        for (const std::string_view part : kAssetElementParts) {
            const std::string own = catalog_port(n.type_class, port, false);
            if (listed(own) && port_member(own).ends_with("_" + port_member(std::string(part)))) return {{own, std::string(part)}};
            const std::string input = catalog_port(n.type_class, port + '.' + std::string(part), false);
            if (listed(input)) whole.push_back({input, std::string(part)});
        }
        return whole.size() == std::size(kAssetElementParts) ? whole : std::vector<ComponentRead>{};
    }
    std::vector<ComponentRead> component_reads(const NodeInstance& n, const NodeTypeInfo& e, const VariablePortEdge& r) const {
        const std::string& name = r.referent.name;
        if (name.starts_with("variable_assetelement_")) return asset_element_reads(n, e, r.dst.port);
        const bool scalar = name.starts_with("variable_real_");
        const std::string_view lanes = name.starts_with("variable_real2_")   ? "xy"
                                       : name.starts_with("variable_real3_") ? "xyz"
                                       : name.starts_with("variable_real4_") ? "xyzw"
                                       // a rotation is four floats, bound lane by lane as a real4 is (teleports' targetrot)
                                       : name.starts_with("variable_rotation_") && !lift_kind_off("bind_rotation_lanes") ? "xyzw"
                                                                             : "";
        if (!scalar && lanes.empty()) return {};
        const std::string base = catalog_port(n.type_class, r.dst.port, false);
        const auto lane = [&](char axis) { return catalog_port(n.type_class, r.dst.port + '.' + axis, false); };
        const auto real_input = [&](const std::string& port) {
            return std::any_of(e.ports.begin(), e.ports.end(), [&](const CatalogPort& p) {
                return !p.output && p.name == port && p.type == PinType::Real;
            });
        };
        const bool listed = std::any_of(e.ports.begin(), e.ports.end(), [&](const CatalogPort& p) { return !p.output && p.name == base; });
        if (listed || !real_input(lane('x')) || !real_input(lane('y'))) return {};
        std::string present;
        for (const char axis : std::string_view("xyzw")) {
            if (real_input(lane(axis))) present += axis;
        }
        std::vector<ComponentRead> reads;
        if (scalar) {
            if (lift_kind_off("import_scalar_splat")) return {};
            for (const char axis : present) reads.push_back({lane(axis), ""});
        } else {
            const bool truncated = present.size() < lanes.size() && lanes.starts_with(present) && !lift_kind_off("vector_var_leading_lanes");
            if ((present != lanes && !truncated) || lift_kind_off("import_vector_lanes")) return {};
            for (const char axis : present) reads.push_back({lane(axis), std::string(1, axis)});
        }
        return reads;
    }
    std::string source_port(const DataEdge& d) const {
        const auto src = lifted_by_id.find(d.src.node.raw);
        return src == lifted_by_id.end() ? d.src.port : catalog_port(src->second->type_class, d.src.port, true);
    }

    // Whether `port` is one part (`p0.x`) of a value node's 2D input.
    static bool real2_part(const NodeTypeInfo& e, std::string_view port) {
        if (!e.is_expression || port.size() < 3 || port[port.size() - 2] != '.' || (port.back() != 'x' && port.back() != 'y')) return false;
        return std::ranges::any_of(e.ports, [&](const CatalogPort& p) {
            return !p.output && p.type == PinType::Real2 && p.name == port.substr(0, port.size() - 2);
        });
    }

    // The node's inputs: literals, variable reads and wires from engine expressions.
    void import_inputs(const NodeInstance& n, GraphNode& g, const NodeTypeInfo& e) {
        std::map<std::string, CatalogPort> real2_parts;   // `p0.x` of a value node's 2D input `p0`
        const auto port_of = [&](const std::string& lifted) -> const CatalogPort* {
            const std::string name = catalog_port(n.type_class, lifted, false);
            for (const CatalogPort& p : e.ports) {
                if (!p.output && p.name == name) return &p;
            }
            if (real2_part(e, name)) return &real2_parts.try_emplace(name, CatalogPort{name, 1, PinType::Real, false}).first->second;
            refuse(n.id.raw, "SCR.IMPORT.PORT", node_name(n.id) + " (" + n.type_class + ") binds '" + name +
                                                    "', which its catalogue entry does not list as an input.");
            return nullptr;
        };
        for (const LiteralBinding& b : in.literal_bindings) {
            if (b.dst.node != n.id) continue;
            const CatalogPort* p = port_of(b.dst.port);
            if (p == nullptr) continue;
            Literal lit{p->type, b.value.bits, {}};
            if (b.value.is_rdata) {
                const auto bytes = in.literal_pool.find(b.value.bits);
                // an actor the compiler kept in its constant table is the 8 bytes of its id (import_actor_table_const)
                const bool actor = p->type == PinType::Actor && !lift_kind_off("import_actor_table_const");
                const std::size_t width = p->type == PinType::Int || p->type == PinType::Real ? 4
                                          : p->type == PinType::Symbol || p->type == PinType::SoundSymbol || p->type == PinType::Real2 || actor ? 8 : 0;
                const bool text = p->type == PinType::Text || p->type == PinType::FixedText;
                const bool short_actor = actor && detail::g_import_mutant == "table-short-actor";
                if (bytes == in.literal_pool.end() || (!text && (width == 0 || (bytes->second.size() < width && !short_actor)))) {
                    refuse(n.id.raw, "SCR.IMPORT.LITERAL", node_name(n.id) + " -> '" + b.dst.port +
                                                               "' holds a constant table value (" + std::string(pin_type_name(p->type)) + ", " +
                                                               (bytes == in.literal_pool.end() ? std::string("not read") : std::to_string(bytes->second.size()) + " bytes") +
                                                               "), which the editor cannot write.");
                    continue;
                }
                lit.bits = 0;
                if (text) {
                    lit.text.assign(bytes->second.begin(), bytes->second.end());
                    while (!lit.text.empty() && lit.text.back() == '\0') lit.text.pop_back();
                    lit.empty_text = lit.text.empty();
                } else {
                    // a number the compiler kept in its constant table: the value is its first `width` bytes
                    for (std::size_t i = 0; i < std::min(width, bytes->second.size()); ++i) lit.bits |= u64{bytes->second[i]} << (8 * i);
                    if (actor) lit = actor_literal(lit.bits);
                }
            } else if (p->type == PinType::Int || p->type == PinType::Real) {
                lit.bits &= 0xFFFFFFFFull;
            } else if (p->type == PinType::Actor && lit.bits == kMissingActor) {
                lit.game_none = true;
            }
            g.literals[p->name] = std::move(lit);
        }
        // a 2D input whose two parts are constants is one constant pair
        for (const auto& [part, port] : real2_parts) {
            const std::string whole = part.substr(0, part.size() - 2);
            const auto x = g.literals.find(whole + ".x"), y = g.literals.find(whole + ".y");
            if (x == g.literals.end() || y == g.literals.end()) continue;
            g.literals[whole] = Literal{PinType::Real2, (x->second.bits & 0xFFFFFFFFull) | y->second.bits << 32, {}};
            g.literals.erase(whole + ".x");
            g.literals.erase(whole + ".y");
        }
        for (const VariablePortEdge& r : in.variable_port_edges) {
            if (r.dst.node != n.id || (r.dst.port.starts_with("listen.") && listener_entries.count(n.id.raw))) continue;
            // `<actor input>.nodeid`: the body rebuilds the actor from the variable's node id alone
            const bool nodeid = r.dst.port.ends_with(".nodeid");
            const std::vector<ComponentRead> splat = nodeid ? std::vector<ComponentRead>{} : component_reads(n, e, r);
            const CatalogPort* p = splat.empty() ? port_of(nodeid ? r.dst.port.substr(0, r.dst.port.size() - 7) : r.dst.port) : nullptr;
            if (p == nullptr && splat.empty()) continue;
            if (nodeid && p->type != PinType::Actor) {
                refuse(n.id.raw, "SCR.IMPORT.PORT", node_name(n.id) + " reads a node id into '" + p->name + "', which is not an actor input.");
                continue;
            }
            const std::string* var = variable_of(r.referent);
            if (var == nullptr) {
                refuse(n.id.raw, "SCR.IMPORT.VARIABLE", node_name(n.id) + " reads '" + r.referent.name + "', which was not imported.");
                continue;
            }
            if (p != nullptr) result.graph.reads.push_back({*var, g.id, nodeid ? p->name + ".nodeid" : p->name});
            for (const ComponentRead& c : splat) {
                VariableRead read{*var, g.id, c.port, c.component};
                if (std::ranges::find(result.graph.reads, read) == result.graph.reads.end()) result.graph.reads.push_back(std::move(read));
            }
        }
        if (g.clip) {
            for (const ExpressionRoot& r : in.expression_roots) {
                if (r.dst.node != n.id) continue;
                const std::optional<TimelineCurve> curve = parse_curve_body(r.body);
                if (!curve) continue;
                const CatalogPort* p = port_of(r.dst.port);
                if (p == nullptr) continue;
                if (p->type != PinType::Real) {
                    refuse(n.id.raw, "SCR.IMPORT.CLIP", node_name(n.id) + " animates '" + r.dst.port + "', which is not a number input.");
                    continue;
                }
                ClipCurve cv{p->name, curve->lo, curve->hi, {}};
                for (const TimelineKey& k : curve->keys) cv.keys.push_back({k.frame, k.value, k.in_frame, k.in_value, k.out_frame, k.out_value});
                g.clip->curves.push_back(std::move(cv));
            }
        }
        import_wires(n, g, [&](const std::string& port) { return port_of(port) != nullptr; });
    }

    // An operator chain rebuilt as editor operator nodes. A stock `op:` body is parsed into steps, each
    // operator step matched against the catalogue's operator templates, and every leaf turned into what
    // DagWriter reads it back from: a literal, a variable read or a wire from an engine expression.
    struct DagStep {
        std::string              op;
        std::vector<std::size_t> operands;
        std::string              leaf;   // a leaf's text after its kind word
    };
    struct OperandFeed {
        enum class Kind : u8 { Literal, Variable, Wire, Operator, Param } kind{};
        u64         bits{};   // Literal: the value; Param: the parameter's byte offset
        std::string text;   // Literal: a text constant
        std::string name;   // Variable: the graph variable; Wire: the source's output port
        std::string component;   // Variable: the vector member read alone, else empty
        PinType     type{};   // Wire: the source port's type
        u32         from{};
        std::size_t step{};
    };
    struct OperatorMatch {
        const NodeTypeInfo*      entry{};
        std::vector<OperandFeed> inputs;   // in port order
    };
    struct DagRebuild {
        std::vector<DagStep> steps;
        std::vector<int>     uses;
        std::map<std::pair<std::size_t, char>, std::optional<OperatorMatch>> matches;
        std::map<std::pair<std::size_t, char>, u32> built;
        std::string why;
    };
    struct PendingRoot {
        u64         consumer{};
        u32         consumer_id{};
        u32         op{};
        std::string port;
        std::string stock;   // the stock body with its variables renamed as lower() names them
        std::set<u32> ops;   // the operator nodes it became
    };
    std::vector<PendingRoot>                 pending_roots;
    std::vector<const NodeTypeInfo*>         operator_entries;   // longest template first
    std::set<std::string, std::less<>>       operator_words;
    std::map<u64, const NodeInstance*>       lifted_by_id;
    std::set<u32>                            taken_ids;
    std::set<u64>                            listener_entries;   // their listen.actor read moves to the On Event
    // gate node -> each (listener node, listener slot) gated by the gate's `shouldexecute` (`listen.*gate.by`)
    std::map<u64, std::vector<std::pair<const NodeInstance*, std::size_t>>> gated_listeners;
    std::map<u64, u64> fork_counts;   // lifted Fork -> the threads stock forks, by pins 1 onwards

    static char pin_char(PinType t) {
        return t == PinType::Real ? 'f' : t == PinType::Int ? 'i' : t == PinType::Bool ? 'b' : t == PinType::Symbol ? 'q' : '\0';
    }
    // the type letter of an operator's own input or result: Select (text) carries fixed text, Select (actor) an actor
    static char operand_char(PinType t) { return t == PinType::FixedText ? 's' : t == PinType::Actor ? 'a' : pin_char(t); }
    static std::optional<PinType> root_pin(char type) {
        for (const PinType t : {PinType::Real, PinType::Int, PinType::Bool, PinType::Symbol, PinType::FixedText, PinType::Actor}) {
            if (operand_char(t) == type) return t;
        }
        return std::nullopt;
    }
    // an `s` leaf's hex bytes as text; false when malformed or longer than a text input holds
    static bool decode_text(std::string_view hex, std::string& out) {
        if (hex.size() % 2 != 0 || hex.size() / 2 > kMaxVariableText) return false;
        out.clear();
        for (std::size_t at = 0; at < hex.size(); at += 2) {
            u8 c{};
            const auto [end, ec] = std::from_chars(hex.data() + at, hex.data() + at + 2, c, 16);
            if (ec != std::errc{} || end != hex.data() + at + 2 || c == 0) return false;
            out.push_back(static_cast<char>(c));
        }
        return true;
    }
    // the type letter of an `fparam` leaf a game node's input can hold: a text parameter is inline, as the input is
    static char param_char(PinType t) {
        return t == PinType::Text || t == PinType::FixedText ? 's' : pin_char(t);
    }
    static char kind_char(VarKind k) {
        return k == VarKind::Real ? 'f' : k == VarKind::Int ? 'i' : k == VarKind::Flag || k == VarKind::Bool ? 'b'
             : k == VarKind::Symbol ? 'q' : k == VarKind::String ? 's' : '\0';
    }
    const GraphVariable* graph_variable(std::string_view name) const {
        const auto v = std::find_if(result.graph.variables.begin(), result.graph.variables.end(),
                                    [&](const GraphVariable& x) { return x.name == name; });
        return v == result.graph.variables.end() ? nullptr : &*v;
    }

    void index_operators() {
        for (const NodeTypeInfo& e : catalog.entries()) {
            // matching unifies from the last step and binds every port but the result, so an entry with neither is no template
            if (e.role != NodeRole::Operator || e.steps.empty() || e.ports.empty()) continue;
            // an alias, identity or multi-output helper row is never a template: the lifted DAG keeps its operator node
            if (!e.module_class.empty() && !catalog.is_helper_template(e.name)) continue;
            operator_entries.push_back(&e);
            for (const std::string& s : e.steps) operator_words.insert(s.substr(0, s.find(' ')));
        }
        // Equal (number) is one node where Not of Not Equal would be two.
        std::stable_sort(operator_entries.begin(), operator_entries.end(),
                         [](const NodeTypeInfo* a, const NodeTypeInfo* b) { return a->steps.size() > b->steps.size(); });
        for (const NodeInstance& n : in.nodes) lifted_by_id.emplace(n.id.raw, &n);
    }

    static std::optional<std::vector<DagStep>> parse_dag(std::string_view body, char& type) {
        if (!body.starts_with("op:")) return std::nullopt;
        std::vector<DagStep> steps;
        std::size_t field = 0;
        for (std::string_view rest = body.substr(3);; ++field) {
            const std::size_t cut = rest.find(';');
            const std::string_view text = rest.substr(0, cut);
            if (field == 0) {
                if (text.size() != 1) return std::nullopt;
                type = text[0];
            } else {
                DagStep s;
                const std::size_t space = text.find(' ');
                s.op = std::string(text.substr(0, space));
                const std::string_view args = space == std::string_view::npos ? std::string_view{} : text.substr(space + 1);
                if (s.op == "port" || s.op == "again" || s.op == "var" || s.op == "f" || s.op == "i" || s.op == "q" || s.op == "s" ||
                    s.op == "fparam" || s.op == "graph" || s.op == "thread" || s.op == "qthread" || s.op == "farg" || s.op == "qarg") {
                    s.leaf = std::string(args);
                } else {
                    for (std::string_view a = args; !a.empty();) {
                        const std::size_t sp = a.find(' ');
                        const std::string_view tok = a.substr(0, sp);
                        std::size_t ref{};
                        if (tok.size() < 2 || tok[0] != '#') return std::nullopt;
                        const auto [end, ec] = std::from_chars(tok.data() + 1, tok.data() + tok.size(), ref);
                        if (ec != std::errc{} || end != tok.data() + tok.size() || ref >= steps.size()) return std::nullopt;
                        s.operands.push_back(ref);
                        a = sp == std::string_view::npos ? std::string_view{} : a.substr(sp + 1);
                    }
                }
                steps.push_back(std::move(s));
            }
            if (cut == std::string_view::npos) break;
            rest.remove_prefix(cut + 1);
        }
        if (steps.empty()) return std::nullopt;
        return steps;
    }

    // A leaf as an operator input, with its type; '\0' and `why` set when no editor input can hold it.
    char leaf_feed(DagRebuild& d, const DagStep& s, OperandFeed& out) {
        const auto parse_bits = [](const std::string& text, u64& bits, std::size_t digits) {
            const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), bits, 16);
            return ec == std::errc{} && end == text.data() + text.size() && text.size() == digits;
        };
        if (s.op == "f" || s.op == "i" || s.op == "q") {
            out.kind = OperandFeed::Kind::Literal;
            if (!parse_bits(s.leaf, out.bits, s.op == "q" ? 16 : 8)) return d.why = "with a malformed constant.", '\0';
            return s.op[0];
        }
        if (s.op == "s") {
            out.kind = OperandFeed::Kind::Literal;
            if (!decode_text(s.leaf, out.text)) return d.why = "with a malformed constant.", '\0';
            return 's';
        }
        if (s.op == "var") {
            const std::size_t dot = s.leaf.find('.');
            const auto name = var_names.find(s.leaf.substr(0, dot));
            const GraphVariable* v = name == var_names.end() ? nullptr : graph_variable(name->second);
            if (v == nullptr) return d.why = "that reads '" + s.leaf + "', which was not imported.", '\0';
            out.kind = OperandFeed::Kind::Variable;
            out.name = v->name;
            if (dot != std::string::npos) {
                out.component = s.leaf.substr(dot + 1);
                if (is_variable_part(v->kind, out.component)) return pin_char(variable_part_type(v->kind));
                return d.why = "that reads '" + s.leaf + "', which is not a component of a real2, real3 or real4 variable.", '\0';
            }
            const char t = v->kind == VarKind::Actor ? 'a' : kind_char(v->kind);
            if (t == '\0') d.why = "that reads the " + std::string(var_kind_name(v->kind)) + " '" + v->name + "', which no operator node takes.";
            return t;
        }
        if (s.op == "port") {
            const std::size_t space = s.leaf.find(' ');
            u64 id{};
            const bool named = s.leaf.starts_with("node_") && space != std::string::npos &&
                               std::from_chars(s.leaf.data() + 5, s.leaf.data() + space, id, 16).ec == std::errc{};
            if (!named) return d.why = "with a malformed node reference.", '\0';
            const std::string member = s.leaf.substr(space + 1);
            const auto src = editor_ids.find(id);
            const auto lifted = lifted_by_id.find(id);
            if (src == editor_ids.end() || raw_nodes.count(id) || lifted == lifted_by_id.end()) {
                return d.why = "that reads " + node_name(NodeId{id}) + ", which is not an editor node.", '\0';
            }
            const auto entry = by_class.find(lifted->second->type_class);
            if (entry == by_class.end() || !entry->second->is_expression) {
                return d.why = "that reads " + node_name(NodeId{id}) + ", which is not an engine expression.", '\0';
            }
            for (const CatalogPort& p : entry->second->ports) {
                if (!p.output || (p.name != member && port_member(p.name) != port_member(member))) continue;
                out.kind = OperandFeed::Kind::Wire;
                out.from = src->second;
                out.name = p.name;
                out.type = p.type;
                const char t = operand_char(p.type);
                if (t == '\0') d.why = "that reads " + entry->second->name + "'s '" + member + "', which no operator node takes.";
                return t;
            }
            return d.why = "that reads '" + member + "' of " + entry->second->name + ", which its catalogue entry does not list.", '\0';
        }
        if (s.op == "fparam") {
            // `fparam <type> <offset>`: the enclosing function's parameter, held on the input by its byte offset
            const std::string_view at = std::string_view(s.leaf).substr(std::min<std::size_t>(2, s.leaf.size()));
            const char t = s.leaf.empty() ? '\0' : s.leaf[0];
            if (s.leaf.size() < 3 || s.leaf[1] != ' ' || std::string_view("fibqsa").find(t) == std::string_view::npos ||
                std::from_chars(at.data(), at.data() + at.size(), out.bits).ptr != at.data() + at.size()) {
                return d.why = "that reads the calling function's parameter " + s.leaf + ", which no operator input holds.", '\0';
            }
            out.kind = OperandFeed::Kind::Param;
            return t;
        }
        static const std::map<std::string, std::string, std::less<>> kNoInput = {{"graph", "the graph clock"}, {"farg", "the accessor's float argument (the input's own literal)"},
                                                                                     {"qarg", "the accessor's 64-bit argument (the input's own literal)"}};
        const auto what = kNoInput.find(s.op);
        d.why = "that reads " + (what == kNoInput.end() ? "`" + s.op + "`" : what->second) + ", which no operator node input holds.";
        return '\0';
    }

    // a leaf only an editor node computes (Graph Seed, Script Is Shutting Down, Thread Start Time, For Loop Index): its one-step
    // template holds it
    static bool is_operator_leaf(const DagStep& s) {
        return s.operands.empty() && (s.op == "thread" || s.op == "qthread" || (s.op == "graph" && (s.leaf == "seed" || s.leaf == "shuttingdown")));
    }

    bool feed_for(DagRebuild& d, std::size_t k, char want, OperandFeed& out) {
        const DagStep& s = d.steps[k];
        if (s.operands.empty()) {
            if (is_operator_leaf(s)) {
                if (!match_operator(d, k, want)) return false;
                out.kind = OperandFeed::Kind::Operator;
                out.step = k;
                return true;
            }
            const char t = leaf_feed(d, s, out);
            if (t == '\0') return false;
            if (t != want) {
                d.why = "whose " + s.op + " " + s.leaf + " is used where an operator wants type " + want + ".";
                return false;
            }
            return true;
        }
        // DagWriter's true/false literal: the grammar has no flag leaf, so it compares integers.
        if (want == 'b' && s.op == "ine" && s.operands.size() == 2) {
            const DagStep& value = d.steps[s.operands[0]];
            const DagStep& zero = d.steps[s.operands[1]];
            if (value.op == "i" && zero.op == "i" && zero.leaf == "00000000" &&
                (value.leaf == "00000000" || value.leaf == "00000001")) {
                out.kind = OperandFeed::Kind::Literal;
                out.bits = value.leaf == "00000001" ? 1 : 0;
                return true;
            }
        }
        if (!match_operator(d, k, want)) return false;
        out.kind = OperandFeed::Kind::Operator;
        out.step = k;
        return true;
    }

    const OperatorMatch* match_operator(DagRebuild& d, std::size_t k, char want) {
        const auto key = std::pair{k, want};
        if (const auto done = d.matches.find(key); done != d.matches.end()) return done->second ? &*done->second : nullptr;
        d.matches[key] = std::nullopt;   // a step cannot feed itself; this also stops a malformed body
        const DagStep& s = d.steps[k];
        if (!operator_words.contains(s.op)) {
            d.why = "that uses `" + s.op + "`, which no editor operator node computes.";
            return nullptr;
        }
        for (const NodeTypeInfo* e : operator_entries) {
            if (e->result != want) continue;
            // stock computes an actor's words once and tests them in several comparisons; each node reads its own copy
            const bool shares_steps = e->steps.front().starts_with("aq0 ");
            std::vector<std::optional<std::size_t>> bound(e->ports.size() - 1);
            const auto unify = [&](const auto& self, std::size_t t, std::size_t at, bool inner) -> bool {
                std::istringstream tokens(e->steps[t]);
                std::string op, operand;
                tokens >> op;
                const DagStep& step = d.steps[at];
                if (op != step.op) return false;
                if (step.operands.empty()) {   // a leaf the template names itself, e.g. `graph gametime`
                    std::string leaf;
                    std::getline(tokens >> std::ws, leaf);
                    return leaf == step.leaf;
                }
                // a step over constants alone (`ine 0 0`, the compiler's false) may be shared: a copy computes the same
                const bool constant = std::ranges::all_of(step.operands, [&](std::size_t ref) {
                    const DagStep& o = d.steps[ref];
                    return o.op == "i" || o.op == "q" || o.op == "f";
                });
                if (inner && d.uses[at] != 1 && !constant && !shares_steps) return false;
                std::size_t i = 0;
                for (; tokens >> operand; ++i) {
                    if (i >= step.operands.size()) return false;
                    const std::size_t ref = step.operands[i];
                    if (operand[0] == '#') {
                        if (!self(self, std::stoul(operand.substr(1)), ref, true)) return false;
                        continue;
                    }
                    std::optional<std::size_t>& slot = bound.at(std::stoul(operand));
                    if (slot && *slot != ref) return false;
                    slot = ref;
                }
                return i == step.operands.size();
            };
            if (!unify(unify, e->steps.size() - 1, k, false)) continue;
            OperatorMatch m{e, {}};
            for (std::size_t i = 0; i < bound.size(); ++i) {
                OperandFeed f;
                if (!bound[i] || !feed_for(d, *bound[i], operand_char(e->ports[i].type), f)) break;
                m.inputs.push_back(std::move(f));
            }
            if (m.inputs.size() != bound.size()) continue;
            d.matches[key] = std::move(m);
            return &*d.matches[key];
        }
        if (d.why.empty()) d.why = "whose `" + s.op + "` matches no editor operator node for its operand types.";
        return nullptr;
    }

    u32 fresh_operator_id(u64 consumer, std::string_view port, std::size_t step) {
        u64 seed = consumer ^ ((step + 1) * 0x9E3779B97F4A7C15ull);
        for (const char ch : port) seed = (seed ^ static_cast<u8>(ch)) * 0x100000001B3ull;
        u32 id = alias32(seed);
        while (id == 0 || taken_ids.count(id)) id = (id + 1) & 0x7FFFFFFFu;
        taken_ids.insert(id);
        return id;
    }

    u32 build_operator(DagRebuild& d, u64 consumer, std::string_view port, std::size_t k, char want) {
        const auto key = std::pair{k, want};
        if (const auto done = d.built.find(key); done != d.built.end()) return done->second;
        const OperatorMatch& m = *d.matches.at(key);
        GraphNode node;
        node.id = fresh_operator_id(consumer, port, k);
        node.type = m.entry->name;
        d.built[key] = node.id;
        for (std::size_t i = 0; i < m.inputs.size(); ++i) {
            const CatalogPort& p = m.entry->ports[i];
            const OperandFeed& f = m.inputs[i];
            switch (f.kind) {
                case OperandFeed::Kind::Literal:
                    node.literals[p.name] = Literal{p.type, f.bits, f.text, p.type == PinType::FixedText && f.text.empty()};
                    break;
                case OperandFeed::Kind::Variable: result.graph.reads.push_back({f.name, node.id, p.name, f.component}); break;
                case OperandFeed::Kind::Wire:     result.graph.data.push_back({f.from, f.name, node.id, p.name}); break;
                case OperandFeed::Kind::Param:    node.literals[p.name + ".fparam"] = Literal{PinType::Int, f.bits, {}}; break;
                case OperandFeed::Kind::Operator:
                    result.graph.data.push_back({build_operator(d, consumer, port, f.step, operand_char(p.type)), "result", node.id, p.name});
                    break;
            }
        }
        imported.insert(node.id);
        result.graph.nodes.push_back(std::move(node));
        return d.built[key];
    }

    std::optional<PinType> input_pin(const GraphNode& g, std::string_view port) const {
        if (g.type == kSetVariableType) {
            const GraphVariable* v = graph_variable(g.variable);
            if (v == nullptr) return std::nullopt;
            if (is_variable_part_port(v->kind, port)) return variable_part_type(v->kind);
            const char t = kind_char(v->kind);
            return t == 'f'   ? PinType::Real
                   : t == 'i' ? PinType::Int
                   : t == 'b' ? PinType::Bool
                   : t == 'q' ? std::optional{PinType::Symbol}
                   // an actor variable set from a chain that picks an actor (Select (actor))
                   : v->kind == VarKind::Actor && !lift_kind_off("op_actor_select") ? std::optional{PinType::Actor}
                                                                                    : std::nullopt;
        }
        if (g.type == kCallFunctionType) {
            // a Call Function's inputs are its function's parameters
            for (const GraphFunction& f : result.graph.functions) {
                if (f.name != g.variable) continue;
                for (const FunctionParamDecl& p : f.params) {
                    if (p.name != port) continue;
                    // a text parameter takes a wire from a node that computes text, as the editor's own call does
                    if (p.kind == VarKind::String && !lift_kind_off("import_call_text_wire")) return PinType::FixedText;
                    // and an actor parameter one from a node that makes an actor (Actor from Id)
                    if (p.kind == VarKind::Actor && !lift_kind_off("import_call_actor_wire")) return PinType::Actor;
                    return argument_type(p.kind);
                }
            }
            return std::nullopt;
        }
        const NodeTypeInfo* e = catalog.find(g.type);
        if (e == nullptr) return std::nullopt;
        if (vector_input_of(*e, port) != nullptr) return PinType::Real;   // one part of a value node's vector input
        if (real2_part(*e, port)) return PinType::Real;
        for (const CatalogPort& p : e->ports) {
            if (!p.output && p.name == port) return p.type;
        }
        return std::nullopt;
    }

    void put_accessor_argument(std::vector<DagStep>& steps, const PortRef& into) const {
        for (DagStep& s : steps) {
            if (s.op != "farg" && s.op != "qarg") continue;
            const std::optional<u64> value = accessor_argument(into);
            if (!value) return;
            const std::string digits = hex64(*value).substr(2);
            const std::size_t width = s.op == "farg" ? 8 : 16;
            const std::string padded = std::string(16 - std::min<std::size_t>(16, digits.size()), '0') + digits;
            s = DagStep{s.op == "farg" ? "f" : "q", {}, padded.substr(16 - width)};
        }
    }

    // The body tests an actor parameter's first word as `fparam q N` and the rest as words of `fparam a N`:
    // the first is the actor's too.
    static void read_words_of_actor_param(std::vector<DagStep>& steps) {
        std::string actor;
        for (const DagStep& s : steps) {
            if (s.op == "fparam" && s.leaf.starts_with("a ")) actor = s.leaf;
        }
        const std::string word = actor.empty() ? actor : "q" + actor.substr(1);
        if (actor.empty() || std::ranges::none_of(steps, [&](const DagStep& s) { return s.op == "fparam" && s.leaf == word; })) return;
        std::set<std::size_t> copies;
        for (std::size_t k = 0; k < steps.size(); ++k) {
            DagStep& s = steps[k];
            for (std::size_t& ref : s.operands) ref = copies.contains(ref) ? 0 : ref + 1;
            if (s.op == "fparam" && s.leaf == actor) copies.insert(k);
            if (s.op == "fparam" && s.leaf == word) s = DagStep{"aq0", {0}, {}};
        }
        steps.insert(steps.begin(), DagStep{"fparam", {}, actor});
    }

    // A body that copies an expression's output whole into an input of the same type: a wire into that input,
    // which codegen evaluates and copies as stock's accessor does.
    std::string import_whole_copy(DagRebuild& d, GraphNode& g, const std::string& port, PinType pin) {
        OperandFeed f;
        leaf_feed(d, d.steps.back(), f);
        if (f.kind != OperandFeed::Kind::Wire) return d.why;
        if (param_char(f.type) != param_char(pin)) {
            return "that copies " + d.steps.back().leaf + ", which is not a " + std::string(pin_type_name(pin)) + " like the input.";
        }
        result.graph.data.push_back({f.from, f.name, g.id, port});
        return {};
    }

    // A body that only passes one value on: the input holds it as a literal, a variable read or a wire.
    std::string import_value_root(DagRebuild& d, GraphNode& g, const std::string& port, PinType pin) {
        const DagStep& leaf = d.steps.back();
        if (g.type == kSetVariableType && port == "value") {
            // stock keeps the accessor for an expression's output and calls it; any other plain copy it inlines
            if (leaf.op == "port" && !lift_kind_off("import_set_variable_wire")) return import_whole_copy(d, g, port, pin);
            return "that only copies a value into a Set Variable, which stores it through no accessor.";
        }
        if (leaf.op == "port" && param_char(pin) == 's') return import_whole_copy(d, g, port, pin);
        const bool condition = (g.type == kBranchType || g.type == kWaitUntilType || g.type == kWhileType) && port == "condition";
        const bool switch_value = g.type == kSwitchType && port == "value" && !lift_kind_off("import_switch_value_fparam");
        const NodeTypeInfo* type = catalog.find(g.type);
        const bool variable_part = g.type == kSetVariableType && port.starts_with("value.");
        const bool call_argument = g.type == kCallFunctionType && !lift_kind_off("import_call_accessor_copy");
        if (leaf.op == "fparam" && (condition || switch_value || variable_part || call_argument ||
                                    (type != nullptr && (type->role == NodeRole::Bind || type->role == NodeRole::SetParam ||
                                                         type->role == NodeRole::SetVariableByName || type->is_expression)))) {
            // the enclosing function's own parameter, carried by its byte offset as a call's argument is
            const char want = condition ? 'b' : pin == PinType::Actor ? 'a' : param_char(pin);
            u64 offset{};
            const std::string_view at = std::string_view(leaf.leaf).substr(leaf.leaf.find(' ') + 1);
            if (want == '\0' || leaf.leaf.size() < 3 || leaf.leaf[0] != want || leaf.leaf[1] != ' ' ||
                std::from_chars(at.data(), at.data() + at.size(), offset).ptr != at.data() + at.size()) {
                return "that reads the calling function's parameter " + leaf.leaf + ", which is not a " +
                       std::string(pin_type_name(condition ? PinType::Bool : pin)) + " like the input.";
            }
            g.literals[port + ".fparam"] = Literal{PinType::Int, offset, {}};
            if (call_argument) mark_accessor(g, port);
            return {};
        }
        OperandFeed f;
        if (!feed_for(d, d.steps.size() - 1, pin_char(pin), f)) return d.why;
        switch (f.kind) {
            case OperandFeed::Kind::Literal:
                g.literals[port] = Literal{pin, pin == PinType::Int ? static_cast<u64>(static_cast<i64>(static_cast<i32>(f.bits))) : f.bits, {}};
                break;
            case OperandFeed::Kind::Variable: result.graph.reads.push_back({f.name, g.id, port, f.component}); break;
            case OperandFeed::Kind::Wire:     result.graph.data.push_back({f.from, f.name, g.id, port}); break;
            case OperandFeed::Kind::Operator: return "that only copies a value, which no operator node does.";
            case OperandFeed::Kind::Param:    return "that only passes the calling function's parameter on, which this input cannot hold.";
        }
        return {};
    }

    // Stock writes a text constant into an engine expression's input block, which has no edge form. The same
    // text as a literal binding reaches the expression's Get unchanged; stock binds text literals to
    // expression inputs elsewhere.
    std::string import_expression_text(DagRebuild& d, GraphNode& g, const std::string& port) {
        const std::optional<PinType> pin = input_pin(g, port);
        const DagStep& leaf = d.steps.back();
        if (d.steps.size() == 1 && leaf.op == "port" && pin && param_char(*pin) != '\0') return import_whole_copy(d, g, port, *pin);
        if (d.steps.size() != 1 || leaf.op != "s" || !pin || param_char(*pin) != 's') {
            return "into an engine expression's input, which the editor feeds from variables and expressions only.";
        }
        Literal lit{*pin, 0, {}};
        if (!decode_text(leaf.leaf, lit.text)) return "with a malformed constant.";
        lit.empty_text = lit.text.empty();
        g.literals[port] = std::move(lit);
        return {};
    }

    // Stock fills the input through its own accessor although the value is a plain copy; without the accessor a text
    // input would compile to its literal.
    static void mark_accessor(GraphNode& g, const std::string& port) { g.literals[port + ".accessor"] = Literal{PinType::Bool, 1, {}}; }

    // A step's text input that is one constant or one text variable. False when the body is neither.
    bool import_text_leaf(DagRebuild& d, GraphNode& g, const std::string& port, PinType pin) {
        const DagStep& leaf = d.steps.front();
        const NodeTypeInfo* type = catalog.find(g.type);
        if (d.steps.size() != 1 || lift_kind_off("import_text_leaf")) return false;
        OperandFeed f;
        if (leaf.op == "s" && g.type == kPassThroughType) return true;   // the game never evaluates a bodiless node's inputs
        if (leaf.op == "s" && type != nullptr && leaf_feed(d, leaf, f) == 's' &&
            (type->role == NodeRole::Bind || g.type == kCallFunctionType || g.type == kCallExternalType)) {
            g.literals[port] = Literal{pin, 0, f.text, f.text.empty()};
            return true;
        }
        if (leaf.op != "var" || leaf_feed(d, leaf, f) != 's') return false;
        result.graph.reads.push_back({f.name, g.id, port});
        mark_accessor(g, port);
        return true;
    }

    // Empty when the chain became operator nodes wired into `g`; otherwise the rest of the refusal sentence.
    std::string import_operator_root(GraphNode& g, const ExpressionRoot& r, std::optional<PinType> port_pin = std::nullopt) {
        DagRebuild d;
        char type{};
        auto steps = parse_dag(r.body, type);
        if (!steps) return "the operator lift could not read.";
        d.steps = std::move(*steps);
        if (!lift_kind_off("import_actor_param_words")) read_words_of_actor_param(d.steps);
        if (!lift_kind_off("import_accessor_argument")) put_accessor_argument(d.steps, r.dst);
        d.uses.assign(d.steps.size(), 0);
        for (const DagStep& s : d.steps) {
            for (const std::size_t ref : s.operands) ++d.uses[ref];
        }
        const std::size_t root = d.steps.size() - 1;
        // a text constant or a whole copy has its own form; codegen computes any other chain into the input slot
        if (const NodeTypeInfo* e = catalog.find(g.type);
            e != nullptr && e->is_expression && d.steps.size() == 1 && (d.steps[root].op == "s" || d.steps[root].op == "port")) {
            return import_expression_text(d, g, r.dst.port);
        }
        std::optional<PinType> pin = port_pin ? port_pin : input_pin(g, r.dst.port);
        if (pin && type == 's' && param_char(*pin) == 's' && d.steps.size() == 1 &&
            (d.steps[root].op == "fparam" || d.steps[root].op == "port")) {
            return import_value_root(d, g, r.dst.port, *pin);
        }
        if (pin && type == 's' && param_char(*pin) == 's' && import_text_leaf(d, g, r.dst.port, *pin)) return {};
        // a text variable set from an expression's text output or the function's text parameter; both lower
        // back to the same accessor
        if (g.type == kSetVariableType && type == 's' && d.steps.size() == 1) {
            const GraphVariable* v = graph_variable(g.variable);
            const DagStep& leaf = d.steps[root];
            u64 offset{};
            if (v != nullptr && v->kind == VarKind::String && leaf.op == "port") return import_whole_copy(d, g, r.dst.port, PinType::FixedText);
            if (v != nullptr && v->kind == VarKind::String && leaf.op == "fparam" && leaf.leaf.starts_with("s ") &&
                std::from_chars(leaf.leaf.data() + 2, leaf.leaf.data() + leaf.leaf.size(), offset).ptr == leaf.leaf.data() + leaf.leaf.size()) {
                g.literals[r.dst.port + ".fparam"] = Literal{PinType::Int, offset, {}};
                return {};
            }
        }
        const bool chain = !d.steps[root].operands.empty() || is_operator_leaf(d.steps[root]);
        // a text variable set from a text operator chain: the chain's node feeds 'value' and the write copies
        // the accessor's result, as for any other kind
        if (!pin && chain && type == 's' && g.type == kSetVariableType && !lift_kind_off("import_text_chain")) {
            const GraphVariable* v = graph_variable(g.variable);
            if (v != nullptr && v->kind == VarKind::String) pin = PinType::FixedText;
        }
        // an actor input copied whole from the calling function's actor parameter
        if (pin == PinType::Actor && type == 'a' && !chain && d.steps[root].op == "fparam" && !lift_kind_off("import_actor_input_fparam"))
            return import_value_root(d, g, r.dst.port, *pin);
        const bool text_chain = chain && pin == PinType::Text && !lift_kind_off("import_text_input_chain");
        // stock stores a computed actor id into an actor variable as its nodeid
        const bool actor_id = chain && pin == PinType::Actor && type == 'q' && g.type == kSetVariableType && !lift_kind_off("import_actor_id_chain");
        const char want = !pin ? '\0' : text_chain ? 's' : actor_id ? 'q' : chain ? operand_char(*pin) : pin_char(*pin);
        if (want == '\0') return "into an input no operator node can feed.";
        if (want != type) return std::string("of type ") + type + " into an input of type " + want + ".";
        if (!chain) return import_value_root(d, g, r.dst.port, *pin);
        if (!match_operator(d, root, want)) return d.why;

        std::string stock = "op:" + std::string(1, type);
        for (const DagStep& s : d.steps) {
            stock += ";" + s.op;
            const std::size_t dot = std::min(s.leaf.find('.'), s.leaf.size());
            if (const auto name = var_names.find(s.leaf.substr(0, dot)); s.op == "var" && name != var_names.end()) {
                stock += " " + lowered_variable_member(*graph_variable(name->second)) + s.leaf.substr(dot);
            } else if (!s.leaf.empty()) {
                stock += " " + s.leaf;
            }
            for (const std::size_t ref : s.operands) stock += " #" + std::to_string(ref);
        }
        const u32 op = build_operator(d, g.id, r.dst.port, root, want);
        result.graph.data.push_back({op, "result", g.id, r.dst.port});
        PendingRoot pending{r.dst.node.raw, g.id, op, r.dst.port, std::move(stock), {}};
        for (const auto& [key, id] : d.built) pending.ops.insert(id);
        pending_roots.push_back(std::move(pending));
        return {};
    }

    // Keeps a rebuilt chain only when the editor writes back the same operator tree.
    void verify_operator_roots() {
        for (const PendingRoot& p : pending_roots) {
            if (node_reasons.count(p.consumer)) continue;   // carried as a Raw node next pass
            const auto missing = std::find_if(result.graph.data.begin(), result.graph.data.end(), [&](const DataLink& l) {
                return p.ops.count(l.to) && result.graph.node(l.from) == nullptr;
            });
            if (missing != result.graph.data.end()) {
                refuse(p.consumer, "SCR.IMPORT.OPERATOR", node_name(NodeId{p.consumer}) + " -> '" + p.port +
                                                             "' is computed by an operator chain that reads a node the import refused.");
                continue;
            }
            std::string error;
            const std::optional<std::string> body = operator_root_body(result.graph, catalog, p.op, error);
            if (!body || !same_operator_dag(*body, p.stock)) {
                refuse(p.consumer, "SCR.IMPORT.OPERATOR", node_name(NodeId{p.consumer}) + " -> '" + p.port +
                                                             "' is computed by an operator chain its editor nodes would not rebuild" +
                                                             (body ? "." : ": " + error));
                continue;
            }
            result.graph.operator_orders.push_back({p.consumer_id, p.port, p.stock});
        }
    }

    // A clip's window, carried on its node by the lift; nullopt for a node that is no clip.
    std::optional<NodeClip> clip_of(const NodeInstance& n) {
        const auto start = port_value(n, kClipStartPort), end = port_value(n, kClipEndPort), length = port_value(n, kClipLengthPort),
                   fps = port_value(n, kClipFpsPort);
        if (!start && !end && !length && !fps) return std::nullopt;
        if (!start || !end || !length || !fps || *fps > 0xFFFFFFFFull) {
            refuse(n.id.raw, "SCR.IMPORT.CLIP", node_name(n.id) + " carries part of a timeline clip's window.");
            return std::nullopt;
        }
        return NodeClip{static_cast<i64>(*start), static_cast<i64>(*end), static_cast<i64>(*length),
                        std::bit_cast<float>(static_cast<u32>(*fps)), {}};
    }

    // Stock's SPAWN_WAIT: the nodes it starts, in order, each with its fast-forward skip.
    void import_play_timeline(const NodeInstance& n, GraphNode& g) {
        const auto count = port_value(n, "spawn.count");
        if (!count || *count == 0 || *count > 64) {
            return refuse(n.id.raw, "SCR.IMPORT.PARAMETER", node_name(n.id) + " plays no clips, or more than 64.");
        }
        for (const auto& [name, v] : n.port_values) {
            const bool listed = name == "spawn.count" || name.starts_with("spawn.node.") || name.starts_with("spawn.skip.");
            if (!listed || v.is_rdata) {
                return refuse(n.id.raw, "SCR.IMPORT.PARAMETER",
                              node_name(n.id) + " (FLOW_SPAWNWAIT) sets '" + name + "', which Play Timeline does not carry.");
            }
        }
        if (n.port_values.size() != 1 + 2 * *count) {
            return refuse(n.id.raw, "SCR.IMPORT.PARAMETER", node_name(n.id) + "'s thread list does not match its count.");
        }
        std::vector<PlayLink> plays;
        for (u64 i = 0; i < *count; ++i) {
            const auto node = port_value(n, "spawn.node." + std::to_string(i));
            const auto skip = port_value(n, "spawn.skip." + std::to_string(i));
            if (!node || !skip) return refuse(n.id.raw, "SCR.IMPORT.PARAMETER", node_name(n.id) + "'s thread list has a gap.");
            if (*skip > 1) {
                return refuse(n.id.raw, "SCR.IMPORT.PARAMETER",
                              node_name(n.id) + " marks a thread's fast-forward skip " + std::to_string(*skip) + ", not 0 or 1.");
            }
            const auto to = editor_ids.find(*node);
            if (to == editor_ids.end() || raw_nodes.count(*node)) {
                return refuse(n.id.raw, "SCR.IMPORT.PLAYS", node_name(n.id) + " plays " + node_name(NodeId{*node}) + ", which is not an editor node.");
            }
            plays.push_back({g.id, to->second, *skip == 1});
        }
        g.type = std::string(kPlayTimelineType);
        pending_plays.insert(pending_plays.end(), plays.begin(), plays.end());
    }

    template <class PortCheck>
    void import_wires(const NodeInstance& n, GraphNode& g, PortCheck port_ok) {
        for (const DataEdge& d : in.data_edges) {
            if (d.dst.node != n.id || !port_ok(d.dst.port)) continue;
            if (var_refs.count(d.src.node.raw)) {
                refuse(n.id.raw, "SCR.IMPORT.WIRE", node_name(n.id) + " -> '" + d.dst.port + "' is wired from a variable name node.");
                continue;
            }
            const auto src = editor_ids.find(d.src.node.raw);
            if (src == editor_ids.end() || raw_nodes.count(d.src.node.raw)) {
                refuse(n.id.raw, "SCR.IMPORT.WIRE", node_name(n.id) + " reads " + node_name(d.src.node) + ", which is not an editor node.");
                continue;
            }
            result.graph.data.push_back({src->second, source_port(d), g.id, catalog_port(n.type_class, d.dst.port, false)});
        }
        for (const ExpressionRoot& lifted : in.expression_roots) {
            if (lifted.dst.node != n.id || (g.clip && parse_curve_body(lifted.body))) continue;
            if (lifted.body.starts_with(kCurveSourcePrefix)) {
                refuse(n.id.raw, "SCR.IMPORT.CLIP", node_name(n.id) + " -> '" + lifted.dst.port + "' is animated by a timeline curve the lift could not read.");
                continue;
            }
            ExpressionRoot r = lifted;
            r.dst.port = catalog_port(n.type_class, r.dst.port, false);
            // a switch's computed `condition` is the Switch's `value`, as a wire into it is (import_switch)
            if (g.type == kSwitchType && r.dst.port == "condition" && !lift_kind_off("import_switch_condition_root")) r.dst.port = "value";
            // a send's computed `name` is Send Event's `event`, as a wire into it is
            if (g.type == kSendEventType && r.dst.port == "name") r.dst.port = "event";
            // a Pass Through's held input takes the type of the chain stock wires into it
            const std::optional<PinType> held = g.type == kPassThroughType && r.body.size() > 3 && r.body.starts_with("op:")
                                                    ? root_pin(r.body[3]) : std::nullopt;
            const std::string why = port_ok(lifted.dst.port) ? import_operator_root(g, r, held) : "into an input its editor node does not have.";
            if (!why.empty()) {
                refuse(n.id.raw, "SCR.IMPORT.OPERATOR", node_name(n.id) + " -> '" + r.dst.port + "' is computed by an operator chain " + why);
            }
        }
        for (const DerivedBinding& d : in.derived_bindings) {
            if (d.dst.node != n.id) continue;
            refuse(n.id.raw, "SCR.IMPORT.DERIVED", node_name(n.id) + " -> '" + d.dst.port + "' is assembled from several values.");
        }
    }

    // A gate accessor that returns one flag variable unchanged is that variable's read on 'shouldexecute'.
    bool import_gate_read(const NodeInstance& n, const GraphNode& g) {
        if (lift_kind_off("import_gate_variable_read")) return false;
        for (const VariablePortEdge& r : in.variable_port_edges) {
            if (r.dst.node != n.id || r.dst.port != "shouldexecute") continue;
            const std::string* var = variable_of(r.referent);
            if (var == nullptr || r.referent.var_kind != VarKind::Flag) return false;
            result.graph.reads.push_back({*var, g.id, "shouldexecute"});
            return true;
        }
        return false;
    }

    // A thread-ending stub stock puts in slot 1 for an exit nothing follows; lower() makes the same one.
    bool is_exit_stub(const NodeInstance& n) const {
        return n.id.slot() == 1 && n.type_class == "FLOW_EXIT" && n.port_values.size() == 1 && port_value(n, "pin") == 0u;
    }

    // On Event's component filter is a name; 0 is the editor's "any component", so a stock filter
    // on component 0, or on a value kept in the constant table, has no form.
    bool component_filter_fits(const NodeInstance& n, const std::string& port) {
        if (!has_port_value(n, port)) return true;
        const std::optional<u64> component = port_value(n, port);
        if (component && *component != 0) return true;
        refuse(n.id.raw, "SCR.IMPORT.PARAMETER", node_name(n.id) + " listens for events from a component On Event cannot name.");
        return false;
    }

    void index_gated_listeners() {
        for (const NodeInstance& n : in.nodes) {
            if (raw_nodes.count(n.id.raw)) continue;
            for (std::size_t k = 0; has_port_value(n, listener_port(k, "event")); ++k) {
                if (const auto gate = port_value(n, listener_port(k, "gate.by"))) gated_listeners[*gate].push_back({&n, k});
            }
        }
    }

    // An On Event whose first listener is gated by another On Event's exit may still start listeners of its
    // own after it; those stay on the node (the FLOW_ONEVENT import) and the gated ones go to their gate.
    bool has_own_listener(const NodeInstance& n) const {
        if (lift_kind_off("import_on_event_mixed_listeners")) return false;
        for (std::size_t k = 0; has_port_value(n, listener_port(k, "event")); ++k) {
            if (!has_port_value(n, listener_port(k, "gate.by"))) return true;
        }
        return false;
    }

    void import_node(const NodeInstance& n) {
        if (has_port_value(n, "listen.gate.by") && !raw_nodes.count(n.id.raw) && !(n.type_class == "FLOW_ONEVENT" && has_own_listener(n))) {
            return import_gated_listener_node(n);
        }
        if (n.type_class != "FLOW_ONEVENT" && has_port_value(n, "listen.event") && !raw_nodes.count(n.id.raw) &&
            !var_refs.count(n.id.raw)) {
            return import_listener_entry(n);
        }
        import_node_itself(n);
    }

    // Stock starts this listener's thread at the node itself: the graph shows an On Event wired to it
    // and records the fold, so lower() puts the listener back on the node.
    static bool listen_limit_fits(std::optional<u64> limit) { return limit && *limit >= 1 && *limit <= kMaxListenLimit; }

    static Literal actor_literal(u64 nodeid) { return Literal{PinType::Actor, nodeid, {}, false, nodeid == kMissingActor}; }

    // import_listener_entry reads a listener entry's listen.actor onto its On Event
    bool moves_to_on_event(const NodeInstance& n, const VariablePortEdge& r, std::string_view rule) const {
        return r.dst.port == "listen.actor" && listener_entries.count(n.id.raw) && !lift_kind_off(rule);
    }

    // A listener filtered on a component variable reads it onto On Event's component pin, where a
    // constant component would sit; lower() writes it back as the listener's component variable.
    const std::string* component_variable(const NodeInstance& n, const VariablePortEdge& r) {
        const std::string* var = variable_of(r.referent);
        if (var == nullptr) {
            refuse(n.id.raw, "SCR.IMPORT.VARIABLE", node_name(n.id) + " listens to '" + r.referent.name + "', which was not imported.");
        } else if (has_port_value(n, r.dst.port) || lift_kind_off("import_listener_component_var")) {
            refuse(n.id.raw, "SCR.IMPORT.PARAMETER", node_name(n.id) + " listens for events from the component in '" + *var + "', which On Event cannot show.");
            var = nullptr;
        }
        return var;
    }

    // lower() writes On Event's actor literal back as each listener's actor_const
    std::optional<u64> listener_actor_const(const NodeInstance& n, std::size_t k) const {
        if (lift_kind_off("import_listener_actor_const")) return std::nullopt;
        return port_value(n, listener_port(k, "actor_const"));
    }

    void import_listener_entry(const NodeInstance& n) {
        struct Listener {
            u64                limit{};
            const std::string* actor{};
            const std::string* component_var{};
            std::optional<u64> actor_const;
        };
        if (lift_kind_off("import_several_listeners") && n.type_class != "FLOW_ONEVENT" && has_port_value(n, listener_port(1, "event")) &&
            !raw_nodes.count(n.id.raw)) {
            return refuse(n.id.raw, "SCR.IMPORT.PARAMETER", node_name(n.id) + " starts more than one listener's thread.");
        }
        std::vector<Listener> listeners;
        while (has_port_value(n, listener_port(listeners.size(), "event"))) {
            const std::size_t k = listeners.size();
            Listener l;
            const std::optional<u64> limit = port_value(n, listener_port(k, "limit"));
            if (!listen_limit_fits(limit)) return refuse(n.id.raw, "SCR.IMPORT.PARAMETER", node_name(n.id) + " listens with no limit, or one above " + std::to_string(kMaxListenLimit) + ".");
            l.limit = *limit;
            // On Event's actor pin holds the variable; lower() puts it back on this node's listener.
            for (const VariablePortEdge& r : in.variable_port_edges) {
                if (r.dst.node != n.id) continue;
                if (r.dst.port == listener_port(k, "component")) {
                    l.component_var = component_variable(n, r);
                    if (l.component_var == nullptr) return;
                    continue;
                }
                if (r.dst.port != listener_port(k, "actor")) continue;
                l.actor = variable_of(r.referent);
                if (l.actor == nullptr) {
                    return refuse(n.id.raw, "SCR.IMPORT.VARIABLE", node_name(n.id) + " listens to '" + r.referent.name + "', which was not imported.");
                }
            }
            if (!component_filter_fits(n, listener_port(k, "component"))) return;
            if (has_port_value(n, listener_port(k, "component.expression"))) {
                return refuse(n.id.raw, "SCR.IMPORT.WIRE", node_name(n.id) + " filters its listener on a computed component, which only an On Event node shows.");
            }
            if (has_port_value(n, listener_port(k, "actor.expression"))) {
                return refuse(n.id.raw, "SCR.IMPORT.WIRE", node_name(n.id) + " filters its listener on a computed actor, which only an On Event node shows.");
            }
            l.actor_const = listener_actor_const(n, k);
            if (l.actor_const && l.actor != nullptr) {
                return refuse(n.id.raw, "SCR.IMPORT.PARAMETER", node_name(n.id) + " listens to a variable and a level actor at once.");
            }
            listeners.push_back(l);
        }
        NodeInstance node = n;
        std::erase_if(node.port_values, [&](const auto& p) {
            for (std::size_t k = 0; k < listeners.size(); ++k) {
                if (p.first == listener_port(k, "event") || p.first == listener_port(k, "limit") || p.first == listener_port(k, "once") ||
                    p.first == listener_port(k, "component") || (listeners[k].actor_const && p.first == listener_port(k, "actor_const"))) {
                    return true;
                }
            }
            return false;
        });
        const std::size_t before = result.graph.nodes.size();
        listener_entries.insert(n.id.raw);
        import_node_itself(node);
        if (result.graph.nodes.size() == before || node_reasons.count(n.id.raw)) return;
        const NodeTypeInfo& on_event = *catalog.find(kOnEventType);
        u32 next_id = alias32(~n.id.raw);
        for (std::size_t k = 0; k < listeners.size(); ++k) {
            const Listener& l = listeners[k];
            GraphNode on;
            on.id = next_id;
            while (on.id == 0 || taken_ids.count(on.id)) on.id = (on.id + 1) & 0x7FFFFFFFu;
            next_id = on.id;
            taken_ids.insert(on.id);
            imported.insert(on.id);
            on.type = on_event.name;
            on.literals["event"] = Literal{PinType::Symbol, port_value(n, listener_port(k, "event")).value_or(0), {}};
            if (const auto component = port_value(n, listener_port(k, "component"))) on.literals["component"] = Literal{PinType::Symbol, *component, {}};
            if (l.limit != 1) on.literals["limit"] = Literal{PinType::Int, l.limit, {}};
            if (has_port_value(n, listener_port(k, "once"))) on.literals["once"] = Literal{PinType::Bool, 1, {}};
            if (l.actor != nullptr) result.graph.reads.push_back({*l.actor, on.id, "actor"});
            if (l.component_var != nullptr) result.graph.reads.push_back({*l.component_var, on.id, "component"});
            if (l.actor_const) on.literals["actor"] = actor_literal(*l.actor_const);
            result.graph.links.push_back({on.id, on_event.exits.front().ordinal, editor_id(n.id)});
            result.graph.entry_folds.push_back({on.id, editor_id(n.id)});
            result.graph.nodes.push_back(std::move(on));
        }
    }

    // Stock starts these listeners' threads at this node, each gated by the On Event whose exit leads
    // here; that On Event lists them (import_gating_on_event), so the node keeps none of its own.
    void import_gated_listener_node(const NodeInstance& n) {
        constexpr std::string_view kPorts[] = {"event", "limit", "once", "component", "actor_const", "gate.by"};
        std::size_t listeners = 0;
        while (has_port_value(n, listener_port(listeners, "event"))) ++listeners;
        for (const auto& [port, v] : n.port_values) {
            if (!port.starts_with("listen.")) continue;
            bool known = false;
            for (std::size_t k = 0; k < listeners && !known; ++k) {
                for (const std::string_view p : kPorts) known = known || port == listener_port(k, p);
            }
            if (!known) {
                return refuse(n.id.raw, "SCR.IMPORT.PARAMETER", node_name(n.id) + " sets '" + port + "' on a listener its On Event cannot show.");
            }
        }
        for (std::size_t k = 0; k < listeners; ++k) {
            if (!gated_by_an_on_events_exit(n, k)) return;
        }
        NodeInstance node = n;
        std::erase_if(node.port_values, [](const auto& p) { return p.first.starts_with("listen."); });
        // a body that only returns pin 0 is On Event's only because of these listeners; without them it is an End
        if (node.type_class == "FLOW_ONEVENT") node.type_class = "FLOW_EXIT";
        listener_entries.insert(n.id.raw);
        import_node_itself(node);
    }

    bool gated_by_an_on_events_exit(const NodeInstance& n, std::size_t k) {
        const auto gate = port_value(n, listener_port(k, "gate.by"));
        const auto by = gate ? lifted_by_id.find(*gate) : lifted_by_id.end();
        if (by == lifted_by_id.end() || by->second->type_class != "FLOW_EXIT" || raw_nodes.count(*gate)) {
            refuse(n.id.raw, "SCR.IMPORT.PARAMETER", node_name(n.id) + " starts a listener that is not gated by an On Event of its own exits.");
            return false;
        }
        return true;
    }

    // An On Event stock keeps as a node only for its gate: one exit pin per event, named by the event;
    // each linked pin's listener starts at the pin's target, gated by this node's `shouldexecute`.
    // lower() puts those listeners back on the targets.
    bool import_gating_on_event(const NodeInstance& n, GraphNode& g) {
        if (!only_port_values(n, {"pin"}) || port_value(n, "pin") != 0u) {
            refuse_pin(n);
            return false;
        }
        std::vector<const ExecutionEdge*> pins;
        for (const ExecutionEdge& e : in.execution_edges) {
            if (e.from == n.id) pins.push_back(&e);
        }
        std::sort(pins.begin(), pins.end(), [](const ExecutionEdge* a, const ExecutionEdge* b) { return a->pin.ordinal < b->pin.ordinal; });
        std::set<u64> names;
        for (std::size_t k = 0; k < pins.size(); ++k) {
            const ExitPin& pin = pins[k]->pin;
            if (!pin.has_ordinal || !pin.has_name_hash || pin.ordinal != k || !names.insert(pin.name_hash).second) {
                refuse(n.id.raw, "SCR.IMPORT.EXIT", node_name(n.id) + " gates listeners but its exit pins are not one per event.");
                return false;
            }
        }
        g.type = std::string(kOnEventType);
        for (std::size_t k = 0; k < pins.size(); ++k) {
            g.exits.push_back({static_cast<u32>(k), pins[k]->pin.name_hash});
            g.literals[listener_literal("event", k)] = Literal{PinType::Symbol, pins[k]->pin.name_hash, {}};
        }
        std::set<std::size_t> heard;
        struct ActorFilter {
            const std::string* var{};
            std::optional<u64> level_actor;
            bool operator==(const ActorFilter& o) const {
                return level_actor == o.level_actor && (var == nullptr ? o.var == nullptr : o.var != nullptr && *var == *o.var);
            }
        };
        // Each gated listener keeps its own actor filter on `actor.<k>` for the exit k that starts it,
        // written only where it differs from listener 0's `actor` (an Actor 0 there is "no filter").
        std::optional<ActorFilter> actor;
        std::vector<std::pair<std::size_t, ActorFilter>> filters;
        for (const auto& [t, j] : gated_listeners.at(n.id.raw)) {
            const u64 event = port_value(*t, listener_port(j, "event")).value_or(0);
            const auto pin = std::find_if(pins.begin(), pins.end(), [&](const ExecutionEdge* e) { return e->pin.name_hash == event; });
            if (pin == pins.end() || (*pin)->to != t->id || !heard.insert((*pin)->pin.ordinal).second) {
                refuse(n.id.raw, "SCR.IMPORT.EXIT", node_name(n.id) + " gates a listener of " + node_name(t->id) + " that none of its exits leads to.");
                return false;
            }
            const std::size_t k = (*pin)->pin.ordinal;
            const std::optional<u64> limit = port_value(*t, listener_port(j, "limit"));
            if (!listen_limit_fits(limit)) {
                refuse(t->id.raw, "SCR.IMPORT.PARAMETER", node_name(t->id) + " listens with no limit, or one above " + std::to_string(kMaxListenLimit) + ".");
                return false;
            }
            if (*limit != 1) g.literals[listener_literal("limit", k)] = Literal{PinType::Int, *limit, {}};
            if (has_port_value(*t, listener_port(j, "once"))) g.literals[listener_literal("once", k)] = Literal{PinType::Bool, 1, {}};
            if (!component_filter_fits(*t, listener_port(j, "component"))) return false;
            if (const auto component = port_value(*t, listener_port(j, "component"))) {
                g.literals[listener_literal("component", k)] = Literal{PinType::Symbol, *component, {}};
            }
            ActorFilter filter{nullptr, port_value(*t, listener_port(j, "actor_const"))};
            for (const VariablePortEdge& r : in.variable_port_edges) {
                if (r.dst.node != t->id || r.dst.port != listener_port(j, "actor")) continue;
                filter.var = variable_of(r.referent);
                if (filter.var == nullptr) {
                    refuse(t->id.raw, "SCR.IMPORT.VARIABLE", node_name(t->id) + " listens to '" + r.referent.name + "', which was not imported.");
                    return false;
                }
            }
            if ((filter.var != nullptr && filter.level_actor) || (actor && !(*actor == filter) && lift_kind_off("import_listener_actor"))) {
                refuse(n.id.raw, "SCR.IMPORT.PARAMETER", node_name(n.id) + " gates listeners filtered on different actors, which one On Event cannot show.");
                return false;
            }
            actor = filter;
            filters.emplace_back(k, filter);
        }
        const NodeId stub{(u64{1} << 32) | n.id.node_hash()};
        for (std::size_t k = 0; k < pins.size(); ++k) {
            if (pins[k]->to != stub && !heard.count(k)) {
                refuse(n.id.raw, "SCR.IMPORT.EXIT", node_name(n.id) + " leads exit " + std::to_string(k) + " to " + node_name(pins[k]->to) +
                                                        " without starting a listener there.");
                return false;
            }
        }
        const auto first = std::find_if(filters.begin(), filters.end(), [](const auto& f) { return f.first == 0; });
        const ActorFilter first_filter = first == filters.end() ? ActorFilter{} : first->second;
        for (const auto& [k, filter] : filters) {
            if (k > 0 && filter == first_filter) continue;
            const std::string port = listener_literal("actor", k);
            if (filter.var != nullptr) {
                result.graph.reads.push_back({*filter.var, g.id, port});
            } else if (filter.level_actor) {
                g.literals[port] = actor_literal(*filter.level_actor);
            } else if (k > 0) {
                g.literals[port] = Literal{PinType::Actor, 0, {}};
            }
        }
        const bool wired = std::any_of(in.data_edges.begin(), in.data_edges.end(),
                                       [&](const DataEdge& d) { return d.dst.node == n.id && d.dst.port == "shouldexecute"; }) ||
                           std::any_of(in.expression_roots.begin(), in.expression_roots.end(),
                                       [&](const ExpressionRoot& r) { return r.dst.node == n.id && r.dst.port == "shouldexecute"; }) ||
                           import_gate_read(n, g);
        if (!wired) {
            refuse(n.id.raw, "SCR.IMPORT.WIRE", node_name(n.id) + " gates its listeners on a value the lift did not read.");
            return false;
        }
        import_wires(n, g, [](const std::string& port) { return port == "shouldexecute"; });
        return true;
    }

    void import_node_itself(const NodeInstance& n) {
        if (is_exit_stub(n)) return;
        if (raw_nodes.count(n.id.raw)) {
            result.graph.nodes.push_back(raw_node(n));
            return;
        }
        // The lift carries what such a node names as the reader's variable edge, so the graph keeps the read.
        if (var_refs.count(n.id.raw) || inlined_operands.count(n.id.raw)) return;
        const auto editor = editor_ids.find(n.id.raw);
        if (editor == editor_ids.end()) {
            refuse(n.id.raw, "SCR.IMPORT.NODE_ID", node_name(n.id) + " is outside slot 0, where editor nodes live.");
            return;
        }
        if (editor->second == 0) {
            refuse(n.id.raw, "SCR.IMPORT.NODE_ID", node_name(n.id) + " has id 0, which no editor node can hold.");
            return;
        }
        if (!n.props.empty()) {
            refuse(n.id.raw, "SCR.IMPORT.PARAMETER", node_name(n.id) + " carries typed properties the editor cannot show.");
            return;
        }
        GraphNode g;
        g.id = editor->second;
        if (n.id.slot() != 0) g.lifted_id = n.id;
        const auto event_literal = [&](std::string_view port) {
            g.literals["event"] = Literal{PinType::Symbol, port_value(n, port).value_or(0), {}};
        };
        const auto write = std::find_if(in.variable_writes.begin(), in.variable_writes.end(), [&](const VariableWriteEdge& w) {
            return w.body == "execute_node_" + hex64(n.id.raw).substr(2) || w.body == clip_body(n.id);
        });
        if (n.type_class == "FLOW_AUTORUN") {
            if (!only_port_values(n, {"pin"}) || port_value(n, "pin") != 0u) return refuse_pin(n);
            g.type = std::string(kOnStartType);
        } else if (n.type_class == "FLOW_ONEVENT") {
            // Stock may start several listeners at the node: On Event lists each one's event.
            std::size_t listeners = 1;
            while (has_port_value(n, listener_port(listeners, "event"))) ++listeners;
            // Listeners gated by another On Event's exit follow the node's own: that On Event lists them
            // (import_gating_on_event), and lower() appends them after the node's own.
            // On Event's listener k is the node's k-th own listener, wherever stock put the gated ones between them.
            std::vector<std::size_t> own, gated_tail;
            for (std::size_t k = 0; k < listeners; ++k) (has_port_value(n, listener_port(k, "gate.by")) ? gated_tail : own).push_back(k);
            const bool interleaved = !own.empty() && !gated_tail.empty() && gated_tail.front() < own.back();
            if (own.empty() || (!gated_tail.empty() && lift_kind_off("import_on_event_gated_tail")) ||
                (interleaved && lift_kind_off("import_on_event_mixed_listeners"))) {
                own.clear();
                gated_tail.clear();
                for (std::size_t k = 0; k < listeners; ++k) own.push_back(k);
            }
            const std::size_t events = own.size();
            const auto own_port = [&](std::size_t k, std::string_view port) { return listener_port(own[k], port); };
            std::vector<std::string> allowed{"pin"};
            for (std::size_t k = 0; k < events; ++k) {
                for (const std::string_view port : {"event", "limit", "once", "component", "gate.expression"}) allowed.push_back(own_port(k, port));
                if (k == 0 && !lift_kind_off("import_listener_component_expression")) allowed.push_back(own_port(0, "component.expression"));
                if (k == 0 && !lift_kind_off("import_listener_actor_expression")) allowed.push_back(own_port(0, "actor.expression"));
                if (listener_actor_const(n, own[k])) allowed.push_back(own_port(k, "actor_const"));
            }
            for (const std::size_t k : gated_tail) {
                if (!gated_by_an_on_events_exit(n, k)) return;
                for (const std::string_view port : {"event", "limit", "once", "component", "actor_const", "gate.by"}) allowed.push_back(listener_port(k, port));
            }
            const auto gated_tail_port = [&](const std::string& port) {
                return std::any_of(gated_tail.begin(), gated_tail.end(), [&](std::size_t k) { return port == listener_port(k, "actor"); });
            };
            const std::vector<std::string_view> allowed_views(allowed.begin(), allowed.end());
            if (!only_port_values(n, allowed_views)) return;
            if (port_value(n, "pin") != 0u) return refuse_pin(n);
            g.type = std::string(kOnEventType);
            for (std::size_t k = 0; k < events; ++k) {
                const std::optional<u64> limit = port_value(n, own_port(k, "limit"));
                if (!listen_limit_fits(limit)) return refuse(n.id.raw, "SCR.IMPORT.PARAMETER", node_name(n.id) + " listens with no limit, or one above " + std::to_string(kMaxListenLimit) + ".");
                if (*limit != 1) g.literals[listener_literal("limit", k)] = Literal{PinType::Int, *limit, {}};
                if (has_port_value(n, own_port(k, "once"))) g.literals[listener_literal("once", k)] = Literal{PinType::Bool, 1, {}};
                if (!component_filter_fits(n, own_port(k, "component"))) return;
                g.literals[listener_literal("event", k)] = Literal{PinType::Symbol, port_value(n, own_port(k, "event")).value_or(0), {}};
                if (const auto component = port_value(n, own_port(k, "component"))) {
                    g.literals[listener_literal("component", k)] = Literal{PinType::Symbol, *component, {}};
                }
            }
            // A listener filtered on an actor variable: stock starts the thread, then frees it when the
            // sender is not that actor. Listener k's filter is On Event's `actor.<k>` where it differs from
            // listener 0's `actor`.
            std::vector<const std::string*> actor(events, nullptr);
            const std::string* component_var = nullptr;
            for (const VariablePortEdge& r : in.variable_port_edges) {
                if (r.dst.node != n.id || gated_tail_port(r.dst.port)) continue;
                if (r.dst.port == "shouldexecute" && !lift_kind_off("import_gate_variable_read")) continue;   // import_gate_read
                // the node's own component input and its first listener's filter read the one variable
                if (r.dst.port == own_port(0, "component") || r.dst.port == "component") {
                    const std::string* var = component_variable(n, r);
                    if (var == nullptr) return;
                    if (component_var != nullptr && *component_var != *var) {
                        return refuse(n.id.raw, "SCR.IMPORT.PARAMETER", node_name(n.id) + " filters on two component variables, which On Event cannot show.");
                    }
                    component_var = var;
                    continue;
                }
                std::size_t k = 0;
                while (k < events && r.dst.port != own_port(k, "actor")) ++k;
                const std::string* var = k < events ? variable_of(r.referent) : nullptr;
                if (var == nullptr) {
                    return refuse(n.id.raw, "SCR.IMPORT.PARAMETER",
                                  node_name(n.id) + " reads " + r.referent.name + " on " + r.dst.port + ", which On Event cannot show.");
                }
                actor[k] = var;
            }
            for (std::size_t k = 0; k < events; ++k) {
                const std::optional<u64> actor_const = listener_actor_const(n, own[k]);
                const bool like_first = (actor[k] == nullptr) == (actor[0] == nullptr) && (actor[k] == nullptr || *actor[k] == *actor[0]) &&
                                        actor_const == listener_actor_const(n, own[0]);
                if ((actor_const && actor[k] != nullptr) || (!like_first && lift_kind_off("import_listener_actor"))) {
                    return refuse(n.id.raw, "SCR.IMPORT.PARAMETER",
                                  node_name(n.id) + " filters its listeners on different actors, which one On Event cannot show.");
                }
                // cbab485b lists one event five times, each on its own actor variable
                for (std::size_t j = 0; j < k; ++j) {
                    const bool same_filter = (actor[j] == nullptr ? actor[k] == nullptr : actor[k] != nullptr && *actor[j] == *actor[k]) &&
                                             listener_actor_const(n, own[j]) == actor_const;
                    if (!same_filter && lift_kind_off("import_listener_same_event") &&
                        port_value(n, own_port(j, "event")) == port_value(n, own_port(k, "event"))) {
                        return refuse(n.id.raw, "SCR.IMPORT.PARAMETER",
                                      node_name(n.id) + " listens for one event on different actors, which On Event cannot show yet.");
                    }
                }
                if (k > 0 && like_first) continue;
                const std::string port = listener_literal("actor", k);
                if (actor_const) {
                    g.literals[port] = actor_literal(*actor_const);
                } else if (actor[k] != nullptr) {
                    result.graph.reads.push_back({*actor[k], g.id, port});
                } else if (k > 0) {
                    g.literals[port] = Literal{PinType::Actor, 0, {}};
                }
            }
            if (component_var != nullptr) result.graph.reads.push_back({*component_var, g.id, "component"});
            // Every listener the node starts is gated by the node's own `shouldexecute`, or none is:
            // On Event has the one gate input, and lower() gates all its listeners when it is wired.
            const auto gated = [&](std::size_t k) { return port_value(n, listener_port(own[k], "gate.expression")).value_or(0) != 0; };
            for (std::size_t k = 1; k < events; ++k) {
                if (gated(k) != gated(0)) {
                    return refuse(n.id.raw, "SCR.IMPORT.PARAMETER", node_name(n.id) + " gates some of its listeners, which one On Event cannot show.");
                }
            }
            const bool wired = std::any_of(in.data_edges.begin(), in.data_edges.end(),
                                           [&](const DataEdge& d) { return d.dst.node == n.id && d.dst.port == "shouldexecute"; }) ||
                               std::any_of(in.expression_roots.begin(), in.expression_roots.end(),
                                           [&](const ExpressionRoot& r) { return r.dst.node == n.id && r.dst.port == "shouldexecute"; }) ||
                               import_gate_read(n, g);
            if (wired != gated(0)) {
                return refuse(n.id.raw, "SCR.IMPORT.WIRE", node_name(n.id) + (wired ? " computes a gate its listeners do not test."
                                                                                     : " gates its listeners on a value the lift did not read."));
            }
            if (wired) import_wires(n, g, [](const std::string& port) { return port == "shouldexecute"; });
            // On Event's one component input feeds its first listener's filter, as lower() puts it back
            if (port_value(n, own_port(0, "component.expression")).value_or(0) != 0) {
                if (events != 1 || component_var != nullptr || has_port_value(n, own_port(0, "component"))) {
                    return refuse(n.id.raw, "SCR.IMPORT.PARAMETER", node_name(n.id) + " filters on a computed component beside another listener "
                                                                                      "or component, which one On Event cannot show.");
                }
                import_wires(n, g, [](const std::string& port) { return port == "component"; });
            }
            if (port_value(n, own_port(0, "actor.expression")).value_or(0) != 0) {
                if (events != 1 || actor[0] != nullptr || listener_actor_const(n, own[0])) {
                    return refuse(n.id.raw, "SCR.IMPORT.PARAMETER", node_name(n.id) + " filters on a computed actor beside another listener "
                                                                                      "or actor, which one On Event cannot show.");
                }
                import_wires(n, g, [](const std::string& port) { return port == "actor"; });
            }
        } else if (n.type_class == "FLOW_SENDEVENT") {
            if (!only_port_values(n, {"pin", "name", "name.expression", "component", "userdata", "dispatch.inline"})) return;
            if (port_value(n, "pin") != 0u) return refuse_pin(n);
            const auto component = port_value(n, "component");
            const auto userdata = port_value(n, "userdata");
            if (!component || !userdata) {
                return refuse(n.id.raw, "SCR.IMPORT.PARAMETER", node_name(n.id) + " sends an event without its component or user data.");
            }
            g.type = std::string(kSendEventType);
            if (port_value(n, "name.expression") == 1u) {
                if (has_port_value(n, "name") || port_value(n, "dispatch.inline").value_or(0) != 0) {
                    return refuse(n.id.raw, "SCR.IMPORT.PARAMETER", node_name(n.id) + " sends a computed event name beside a named one.");
                }
                // what stock's `name` accessor computes is Send Event's `event`
                const std::size_t before = result.graph.data.size();
                import_wires(n, g, [](const std::string& port) { return port == "name"; });
                for (std::size_t i = before; i < result.graph.data.size(); ++i) {
                    if (result.graph.data[i].to == g.id && result.graph.data[i].in_port == "name") result.graph.data[i].in_port = "event";
                }
            } else {
                event_literal("name");
            }
            // ~0 is what an unaddressed send carries; Send Event shows only the others
            if (*component != ~u64{0}) g.literals["component"] = Literal{PinType::Symbol, *component, {}};
            if (*userdata != ~u64{0}) g.literals["userdata"] = Literal{PinType::Symbol, *userdata, {}};
            // stock built this send's listener dispatch into the node instead of calling event_handler
            if (port_value(n, "dispatch.inline").value_or(0) != 0) g.literals["dispatch.inline"] = Literal{PinType::Bool, 1, {}};
            for (const VariablePortEdge& r : in.variable_port_edges) {
                if (r.dst.node != n.id) continue;
                if (moves_to_on_event(n, r, "import_send_listener")) continue;
                const std::string* var = r.dst.port == "actor" ? variable_of(r.referent) : nullptr;
                if (var == nullptr) {
                    return refuse(n.id.raw, "SCR.IMPORT.VARIABLE", node_name(n.id) + " reads '" + r.referent.name + "' on '" + r.dst.port +
                                                                     "', which Send Event cannot show.");
                }
                result.graph.reads.push_back({*var, g.id, "actor"});
            }
        } else if (n.type_class == "FLOW_BRANCH") {
            if (!only_port_values(n, {"pin_true", "pin_false", "negate", "condition.expression"})) return;
            const u64 negate = port_value(n, "negate").value_or(0);
            if (port_value(n, "pin_true") != kBranchTrueHash || port_value(n, "pin_false") != kBranchFalseHash || negate > 1) {
                return refuse(n.id.raw, "SCR.IMPORT.PARAMETER", node_name(n.id) + " uses its own exit pins or an unknown negate value.");
            }
            g.type = std::string(kBranchType);
            if (negate != 0) g.literals["negate"] = Literal{PinType::Bool, 1, {}};
            for (const VariablePortEdge& r : in.variable_port_edges) {
                if (r.dst.node != n.id) continue;
                if (const std::string* var = variable_of(r.referent)) result.graph.reads.push_back({*var, g.id, r.dst.port});
            }
            import_wires(n, g, [](const std::string& port) { return port == "condition"; });
        } else if (n.type_class == "FLOW_WAITUNTIL") {
            if (!only_port_values(n, {"pin", "condition.expression"})) return;
            if (port_value(n, "pin") != 0u) return refuse_pin(n);
            g.type = std::string(kWaitUntilType);
            for (const VariablePortEdge& r : in.variable_port_edges) {
                if (r.dst.node != n.id) continue;
                if (const std::string* var = variable_of(r.referent)) result.graph.reads.push_back({*var, g.id, r.dst.port});
            }
            import_wires(n, g, [](const std::string& port) { return port == "condition"; });
        } else if (n.type_class == "FLOW_REPEAT") {
            if (!only_port_values(n, {"bound", "value.expression"})) return;
            g.type = std::string(kRepeatType);
            if (const std::optional<u64> bound = port_value(n, "bound")) g.literals["value"] = Literal{PinType::Int, *bound, {}};
            import_wires(n, g, [](const std::string& port) { return port == "value"; });
        } else if (n.type_class == "FLOW_SHUFFLE") {
            if (!only_port_values(n, {"shuffle.count", "shuffle.reshuffle"})) return;
            const std::optional<u64> count = port_value(n, "shuffle.count");
            const std::optional<u64> reshuffle = port_value(n, "shuffle.reshuffle");
            if (!count || *count == 0 || !reshuffle || *reshuffle > 1) {
                return refuse(n.id.raw, "SCR.IMPORT.PARAMETER", node_name(n.id) + " (FLOW_SHUFFLE) has no whole count and reshuffle flag.");
            }
            g.type = std::string(kShuffleType);
            g.literals["outputs"] = Literal{PinType::Int, *count, {}};
            if (*reshuffle != 0) g.literals["reshuffle"] = Literal{PinType::Bool, 1, {}};
        } else if (n.type_class == "FLOW_RANDOM") {
            if (!only_port_values(n, {"random.count"})) return;
            const std::optional<u64> count = port_value(n, "random.count");
            if (!count || *count == 0) {
                return refuse(n.id.raw, "SCR.IMPORT.PARAMETER", node_name(n.id) + " (FLOW_RANDOM) has no whole exit count.");
            }
            g.type = std::string(kRandomType);
            g.literals["outputs"] = Literal{PinType::Int, *count, {}};
        } else if (n.type_class == "FLOW_TOGGLE") {
            if (!only_port_values(n, std::span<const std::string_view>{})) return;
            g.type = std::string(kToggleType);
        } else if (n.type_class == "FLOW_WAITEVENT") {
            if (!only_port_values(n, {"event", "actor_const"})) return;
            g.type = std::string(kWaitEventType);
            event_literal("event");
            if (const std::optional<u64> actor = port_value(n, "actor_const")) g.literals["actor"] = actor_literal(*actor);
            for (const VariablePortEdge& r : in.variable_port_edges) {
                if (r.dst.node != n.id) continue;
                const std::string* var = r.dst.port == "actor" ? variable_of(r.referent) : nullptr;
                if (var == nullptr) {
                    refuse(n.id.raw, "SCR.IMPORT.VARIABLE", node_name(n.id) + " reads '" + r.referent.name + "' into '" + r.dst.port +
                                                                "', which is not an imported actor filter.");
                    return;
                }
                result.graph.reads.push_back({*var, g.id, "actor"});
            }
        } else if (n.type_class == "FLOW_JOIN" || n.type_class == "FLOW_LIMIT") {
            if (!only_port_values(n, {"count"})) return;
            g.type = std::string(n.type_class == "FLOW_JOIN" ? kJoinType : kLimitType);
            g.literals["count"] = Literal{PinType::Int, port_value(n, "count").value_or(0), {}};
        } else if (n.type_class == "FLOW_WHILE") {
            if (!only_port_values(n, {"condition.expression"})) return;
            g.type = std::string(kWhileType);
            for (const VariablePortEdge& r : in.variable_port_edges) {
                if (r.dst.node != n.id) continue;
                if (const std::string* var = variable_of(r.referent)) result.graph.reads.push_back({*var, g.id, r.dst.port});
            }
            import_wires(n, g, [](const std::string& port) { return port == "condition"; });
        } else if (n.type_class == "FLOW_FORLOOP") {
            if (!only_port_values(n, {"bound", "count.expression"})) return;
            g.type = std::string(kForLoopType);
            if (const std::optional<u64> bound = port_value(n, "bound")) {
                g.literals["count"] = Literal{PinType::Int, *bound, {}};
            } else if (!port_value(n, "count.expression")) {
                refuse(n.id.raw, "SCR.IMPORT.PARAMETER", node_name(n.id) + " (FLOW_FORLOOP) has no count.");
                return;
            }
            import_wires(n, g, [](const std::string& port) { return port == "count"; });
        } else if (n.type_class == "FLOW_SWITCH") {
            if (!import_switch(n, g)) return;
        } else if (n.type_class == "FLOW_NOBODY") {
            g.type = std::string(kPassThroughType);
            if (!only_port_values(n, {}) || !hold_inputs(n, g)) return;
        } else if (n.type_class == "FLOW_FORK") {
            if (!only_port_values(n, {"pin", "fork.pin", "fork.count"})) return;
            if (port_value(n, "pin") != 0u || port_value(n, "fork.pin") != 1u) {
                return refuse(n.id.raw, "SCR.IMPORT.PARAMETER",
                              node_name(n.id) + " forks by pins other than 1 and continues by one other than 0, which Fork cannot show.");
            }
            g.type = std::string(kForkType);
            fork_counts[n.id.raw] = port_value(n, "fork.count").value_or(1);
        } else if (n.type_class == "FLOW_EXIT" && gated_listeners.count(n.id.raw)) {
            if (!import_gating_on_event(n, g)) return;
        } else if (n.type_class == "FLOW_EXIT" && port_value(n, "entry.initialize").value_or(0) != 0) {
            if (!only_port_values(n, {"pin", "entry.initialize"})) return;
            if (port_value(n, "pin") != 0u && detail::g_import_mutant != "entry-named-pin") return refuse_pin(n);
            if (port_value(n, "entry.initialize") != 1u || is_function_entry(n)) {
                return refuse(n.id.raw, "SCR.IMPORT.PARAMETER",
                              node_name(n.id) + " starts the initialize pass in a form On Initialize cannot show.");
            }
            g.type = std::string(kOnInitializeType);
        } else if (n.type_class == "FLOW_EXIT" && port_value(n, "entry.checkpoint")) {
            if (!only_port_values(n, {"pin", "entry.checkpoint"})) return;
            if (port_value(n, "pin") != 0u) return refuse_pin(n);
            g.type = std::string(kOnCheckpointType);
            g.literals["checkpoint"] = Literal{PinType::Symbol, *port_value(n, "entry.checkpoint"), {}};
        } else if (n.type_class == kCustomStepClass) {
            if (!import_custom_step(n, g)) return;
        } else if (n.type_class == "FLOW_EXIT" && port_value(n, "entry.run").value_or(0) != 0) {
            if (!only_port_values(n, {"pin", "entry.run"})) return;
            if (port_value(n, "pin") != 0u) return refuse_pin(n);
            if (port_value(n, "entry.run") != 1u || is_function_entry(n)) {
                return refuse(n.id.raw, "SCR.IMPORT.PARAMETER", node_name(n.id) + " starts init_run in a form On Run cannot show.");
            }
            g.type = std::string(kOnRunType);
        } else if (n.type_class == "FLOW_EXIT") {
            // Stock ends a thread through a named pin now and then; the End carries the name as its 'pin' literal,
            // which lower() writes back (import_end_named_pin). An entry's pin stays 0.
            const auto pin = port_value(n, "pin");
            if (!only_port_values(n, {"pin"}) || !pin || (*pin != 0u && lift_kind_off("import_end_named_pin"))) return refuse_pin(n);
            const bool state_entry = is_state_function_entry(n);
            g.type = std::string(state_entry || is_function_entry(n) ? kFunctionEntryType : kEndType);
            if (state_entry) g.exits = {{0, ~u64{0}}};
            if (*pin != 0u) g.literals["pin"] = Literal{PinType::Symbol, *pin, {}};
        } else if (n.type_class == "FLOW_SETBYNAME" && !lift_kind_off("import_set_by_name")) {
            if (!only_port_values(n, {"delayinit", "byname.kind", "byname.size", "byname.value", "byname.count"})) return;
            if (port_value(n, "delayinit") != 1u || port_value(n, "byname.kind") != static_cast<u64>(VarKind::Flag) || port_value(n, "byname.value").value_or(2) > 1) {
                return refuse(n.id.raw, "SCR.IMPORT.PARAMETER", node_name(n.id) + " sets a variable by name in a form Set Variable By Name cannot show.");
            }
            g.type = std::string(kSetVariableByNameType);
            g.literals["value"] = Literal{PinType::Bool, *port_value(n, "byname.value"), {}};
            import_wires(n, g, [](const std::string& port) { return port == "name"; });
        } else if (n.type_class == "FLOW_CALLFUNCTION") {
            if (!import_call(n, g)) return;
        } else if (n.type_class == "FLOW_CALLEXTERNAL") {
            if (!import_external_call(n, g)) return;
        } else if (const VectorFunctionOutput* vector_output = n.type_class == "FLOW_SETPARAM" ? vector_setparam(n) : nullptr) {
            if (!import_vector_output(n, g, *vector_output)) return;
        } else if (n.type_class == "FLOW_SETPARAM" && port_value(n, "param.type")) {
            // an output set to a constant: the node's unwired value literal
            if (!only_port_values(n, {"param.offset", "param.size", "param.type", "value"})) return;
            const auto offset = port_value(n, "param.offset");
            const auto bits = port_value(n, "value");
            const auto scalar = std::find_if(std::begin(kScalarFunctionOutputs), std::end(kScalarFunctionOutputs), [&](const ScalarFunctionOutput& s) {
                return port_value(n, "param.size") == s.size && port_value(n, "param.type") == static_cast<u64>(s.op_type);
            });
            const bool fed = std::any_of(in.expression_roots.begin(), in.expression_roots.end(), [&](const ExpressionRoot& r) { return r.dst.node == n.id; }) ||
                             std::any_of(in.data_edges.begin(), in.data_edges.end(), [&](const DataEdge& d) { return d.dst.node == n.id; }) ||
                             std::any_of(in.variable_port_edges.begin(), in.variable_port_edges.end(), [&](const VariablePortEdge& r) { return r.dst.node == n.id; });
            if (!offset || !bits || fed || scalar == std::end(kScalarFunctionOutputs)) {
                return refuse(n.id.raw, "SCR.IMPORT.PARAMETER", node_name(n.id) + " sets a function output to a constant Set Function Output cannot show.");
            }
            g.type = std::string(scalar->node_type);
            g.literals["output.fparam"] = Literal{PinType::Int, *offset, {}};
            g.literals["value"] = Literal{scalar->type, *bits, {}};
            g.delayinit = false;
        } else if (n.type_class == "FLOW_SETPARAM") {
            if (!only_port_values(n, {"param.offset", "param.size", "delayinit"})) return;
            const auto offset = port_value(n, "param.offset");
            const auto size = port_value(n, "param.size");
            // a number, flag or symbol output takes the node whose value pin has its operator root's type
            const auto root = std::find_if(in.expression_roots.begin(), in.expression_roots.end(), [&](const ExpressionRoot& r) {
                return r.dst.node == n.id && r.dst.port == "value";
            });
            char root_type = root != in.expression_roots.end() && root->body.size() > 4 && root->body.starts_with("op:") ? root->body[3] : 0;
            // or, copied from a variable, the variable's type (a Get Variable on the value pin)
            for (const VariablePortEdge& r : in.variable_port_edges) {
                if (r.dst.node != n.id || r.dst.port != "value" || root_type != 0 || lift_kind_off("import_output_from_variable")) continue;
                const std::string* var = variable_of(r.referent);
                const GraphVariable* v = var != nullptr ? graph_variable(*var) : nullptr;
                if (v != nullptr) root_type = kind_char(v->kind);
            }
            // or, wired from an engine expression's output, that output's type
            for (const DataEdge& d : in.data_edges) {
                if (d.dst.node != n.id || d.dst.port != "value" || root_type != 0 || lift_kind_off("import_output_from_expression")) continue;
                const auto src = std::find_if(in.nodes.begin(), in.nodes.end(), [&](const NodeInstance& x) { return x.id == d.src.node; });
                const auto entry = src != in.nodes.end() ? by_class.find(src->type_class) : by_class.end();
                if (entry == by_class.end()) continue;
                const std::string out_port = catalog_port(src->type_class, d.src.port, true);
                for (const CatalogPort& p : entry->second->ports) {
                    if (!p.output || p.name != out_port) continue;
                    root_type = pin_char(p.type);
                }
            }
            const auto scalar = std::find_if(std::begin(kScalarFunctionOutputs), std::end(kScalarFunctionOutputs), [&](const ScalarFunctionOutput& s) {
                return size == s.size && root_type == s.op_type;
            });
            const bool text = size == kMaxVariableText + 1;
            if (!offset || (!text && scalar == std::end(kScalarFunctionOutputs)) || port_value(n, "delayinit") != 1u) {
                return refuse(n.id.raw, "SCR.IMPORT.PARAMETER", node_name(n.id) + " sets a function output Set Function Output cannot show.");
            }
            g.type = std::string(text ? kSetFunctionOutputType : scalar->node_type);
            g.literals["output.fparam"] = Literal{PinType::Int, *offset, {}};
            g.delayinit = true;
            const std::size_t before = result.refusals.size();
            import_wires(n, g, [](const std::string& port) { return port == "value"; });
            if (result.refusals.size() != before || !import_value_reads(n, g)) return;
        } else if (n.type_class == "FLOW_SPAWNWAIT") {
            const std::size_t before = result.refusals.size();
            import_play_timeline(n, g);
            if (result.refusals.size() != before) return;
        } else if (n.type_class.empty() && write != in.variable_writes.end()) {
            if (!import_write(n, *write, g)) return;
            const std::size_t before = result.refusals.size();
            g.clip = clip_of(n);
            if (result.refusals.size() != before) return;
            g.delayinit = false;
        } else if (n.type_class == "FLOW_SETVARIABLE" && write != in.variable_writes.end()) {
            if (port_value(n, "delayinit") != 1u) return refuse(n.id.raw, "SCR.IMPORT.PARAMETER", node_name(n.id) + " is a delayed set-variable without its delayinit mark.");
            if (!import_write(n, *write, g, true)) return;
            g.delayinit = true;
        } else if (n.type_class.rfind("FLOW_", 0) == 0 || n.type_class.rfind("UNEMITTED_", 0) == 0 || n.type_class.empty()) {
            return refuse(n.id.raw, "SCR.IMPORT.NODE", node_name(n.id) + " is a '" + (n.type_class.empty() ? "?" : n.type_class) +
                                                           "' node, which the editor has no node for yet.");
        } else {
            const auto it = by_class.find(n.type_class);
            if (it == by_class.end()) {
                return refuse(n.id.raw, "SCR.IMPORT.UNKNOWN_TYPE",
                              node_name(n.id) + " is a " + n.type_class + ", which the editor's catalogue does not have.");
            }
            const NodeTypeInfo& e = *it->second;
            if (!e.unsupported.empty()) return refuse(n.id.raw, "SCR.IMPORT.NODE_UNSUPPORTED", e.name + ": " + e.unsupported);
            if (e.is_expression != !n.has_execute_body) {
                return refuse(n.id.raw, "SCR.IMPORT.NODE", node_name(n.id) + " (" + e.name + ") has the wrong body for its kind.");
            }
            const std::size_t before = result.refusals.size();
            g.clip = clip_of(n);
            if (result.refusals.size() != before) return;
            if (g.clip ? !only_port_values(n, {"delayinit", "delayinit_early", kClipStartPort, kClipEndPort, kClipLengthPort, kClipFpsPort})
                       : !only_port_values(n, {"delayinit", "delayinit_early"})) {
                return;
            }
            g.type = e.name;
            if (port_value(n, "delayinit").value_or(0) != 0) g.delayinit = true;
            g.delayinit_early = port_value(n, "delayinit_early").value_or(0) != 0;
            import_inputs(n, g, e);
        }
        if (!imported.insert(g.id).second) {
            std::erase_if(pending_plays, [&](const PlayLink& p) { return p.from == g.id; });
            return refuse(n.id.raw, "SCR.IMPORT.NODE_ID", node_name(n.id) + " shares its id with another node.");
        }
        result.graph.nodes.push_back(std::move(g));
    }

    void refuse_pin(const NodeInstance& n) {
        refuse(n.id.raw, "SCR.IMPORT.PARAMETER", node_name(n.id) + " leaves through a pin other than its default exit.");
    }

    // A value accessor that copies a variable (a text copy loop rather than one move): the data lift names
    // the variable on the node's `value`, so a Get Variable feeds it (import_write_value_read).
    bool value_is_fed(const NodeInstance& n) const {
        const auto into_value = [&](const auto& dst) {
            return dst.node == n.id && (dst.port == "value" || dst.port.starts_with("value."));
        };
        return std::any_of(in.data_edges.begin(), in.data_edges.end(), [&](const auto& e) { return into_value(e.dst); }) ||
               std::any_of(in.expression_roots.begin(), in.expression_roots.end(), [&](const auto& e) { return into_value(e.dst); }) ||
               std::any_of(in.variable_port_edges.begin(), in.variable_port_edges.end(), [&](const auto& e) { return into_value(e.dst); }) ||
               std::any_of(in.derived_bindings.begin(), in.derived_bindings.end(), [&](const auto& e) { return into_value(e.dst); });
    }

    // The vector Set Function Output a FLOW_SETPARAM takes: its size is a real2/3/4's and it is the constant
    // form (`param.type` 'v'), or its value comes lane by lane (`value.x` ..) or from a variable of that kind.
    const VectorFunctionOutput* vector_setparam(const NodeInstance& n) const {
        if (lift_kind_off("function_output_vector")) return nullptr;
        const auto size = port_value(n, "param.size");
        const VectorFunctionOutput* found = nullptr;
        for (const VectorFunctionOutput& o : kVectorFunctionOutputs) {
            if (size == 4 * vector_components(o.kind).size()) found = &o;
        }
        if (found == nullptr || (port_value(n, "param.type") && port_value(n, "param.type") != u64{'v'})) return nullptr;
        if (port_value(n, "param.type")) return found;
        const auto lane = [&](const PortRef& dst) { return dst.node == n.id && is_vector_component_port(found->kind, dst.port); };
        const bool lanes = std::any_of(in.expression_roots.begin(), in.expression_roots.end(), [&](const ExpressionRoot& r) { return lane(r.dst); }) ||
                           std::any_of(in.data_edges.begin(), in.data_edges.end(), [&](const DataEdge& d) { return lane(d.dst); });
        const bool copied = std::any_of(in.variable_port_edges.begin(), in.variable_port_edges.end(), [&](const VariablePortEdge& r) {
            return r.dst.node == n.id && r.dst.port == "value" && r.referent.var_kind == found->kind;
        });
        return lanes || copied ? found : nullptr;
    }

    // A vector function output: unwired constants (no yield), or components computed or read from a vector
    // variable lane by lane, then the yield and the store.
    bool import_vector_output(const NodeInstance& n, GraphNode& g, const VectorFunctionOutput& o) {
        const std::string_view axes = vector_components(o.kind);
        const auto offset = port_value(n, "param.offset");
        g.type = std::string(o.node_type);
        if (port_value(n, "param.type")) {
            std::vector<std::string> ports = {"param.offset", "param.size", "param.type"};
            for (const char axis : axes) ports.push_back(std::string("value.") + axis);
            const std::vector<std::string_view> allowed(ports.begin(), ports.end());
            if (!only_port_values(n, std::span<const std::string_view>(allowed))) return false;
            const bool fed = std::any_of(in.expression_roots.begin(), in.expression_roots.end(), [&](const ExpressionRoot& r) { return r.dst.node == n.id; }) ||
                             std::any_of(in.data_edges.begin(), in.data_edges.end(), [&](const DataEdge& d) { return d.dst.node == n.id; }) ||
                             std::any_of(in.variable_port_edges.begin(), in.variable_port_edges.end(), [&](const VariablePortEdge& r) { return r.dst.node == n.id; });
            const bool every_lane = std::all_of(axes.begin(), axes.end(), [&](char axis) { return port_value(n, std::string("value.") + axis).has_value(); });
            if (!offset || fed || !every_lane) {
                refuse(n.id.raw, "SCR.IMPORT.PARAMETER", node_name(n.id) + " sets a vector function output to constants Set Function Output cannot show.");
                return false;
            }
            g.literals["output.fparam"] = Literal{PinType::Int, *offset, {}};
            for (const char axis : axes) {
                const std::string port = std::string("value.") + axis;
                g.literals[port] = Literal{PinType::Real, *port_value(n, port) & 0xFFFFFFFFull, {}};
            }
            g.delayinit = false;
            return true;
        }
        if (!only_port_values(n, {"param.offset", "param.size", "delayinit"})) return false;
        if (!offset || port_value(n, "delayinit") != 1u) {
            refuse(n.id.raw, "SCR.IMPORT.PARAMETER", node_name(n.id) + " sets a vector function output Set Function Output cannot show.");
            return false;
        }
        g.literals["output.fparam"] = Literal{PinType::Int, *offset, {}};
        g.delayinit = true;
        const std::size_t before = result.refusals.size();
        import_wires(n, g, [&](const std::string& port) { return is_vector_component_port(o.kind, port); });
        if (result.refusals.size() != before) return false;
        // a whole vector variable copied out: the editor reads it lane by lane, as stock's accessor does
        for (const VariablePortEdge& r : in.variable_port_edges) {
            if (r.dst.node != n.id) continue;
            const std::string* from = r.dst.port == "value" && r.referent.var_kind == o.kind ? variable_of(r.referent) : nullptr;
            if (from == nullptr) {
                refuse(n.id.raw, "SCR.IMPORT.VARIABLE", node_name(n.id) + " reads '" + r.referent.name + "' into '" + r.dst.port +
                                                            "', which is not an imported variable of its output's kind.");
                return false;
            }
            for (const char axis : axes) result.graph.reads.push_back({*from, g.id, std::string("value.") + axis, std::string(1, axis)});
        }
        return true;
    }

    bool import_value_reads(const NodeInstance& n, GraphNode& g) {
        if (lift_kind_off("import_write_value_read")) return true;
        for (const VariablePortEdge& r : in.variable_port_edges) {
            if (r.dst.node != n.id || r.dst.port != "value") continue;
            const std::string* from = variable_of(r.referent);
            if (from == nullptr) {
                refuse(n.id.raw, "SCR.IMPORT.VARIABLE", node_name(n.id) + " copies '" + r.referent.name + "', which was not imported.");
                return false;
            }
            result.graph.reads.push_back({*from, g.id, "value"});
        }
        return true;
    }

    // The variable's final bytes after every constant store the writing body makes into it, in store
    // order (a lane store names where it lands; a zero fill before it is overwritten), or nothing when a
    // store is not a constant or the stores leave a byte unwritten.
    std::optional<std::vector<u8>> stored_constant(const VariableWriteEdge& first, unsigned size) const {
        std::vector<u8> bytes(size);
        std::vector<bool> written(size);
        for (const VariableWriteEdge& w : in.variable_writes) {
            if (w.body != first.body || w.referent != first.referent) continue;
            const Place& s = w.source;
            if (s.width == 0 || s.at > size || s.width > size - s.at) return std::nullopt;
            std::vector<u8> lane(s.width);
            if (s.kind == PlaceKind::Const) {
                if (s.width > 8) return std::nullopt;
                for (unsigned i = 0; i < s.width; ++i) lane[i] = static_cast<u8>(s.bits >> (8 * i));
            } else if (s.kind == PlaceKind::RData) {
                const auto pooled = in.literal_pool.find(s.bits);
                if (pooled == in.literal_pool.end() || pooled->second.size() < s.width) return std::nullopt;
                lane.assign(pooled->second.begin(), pooled->second.begin() + s.width);
            } else {
                return std::nullopt;
            }
            for (unsigned i = 0; i < s.width; ++i) {
                bytes[s.at + i] = lane[i];
                written[s.at + i] = true;
            }
        }
        if (std::find(written.begin(), written.end(), false) != written.end()) return std::nullopt;
        return bytes;
    }

    // Stock sets an actor variable to a constant as the no-actor pattern {gamespace -1, idx -1, genidx 0xFFFF}
    // with the node id it names in the last slot; nothing when the stores leave any other bytes.
    std::optional<u64> stored_actor_nodeid(const VariableWriteEdge& first) const {
        static constexpr u8 kNoActor[16] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x00};
        const std::optional<std::vector<u8>> bytes = stored_constant(first, 24);
        if (!bytes || !std::equal(std::begin(kNoActor), std::end(kNoActor), bytes->begin())) return std::nullopt;
        u64 nodeid = 0;
        for (unsigned i = 0; i < 8; ++i) nodeid |= static_cast<u64>((*bytes)[16 + i]) << (8 * i);
        if (nodeid == 0) return std::nullopt;   // a zero literal is "no reference", which stock never stores
        return nodeid;
    }

    // A set-variable that starts its variable's change listener carries the listener's counter and start node.
    bool import_listener(const NodeInstance& n, GraphNode& g) {
        const std::optional<u64> node = port_value(n, "delegate.node");
        const std::optional<u64> key = port_value(n, "delegate.key");
        const std::optional<u64> start = port_value(n, "delegate.start");
        if (!node && !key && !start) return true;
        if (!node || !key || !start) {
            refuse(n.id.raw, "SCR.IMPORT.PARAMETER", node_name(n.id) + " starts its variable's change listener without all of "
                                                                       "its counter node, counter key and start node.");
            return false;
        }
        const auto to = editor_ids.find(*start);
        if (to == editor_ids.end() || raw_nodes.count(*start)) {
            refuse(n.id.raw, "SCR.IMPORT.WIRE", node_name(n.id) + " starts its variable's change listener at " + node_name(NodeId{*start}) +
                                                    ", which the graph does not keep as an editor node.");
            return false;
        }
        g.listener = VariableListenerStart{*node, *key, to->second};
        return true;
    }

    bool import_write(const NodeInstance& n, const VariableWriteEdge& w, GraphNode& g, bool delayed = false) {
        // a delayed write always yields before it computes its value, so the early mark says nothing more
        const bool early = delayed && port_value(n, "delayinit_early") && !lift_kind_off("import_early_write");
        if (!(early     ? only_port_values(n, {"delayinit", "delayinit_early", "delegate.node", "delegate.key", "delegate.start"})
              : delayed ? only_port_values(n, {"delayinit", "delegate.node", "delegate.key", "delegate.start"})
                        : only_port_values(n, {"delegate.node", "delegate.key", "delegate.start", kClipStartPort, kClipEndPort,
                                               kClipLengthPort, kClipFpsPort}))) {
            return false;
        }
        const std::string* var = variable_of(w.referent);
        if (var == nullptr) {
            refuse(n.id.raw, "SCR.IMPORT.VARIABLE", node_name(n.id) + " writes '" + w.referent.name + "', which was not imported.");
            return false;
        }
        g.type = std::string(kSetVariableType);
        g.variable = *var;
        if (!import_listener(n, g)) return false;
        const GraphVariable& v = *std::find_if(result.graph.variables.begin(), result.graph.variables.end(),
                                               [&](const GraphVariable& x) { return x.name == *var; });
        if (v.kind == VarKind::Real2 && (w.source.kind == PlaceKind::Const || w.source.kind == PlaceKind::RData) &&
            !lift_kind_off("import_real2_table_store")) {
            const std::optional<std::vector<u8>> bytes = stored_constant(w, 8);
            if (!bytes) {
                refuse(n.id.raw, "SCR.IMPORT.WRITE", node_name(n.id) + " stores constants into a 2D vector that do not fill it whole.");
                return false;
            }
            u64 bits = 0;
            for (unsigned i = 0; i < 8; ++i) bits |= static_cast<u64>((*bytes)[i]) << (8 * i);
            g.literals["value"] = Literal{PinType::Real2, bits, {}};
            return true;
        }
        if (const std::string_view axes = vector_components(v.kind);
            axes.size() > 2 && (w.source.kind == PlaceKind::Const || w.source.kind == PlaceKind::RData) &&
            !lift_kind_off("import_realn_table_store")) {
            const std::optional<std::vector<u8>> bytes = stored_constant(w, static_cast<unsigned>(4 * axes.size()));
            if (!bytes) {
                refuse(n.id.raw, "SCR.IMPORT.WRITE", node_name(n.id) + " stores constants into a " +
                                                         std::string(var_kind_name(v.kind)) + " that do not fill it whole.");
                return false;
            }
            for (std::size_t lane = 0; lane < axes.size(); ++lane) {
                u64 bits = 0;
                for (unsigned i = 0; i < 4; ++i) bits |= static_cast<u64>((*bytes)[4 * lane + i]) << (8 * i);
                g.literals[std::string("value.") + axes[lane]] = Literal{PinType::Real, bits, {}};
            }
            return true;
        }
        if (v.kind == VarKind::Actor && w.source.kind == PlaceKind::Const && !lift_kind_off("import_actor_const_store")) {
            const std::optional<u64> nodeid = stored_actor_nodeid(w);
            if (!nodeid) {
                refuse(n.id.raw, "SCR.IMPORT.WRITE", node_name(n.id) + " stores into an actor something other than the "
                                                                       "no-actor pattern with a constant node id.");
                return false;
            }
            g.literals["value"] = actor_literal(*nodeid);
            return true;
        }
        switch (w.source.kind) {
            case PlaceKind::Const: {
                const VarKind k = v.kind == VarKind::Bool ? VarKind::Flag : v.kind;
                const u32 width = k == VarKind::Flag ? 1 : k == VarKind::Symbol ? 8 : 4;
                if (w.source.width != width || (k != VarKind::Int && k != VarKind::Real && k != VarKind::Flag && k != VarKind::Symbol)) {
                    refuse(n.id.raw, "SCR.IMPORT.WRITE", node_name(n.id) + " stores a " + std::to_string(w.source.width) +
                                                             "-byte constant into a " + std::string(var_kind_name(v.kind)) + ".");
                    return false;
                }
                const PinType t = k == VarKind::Int ? PinType::Int : k == VarKind::Real ? PinType::Real
                                : k == VarKind::Flag ? PinType::Bool : PinType::Symbol;
                g.literals["value"] = Literal{t, w.source.bits, {}};
                break;
            }
            case PlaceKind::Referent: {
                const std::string* from = variable_of(w.source.referent);
                if (from == nullptr) {
                    refuse(n.id.raw, "SCR.IMPORT.VARIABLE", node_name(n.id) + " copies an unimported variable.");
                    return false;
                }
                result.graph.reads.push_back({*from, g.id, "value"});
                break;
            }
            case PlaceKind::Param:
                g.literals["value.fparam"] = Literal{PinType::Int, w.source.bits, {}};
                // stock's actor from a node-id parameter: the nodeid alone, not the whole actor
                if (v.kind == VarKind::Actor && w.source.width == 8) g.literals["value.fparam.nodeid"] = Literal{PinType::Bool, 1, {}};
                break;
            case PlaceKind::Expression:
                if (!value_is_fed(n) && !lift_kind_off("import_unfed_write_refused")) {
                    refuse(n.id.raw, "SCR.IMPORT.WRITE", node_name(n.id) + " stores what " + w.source.name +
                                                             " computes, which the lift did not trace to a source.");
                    return false;
                }
                if (!variable_parts(v.kind).empty()) {
                    import_vector_value(n, g, v.kind);
                } else {
                    import_wires(n, g, [](const std::string& port) { return port == "value"; });
                    if (!import_value_reads(n, g)) return false;
                }
                break;
            case PlaceKind::RData: {
                const auto bytes = v.kind == VarKind::String ? in.literal_pool.find(w.source.bits) : in.literal_pool.end();
                if (bytes == in.literal_pool.end()) {
                    refuse(n.id.raw, "SCR.IMPORT.WRITE", node_name(n.id) + " stores a constant table value into a " +
                                                             std::string(var_kind_name(v.kind)) + ", which the editor cannot write.");
                    return false;
                }
                Literal lit{PinType::FixedText, 0, std::string(bytes->second.begin(), bytes->second.end())};
                while (!lit.text.empty() && lit.text.back() == '\0') lit.text.pop_back();
                lit.empty_text = lit.text.empty();
                g.literals["value"] = std::move(lit);
                break;
            }
            default:
                refuse(n.id.raw, "SCR.IMPORT.WRITE", node_name(n.id) + " stores a value the editor cannot name (" + std::string(place_kind_name(w.source.kind)) + ").");
                return false;
        }
        return true;
    }

    // Stock stores a vector a component at a time into value.x, value.y, ... When every component reads the
    // matching component of one expression's vector output, that is a wire into 'value'; otherwise each
    // component is its own float input.
    void import_vector_value(const NodeInstance& n, GraphNode& g, VarKind kind) {
        const auto refuse_vector = [&](const std::string& why) {
            refuse(n.id.raw, "SCR.IMPORT.VECTOR", node_name(n.id) + " stores a vector " + why);
        };
        for (const DataEdge& d : in.data_edges) {
            if (d.dst.node == n.id) return refuse_vector("through '" + d.dst.port + "', not from an expression's vector output.");
        }
        for (const DerivedBinding& d : in.derived_bindings) {
            if (d.dst.node == n.id) return refuse_vector("assembled from several values.");
        }
        std::vector<const ExpressionRoot*> roots;
        std::set<std::string> parts_seen;
        for (const ExpressionRoot& r : in.expression_roots) {
            if (r.dst.node != n.id) continue;
            if (!r.body.starts_with("op:")) return refuse_vector("into '" + r.dst.port + "' that the operator lift could not read.");
            if (!is_variable_part_port(kind, r.dst.port)) return refuse_vector("into '" + r.dst.port + "', which is not a component.");
            if (!parts_seen.insert(r.dst.port).second) return refuse_vector("into '" + r.dst.port + "' twice.");
            roots.push_back(&r);
        }
        if (parts_seen.size() != variable_parts(kind).size()) return refuse_vector("without all its components.");
        if (kind == VarKind::Real3 && import_whole_vector(roots, g)) return;
        if (lift_kind_off("import_vector_components")) return refuse_vector("a component at a time (import_vector_components is off).");
        for (const ExpressionRoot* r : roots) {
            if (const std::string why = import_operator_root(g, *r); !why.empty()) {
                refuse(n.id.raw, "SCR.IMPORT.OPERATOR", node_name(n.id) + " -> '" + r->dst.port + "' is computed by an operator chain " + why);
            }
        }
    }

    bool import_whole_vector(const std::vector<const ExpressionRoot*>& roots, GraphNode& g) {
        std::map<char, std::string> source_of;   // component -> "node_<id> <output>"
        u32 from{};
        for (const ExpressionRoot* r : roots) {
            const char axis = r->dst.port.back();
            char type{};
            const auto steps = parse_dag(r->body, type);
            if (!steps || type != 'f' || steps->size() != 1 || steps->front().op != "port" ||
                !steps->front().leaf.ends_with(std::string(".") + axis)) {
                return false;
            }
            DagRebuild d;
            OperandFeed f;
            if (leaf_feed(d, steps->front(), f) == '\0' || f.kind != OperandFeed::Kind::Wire) return false;
            from = f.from;
            const std::string& leaf = steps->front().leaf;
            source_of.emplace(axis, leaf.substr(0, leaf.size() - 2));
        }
        if (source_of['x'] != source_of['y'] || source_of['x'] != source_of['z']) return false;
        const std::string& leaf = source_of['x'];
        const std::string output = leaf.substr(leaf.find(' ') + 1);
        const u64 raw = std::stoull(leaf.substr(5, leaf.find(' ') - 5), nullptr, 16);
        const auto entry = by_class.find(lifted_by_id.at(raw)->type_class);
        const bool vector = std::any_of(entry->second->ports.begin(), entry->second->ports.end(), [&](const CatalogPort& p) {
            return p.output && p.name == output && p.type == PinType::Vector;
        });
        if (!vector) return false;
        result.graph.data.push_back({from, output, g.id, "value"});
        return true;
    }

    // When several pins of a node lead to one place, the lift pairs their ordinals with their names in
    // sorted order (pairing_arbitrary). Every pin of such a group routes to the same node, so any pairing
    // gives the same routes: the names the catalogue lists keep their own ordinals and the rest pair in
    // sorted order. A group that disagrees with the catalogue stays arbitrary. End, Fork and PassThrough
    // name their pins per node, so their catalogue names do not bind.
    std::vector<ExecutionEdge> settle_pin_pairing() const {
        std::vector<ExecutionEdge> edges = in.execution_edges;
        std::map<std::pair<u64, u64>, std::vector<std::size_t>> groups;
        for (std::size_t i = 0; i < edges.size(); ++i) {
            const ExecutionEdge& t = edges[i];
            if (t.pairing_arbitrary && t.pin.has_ordinal && t.pin.has_name_hash) groups[{t.from.raw, t.to.raw}].push_back(i);
        }
        const std::vector<CatalogExit> per_node_names;
        for (const auto& [key, members] : groups) {
            const NodeId from{key.first};
            const u32 editor = editor_id(from);
            if (editor == 0 || !imported.count(editor) || raw_nodes.count(from.raw)) continue;
            const GraphNode& src = *result.graph.node(editor);
            // an On Event pin's name is its event as well as a route (6153e8c13a9199e8 differs in its entries)
            if (src.type == kPlayTimelineType || src.type == kOnEventType) continue;
            std::set<u32> ordinals;
            std::set<u64> hashes;
            for (const std::size_t i : members) {
                ordinals.insert(edges[i].pin.ordinal);
                hashes.insert(edges[i].pin.name_hash);
            }
            const NodeTypeInfo& e = *catalog.find(src.type);
            const bool own_names = src.type == kEndType || src.type == kForkType || src.type == kPassThroughType ||
                                   (names_no_exit(e) && !hashes.contains(kDefaultExitHash) && !hashes.contains(~u64{0}));
            const std::vector<CatalogExit>& listed = own_names ? per_node_names : node_exits(src, e);
            std::vector<CatalogExit> pins;
            bool consistent = ordinals.size() == members.size() && hashes.size() == members.size();
            for (const CatalogExit& x : listed) {
                const bool has_ordinal = ordinals.count(x.ordinal) != 0;
                if (has_ordinal != (hashes.count(x.name_hash) != 0)) consistent = false;
                if (!consistent) break;
                if (!has_ordinal) continue;
                pins.push_back(x);
                ordinals.erase(x.ordinal);
                hashes.erase(x.name_hash);
            }
            if (!consistent) continue;
            auto hash = hashes.begin();
            for (const u32 ordinal : ordinals) pins.push_back({ordinal, *hash++});
            for (std::size_t k = 0; k < members.size(); ++k) {
                ExecutionEdge& t = edges[members[k]];
                t.pin.ordinal = pins[k].ordinal;
                t.pin.name_hash = pins[k].name_hash;
                t.pairing_arbitrary = false;
            }
        }
        return edges;
    }

    // Each stored call output becomes a Set Variable the call leads to, wired from the call's output pin and
    // leading where the call led; lower() folds it back into the call's own copy.
    // A returned output becomes a Set Function Output the same way, its `output.fparam` the caller's offset.
    void store_call_outputs() {
        for (const StoredOutput& s : stored_outputs) {
            GraphNode store;
            store.type = std::string(kSetVariableType);
            store.variable = s.variable;
            insert_after_call(s.call, s.port, "out." + s.port, std::move(store));
        }
        for (const ReturnedOutput& r : returned_outputs) {
            GraphNode store;
            store.type = std::string(r.node_type);
            store.literals["output.fparam"] = Literal{PinType::Int, r.offset, {}};
            store.delayinit = false;
            insert_after_call(r.call, r.port, "out." + r.port + ".fparam", std::move(store));
        }
    }

    void insert_after_call(u32 call_id, const std::string& port, const std::string& id_port, GraphNode store) {
        GraphNode* call = result.graph.node(call_id);
        if (call == nullptr) return;
        const NodeTypeInfo* stored_type = catalog.find(store.type);
        if (stored_type == nullptr) {
            refuse(lowered_id(*call).raw, "SCR.IMPORT.PARAMETER",
                   node_name(lowered_id(*call)) + " stores '" + port + "' through " + store.type + ", which the catalogue does not list.");
            return;
        }
        const u32 exit = node_exits(*call, *catalog.find(call->type)).front().ordinal;
        const u32 store_exit = stored_type->exits.front().ordinal;
        store.id = fresh_operator_id(lowered_id(*call).raw, id_port, 0);
        store.x = call->x;
        store.y = call->y + 120.f;
        for (ExecLink& l : result.graph.links) {
            if (l.from == call_id && l.exit == exit) l = {store.id, store_exit, l.to};
        }
        if (const auto open = std::find(call->open_exits.begin(), call->open_exits.end(), exit); open != call->open_exits.end()) {
            call->open_exits.erase(open);
            store.open_exits.push_back(store_exit);
        }
        result.graph.links.push_back({call_id, exit, store.id});
        result.graph.data.push_back({call_id, port, store.id, "value"});
        imported.insert(store.id);
        result.graph.nodes.push_back(std::move(store));
    }

    // The table of exits holds only what some class's bodies showed; an entry with the one default exit says nothing of
    // the class's own pins (R15DeathReasonSwitch), so the node keeps the pins stock leaves by.
    static bool names_no_exit(const NodeTypeInfo& e) {
        return !lift_kind_off("import_unlisted_exits") && e.exits.size() == 1 && e.exits.front().name_hash == kDefaultExitHash;
    }

    // Stock numbers the pins it routes in its own order: a Branch routed only by False leaves by pin 0.
    // The node keeps the entry's pins under stock's numbers. A name the entry does not list stays refused.
    void number_exit_as_stock(GraphNode& src, const NodeTypeInfo& e, const ExitPin& pin, const std::set<u32>& taken) const {
        if (lift_kind_off("import_exit_stock_ordinal")) return;
        std::vector<CatalogExit> exits = node_exits(src, e);
        const auto numbered = std::find_if(exits.begin(), exits.end(), [&](const CatalogExit& x) { return x.ordinal == pin.ordinal; });
        if (numbered == exits.end() || numbered->name_hash == pin.name_hash || taken.count(numbered->ordinal)) return;
        const auto named = std::find_if(exits.begin(), exits.end(), [&](const CatalogExit& x) { return x.name_hash == pin.name_hash; });
        if (named == exits.end()) {
            // the game compiled the only exit of some start steps without a name
            const bool unnamed = pin.name_hash == ~u64{0} && exits.size() == 1 && !lift_kind_off("import_unnamed_exit");
            if (!unnamed && !names_no_exit(e) && detail::g_import_mutant != "exit-any-name") return;
            numbered->name_hash = pin.name_hash;
        } else {
            if (taken.count(named->ordinal)) return;
            std::swap(named->ordinal, numbered->ordinal);
            std::sort(exits.begin(), exits.end(), [](const CatalogExit& a, const CatalogExit& b) { return a.ordinal < b.ordinal; });
        }
        src.exits = std::move(exits);
    }

    // A gating On Event's exits are stock's own pins, one per event (import_gating_on_event), so a pin
    // the lift paired arbitrarily is that exit whichever of its group's targets it leads to.
    bool keeps_stock_pairing(const GraphNode& src) const {
        if (lift_kind_off("import_on_event_pin_groups")) return false;
        return (src.type == kOnEventType && !src.exits.empty()) || detail::g_import_mutant == "pairing-any-node";
    }

    void import_links() {
        std::map<u32, std::set<u32>> exits_taken;
        for (const GraphEntryFold& f : result.graph.entry_folds) exits_taken[f.on_event].insert(catalog.find(kOnEventType)->exits.front().ordinal);
        const std::vector<ExecutionEdge> edges = settle_pin_pairing();
        for (const ExecutionEdge& t : edges) {
            const u32 from = editor_id(t.from);
            if (from == 0 || !imported.count(from) || raw_nodes.count(t.from.raw)) continue;
            GraphNode& src = *result.graph.node(from);
            const NodeTypeInfo& e = *catalog.find(src.type);
            // The lift cannot pair ordinals with pin names when every such pin leads to one place;
            // the module keys its routes by pin name alone, so the name picks the exit.
            const bool one_target = t.pairing_arbitrary &&
                std::all_of(edges.begin(), edges.end(), [&](const ExecutionEdge& o) {
                    return o.from != t.from || !o.pairing_arbitrary || o.to == t.to;
                });
            // Stock's End may route its pins, each named after its own delegate or event, to a node or
            // to its own exit stub; the node keeps those pins, and lower() routes them as any node's. A Fork's
            // forked pin is named per node the same way.
            const bool catalog_pin = std::any_of(e.exits.begin(), e.exits.end(), [&](const CatalogExit& x) {
                return x.ordinal == t.pin.ordinal && x.name_hash == t.pin.name_hash;
            });
            const bool own_names = src.type == kEndType || src.type == kForkType || (src.type == kPassThroughType && !catalog_pin) ||
                                   (src.type == kPlayTimelineType && !catalog_pin && !lift_kind_off("import_play_timeline_own_exit"));
            if (own_names && (!t.pairing_arbitrary || one_target) && t.pin.has_ordinal && t.pin.has_name_hash) {
                if (src.exits.empty()) src.exits = e.exits;
                const auto same = std::find_if(src.exits.begin(), src.exits.end(), [&](const CatalogExit& x) { return x.ordinal == t.pin.ordinal; });
                if (same == src.exits.end()) {
                    src.exits.push_back({t.pin.ordinal, t.pin.name_hash});
                    std::sort(src.exits.begin(), src.exits.end(), [](const CatalogExit& a, const CatalogExit& b) { return a.ordinal < b.ordinal; });
                } else if (!exits_taken[from].count(same->ordinal)) {
                    same->name_hash = t.pin.name_hash;
                }
            } else if (src.type != kPlayTimelineType && !t.pairing_arbitrary && t.pin.has_ordinal && t.pin.has_name_hash) {
                const std::vector<CatalogExit>& have = node_exits(src, e);
                const bool listed = std::any_of(have.begin(), have.end(), [&](const CatalogExit& x) { return x.ordinal == t.pin.ordinal; });
                // Stock leaves by a pin the entry lacks: the node keeps that pin as its own.
                if (!listed) {
                    if (src.exits.empty()) src.exits = e.exits;
                    src.exits.push_back({t.pin.ordinal, t.pin.name_hash});
                    std::sort(src.exits.begin(), src.exits.end(), [](const CatalogExit& a, const CatalogExit& b) { return a.ordinal < b.ordinal; });
                } else {
                    number_exit_as_stock(src, e, t.pin, exits_taken[from]);
                }
            }
            const std::vector<CatalogExit>& exits = node_exits(src, e);
            const bool own_pairing = t.pairing_arbitrary && !one_target && keeps_stock_pairing(src);
            const bool by_name = one_target || (own_pairing && src.exits.empty());
            const auto exit = std::find_if(exits.begin(), exits.end(), [&](const CatalogExit& x) {
                return by_name ? t.pin.has_name_hash && t.pin.name_hash == x.name_hash : t.pin == ExitPin{true, x.ordinal, true, x.name_hash};
            });
            const bool unpaired = t.pairing_arbitrary && !one_target && !own_pairing;
            const bool play_pin = src.type == kPlayTimelineType && (exit == exits.end() || unpaired);
            if (play_pin && (editor_ids.count(t.to.raw) || t.to.slot() == 1)) {
                result.graph.raw_edges.push_back({t});
                continue;
            }
            if (exit == exits.end() || unpaired) {
                refuse(t.from.raw, "SCR.IMPORT.EXIT", node_name(t.from) + " (" + src.type + ") leaves through pin " +
                                                          std::to_string(t.pin.ordinal) + "/" + hex64(t.pin.name_hash) +
                                                          (t.pairing_arbitrary ? " (pairing arbitrary)" : "") +
                                                          ", which its editor node does not have.");
                continue;
            }
            exits_taken[from].insert(exit->ordinal);
            if (t.to == NodeId{(u64{1} << 32) | t.from.node_hash()} && (src.type != kEndType || !src.exits.empty())) continue;   // the exit stub lower() recreates
            const auto to = editor_ids.find(t.to.raw);
            if (to == editor_ids.end()) {
                refuse(t.from.raw, "SCR.IMPORT.EXIT", node_name(t.from) + " continues to " + node_name(t.to) + ", which was not imported.");
                continue;
            }
            result.graph.links.push_back({from, exit->ordinal, to->second});
        }
        // A Fork forks by every exit after 0, so its exits must be exactly the pins stock forks.
        for (const auto& [raw, forks] : fork_counts) {
            const u32 editor = editor_id(NodeId{raw});
            const GraphNode* g = editor == 0 ? nullptr : result.graph.node(editor);
            if (g == nullptr) continue;
            const std::vector<CatalogExit>& exits = node_exits(*g, *catalog.find(g->type));
            if (exits.size() != forks + 1 || exits.back().ordinal != forks) {
                refuse(raw, "SCR.IMPORT.EXIT", node_name(NodeId{raw}) + " forks " + std::to_string(forks) +
                                                   " threads, but its Fork would leave by other pins than 1 to " + std::to_string(forks) + ".");
            }
        }
        // lower() gives every exit an edge, an exit stub where nothing is linked; an exit stock routes
        // nowhere, not even to a stub, is kept open so the node gains none.
        for (GraphNode& g : result.graph.nodes) {
            if (g.raw) continue;
            const std::size_t exits = node_exits(g, *catalog.find(g.type)).size();
            // a clip's thread, and that of a step a Play Timeline plays, ends there
            if (exits_taken[g.id].empty() && (g.clip || std::any_of(result.graph.plays.begin(), result.graph.plays.end(),
                                                                    [&](const PlayLink& p) { return p.to == g.id; }))) {
                continue;
            }
            if (exits_taken[g.id].size() == exits || (g.type == kEndType && g.exits.empty())) continue;
            for (const CatalogExit& x : node_exits(g, *catalog.find(g.type))) {
                if (!exits_taken[g.id].count(x.ordinal)) g.open_exits.push_back(x.ordinal);
            }
        }
    }
};

// A vector output wired into a number variable's Set Variable stores its first lane: stock's accessor
// assembles the vector and returns its first four bytes (53da8033's expression_2f5eb9b2_value returns
// size.x). A game node's number input is different: its accessor copies the whole vector over that member
// and the ones after it (7ac74478's tint into tintr, tintg, tintb).
void wire_first_lane_into_numbers(AuthoredGraph& g, const NodeCatalog& catalog) {
    if (lift_kind_off("wire_first_lane_into_numbers")) return;
    const auto stores_variable = [&](u32 node) {
        const GraphNode* n = g.node(node);
        const NodeTypeInfo* e = n ? catalog.find(n->type) : nullptr;
        return e != nullptr && e->role == NodeRole::SetVariable;
    };
    const auto port_type = [&](u32 node, const std::string& name, bool output) -> std::optional<PinType> {
        for (const CatalogPort& p : node_ports(g, catalog, node)) {
            if (p.name == name && p.output == output) return p.type;
        }
        return std::nullopt;
    };
    for (DataLink& l : g.data) {
        if (!stores_variable(l.to)) continue;
        const auto from = port_type(l.from, l.out_port, true);
        if ((from != PinType::Real2 && from != PinType::Vector) || port_type(l.to, l.in_port, false) != PinType::Real) continue;
        if (port_type(l.from, l.out_port + ".x", true) == PinType::Real) l.out_port += ".x";
    }
}

Importer import_pass(const ScriptGraph& lifted, const NodeCatalog& catalog, const std::set<u64>& raw_nodes,
                     const std::set<u64>& raw_functions, const std::map<u64, std::vector<std::string>>& reasons) {
    Importer im{lifted, catalog, raw_nodes, raw_functions, reasons, {}};
    const bool unbound_off = lift_kind_off("unbound_node_class");
    for (const NodeTypeInfo& e : catalog.entries()) {
        if (!e.module_class.empty()) im.by_class.emplace(e.module_class, &e);
        if (e.bind_class.empty()) continue;
        const auto s = catalog.schema().find(e.bind_class);
        if (unbound_off && s != catalog.schema().end() && s->second.unbound) continue;
        im.by_class.emplace(e.bind_class, &e);
    }
    im.import_variables();
    im.import_functions();
    // The lift carries what a canvas variable-name node names as its reader's variable edge, and codegen
    // compiles the node to nothing, so the graph keeps the read without the node.
    for (const NodeInstance& n : lifted.nodes) {
        if (detail::is_variable_reference(n, catalog.schema())) im.var_refs.insert(n.id.raw);
    }
    // A string constant or other operand MSVC folded into its reader's accessor is an orphan in the
    // lift: the reader's input holds the value, and codegen emits nothing for the node.
    const std::set<u64> operands = detail::inlined_operands(lifted, catalog.schema());
    for (const NodeInstance& n : lifted.nodes) {
        if (operands.count(n.id.raw) && !n.has_execute_body && n.type_class.rfind("UNEMITTED_", 0) != 0) im.inlined_operands.insert(n.id.raw);
    }
    im.assign_editor_ids();
    im.index_operators();
    im.index_gated_listeners();
    for (const NodeInstance& n : lifted.nodes) im.import_node(n);
    im.verify_operator_roots();
    for (const AccessorOrder& o : lifted.accessor_orders) {
        const u32 editor = im.editor_id(o.node);
        const GraphNode* g = editor == 0 ? nullptr : im.result.graph.node(editor);
        if (g != nullptr && !g->raw) im.result.graph.accessor_orders.push_back({editor, o.ports});
    }
    for (const PlayLink& p : im.pending_plays) {
        if (im.imported.count(p.from)) im.result.graph.plays.push_back(p);
    }
    im.assign_function_entries();
    im.import_links();
    im.store_call_outputs();
    wire_first_lane_into_numbers(im.result.graph, catalog);
    return im;
}

}  // namespace

// The data lift binds no constructor value equal to the start the generated code assumes (~0 for an
// 8-byte symbol, zero for a number or flag; data_edges' ctor members), so an engine expression input with
// no literal, wire or read holds exactly that value in stock: an unused Select slot, for one.
static void fill_implicit_expression_inputs(AuthoredGraph& g, const NodeCatalog& catalog) {
    std::set<std::pair<u32, std::string>> fed;
    for (const DataLink& l : g.data) fed.emplace(l.to, l.in_port);
    for (const VariableRead& r : g.reads) fed.emplace(r.node, r.port);
    for (GraphNode& n : g.nodes) {
        const NodeTypeInfo* e = n.raw ? nullptr : catalog.find(n.type);
        if (e == nullptr || !e->is_expression || n.clip) continue;
        for (const CatalogPort& p : e->ports) {
            if (p.output || n.literals.contains(p.name) || fed.contains({n.id, p.name})) continue;
            switch (p.type) {
                case PinType::Symbol:
                case PinType::SoundSymbol: n.literals[p.name] = Literal{p.type, ~u64{0}, {}}; break;
                case PinType::Int:
                case PinType::Real:
                case PinType::Bool:
                case PinType::Real2:       n.literals[p.name] = Literal{p.type, 0, {}}; break;
                case PinType::Actor:
                    if (!lift_kind_off("implicit_actor_inputs")) n.literals[p.name] = Literal{p.type, kMissingActor, {}, false, true};
                    break;
                default:                   break;
            }
        }
    }
}

static Result<ImportResult> import_named(const ScriptGraph& lifted, const NodeCatalog& catalog, bool named);

Result<ImportResult> import_stock_graph(const ScriptGraph& lifted, const NodeCatalog& catalog, std::string_view graph_name) {
    return import_named(lifted, catalog, !graph_name.empty());
}

Result<ImportResult> import_stock_graph(const ScriptGraph& lifted, const NodeCatalog& catalog, std::optional<u64> stock_graph) {
    return import_named(lifted, catalog, stock_graph.has_value());
}

static Result<ImportResult> import_named(const ScriptGraph& lifted, const NodeCatalog& catalog, bool named) {
    if (!named) {
        return std::vector{Diagnostic{Severity::Blocking, "SCR.IMPORT.NAME", "An imported graph needs a name.", std::string(lifted.asset)}};
    }
    // Every refused construct is carried verbatim as a Raw node or function. Carrying one can refuse a
    // neighbour (a wire out of it, a call into a carried function), so passes repeat until none refuses.
    std::set<u64> raw_nodes, raw_functions;
    std::map<u64, std::vector<std::string>> reasons;
    for (;;) {
        Importer im = import_pass(lifted, catalog, raw_nodes, raw_functions, reasons);
        const std::size_t before = raw_nodes.size() + raw_functions.size();
        for (const auto& [node, sentences] : im.node_reasons) {
            raw_nodes.insert(node);
            std::vector<std::string>& kept = reasons[node];
            for (const std::string& s : sentences) {
                if (std::find(kept.begin(), kept.end(), s) == kept.end()) kept.push_back(s);
            }
        }
        raw_functions.insert(im.refused_functions.begin(), im.refused_functions.end());
        // A Raw node keeps its wires verbatim, so a variable-name node wired into one is carried with it.
        bool carried_names = false;
        if (!lift_kind_off("import_raw_name_source")) {
            for (const DataEdge& d : lifted.data_edges) {
                if (!raw_nodes.count(d.dst.node.raw) || !im.var_refs.count(d.src.node.raw) || !raw_nodes.insert(d.src.node.raw).second) continue;
                reasons[d.src.node.raw].push_back("names a variable for a Raw node it is wired into.");
                carried_names = true;
            }
        }
        if ((carried_names || !im.result.refusals.empty()) && raw_nodes.size() + raw_functions.size() > before) continue;

        AuthoredGraph& g = im.result.graph;
        g.thread_count = lifted.thread_sizing.thread_count;
        g.thread_data_count = lifted.thread_sizing.thread_data_count;
        g.save_counters = lifted.save_counters;
        g.node_traces = lifted.node_traces;
        if (!raw_nodes.empty() || !g.raw_functions.empty() || !g.raw_variables.empty()) g.literal_pool = lifted.literal_pool;
        std::vector<u64> entries;
        for (const NodeInstance& n : lifted.nodes) {
            const bool listens = std::any_of(n.port_values.begin(), n.port_values.end(), [](const auto& p) { return p.first == "listen.event"; });
            if (n.type_class == "FLOW_AUTORUN" || n.type_class == "FLOW_ONEVENT" || listens) entries.push_back(n.id.raw);
        }
        // the listening entries keep their slots but take them in stock's test order
        std::map<u64, std::size_t> tested;
        for (const NodeId id : lifted.listener_order) tested.emplace(id.raw, tested.size());
        std::vector<std::size_t> slots;
        std::vector<u64> listening;
        for (std::size_t k = 0; k < entries.size(); ++k) {
            if (!tested.count(entries[k])) continue;
            slots.push_back(k);
            listening.push_back(entries[k]);
        }
        std::sort(listening.begin(), listening.end(), [&](u64 a, u64 b) { return tested[a] < tested[b]; });
        for (std::size_t k = 0; k < slots.size(); ++k) entries[slots[k]] = listening[k];
        g.entry_order = std::move(entries);
        fill_implicit_expression_inputs(g, catalog);
        std::sort(g.nodes.begin(), g.nodes.end(), [](const GraphNode& a, const GraphNode& b) { return a.id < b.id; });
        LayoutOptions layout;
        layout.catalog = &catalog;
        layout.collapse_large_lanes = true;
        g = auto_layout(g, layout);
        if (g.thread_count != 0) g.stock_last_id = g.next_id() - 1;
        return std::move(im.result);
    }
}

AuthoredGraph layout_layers(AuthoredGraph g) {
    std::sort(g.nodes.begin(), g.nodes.end(), [](const GraphNode& a, const GraphNode& b) { return a.id < b.id; });
    std::map<u32, std::vector<u32>> next;
    std::map<u32, u32> incoming;
    for (const ExecLink& l : g.links) {
        next[l.from].push_back(l.to);
        ++incoming[l.to];
    }
    // Longest path from an entry over the exec links; a back edge (a poll loop) is not followed twice.
    std::map<u32, int> column;
    std::vector<u32> queue;
    for (const GraphNode& n : g.nodes) {
        if (!incoming.count(n.id) && (n.type == kOnStartType || n.type == kOnInitializeType || n.type == kOnRunType || n.type == kOnEventType || next.count(n.id))) {
            column[n.id] = 0;
            queue.push_back(n.id);
        }
    }
    const std::size_t limit = g.nodes.size();
    for (std::size_t head = 0; head < queue.size(); ++head) {
        const u32 at = queue[head];
        for (const u32 to : next[at]) {
            const int c = column[at] + 1;
            if (column.count(to) && column[to] >= c) continue;
            if (static_cast<std::size_t>(c) > limit) continue;
            column[to] = c;
            queue.push_back(to);
        }
    }
    for (const DataLink& l : g.data) {
        if (!column.count(l.from) && column.count(l.to)) column[l.from] = column[l.to] - 1;
    }
    std::map<int, int> rows;
    constexpr float kColumn = 260.0f, kRow = 140.0f;
    for (GraphNode& n : g.nodes) {
        const int c = column.count(n.id) ? column[n.id] : -2;
        n.x = static_cast<float>(c) * kColumn;
        n.y = static_cast<float>(rows[c]++) * kRow;
    }
    return g;
}

std::string import_refusal_summary(std::span<const ImportRefusal> refusals) {
    std::map<std::string, std::size_t> codes;
    for (const ImportRefusal& r : refusals) ++codes[r.code];
    std::string out;
    for (const auto& [code, count] : codes) out += (out.empty() ? "" : ", ") + code + " x" + std::to_string(count);
    return out;
}

}  // namespace echo::script
