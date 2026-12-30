#include <echo/scripting/graph_refactor.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <map>
#include <mutex>

namespace echo::script {

namespace {

constexpr std::size_t kKindSlots = 32;

Edit refuse(std::string why) { return {std::nullopt, std::move(why)}; }
Edit refuse_unchanged(std::string why) { return {std::nullopt, std::move(why), true}; }
Edit accept(AuthoredGraph g) { return {std::move(g), {}}; }

GraphVariable* find_variable(AuthoredGraph& g, std::string_view name) {
    const auto v = std::find_if(g.variables.begin(), g.variables.end(), [&](const GraphVariable& x) { return x.name == name; });
    return v == g.variables.end() ? nullptr : &*v;
}
const GraphVariable* find_variable(const AuthoredGraph& g, std::string_view name) {
    return find_variable(const_cast<AuthoredGraph&>(g), name);
}

bool is_variable_node(const GraphNode& n) { return n.type == kGetVariableType || n.type == kSetVariableType; }

bool is_word(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'; }

void replace_word(std::string& text, std::string_view from, std::string_view to) {
    for (std::size_t at = text.find(from); at != std::string::npos; at = text.find(from, at)) {
        const std::size_t end = at + from.size();
        if ((at == 0 || !is_word(text[at - 1])) && (end == text.size() || !is_word(text[end]))) {
            text.replace(at, from.size(), to);
            at += to.size();
        } else {
            at = end;
        }
    }
}

bool node_takes(const NodeCatalog& c, VarKind k, std::string_view type) {
    Edit e = add_variable(AuthoredGraph{}, "v", k);
    if (!e.graph) return false;
    const u32 id = e.graph->next_id();
    e = add_node(*e.graph, c, type, 0, 0);
    return e.graph && set_node_variable(*e.graph, c, id, "v").graph.has_value();
}

struct KindTable {
    std::array<VariableNodes, kKindSlots> nodes{};
    std::vector<VarKind>                  offered;
};

const KindTable& kind_table(const NodeCatalog& c) {
    static std::mutex                           guard;
    static std::map<const NodeCatalog*, KindTable> tables;
    const std::lock_guard lock(guard);
    const auto [at, fresh] = tables.try_emplace(&c);
    if (fresh) {
        for (std::size_t i = 0; i < kKindSlots; ++i) {
            const VarKind k = static_cast<VarKind>(i);
            if (var_kind_name(k).empty()) continue;
            at->second.nodes[i] = {node_takes(c, k, kGetVariableType), node_takes(c, k, kSetVariableType)};
            // Flag is the member a true/false variable lowers to: one choice, not two.
            if (k != VarKind::Flag && (at->second.nodes[i].get || at->second.nodes[i].set)) at->second.offered.push_back(k);
        }
    }
    return at->second;
}

std::size_t lanes_of(VarKind k) { return vector_variable_bytes(k) / 4; }

}  // namespace

VariableNodes variable_nodes(const NodeCatalog& c, VarKind k) {
    const std::size_t i = static_cast<std::size_t>(k);
    return i < kKindSlots ? kind_table(c).nodes[i] : VariableNodes{};
}

std::span<const VarKind> offered_variable_kinds(const NodeCatalog& c) { return kind_table(c).offered; }

std::string_view variable_kind_label(VarKind k) noexcept {
    switch (k) {
        case VarKind::Real:        return "number";
        case VarKind::Int:         return "integer";
        case VarKind::Flag:
        case VarKind::Bool:        return "true/false";
        case VarKind::String:      return "text";
        case VarKind::Real2:       return "2D vector";
        case VarKind::Real3:       return "vector";
        case VarKind::Real4:       return "4D vector";
        case VarKind::SoundSymbol: return "sound";
        default:                   return var_kind_name(k);
    }
}

std::vector<VariableUse> variable_uses(const AuthoredGraph& g, std::string_view name) {
    std::vector<VariableUse> uses;
    for (const GraphNode& n : g.nodes) {
        if (is_variable_node(n) && n.variable == name) uses.push_back({n.id, {}});
    }
    for (const VariableRead& r : g.reads) {
        if (r.variable == name) uses.push_back({r.node, r.port});
    }
    return uses;
}

Edit rename_variable(const AuthoredGraph& g, std::string_view from, std::string_view to) {
    const GraphVariable* old = find_variable(g, from);
    if (old == nullptr) return refuse("There is no variable named '" + std::string(from) + "'.");
    if (from == to) return refuse_unchanged("The variable is already named '" + std::string(to) + "'.");
    // add_variable owns the naming rule; asked without `from`, so renaming back to the name its key came from is allowed
    AuthoredGraph others = g;
    std::erase_if(others.variables, [&](const GraphVariable& v) { return v.name == from; });
    if (Edit named = add_variable(others, to, VarKind::Real); !named.graph) return named;
    const u64 key = variable_key(*old);
    AuthoredGraph out = g;
    GraphVariable& v  = *find_variable(out, from);
    const std::string old_member = lowered_variable_member(v);
    v.name = std::string(to);
    // The game and the level's rows know the variable by its key, so the key outlives the name.
    v.hash = key == static_cast<u64>(rad_hash(to)) ? 0 : key;
    const std::string new_member = lowered_variable_member(v);
    for (GraphNode& n : out.nodes) {
        if (is_variable_node(n) && n.variable == from) n.variable = v.name;
    }
    if (!g_mutant_rename_misses_use) {
        for (VariableRead& r : out.reads) {
            if (r.variable == from) r.variable = v.name;
        }
    }
    for (GraphOperatorOrder& o : out.operator_orders) replace_word(o.body, old_member, new_member);
    return accept(std::move(out));
}

Edit add_variable_node(const AuthoredGraph& g, const NodeCatalog& c, std::string_view variable, bool set, float x, float y) {
    const GraphVariable* v = find_variable(g, variable);
    if (v == nullptr) return refuse("There is no variable named '" + std::string(variable) + "'.");
    const u32 id    = g.next_id();
    Edit      added = add_node(g, c, set ? kSetVariableType : kGetVariableType, x, y);
    if (!added.graph || g_mutant_drop_unbound) return added;
    return set_node_variable(*added.graph, c, id, variable);
}

std::optional<std::vector<double>> variable_numbers(const GraphVariable& v) {
    const u32 low = static_cast<u32>(v.initial.value_or(0));
    switch (v.kind) {
        case VarKind::Real: return std::vector<double>{std::bit_cast<float>(low)};
        case VarKind::Int:  return std::vector<double>{static_cast<double>(static_cast<i32>(low))};
        case VarKind::Flag:
        case VarKind::Bool: return std::vector<double>{low != 0 ? 1.0 : 0.0};
        default:            break;
    }
    const std::size_t lanes = lanes_of(v.kind);
    if (lanes == 0 || v.initial) return std::nullopt;
    std::vector<double> out(lanes, 0.0);
    if (v.initial_vector && v.initial_vector->size() == lanes * 4) {
        for (std::size_t i = 0; i < lanes; ++i) {
            float lane;
            std::memcpy(&lane, v.initial_vector->data() + i * 4, 4);
            out[i] = lane;
        }
    }
    return out;
}

Edit set_variable_numbers(const AuthoredGraph& g, std::string_view name, std::span<const double> numbers) {
    AuthoredGraph  out = g;
    GraphVariable* v   = find_variable(out, name);
    if (v == nullptr) return refuse("There is no variable named '" + std::string(name) + "'.");
    const auto was = variable_numbers(*v);
    if (!was) return refuse("A " + std::string(variable_kind_label(v->kind)) + " variable does not start with a number.");
    if (numbers.size() != was->size()) {
        return refuse("'" + v->name + "' starts with " + std::to_string(was->size()) + " number(s), not " + std::to_string(numbers.size()) + ".");
    }
    if (!std::all_of(numbers.begin(), numbers.end(), [](double d) { return std::isfinite(d); })) {
        return refuse("A starting value has to be a real number.");
    }
    const auto bits_or_none = [](u32 bits) { return bits != 0 ? std::optional<u64>(bits) : std::nullopt; };
    const double first = numbers.front();
    switch (v->kind) {
        case VarKind::Real:
            v->initial = bits_or_none(std::bit_cast<u32>(static_cast<float>(first)));
            break;
        case VarKind::Int:
            if (first != std::floor(first) || first < -2147483648.0 || first > 2147483647.0) {
                return refuse("An integer variable starts with a whole number between -2147483648 and 2147483647.");
            }
            v->initial = bits_or_none(static_cast<u32>(static_cast<i32>(first)));
            break;
        case VarKind::Flag:
        case VarKind::Bool:
            if (first != 0.0 && first != 1.0) return refuse("A true/false variable starts as 0 (false) or 1 (true).");
            v->initial = bits_or_none(first != 0.0 ? 1u : 0u);
            break;
        default: {
            std::vector<u8> lanes(numbers.size() * 4);
            bool            any = false;
            for (std::size_t i = 0; i < numbers.size(); ++i) {
                const float lane = static_cast<float>(numbers[i]);
                std::memcpy(lanes.data() + i * 4, &lane, 4);
                any = any || std::bit_cast<u32>(lane) != 0;
            }
            if (any) {
                v->initial_vector = std::move(lanes);
            } else {
                v->initial_vector.reset();
            }
        }
    }
    if (out == g) return refuse("'" + std::string(name) + "' already starts with that value.");
    return accept(std::move(out));
}

Edit promote_wire_to_variable(const AuthoredGraph& g, const NodeCatalog& c, u32 from, std::string_view out_port, u32 to,
                              std::string_view in_port, std::string_view name) {
    const bool wired = std::any_of(g.data.begin(), g.data.end(), [&](const DataLink& l) {
        return l.from == from && l.out_port == out_port && l.to == to && l.in_port == in_port;
    });
    const GraphNode* source = g.node(from);
    const GraphNode* reader = g.node(to);
    if (!wired || source == nullptr || reader == nullptr) return refuse("That wire no longer exists.");
    const NodeTypeInfo* reader_type = c.find(reader->type);
    const std::string   reader_name = "'" + (reader_type ? reader_type->friendly : reader->type) + "'";
    const bool          reached     = std::any_of(g.links.begin(), g.links.end(), [&](const ExecLink& l) { return l.to == to; });
    if (!reached) {
        return refuse(reader_name + " is not reached by a flow wire, so there is no step at which to store the value. Wire it into the flow first.");
    }
    const float x = (source->x + reader->x) / 2;
    const float y = reader->y - 120;
    std::string last;
    for (const VarKind kind : offered_variable_kinds(c)) {
        Edit step = add_variable(g, name, kind);
        if (!step.graph) return step;   // the name is the problem, whatever the kind
        const u32 store = step.graph->next_id();
        step = add_variable_node(*step.graph, c, name, true, x, y);
        if (step.graph) step = connect_data(*step.graph, c, from, out_port, store, "value");
        if (step.graph) step = connect_variable(*step.graph, c, name, to, in_port);
        if (!step.graph) {
            last = std::move(step.refusal);
            continue;
        }
        if (g_mutant_promote_unspliced) return step;
        AuthoredGraph out = std::move(*step.graph);
        for (ExecLink& l : out.links) {
            if (l.to == to) l.to = store;
        }
        const NodeTypeInfo* store_type = c.find(kSetVariableType);
        const auto&         exits      = node_exits(*out.node(store), *store_type);
        if (exits.empty()) return refuse("Set Variable has no exit to continue from.");
        return connect_exec(out, c, store, exits.front().ordinal, to);
    }
    return refuse("No kind of variable can hold what this wire carries into " + reader_name + (last.empty() ? "." : ": " + last));
}

}
