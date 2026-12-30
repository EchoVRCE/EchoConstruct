// S4: expression nodes and the data edges that join them.
//
// An expression node is never stepped to. The shipped module evaluates it from inside an accessor,
// `expression_<node>_<port>`, that the consuming node's body calls before it pushes its ports:
//   execute_node_4495b860 -> expression_4495b860_value -> R15NETACTORTOUSERIDEXPRESSION, whose
//   `userid` output feeds R15NETUSEREXPRESSION.userid, whose `teamid` output is the result.
// Each expression node is filled (literals, variables, upstream outputs), handed to the engine's
// function__ with its `Get`, and its outputs are pulled back through the bound offset/setter pairs.
// After every accessor the body yields (-1) if the thread asked for a delayed init, as stock does.

#include <echo/foundation/id_name.hpp>
#include <echo/scripting/codegen_expr.hpp>
#include <echo/scripting/graph_commands.hpp>
#include "codegen_internal.hpp"
#include <echo/scripting/lift_switches.hpp>

#include <echo/scripting/graph.hpp>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <charconv>
#include <map>
#include <optional>
#include <sstream>
#include <string_view>
#include <vector>

namespace echo::script::detail {

bool g_mutant_then_evaluates_late = false;   // must-fail lever: an evaluation a `then` drops runs where the `then` stands

bool is_expression_node(const NodeInstance& n, const SchemaTable& schema) {
    const auto s = schema.find(n.type_class);
    return s != schema.end() && s->second.is_expression;
}

// REALVAR, FLAGVAR, ACTORVAR ... name a variable on the canvas. None is registered with the engine
// and none has a Bind: the compiler turns each into the variable read the lift already carries as a
// variable edge (18,024 frame locals over the corpus, 0 bodies of their own).
bool is_variable_reference(const NodeInstance& n, const SchemaTable& schema) {
    const std::string_view c = n.type_class;
    return c.size() > 3 && c.substr(c.size() - 3) == "VAR" && schema.find(n.type_class) == schema.end() &&
           c.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789") == std::string_view::npos;
}

std::set<u64> listener_gates(const ScriptGraph& g) {
    std::set<u64> out;
    for (const NodeInstance& n : g.nodes) {
        for (const auto& [port, v] : n.port_values) {
            if (!port.starts_with("listen.") || v.is_rdata) continue;
            if (port.ends_with("gate.expression") && v.bits != 0) out.insert(n.id.raw);
            if (port.ends_with("gate.by")) out.insert(v.bits);
        }
    }
    return out;
}

// The node's listener filters on what its `port` accessor returns.
bool listens_by_accessor(const NodeInstance& n, std::string_view port) {
    const std::string listen = "listen." + std::string(port) + ".expression";
    return std::any_of(n.port_values.begin(), n.port_values.end(),
                       [&](const auto& p) { return p.first == listen && !p.second.is_rdata && p.second.bits != 0; });
}

std::string expression_symbol(NodeId id, std::string_view port) {
    constexpr std::string_view prefix = "execute_node_";
    return "expression_" + execute_symbol(id).substr(prefix.size()) + "_" + port_member(port);
}

namespace {

// The value type a variable of this kind is handed to `Get` under (codegen.cpp expr_value_size).
int var_valtype(VarKind k) {
    switch (k) {
        case VarKind::Int: return 0;
        case VarKind::Real: return 1;
        case VarKind::Symbol: return 2;
        case VarKind::SoundSymbol: return 3;
        case VarKind::Flag: return 4;
        case VarKind::String: return 6;
        case VarKind::Actor: return 7;
        default: return -1;
    }
}

// The operator DAG a lifted root computes. Each node is emitted once, in the lift's post-order, as
// a typed temporary; `f` is float, `i` unsigned (so wrap-around is defined), `b` bool, `s` a string_t. Float
// constants and the sign-mask operators go through the bit pattern, so no literal is re-rounded.
struct OperatorSpec {
    std::string_view op;
    char result;            // '*': the type of the second operand (a select)
    std::string_view operands;   // '*': the second operand's type; '?': any type
    std::string_view form;  // $1 $2 $3 are the operands
};

constexpr OperatorSpec kOperators[] = {
    {"fadd", 'f', "ff", "($1 + $2)"}, {"fsub", 'f', "ff", "($1 - $2)"}, {"fmul", 'f', "ff", "($1 * $2)"},
    {"fdiv", 'f', "ff", "($1 / $2)"}, {"fdivz", 'f', "ff", "xf_realdiv(t, $1, $2)"},
    {"fround", 'f', "fi", "xf_round($1, $2)"},
    {"fpowi", 'f', "fi", "xf_powi($1, $2)"},
    {"flerp", 'f', "fff", "((1.0f - $3) * $1 + $3 * $2)"},   // REAL4LERP's lane
    {"fsin", 'f', "f", "xf_sin($1)"}, {"finvsqrt", 'f', "f", "xf_invsqrt($1)"},
    {"facos", 'f', "f", "xf_invcos($1)"}, {"fatan", 'f', "f", "xf_invtan($1)"},
    {"fmin", 'f', "ff", "($1 < $2 ? $1 : $2)"},   // minss: the second operand unless the first is less
    {"fmax", 'f', "ff", "($1 > $2 ? $1 : $2)"},
    {"fabs", 'f', "f", "xf_bits(xf_raw($1) & 0x7fffffffu)"}, {"fneg", 'f', "f", "xf_bits(xf_raw($1) ^ 0x80000000u)"},
    {"fgt", 'b', "ff", "($1 > $2)"}, {"fge", 'b', "ff", "($1 >= $2)"}, {"fne", 'b', "ff", "($1 != $2)"},
    {"funo", 'b', "ff", "($1 != $1 || $2 != $2)"},
    {"fue", 'b', "ff", "!($1 < $2 || $1 > $2)"},   // equal or unordered
    {"not", 'b', "b", "!$1"}, {"sel", '*', "b**", "($1 ? $2 : $3)"}, {"b2i", 'i', "b", "static_cast<unsigned>($1)"},
    {"iadd", 'i', "ii", "($1 + $2)"}, {"isub", 'i', "ii", "($1 - $2)"}, {"imul", 'i', "ii", "($1 * $2)"},
    {"iand", 'i', "ii", "($1 & $2)"}, {"ior", 'i', "ii", "($1 | $2)"}, {"ixor", 'i', "ii", "($1 ^ $2)"},
    {"ishl", 'i', "ii", "($1 << ($2 & 31u))"}, {"ishr", 'i', "ii", "($1 >> ($2 & 31u))"},
    {"isar", 'i', "ii", "static_cast<unsigned>(static_cast<int>($1) >> ($2 & 31u))"},
    {"imulhi", 'i', "ii", "static_cast<unsigned>((static_cast<long long>(static_cast<int>($1)) * static_cast<int>($2)) >> 32)"},
    {"idiv", 'i', "ii", "static_cast<unsigned>(static_cast<int>($1) / static_cast<int>($2))"},
    {"irem", 'i', "ii", "static_cast<unsigned>(static_cast<int>($1) % static_cast<int>($2))"},
    {"ieq", 'b', "ii", "($1 == $2)"}, {"ine", 'b', "ii", "($1 != $2)"},
    {"iugt", 'b', "ii", "($1 > $2)"}, {"iuge", 'b', "ii", "($1 >= $2)"}, {"iult", 'b', "ii", "($1 < $2)"},
    {"iule", 'b', "ii", "($1 <= $2)"},
    {"igt", 'b', "ii", "(static_cast<int>($1) > static_cast<int>($2))"},
    {"ige", 'b', "ii", "(static_cast<int>($1) >= static_cast<int>($2))"},
    {"ilt", 'b', "ii", "(static_cast<int>($1) < static_cast<int>($2))"},
    {"ile", 'b', "ii", "(static_cast<int>($1) <= static_cast<int>($2))"},
    {"i2f", 'f', "i", "static_cast<float>(static_cast<int>($1))"}, {"u2f", 'f', "i", "static_cast<float>($1)"},
    {"f2i", 'i', "f", "static_cast<unsigned>(static_cast<int>($1))"},
    {"q2f", 'f', "q", "static_cast<float>(static_cast<long long>($1))"},
    {"qsub", 'q', "qq", "($1 - $2)"},
    {"qieq", 'b', "qq", "($1 == $2)"}, {"qine", 'b', "qq", "($1 != $2)"},
    {"aq0", 'q', "a", "static_cast<unsigned long long>($1.gamespace)"},   // an actor's first qword
    {"aw8", 'i', "a", "static_cast<unsigned>(static_cast<unsigned short>($1.idx))"},   // its word at +8, zero-extended
    {"aw10", 'i', "a", "(static_cast<unsigned>($1.idx) >> 16)"},   // its word at +10, idx's high half
    {"aw12", 'i', "a", "static_cast<unsigned>(static_cast<unsigned short>($1.genidx))"},   // its word at +12
    {"aq16", 'q', "a", "static_cast<unsigned long long>($1.nodeid)"},   // its nodeid qword
    {"actor", 'a', "qiiq", "actor_var_t{static_cast<i64>($1), static_cast<int>($2), static_cast<int>($3), static_cast<i64>($4)}"},
    {"s0", 'i', "s", "static_cast<unsigned>(static_cast<unsigned char>($1.data[0]))"},
    {"scat", 's', "ss", "xs_concat($1, $2)"},
    {"scmp", 'i', "ss", "xs_compare($1, $2, true)"}, {"sicmp", 'i', "ss", "xs_compare($1, $2, false)"},
    {"slen", 'i', "s", "xs_length($1)"},
    {"ssub", 's', "sii", "xs_substring($1, $2, $3)"},
    {"supper", 's', "s", "xs_upper($1)"},   // STRINGUPPER
    {"then", '*', "?*", "(static_cast<void>($1), $2)"},   // evaluates the first operand, of any type, and drops it
};

// an NRadMath lookup table: value(k) for k in 0..199 printed to six decimals, as float bit patterns
std::string radmath_table(double (*value)(int k)) {
    std::string out;
    for (int k = 0; k < 200; ++k) {
        char text[32];
        std::snprintf(text, sizeof text, "%.6f", value(k));
        const float v = std::strtof(text, nullptr);
        u32 bits;
        std::memcpy(&bits, &v, 4);
        char hex[16];
        std::snprintf(hex, sizeof hex, "0x%08xu,", bits);
        out += hex;
    }
    return out;
}

const OperatorSpec* operator_spec(std::string_view op) {
    for (const OperatorSpec& s : kOperators) {
        if (s.op == op) return &s;
    }
    return nullptr;
}

char value_char(int type_code) {
    return type_code == 1 ? 'f' : type_code == 0 ? 'i' : type_code == 4 ? 'b' : type_code == 2 ? 'q'
         : type_code == 6 ? 's' : '?';
}

const char* value_ctype(char c) {
    // a flag travels as its raw byte, as the engine copies it; only a compare makes a 0 or 1
    return c == 'f' ? "float" : c == 'i' ? "unsigned" : c == 'q' ? "unsigned long long" : c == 's' ? "string_t"
         : c == 'a' ? "actor_var_t" : "unsigned char";
}

// A text leaf's bytes: hex pairs, at most 63, none of them the terminator.
bool is_text_bytes(std::string_view hex) {
    if (hex.size() % 2 != 0 || hex.size() > 126) return false;
    for (std::size_t at = 0; at < hex.size(); at += 2) {
        if (!std::isxdigit(static_cast<unsigned char>(hex[at])) || !std::isxdigit(static_cast<unsigned char>(hex[at + 1])) ||
            hex.substr(at, 2) == "00") {
            return false;
        }
    }
    return true;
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

std::optional<u64> parse_number(std::string_view s, int base) {
    u64 v = 0;
    const auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), v, base);
    if (s.empty() || ec != std::errc{} || p != s.data() + s.size()) return std::nullopt;
    return v;
}

// An actor input rebuilt from an actor variable's node id alone: `<input>.nodeid`, the other words as an unbound actor's.
bool nodeid_of_input(const std::string& member, const TypeSchema::Input& input) {
    return input.valtype == 7 && member.size() == input.member.size() + 7 && member.starts_with(input.member) && member.ends_with(".nodeid") &&
           !lift_kind_off("expr_actor_input_nodeid");
}

struct Source {
    enum class Kind { Literal, Variable, Edge, Operator } kind;
    std::string member;
    ConstValue literal;
    const ReferentRef* referent{};
    PortRef from;
    std::size_t op = 0;   // Operator: index into ExprPlanner::input_ops_
};

class ExprPlanner {
public:
    ExprPlanner(const ScriptGraph& g, const SchemaTable& s) : g_(g), schema_(s), trace_vars_(stock_variable_members(g)) {
        for (const TraceCall& c : g.node_traces) {
            if (c.accessor.empty()) traces_[c.node].push_back(&c);
            else head_traces_[expression_symbol(NodeId{c.node}, c.accessor)].push_back(&c);
        }
    }
    Result<ExpressionPlan> run();

private:
    void refuse(const char* code, const std::string& message) {
        st_.add(block(code, g_.asset, message));
    }
    const TypeSchema* expression_schema(NodeId id) const {
        const auto n = nodes_.find(id.raw);
        if (n == nodes_.end() || !is_expression_node(*n->second, schema_)) return nullptr;
        return &schema_.at(n->second->type_class);
    }
    const PortSpec* output_port(NodeId id, const std::string& port) const;
    std::vector<const PortSpec*> vector_output(NodeId id, const std::string& port) const;
    std::string literal_array(const std::vector<u8>& bytes);
    bool fill_slot(const std::string& in, const TypeSchema::Input& spec, const Source& src,
                   const std::string& where, std::ostringstream& body, bool& reads_data);
    bool evaluate(NodeId id, std::ostringstream& body, std::set<u64>& done, std::set<u64>& active,
                  bool& reads_data);
    bool write_trace(NodeId id, std::ostringstream& body, std::set<u64>& done, std::set<u64>& active, bool& reads_data);
    void plan_root(const DataEdge& e);
    void plan_vector_root(const DataEdge& e, const std::vector<const PortSpec*>& members);
    static bool component_of(const std::string& port) {
        return port.size() > 2 && port[port.size() - 2] == '.' &&
               std::string_view("xyzw").find(port.back()) != std::string_view::npos;
    }

    struct OperatorRoot {
        struct Node {
            std::string op;
            NodeId node;
            std::string leaf;
            std::vector<std::size_t> operands;
        };
        const ExpressionRoot* root;
        char result;
        std::vector<Node> nodes;
    };
    static bool is_plain_read(const OperatorRoot& r) {
        return r.nodes.size() == 1 && (r.nodes[0].op == "var" || r.nodes[0].op == "fparam");
    }
    // reads neither a variable, a parameter nor an engine node: only the graph, the thread and constants, and picks
    // nothing by them (e28785a6's Send Event draws one of ten names, and stock yields after it)
    static bool reads_only_clocks(const OperatorRoot& r) {
        const bool picks = !lift_kind_off("clock_pick_input_yields");
        return std::none_of(r.nodes.begin(), r.nodes.end(), [&](const OperatorRoot::Node& n) {
            return n.op == "var" || n.op == "fparam" || n.op == "port" || (picks && n.op == "sel");
        });
    }
    bool destination(const PortRef& dst, int type_code, const std::string& where, std::string& assign);
    void emit_accessor(const PortRef& dst, int type_code, const std::string& assign, bool reads_data,
                       const std::string& body, const std::string& result, const char* return_type = nullptr,
                       bool plain_read = false, bool clocks_only = false);
    std::optional<OperatorRoot> parse_operator_root(const ExpressionRoot& r);
    std::optional<int> dst_type_code(const PortRef& dst) const;
    bool computes_call_argument(const NodeInstance& n, const std::string& port, int type_code) const;
    bool computes_call_vector(const NodeInstance& n, const std::string& port, std::size_t components, std::optional<u64> mark = {}) const;
    void plan_operator_root(const OperatorRoot& root);
    void plan_vector_operator_root(const std::vector<const OperatorRoot*>& components,
                                   const std::vector<u64>& evaluation_order = {});
    void plan_asset_element_store(NodeId node, const std::vector<const OperatorRoot*>& parts, const std::vector<u64>& evaluation_order);
    std::optional<std::vector<u64>> vector_evaluation_order(NodeId into, const std::vector<const OperatorRoot*>& components) const;
    void order_by_inputs(std::vector<AccessorOrder>& orders) const;
    static std::vector<std::size_t> emission_order(const OperatorRoot& root);
    // node (op, leaf, source node, operand value numbers) -> its value number and the variable holding it
    using SharedValues = std::map<std::string, std::pair<std::size_t, std::string>>;
    std::optional<std::string> operator_dag(const OperatorRoot& root, const std::string& where,
                                            const std::string& prefix, std::ostringstream& body,
                                            std::set<u64>& done, std::set<u64>& active, bool& reads_data,
                                            SharedValues* shared = nullptr);
    bool fill_operator(const std::string& in, const TypeSchema::Input& spec, const OperatorRoot& root,
                       const std::string& value, const std::string& where, std::ostringstream& body);

    const ScriptGraph& g_;
    const SchemaTable& schema_;
    std::map<std::string, std::string> trace_vars_;
    std::map<u64, std::vector<const TraceCall*>> traces_;   // by engine node
    std::map<std::string, std::vector<const TraceCall*>> head_traces_;   // by accessor: the calls it opens with
    std::map<const TraceArg*, OperatorRoot> trace_ops_;   // the values the engine nodes' lines print
    std::set<std::string> opened_accessors_;
    Status st_;
    ExpressionPlan plan_;
    std::unordered_map<u64, const NodeInstance*> nodes_;
    std::unordered_map<u64, const std::vector<std::string>*> input_orders_;   // a map maker's node -> its inputs
    std::set<u64> gates_;   // listener_gates()
    bool uses_realdiv_ = false;
    bool uses_round_ = false;
    bool uses_whole_power_ = false;
    bool uses_sin_ = false;
    bool uses_invsqrt_ = false;
    bool uses_invtan_ = false;
    bool uses_invcos_ = false;
    bool uses_concat_ = false;
    bool uses_compare_ = false;
    bool uses_length_ = false;
    bool uses_substring_ = false;
    bool uses_upper_ = false;
    std::map<std::string, const Variable*> variables_;
    std::unordered_map<u64, std::vector<Source>> inputs_;          // expression node -> its fills
    std::vector<OperatorRoot> input_ops_;                          // operators computed into an engine input
    std::unordered_map<u64, std::set<std::string>> used_outputs_;  // expression node -> ports read
    std::set<std::string> accessors_;
    std::set<u64> evaluated_;   // expression nodes some accessor evaluates through the engine
    std::unordered_map<u64, std::set<std::string>> engine_accessors_;   // node -> ports whose accessor evaluates an engine expression
    bool float_arg_read_ = false;   // the accessor being planned reads its float argument, directly or in an inner node's input
    bool qword_arg_read_ = false;   // ... or its 64-bit argument
    std::unordered_map<u64, std::vector<std::string>> input_ports_;      // node -> the port of each plan_.node_inputs line
    struct LaneInput {
        std::string port;     // the lane's input member, `newsize_x`
        std::string call;     // its accessor call
        std::string assign;   // its store of `v`
        bool yields;
    };
    std::map<std::pair<u64, std::string>, std::vector<LaneInput>> lane_inputs_;   // (node, vector port) -> its lanes' accessors
    std::set<std::pair<u64, std::string>> recorded_orders_;
    // the order a node's inputs are emitted in decides which input's code runs first, so it is the node's proof key
    void record_order(u64 node, const std::vector<std::string>& ports) {
        if (ports.size() < 2) return;
        std::string order;
        for (const std::string& p : ports) order += (order.empty() ? "order=" : ",") + p;
        if (recorded_orders_.emplace(node, order).second) plan_.shapes.push_back({node, order});
    }
    std::ostringstream arrays_;
    int next_array_ = 0;
};

const PortSpec* ExprPlanner::output_port(NodeId id, const std::string& port) const {
    const TypeSchema* s = expression_schema(id);
    if (s == nullptr) return nullptr;
    for (const PortSpec& p : s->ports) {
        if (p.name == port || port_member(p.name) == port) return &p;
    }
    return nullptr;
}

// A vector output is bound as one float port per component (`output.x`, `output.y`, ...), in
// member order. Empty when `port` is not such a vector.
std::vector<const PortSpec*> ExprPlanner::vector_output(NodeId id, const std::string& port) const {
    std::vector<const PortSpec*> members;
    for (const char c : std::string_view("xyzw")) {
        const PortSpec* p = output_port(id, port + "." + c);
        if (p == nullptr) break;
        if (p->type_code != 1) return {};
        members.push_back(p);
    }
    if (members.size() < 2) return {};
    return members;
}

std::string ExprPlanner::literal_array(const std::vector<u8>& bytes) {
    const std::string name = "xlit_" + std::to_string(next_array_++);
    arrays_ << "static const unsigned char " << name << "[] = {";
    for (std::size_t i = 0; i < bytes.size(); ++i) arrays_ << (i ? "," : "") << static_cast<unsigned>(bytes[i]);
    arrays_ << (bytes.empty() ? "0" : "") << "};\n";
    return name;
}

bool ExprPlanner::fill_slot(const std::string& in, const TypeSchema::Input& spec, const Source& src,
                            const std::string& where, std::ostringstream& body, bool& reads_data) {
    const std::string size = std::to_string(spec.size);
    const bool vector_input = spec.valtype == 1 && spec.size != 4;
    if (vector_input && src.kind == Source::Kind::Variable &&
        (lift_kind_off("expr_vector_input_from_variable") || !src.referent->var_kind ||
         !variable_fills_vector_input(*src.referent->var_kind, spec.size))) {
        refuse("SCR.CODEGEN.VECTOR_INPUT_SOURCE", where + " is a " + size + "-byte vector, which only a vector variable at least that wide fills.");
        return false;
    }
    switch (src.kind) {
        case Source::Kind::Literal: {
            const ConstValue& v = src.literal;
            if (spec.valtype == 5 || spec.valtype == 6) {
                if (!v.is_rdata) {
                    if (v.bits == 0) return true;   // an empty literal is the zeroed input
                    refuse("SCR.CODEGEN.TEXT_LITERAL_NOT_IN_POOL", where + " is text held as an immediate.");
                    return false;
                }
                const auto text = g_.literal_pool.find(v.bits);
                if (text == g_.literal_pool.end() || text->second.size() > 63) {
                    refuse("SCR.CODEGEN.LITERAL_NOT_IN_POOL",
                           where + " names a text this script does not hold.");
                    return false;
                }
                std::vector<u8> z = text->second;
                z.push_back(0);
                const std::string a = literal_array(z);
                if (spec.valtype == 5) {
                    body << "    { const char* p = reinterpret_cast<const char*>(" << a << "); copy_bytes(" << in
                         << ".bytes, &p, 8); }\n";
                } else {
                    body << "    copy_bytes(" << in << ".bytes, " << a << ", " << z.size() << ");\n";
                }
                return true;
            }
            if (spec.valtype == 7 && (!v.is_rdata || !lift_kind_off("codegen_actor_table_nodeid"))) {
                // the node id, an immediate or 8 bytes loaded from the table
                u64 nodeid = v.bits;
                if (v.is_rdata) {
                    const auto cell = g_.literal_pool.find(v.bits);
                    if (cell == g_.literal_pool.end() || cell->second.size() < 8) {
                        refuse("SCR.CODEGEN.LITERAL_NOT_IN_POOL",
                               where + " names a value this script does not hold.");
                        return false;
                    }
                    nodeid = 0;
                    for (u32 b = 0; b < 8; ++b) nodeid |= u64{cell->second[b]} << (8 * b);
                }
                body << "    { actor_var_t a{-1, -1, 0xFFFF, -1}; a.nodeid = static_cast<i64>(" << hex_u64(nodeid)
                     << "); copy_bytes(" << in << ".bytes, &a, 24); }\n";
                return true;
            }
            std::vector<u8> bytes(spec.size);
            if (v.is_rdata) {
                const auto cell = g_.literal_pool.find(v.bits);
                if (cell == g_.literal_pool.end() || cell->second.size() < spec.size) {
                    refuse("SCR.CODEGEN.LITERAL_NOT_IN_POOL",
                           where + " names a value this script does not hold.");
                    return false;
                }
                std::copy_n(cell->second.begin(), spec.size, bytes.begin());
            } else {
                // An immediate fits only under zero or sign extension; anything else is a wider store.
                if (spec.size < 8) {
                    const u64 high = v.bits >> (8 * spec.size);
                    const bool sign = ((v.bits >> (8 * spec.size - 1)) & 1) != 0;
                    const u64 ones = ~u64{0} >> (8 * spec.size);
                    if (high != 0 && !(sign && high == ones)) {
                        refuse("SCR.CODEGEN.LITERAL_TOO_WIDE",
                               where + " holds a value wider than its " + size + " bytes.");
                        return false;
                    }
                }
                for (u32 b = 0; b < spec.size && b < 8; ++b) bytes[b] = static_cast<u8>(v.bits >> (8 * b));
            }
            body << "    copy_bytes(" << in << ".bytes, " << literal_array(bytes) << ", " << size << ");\n";
            return true;
        }
        case Source::Kind::Variable: {
            const auto var = variables_.find(src.referent->name);
            if (var == variables_.end() || !src.referent->var_kind) {
                refuse("SCR.CODEGEN.UNDECLARED_VARIABLE", where + " reads `" + src.referent->name +
                                                              "`, which the graph does not declare.");
                return false;
            }
            reads_data = true;
            const int vt = var_valtype(*src.referent->var_kind);
            if (vt == 7 && nodeid_of_input(src.member, spec)) {   // the slot already holds an unbound actor
                body << "    { const u64 id = static_cast<u64>(d->" << src.referent->name << ".nodeid); copy_bytes("
                     << in << ".bytes + 16, &id, 8); }\n";
                return true;
            }
            if (vt == 7 && spec.valtype == 2) {
                body << "    { const u64 id = static_cast<u64>(d->" << src.referent->name << ".nodeid); copy_bytes("
                     << in << ".bytes, &id, 8); }\n";
                return true;
            }
            // a symbol variable into an actor input is the actor's node id, as a symbol output is below
            if (vt == 2 && spec.valtype == 7 && !lift_kind_off("codegen_symbol_variable_into_actor")) {
                body << "    copy_bytes(" << in << ".bytes + 16, &d->" << src.referent->name << ", 8);\n";
                return true;
            }
            if (!vector_input && vt != spec.valtype) {
                refuse("SCR.CODEGEN.VAR_PORT_TYPE", where + ": variable `" + src.referent->name +
                                                        "` is not value type " + std::to_string(spec.valtype) + ".");
                return false;
            }
            body << "    copy_bytes(" << in << ".bytes, &d->" << src.referent->name << ", " << size << ");\n";
            return true;
        }
        case Source::Kind::Edge: {
            if (vector_input) {
                // a whole vector output fills the input lane by lane, as wide as the input
                const std::vector<const PortSpec*> lanes = vector_output(src.from.node, src.from.port);
                if (lanes.empty() || lanes.size() * 4 != spec.size) {
                    refuse("SCR.CODEGEN.VECTOR_INPUT_SOURCE", where + " is a " + size + "-byte vector fed from " +
                                                                 node_name(src.from.node) + "." + src.from.port +
                                                                 ", which is not a vector output of that width.");
                    return false;
                }
                body << "    { const float v[] = {";
                for (std::size_t i = 0; i < lanes.size(); ++i) {
                    body << (i ? ", " : "") << "o_" << hex_u64(src.from.node.raw) << "_" << port_member(lanes[i]->name);
                }
                body << "}; copy_bytes(" << in << ".bytes, v, " << size << "); }\n";
                return true;
            }
            const PortSpec* out = output_port(src.from.node, src.from.port);
            if (out == nullptr) {
                refuse("SCR.CODEGEN.EXPR_SOURCE_NOT_EXPRESSION",
                       where + " is fed from " + node_name(src.from.node) + "." + src.from.port +
                           ", which is not an output of an engine-evaluated expression. Inlined operators "
                           "are not lifted yet.");
                return false;
            }
            // An int output into a CSymbol64 input is sign-extended: movsxd in arena 08317e89's
            // expression_e306c2d_name (R15NETUSERINDEXTOUSERIDEXPRESSION.userid -> SYMBOLCONCAT.value_l).
            if (out->type_code == 0 && spec.valtype == 2) {
                body << "    { const i64 s = o_" << hex_u64(src.from.node.raw) << "_" << port_member(out->name)
                     << "; copy_bytes(" << in << ".bytes, &s, 8); }\n";
                return true;
            }
            // A symbol output into an actor input is the actor's node id (bytes 16-23) over the unset actor's
            // other fields (6f6afc66's expression_5fdfe052_value: LISTITEMATINDEX.symbolval -> TRANSFORM.actor).
            if (out->type_code == 2 && spec.valtype == 7 && !lift_kind_off("symbol_into_actor")) {
                body << "    copy_bytes(" << in << ".bytes + 16, &o_" << hex_u64(src.from.node.raw)
                     << "_" << port_member(out->name) << ", 8);\n";
                return true;
            }
            if (out->type_code != spec.valtype) {
                refuse("SCR.CODEGEN.EXPR_EDGE_TYPE", where + " takes value type " + std::to_string(spec.valtype) +
                                                         " from a type-code " + std::to_string(out->type_code) + " output.");
                return false;
            }
            body << "    copy_bytes(" << in << ".bytes, &o_" << hex_u64(src.from.node.raw) << "_"
                 << port_member(out->name) << ", " << size << ");\n";
            return true;
        }
    }
    return false;
}

// The lane that input `port` names of the vector input `member`: `axis.y` is lane 1 of `axis`.
static std::optional<u32> vector_input_lane(std::string_view port, std::string_view member) {
    if (port.size() != member.size() + 2 || !port.starts_with(member) || port[member.size()] != '.') return std::nullopt;
    const std::size_t lane = std::string_view("xyzw").find(port.back());
    return lane == std::string_view::npos ? std::nullopt : std::optional<u32>(static_cast<u32>(lane));
}

bool ExprPlanner::evaluate(NodeId id, std::ostringstream& body, std::set<u64>& done, std::set<u64>& active,
                           bool& reads_data) {
    if (done.count(id.raw) != 0) return true;
    const TypeSchema* schema = expression_schema(id);
    if (schema == nullptr) {
        refuse("SCR.CODEGEN.EXPR_SOURCE_NOT_EXPRESSION",
               "an expression reads " + node_name(id) + ", which is not an engine-evaluated expression node.");
        return false;
    }
    evaluated_.insert(id.raw);
    if (!active.insert(id.raw).second) {
        refuse("SCR.CODEGEN.EXPR_CYCLE", "expression " + node_name(id) + " feeds itself.");
        return false;
    }
    const TypeSchema& s = *schema;
    const std::string cls = nodes_.at(id.raw)->type_class;
    if (!s.get_inputs) return false;   // codegen refuses the type as GET_KEYS_UNREAD
    std::unordered_map<u64, std::size_t> slot_of;
    for (std::size_t i = 0; i < s.get_inputs->size(); ++i) slot_of.emplace((*s.get_inputs)[i], i);

    const auto sources = inputs_.find(id.raw);
    const std::set<u64> done_before_pulls = done;
    const std::string v = hex_u64(id.raw);
    std::map<const Source*, std::string> computed;
    if (sources != inputs_.end()) {
        // stock computes an input's operator after the upstream nodes the plain edges read and before the node's block
        std::vector<const Source*> pulls;
        for (const Source::Kind kind : {Source::Kind::Edge, Source::Kind::Operator}) {
            for (const Source& src : sources->second) {
                if (src.kind == kind) pulls.push_back(&src);
            }
        }
        // ... unless the graph records the order in which its stock reader evaluated the inputs
        std::set<const Source*> placed;
        const auto order = std::find_if(g_.accessor_orders.begin(), g_.accessor_orders.end(),
                                        [&](const AccessorOrder& o) { return o.node.raw == id.raw; });
        if (order != g_.accessor_orders.end()) {
            const auto rank = [&](const Source* s) {
                return std::find(order->ports.begin(), order->ports.end(), port_member(s->member)) - order->ports.begin();
            };
            for (const Source* pull : pulls) {
                if (rank(pull) != std::ssize(order->ports)) placed.insert(pull);
            }
            std::stable_sort(pulls.begin(), pulls.end(), [&](const Source* a, const Source* b) { return rank(a) < rank(b); });
        }
        std::vector<std::string> pulled;
        for (const Source* pull : pulls) {
            if (pull->kind == Source::Kind::Edge || placed.contains(pull)) pulled.push_back(port_member(pull->member));
        }
        record_order(id.raw, pulled);
        for (const Source* pull : pulls) {
            const Source& src = *pull;
            if (src.kind == Source::Kind::Edge) {
                if (!evaluate(src.from.node, body, done, active, reads_data)) return false;
                continue;
            }
            const OperatorRoot& op = input_ops_[src.op];
            const bool shares_pulled = std::any_of(op.nodes.begin(), op.nodes.end(), [&](const OperatorRoot::Node& n) {
                return n.op == "port" && done.count(n.node.raw) != 0 && done_before_pulls.count(n.node.raw) == 0;
            });
            const std::size_t evaluated_before = done.size();
            const auto value = operator_dag(op, "the input " + node_name(id) + "." + src.member,
                                            "k_" + v + "_" + port_member(src.member) + "_", body, done, active, reads_data);
            if (!value) return false;
            computed.emplace(&src, *value);
            // Each engine node is evaluated once: stock may have evaluated the shared one, and the operator's
            // other reads after it, before the sibling input's expression (4ddac101 does).
            if (shares_pulled && !placed.contains(&src) && !input_orders_.contains(id.raw) && done.size() > evaluated_before && !lift_kind_off("codegen_order_operator_after_pulls")) {
                refuse("SCR.CODEGEN.EXPR_EVAL_ORDER",
                       "the input " + node_name(id) + "." + src.member +
                           " is an operator that reads an engine expression another input of the node evaluates, and "
                           "engine expressions of its own; the graph records no order between the two inputs.");
                return false;
            }
        }
    }
    bool ok = true;
    const std::string in = "in_" + v;
    body << "    ExprInput " << in << "[" << (s.get_inputs->empty() ? 1 : s.get_inputs->size()) << "];\n";
    for (const u64 h : *s.get_inputs) {
        const TypeSchema::Input* spec = nullptr;
        for (const auto& m : s.input_members) spec = m.hash == h ? &m : spec;
        if (spec == nullptr || spec->valtype < 0 || spec->size == 0 || spec->size > 64) {
            refuse("SCR.CODEGEN.EXPR_INPUT_UNREAD",
                   "expression " + node_name(id) + " (`" + cls + "`) is asked for input " + foundation::id_name(h, foundation::IdKind::Pin) +
                       ", and no member with a known value type answers it. Filling it with zeros would "
                       "answer for the engine with a value no author set.");
            ok = false;
            continue;
        }
        const std::string slot = in + "[" + std::to_string(slot_of.at(h)) + "]";
        body << "    " << slot << ".valtype = " << spec->valtype << ";\n";
        if (spec->valtype == 7) {
            body << "    { const actor_var_t a{-1, -1, 0xFFFF, -1}; copy_bytes(" << slot << ".bytes, &a, 24); }\n";
        }
        bool filled = false;
        if (sources != inputs_.end()) {
            for (const Source& src : sources->second) {
                if (src.member != spec->member && port_member(src.member) != spec->member && !nodeid_of_input(src.member, *spec)) continue;
                filled = true;
                const std::string where = "the input " + node_name(id) + "." + src.member;
                ok = (src.kind == Source::Kind::Operator
                          ? fill_operator(slot, *spec, input_ops_[src.op], computed.at(&src), where, body)
                          : fill_slot(slot, *spec, src, where, body, reads_data)) &&
                     ok;
            }
        }
        if (!filled && sources != inputs_.end()) {
            // a vector input computed part by part: one source per lane, every lane once
            u32 seen = 0;
            const u32 lanes = spec->valtype == 1 && spec->size % 4 == 0 && spec->size <= 16 ? spec->size / 4 : 0;
            const TypeSchema::Input part{spec->hash, spec->member, spec->valtype, 4};
            for (const Source& src : sources->second) {
                const std::optional<u32> lane = vector_input_lane(src.member, spec->member);
                if (!lane || *lane >= lanes || (seen & 1u << *lane) != 0) continue;
                seen |= 1u << *lane;
                const std::string where = "the input " + node_name(id) + "." + src.member;
                body << "    { ExprInput lane;\n";
                ok = (src.kind == Source::Kind::Operator ? fill_operator("lane", part, input_ops_[src.op], computed.at(&src), where, body)
                                                         : fill_slot("lane", part, src, where, body, reads_data)) &&
                     ok;
                body << "    copy_bytes(" << slot << ".bytes + " << 4 * *lane << ", lane.bytes, 4); }\n";
            }
            filled = lanes > 1 && seen == (1u << lanes) - 1;
        }
        if (!filled) {
            refuse("SCR.CODEGEN.EXPR_INPUT_UNSET",
                   "expression " + node_name(id) + " (`" + cls + "`) is asked for input `" + spec->member +
                       "`, and no data edge, variable or literal fills it. Passing zeros would answer for the "
                       "engine with a value no author set.");
            ok = false;
        }
    }
    if (sources != inputs_.end()) {
        for (const Source& src : sources->second) {
            bool known = false;
            for (const auto& m : s.input_members)
                known |= src.member == m.member || port_member(src.member) == m.member || vector_input_lane(src.member, m.member).has_value() ||
                         nodeid_of_input(src.member, m);
            if (!known) {
                refuse("SCR.CODEGEN.NO_SUCH_PORT", "the input " + node_name(id) + "." + src.member + ": `" + cls +
                                                       "`'s `Get` answers for no member by that name.");
                ok = false;
            }
        }
    }
    body << "    alignas(16) unsigned char ob_" << v << "[768];\n"
         << "    " << cls << "::function__(t, ob_" << v << ", " << in << ", &" << cls << "::Get);\n";
    for (const std::string& port : used_outputs_[id.raw]) {
        const PortSpec* p = output_port(id, port);
        if (p == nullptr) continue;   // a whole vector: its lanes are listed on their own
        const std::string m = port_member(p->name);
        body << "    " << member_type(p->type_code) << " o_" << v << "_" << m << "{};\n"
             << "    " << cls << "::" << m << "_func(ob_" << v << ", " << cls << "::" << m << "_offset, &o_" << v
             << "_" << m << ");\n";
    }
    active.erase(id.raw);
    done.insert(id.raw);
    return write_trace(id, body, done, active, reads_data) && ok;
}

// stock writes an engine node's own trace right after its output pulls
bool ExprPlanner::write_trace(NodeId id, std::ostringstream& body, std::set<u64>& done, std::set<u64>& active, bool& reads_data) {
    if (const auto tr = traces_.find(id.raw); tr != traces_.end()) {
        const auto placeable = [&](const TraceArg& a) {
            return a.kind != TraceArg::Kind::Member &&
                   !(a.kind == TraceArg::Kind::Data && a.text.starts_with("variable_") && !trace_vars_.contains(a.text));
        };
        for (const TraceCall* c : tr->second) {
            if (!c->after_inputs || !std::all_of(c->args.begin(), c->args.end(), placeable)) {
                refuse("SCR.CODEGEN.TRACE", "expression " + node_name(id) +
                                                " writes a trace codegen cannot place: an inline node has no node "
                                                "local, and its trace follows its output pulls.");
                return false;
            }
        }
        std::vector<TraceCall> calls;
        for (const TraceCall* c : tr->second) {
            TraceCall& call = calls.emplace_back(*c);
            for (std::size_t k = 0; k < call.args.size(); ++k) {
                if (call.args[k].kind != TraceArg::Kind::Computed) continue;
                const std::string where = "a log line of expression " + node_name(id);
                const auto op = trace_ops_.find(&c->args[k]);
                // the line may only read what has run by now: anything else would run an engine node for it, or log a divide
                const bool ready = op != trace_ops_.end() && std::ranges::all_of(op->second.nodes, [&](const OperatorRoot::Node& n) {
                    return n.op != "again" && n.op != "fdivz" && (n.op != "port" || done.contains(n.node.raw));
                });
                if (!ready || (op->second.result != 's' && op->second.result != 'i' && op->second.result != 'b')) {
                    refuse("SCR.CODEGEN.TRACE", where + " prints a value codegen cannot compute at that place.");
                    return false;
                }
                const std::string prefix = "l_" + hex_u64(id.raw) + "_" + std::to_string(calls.size()) + "_" + std::to_string(k) + "_";
                const auto value = operator_dag(op->second, where, prefix, body, done, active, reads_data);
                if (!value) return false;
                call.args[k].text = op->second.result == 's' ? "reinterpret_cast<const char*>(&" + *value + ")" : "static_cast<unsigned>(" + *value + ")";
            }
        }
        std::vector<const TraceCall*> written;
        for (const TraceCall& call : calls) written.push_back(&call);
        emit_trace(body, written, trace_vars_);
    }
    return true;
}

bool ExprPlanner::fill_operator(const std::string& in, const TypeSchema::Input& spec, const OperatorRoot& root,
                                const std::string& value, const std::string& where, std::ostringstream& body) {
    // an actor input takes a whole actor_var_t, as stock copies the function's actor parameter into it
    const char want = spec.valtype == 7 ? 'a' : value_char(spec.valtype);
    // a compare's 0 or 1 also answers an int input, as eax carries it zero-extended
    const bool widen = root.result == 'b' && want == 'i';
    const char t = widen ? 'i' : root.result;
    const std::size_t bytes = t == 's' ? 64 : t == 'a' ? 24 : t == 'q' ? 8 : t == 'b' ? 1 : 4;
    if (t != want || spec.size < bytes || (spec.valtype == 1 && spec.size != 4)) {
        refuse("SCR.CODEGEN.EXPR_OPERATOR_MALFORMED", where + ": the operator yields `" + std::string(1, root.result) +
                                                          "` and the input is value type " + std::to_string(spec.valtype) + ".");
        return false;
    }
    body << "    { const " << value_ctype(t) << " v = " << (widen ? "static_cast<unsigned>(" + value + ")" : value)
         << "; copy_bytes(" << in << ".bytes, &v, " << bytes << "); }\n";
    return true;
}

void ExprPlanner::plan_root(const DataEdge& e) {
    const std::string where = "the data edge into " + node_name(e.dst.node) + "." + e.dst.port;
    const PortSpec* out = output_port(e.src.node, e.src.port);
    const std::vector<const PortSpec*> vec = out ? std::vector<const PortSpec*>{} : vector_output(e.src.node, e.src.port);
    if (!vec.empty()) {
        plan_vector_root(e, vec);
        return;
    }
    if (out == nullptr) {
        refuse("SCR.CODEGEN.EXPR_SOURCE_NOT_EXPRESSION",
               where + " comes from " + node_name(e.src.node) + "." + e.src.port +
                   ", which is not an output of an engine-evaluated expression. Inlined operators are not "
                   "lifted yet.");
        return;
    }
    std::string assign;
    if (!destination(e.dst, out->type_code, where, assign)) return;

    std::ostringstream body;
    std::set<u64> done, active;
    bool reads_data = false;
    const bool ok = evaluate(e.src.node, body, done, active, reads_data);
    if (!ok) return;
    const std::string value = "o_" + hex_u64(e.src.node.raw) + "_" + port_member(out->name);
    // An int into a symbol port is sign-extended, as stock's accessor does (movsxd in b2's loader
    // f808c072's expression_4a887bf9_userdata).
    if (out->type_code == 0 && dst_type_code(e.dst) == 2) {
        emit_accessor(e.dst, 2, assign, reads_data, body.str(), "static_cast<u64>(static_cast<i64>(" + value + "))");
        return;
    }
    emit_accessor(e.dst, out->type_code, assign, reads_data, body.str(), value);
}

// The whole vector goes to a set-variable or an external call's real3 argument only: a Bind port takes
// its components as separate float ports. Stock evaluates the node once and pulls each component into
// the result buffer.
void ExprPlanner::plan_vector_root(const DataEdge& e, const std::vector<const PortSpec*>& members) {
    const std::string where = "the data edge into " + node_name(e.dst.node) + "." + e.dst.port;
    const auto node = nodes_.find(e.dst.node.raw);
    if (node == nodes_.end()) return;
    const auto param = node->second->type_class == "FLOW_CALLEXTERNAL" ? parse_external_param_input(e.dst.port) : std::nullopt;
    const int real3_code = 8;
    const bool external_arg = param && param->second->type_code == real3_code && members.size() == 3;
    if (!is_set_variable(*node->second) && !external_arg) {
        refuse("SCR.CODEGEN.EXPR_ROOT_PORT", where + ": a whole vector output into `" + node->second->type_class +
                                                 "`, which takes vectors as component ports.");
        return;
    }
    std::string assign;
    if (!destination(e.dst, external_arg ? real3_code : 1, where, assign)) return;
    std::ostringstream body;
    std::set<u64> done, active;
    bool reads_data = false;
    if (!evaluate(e.src.node, body, done, active, reads_data)) return;
    static constexpr const char* kVectorType[] = {nullptr, nullptr, "real2_t", "real3_t", "real4_t"};
    std::string result = std::string(kVectorType[members.size()]) + "{";
    for (std::size_t i = 0; i < members.size(); ++i) {
        result += (i ? ", o_" : "o_") + hex_u64(e.src.node.raw) + "_" + port_member(members[i]->name);
    }
    emit_accessor(e.dst, external_arg ? real3_code : 1, assign, reads_data, body.str(), result + "}", kVectorType[members.size()]);
}

// FLOW_CALLFUNCTION `n` marks the parameter that input `params_<k>_<kind>value` feeds as computed, with
// the accessor's type code.
bool ExprPlanner::computes_call_argument(const NodeInstance& n, const std::string& port, int type_code) const {
    const auto input = parse_external_param_input(port);
    const char* source_type = member_type(type_code);
    if (!input || source_type == nullptr || std::string_view(source_type) != member_type(input->second->type_code)) return false;
    const auto called = std::find_if(n.port_values.begin(), n.port_values.end(), [](const auto& p) { return p.first == "call.function"; });
    if (called == n.port_values.end()) return false;
    const auto def = std::find_if(g_.functions.begin(), g_.functions.end(),
                                  [&](const FunctionDefinition& f) { return f.name_hash == called->second.bits; });
    if (def == g_.functions.end() || input->first >= def->params.size()) return false;
    const FunctionParam& param = def->params[input->first];
    const std::string marked = call_argument_port(param.name) + ".expression";
    return param_kind(param.kind) == input->second &&
           std::any_of(n.port_values.begin(), n.port_values.end(), [&](const auto& p) { return p.first == marked; });
}

// A FLOW_SWITCH keyed on its `condition` accessor rather than a variable.
static bool switches_on_accessor(const NodeInstance& n) {
    return n.type_class == "FLOW_SWITCH" &&
           std::any_of(n.port_values.begin(), n.port_values.end(), [](const auto& p) { return p.first == "value.expression"; });
}

// A FLOW_SENDEVENT sending what its `name` accessor returns.
static bool sends_computed_name(const NodeInstance& n) {
    return n.type_class == "FLOW_SENDEVENT" &&
           std::any_of(n.port_values.begin(), n.port_values.end(), [](const auto& p) { return p.first == "name.expression"; });
}

// The bytes a function output of an accessor's type code takes in the parameter block: a text is held inline.
static std::optional<u64> output_size_of(int type_code) {
    switch (type_code) {
        case 0: case 1: return 4;
        case 2: case 3: return 8;
        case 4: return 1;
        case 6: return 64;
        default: return std::nullopt;
    }
}

// `asset.type` -> `assettype`, assetelement_t's member
static std::string asset_element_member(std::string_view part) {
    std::string member(part);
    std::erase(member, '.');
    return member;
}

// A set-variable, a function output or a call's argument stores a vector whole, from one accessor over its components.
static bool stores_vector_whole(const NodeInstance& n) {
    return is_set_variable(n) || n.type_class == "FLOW_CALLFUNCTION" || n.type_class == "FLOW_CALLEXTERNAL" ||
           (n.type_class == "FLOW_SETPARAM" && !lift_kind_off("function_output_vector"));
}

// Call `n` marks the vector argument that input `port` feeds as computed by component.
bool ExprPlanner::computes_call_vector(const NodeInstance& n, const std::string& port, std::size_t components, std::optional<u64> mark) const {
    const auto marked = [&](const std::string& name) {
        return std::find_if(n.port_values.begin(), n.port_values.end(), [&](const auto& p) { return p.first == name; });
    };
    if (n.type_class == "FLOW_CALLEXTERNAL") {
        constexpr std::string_view head = "external.arg.", tail = ".components";
        return std::any_of(n.port_values.begin(), n.port_values.end(), [&](const auto& p) {
            if (!p.first.starts_with(head) || !p.first.ends_with(tail)) return false;
            const VarKind kind = static_cast<VarKind>(p.second.bits);
            return var_size(kind) == 4 * components &&
                   vector_param_input(std::strtoul(p.first.c_str() + head.size(), nullptr, 10), kind) == port;
        });
    }
    const auto called = marked("call.function");
    if (called == n.port_values.end()) return false;
    const auto def = std::find_if(g_.functions.begin(), g_.functions.end(),
                                  [&](const FunctionDefinition& f) { return f.name_hash == called->second.bits; });
    if (def == g_.functions.end()) return false;
    for (std::size_t k = 0; k < def->params.size(); ++k) {
        const FunctionParam& param = def->params[k];
        if (vector_param_input(k, param.kind) == port) {
            const auto components_mark = marked(call_argument_port(param.name) + ".components");
            return var_size(param.kind) == 4 * components && components_mark != n.port_values.end() &&
                   (!mark || components_mark->second.bits == *mark);
        }
    }
    return false;
}

static std::optional<u64> output_param_size(const NodeInstance& n) {
    const auto size = std::find_if(n.port_values.begin(), n.port_values.end(), [](const auto& p) { return p.first == "param.size"; });
    return size == n.port_values.end() ? std::nullopt : std::optional<u64>{size->second.bits};
}

bool ExprPlanner::destination(const PortRef& dst, int type_code, const std::string& where, std::string& assign) {
    const auto node = nodes_.find(dst.node.raw);
    if (node == nodes_.end()) return false;   // validate() refuses the dangling end
    const NodeInstance& n = *node->second;
    const bool branch_condition = ((n.type_class == "FLOW_BRANCH" || n.type_class == "FLOW_WAITUNTIL" || n.type_class == "FLOW_WHILE") &&
                                   dst.port == "condition" && type_code == 4) ||
                                  (switches_on_accessor(n) && dst.port == "condition" && (type_code == 2 || type_code == 3)) ||
                                  (n.type_class == "FLOW_FORLOOP" && dst.port == "count" && pin_type_of_code(type_code) == PinType::Int) ||
                                  (n.type_class == "FLOW_REPEAT" && dst.port == "value" && pin_type_of_code(type_code) == PinType::Int) ||
                                  (n.type_class == "FLOW_SETBYNAME" && dst.port == "name" && pin_type_of_code(type_code) == PinType::Symbol) ||
                                  (sends_computed_name(n) && dst.port == "name" && pin_type_of_code(type_code) == PinType::Symbol) ||
                                  (gates_.count(n.id.raw) != 0 && dst.port == "shouldexecute" && type_code == 4) ||
                                  (dst.port == "component" && pin_type_of_code(type_code) == PinType::Symbol && listens_by_accessor(n, "component")) ||
                                  (dst.port == "actor" && pin_type_of_code(type_code) == PinType::Actor && listens_by_accessor(n, "actor"));
    // FLOW_SETVARIABLE is the delayed-init set-variable; its write stores the `value` accessor.
    const bool set_value = is_set_variable(n) && dst.port == "value";
    const std::optional<u64> output_size = output_size_of(type_code);
    const bool set_param = n.type_class == "FLOW_SETPARAM" && dst.port == "value" && output_size && output_param_size(n) == output_size;
    // a call into another actor's script passes what its own params accessor returns
    const auto param = n.type_class == "FLOW_CALLEXTERNAL" ? parse_external_param_input(dst.port) : std::nullopt;
    const bool external_arg = param && carries_type_code(*param->second, type_code) &&
                              std::any_of(n.port_values.begin(), n.port_values.end(), [&](const auto& p) {
                                  return p.first == "external.arg." + std::to_string(param->first) + ".expression";
                              });
    // a script function call stores what its own params accessor returns into the callee's parameter
    const bool call_arg = n.type_class == "FLOW_CALLFUNCTION" && computes_call_argument(n, dst.port, type_code);
    // stock keeps an external call's actor accessor beside the copy its body inlines; nothing calls it
    const bool external_actor = n.type_class == "FLOW_CALLEXTERNAL" && dst.port == "actor" && type_code == 7;
    // a Branch whose condition stock's compiler folded lifts as an exit, whose body returns its pin and reads
    // nothing (961fcc53's `1 != 0` returns exec_true); the accessor stays in the module with nothing calling it.
    // A gated On Event's `shouldexecute`, which its listener does call, is not this.
    const bool folded_into_exit = n.type_class == "FLOW_EXIT" && dst.port == "condition" && type_code == 4 &&
                                  !lift_kind_off("codegen_exit_folded_input");
    if (is_flow_intrinsic(n.type_class) && !branch_condition && !set_value && !external_arg && !set_param && !call_arg &&
        !external_actor && !folded_into_exit) {
        refuse("SCR.CODEGEN.EXPR_INTO_INTRINSIC", where + ": flow intrinsic bodies read no expression ports yet.");
        return false;
    }
    assign.clear();
    if (set_param) {
        const auto offset = std::find_if(n.port_values.begin(), n.port_values.end(), [](const auto& p) { return p.first == "param.offset"; });
        if (offset == n.port_values.end()) return false;   // plan_flow refuses the node
        const std::string out = "static_cast<char*>(t.functioncalldata) + " + std::to_string(offset->second.bits);
        if (type_code == 6) {
            // stock assigns as CFixedStringT<64> does: up to the terminator, 63 characters at most
            assign = "char* out = " + out + "; unsigned c = 0; for (; c < 63 && v.data[c] != 0; ++c) out[c] = v.data[c]; out[c] = 0;";
        } else {
            assign = "*reinterpret_cast<" + std::string(member_type(type_code)) + "*>(" + out + ") = v;";
        }
    } else if (!is_set_variable(n) && !branch_condition && !external_arg && !call_arg && !external_actor && !folded_into_exit) {
        const auto s = schema_.find(n.type_class);
        if (s == schema_.end()) return false;   // the node is refused as NO_SCHEMA
        const PortSpec* port = nullptr;
        for (const PortSpec& p : s->second.ports) {
            if (p.name == dst.port || port_member(p.name) == dst.port) port = &p;
        }
        // a text port holds a pointer: stock's execute_node passes the accessor's string, up to the terminator
        const bool text_into_text = type_code == 6 && port != nullptr && port->type_code == 5 &&
                                    !lift_kind_off("codegen_text_root_into_text_port");
        if (port == nullptr || (port->type_code != type_code && !(type_code == 0 && port->type_code == 2) && !text_into_text)) {
            refuse("SCR.CODEGEN.EXPR_ROOT_PORT",
                   where + ": `" + n.type_class + "` binds no port `" + dst.port + "` of the source's type code " +
                       std::to_string(type_code) + " (vector ports travel as components and are not planned).");
            return false;
        }
        assign = text_into_text ? "static char text[64]; unsigned c = 0; for (; c < 63 && v.data[c] != 0; ++c) text[c] = v.data[c]; "
                                  "text[c] = 0; n.m_" + port_member(port->name) + " = text;"
                                : "n.m_" + port_member(port->name) + " = v;";
    }
    if (!accessors_.insert(expression_symbol(dst.node, dst.port)).second) {
        refuse("SCR.CODEGEN.MULTIPLE_SOURCES", where + " has more than one data edge.");
        return false;
    }
    return true;
}

std::optional<int> ExprPlanner::dst_type_code(const PortRef& dst) const {
    const auto node = nodes_.find(dst.node.raw);
    if (node == nodes_.end()) return std::nullopt;
    const auto s = schema_.find(node->second->type_class);
    if (s == schema_.end()) return std::nullopt;
    for (const PortSpec& p : s->second.ports) {
        if (p.name == dst.port || port_member(p.name) == dst.port) return p.type_code;
    }
    return std::nullopt;
}

void ExprPlanner::emit_accessor(const PortRef& dst, int type_code, const std::string& assign, bool reads_data,
                                const std::string& body, const std::string& result, const char* return_type,
                                bool plain_read, bool clocks_only) {
    const std::string fn = expression_symbol(dst.node, dst.port);
    const bool float_arg = std::exchange(float_arg_read_, false);
    const bool qword_arg = std::exchange(qword_arg_read_, false);
    std::string call_args = "(t)", arg_param;
    if (float_arg && qword_arg) {
        refuse("SCR.CODEGEN.EXPR_INPUT_UNSET", "the accessor of " + node_name(dst.node) + "." + dst.port +
                                               " reads its second argument both as a float and as a 64-bit value.");
        return;
    }
    if (float_arg || qword_arg) {
        // stock's execute_node loads the accessor's argument with the input's own literal
        const NodeInstance& n = *nodes_.at(dst.node.raw);
        const auto literal = std::find_if(n.port_values.begin(), n.port_values.end(), [&](const auto& p) { return p.first == dst.port; });
        // a set-variable node has no input member: its variable write calls the accessor
        const bool written_to_variable = std::any_of(g_.variable_writes.begin(), g_.variable_writes.end(), [&](const VariableWriteEdge& w) {
            return w.source.kind == PlaceKind::Expression && w.source.name == fn;
        });
        // off, the variable write still calls the accessor and none is emitted: codegen_accessor_defined's subject
        if (assign.empty() && written_to_variable && lift_kind_off("codegen_variable_write_accessor")) return;
        if (literal == n.port_values.end() || (assign.empty() && !written_to_variable)) {
            refuse("SCR.CODEGEN.EXPR_INPUT_UNSET", "the accessor of " + node_name(dst.node) + "." + dst.port + " reads its " +
                                                   (float_arg ? "float" : "64-bit") +
                                                   " argument, which its caller loads with the input's literal, and the input has no literal.");
            return;
        }
        char bits[24];
        if (float_arg) {
            std::snprintf(bits, sizeof bits, "%08x", static_cast<u32>(literal->second.bits));
            call_args = std::string("(t, xf_bits(0x") + bits + "u))";
            arg_param = ", float a1";
        } else {
            std::snprintf(bits, sizeof bits, "%016llx", static_cast<unsigned long long>(literal->second.bits));
            call_args = std::string("(t, 0x") + bits + "ull)";
            arg_param = ", unsigned long long a1";
        }
        plan_.accessor_call_args[fn] = call_args;
    }
    std::ostringstream head;
    if (const auto h = head_traces_.find(fn); h != head_traces_.end()) {
        for (const TraceCall* c : h->second) {
            for (const TraceArg& a : c->args) {
                if (a.kind == TraceArg::Kind::Member || a.kind == TraceArg::Kind::Computed ||
                    (a.kind == TraceArg::Kind::Data && a.text.starts_with("variable_") && !trace_vars_.contains(a.text))) {
                    refuse("SCR.CODEGEN.TRACE", "the accessor of " + node_name(dst.node) + "." + dst.port + " opens with a trace of `" +
                                                  a.text + "`, which names no variable of the graph.");
                    return;
                }
            }
        }
        emit_trace(head, h->second, trace_vars_);
        opened_accessors_.insert(fn);
    }
    const bool calls_engine = body.find("::function__(") != std::string::npos;
    if (calls_engine) engine_accessors_[dst.node.raw].insert(port_member(dst.port));
    plan_.functions += "static " + std::string(return_type ? return_type : member_type(type_code)) + " " + fn +
                       "(EXECUTION_THREAD& t" + arg_param + ") {\n" +
                       (reads_data ? "    EXECUTION_DATA* d = t.graph->data;\n" : "") + head.str() + body +
                       "    return " + result + ";\n}\n\n";
    if (!assign.empty()) {
        // stock yields on a delayed init after each input an expression computes (4a45f020's SelectNumber
        // chains); a node's own input bound straight to a variable or a function parameter it reads without
        // the test (4d027c6e's Enable before an engine-evaluated actor). An intrinsic whose input step does
        // the work still yields before the store (e9a57ec0's Set Function Output of a text parameter). Nor
        // does stock test it after a draw from the graph seed and the thread's start time (5054e8b7's Play
        // Animation start time).
        const bool into_node = !is_flow_intrinsic(nodes_.at(dst.node.raw)->type_class);
        const bool yields = !(plain_read && into_node) || lift_kind_off("inline_input_no_yield");
        const bool yields_after_clocks = !(clocks_only && into_node) || lift_kind_off("inline_clock_input_no_yield");
        plan_.node_inputs[dst.node.raw].push_back("{ const auto v = " + fn + call_args + "; " +
                                                  (yields && yields_after_clocks ? "if (t.needsdelayinit) return -1; " : "") + assign + " }");
        input_ports_[dst.node.raw].push_back(port_member(dst.port));
        if (component_of(dst.port)) {
            lane_inputs_[{dst.node.raw, dst.port.substr(0, dst.port.size() - 2)}].push_back(
                {port_member(dst.port), fn + call_args, assign, yields && yields_after_clocks});
        }
    }
}

// `op:<type>;<node>;...`. Leaves: `port node_<hex> <member>` (an output of an engine-evaluated
// expression, evaluated first like any upstream), `again node_<hex>` (one more evaluation of it), `var <name>`, `f <bits>`, `i <bits>`, `q <bits>`,
// `s <hex bytes>` (a text of at most 63 bytes, the terminator not spelled). Every
// operand is a back-reference `#k` to an earlier node; the last node is the result.
std::optional<ExprPlanner::OperatorRoot> ExprPlanner::parse_operator_root(const ExpressionRoot& r) {
    const std::string where = "the operator root " + node_name(r.dst.node) + "." + r.dst.port;
    const auto malformed = [&](const std::string& why) -> std::optional<OperatorRoot> {
        refuse("SCR.CODEGEN.EXPR_OPERATOR_MALFORMED", where + ": " + why + ".");
        return std::nullopt;
    };
    const std::vector<std::string> parts = split(std::string_view(r.body).substr(3), ';');
    if (parts.size() < 2 || parts[0].size() != 1) return malformed("no result type");
    OperatorRoot root{&r, parts[0][0], {}};
    for (std::size_t k = 1; k < parts.size(); ++k) {
        const std::vector<std::string> tok = split(parts[k], ' ');
        OperatorRoot::Node node{tok[0], {}, {}, {}};
        if (tok[0] == "port" && tok.size() == 3) {
            const auto id = tok[1].starts_with("node_") ? parse_number(std::string_view(tok[1]).substr(5), 16)
                                                        : std::nullopt;
            if (!id) return malformed("`" + tok[1] + "` is not a node name");
            node.node = NodeId{*id};
            node.leaf = tok[2];
        } else if (tok[0] == "again" && tok.size() == 2) {   // that node evaluated once more, its outputs dropped
            const auto id = tok[1].starts_with("node_") ? parse_number(std::string_view(tok[1]).substr(5), 16) : std::nullopt;
            if (!id) return malformed("`" + tok[1] + "` is not a node name");
            node.node = NodeId{*id};
        } else if (tok[0] == "var" && tok.size() == 2) {
            node.leaf = tok[1];
        } else if ((tok[0] == "f" || tok[0] == "i") && tok.size() == 2 && tok[1].size() == 8 && parse_number(tok[1], 16)) {
            node.leaf = tok[1];
        } else if (tok[0] == "q" && tok.size() == 2 && tok[1].size() == 16 && parse_number(tok[1], 16)) {
            node.leaf = tok[1];
        } else if (tok[0] == "s" && tok.size() == 2 && is_text_bytes(tok[1])) {
            node.leaf = tok[1];
        } else if (tok[0] == "s" && tok.size() == 1 && !lift_kind_off("codegen_empty_text")) {
            // stock spells the empty text `s` with no bytes
        } else if (tok[0] == "graph" && tok.size() == 2 && (tok[1] == "deltatime" || tok[1] == "gametime" || tok[1] == "seed" || tok[1] == "shuttingdown")) {
            node.leaf = tok[1];
        } else if (tok[0] == "thread" && tok.size() == 2 && (tok[1] == "starttime" || tok[1] == "iteratorcount")) {
            node.leaf = tok[1];
        } else if (tok[0] == "qthread" && tok.size() == 2 &&
                   (tok[1] == "spawntime" || tok[1] == "timelinestarttime" || tok[1] == "starttime" || tok[1] == "endtime" || tok[1] == "sourceactor")) {
            node.leaf = tok[1];
        } else if (tok[0] == "fparam" && tok.size() == 3 && tok[1].size() == 1 && parse_number(tok[2], 10)) {
            node.leaf = tok[1] + " " + tok[2];
        } else if ((tok[0] == "farg" || tok[0] == "qarg") && tok.size() == 2 && tok[1] == "1") {
            node.leaf = tok[1];
        } else {
            const OperatorSpec* spec = operator_spec(tok[0]);
            if (spec == nullptr) return malformed("operator `" + tok[0] + "` is not one this generator emits");
            if (tok.size() != spec->operands.size() + 1) {
                return malformed("`" + tok[0] + "` takes " + std::to_string(spec->operands.size()) + " operands");
            }
            for (std::size_t a = 1; a < tok.size(); ++a) {
                const auto ref = tok[a].starts_with("#") ? parse_number(std::string_view(tok[a]).substr(1), 10)
                                                         : std::nullopt;
                if (!ref || *ref + 1 >= k) return malformed("operand `" + tok[a] + "` is not an earlier node");
                node.operands.push_back(static_cast<std::size_t>(*ref));
            }
        }
        root.nodes.push_back(std::move(node));
    }
    return root;
}

void ExprPlanner::plan_operator_root(const OperatorRoot& root) {
    const ExpressionRoot& r = *root.root;
    const std::string where = "the operator root " + node_name(r.dst.node) + "." + r.dst.port;
    int type_code = root.result == 'f' ? 1 : root.result == 'i' ? 0 : root.result == 'b' ? 4 : root.result == 'q' ? 2
                  : root.result == 's' ? 6 : root.result == 'a' ? 7 : -1;
    // eax carries a flag zero-extended, so a flag result also answers an int port
    if (root.result == 'b' && dst_type_code(r.dst) == 0) type_code = 0;
    std::string assign;
    if (type_code < 0) {
        refuse("SCR.CODEGEN.EXPR_OPERATOR_MALFORMED", where + ": result type `" + root.result + "` is not f, i, b, q, s or a.");
        return;
    }
    if (!destination(r.dst, type_code, where, assign)) return;

    std::ostringstream body;
    std::set<u64> done, active;
    bool reads_data = false;
    const std::optional<std::string> last = operator_dag(root, where, "x", body, done, active, reads_data);
    if (!last) return;
    // A flag port takes the byte as it is: a `bool` member would squash a raw 5 to 1.
    const bool raw_flag = type_code == 4 && !assign.empty();
    if (raw_flag) assign = "copy_bytes(&" + assign.substr(0, assign.find(" = ")) + ", &v, 1);";
    emit_accessor(r.dst, type_code, assign, reads_data, body.str(),
                  type_code == 0 ? "static_cast<int>(" + *last + ")" : *last, raw_flag ? "unsigned char" : nullptr,
                  is_plain_read(root), reads_only_clocks(root));
}

static bool lists_all(const AccessorOrder& order, const std::set<std::string>& ports) {
    return std::ranges::all_of(ports, [&](const std::string& p) { return std::ranges::find(order.ports, p) != order.ports.end(); });
}

// Where the graph leaves the order of a map maker's inputs open, those that ask the engine follow the ones it lists, in
// the order the node lists them.
void ExprPlanner::order_by_inputs(std::vector<AccessorOrder>& orders) const {
    const auto whole = [](std::string_view member) {   // `color` for `color_y`
        return member.size() > 2 && member[member.size() - 2] == '_' && std::string_view("xyzw").find(member.back()) != std::string_view::npos ? member.substr(0, member.size() - 2) : member;
    };
    for (const auto& [node, ports] : engine_accessors_) {
        const auto inputs = input_orders_.find(node);
        if (ports.size() < 2 || inputs == input_orders_.end()) continue;
        auto order = std::ranges::find(orders, NodeId{node}, &AccessorOrder::node);
        if (order != orders.end() && lists_all(*order, ports)) continue;
        if (order == orders.end()) order = orders.insert(orders.end(), AccessorOrder{NodeId{node}, {}});
        const auto rank = [&](const std::string& port) {
            const auto same = [&](std::string_view name) { return port_member(name) == port; };
            const auto lane = [&](std::string_view name) { return whole(port_member(name)) == whole(port); };
            const auto at = std::ranges::find_if(*inputs->second, same);
            return (at != inputs->second->end() ? at : std::ranges::find_if(*inputs->second, lane)) - inputs->second->begin();
        };
        std::vector<std::string> open;
        std::ranges::copy_if(ports, std::back_inserter(open), [&](const std::string& p) { return std::ranges::find(order->ports, p) == order->ports.end(); });
        std::ranges::stable_sort(open, {}, rank);
        order->ports.insert(order->ports.end(), open.begin(), open.end());
    }
}

// Each component's body lists its engine leaves in the order stock's accessor pulls them. The one
// accessor evaluates every engine node once, so its order is the one total order all components agree
// on; none when they disagree or leave two nodes unordered. A map maker's node takes x's nodes first, then y's.
std::optional<std::vector<u64>> ExprPlanner::vector_evaluation_order(NodeId into, const std::vector<const OperatorRoot*>& components) const {
    if (input_orders_.contains(into.raw)) {
        std::vector<u64> order;
        for (const OperatorRoot* c : components) {
            for (const OperatorRoot::Node& n : c->nodes) {
                if (n.op == "port" && std::ranges::find(order, n.node.raw) == order.end()) order.push_back(n.node.raw);
            }
        }
        return order;
    }
    std::map<u64, std::set<u64>> after;   // node -> nodes some component reads right after it
    std::map<u64, int> before_count;
    for (const OperatorRoot* c : components) {
        std::vector<u64> seq;
        for (const OperatorRoot::Node& n : c->nodes) {
            if (n.op == "port" && std::find(seq.begin(), seq.end(), n.node.raw) == seq.end()) seq.push_back(n.node.raw);
        }
        for (std::size_t k = 0; k < seq.size(); ++k) {
            before_count.try_emplace(seq[k], 0);
            if (k > 0 && after[seq[k - 1]].insert(seq[k]).second) ++before_count[seq[k]];
        }
    }
    std::vector<u64> order;
    while (order.size() < before_count.size()) {
        std::optional<u64> next;
        for (const auto& [node, count] : before_count) {
            if (count != 0 || std::find(order.begin(), order.end(), node) != order.end()) continue;
            if (next) return std::nullopt;
            next = node;
        }
        if (!next) return std::nullopt;
        order.push_back(*next);
        for (const u64 later : after[*next]) --before_count[later];
    }
    return order;
}

// The components of one vector port, lifted one DAG each. Stock computes them in one accessor,
// evaluating each upstream node once, in `evaluation_order` where given; so does this one.
void ExprPlanner::plan_vector_operator_root(const std::vector<const OperatorRoot*>& components,
                                            const std::vector<u64>& evaluation_order) {
    const ExpressionRoot& first = *components.front()->root;
    const std::string port = first.dst.port.substr(0, first.dst.port.size() - 2);
    const std::string where = "the vector root " + node_name(first.dst.node) + "." + port;
    const PortRef dst{first.dst.node, port};
    static constexpr const char* kVectorType[] = {nullptr, nullptr, "real2_t", "real3_t", "real4_t"};
    std::string assign;
    const NodeInstance& node = *nodes_.at(dst.node.raw);
    if (node.type_class == "FLOW_SETPARAM") {
        // a vector function output: the accessor's input step stores the whole vector, as for a scalar one
        const auto offset = std::find_if(node.port_values.begin(), node.port_values.end(), [](const auto& p) { return p.first == "param.offset"; });
        if (port != "value" || offset == node.port_values.end() || output_param_size(node) != std::optional<u64>{4 * components.size()}) {
            refuse("SCR.CODEGEN.FLOW_PARAMETER", where + ": a function output whose size is not its " + std::to_string(components.size()) + " components'.");
            return;
        }
        if (!accessors_.insert(expression_symbol(dst.node, dst.port)).second) {
            refuse("SCR.CODEGEN.MULTIPLE_SOURCES", where + " has more than one data edge.");
            return;
        }
        assign = "*reinterpret_cast<" + std::string(kVectorType[components.size()]) + "*>(static_cast<char*>(t.functioncalldata) + " +
                 std::to_string(offset->second.bits) + ") = v;";
    } else if (is_set_variable(node)) {
        if (!destination(dst, 1, where, assign)) return;
    } else if (node.type_class == "FLOW_CALLFUNCTION" || node.type_class == "FLOW_CALLEXTERNAL") {
        // the call itself copies the accessor's result into the callee's parameter
        if (!computes_call_vector(node, port, components.size())) {
            refuse("SCR.CODEGEN.EXPR_INTO_INTRINSIC", where + ": no vector argument of the call takes these components.");
            return;
        }
        if (!accessors_.insert(expression_symbol(dst.node, dst.port)).second) {
            refuse("SCR.CODEGEN.MULTIPLE_SOURCES", where + " has more than one data edge.");
            return;
        }
    } else {
        for (std::size_t k = 0; k < components.size(); ++k) {
            std::string one;   // `n.m_<port>_<member> = v;`
            if (!destination(components[k]->root->dst, 1, where, one)) return;
            assign += (assign.empty() ? "" : " ") + one.substr(0, one.size() - 1) + "." + "xyzw"[k] + ";";
        }
    }
    std::ostringstream body;
    std::set<u64> done;
    bool reads_data = false;
    // A value several components compute (a lerp's one realdiv) is one value in stock's accessor: its
    // guard logs once, so later components reuse it.
    // A call argument marked kSeparateDivides runs it once per component instead.
    const bool separate = node.type_class == "FLOW_CALLFUNCTION" && computes_call_vector(node, port, components.size(), detail::kSeparateDivides);
    SharedValues shared;
    // the parts run in the order the graph records: a division one logs may follow an engine node another reads
    std::vector<const OperatorRoot*> in_order = components;
    const auto recorded = std::find_if(g_.accessor_orders.begin(), g_.accessor_orders.end(), [&](const AccessorOrder& o) { return o.node.raw == dst.node.raw; });
    if (recorded != g_.accessor_orders.end() && !lift_kind_off("vector_lane_order")) {
        std::stable_sort(in_order.begin(), in_order.end(), [&](const OperatorRoot* a, const OperatorRoot* b) {
            const auto rank = [&](const OperatorRoot* c) {
                return std::find(recorded->ports.begin(), recorded->ports.end(), port_member(c->root->dst.port)) - recorded->ports.begin();
            };
            return rank(a) < rank(b);
        });
    }
    // a divide the first part logs before it reads the one engine node runs before that node: the part evaluates it in its place
    const auto divides_first = [&] {
        const std::vector<OperatorRoot::Node>& nodes = in_order.front()->nodes;
        const auto first_of = [&](std::string_view op) { return std::ranges::find(nodes, op, &OperatorRoot::Node::op); };
        return evaluation_order.size() == 1 && first_of("port") != nodes.end() && first_of("fdivz") < first_of("port") &&
               !lift_kind_off("codegen_vector_divide_first");
    };
    if (!divides_first()) {
        for (const u64 id : evaluation_order) {
            std::set<u64> active;
            if (!evaluate(NodeId{id}, body, done, active, reads_data)) return;
        }
    }
    std::map<const OperatorRoot*, std::string> values;
    for (const OperatorRoot* c : in_order) {
        const std::string member = c->root->dst.port.substr(c->root->dst.port.size() - 1);
        if (c->result != 'f') {
            refuse("SCR.CODEGEN.EXPR_OPERATOR_MALFORMED", where + "." + member + ": a vector component is not a float.");
            return;
        }
        std::set<u64> active;
        const std::optional<std::string> last = operator_dag(*c, where + "." + member, member, body, done, active, reads_data, separate ? nullptr : &shared);
        if (!last) return;
        values[c] = *last;
    }
    std::string result = std::string(kVectorType[components.size()]) + "{";
    for (const OperatorRoot* c : components) result += (c == components.front() ? "" : ", ") + values[c];
    emit_accessor(dst, 1, assign, reads_data, body.str(), result + "}", kVectorType[components.size()],
                  std::all_of(components.begin(), components.end(), [](const OperatorRoot* c) { return is_plain_read(*c); }));
}

// The four ids a set-variable stores into an asset element, computed in one accessor as stock does.
void ExprPlanner::plan_asset_element_store(NodeId node, const std::vector<const OperatorRoot*>& parts,
                                           const std::vector<u64>& evaluation_order) {
    const PortRef dst{node, "value"};
    const std::string where = "the asset element root " + node_name(node) + ".value";
    std::string assign;
    if (!destination(dst, 2, where, assign)) return;
    std::ostringstream body;
    std::set<u64> done;
    bool reads_data = false;
    for (const u64 id : evaluation_order) {
        std::set<u64> active;
        if (!evaluate(NodeId{id}, body, done, active, reads_data)) return;
    }
    SharedValues shared;
    std::string value;
    for (const OperatorRoot* p : parts) {
        const std::string member = asset_element_member(std::string_view(p->root->dst.port).substr(6));
        if (p->result != 'q') {
            refuse("SCR.CODEGEN.EXPR_OPERATOR_MALFORMED", where + "." + member + ": an asset element's part is not an id.");
            return;
        }
        std::set<u64> active;
        const std::optional<std::string> id = operator_dag(*p, where + "." + member, member, body, done, active, reads_data, &shared);
        if (!id) return;
        value += (value.empty() ? "static_cast<i64>(" : ", static_cast<i64>(") + *id + ")";
    }
    emit_accessor(dst, 2, assign, reads_data, body.str(), "assetelement_t{" + value + "}", "assetelement_t");
}

// A body lists its engine pulls and its realdivs (the one operator with an effect, its log) first, in
// the order stock runs them, so the body's order is the emission order. Off, the older approximation:
// a realdiv runs as soon as its operands exist, before the pulls it does not read.
std::vector<std::size_t> ExprPlanner::emission_order(const OperatorRoot& root) {
    const std::vector<OperatorRoot::Node>& nodes = root.nodes;
    if (g_mutant_then_evaluates_late) {
        std::vector<std::size_t> uses(nodes.size(), 0), late;
        for (const OperatorRoot::Node& n : nodes) {
            for (const std::size_t a : n.operands) ++uses[a];
        }
        std::vector<std::size_t> order;
        for (std::size_t k = 0; k < nodes.size(); ++k) {
            const bool dropped = nodes[k].op == "port" && uses[k] == 1 &&
                                 std::any_of(nodes.begin() + k, nodes.end(), [&](const auto& n) { return n.op == "then" && n.operands[0] == k; });
            if (dropped) late.push_back(k);
            else if (nodes[k].op == "then" && std::find(late.begin(), late.end(), nodes[k].operands[0]) != late.end()) order.push_back(nodes[k].operands[0]);
            if (!dropped) order.push_back(k);
        }
        return order;
    }
    if (!lift_kind_off("op_realdiv_in_body_order")) {
        std::vector<std::size_t> order(nodes.size());
        for (std::size_t k = 0; k < order.size(); ++k) order[k] = k;
        return order;
    }
    std::vector<int> stage(nodes.size(), -1);   // the latest pull a node needs, by pull rank
    std::map<u64, int> rank;
    for (std::size_t k = 0; k < nodes.size(); ++k) {
        if (nodes[k].op == "port") {
            stage[k] = rank.try_emplace(nodes[k].node.raw, static_cast<int>(rank.size())).first->second;
        }
        for (const std::size_t a : nodes[k].operands) stage[k] = std::max(stage[k], stage[a]);
    }
    std::vector<bool> placed(nodes.size(), false);
    std::vector<std::size_t> order;
    const auto place = [&](const auto& self, std::size_t k) -> void {
        if (placed[k]) return;
        for (const std::size_t a : nodes[k].operands) self(self, a);
        placed[k] = true;
        order.push_back(k);
    };
    for (std::size_t k = 0; k < nodes.size(); ++k) {
        if (nodes[k].op == "port") {
            for (std::size_t j = k + 1; j < nodes.size(); ++j) {
                if (nodes[j].op == "fdivz" && stage[j] < stage[k]) place(place, j);
            }
        }
        place(place, k);
    }
    return order;
}

std::optional<std::string> ExprPlanner::operator_dag(const OperatorRoot& root, const std::string& where,
                                                     const std::string& prefix, std::ostringstream& body,
                                                     std::set<u64>& done, std::set<u64>& active, bool& reads_data,
                                                     SharedValues* shared) {
    std::vector<char> types(root.nodes.size(), '?');
    std::vector<std::size_t> numbers(root.nodes.size());   // each node's value number in `shared`
    for (const std::size_t k : emission_order(root)) {
        const OperatorRoot::Node& n = root.nodes[k];
        if (n.op == "again") {
            if (done.erase(n.node.raw) == 0) {
                refuse("SCR.CODEGEN.EXPR_OPERATOR_MALFORMED", where + " evaluates " + node_name(n.node) + " again before it evaluates it once.");
                return std::nullopt;
            }
            body << "    {\n";
            if (!evaluate(n.node, body, done, active, reads_data)) return std::nullopt;
            body << "    }\n";
            continue;
        }
        std::string value;
        char t = n.op == "f" ? 'f' : n.op == "i" ? 'i' : n.op == "q" ? 'q' : n.op == "s" ? 's' : '?';
        if (n.op == "port") {
            const PortSpec* out = output_port(n.node, n.leaf);
            if (out == nullptr) {
                refuse("SCR.CODEGEN.EXPR_SOURCE_NOT_EXPRESSION",
                       where + " reads " + node_name(n.node) + "." + n.leaf +
                           ", which is not an output of an engine-evaluated expression.");
                return std::nullopt;
            }
            if (!evaluate(n.node, body, done, active, reads_data)) return std::nullopt;
            t = out->type_code == 7 ? 'a' : value_char(out->type_code);
            const std::string o = "o_" + hex_u64(n.node.raw) + "_" + port_member(out->name);
            value = t == 'b' ? "*reinterpret_cast<const unsigned char*>(&" + o + ")" : t == 'f' || t == 's' || t == 'a' ? o : "static_cast<" + std::string(value_ctype(t)) + ">(" + o + ")";
        } else if (n.op == "var" && n.leaf.find('.') != std::string::npos) {   // `<member>.<axis>`: one float of a vector
            const std::size_t dot = n.leaf.find('.');
            const auto var = variables_.find(n.leaf.substr(0, dot));
            const std::optional<VarKind> kind = var != variables_.end() ? var->second->ref.var_kind : std::nullopt;
            const std::string_view axes = !kind                     ? ""
                                          : *kind == VarKind::Real2 ? "xy"
                                          : *kind == VarKind::Real3 ? "xyz"
                                          : *kind == VarKind::Real4 ? "xyzw"
                                          : *kind == VarKind::Rotation && !lift_kind_off("expr_rotation_lane_leaf") ? "xyzw"
                                                                    : "";
            reads_data = true;
            if (const std::string part = n.leaf.substr(dot + 1); kind == VarKind::AssetElement && is_variable_part(*kind, part)) {
                t = 'q';
                value = "static_cast<" + std::string(value_ctype(t)) + ">(d->" + n.leaf.substr(0, dot) + "." + asset_element_member(part) + ")";
            } else {
                t = dot + 2 == n.leaf.size() && axes.find(n.leaf.back()) != std::string_view::npos ? 'f' : '?';
                value = "d->" + n.leaf;
            }
        } else if (n.op == "var") {
            const auto var = variables_.find(n.leaf);
            if (var != variables_.end() && var->second->ref.var_kind) {
                const VarKind kind = *var->second->ref.var_kind;
                t = kind == VarKind::Real ? 'f' : kind == VarKind::Int ? 'i' : kind == VarKind::Flag ? 'b'
                  : kind == VarKind::Symbol || kind == VarKind::SoundSymbol ? 'q' : kind == VarKind::String ? 's'
                  : kind == VarKind::Actor ? 'a' : '?';
            }
            reads_data = true;
            value = t == 'b' ? "*reinterpret_cast<const unsigned char*>(&d->" + n.leaf + ")"
                  : t == 'f' || t == 's' || t == 'a' ? "d->" + n.leaf
                             : "static_cast<" + std::string(value_ctype(t)) + ">(d->" + n.leaf + ")";
        } else if (n.op == "graph") {
            t = n.leaf == "seed" ? 'i' : n.leaf == "shuttingdown" ? 'b' : 'q';
            value = t == 'b' ? "*reinterpret_cast<const unsigned char*>(&t.graph->" + n.leaf + ")"
                             : "static_cast<" + std::string(value_ctype(t)) + ">(t.graph->" + n.leaf + ")";
        } else if (n.op == "thread") {
            t = 'i';   // the low dword, as stock reads both the start time and a for loop's index
            value = "static_cast<unsigned>(t." + n.leaf + ")";
        } else if (n.op == "qthread") {
            t = 'q';
            value = "static_cast<" + std::string(value_ctype(t)) + ">(t." + n.leaf + ")";
        } else if (n.op == "farg") {
            t = 'f';
            value = "a" + n.leaf;
            float_arg_read_ = true;
        } else if (n.op == "qarg") {
            t = 'q';
            value = "a" + n.leaf;
            qword_arg_read_ = true;
        } else if (n.op == "fparam") {
            // EXECUTION_THREAD::functioncalldata: the enclosing function's parameter block
            t = n.leaf[0];
            const std::string at = "(static_cast<const unsigned char*>(t.functioncalldata) + " + n.leaf.substr(2) + ")";
            value = t == 'b'   ? "*" + at
                    : t == 's' ? "text_param" + at
                               : "*reinterpret_cast<const " + std::string(value_ctype(t)) + "*>" + at;
            constexpr std::string_view kTypeCodes = "fibqsa";
            if (kTypeCodes.find(t) == std::string_view::npos) t = '?';
        } else if (n.op == "f") {
            value = "xf_bits(0x" + n.leaf + "u)";
        } else if (n.op == "i") {
            value = "0x" + n.leaf + "u";
        } else if (n.op == "q") {
            value = "0x" + n.leaf + "ull";
        } else if (n.op == "s") {
            value = "string_t{\"";
            for (std::size_t at = 0; at < n.leaf.size(); at += 2) value += "\\x" + n.leaf.substr(at, 2);
            value += "\"}";
        } else {
            const OperatorSpec& spec = *operator_spec(n.op);
            uses_realdiv_ = uses_realdiv_ || n.op == "fdivz";
            uses_round_ = uses_round_ || n.op == "fround";
            uses_whole_power_ = uses_whole_power_ || n.op == "fpowi";
            uses_sin_ = uses_sin_ || n.op == "fsin";
            uses_invsqrt_ = uses_invsqrt_ || n.op == "finvsqrt" || n.op == "fatan" || n.op == "facos";
            uses_invtan_ = uses_invtan_ || n.op == "fatan" || n.op == "facos";
            uses_invcos_ = uses_invcos_ || n.op == "facos";
            uses_concat_ = uses_concat_ || n.op == "scat";
            uses_compare_ = uses_compare_ || n.op == "scmp" || n.op == "sicmp";
            uses_length_ = uses_length_ || n.op == "slen";
            uses_substring_ = uses_substring_ || n.op == "ssub";
            uses_upper_ = uses_upper_ || n.op == "supper";
            for (std::size_t a = 0; a < n.operands.size(); ++a) {
                const char want = spec.operands[a] == '*' ? types[n.operands[1]] : spec.operands[a];
                if (want != '?' && types[n.operands[a]] != want) {
                    refuse("SCR.CODEGEN.EXPR_OPERATOR_MALFORMED", where + ": operand " + std::to_string(a + 1) +
                                                                      " of `" + n.op + "` is not of type " + want + ".");
                    return std::nullopt;
                }
            }
            t = spec.result == '*' ? types[n.operands[1]] : spec.result;
            value = std::string(spec.form);
            // Dividing by 0, or the smallest number by -1, ends the game. In a map maker's script the first gives 0 and the
            // second wraps, as on a server.
            if ((n.op == "idiv" || n.op == "irem") && !g_.input_orders.empty()) {
                value = std::string("($2 == 0u ? 0u : static_cast<unsigned>(static_cast<long long>(static_cast<int>($1)) ") +
                        (n.op == "idiv" ? '/' : '%') + " static_cast<int>($2)))";
            }
            for (std::size_t a = 0; a < n.operands.size(); ++a) {
                const std::string key = "$" + std::to_string(a + 1), ref = prefix + std::to_string(n.operands[a]);
                for (std::size_t at = value.find(key); at != std::string::npos; at = value.find(key, at + ref.size())) {
                    value.replace(at, key.size(), ref);
                }
            }
        }
        if (t == '?') {
            refuse("SCR.CODEGEN.EXPR_OPERATOR_LEAF",
                   where + " reads `" + n.leaf + "`, which is not a declared real, int or flag variable.");
            return std::nullopt;
        }
        types[k] = t;
        if (shared != nullptr) {
            std::string key = n.op + ' ' + n.leaf + ' ' + hex_u64(n.node.raw);
            for (const std::size_t a : n.operands) key += ' ' + std::to_string(numbers[a]);
            const auto [at, fresh] = shared->try_emplace(std::move(key), shared->size(), prefix + std::to_string(k));
            numbers[k] = at->second.first;
            if (!fresh) value = at->second.second;
        }
        body << "    const " << value_ctype(t) << " " << prefix << k << " = " << value << ";\n";
    }
    if (types.back() != root.result) {
        refuse("SCR.CODEGEN.EXPR_OPERATOR_MALFORMED", where + ": the last node is not of the stated result type.");
        return std::nullopt;
    }
    return prefix + std::to_string(root.nodes.size() - 1);
}

std::string bit_helpers_source() {
    return "static float xf_bits(unsigned b) { float f; copy_bytes(&f, &b, 4); return f; }\n"
           "static unsigned xf_raw(float f) { unsigned b; copy_bytes(&b, &f, 4); return b; }\n";
}

std::string realdiv_helper_source() {
    return "static float xf_realdiv(EXECUTION_THREAD& t, float a, float b) {\n"
           "    if (b == 0.0f) {\n"
           "        reinterpret_cast<void (*)(const char*, int, const char*, ...)>(write_log)(t.graph->name, 8, "
           "\"realdiv(%x) divide by zero\", static_cast<int>(t.currentnode));\n"
           "        return a;\n"
           "    }\n"
           "    return a / b;\n"
           "}\n";
}

std::string concat_helper_source() {
    return "static string_t xs_concat(const string_t& a, const string_t& b) {\n"
           "    string_t r = a;\n"
           "    unsigned n = 0;\n"
           "    while (n < 64 && r.data[n]) ++n;\n"
           "    if (n == 64) return r;\n"
           "    unsigned k = 0;\n"
           "    for (; n + k < 63 && b.data[k]; ++k) r.data[n + k] = b.data[k];\n"
           "    r.data[n + k] = 0;\n"
           "    return r;\n"
           "}\n";
}

std::string length_helper_source() {
    return "static unsigned xs_length(const string_t& s) {\n"
           "    const unsigned char* p = reinterpret_cast<const unsigned char*>(s.data);\n"
           "    unsigned n = 0;\n"
           "    while (n < 64 && p[0] != 0) {\n"
           "        unsigned step = 1;\n"
           "        if ((p[0] & 0xf0) == 0xe0 && (p[1] & 0xc0) == 0x80 && (p[2] & 0xc0) == 0x80) step = 3;\n"
           "        else if ((p[0] & 0xe0) == 0xc0 && (p[1] & 0xc0) == 0x80) step = 2;\n"
           "        ++n;\n"
           "        p += step;\n"
           "    }\n"
           "    return n;\n"
           "}\n";
}

std::string substring_helper_source() {
    return "static unsigned char xs_byte(const string_t& s, unsigned k) {\n"
           "    return k < 64 ? static_cast<unsigned char>(s.data[k]) : 0;\n"
           "}\n"
           "static unsigned xs_utf8_step(const string_t& s, unsigned k) {\n"
           "    const unsigned char c = xs_byte(s, k);\n"
           "    if ((c & 0xf0) == 0xe0 && (xs_byte(s, k + 1) & 0xc0) == 0x80 && (xs_byte(s, k + 2) & 0xc0) == 0x80) return 3;\n"
           "    if ((c & 0xe0) == 0xc0 && (xs_byte(s, k + 1) & 0xc0) == 0x80) return 2;\n"
           "    return 1;\n"
           "}\n"
           "static string_t xs_substring(const string_t& s, unsigned start, unsigned count) {\n"
           "    string_t r{};\n"
           "    bool multibyte = false;\n"
           "    for (unsigned k = 0; k < 64 && xs_byte(s, k) != 0 && !multibyte; ++k) multibyte = xs_utf8_step(s, k) > 1;\n"
           "    if (multibyte) {\n"
           "        unsigned taken = 0, out = 0, index = 0;\n"
           "        for (unsigned k = 0; xs_byte(s, k) != 0; ++index) {\n"
           "            const unsigned step = xs_utf8_step(s, k);\n"
           "            if (index >= start && taken < count) {\n"
           "                for (unsigned j = 0; j < step; ++j) r.data[out + j] = static_cast<char>(xs_byte(s, k + j));\n"
           "                out += step;\n"
           "                ++taken;\n"
           "                r.data[out] = 0;\n"
           "            }\n"
           "            k += step;\n"
           "        }\n"
           "        return r;\n"
           "    }\n"
           "    unsigned end = start + 1u + count;\n"
           "    if (end > 64) end = 64;\n"
           "    const unsigned from = start > end ? end : start;\n"
           "    const unsigned limit = end - from - 1u;\n"
           "    unsigned n = 0;\n"
           "    if (limit != 0)\n"
           "        while (n < 63 && xs_byte(s, from + n) != 0) {\n"
           "            r.data[n] = static_cast<char>(xs_byte(s, from + n));\n"
           "            if (++n >= limit) break;\n"
           "        }\n"
           "    r.data[n] = 0;\n"
           "    return r;\n"
           "}\n";
}

std::string compare_helper_source() {
    return "static unsigned xs_compare(const string_t& a, const string_t& b, bool exact) {\n"
           "    for (unsigned n = 0;; ++n) {\n"
           "        signed char c = static_cast<signed char>(a.data[n]), d = static_cast<signed char>(b.data[n]);\n"
           "        if (c == 0 && d == 0) return 0u;\n"
           "        if (!exact) {\n"
           "            if (static_cast<unsigned char>(c - 0x41) <= 0x19) c = static_cast<signed char>(c + 0x20);\n"
           "            if (static_cast<unsigned char>(d - 0x41) <= 0x19) d = static_cast<signed char>(d + 0x20);\n"
           "        }\n"
           "        if (c < d) return 0xffffffffu;\n"
           "        if (c > d) return 1u;\n"
           "    }\n"
           "}\n";
}

std::string whole_power_helper_source() {
    return "static float xf_powi(float v, unsigned power) {\n"
           "    int e = static_cast<int>(power);\n"
           "    float r = 1.0f;\n"
           "    if (e == 0) return r;\n"
           "    if (e < 0) {\n"
           "        e = static_cast<int>(0u - power);\n"
           "        v = 1.0f / v;\n"
           "    }\n"
           "    while (e > 1) {\n"
           "        if (e & 1) {\n"
           "            r *= v;\n"
           "            --e;\n"
           "        }\n"
           "        e >>= 1;\n"
           "        v *= v;\n"
           "    }\n"
           "    return r * v;\n"
           "}\n";
}

std::string round_helper_source() {
    return "static float xf_round(float v, unsigned digits) {\n"
           "    const int d = static_cast<int>(digits);\n"
           "    float scale = 1.0f;\n"
           "    if (d != 0) {\n"
           "        float b = d < 0 ? xf_bits(0x3dcccccdu) : 10.0f;\n"
           "        int e = d < 0 ? static_cast<int>(0u - digits) : d;\n"
           "        while (e > 1) {\n"
           "            if (e & 1) {\n"
           "                scale *= b;\n"
           "                --e;\n"
           "            }\n"
           "            e >>= 1;\n"
           "            b *= b;\n"
           "        }\n"
           "        scale *= b;\n"
           "    }\n"
           "    const float x = scale * v + 0.5f;\n"
           "    unsigned i = static_cast<unsigned>(static_cast<int>(x));\n"
           "    if (static_cast<float>(static_cast<int>(i)) > x) --i;\n"
           "    return static_cast<float>(static_cast<int>(i)) / scale;\n"
           "}\n";
}

std::string sin_helper_source() {
    return "static const unsigned xf_sin_table[200] = {" +
           radmath_table([](int k) { return std::sin(k * 3.14159265358979323846 / 199); }) + "};\n"
           "static float xf_sin(float x) {\n"
           "    if (x != x) return 0.0f;\n"
           "    const float pi = xf_bits(0x40490fdbu), two_pi = xf_bits(0x40c90fdbu), step = xf_bits(0x3c815386u);\n"
           "    const float sign = x > 0.0f ? 1.0f : -1.0f;\n"
           "    float a = xf_bits(xf_raw(x) & 0x7fffffffu) / two_pi;\n"
           "    int c = static_cast<int>(a);\n"
           "    if (static_cast<float>(c) > a) --c;\n"
           "    a = (a - static_cast<float>(c)) * two_pi;\n"
           "    const float half = a > pi ? -1.0f : 1.0f;\n"
           "    a = a / pi;\n"
           "    c = static_cast<int>(a);\n"
           "    if (static_cast<float>(c) > a) --c;\n"
           "    a = (a - static_cast<float>(c)) * pi;\n"
           "    unsigned i = static_cast<unsigned>(static_cast<long long>(a * 200.0f / pi));\n"
           "    if (i > 199u) i = 199u;\n"
           "    const unsigned j = i + 1u > 199u ? 199u : i + 1u;\n"
           "    const float f = (a - static_cast<float>(static_cast<long long>(i)) * step) / step;\n"
           "    return (f * xf_bits(xf_sin_table[j]) + (1.0f - f) * xf_bits(xf_sin_table[i])) * (half * sign);\n"
           "}\n";
}

std::string invsqrt_helper_source() {
    return "static float xf_invsqrt(float x) {\n"
           "    if (!(xf_bits(0x34000000u) < xf_bits(xf_raw(x) & 0x7fffffffu)) && x == x) return xf_bits(0x7f7fffffu);\n"
           "    const float half = x * 0.5f;\n"
           "    float y = xf_bits(0x5f3759dfu - static_cast<unsigned>(static_cast<int>(xf_raw(x)) >> 1));\n"
           "    for (int k = 0; k < 4; ++k) y = y * (1.5f - half * y * y);\n"
           "    return y;\n"
           "}\n";
}

std::string invtan_helper_source() {
    return "static const unsigned xf_invtan_table[200] = {" +
           radmath_table([](int k) { const double t = k * 6.0 / 199; return std::atan(t * t); }) + "};\n"
           "static float xf_invtan(float x) {\n"
           "    if (x != x) return 0.0f;\n"
           "    const float sign = x > 0.0f ? 1.0f : -1.0f;\n"
           "    const float s = 1.0f / xf_invsqrt(xf_bits(xf_raw(x) & 0x7fffffffu));\n"
           "    const float scaled = s * 200.0f / 6.0f;\n"
           "    unsigned i = scaled >= -9223372036854775808.0f && scaled < 9223372036854775808.0f\n"
           "                     ? static_cast<unsigned>(static_cast<long long>(scaled)) : 0u;\n"
           "    if (i > 199u) i = 199u;\n"
           "    float r;\n"
           "    if (i == 199u) {\n"
           "        float q = s * s / 494.0f;\n"
           "        q = !(1.0f > q) ? 1.0f : 0.0f < q ? q : 0.0f;\n"
           "        r = (1.0f - q) * xf_bits(xf_invtan_table[199]) + q * xf_bits(0x3fc90fdbu);\n"
           "    } else {\n"
           "        const float step = xf_bits(0x3cf6feb7u);\n"
           "        const float f = (s - static_cast<float>(i) * step) / step;\n"
           "        r = (1.0f - f) * xf_bits(xf_invtan_table[i]) + f * xf_bits(xf_invtan_table[i + 1u]);\n"
           "    }\n"
           "    return r * sign;\n"
           "}\n";
}

std::string invcos_helper_source() {
    return "static float xf_invcos(float x) {\n"
           "    if (-1.0f > x) return xf_bits(0xff7fffffu);\n"
           "    if (x > 1.0f) return xf_bits(0x7f7fffffu);\n"
           "    if (x != x) return 0.0f;\n"
           "    const bool negative = 0.0f > x;\n"
           "    if (negative) x = xf_bits(xf_raw(x) & 0x7fffffffu);\n"
           "    const float r = xf_invtan(1.0f / xf_invsqrt(1.0f - x * x) / x);\n"
           "    return negative ? xf_bits(0x40490fdbu) - r : r;\n"
           "}\n";
}

std::string upper_helper_source() {
    return "static string_t xs_upper(const string_t& s) {\n"
           "    string_t r{};\n"
           "    unsigned n = 0;\n"
           "    for (; n < 63 && s.data[n]; ++n) {\n"
           "        const unsigned char c = static_cast<unsigned char>(s.data[n]);\n"
           "        r.data[n] = static_cast<char>(c - 0x61u <= 0x19u ? c - 0x20u : c);\n"
           "    }\n"
           "    r.data[n] = 0;\n"
           "    return r;\n"
           "}\n";
}

// every generated helper function source, for operator_key_text
constexpr std::string (*kHelperSources[])() = {
    bit_helpers_source,
    realdiv_helper_source,
    concat_helper_source,
    length_helper_source,
    substring_helper_source,
    compare_helper_source,
    round_helper_source,
    sin_helper_source,
    invsqrt_helper_source,
    invtan_helper_source,
    invcos_helper_source,
    upper_helper_source,
};

Result<ExpressionPlan> ExprPlanner::run() {
    for (const NodeInstance& n : g_.nodes) nodes_.emplace(n.id.raw, &n);
    for (const AccessorOrder& o : g_.input_orders) input_orders_.emplace(o.node.raw, &o.ports);
    gates_ = listener_gates(g_);
    for (const u64 gate : gates_) {
        if (nodes_.count(gate) == 0) {
            refuse("SCR.CODEGEN.FLOW_PARAMETER", "a listener is gated by " + node_name(NodeId{gate}) + ", which is not in the graph.");
        }
    }
    for (const Variable& v : g_.variables) variables_.emplace(v.ref.name, &v);

    for (const LiteralBinding& l : g_.literal_bindings) {
        if (expression_schema(l.dst.node)) inputs_[l.dst.node.raw].push_back({Source::Kind::Literal, l.dst.port, l.value});
    }
    for (const VariablePortEdge& e : g_.variable_port_edges) {
        if (expression_schema(e.dst.node)) {
            inputs_[e.dst.node.raw].push_back({Source::Kind::Variable, e.dst.port, {}, &e.referent});
        }
    }
    std::vector<const DataEdge*> roots;
    for (const DataEdge& e : g_.data_edges) {
        if (expression_schema(e.src.node)) used_outputs_[e.src.node.raw].insert(e.src.port);
        for (const PortSpec* p : vector_output(e.src.node, e.src.port)) used_outputs_[e.src.node.raw].insert(p->name);
        if (expression_schema(e.dst.node)) {
            inputs_[e.dst.node.raw].push_back({Source::Kind::Edge, e.dst.port, {}, nullptr, e.src});
        } else {
            roots.push_back(&e);
        }
    }
    for (auto& [node, ports] : used_outputs_) {
        std::set<std::string> known;
        for (const std::string& p : ports) {
            if (output_port(NodeId{node}, p) != nullptr) known.insert(p);
        }
        ports = std::move(known);   // an unknown port is refused where it is read
    }
    std::vector<OperatorRoot> operator_roots;
    for (const ExpressionRoot& r : g_.expression_roots) {
        if (!is_operator_body(r.body)) continue;   // emit_expressions refuses it
        auto root = parse_operator_root(r);
        if (!root) continue;
        for (const OperatorRoot::Node& n : root->nodes) {
            if (n.op == "port" && output_port(n.node, n.leaf) != nullptr) used_outputs_[n.node.raw].insert(n.leaf);
        }
        if (expression_schema(r.dst.node)) {
            inputs_[r.dst.node.raw].push_back({Source::Kind::Operator, r.dst.port, {}, nullptr, {}, input_ops_.size()});
            input_ops_.push_back(std::move(*root));
            continue;
        }
        operator_roots.push_back(std::move(*root));
    }
    for (const auto& [node, calls] : traces_) {
        for (const TraceCall* c : calls) {
            for (const TraceArg& a : c->args) {
                if (a.kind != TraceArg::Kind::Computed) continue;
                auto root = parse_operator_root(ExpressionRoot{PortRef{NodeId{node}, "log line"}, "op:" + a.text});
                if (!root) continue;
                root->root = nullptr;   // the root it was read from is gone; operator_dag does not need it
                for (OperatorRoot::Node& n : root->nodes) {
                    if (n.op == "port" && output_port(n.node, n.leaf) != nullptr) used_outputs_[n.node.raw].insert(n.leaf);
                    // a log line keeps stock's name of a variable, as its other arguments do
                    if (const auto ours = trace_vars_.find(n.leaf); n.op == "var" && ours != trace_vars_.end()) n.leaf = ours->second;
                }
                trace_ops_.emplace(&a, std::move(*root));
            }
        }
    }
    // An asset element's four ids wired from one engine node are one root, as stock's accessor returns them: the
    // node is evaluated once and the delayed init tested once.
    const auto suffix = [](std::string_view part) { return "_" + port_member(part); };
    std::set<const DataEdge*> planned_edges;
    const auto plan_asset_element = [&](const DataEdge& e) {
        const std::string member = port_member(e.dst.port);
        const auto part = std::ranges::find_if(kAssetElementParts, [&](std::string_view p) { return member.ends_with(suffix(p)); });
        if (part == std::end(kAssetElementParts) || lift_kind_off("codegen_asset_element_whole")) return false;
        const PortRef dst{e.dst.node, e.dst.port.substr(0, e.dst.port.size() - suffix(*part).size())};
        std::vector<const DataEdge*> parts;
        for (const std::string_view p : kAssetElementParts) {
            const auto at = std::ranges::find_if(roots, [&](const DataEdge* r) {
                return r->dst.node == dst.node && r->src.node == e.src.node && port_member(r->dst.port) == port_member(dst.port) + suffix(p);
            });
            if (at == roots.end()) return false;
            parts.push_back(*at);
        }
        planned_edges.insert(parts.begin(), parts.end());
        std::string assign, value;
        for (std::size_t k = 0; k < parts.size(); ++k) {
            const std::string where = "the data edge into " + node_name(dst.node) + "." + parts[k]->dst.port;
            const PortSpec* out = output_port(e.src.node, parts[k]->src.port);
            if (out == nullptr || out->type_code != 2) {
                refuse("SCR.CODEGEN.EXPR_ROOT_PORT", where + ": `" + parts[k]->src.port + "` is no symbol output.");
                return true;
            }
            std::string one;   // `n.m_<port>_<part> = v;`
            if (!destination(parts[k]->dst, 2, where, one)) return true;
            assign += (k ? " " : "") + one.substr(0, one.size() - 1) + "." + asset_element_member(kAssetElementParts[k]) + ";";
            value += (k ? ", static_cast<i64>(o_" : "static_cast<i64>(o_") + hex_u64(e.src.node.raw) + "_" + port_member(out->name) + ")";
        }
        std::ostringstream body;
        std::set<u64> done, active;
        bool reads_data = false;
        if (evaluate(e.src.node, body, done, active, reads_data))
            emit_accessor(dst, 2, assign, reads_data, body.str(), "assetelement_t{" + value + "}", "assetelement_t");
        return true;
    };
    for (const DataEdge* e : roots) {
        if (!planned_edges.contains(e) && !plan_asset_element(*e)) plan_root(*e);
    }
    // A vector port's components (`value.x`, `value.y`, ...) are one root: a set-variable stores the
    // vector whole. A Bind node fills its component ports from one accessor that evaluates each
    // upstream node once, then tests the delayed init once; per-component accessors match that only
    // while no engine node feeds two components.
    std::map<std::pair<u64, std::string>, std::vector<const OperatorRoot*>> vectors;
    for (const OperatorRoot& r : operator_roots) {
        const std::string& port = r.root->dst.port;
        if (component_of(port) && nodes_.count(r.root->dst.node.raw) != 0) {
            vectors[{r.root->dst.node.raw, port.substr(0, port.size() - 2)}].push_back(&r);
        }
    }
    for (auto& [key, components] : vectors) {
        std::sort(components.begin(), components.end(), [](const OperatorRoot* a, const OperatorRoot* b) {
            return std::string_view("xyzw").find(a->root->dst.port.back()) <
                   std::string_view("xyzw").find(b->root->dst.port.back());
        });
    }
    const auto from_x = [](const std::vector<const OperatorRoot*>& components) {
        bool complete = components.size() >= 2;
        for (std::size_t i = 0; i < components.size(); ++i) complete &= components[i]->root->dst.port.back() == "xyzw"[i];
        return complete;
    };
    const auto shares_engine_node = [](const std::vector<const OperatorRoot*>& components, std::set<u64>& engine_nodes) {
        bool shared = false;
        for (const OperatorRoot* c : components) {
            std::set<u64> read;
            for (const OperatorRoot::Node& n : c->nodes) {
                if (n.op == "port") read.insert(n.node.raw);
            }
            for (const u64 id : read) shared |= !engine_nodes.insert(id).second;
        }
        return shared;
    };
    // a real divide two parts share logs once in stock's one accessor, so those parts share one here too
    const auto shares_divide = [](const std::vector<const OperatorRoot*>& components) {
        if (lift_kind_off("codegen_vector_shared_divide")) return false;
        std::map<std::string, std::size_t> number;   // equal values of different parts get one number
        std::set<std::size_t> divides;
        for (const OperatorRoot* c : components) {
            std::vector<std::size_t> of;
            std::set<std::size_t> own;
            for (const OperatorRoot::Node& n : c->nodes) {
                std::string key = n.op + " " + n.leaf + " " + hex_u64(n.node.raw);
                for (const std::size_t a : n.operands) key += " " + std::to_string(of[a]);
                of.push_back(number.try_emplace(std::move(key), number.size()).first->second);
                if (n.op == "fdivz") own.insert(of.back());
            }
            for (const std::size_t d : own)
                if (!divides.insert(d).second) return true;
        }
        return false;
    };
    const auto refuse_vector_order = [&](NodeId node, const std::string& port, std::size_t engine_nodes) {
        refuse("SCR.CODEGEN.EXPR_EVAL_ORDER",
               "the vector port " + node_name(node) + "." + port + " reads " + std::to_string(engine_nodes) +
                   " engine expressions, some in more than one component, and the components' stock "
                   "bodies do not settle one order for evaluating each once.");
    };
    // the graph records in which order stock runs the accessors of this vector's parts
    const auto ordered_lanes = [&](NodeId node, const std::string& port) {
        return std::any_of(g_.accessor_orders.begin(), g_.accessor_orders.end(), [&](const AccessorOrder& o) {
            return o.node.raw == node.raw && std::find(o.ports.begin(), o.ports.end(), port_member(port + ".x")) != o.ports.end();
        });
    };
    std::map<u64, std::vector<const OperatorRoot*>> stored_elements;   // set-variable -> its asset element's parts, in member order
    for (const std::string_view part : kAssetElementParts) {
        for (const OperatorRoot& r : operator_roots) {
            const auto node = nodes_.find(r.root->dst.node.raw);
            if (node != nodes_.end() && is_set_variable(*node->second) && r.root->dst.port == "value." + std::string(part))
                stored_elements[node->first].push_back(&r);
        }
    }
    for (const auto& [node, parts] : stored_elements) {
        if (parts.size() != std::size(kAssetElementParts)) {
            refuse("SCR.CODEGEN.EXPR_ROOT_PORT", "the asset element root " + node_name(NodeId{node}) + ".value does not lift each of its four ids once.");
            continue;
        }
        std::set<u64> engine_nodes;
        if (!shares_engine_node(parts, engine_nodes)) {
            plan_asset_element_store(NodeId{node}, parts, {});
        } else if (const std::optional<std::vector<u64>> order = vector_evaluation_order(NodeId{node}, parts)) {
            plan_asset_element_store(NodeId{node}, parts, *order);
        } else {
            refuse_vector_order(NodeId{node}, "value", engine_nodes.size());
        }
    }
    std::set<std::pair<u64, std::string>> planned;
    for (const OperatorRoot& r : operator_roots) {
        if (stored_elements.contains(r.root->dst.node.raw)) continue;
        const std::string& port = r.root->dst.port;
        const auto group = component_of(port) ? vectors.find({r.root->dst.node.raw, port.substr(0, port.size() - 2)})
                                              : vectors.end();
        if (group == vectors.end()) {
            plan_operator_root(r);
            continue;
        }
        if (stores_vector_whole(*nodes_.at(r.root->dst.node.raw))) continue;
        std::size_t width = 0;
        while (width < 4 && dst_type_code(PortRef{r.root->dst.node, group->first.second + "." + "xyzw"[width]}) == 1) ++width;
        std::set<u64> engine_nodes;
        const bool shared = shares_engine_node(group->second, engine_nodes) || shares_divide(group->second);
        // parts no engine expression feeds may be constants the node sets itself: the others still share one accessor
        const bool rest_is_constant = group->second.size() >= 2 && group->second.size() < width && !ordered_lanes(r.root->dst.node, group->first.second) &&
            std::none_of(roots.begin(), roots.end(), [&](const DataEdge* e) {
                return e->dst.node.raw == group->first.first && e->dst.port.starts_with(group->first.second + ".");
            });
        const bool after_constant_x = rest_is_constant && !nodes_.at(group->first.first)->type_class.starts_with("FLOW_") &&
                                      !lift_kind_off("codegen_vector_after_constant");
        if ((!from_x(group->second) && !after_constant_x) || (group->second.size() != width && !rest_is_constant) || !shared) {
            plan_operator_root(r);
            continue;
        }
        if (!planned.insert(group->first).second) continue;
        if (const std::optional<std::vector<u64>> order = vector_evaluation_order(r.root->dst.node, group->second)) {
            plan_vector_operator_root(group->second, *order);
        } else {
            refuse_vector_order(r.root->dst.node, group->first.second, engine_nodes.size());
        }
    }
    for (const auto& [key, components] : vectors) {
        if (!stores_vector_whole(*nodes_.at(key.first))) continue;
        if (!from_x(components)) {
            refuse("SCR.CODEGEN.EXPR_ROOT_PORT", "the vector root " + node_name(NodeId{key.first}) + "." + key.second +
                                                     " does not lift every component from x on.");
            continue;
        }
        // Stock's set-variable accessor evaluates each engine node once, in its body's order, as a Bind's does:
        // components evaluated one after another would run a node only y reads after the ones x reads.
        std::set<u64> engine_nodes;
        if (!shares_engine_node(components, engine_nodes) || lift_kind_off("set_variable_vector_order")) {
            plan_vector_operator_root(components);
        } else if (const std::optional<std::vector<u64>> order = vector_evaluation_order(NodeId{key.first}, components)) {
            plan_vector_operator_root(components, *order);
        } else {
            refuse_vector_order(NodeId{key.first}, key.second, engine_nodes.size());
        }
    }
    // A derived binding fills an input of a node evaluated inside one body. Where that body's root is
    // lifted, the DAG already computes through it and nothing emitted evaluates the node; where an
    // accessor does evaluate it, the input needs the operator the lift did not name.
    for (const DerivedBinding& d : g_.derived_bindings) {
        if (evaluated_.count(d.dst.node.raw) != 0) {
            refuse("SCR.CODEGEN.EXPR_DERIVED_INPUT",
                   node_name(d.dst.node) + "." + d.dst.port + " is evaluated by an emitted accessor and is fed a "
                   "value derived from " + std::to_string(d.contributors.size()) +
                   " places by an operator the lift did not name.");
        }
    }
    // The probe sees every engine evaluation in sequence, so a node's accessors run in the order the
    // graph records from stock's execute_node; a port it does not list runs after those it does.
    std::vector<AccessorOrder> orders = g_.accessor_orders;
    order_by_inputs(orders);
    for (const AccessorOrder& o : orders) {
        auto lines = plan_.node_inputs.find(o.node.raw);
        if (lines == plan_.node_inputs.end()) continue;
        std::vector<std::string>& ports = input_ports_.at(o.node.raw);
        const auto rank = [&](std::size_t line) {
            return std::find(o.ports.begin(), o.ports.end(), ports[line]) - o.ports.begin();
        };
        std::vector<std::size_t> by_rank(ports.size());
        for (std::size_t k = 0; k < by_rank.size(); ++k) by_rank[k] = k;
        std::stable_sort(by_rank.begin(), by_rank.end(), [&](std::size_t a, std::size_t b) { return rank(a) < rank(b); });
        std::vector<std::string> sorted;
        for (const std::size_t k : by_rank) sorted.push_back(std::move(lines->second[k]));
        lines->second = std::move(sorted);
        std::vector<std::string> sorted_ports;
        for (const std::size_t k : by_rank) sorted_ports.push_back(ports[k]);
        ports = std::move(sorted_ports);
    }
    // with or without a probe order, the order emitted is the order the inputs run in
    std::vector<u64> with_inputs;
    for (const auto& [node, lines] : plan_.node_inputs) with_inputs.push_back(node);
    std::sort(with_inputs.begin(), with_inputs.end());
    for (const u64 node : with_inputs) record_order(node, input_ports_.at(node));
    // Stock reads a vector port through one accessor that computes every lane, then tests the delayed
    // init once. A lane accessor that yields would skip the later lanes' engine evaluations (db94b293's
    // newsize.y), so lanes run back to back, keep their values, and test and store after the last.
    if (!lift_kind_off("vector_lanes_one_yield")) {
        for (const auto& [key, lanes] : lane_inputs_) {
            if (lanes.size() < 2) continue;
            std::vector<std::string>& lines = plan_.node_inputs.at(key.first);
            const std::vector<std::string>& ports = input_ports_.at(key.first);
            std::vector<std::pair<std::size_t, const LaneInput*>> at;
            for (const LaneInput& l : lanes) {
                at.emplace_back(std::find(ports.begin(), ports.end(), l.port) - ports.begin(), &l);
            }
            std::sort(at.begin(), at.end());
            if (at.back().first >= ports.size() || at.back().first - at.front().first + 1 != at.size()) continue;
            const bool yields = std::any_of(lanes.begin(), lanes.end(), [](const LaneInput& l) { return l.yields; });
            std::string stores;
            for (const auto& [line, lane] : at) {
                lines[line] = "const auto lane_" + lane->port + " = " + lane->call + ";";
                stores += " { const auto v = lane_" + lane->port + "; " + lane->assign + " }";
            }
            lines[at.back().first] += (yields ? " if (t.needsdelayinit) return -1;" : "") + stores;
        }
    }
    for (const auto& [node, ports] : engine_accessors_) {
        if (ports.size() < 2) continue;
        const auto order = std::ranges::find(orders, NodeId{node}, &AccessorOrder::node);
        if (order != orders.end() && lists_all(*order, ports)) continue;
        std::string listed;
        for (const std::string& p : ports) listed += (listed.empty() ? "" : ", ") + p;
        refuse("SCR.CODEGEN.EXPR_EVAL_ORDER",
               node_name(NodeId{node}) + " has " + std::to_string(ports.size()) + " accessors (" + listed +
                   ") that each evaluate engine expressions, and the graph records no order "
                   "for them all. Stock calls them in the order its execute_node does.");
    }
    // A derived value on a port nothing emitted would reach the node as its zeroed default.
    for (const DerivedBinding& d : g_.derived_bindings) {
        if (expression_schema(d.dst.node) != nullptr || accessors_.count(expression_symbol(d.dst.node, d.dst.port)) != 0) continue;
        refuse("SCR.CODEGEN.DERIVED_UNEMITTED",
               node_name(d.dst.node) + "." + d.dst.port + " is fed a value derived from " +
                   std::to_string(d.contributors.size()) +
                   " places by an operator the lift did not name, and no emitted accessor computes it.");
    }
    for (const VariableWriteEdge& w : g_.variable_writes) {
        if (w.source.kind == PlaceKind::Expression && accessors_.count(w.source.name) == 0) {
            refuse("SCR.CODEGEN.EXPR_WRITE_WITHOUT_ACCESSOR",
                   "the write to `" + w.referent.name + "` in " + w.body + " stores `" + w.source.name +
                       "`, an expression the lift did not resolve to one engine-evaluated output.");
        }
    }

    for (const NodeInstance& n : g_.nodes) {
        const bool tests_accessor = ((n.type_class == "FLOW_BRANCH" || n.type_class == "FLOW_WAITUNTIL") &&
                                     std::any_of(n.port_values.begin(), n.port_values.end(),
                                                 [](const auto& p) { return p.first == "condition.expression"; })) ||
                                    switches_on_accessor(n);
        if (tests_accessor && accessors_.count(expression_symbol(n.id, "condition")) == 0) {
            refuse("SCR.CODEGEN.EXPR_BRANCH_WITHOUT_ACCESSOR",
                   node_name(n.id) + " branches on its `condition` accessor, which the lift did not resolve to "
                   "one engine-evaluated output or a lifted operator.");
        }
        for (const std::string port : {"component", "actor"}) {
            if (!listens_by_accessor(n, port) || accessors_.count(expression_symbol(n.id, port)) != 0) continue;
            refuse("SCR.CODEGEN.EXPR_GATE_WITHOUT_ACCESSOR",
                   node_name(n.id) + "'s listener filters on its `" + port + "` accessor, which the lift did not resolve to "
                   "one engine-evaluated output or a lifted operator.");
        }
        if (gates_.count(n.id.raw) != 0 && accessors_.count(expression_symbol(n.id, "shouldexecute")) == 0) {
            refuse("SCR.CODEGEN.EXPR_GATE_WITHOUT_ACCESSOR",
                   node_name(n.id) + "'s listener is gated by its `shouldexecute` accessor, which the lift did not "
                   "resolve to one engine-evaluated output or a lifted operator.");
        }
        const bool counts_by_accessor = n.type_class == "FLOW_FORLOOP" &&
                                        std::any_of(n.port_values.begin(), n.port_values.end(),
                                                    [](const auto& p) { return p.first == "count.expression"; });
        const bool repeats_by_accessor = n.type_class == "FLOW_REPEAT" &&
                                         std::any_of(n.port_values.begin(), n.port_values.end(),
                                                     [](const auto& p) { return p.first == "value.expression"; });
        if (repeats_by_accessor && accessors_.count(expression_symbol(n.id, "value")) == 0) {
            refuse("SCR.CODEGEN.EXPR_COUNT_WITHOUT_ACCESSOR",
                   node_name(n.id) + " repeats up to its `value` accessor, which the lift did not resolve to one "
                   "engine-evaluated output or a lifted operator.");
        }
        if (counts_by_accessor && accessors_.count(expression_symbol(n.id, "count")) == 0) {
            refuse("SCR.CODEGEN.EXPR_COUNT_WITHOUT_ACCESSOR",
                   node_name(n.id) + " loops up to its `count` accessor, which the lift did not resolve to one "
                   "engine-evaluated output or a lifted operator.");
        }
    }

    for (const auto& opened : head_traces_) {
        if (!opened_accessors_.contains(opened.first)) refuse("SCR.CODEGEN.TRACE", opened.first + " opens with a write_log trace, and codegen writes no such accessor.");
    }
    Result<ExpressionPlan> out;
    if (!st_.ok()) {
        for (const Diagnostic& d : st_.diagnostics()) out.add(d);
        return out;
    }
    const std::string bit_helpers = operator_roots.empty() ? "" : bit_helpers_source();
    // stock's realdiv: an ordered zero divisor logs and keeps the dividend (a NaN divides)
    const std::string realdiv_helper = !uses_realdiv_ ? "" : realdiv_helper_source();
    // stock's string_t operator+: the second text is appended up to the 63-byte limit
    const std::string concat_helper = !uses_concat_ ? "" : concat_helper_source();
    // stock's inline STRINGLENGTH: UTF-8 characters up to 64, a 3-byte or 2-byte sequence counting once
    const std::string length_helper = !uses_length_ ? "" : length_helper_source();
    // stock's NRadString::SubString into an empty text. A text holding a 3-byte or 2-byte UTF-8 sequence counts
    // characters from `start`, with no byte bound; any other counts bytes, clamped so start + count stays within 63
    // (start + 1 + count wraps, so count -1 copies to the terminator). A byte past the 64 reads as 0: stock reads the
    // empty text it writes, which SUBSTRING's frame copy puts right after the text
    const std::string substring_helper = !uses_substring_ ? "" : substring_helper_source();
    // stock's inline text compare: signed bytes, A-Z folded unless exact; -1, 0 or 1
    const std::string compare_helper = !uses_compare_ ? "" : compare_helper_source();
    // stock's REALROUND::Execute: scale by 10 (or 0.1) to the |digits| by squaring, add a half, floor, unscale
    const std::string round_helper = !uses_round_ ? "" : round_helper_source();
    // a number to a whole power by squaring, in stock's order of multiplies; a negative power raises 1/v
    const std::string whole_power_helper = !uses_whole_power_ ? "" : whole_power_helper_source();
    // NRadMath::Sin: x wrapped into [0, pi) with its sign kept apart, then a 200-entry table over [0, pi]
    // (sin(k pi / 199) to six decimals) read with linear interpolation
    const std::string sin_helper = !uses_sin_ ? "" : sin_helper_source();
    // NRadMath::InvSqrt: 0x5f3759df and four Newton steps; FLT_MAX at |x| <= FLT_EPSILON
    const std::string invsqrt_helper = !uses_invsqrt_ ? "" : invsqrt_helper_source();
    // NRadMath::InvTan: a 200-entry table over [0, 6] in sqrt(|x|) (atan(t * t) to six decimals) read with
    // linear interpolation, blended toward pi/2 past its end. The index is the truncated value's low dword: an
    // out-of-range convert gives 0x8000000000000000, so index 0
    const std::string invtan_helper = !uses_invtan_ ? "" : invtan_helper_source();
    // NRadMath::InvCos: -FLT_MAX below -1, FLT_MAX above 1, then InvTan(sqrt(1 - x x) / |x|) reflected for x < 0
    const std::string invcos_helper = !uses_invcos_ ? "" : invcos_helper_source();
    // stock's STRINGUPPER: at most 63 bytes, a..z moved to A..Z, every other byte (UTF-8 included) kept
    const std::string upper_helper = !uses_upper_ ? "" : upper_helper_source();
    plan_.functions = bit_helpers + realdiv_helper + concat_helper + compare_helper + length_helper + substring_helper + round_helper + whole_power_helper + sin_helper + invsqrt_helper +
                      invtan_helper + invcos_helper + upper_helper +
                      arrays_.str() + plan_.functions;
    return Result<ExpressionPlan>(std::move(plan_));
}

}  // namespace

bool is_operator_body(std::string_view body) {
    return body.starts_with("op:");
}

Result<ExpressionPlan> plan_expressions(const ScriptGraph& g, const SchemaTable& schema) {
    return ExprPlanner(g, schema).run();
}

}  // namespace echo::script::detail

namespace echo::script {
namespace {

// the xf_ / xs_ names a text mentions, in first-mention order
std::vector<std::string> helper_names(std::string_view text) {
    const auto word = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; };
    std::vector<std::string> names;
    for (std::size_t at = 0; (at = text.find('x', at)) != std::string_view::npos; ++at) {
        if ((at > 0 && word(text[at - 1])) || at + 3 > text.size() || (text[at + 1] != 'f' && text[at + 1] != 's') || text[at + 2] != '_') continue;
        std::size_t stop = at + 3;
        while (stop < text.size() && word(text[stop])) ++stop;
        names.emplace_back(text.substr(at, stop - at));
        at = stop;
    }
    return names;
}

// a source defines the first helper name on each of its `static` lines
bool defines(std::string_view source, std::string_view name) {
    for (std::size_t at = 0; at < source.size();) {
        const std::size_t eol = std::min(source.find('\n', at), source.size());
        const std::string_view line = source.substr(at, eol - at);
        if (line.starts_with("static ")) {
            const std::vector<std::string> on_line = helper_names(line);
            if (!on_line.empty() && on_line.front() == name) return true;
        }
        at = eol + 1;
    }
    return false;
}

}  // namespace

std::string operator_key_text(std::string_view op) {
    const auto spec = std::find_if(std::begin(detail::kOperators), std::end(detail::kOperators),
                                   [&](const detail::OperatorSpec& s) { return s.op == op; });
    if (spec == std::end(detail::kOperators)) return {};
    std::string out = std::string(spec->op) + '\t' + spec->result + '\t' + std::string(spec->operands) + '\t' + std::string(spec->form) + '\n';
    std::vector<std::string> pending = helper_names(spec->form);
    std::vector<std::string> seen;
    std::vector<bool> added(std::size(detail::kHelperSources), false);
    for (std::size_t k = 0; k < pending.size(); ++k) {
        const std::string name = pending[k];
        if (std::find(seen.begin(), seen.end(), name) != seen.end()) continue;
        seen.push_back(name);
        bool found = false;
        for (std::size_t s = 0; s < std::size(detail::kHelperSources) && !found; ++s) {
            const std::string source = detail::kHelperSources[s]();
            if (!defines(source, name)) continue;
            found = true;
            if (added[s]) break;
            added[s] = true;
            out += source;
            for (std::string& called : helper_names(source)) pending.push_back(std::move(called));
        }
        if (!found) out += "undefined " + name + '\n';
    }
    return out;
}

std::string mutated_step(std::string_view step) {
    std::vector<std::string> tok = detail::split(step, ' ');
    const auto spec = std::find_if(std::begin(detail::kOperators), std::end(detail::kOperators),
                                   [&](const detail::OperatorSpec& s) { return s.op == tok[0]; });
    if (spec == std::end(detail::kOperators) || tok.size() != spec->operands.size() + 1) return {};
    const auto joined = [&] {
        std::string out;
        for (const std::string& t : tok) out += (out.empty() ? "" : " ") + t;
        return out;
    };
    for (const detail::OperatorSpec& s : detail::kOperators) {
        if (s.op != spec->op && s.result == spec->result && s.operands == spec->operands) {
            tok[0] = s.op;
            return joined();
        }
    }
    for (std::size_t a = 0; a < spec->operands.size(); ++a) {
        for (std::size_t b = a + 1; b < spec->operands.size(); ++b) {
            if (spec->operands[a] == '?' || spec->operands[a] != spec->operands[b] || tok[a + 1] == tok[b + 1]) continue;
            std::swap(tok[a + 1], tok[b + 1]);
            return joined();
        }
    }
    return {};
}

}  // namespace echo::script
