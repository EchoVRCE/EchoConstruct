#include "codegen_internal.hpp"
#include <echo/foundation/id_name.hpp>
#include <echo/scripting/lift_switches.hpp>
#include <echo/scripting/screen_buttons.hpp>

#include <algorithm>
#include <cstdio>
#include <map>
#include <optional>
#include <sstream>
#include <tuple>

namespace echo::script::detail {
namespace {

// Per variable kind: our member type, its size, and the type hash the engine passes to
// script_get_variable / script_set_variable. Sizes are the EXECUTION_DATA member sizes and the
// hashes the dispatch constants, both read from the shipped modules (`types` and
// `script_get_variable`, all 567). AssetElement's are from the two modules that declare one
// (77a743e6, f5a7322a: assetelement_t is four i64s). Bool is left out: no shipped module gave its
// member size, so it is refused rather than guessed.
struct KindInfo {
    VarKind     kind;
    const char* ctype;
    unsigned    size;
    u64         typehash;
};
constexpr KindInfo kKinds[] = {
    {VarKind::Actor, "actor_var_t", 24, 0xE32DC7DBDA9B4BA2ULL},
    {VarKind::Flag, "unsigned char", 1, 0xC8C33E483C7F1FB7ULL},
    {VarKind::Real, "float", 4, 0xC8C33E4828761FBCULL},
    {VarKind::Int, "int", 4, 0xC8E8D0B1A899ECFEULL},
    {VarKind::Symbol, "u64", 8, 0x41D2D42417210812ULL},
    {VarKind::String, "string_t", 64, 0x41D2D429082A0919ULL},
    {VarKind::Real3, "real3_t", 12, 0xE32DC7C8DC8E48E3ULL},
    {VarKind::Real4, "real4_t", 16, 0xE32DC7C8DC8E48E4ULL},
    {VarKind::Real2, "real2_t", 8, 0xE32DC7C8DC8E48E2ULL},
    {VarKind::SoundSymbol, "int", 4, 0xC9B9CF7ABAD53918ULL},
    {VarKind::Rotation, "rotation_t", 16, 0x24E280163DF68B68ULL},
    {VarKind::AssetElement, "assetelement_t", 32, 0x1EF60D6CAA3AE73AULL},
};

// Every name the shipped modules list from script_debug_names, keyed by its rad_hash; sorted.
struct StockName {
    u64         hash;
    const char* name;
};
constexpr StockName kStockDebugNames[] = {
#include "stock_debug_names.inc"
};

}  // namespace

const char* stock_debug_name(u64 hash) {
    const auto it = std::lower_bound(std::begin(kStockDebugNames), std::end(kStockDebugNames), hash,
                                     [](const StockName& s, u64 h) { return s.hash < h; });
    return it != std::end(kStockDebugNames) && it->hash == hash ? it->name : nullptr;
}

namespace {

std::string c_string(const std::string& s) {
    std::string out = "\"";
    for (const char c : s) {
        const auto byte = static_cast<unsigned char>(c);
        if (byte < 0x20 || byte >= 0x7f) {
            // octal takes at most three digits, so a following digit cannot join the escape
            out += {'\\', static_cast<char>('0' + (byte >> 6)), static_cast<char>('0' + ((byte >> 3) & 7)), static_cast<char>('0' + (byte & 7))};
            continue;
        }
        if (c == '"' || c == '\\') out += '\\';
        out += c;
    }
    return out + "\"";
}

const KindInfo* kind_info(VarKind k) {
    if (k == VarKind::AssetElement && lift_kind_off("codegen_assetelement_variable")) return nullptr;
    for (const KindInfo& i : kKinds) {
        if (i.kind == k) return &i;
    }
    return nullptr;
}

unsigned member_size(int type_code) {
    switch (type_code) {
        case 0: case 1: return 4;
        case 2: case 3: case 5: return 8;
        case 4: return 1;
        case 6: return 64;
        case 7: return 24;
        default: return 0;
    }
}

struct Var {
    std::string     name;   // the PDB spelling, which is also our member name
    const KindInfo* info{};
    u64             name_hash{};
    std::optional<u64> id_key;
};

class Planner {
public:
    Planner(const ScriptGraph& g, const SchemaTable& s, const FlowPlan& f, const std::unordered_map<std::string, std::string>& call_args)
        : g_(g), schema_(s), flow_(f), accessor_call_args_(call_args) {}

    Result<VariablePlan> run();

private:
    void refuse(const char* code, const std::string& message) {
        st_.add(block(code, g_.asset, message));
    }

    void resolve_debug_names();
    std::vector<std::pair<u64, std::vector<std::string>>> debug_lists_;
    std::string literal_array(const std::vector<u8>& bytes, bool as_text);
    std::optional<std::vector<u8>> immediate_bytes(const ConstValue&, unsigned size,
                                                   const std::string& where);
    std::optional<std::vector<u8>> value_bytes(const ConstValue&, unsigned size,
                                               const std::string& where);
    const Var* find_var(const ReferentRef&, const std::string& where);
    const PortSpec* find_port(NodeId, const std::string& port, const std::string& where);
    bool feeds_expression(NodeId node) const {
        const auto n = nodes_.find(node.raw);
        return n != nodes_.end() && is_expression_node(*n->second, schema_);
    }

    void declare_variables();
    void plan_literals();
    void plan_variable_reads();
    void plan_writes();
    void emit_globals();

    const ScriptGraph&  g_;
    const SchemaTable&  schema_;
    const FlowPlan&     flow_;
    const std::unordered_map<std::string, std::string>& accessor_call_args_;
    Status              st_;
    VariablePlan        plan_;
    std::map<std::string, Var> vars_;
    std::vector<const Var*>    order_;
    std::unordered_map<u64, const NodeInstance*> nodes_;
    std::ostringstream  arrays_;
    int                 next_array_ = 0;
    std::vector<std::string> defaults_;
    struct DelegateStart {
        std::string counter;   // the EXECUTION_DATA member
        u64         start{};
        bool operator==(const DelegateStart&) const = default;
    };
    // The change listeners on a variable: stock's script_set_variable starts them too.
    std::map<const Var*, std::vector<DelegateStart>> delegate_starts_;
};

std::string Planner::literal_array(const std::vector<u8>& bytes, bool as_text) {
    const std::string name = "lit_" + std::to_string(next_array_++);
    arrays_ << "static const " << (as_text ? "char " : "unsigned char ") << name << "["
            << bytes.size() + (as_text ? 1 : 0) << "] = {";
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        char b[8];
        std::snprintf(b, sizeof(b), "0x%02x", bytes[i]);
        arrays_ << (i == 0 ? "" : ",") << (as_text ? "(char)" : "") << b;
    }
    if (as_text) arrays_ << (bytes.empty() ? "0" : ",0");
    arrays_ << "};\n";
    return name;
}

// An immediate fills a member of `size` bytes when the bits above it are a zero or sign extension:
// the lift reports a 64-bit -1 stored into an int port as 0xFFFFFFFFFFFFFFFF.
std::optional<std::vector<u8>> Planner::immediate_bytes(const ConstValue& v, unsigned size,
                                                        const std::string& where) {
    if (size > 8) {
        if (v.bits == 0) return std::vector<u8>(size, 0);
        refuse("SCR.CODEGEN.LITERAL_TOO_WIDE",
               where + " takes " + std::to_string(size) + " bytes, and a 64-bit immediate cannot fill "
               "it. A wide value belongs in the literal pool.");
        return std::nullopt;
    }
    if (size < 8) {
        const u64 high = v.bits >> (8 * size);
        const bool sign = (v.bits >> (8 * size - 1)) & 1;
        const u64 all_ones = ~u64{0} >> (8 * size);
        if (high != 0 && !(sign && high == all_ones)) {
            refuse("SCR.CODEGEN.LITERAL_TOO_WIDE",
                   where + " is " + std::to_string(size) + " bytes wide, and its value does not fit. Truncating would change the value.");
            return std::nullopt;
        }
    }
    std::vector<u8> out(size);
    for (unsigned i = 0; i < size; ++i) out[i] = static_cast<u8>(v.bits >> (8 * i));
    return out;
}

std::optional<std::vector<u8>> Planner::value_bytes(const ConstValue& v, unsigned size,
                                                    const std::string& where) {
    if (!v.is_rdata) return immediate_bytes(v, size, where);
    const auto it = g_.literal_pool.find(v.bits);
    if (it == g_.literal_pool.end()) {
        refuse("SCR.CODEGEN.LITERAL_NOT_IN_POOL",
               where + " names a value this script does not hold, so the value is unknown.");
        return std::nullopt;
    }
    if (it->second.size() < size) {
        refuse("SCR.CODEGEN.LITERAL_SIZE",
               where + " takes " + std::to_string(size) + " bytes, and its pool entry holds " +
                   std::to_string(it->second.size()) + ".");
        return std::nullopt;
    }
    return std::vector<u8>(it->second.begin(), it->second.begin() + size);
}

const Var* Planner::find_var(const ReferentRef& r, const std::string& where) {
    const auto it = vars_.find(r.name);
    if (it == vars_.end()) {
        refuse("SCR.CODEGEN.UNDECLARED_VARIABLE",
               where + " names `" + r.name + "`, which the graph does not declare as a variable.");
        return nullptr;
    }
    return &it->second;
}

const PortSpec* Planner::find_port(NodeId node, const std::string& port, const std::string& where) {
    const auto n = nodes_.find(node.raw);
    if (n == nodes_.end()) return nullptr;   // validate() has already refused the dangling node
    const auto s = schema_.find(n->second->type_class);
    if (s == schema_.end()) return nullptr;  // the node itself is refused as NO_SCHEMA
    for (const PortSpec& p : s->second.ports) {
        if (p.name == port || port_member(p.name) == port) return &p;
    }
    refuse("SCR.CODEGEN.NO_SUCH_PORT",
           where + " targets port `" + port + "` of " + node_name(node) + ", and type `" +
               n->second->type_class + "` binds no port by that name.");
    return nullptr;
}

void Planner::declare_variables() {
    for (const ScriptVariable& v : g_.variables) {
        const std::string& name = v.ref.name;
        if (v.ref.cls != ReferentClass::Variable) {
            refuse("SCR.CODEGEN.FLOW_OBJECT",
                   "`" + name + "` is a `" + std::string(referent_class_name(v.ref.cls)) +
                       "` object: flow-control state that the flow intrinsics (S3) emit, not a "
                       "variable.");
            continue;
        }
        const KindInfo* info = v.ref.var_kind ? kind_info(*v.ref.var_kind) : nullptr;
        if (info == nullptr) {
            refuse("SCR.CODEGEN.VAR_KIND_UNMEASURED",
                   "variable `" + name + "` is of kind `" +
                       std::string(v.ref.var_kind ? var_kind_name(*v.ref.var_kind) : "?") +
                       "`, whose member size and dispatch hash no shipped module shows.");
            continue;
        }
        const std::size_t cut = name.rfind('_');
        const std::string hex = cut == std::string::npos ? std::string() : name.substr(cut + 1);
        if (hex.empty() || hex.size() > 16 ||
            hex.find_first_not_of("0123456789abcdef") != std::string::npos) {
            refuse("SCR.CODEGEN.VAR_NAME_HASH",
                   "variable `" + name + "` does not end in its lower-case hex name hash, which "
                   "is the key script_get_variable and script_set_variable are asked by.");
            continue;
        }
        if (vars_.count(name) != 0) {
            refuse("SCR.CODEGEN.VARIABLE_DECLARED_TWICE", "variable `" + name + "` is declared twice.");
            continue;
        }
        Var& var = vars_[name];
        var.name = name;
        var.info = info;
        var.name_hash = std::stoull(hex, nullptr, 16);
        var.id_key = v.id_key;
        // a key two variables of one type answer to would make the variable a set reaches depend on the
        // order the chain tests them in
        for (const Var* other : order_) {
            if (other->info->typehash != info->typehash) continue;
            const bool same_id = var.id_key && other->id_key == var.id_key;
            const bool crossed = (var.id_key && *var.id_key == other->name_hash) || (other->id_key && *other->id_key == var.name_hash);
            if (same_id || crossed) {
                refuse("SCR.CODEGEN.VAR_ID_KEY_SHARED",
                       "variables `" + other->name + "` and `" + name + "` answer to the same set key, so which one "
                       "script_set_variable writes would depend on their order.");
            }
        }
        order_.push_back(&var);

        const std::string where = "the default of `" + name + "`";
        if (info->kind == VarKind::Actor) {
            // allocate_graph's shape in every shipped module: no actor, generation 0xFFFF, and the
            // node id slot holding the variable's own name hash unless the default names another
            // (stock leaves ~0 there for some variables).
            const u64 node_id_slot = v.default_value ? v.default_value->bits : var.name_hash;
            if (v.default_value && v.default_value->is_rdata) {
                refuse("SCR.CODEGEN.ACTOR_DEFAULT", where + " is pooled data, but an actor default is its node id slot.");
                continue;
            }
            defaults_.push_back("    d->" + name + " = actor_var_t{-1, -1, 0xFFFF, static_cast<i64>(" +
                                hex_u64(node_id_slot) + ")};");
        } else if (v.default_value) {
            const auto bytes = value_bytes(*v.default_value, info->size, where);
            if (bytes) {
                defaults_.push_back("    copy_bytes(&d->" + name + ", " +
                                    literal_array(*bytes, false) + ", " +
                                    std::to_string(info->size) + ");");
            }
        } else if (info->kind == VarKind::Symbol) {
            // allocate_graph in shipped modules starts a symbol with no default as the null symbol, ~0.
            defaults_.push_back("    d->" + name + " = ~0ull;");
        }
    }
}

void Planner::plan_literals() {
    for (const LiteralBinding& lit : g_.literal_bindings) {
        if (feeds_expression(lit.dst.node)) continue;   // S4 fills an expression's inputs
        const std::string where = "the literal on " + node_name(lit.dst.node) + "." + lit.dst.port;
        const PortSpec* port = find_port(lit.dst.node, lit.dst.port, where);
        if (port == nullptr) continue;
        const std::string member = "n.m_" + port_member(port->name);
        std::vector<std::string>& out = plan_.node_inputs[lit.dst.node.raw];

        if (port->type_code == 5 || port->type_code == 6) {
            if (!lit.value.is_rdata) {
                if (lit.value.bits == 0) continue;   // an empty literal is the zeroed member
                refuse("SCR.CODEGEN.TEXT_LITERAL_NOT_IN_POOL",
                       where + " is text, and its value is an immediate rather than a pool entry.");
                continue;
            }
            const auto text = g_.literal_pool.find(lit.value.bits);
            if (text == g_.literal_pool.end()) {
                refuse("SCR.CODEGEN.LITERAL_NOT_IN_POOL",
                       where + " names pool entry " + hex_u64(lit.value.bits) +
                           ", which the graph's literal pool does not hold.");
                continue;
            }
            const std::string array = literal_array(text->second, true);
            if (port->type_code == 5) {
                out.push_back(member + " = " + array + ";");
            } else if (text->second.size() <= 63) {
                out.push_back("copy_bytes(&" + member + ", " + array + ", " +
                              std::to_string(text->second.size() + 1) + ");");
            } else {
                // Stock keeps the whole text in its image and its CFixedStringT<64> assignment
                // copies the first 63 characters (arena 08317e89's execute_node_451ccd14).
                out.push_back("copy_bytes(&" + member + ", " + array + ", 63); " + member + ".data[63] = 0;");
            }
            continue;
        }
        // An actor literal is the node id stored over the "no actor" pattern the member already
        // holds, an immediate or 8 bytes loaded from the table.
        if (port->type_code == 7 && (!lit.value.is_rdata || !lift_kind_off("codegen_actor_table_nodeid"))) {
            if (!lit.value.is_rdata) {
                out.push_back(member + ".nodeid = static_cast<i64>(" + hex_u64(lit.value.bits) + ");");
            } else if (const auto id = value_bytes(lit.value, 8, where)) {
                out.push_back("copy_bytes(&" + member + ".nodeid, " + literal_array(*id, false) + ", 8);");
            }
            continue;
        }
        const unsigned size = member_size(port->type_code);
        const auto bytes = value_bytes(lit.value, size, where);
        if (!bytes) continue;
        out.push_back("copy_bytes(&" + member + ", " + literal_array(*bytes, false) + ", " +
                      std::to_string(size) + ");");
    }
}

void Planner::plan_variable_reads() {
    const auto text_literal_bound = [&](const PortRef& dst) {
        return std::any_of(g_.literal_bindings.begin(), g_.literal_bindings.end(), [&](const LiteralBinding& b) {
            return b.dst.node == dst.node && b.dst.port == dst.port && b.value.is_rdata;
        });
    };
    for (const VariablePortEdge& e : g_.variable_port_edges) {
        const std::string where = "variable `" + e.referent.name + "` into " +
                                  node_name(e.dst.node) + "." + e.dst.port;
        const Var* var = find_var(e.referent, where);
        if (var == nullptr) continue;
        const auto node = nodes_.find(e.dst.node.raw);
        if (node == nodes_.end() || feeds_expression(e.dst.node)) continue;
        // S3 plans these reads: an intrinsic's inputs, and a listener's actor filter on any node
        if (is_flow_intrinsic(node->second->type_class) || e.dst.port.rfind("listen.", 0) == 0) continue;
        const auto schema = schema_.find(node->second->type_class);
        if (schema == schema_.end()) continue;

        const std::string src = "d->" + var->name;
        std::vector<std::string>& out = plan_.node_inputs[e.dst.node.raw];
        if (e.dst.port.ends_with(".nodeid")) {
            const std::string base = e.dst.port.substr(0, e.dst.port.size() - 7);
            const PortSpec* actor = nullptr;
            for (const PortSpec& p : schema->second.ports) {
                if (p.name == base || port_member(p.name) == base) actor = &p;
            }
            if (actor == nullptr || actor->type_code != 7 || var->info->kind != VarKind::Actor) {
                refuse("SCR.CODEGEN.VAR_PORT_TYPE", where + ": only an actor variable's node id rebuilds an actor input.");
                continue;
            }
            // the shipped body keeps the variable's node id and resets the resolved fields to no actor
            out.push_back("n.m_" + port_member(actor->name) + " = actor_var_t{-1, -1, 0xFFFF, " + src + ".nodeid};");
            continue;
        }
        const PortSpec* port = nullptr;
        for (const PortSpec& p : schema->second.ports) {
            if (p.name == e.dst.port || port_member(p.name) == e.dst.port) port = &p;
        }
        if (port != nullptr) {
            const std::string member = "n.m_" + port_member(port->name);
            const VarKind k = var->info->kind;
            const int c = port->type_code;
            if (c == 5 && !lift_kind_off("codegen_text_port_literal_wins")) {
                // Stock's compiler hands a wired text port its literal, plan_literals' pool text, and ignores the
                // wire: 346ee5436c2e559e's Set Tip copies the variable to a stack string nothing reads. With no
                // literal it passes the empty text, not the zeroed member that an unwired empty literal leaves.
                if (!text_literal_bound(e.dst)) out.push_back(member + " = " + literal_array({}, true) + ";");
            } else if (c == 5 && k == VarKind::String) {
                out.push_back(member + " = reinterpret_cast<const char*>(&" + src + ");");
            // Actor into a symbol port passes the node id alone; the shipped bodies read
            // `variable_actor_<h>.nodeid` for exactly those ports.
            } else if (k == VarKind::Actor && c == 2) {
                out.push_back(member + " = static_cast<u64>(" + src + ".nodeid);");
            } else if (k == VarKind::Symbol && c == 7) {
                // the converse (d33ecb0e14503cb0's Play Sound): the symbol stored over the actor's node id
                out.push_back(member + ".nodeid = static_cast<i64>(" + src + ");");
            } else if (k == VarKind::SoundSymbol && c == 3) {
                // a sound symbol variable is 4 bytes; the shipped body copies those 4 over the port's
                // (68dee2a09e766aa4's Wwise Event2 D: soundname takes the variable's low 4 bytes)
                if (!lift_kind_off("codegen_soundsymbol_var_port")) out.push_back("copy_bytes(&" + member + ", &" + src + ", 4);");
            } else if ((k == VarKind::Actor && c == 7) || (k == VarKind::Symbol && c == 2) ||
                       (k == VarKind::Real && c == 1) || (k == VarKind::Int && c == 0) ||
                       (k == VarKind::Flag && c == 4) || (k == VarKind::String && c == 6)) {
                out.push_back(member + " = " + src + ";");
            } else {
                refuse("SCR.CODEGEN.VAR_PORT_TYPE",
                       where + ": a `" + std::string(var_kind_name(k)) +
                           "` variable into a type-code " + std::to_string(c) +
                           " port is a conversion no shipped body shows.");
            }
            continue;
        }
        // A vector variable feeds the component ports `<port>.x`, `.y`, ... one float each. A port with fewer
        // lanes takes the variable's leading ones: stock's accessor copies x, y, z of a real4 and drops w.
        const char* components = var->info->kind == VarKind::Real2   ? "xy"
                                 : var->info->kind == VarKind::Real3 ? "xyz"
                                 : var->info->kind == VarKind::Real4 ? "xyzw"
                                                                     : "";
        std::vector<std::string> lines;
        for (const char* c = components; *c != '\0'; ++c) {
            const std::string want = e.dst.port + "_" + *c;
            for (const PortSpec& p : schema->second.ports) {
                if (port_member(p.name) == want && p.type_code == 1) {
                    lines.push_back("n.m_" + want + " = " + src + "." + *c + ";");
                }
            }
        }
        const std::size_t width = std::char_traits<char>::length(components);
        const bool leading = lines.size() >= 2 && lines.size() < width && !lift_kind_off("vector_var_leading_lanes") &&
                             lines.back().starts_with("n.m_" + e.dst.port + "_" + components[lines.size() - 1] + " ");
        if (lines.empty() || (lines.size() != width && !leading)) {
            refuse("SCR.CODEGEN.NO_SUCH_PORT",
                   where + ": type `" + node->second->type_class + "` has no port `" + e.dst.port +
                       "` and no float component ports for it.");
            continue;
        }
        out.insert(out.end(), lines.begin(), lines.end());
    }
}

void Planner::plan_writes() {
    std::set<std::tuple<u64, std::string, std::string>> expression_writes;
    std::set<std::tuple<u64, std::string, u64, u64, u64>> lane_writes;
    for (const VariableWriteEdge& w : g_.variable_writes) {
        const std::string where = "the write to `" + w.referent.name + "` in " + w.body;
        const std::string prefix = "execute_node_";
        std::optional<u64> raw;
        if (w.body.rfind(prefix, 0) == 0 && w.body.size() > prefix.size() &&
            w.body.size() <= prefix.size() + 16 &&
            w.body.find_first_not_of("0123456789abcdef", prefix.size()) == std::string::npos) {
            raw = std::stoull(w.body.substr(prefix.size()), nullptr, 16);
        }
        const auto node = raw ? nodes_.find(*raw) : nodes_.end();
        if (node == nodes_.end()) {
            refuse("SCR.CODEGEN.WRITE_WITHOUT_NODE",
                   where + ": the writing body is not the entry point of any node in the graph.");
            continue;
        }
        if (!is_set_variable(*node->second)) {
            refuse("SCR.CODEGEN.WRITE_FROM_BOUND_NODE",
                   where + ": the writer is a `" + node->second->type_class +
                       "` node. Shipped writes come from set-variable nodes with no Bind class; a "
                       "bound node writing a variable is a shape not measured.");
            continue;
        }
        if (w.referent.cls == ReferentClass::VariableDelegate) {
            refuse("SCR.CODEGEN.DELEGATE_COUNTER_WRITE",
                   where + ": only a set-variable that starts its variable's change listener counts with it, and this "
                           "body was not read as one.");
            continue;
        }
        const Var* var = find_var(w.referent, where);
        if (var == nullptr) continue;
        const unsigned size = var->info->size;
        const std::string dst = "d->" + var->name;
        std::vector<std::string>& out = plan_.writes[*raw];

        // Stock starts the listener before the store, when the value changes and none is running.
        std::optional<u64> delegate_node, delegate_key, delegate_start;
        for (const auto& [port, v] : node->second->port_values) {
            if (port == "delegate.node") delegate_node = v.bits;
            else if (port == "delegate.key") delegate_key = v.bits;
            else if (port == "delegate.start") delegate_start = v.bits;
        }
        if (delegate_node || delegate_key || delegate_start) {
            const auto counter = std::find_if(flow_.saved_counters.begin(), flow_.saved_counters.end(), [&](const FlowPlan::SavedCounter& c) {
                return c.variable && delegate_node && delegate_key && c.group == *delegate_node && c.key == *delegate_key;
            });
            const bool comparable = var->info->kind == VarKind::Flag || var->info->kind == VarKind::Int;
            if (!delegate_start || counter == flow_.saved_counters.end() || !comparable || w.source.kind != PlaceKind::Const ||
                w.source.width != size || w.source.at != 0) {
                refuse("SCR.CODEGEN.DELEGATE_WRITE",
                       where + " starts its variable's change listener; codegen emits that for a whole constant flag or int "
                               "write whose listener counter the graph saves.");
                continue;
            }
            const std::string c = "d->" + counter->member;
            if (!lift_kind_off("codegen_variable_delegate")) {
                out.push_back("if (" + c + " < 1 && " + dst + " != static_cast<" + var->info->ctype + ">(" +
                              hex_u64(w.source.bits & (~u64{0} >> (64 - 8 * size))) +
                              ")) { EXECUTION_THREAD* s = start_thread(t.graph, static_cast<i64>(" + hex_u64(*delegate_start) +
                              ")); if (s) { ++" + c + "; s->event_sentinel = &" + c + "; } }");
                plan_.writes_start_threads = true;
                plan_.shapes.push_back({*raw, "delegate.start=1"});
                std::vector<DelegateStart>& starts = delegate_starts_[var];
                const DelegateStart ds{counter->member, *delegate_start};
                if (std::ranges::find(starts, ds) == starts.end()) starts.push_back(ds);
            }
        }

        if (var->info->kind == VarKind::String && w.source.kind == PlaceKind::RData) {
            const auto text = g_.literal_pool.find(w.source.bits);
            if (text == g_.literal_pool.end()) {
                refuse("SCR.CODEGEN.LITERAL_NOT_IN_POOL",
                       where + " names a value this script does not hold.");
                continue;
            }
            // CFixedStringT<64> keeps at most 63 characters and a terminator
            const std::size_t n = std::min<std::size_t>(text->second.size(), 63);
            out.push_back("copy_bytes(&" + dst + ", " + literal_array(text->second, true) + ", " + std::to_string(n) + "); " +
                          dst + ".data[" + std::to_string(n) + "] = 0;");
            continue;
        }
        switch (w.source.kind) {
            case PlaceKind::Const:
            case PlaceKind::RData: {
                // The lift's width is the width of the store it saw. A narrower store is one lane of a
                // vector (a rotation's w = 1 stored beside the accessor's x, y, z) and is emitted at its width.
                const bool lane = w.source.width < size && w.source.at + w.source.width <= size &&
                                  !lift_kind_off("codegen_vector_lane_write");
                if (lane) {
                    // The accessor copy below writes all 16 bytes where stock may store fewer, so a lane
                    // stored before an accessor copy that is still to be emitted would be overwritten.
                    const auto later_copy = std::find_if(g_.variable_writes.begin() + (&w - g_.variable_writes.data()) + 1,
                                                         g_.variable_writes.end(), [&](const VariableWriteEdge& o) {
                        return o.body == w.body && o.referent.name == w.referent.name &&
                               o.source.kind == PlaceKind::Expression &&
                               !expression_writes.contains({*raw, var->name, o.source.name});
                    });
                    if (later_copy != g_.variable_writes.end()) {
                        refuse("SCR.CODEGEN.WRITE_LANE_ORDER",
                               where + " stores " + std::to_string(w.source.width) + " bytes at byte " +
                                   std::to_string(w.source.at) + " before the copy from `" + later_copy->source.name +
                                   "`, which codegen emits whole.");
                        break;
                    }
                    if (!lane_writes.insert({*raw, var->name, w.source.at, w.source.width, w.source.bits}).second) break;
                    const auto bytes =
                        value_bytes(ConstValue{w.source.kind == PlaceKind::RData, w.source.bits}, w.source.width, where);
                    if (!bytes) break;
                    out.push_back("copy_bytes(reinterpret_cast<char*>(&" + dst + ") + " + std::to_string(w.source.at) +
                                  ", " + literal_array(*bytes, false) + ", " + std::to_string(w.source.width) + ");");
                    break;
                }
                if (w.source.width != size || w.source.at != 0) {
                    refuse("SCR.CODEGEN.WRITE_PARTIAL",
                           where + " stores " + std::to_string(w.source.width) + " of the " + std::to_string(size) +
                               " bytes at byte " + std::to_string(w.source.at) + "; a Set Variable writes a variable whole.");
                    break;
                }
                const auto bytes =
                    value_bytes(ConstValue{w.source.kind == PlaceKind::RData, w.source.bits}, size, where);
                if (bytes) {
                    out.push_back("copy_bytes(&" + dst + ", " + literal_array(*bytes, false) + ", " +
                                  std::to_string(size) + ");");
                }
                break;
            }
            case PlaceKind::Param:
                if (var->info->kind == VarKind::Actor && w.source.width == 8) {
                    // stock's actor parameter is a nodeid; idx, poolidx and genidx's low half become -1
                    out.push_back(dst + ".nodeid = *reinterpret_cast<const i64*>(static_cast<const char*>(t.functioncalldata) + " +
                                  std::to_string(w.source.bits) + "); copy_bytes(reinterpret_cast<char*>(&" + dst +
                                  ") + 8, \"\\xff\\xff\\xff\\xff\\xff\\xff\", 6);");
                    break;
                }
                if (w.source.width != size) {
                    refuse("SCR.CODEGEN.WRITE_PARAMETER",
                           where + " copies " + std::to_string(w.source.width) + " bytes of the function's parameters into `" +
                               var->name + "`, which holds " + std::to_string(size) + ".");
                    break;
                }
                out.push_back("copy_bytes(&" + dst + ", static_cast<const char*>(t.functioncalldata) + " +
                              std::to_string(w.source.bits) + ", " + std::to_string(size) + ");");
                break;
            case PlaceKind::Referent: {
                const Var* src = find_var(w.source.referent, where);
                if (src == nullptr) break;
                if (var->info->kind == VarKind::Actor && src->info->kind == VarKind::Symbol &&
                    !lift_kind_off("codegen_actor_from_symbol_var")) {
                    // stock stores the symbol (a node id) as the actor's nodeid; idx, poolidx and genidx's low half become -1
                    out.push_back(dst + ".nodeid = static_cast<i64>(d->" + src->name + "); copy_bytes(reinterpret_cast<char*>(&" +
                                  dst + ") + 8, \"\\xff\\xff\\xff\\xff\\xff\\xff\", 6);");
                    break;
                }
                if (src->info != var->info) {
                    refuse("SCR.CODEGEN.WRITE_KIND_MISMATCH",
                           where + " copies from `" + src->name + "`, a variable of another kind.");
                    break;
                }
                out.push_back(dst + " = d->" + src->name + ";");
                break;
            }
            // The accessor codegen_expr emits under the stock name; it refuses a write it cannot feed.
            // A result wider than one store (a vector, an actor) is lifted once per store that
            // copies it out; stock calls the accessor once. The delayed-init form yields between the
            // call and the store.
            case PlaceKind::Expression: {
                if (!expression_writes.insert({*raw, var->name, w.source.name}).second) break;
                // A real parameter copy lifts as a Param write; an accessor read as bare parameter lanes is a
                // body the lift misread (961fcc53 computes its value with engine calls).
                const auto value_lanes = [&](bool params_only) {
                    return std::count_if(g_.expression_roots.begin(), g_.expression_roots.end(), [&](const ExpressionRoot& r) {
                        return r.dst.node.raw == *raw && r.dst.port.starts_with("value.") &&
                               (!params_only || (r.body.starts_with("op:f;fparam f ") && r.body.find(';', 5) == std::string::npos));
                    });
                };
                if (const auto lanes = value_lanes(false); lanes >= 2 && value_lanes(true) == lanes) {
                    refuse("SCR.CODEGEN.WRITE_PARAMETER_ACCESSOR",
                           where + ": its value accessor reads only the calling function's parameter lanes, which a parameter "
                                   "copy stores without an accessor; the accessor's own work was not lifted.");
                    break;
                }
                const auto& ports = node->second->port_values;
                const bool delayed = std::any_of(ports.begin(), ports.end(), [](const auto& p) {
                    const auto& [port, v] = p;
                    return port == "delayinit" && v.bits != 0;
                });
                // stock's set-variable body passes an accessor that reads its argument the input's literal
                const auto args = accessor_call_args_.find(w.source.name);
                const std::string call = "{ const auto v = " + w.source.name + (args == accessor_call_args_.end() ? std::string("(t)") : args->second) +
                                         "; " + (delayed ? "if (t.needsdelayinit) return -1; " : "");
                if (var->info->kind == VarKind::Actor && w.source.width == 8) {
                    // stock's actor from an expression is its node id; idx, poolidx and genidx's low half become -1
                    out.push_back(call + "static_assert(sizeof(v) == 8); copy_bytes(&" + dst + ".nodeid, &v, 8); copy_bytes(reinterpret_cast<char*>(&" +
                                  dst + ") + 8, \"\\xff\\xff\\xff\\xff\\xff\\xff\", 6); }");
                    break;
                }
                out.push_back(call + "static_assert(sizeof(v) == " + std::to_string(size) + "); copy_bytes(&" + dst +
                              ", &v, " + std::to_string(size) + "); }");
                break;
            }
            default:
                refuse("SCR.CODEGEN.WRITE_SOURCE",
                       where + " stores a `" + std::string(place_kind_name(w.source.kind)) +
                           "` place: an expression result or an operand the lift could not name. "
                           "Expressions are S4's channel.");
                break;
        }
    }
}

void Planner::emit_globals() {
    std::ostringstream o;
    o << "struct real2_t { float x, y; };\n"
      << "struct real3_t { float x, y, z; };\n"
      << "struct real4_t { float x, y, z, w; };\n"
      << "struct rotation_t { float x, y, z, w; };\n"
      << "struct assetelement_t { i64 assettype, assetname, elementname, elementtype; };\n"
      << "static void copy_bytes(void* dst, const void* src, int n) {\n"
      << "    for (int i = 0; i < n; ++i)\n"
      << "        static_cast<unsigned char*>(dst)[i] = static_cast<const unsigned char*>(src)[i];\n"
      << "}\n\n"
      << arrays_.str() << "\n";

    if (!flow_.shuffles.empty()) {
        o << "namespace NRadUtils {\n"
          << "template <class T, class R> void Shuffle(T* a, int n, R& randfn) {\n"
          << "    for (int i = n - 1; i > 0; --i) {\n"
          << "        const int j = static_cast<int>(randfn() % static_cast<unsigned>(i + 1));\n"
          << "        const T x = a[j];\n"
          << "        a[j] = a[i];\n"
          << "        a[i] = x;\n"
          << "    }\n"
          << "}\n"
          << "}\n\n";
    }
    o << "struct EXECUTION_DATA {\n";
    for (const Var* v : order_) {
        o << "    " << v->info->ctype << " " << v->name << ";\n";
        plan_.saved.push_back({v->name, v->info->kind, v->name_hash});
    }
    for (const std::string& m : flow_.data_members) o << "    " << m << "\n";
    if (order_.empty() && flow_.data_members.empty()) o << "    int no_variables_;\n";
    o << "};\n\n";

    // allocate_graph's shape: the data block, then each thread armed idle with its node buffer.
    // Only the thread fields stock writes are written; start_thread owns the rest.
    o << "using AllocFn = void* (*)(void*, u64);\n"
      << "static void init_allocate(EXECUTION_GRAPH* g) {\n"
      << "    const AllocFn alloc = reinterpret_cast<AllocFn>(g->alloc);\n"
      << "    EXECUTION_DATA* d = static_cast<EXECUTION_DATA*>(alloc(g->context, sizeof(EXECUTION_DATA)));\n"
      << "    g->data = d;\n"
      << "    for (unsigned i = 0; i < sizeof(EXECUTION_DATA); ++i) reinterpret_cast<unsigned char*>(d)[i] = 0;\n";
    for (const std::string& line : defaults_) o << line << "\n";
    const std::string tc = std::to_string(flow_.thread_count);
    const std::string tdc = std::to_string(flow_.thread_data_count);
    o << "    g->threads = static_cast<EXECUTION_THREAD*>(alloc(g->context, " << tc << " * sizeof(EXECUTION_THREAD)));\n"
      << "    g->threaddata = alloc(g->context, " << tdc << " * sizeof(EXECUTION_THREAD_DATA));\n"
      << "    for (unsigned i = 0; i < " << tdc << " * sizeof(EXECUTION_THREAD_DATA); ++i) static_cast<unsigned char*>(g->threaddata)[i] = 0;\n"
      << "    for (int k = 0; k < " << tc << "; ++k) {\n"
      << "        EXECUTION_THREAD& t = g->threads[k];\n"
      << "        t.graph = g;\n"
      << "        t.data = nullptr;\n"
      << "        t.currentnode = -1;\n"
      << "        t.nodestate = 0;\n"
      << "        t.spawntime = t.timelinestarttime = t.starttime = g->gametime;\n"
      << "        t.endtime = 0;\n"
      << "        t.spawnedthread = -1;\n"
      << "        t.timeline_sentinel = t.event_sentinel = t.function_complete_sentinel = nullptr;\n"
      << "        t.function_semaphor_sentinel = t.while_sentinel = t.forloop_sentinel = nullptr;\n"
      << "        t.repeat_sentinel = t.r15playcinobjective_sentinel = nullptr;\n"
      << "        t.iteratorcount = 0;\n"
      << "        t.nodebuffer = alloc(g->context, static_cast<u64>(static_cast<unsigned>(g->nodesize)));\n"
      << "    }\n"
      << "    g->aborting = false;\n"
      << "    g->loadedsave = false;\n"
      << "    g->initstarted = false;\n";
    // initialize_graph's first deal, seeded by the graph seed and the node's low 32 bits
    for (const FlowPlan::Shuffle& s : flow_.shuffles) {
        if (s.count == 1) continue;
        const std::string out = "d->" + shuffle_member("out", s.node), rng = "d->" + shuffle_member("rng", s.node);
        o << "    for (int i = 0; i < " << s.count << "; ++i) " << out << "[i] = i;\n"
          << "    d->" << shuffle_member("idx", s.node) << " = 0;\n"
          << "    " << rng << ".init(static_cast<unsigned>(g->seed) ^ " << (s.node & 0xffffffffull) << "u);\n"
          << "    NRadUtils::Shuffle(" << out << ", " << s.count << ", " << rng << ");\n";
    }
    o << "}\n\n";

    if (!delegate_starts_.empty()) o << "static EXECUTION_THREAD* start_thread(EXECUTION_GRAPH* g, i64 node);\n\n";
    // The engine asks by (type hash, name hash) and gets 1 when the variable exists, 0 otherwise.
    o << "static int script_get_variable(EXECUTION_GRAPH* g, i64 name, i64 type, void* value) {\n";
    if (!order_.empty()) o << "    EXECUTION_DATA* d = g->data;\n";
    for (const Var* v : order_) {
        o << "    if (static_cast<u64>(type) == " << hex_u64(v->info->typehash)
          << " && static_cast<u64>(name) == " << hex_u64(v->name_hash) << ") { ";
        // a string travels by pointer, as stock's exports pass it: get hands out the variable's own text
        if (v->info->kind == VarKind::String) {
            o << "*static_cast<char**>(value) = d->" << v->name << ".data; return 1; }\n";
        } else {
            o << "copy_bytes(value, &d->" << v->name << ", " << v->info->size << "); return 1; }\n";
        }
    }
    if (order_.empty()) o << "    (void)g; (void)name; (void)type; (void)value;\n";
    o << "    return 0;\n}\n\n"
      << "static int script_set_variable(EXECUTION_GRAPH* g, i64 name, i64 type, void* value, bool* delegated, i64 id) {\n";
    if (!order_.empty()) o << "    EXECUTION_DATA* d = g->data;\n";
    if (delegate_starts_.empty()) o << "    (void)delegated;\n";
    if (std::none_of(order_.begin(), order_.end(), [](const Var* v) { return v->id_key.has_value(); })) o << "    (void)id;\n";
    // The engine sets by the CR row's name or its id, and a row two variables of one type answer to
    // lands in the one tested first: the compiler tests them in ascending signed name hash.
    std::vector<const Var*> set_order(order_.begin(), order_.end());
    std::ranges::stable_sort(set_order, {}, [](const Var* v) { return static_cast<i64>(v->name_hash); });
    for (const Var* v : set_order) {
        o << "    if (static_cast<u64>(type) == " << hex_u64(v->info->typehash) << " && (static_cast<u64>(name) == "
          << hex_u64(v->name_hash);
        if (v->id_key) o << " || static_cast<u64>(id) == " << hex_u64(*v->id_key);
        o << ")) { ";
        // Stock compares the raw incoming value, starts each idle listener on a change, and reports the
        // variable as delegated whether or not one started.
        if (const auto it = delegate_starts_.find(v); it != delegate_starts_.end()) {
            const std::string incoming = "*static_cast<const " + std::string(v->info->ctype) + "*>(value)";
            for (const DelegateStart& ds : it->second) {
                const std::string c = "d->" + ds.counter;
                o << "if (" << c << " < 1 && d->" << v->name << " != " << incoming
                  << ") { EXECUTION_THREAD* s = start_thread(g, static_cast<i64>(" << hex_u64(ds.start) << ")); if (s) { ++" << c
                  << "; s->event_sentinel = &" << c << "; } } ";
            }
            o << "*delegated = true; ";
        }
        // set assigns from a `const char*` as CFixedStringT<64> does: at most 63 characters, none on self-assignment
        if (v->info->kind == VarKind::String) {
            o << "const char* src = *static_cast<const char* const*>(value); char* dst = d->" << v->name
              << ".data; if (dst != src) { unsigned n = 0; for (; n < 63 && src[n] != 0; ++n) dst[n] = src[n]; "
                 "dst[n] = 0; } return 1; }\n";
        } else if (v->info->kind == VarKind::Flag) {
            // stock stores a flag as `*value != 0`, never the raw byte
            o << "d->" << v->name << " = *static_cast<const unsigned char*>(value) != 0; return 1; }\n";
        } else {
            o << "copy_bytes(&d->" << v->name << ", value, " << v->info->size << "); return 1; }\n";
        }
    }
    if (order_.empty()) o << "    (void)g; (void)name; (void)type; (void)value;\n";
    o << "    return 0;\n}\n\n";

    // The pointer arrays are filled per call, not statically initialised: the module carries no
    // relocations, and each entry is a RIP-relative address of its literal.
    o << "static int script_debug_names(i64 type, char*** names, int* count) {\n"
      << "    static char* none[1];\n";
    for (std::size_t i = 0; i < debug_lists_.size(); ++i) {
        o << "    static char* list_" << i << "[" << debug_lists_[i].second.size() << "];\n";
    }
    o << "    switch (static_cast<u64>(type)) {\n";
    for (std::size_t i = 0; i < debug_lists_.size(); ++i) {
        const auto& [key, list] = debug_lists_[i];
        o << "    case " << hex_u64(key) << ":\n";
        for (std::size_t j = 0; j < list.size(); ++j) {
            o << "        list_" << i << "[" << j << "] = const_cast<char*>(" << c_string(list[j]) << ");\n";
        }
        o << "        *names = list_" << i << ";\n"
          << "        *count = " << list.size() << ";\n"
          << "        return 1;\n";
    }
    o << "    default:\n"
      << "        *names = none;\n"
      << "        *count = 0;\n"
      << "        return 0;\n"
      << "    }\n}\n\n";
    plan_.globals = o.str();
}

// script_debug_names answers per kind key, rad_hash("<kind>s"), with the names of that kind's
// variables; the engine binds level actors through "actors" and subscribes through "events". A
// name must hash to the key the engine will look up, so a variable or event we cannot spell is
// refused rather than dropped.
void Planner::resolve_debug_names() {
    const auto list_for = [&](u64 key) -> std::vector<std::string>& {
        for (auto& [k, names] : debug_lists_) {
            if (k == key) return names;
        }
        return debug_lists_.emplace_back(key, std::vector<std::string>{}).second;
    };
    for (const Var* v : order_) {
        // neither module with an assetelement variable lists it (77a743e6, f5a7322a), nor saves it
        if (v->info->kind == VarKind::AssetElement) continue;
        const std::string prefix = v->name.substr(0, v->name.rfind('_'));
        const char* stock = stock_debug_name(v->name_hash);
        if (static_cast<u64>(rad_hash(prefix)) != v->name_hash && stock == nullptr) {
            refuse("SCR.CODEGEN.DEBUG_NAME_UNKNOWN",
                   "variable `" + v->name + "` has no known spelling for its hash, and the engine binds "
                   "variables by hashing the name script_debug_names lists.");
            continue;
        }
        const std::string kind = std::string(var_kind_name(v->info->kind)) + "s";
        list_for(static_cast<u64>(rad_hash(kind))).push_back(stock ? stock : prefix);
    }
    for (const u64 event : flow_.listened_events) {
        const char* name = stock_debug_name(event);
        if (name == nullptr) {
            const auto own = std::ranges::find(g_.event_names, event, &std::pair<u64, std::string>::first);
            name = own != g_.event_names.end() ? own->second.c_str() : find_muted_event(event);
        }
        if (name == nullptr) {
            refuse("SCR.CODEGEN.EVENT_NAME_UNKNOWN",
                   "the script listens to an event nothing in the game or this project has a name for. Pick the event again from the list on the step.");
            continue;
        }
        list_for(static_cast<u64>(rad_hash("events"))).push_back(name);
    }
}

Result<VariablePlan> Planner::run() {
    for (const NodeInstance& n : g_.nodes) nodes_.emplace(n.id.raw, &n);
    declare_variables();
    plan_literals();
    plan_variable_reads();
    plan_writes();
    resolve_debug_names();
    Result<VariablePlan> out;
    if (!st_.ok()) {
        for (const Diagnostic& d : st_.diagnostics()) out.add(d);
        return out;
    }
    emit_globals();
    return Result<VariablePlan>(std::move(plan_));
}

}  // namespace

const char* var_ctype(VarKind k) {
    const KindInfo* i = kind_info(k);
    return i ? i->ctype : nullptr;
}

u64 var_typehash(VarKind k) {
    const KindInfo* i = kind_info(k);
    return i ? i->typehash : 0;
}

unsigned var_size(VarKind k) {
    const KindInfo* i = kind_info(k);
    return i ? i->size : 0;
}

Result<VariablePlan> plan_variables(const ScriptGraph& g, const SchemaTable& schema,
                                    const FlowPlan& flow, const std::unordered_map<std::string, std::string>& accessor_call_args) {
    return Planner(g, schema, flow, accessor_call_args).run();
}

}  // namespace echo::script::detail
