#include "codegen_internal.hpp"

#include <echo/foundation/id_name.hpp>
#include <echo/scripting/lift_switches.hpp>
#include <echo/scripting/timeline_clips.hpp>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <map>
#include <optional>
#include <set>
#include <sstream>

namespace echo::script {
namespace detail {

static std::string c_text(std::string_view s) {
    std::string out = "\"";
    for (const unsigned char ch : s) {
        if (ch == '\\' || ch == '"') {
            out += '\\';
            out += static_cast<char>(ch);
        } else if (ch == '\n') {
            out += "\\n";
        } else if (ch == '\t') {
            out += "\\t";
        } else if (ch < 0x20 || ch >= 0x7f) {
            char esc[8];
            std::snprintf(esc, sizeof esc, "\\%03o", ch);
            out += esc;
        } else {
            out += static_cast<char>(ch);
        }
    }
    return out + "\"";
}

// A Data argument names stock's EXECUTION_DATA member; a variable is spelled there
// `variable_<kind>_<16-hex name hash>`, which maps to the graph variable of that kind and hash.
// Every other member (flow state) keeps stock's spelling in ours.
std::map<std::string, std::string> stock_variable_members(const ScriptGraph& g) {
    std::map<std::string, std::string> out;
    for (const ScriptVariable& v : g.variables) {
        const std::string& name = v.ref.name;
        const std::size_t cut = name.rfind('_');
        if (!v.ref.var_kind || cut == std::string::npos) continue;
        const std::string hex = name.substr(cut + 1);
        if (hex.empty() || hex.size() > 16 || hex.find_first_not_of("0123456789abcdef") != std::string::npos) continue;
        out.emplace("variable_" + std::string(var_kind_name(*v.ref.var_kind)) + "_" + std::string(16 - hex.size(), '0') + hex, name);
    }
    return out;
}

void emit_trace(std::ostream& o, const std::vector<const TraceCall*>& calls,
                const std::map<std::string, std::string>& variable_members) {
    for (const TraceCall* c : calls) {
        o << "    reinterpret_cast<void (*)(const char*, int, const char*, ...)>(write_log)(t.graph->name, " << c->level << ", "
          << c_text(c->format);
        for (const TraceArg& a : c->args) {
            char num[24];
            std::snprintf(num, sizeof num, "0x%llxu", static_cast<unsigned long long>(a.value));
            switch (a.kind) {
            case TraceArg::Kind::Text: o << ", " << c_text(a.text); break;
            case TraceArg::Kind::Int: o << ", " << num; break;
            case TraceArg::Kind::Member: o << ", *reinterpret_cast<const u64*>(&n." << a.text << ")"; break;
            case TraceArg::Kind::Computed: o << ", " << a.text; break;   // the planner has put the variable that holds it here
            case TraceArg::Kind::Data: {
                const auto ours = variable_members.find(a.text);
                const char* narrow = a.width == 1 ? "unsigned char" : a.width == 2 ? "unsigned short" : a.width == 4 ? "unsigned" : nullptr;
                o << ", " << (narrow ? std::string("static_cast<unsigned>(*reinterpret_cast<const ") + narrow + "*>("
                                     : std::string("*reinterpret_cast<const u64*>("))
                  << "reinterpret_cast<const char*>(&t.graph->data->" << (ours != variable_members.end() ? ours->second : a.text)
                  << ") + " << num << (narrow ? "))" : ")");
                break;
            }
            }
        }
        o << ");\n";
    }
}

Diagnostic block(std::string code, std::string subject, std::string message) {
    Diagnostic d;
    d.severity = Severity::Blocking;
    d.code = std::move(code);
    d.subject = std::move(subject);
    d.message = std::move(message);
    return d;
}

std::string hex_u64(u64 v) {
    char b[27];
    std::snprintf(b, sizeof(b), "0x%016llxULL", static_cast<unsigned long long>(v));
    return b;
}

std::string execute_symbol(NodeId n) {
    char b[40];
    std::snprintf(b, sizeof(b), "execute_node_%llx", static_cast<unsigned long long>(n.raw));
    return b;
}

// A node id is 64 raw bits that order SIGNED, so it is emitted as a cast rather than as a decimal:
// the cast is exact for every bit pattern, including the one a decimal literal cannot spell.
std::string signed_id(NodeId n) { return "static_cast<i64>(" + hex_u64(n.raw) + ")"; }

// The C++ member a port's value lives in on OUR side of the boundary.
//
// ★ Codes 6 and 7 were REFUSED until their sizes were measured, because the member is what the
//   engine's setter writes INTO and one too small is a buffer overrun in the engine's own process.
//   Both are now measured, from two independent Windows sources:
//     * the PDB type stream states `sizeof` outright -- `string_t` 64 and `actor_var_t` 24, each
//       with ONE distinct value across all 567 shipped PDBs;
//     * the shipped constructors agree -- APPENDTEXTNODE bounds its code-6 copy at 0x3F and writes
//       the terminator at [63], a 64-byte inline buffer; TRANSFORMSETPOSITIONNODE initialises its
//       code-7 member as gamespace/idx/genidx/nodeid, 8+4+4+8 = 24.
//   ★ The field NAMES are illustrative; the SIZE is the load-bearing measurement, and the
//   `static_assert` travelling with the emitted module is what holds it.
const char* member_type(int code) {
    switch (code) {
        case 0: return "int";
        case 1: return "float";
        case 2: return "u64";
        case 3: return "u64";
        case 4: return lift_kind_off("codegen_flag_byte") ? "bool" : "unsigned char";   // stock copies a flag's byte; only a compare makes 0 or 1
        case 5: return "const char*";
        case 6: return "string_t";
        case 7: return "actor_var_t";
        case 8: return "real3_t";
        default: return nullptr;
    }
}

namespace {

Status refuse_channels(const ScriptGraph& g, const char* owner,
                       std::initializer_list<std::pair<const char*, std::size_t>> channels) {
    Status st;
    for (const auto& ch : channels) {
        if (ch.second == 0) continue;
        st.add(block("SCR.CODEGEN.UNSUPPORTED_CHANNEL", g.asset,
                     std::string("the graph carries ") + std::to_string(ch.second) + " " + ch.first +
                         ", which " + owner + " emits and this generator does not yet. The channel "
                         "is not dropped and the graph is not partially emitted."));
    }
    return st;
}

}  // namespace

// Derived bindings are refused by plan_expressions where an emitted accessor evaluates the node they fill.
Status emit_expressions(const ScriptGraph& g) {
    Status st;
    std::string unlifted;
    std::size_t count = 0;
    for (const ExpressionRoot& r : g.expression_roots) {
        if (is_operator_body(r.body) || parse_curve_body(r.body)) continue;   // a curve is sampled by its clip node
        unlifted += (count++ ? ", " : "") + r.body;
    }
    if (count) {
        st.add(block("SCR.CODEGEN.UNSUPPORTED_CHANNEL", g.asset,
                     "the graph carries " + std::to_string(count) + " expression roots whose operator is not lifted (" +
                         unlifted + "), which S4 (expressions) emits and this generator does not yet. The channel is "
                         "not dropped and the graph is not partially emitted."));
    }
    return st;
}

Status emit_persist(const ScriptGraph& g) {
    return refuse_channels(g, "S5 (persist)", {{"attachments", g.attachments.size()}});
}

}  // namespace detail

namespace {

using detail::block;
using detail::hex_u64;
using detail::member_type;
using detail::signed_id;

// The `expression_<node>_<port>` accessors the module names but never defines, sorted. Each planner emits
// its own calls, so this is checked once over the finished text: a call nothing planned is refused here
// instead of reaching the compiler as C3861.
std::vector<std::string> undefined_accessors(std::string_view cpp) {
    constexpr std::string_view prefix = "expression_";
    constexpr std::string_view definition = "(EXECUTION_THREAD& t) {";
    constexpr std::string_view float_arg_definition = "(EXECUTION_THREAD& t, float a1) {";
    constexpr std::string_view qword_arg_definition = "(EXECUTION_THREAD& t, unsigned long long a1) {";
    const auto ident = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_'; };
    std::set<std::string_view> defined, named;
    for (std::size_t at = cpp.find(prefix); at != std::string_view::npos; at = cpp.find(prefix, at)) {
        std::size_t end = at + prefix.size();
        while (end < cpp.size() && ident(cpp[end])) ++end;
        if (at == 0 || !ident(cpp[at - 1])) {
            const std::string_view rest = cpp.substr(end);
            (rest.starts_with(definition) || rest.starts_with(float_arg_definition) || rest.starts_with(qword_arg_definition) ? defined : named).insert(cpp.substr(at, end - at));
        }
        at = end;
    }
    std::vector<std::string> out;
    for (const std::string_view name : named) {
        if (defined.count(name) == 0) out.emplace_back(name);
    }
    return out;
}

// The engine ABI, from the shipped Windows PDBs: EXECUTION_THREAD 32 members and EXECUTION_GRAPH 23,
// both with 0 disagreements across all 567, and EXECUTION_THREAD_DATA's prefix from 566 of 567 (its
// while counters, from offset 12, from 567 of 567). The `static_assert`s travel WITH the generated
// code so a layout drift breaks the emitted module's own compile rather than corrupting memory
// in-engine.
// EXECUTION_BINDINGS slots 31..42, typed from the shipped PDBs' EXTERNALFUNCTIONNODE and CUENODE members.
constexpr const char* kExternalBindings = R"(struct memslot_t { int a; int b; };
static_assert(sizeof(memslot_t) == 8, "the shipped PDB layout");
static void* ext_bindings[12];
static bool ext_exists(EXECUTION_THREAD* t, actor_var_t a, i64 target, i64 function) {
    return reinterpret_cast<bool (*)(EXECUTION_THREAD*, actor_var_t, i64, i64)>(ext_bindings[0])(t, a, target, function);
}
static i64 ext_genupdategroup(EXECUTION_THREAD* t, actor_var_t a, i64 target) {
    return reinterpret_cast<i64 (*)(EXECUTION_THREAD*, actor_var_t, i64)>(ext_bindings[1])(t, a, target);
}
static void ext_reserveslot(EXECUTION_THREAD* t, actor_var_t a, i64 target, i64 function, bool release, bool flag, memslot_t* s) {
    reinterpret_cast<void (*)(EXECUTION_THREAD*, actor_var_t, i64, i64, bool, bool, memslot_t*)>(ext_bindings[2])(t, a, target, function, release, flag, s);
}
static void ext_freeslot(EXECUTION_THREAD* t, actor_var_t a, i64 target, memslot_t s) {
    reinterpret_cast<void (*)(EXECUTION_THREAD*, actor_var_t, i64, memslot_t)>(ext_bindings[3])(t, a, target, s);
}
static void ext_getparam(EXECUTION_THREAD* t, actor_var_t a, i64 target, i64 name, memslot_t s, void* value) {
    reinterpret_cast<void (*)(EXECUTION_THREAD*, actor_var_t, i64, i64, memslot_t, void*)>(ext_bindings[4])(t, a, target, name, s, value);
}
static void ext_setparam(EXECUTION_THREAD* t, actor_var_t a, i64 target, i64 name, void* value, memslot_t s) {
    reinterpret_cast<void (*)(EXECUTION_THREAD*, actor_var_t, i64, i64, void*, memslot_t)>(ext_bindings[5])(t, a, target, name, value, s);
}
static void ext_call(EXECUTION_THREAD* t, actor_var_t a, i64 target, memslot_t s, i64 group, bool flag) {
    reinterpret_cast<void (*)(EXECUTION_THREAD*, actor_var_t, i64, memslot_t, i64, bool)>(ext_bindings[6])(t, a, target, s, group, flag);
}
static void ext_manualupdateupdategroup(EXECUTION_THREAD* t, actor_var_t a, i64 target, i64 group) {
    reinterpret_cast<void (*)(EXECUTION_THREAD*, actor_var_t, i64, i64)>(ext_bindings[7])(t, a, target, group);
}
static int ext_sentinelvalue(EXECUTION_THREAD* t, actor_var_t a, i64 target, memslot_t s) {
    return reinterpret_cast<int (*)(EXECUTION_THREAD*, actor_var_t, i64, memslot_t)>(ext_bindings[8])(t, a, target, s);
}
static bool ext_shouldownthread(EXECUTION_THREAD* t, actor_var_t a, i64 target) {
    return reinterpret_cast<bool (*)(EXECUTION_THREAD*, actor_var_t, i64)>(ext_bindings[9])(t, a, target);
}
static void ext_propagatecues(EXECUTION_THREAD* t, actor_var_t a, i64 target, memslot_t s) {
    reinterpret_cast<void (*)(EXECUTION_THREAD*, actor_var_t, i64, memslot_t)>(ext_bindings[11])(t, a, target, s);
}

)";

void emit_abi(std::ostream& o, const detail::FlowPlan& flow, u32 thread_data_len) {
    o << "struct EXECUTION_THREAD_DATA { void* userdata__; int refcount__;";
    for (u64 node : flow.join_nodes) o << " int " << detail::join_counter(node) << ";";
    for (u64 node : flow.while_nodes) o << " int " << detail::while_counter(node) << ";";
    for (u64 node : flow.forloop_nodes) o << " int " << detail::forloop_counter(node) << ";";
    for (u64 node : flow.repeat_nodes) o << " int " << detail::repeat_counter(node) << ";";
    if (flow.join_nodes.empty() && flow.while_nodes.empty() && flow.forloop_nodes.empty() && flow.repeat_nodes.empty()) o << " int pad__;";
    o << " };\n"
      << "static_assert(sizeof(EXECUTION_THREAD_DATA) == " << thread_data_len
      << ", \"counters from 12, rounded up to 8: 567 of 567 PDBs\");\n"
      << "struct EXECUTION_GRAPH;\n"
      << "struct EXECUTION_DATA;\n"
      << "struct EXECUTION_THREAD {\n"
      << "    EXECUTION_GRAPH* graph; EXECUTION_THREAD_DATA* data;\n"
      << "    i64 currentnode; i64 nodestate; i64 spawntime; i64 timelinestarttime;\n"
      << "    i64 starttime; i64 endtime; i64 overridetime; i64 spawnedthread;\n"
      << "    i64 sourceactor; i64 sourcecomponent; i64* timeline_result;\n"
      << "    int* timeline_sentinel; int* event_sentinel; int* function_complete_sentinel;\n"
      << "    int* function_semaphor_sentinel; int* while_sentinel; int* forloop_sentinel;\n"
      << "    int* repeat_sentinel; int* r15playcinobjective_sentinel;\n"
      << "    i64 iteratorcount; void* nodebuffer;\n"
      << "    i64 rootexternalfunctioncallmemslot; i64 externalfunctioncallmemslot;\n"
      << "    void* functioncalldata; i64 updategroup;\n"
      << "    bool manualupdate; bool fastforward; bool initializeinprogress; bool needsdelayinit;\n"
      << "    int threadindex;\n"
      << "};\n"
      << "static_assert(sizeof(EXECUTION_THREAD) == 224, \"measured on 567 of 567 PDBs\");\n"
      << "struct EXECUTION_GRAPH {\n"
      << "    const char* name; void* alloc; void* free_; void* context; u64 prefabid;\n"
      << "    void* lookup; void* lookupcontext; int seed; int nodesize; int maxinit; int maxupdate;\n"
      << "    i64 starttime; i64 deltatime; i64 gametime;\n"
      << "    bool aborting; bool loadedsave; bool shuttingdown; bool initstarted; int pad_;\n"
      << "    EXECUTION_DATA* data; EXECUTION_THREAD* threads; void* threaddata;\n"
      << "    void* debugctxt;\n"
      << "};\n"
      << "static_assert(sizeof(EXECUTION_GRAPH) == 136, \"measured on 567 of 567 PDBs\");\n"
      << "struct EXECUTION_BINDINGS { void* slot[60]; };\n"
      << "static_assert(sizeof(EXECUTION_BINDINGS) == 480, \"60 slots, measured\");\n"
      << "struct string_t { char data[64]; };\n"
      << "static_assert(sizeof(string_t) == 64, \"one size in all 567 shipped PDBs\");\n"
      // stock copies a text parameter up to its terminator (63 bytes at most) and zeroes the rest
      << "inline string_t text_param(const unsigned char* at) {\n"
      << "    string_t s{};\n"
      << "    for (int b = 0; b < 63 && at[b] != 0; ++b) s.data[b] = static_cast<char>(at[b]);\n"
      << "    return s;\n"
      << "}\n"
      << "struct actor_var_t { i64 gamespace; int idx; int genidx; i64 nodeid; };\n"
      << "static_assert(sizeof(actor_var_t) == 24, \"one size in all 567 shipped PDBs\");\n\n";
}

// ★ The ONE runtime function this tree has verified BIT-EXACT against the shipped body -- 199 bytes,
//   one length in all 567 modules, all three execution preconditions clear, 0 mismatches over 4,096
//   differential cases. Emitted from `src/scripting/runtime.cpp`, which is our own source.
void emit_free_thread(std::ostream& o) {
    o << "static void release_sentinel(int*& s) { if (s) { --*s; s = nullptr; } }\n"
      << "static void free_thread(EXECUTION_THREAD& t) {\n"
      << "    t.currentnode = -1;\n"
      << "    if (t.data) { --t.data->refcount__; t.data = nullptr; }\n"
      << "    release_sentinel(t.event_sentinel);\n"
      << "    release_sentinel(t.function_complete_sentinel);\n"
      << "    release_sentinel(t.function_semaphor_sentinel);\n"
      << "    release_sentinel(t.timeline_sentinel);\n"
      << "    release_sentinel(t.while_sentinel);\n"
      << "    release_sentinel(t.forloop_sentinel);\n"
      << "    release_sentinel(t.repeat_sentinel);\n"
      << "    release_sentinel(t.r15playcinobjective_sentinel);\n"
      << "    t.externalfunctioncallmemslot = -1;\n"
      << "    t.rootexternalfunctioncallmemslot = -1;\n"
      << "}\n\n";
}

const char* code_comment(int c) {
    switch (c) {
        case 0: return "int";
        case 1: return "float";
        case 2: return "CSymbol64";
        case 3: return "CSoundSymbol";
        case 4: return "bool";
        case 5: return "char const*";
        case 6: return "CFixedStringT<64>";
        case 7: return "SScriptActorData";
        default: return "?";
    }
}

struct FromGroup {
    NodeId                                  from;
    std::vector<std::pair<u64, NodeId>>     pins;
};

// The comparison tree stage 2 reads back. Two shape rules, both load-bearing:
//   * the node half pivots with a SIGNED `>` so the compiler emits the `jg` chain the lifter
//     measured on all 567 shipped scripts;
//   * the pin half is EQUALITY ONLY. An ordered compare on an unsigned pin lowers to `ja`, which is
//     outside the lifter's whitelist -- and the engine does not order pins either.
void emit_level(std::ostream& o, const std::vector<FromGroup>& g, std::size_t lo, std::size_t hi,
                int depth) {
    const std::string ind(static_cast<std::size_t>(depth) * 4 + 4, ' ');
    if (lo >= hi) {
        o << ind << "return -1;\n";
        return;
    }
    const std::size_t mid = lo + (hi - lo) / 2;
    const std::string pivot = signed_id(g[mid].from);
    o << ind << "if (from > " << pivot << ") {\n";
    emit_level(o, g, mid + 1, hi, depth + 1);
    o << ind << "} else if (from == " << pivot << ") {\n";
    for (const auto& p : g[mid].pins) {
        o << ind << "    if (pin == " << hex_u64(p.first) << ") return " << signed_id(p.second)
          << ";\n";
    }
    o << ind << "    return -1;\n";
    o << ind << "} else {\n";
    emit_level(o, g, lo, mid, depth + 1);
    o << ind << "}\n";
}

}  // namespace

std::string port_member(std::string_view wire) {
    std::string s(wire);
    for (char& c : s) {
        if (c == '.') c = '_';
    }
    return s;
}

// A node with no Bind schema that no flow reaches and nothing reads: an operand MSVC inlined into
// some accessor body (INTEQUAL, STRINGCONST, STRINGOUTPUT, ...). No thread can step to it, so it gets
// no execute_node; whichever accessor computes through it is a lifted operator DAG, or is refused
// under its own code.
namespace detail {
std::set<u64> inlined_operands(const ScriptGraph& g, const SchemaTable& schema) {
    std::set<u64> used;
    for (const ExecutionEdge& e : g.execution_edges) used.insert({e.from.raw, e.to.raw});
    for (const DataEdge& e : g.data_edges) used.insert({e.src.node.raw, e.dst.node.raw});
    // A variable read into a node with no schema is never emitted (S2 plans reads into schema'd nodes only), so
    // an operator stock inlined into its consumers keeps its graph-side input read and nothing else.
    const bool var_fed_inlined = !lift_kind_off("codegen_var_fed_operand_inlined");
    for (const VariablePortEdge& e : g.variable_port_edges) {
        if (!var_fed_inlined) used.insert(e.dst.node.raw);
    }
    for (const ExpressionRoot& r : g.expression_roots) used.insert(r.dst.node.raw);
    for (const FunctionDefinition& f : g.functions) used.insert({f.start_node.raw, f.full_start.raw});
    std::set<u64> out;
    for (const NodeInstance& n : g.nodes) {
        if (n.type_class.empty() || schema.count(n.type_class) != 0 || detail::is_flow_intrinsic(n.type_class)) continue;
        if (!n.port_values.empty() || used.count(n.id.raw) != 0) continue;
        out.insert(n.id.raw);
    }
    return out;
}
}  // namespace detail

namespace {

// The engine never runs a bodiless node, so stock compiles nothing for the values wired into one; the graph keeps
// them (import holds them on its Pass Through) and codegen leaves them out. nullopt: nothing to leave out.
std::optional<ScriptGraph> without_unevaluated_inputs(const ScriptGraph& g) {
    std::set<u64> bodiless;
    for (const NodeInstance& n : g.nodes) {
        if (n.type_class == "FLOW_NOBODY") bodiless.insert(n.id.raw);
    }
    // its listener does run, and reads the listen.* ports
    const bool keep_listener = !lift_kind_off("codegen_nobody_listener");
    const auto into_bodiless = [&](const auto& row) {
        return bodiless.contains(row.dst.node.raw) && !(keep_listener && row.dst.port.starts_with("listen."));
    };
    const auto any_into = [&](const auto& rows) { return std::any_of(rows.begin(), rows.end(), into_bodiless); };
    // The trace an input's accessor opens with goes with that accessor. Where stock still runs it (another
    // accessor tail-jumps into it), the lift gave the trace to that accessor's own input as well.
    const bool drop_head_traces = !lift_kind_off("codegen_nobody_head_trace");
    const auto bodiless_head_trace = [&](const TraceCall& c) {
        return drop_head_traces && !c.accessor.empty() && bodiless.contains(c.node) && !(keep_listener && c.accessor.starts_with("listen."));
    };
    if (bodiless.empty() || (!any_into(g.data_edges) && !any_into(g.variable_port_edges) && !any_into(g.expression_roots) &&
                             !any_into(g.literal_bindings) && !any_into(g.derived_bindings) &&
                             std::none_of(g.node_traces.begin(), g.node_traces.end(), bodiless_head_trace))) {
        return std::nullopt;
    }
    ScriptGraph out = g;
    std::erase_if(out.data_edges, into_bodiless);
    std::erase_if(out.variable_port_edges, into_bodiless);
    std::erase_if(out.expression_roots, into_bodiless);
    std::erase_if(out.literal_bindings, into_bodiless);
    std::erase_if(out.derived_bindings, into_bodiless);
    std::erase_if(out.node_traces, bodiless_head_trace);
    return out;
}

// A graph's shown name as codegen holds it: the subject of a refusal and nothing else. It neither streams nor
// converts to text, so it cannot reach the generated source or the recompile key hashed from it (FWR-172).
class RefusalSubject {
public:
    explicit RefusalSubject(const std::string& name) : name_(name) {}
    friend Diagnostic block(std::string code, const RefusalSubject& subject, std::string message) {
        return detail::block(std::move(code), subject.name_, std::move(message));
    }

private:
    const std::string& name_;
};

// The graph as the emitter reads it: every member the source is written from, and no shown name. A stage that
// takes the whole graph gets it by conversion; those stages cite the name only as a refusal subject.
class NamelessGraph {
public:
    explicit NamelessGraph(const ScriptGraph& g)
        : nodes(g.nodes), execution_edges(g.execution_edges), expression_roots(g.expression_roots), node_traces(g.node_traces),
          thread_sizing(g.thread_sizing), shipped_empty(g.shipped_empty), whole_(g) {}
    operator const ScriptGraph&() const { return whole_; }

    const std::vector<NodeInstance>&   nodes;
    const std::vector<ExecutionEdge>&  execution_edges;
    const std::vector<ExpressionRoot>& expression_roots;
    const std::vector<TraceCall>&      node_traces;
    const ThreadSizing&                thread_sizing;
    const bool&                        shipped_empty;

private:
    const ScriptGraph& whole_;
};

}  // namespace

// With `unreached` (the census) a stage runs on past another stage's refusal where its inputs allow, and each
// stage that could not run is named there. Without it the first refusing stage ends the generation.
// A graph may come from somebody else's project, and its names are written into the source as code. The first one that
// could be more than a name; the literal texts are escaped where they are written.
static std::optional<std::string> text_that_is_code(const ScriptGraph& g) {
    std::optional<std::string> bad;
    const auto only = [&](const std::string& text, std::string_view extra) {
        const auto fits = [&](char c) {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || extra.find(c) != std::string_view::npos;
        };
        if (!bad && !std::ranges::all_of(text, fits)) bad = text;
    };
    const auto name = [&](const std::string& text) {
        only(text, "");
        if (!bad && !text.empty() && text[0] >= '0' && text[0] <= '9') bad = text;
    };
    const auto port = [&](const std::string& text) { only(text, "."); };
    const auto body = [&](const std::string& text) { only(text, " .,:;#?@$-"); };
    const auto place = [&](const auto& self, const Place& p) -> void {
        name(p.referent.name);
        body(p.name);
        port(p.port.port);
        for (const Place& c : p.contributors) self(self, c);
    };
    for (const NodeInstance& n : g.nodes) {
        body(n.type_class);
        for (const auto& [key, value] : n.port_values) port(key);
    }
    for (const DataEdge& e : g.data_edges) port(e.src.port), port(e.dst.port);
    for (const VariablePortEdge& e : g.variable_port_edges) name(e.referent.name), port(e.dst.port);
    for (const VariableWriteEdge& w : g.variable_writes) body(w.body), place(place, w.source), name(w.referent.name);
    for (const LiteralBinding& l : g.literal_bindings) port(l.dst.port);
    for (const DerivedBinding& d : g.derived_bindings) {
        port(d.dst.port);
        for (const Place& c : d.contributors) place(place, c);
    }
    for (const ExpressionRoot& r : g.expression_roots) port(r.dst.port), body(r.body);
    for (const AccessorOrder& a : g.accessor_orders) std::ranges::for_each(a.ports, port);
    for (const ScriptVariable& v : g.variables) name(v.ref.name);
    for (const TraceCall& t : g.node_traces) {
        port(t.accessor);
        for (const TraceArg& a : t.args)
            if (a.kind == TraceArg::Kind::Computed) body(a.text);
            else if (a.kind == TraceArg::Kind::Member || a.kind == TraceArg::Kind::Data) port(a.text);
    }
    return bad;
}

static Result<GeneratedModule> generate_module(const ScriptGraph& wired, const SchemaTable& schema,
                                               std::span<const std::string> expression_types,
                                               std::vector<std::string>* unreached) {
    const bool census = unreached != nullptr;
    const std::optional<ScriptGraph> evaluated = without_unevaluated_inputs(wired);
    const NamelessGraph graph(evaluated ? *evaluated : wired);
    const RefusalSubject asset(wired.asset);
    Result<GeneratedModule> out;

    if (const std::optional<std::string> bad = text_that_is_code(wired)) {
        out.add(block("SCR.CODEGEN.UNSAFE_NAME", asset,
                      "the script holds a name no script may have (" + bad->substr(0, 80) + "), so nothing of it was built. The editor never writes "
                      "such a name: the script was changed outside it. Do not trust this map unless you know who made it."));
        return out;
    }

    if (graph.nodes.empty() && !graph.shipped_empty) {
        out.add(block("SCR.CODEGEN.NO_NODES", asset,
                      "the graph has no nodes, so there is nothing to emit. An empty module that "
                      "loaded and did nothing is the stub DELAY DLL this backend exists to stop."));
        return out;
    }

    // Channels later packets emit are refused by name and count, never dropped (06 s8).
    const Status valid = validate(graph, schema);
    for (const Status& st : {detail::emit_expressions(graph), detail::emit_persist(graph), valid}) {
        for (const Diagnostic& d : st.diagnostics()) out.add(d);
    }
    if (!out.diagnostics().empty() && (!census || !valid.ok())) {
        if (census) unreached->push_back("every planner (the graph does not validate, and the planners assume it does)");
        return out;
    }

    const auto exprs = detail::plan_expressions(graph, schema);
    // The expression planner reads neither of the other two plans, so the census still asks it when one is refused.
    const auto stop_after_expressions = [&](const char* named) {
        for (const Diagnostic& d : exprs.diagnostics()) out.add(d);
        unreached->push_back(named);
    };

    const auto flow_result = detail::plan_flow(graph);
    if (!flow_result.ok()) {
        for (const Diagnostic& d : flow_result.diagnostics()) out.add(d);
        if (census) stop_after_expressions("variables and writes, node types, emission (they read the flow plan, which was refused)");
        return out;
    }
    const detail::FlowPlan& flow = flow_result.value();

    static const std::unordered_map<std::string, std::string> kNoCallArgs;
    auto vars = detail::plan_variables(graph, schema, flow, exprs.ok() ? exprs.value().accessor_call_args : kNoCallArgs);
    if (!vars.ok()) {
        for (const Diagnostic& d : vars.diagnostics()) out.add(d);
        if (census) stop_after_expressions("node types, emission (they read the variable plan, which was refused)");
        return out;
    }
    const detail::VariablePlan& plan = vars.value();

    if (!exprs.ok()) {
        for (const Diagnostic& d : exprs.diagnostics()) out.add(d);
        if (!census) return out;
    }

    const std::set<u64> operands = detail::inlined_operands(graph, schema);

    // Distinct types, in first-use order so the output is stable and diffable.
    std::vector<std::string> types;
    std::set<std::string> seen;
    for (const NodeInstance& n : graph.nodes) {
        // A set-variable node has no Bind class; its body is the writes S2 emits.
        if (detail::is_set_variable(n) && plan.writes.count(n.id.raw) != 0) continue;
        if (detail::is_flow_intrinsic(n.type_class)) continue;
        if (detail::is_expression_node(n, schema) || detail::is_variable_reference(n, schema)) continue;
        if (operands.count(n.id.raw) != 0) continue;
        if (seen.insert(n.type_class).second) types.push_back(n.type_class);
    }
    // Expression declarations follow the node types, and the boundary between them is what says
    // which side of the node/expression check each name is held to. A name in both lists stays a
    // node here and is refused below as a node that is not one -- which is the truthful answer.
    const std::size_t node_type_count = types.size();
    for (const std::string& t : expression_types) {
        if (seen.insert(t).second) types.push_back(t);
    }
    for (const NodeInstance& n : graph.nodes) {
        if (detail::is_expression_node(n, schema) && seen.insert(n.type_class).second) {
            types.push_back(n.type_class);
        }
    }

    for (std::size_t type_index = 0; type_index < types.size(); ++type_index) {
        const std::string& t = types[type_index];
        const bool want_expression = type_index >= node_type_count;
        // The flow lift names a body it classified but could not read whole UNEMITTED_<kind>. Stock compiled
        // that node inline with no engine class, so no port schema exists to recover: the gap is the decoder.
        const auto of_type = [&](const NodeInstance& n) { return n.type_class == t; };
        const bool unemitted = t.starts_with("UNEMITTED_") && !lift_kind_off("codegen_unemitted_kind");
        if (const auto first = unemitted ? std::find_if(graph.nodes.begin(), graph.nodes.end(), of_type) : graph.nodes.end(); first != graph.nodes.end()) {
            const auto count = std::count_if(graph.nodes.begin(), graph.nodes.end(), of_type);
            out.add(block("SCR.CODEGEN.UNEMITTED_KIND", asset,
                          "the flow lift classified " + std::to_string(count) + " body/bodies (first " + node_name(first->id) +
                              ") as `" + t.substr(10) + "`, and no decoder of that kind read their shape, so no flow "
                              "intrinsic stands for them. Stock compiled these nodes inline with no engine class, so "
                              "there is no port schema to recover (mod_load --lift-blockers prints each body's *_why)."));
            continue;
        }
        const auto it = schema.find(t);
        if (it == schema.end()) {
            out.add(block("SCR.CODEGEN.NO_SCHEMA", asset,
                          "type `" + t +
                              "` has no recovered port schema, so its `Bind` cannot be emitted "
                              "without inventing port names. No shipped script uses this type, so "
                              "the DLL-side schema route never saw it."));
            continue;
        }
        // ★ A typehash of 0 is not a type. Fixing the bounds reader made two more `Bind` bodies
        //   readable -- CUENODE and EXTERNALFUNCTIONNODE -- and both take a DIFFERENT `Bind`
        //   signature with no typehash immediate at all, so they arrive with hash 0 and no ports.
        //   Emitting one would call `lookup(0)`, which is the engine resolving a type that does not
        //   exist. A newly-readable body is new INPUT, and new input needs its own guard.
        if (it->second.typehash == 0 && !it->second.unbound) {
            out.add(block("SCR.CODEGEN.NO_TYPEHASH", asset,
                          "type `" + t +
                              "` carries no typehash: its `Bind` takes a different signature (the "
                              "cue and external-function nodes are bound through dedicated slots, "
                              "not through the type resolver). `lookup(0)` is not a question the "
                              "engine can answer."));
            continue;
        }

        // ★ An EXPRESSION is not an execution node. It has no `Execute` body, the thread never steps
        //   to it, and it is reached from a node's PORT through a different looked-up signature.
        //   Emitting one as a node produced 102 compile errors before this refusal existed.
        if (it->second.is_expression && !want_expression) {
            out.add(block("SCR.CODEGEN.EXPRESSION_AS_NODE", asset,
                          "type `" + t +
                              "` is an EXPRESSION, and an expression is not an execution node: it "
                              "has no `Execute` body and cannot be a node the thread steps to. It "
                              "is evaluated FROM a node's port, through the expression registry and "
                              "a different looked-up function signature."));
            continue;
        }
        if (!it->second.is_expression && want_expression) {
            out.add(block("SCR.CODEGEN.NODE_AS_EXPRESSION", asset,
                          "type `" + t +
                              "` was asked for as an expression declaration, but the registrar "
                              "records it as an execution node. Emitting it as an expression would "
                              "resolve it through the expression registry, which does not hold it, "
                              "and would give it a `Get` the engine never calls."));
            continue;
        }
        if (want_expression) {
            // ★ THE REFUSAL THAT KEEPS 77 CLASSES OUT. An expression's `Get` is the whole INPUT
            //   half of its contract: the engine asks by name hash and takes what it is handed. If
            //   the shipped dispatch could not be read, the key set is unknown -- and an emitted
            //   `Get` with an empty or short key list does not fail, it answers NOTHING and the
            //   expression evaluates over zeros. That is exactly the silent degradation this tree
            //   may not do, so an unread dispatch is a refusal, not a partial emission.
            if (!it->second.get_inputs.has_value()) {
                out.add(block("SCR.CODEGEN.GET_KEYS_UNREAD", asset,
                              "expression type `" + t +
                                  "` carries no readable `Get` dispatch, so the set of input name "
                                  "hashes the engine will ask it for is unknown. An emitted `Get` "
                                  "would silently answer for none of them and the expression would "
                                  "evaluate over zeros -- indistinguishable, in-engine, from a "
                                  "type that correctly takes none."));
                continue;
            }
            std::set<u64> keys;
            for (const u64 k : *it->second.get_inputs) {
                if (!keys.insert(k).second) {
                    out.add(block("SCR.CODEGEN.GET_KEY_COLLISION", asset,
                                  "expression type `" + t + "` lists input " + foundation::id_name(k, foundation::IdKind::Pin) +
                                      " twice. The dispatch is a first-match chain, so the second "
                                      "slot would be unreachable and would read as zero."));
                }
            }
        }
        std::set<std::string> members;
        for (const PortSpec& p : it->second.ports) {
            if (p.type_code < kMinTypeCode || p.type_code > kMaxTypeCode) {
                out.add(block("SCR.CODEGEN.BAD_TYPE_CODE", asset,
                              "type `" + t + "` port `" + p.name + "` carries type code " +
                                  std::to_string(p.type_code) +
                                  ", which is outside the engine's LookupDataBinding switch (0-7). "
                                  "The engine's `default` case returns without binding, so such a "
                                  "port would fail SILENTLY in-engine."));
            }
            if (member_type(p.type_code) == nullptr && p.type_code >= kMinTypeCode &&
                p.type_code <= kMaxTypeCode) {
                out.add(block("SCR.CODEGEN.MEMBER_SIZE_UNMEASURED", asset,
                              "type `" + t + "` port `" + p.name + "` has type code " +
                                  std::to_string(p.type_code) +
                                  " (" + code_comment(p.type_code) +
                                  "), whose engine-side SIZE this tree has not measured. The engine "
                                  "writes that port through a setter into our member; a member "
                                  "smaller than what it writes is an overrun in the engine's own "
                                  "process, so the type is refused rather than emitted with a "
                                  "guessed size. 249 of 823 recovered classes carry such a port."));
            }
            // The corpus's 3,961 port names are all clean, but the generator must not DEPEND on
            // that: a name with a space or a leading digit would compile into something else or
            // not at all, and the schema is an input, not a constant.
            const std::string m = port_member(p.name);
            const bool ident = !m.empty() && !std::isdigit(static_cast<unsigned char>(m[0])) &&
                               std::all_of(m.begin(), m.end(), [](unsigned char ch) {
                                   return std::isalnum(ch) || ch == '_';
                               });
            if (!ident) {
                out.add(block("SCR.CODEGEN.PORT_NAME_NOT_IDENTIFIER", asset,
                              "type `" + t + "` port `" + p.name +
                                  "` does not spell a C++ identifier, so the statics carrying its "
                                  "offset and setter cannot be named after it."));
            }
            if (!members.insert(port_member(p.name)).second) {
                out.add(block("SCR.CODEGEN.PORT_NAME_COLLISION", asset,
                              "type `" + t + "` has two ports whose wire names both spell the C++ "
                              "member `" + port_member(p.name) + "` (one of them is `" + p.name +
                                  "`). The generated statics would collide."));
            }
        }
    }
    if (!out.diagnostics().empty()) {
        if (census) unreached->push_back("emission (exit table, timeline clips, accessor completeness: it needs every plan)");
        return out;
    }
    const detail::ExpressionPlan& expr_plan = exprs.value();

    const Result<std::vector<ExitTableEntry>> table = emit_exit_table(graph);
    if (!table.ok()) {
        for (const Diagnostic& d : table.diagnostics()) out.add(d);
        return out;
    }

    std::vector<FromGroup> groups;
    for (const ExitTableEntry& e : table.value()) {
        if (groups.empty() || groups.back().from.raw != e.from.raw) groups.push_back({e.from, {}});
        groups.back().pins.emplace_back(e.pin_key, e.to);
    }

    std::ostringstream o;
    o << "// GENERATED by echo::script::generate_cpp from a script graph.\n"
      << "// Do not edit: the graph is the source. " << graph.nodes.size() << " nodes, "
      << graph.execution_edges.size() << " execution edges, " << table.value().size()
      << " exit rows over " << groups.size() << " source nodes.\n"
      << "//\n"
      << "// EVERY <port>_offset below is an EMPTY SLOT. The engine writes it at load from its own\n"
      << "// S<Type>NodeData layout and we are told the value; a baked constant here would be a\n"
      << "// number that is handed over fresh every run.\n\n"
      << "using i64 = long long;\n"
      << "using u64 = unsigned long long;\n\n"
      << "struct EXECUTION_THREAD;\n"
      << "using NodeFn   = i64 (*)(EXECUTION_THREAD&, void*);\n"
      << "using ExprFn   = void (*)(EXECUTION_THREAD&, void*, void*, void (*)(void*, i64, int, void*));\n"
      << "using SetFn    = void (*)(void*, int, void*);\n"
      << "using LookupN  = NodeFn (*)(i64);\n"
      << "using LookupE  = ExprFn (*)(i64);\n"
      << "using BindFn   = void (*)(i64, const char*, int, int*, SetFn*);\n\n"
      << "// ONE EXPRESSION INPUT, our side. The engine never sees this layout: it asks `Get` for a\n"
      << "// name hash and a value type and takes back bytes, so where we keep them is ours to pick.\n"
      << "// The width is the largest engine-side value measured (CFixedStringT<64> = 64 B), and the\n"
      << "// slot carries the type it was filled with so a mismatched ask can be refused rather than\n"
      << "// reinterpreted -- which is what the shipped dispatch does by falling out of its arm.\n"
      << "struct ExprInput { int valtype{-1}; unsigned char bytes[64]{}; };\n\n"
      << "// The engine TELLS the callee the value type, so the copy width is never guessed at.\n"
      << "static int expr_value_size(int valtype) {\n"
      << "    switch (valtype) {\n"
      << "    case 0: case 1: return 4;    // int, float\n"
      << "    case 2: case 3: return 8;    // CSymbol64, CSoundSymbol\n"
      << "    case 4: return 1;            // bool\n"
      << "    case 5: return 8;            // char const*\n"
      << "    case 6: return 64;           // CFixedStringT<64>\n"
      << "    case 7: return 24;           // SScriptActorData\n"
      << "    default: return 0;           // outside the engine's own switch: bind nothing\n"
      << "    }\n"
      << "}\n\n";
    emit_abi(o, flow, thread_data_len(graph.thread_sizing, flow.join_nodes.size() + flow.repeat_nodes.size()));
    emit_free_thread(o);
    o << plan.globals;
    o << "static i64 execute_thread(EXECUTION_THREAD& t);\n"
      << "extern \"C\" i64 next_node(i64 from, u64 pin);\n"
      << "static __declspec(noinline) void event_handler(EXECUTION_GRAPH* g, void* raw);\n"
      << "static void* write_log; static void* node_executed; static void* thread_finished;\n\n";

    for (const std::string& t : types) {
        const TypeSchema& s = schema.at(t);
        const char* fn_ty = s.is_expression ? "ExprFn" : "NodeFn";
        const char* fn_nm = s.is_expression ? "function__" : "nodefunction";
        const char* lk_ty = s.is_expression ? "LookupE" : "LookupN";

        o << "struct " << t << " {\n"
          << "    static " << fn_ty << " " << fn_nm << ";\n";
        for (const PortSpec& p : s.ports) {
            const std::string m = port_member(p.name);
            o << "    static int " << m << "_offset;   static SetFn " << m << "_func;   // "
              << code_comment(p.type_code) << "\n";
        }
        // Our side of each port. The engine never sees this layout -- it hands back an offset into
        // ITS buffer and a setter, and the setter copies between the two.
        for (const PortSpec& p : s.ports) {
            // An actor port starts as "no actor", the pattern every shipped body stores before its
            // literal or variable (e.g. execute_node_333e361e in script 037a773d9ce35387).
            o << "    " << member_type(p.type_code) << " m_" << port_member(p.name)
              << (p.type_code == 7 ? "{-1, -1, 0xFFFF, -1};\n" : "{};\n");
        }
        const bool binds = !s.unbound || detail::g_mutant_bind_unbound;
        if (binds) o << "    static void Bind(" << lk_ty << " lookup, BindFn callback);\n";
        if (s.is_expression) {
            o << "    static void Get(void* inputs, i64 name, int valtype, void* dest);\n"
              << "    static const int input_count = " << s.get_inputs->size() << ";\n"
              << "    void Evaluate(EXECUTION_THREAD& context, void* outbuf, ExprInput* inputs);\n";
        }
        if (!s.is_expression) o << "    i64 Execute(EXECUTION_THREAD& thread);\n";
        o << "};\n" << fn_ty << " " << t << "::" << fn_nm << ";\n";
        for (const PortSpec& p : s.ports) {
            const std::string m = port_member(p.name);
            o << "int " << t << "::" << m << "_offset;   SetFn " << t << "::" << m << "_func;\n";
        }
        if (binds) {
            o << "\nvoid " << t << "::Bind(" << lk_ty << " lookup, BindFn callback) {\n"
              << "    " << fn_nm << " = lookup(" << hex_u64(s.typehash) << ");\n";
            for (const PortSpec& p : s.ports) {
                const std::string m = port_member(p.name);
                o << "    callback(" << hex_u64(s.typehash) << ", \"" << p.name << "\", "
                  << p.type_code << ", &" << m << "_offset, &" << m << "_func);\n";
            }
            o << "}\n\n";
        } else {
            o << "\n";
        }

        // ★ THE INPUT SIDE OF AN EXPRESSION, AND IT RUNS THE OTHER WAY. A node PUSHES each port
        //   into the engine's buffer and calls its node function. An expression is handed to the
        //   engine as a CALLBACK the engine pulls from, one input at a time, by 64-bit name hash
        //   and value type -- and the results come back OUT of the engine's buffer through the same
        //   offset/setter pair the node side pushes through.
        //
        //   ★ NOT ONE STRING APPEARS HERE, and that is measured, not stylistic: 0 of 2,448 shipped
        //     `Get` bodies reference any printable string, and across all 329 readable classes not
        //     one of their 1,045 input hashes is the hash of a port that class's own `Bind` names.
        //     The input vocabulary is a separate, numeric namespace. A `Get` that matched on
        //     spelling would be answering a question the engine does not ask.
        if (s.is_expression && s.get_inputs->empty()) {
            // ★ 74 of the 403 shipped expression classes have exactly this body: a bare return.
            //   They answer for no name at all. The parameters are left unnamed so the emitted
            //   module still compiles clean at /W4 /WX.
            o << "void " << t << "::Get(void*, i64, int, void*) {\n"
              << "    // this expression takes no inputs; the shipped `Get` is a bare `ret` too\n"
              << "}\n\n";
        } else if (s.is_expression) {
            // a member narrower or wider than its value type (a real2/3/4 under the float type, a
            // 4-byte rtpc id under the sound type) is answered with the member's own width
            std::string width_slots;
            for (std::size_t i = 0; i < s.get_inputs->size(); ++i) {
                for (const TypeSchema::Input& m : s.input_members) {
                    const u32 natural = m.valtype <= 1 ? 4 : 8;
                    if (m.hash == (*s.get_inputs)[i] && m.size != natural &&
                        (m.valtype == 1 || (m.valtype >= 0 && m.valtype <= 3 && !lift_kind_off("codegen_expr_member_width")))) {
                        width_slots += "    if (slot == " + std::to_string(i) + " && valtype == " + std::to_string(m.valtype) +
                                       ") n = " + std::to_string(m.size) + ";\n";
                    }
                }
            }
            o << "void " << t << "::Get(void* inputs, i64 name, int valtype, void* dest) {\n"
              << "    const ExprInput* in = static_cast<const ExprInput*>(inputs);\n"
              << "    int slot = -1;\n";
            for (std::size_t i = 0; i < s.get_inputs->size(); ++i) {
                o << (i == 0 ? "    if (" : "    else if (")
                  << "static_cast<u64>(name) == " << hex_u64((*s.get_inputs)[i]) << ") slot = " << i
                  << ";\n";
            }
            o << "    else return;   // a name this type does not answer for: write nothing\n"
              << "    if (in[slot].valtype != valtype) return;   // asked for a type this input "
                 "does not hold\n"
              << "    if (valtype == 6) {   // a CFixedStringT<64> assigns its text and terminator, no more\n"
              << "        int b = 0;\n"
              << "        for (; b < 63 && in[slot].bytes[b] != 0; ++b) static_cast<unsigned char*>(dest)[b] = in[slot].bytes[b];\n"
              << "        static_cast<unsigned char*>(dest)[b] = 0;\n"
              << "        return;\n"
              << "    }\n"
              // every shipped Get answers a flag as `in != 0`, whatever byte it holds
              << "    if (valtype == 4) {\n"
              << "        *static_cast<unsigned char*>(dest) = in[slot].bytes[0] != 0;\n"
              << "        return;\n"
              << "    }\n"
              << "    " << (width_slots.empty() ? "const " : "") << "int n = expr_value_size(valtype);\n"
              << width_slots
              << "    for (int b = 0; b < n; ++b)\n"
              << "        static_cast<unsigned char*>(dest)[b] = in[slot].bytes[b];\n"
              << "}\n\n";
        }
        if (s.is_expression) {
            o << "void " << t
              << "::Evaluate(EXECUTION_THREAD& context, void* outbuf, ExprInput* inputs) {\n"
              << "    function__(context, outbuf, inputs, &" << t << "::Get);\n";
            for (const PortSpec& p : s.ports) {
                const std::string m = port_member(p.name);
                o << "    " << m << "_func(outbuf, " << m << "_offset, &m_" << m << ");\n";
            }
            o << "}\n\n";
        }

        // ★ THE PORT PUSH GOES THROUGH THE ENGINE'S OFFSET AND THE ENGINE'S SETTER, never a baked
        //   constant -- the shape read out of every shipped Execute body.
        if (!s.is_expression) {
            o << "i64 " << t << "::Execute(EXECUTION_THREAD& thread) {\n"
              << "    if (thread.nodestate <= 0 && nodefunction(thread, nullptr) >= 0) return 0;\n";
            for (const PortSpec& p : s.ports) {
                const std::string m = port_member(p.name);
                o << "    " << m << "_func(thread.nodebuffer, " << m << "_offset, &m_" << m << ");\n";
            }
            o << "    return nodefunction(thread, nullptr);\n}\n\n";
        }
    }

    o << expr_plan.functions;

    o << "// The execution edge list, as the comparison tree stage 2 lifts back. The node half\n"
      << "// pivots SIGNED; the pin half dispatches by EQUALITY only, which is what the engine does\n"
      << "// and the only form the lifter's whitelist accepts.\n"
      << "extern \"C\" i64 next_node(i64 from, u64 pin) {\n";
    emit_level(o, groups, 0, groups.size(), 0);
    o << "}\n\n";

    o << flow.prelude;
    if (flow.calls_external) o << kExternalBindings;
    std::map<u64, std::vector<const ExpressionRoot*>> curves;
    for (const ExpressionRoot& r : graph.expression_roots) {
        if (parse_curve_body(r.body)) curves[r.dst.node.raw].push_back(&r);
    }
    std::map<u64, detail::ClipWindow> clips;
    {
        Status st;
        for (const NodeInstance& n : graph.nodes) {
            Result<std::optional<detail::ClipWindow>> w = detail::clip_window(n);
            if (!w.has_value()) {
                for (const Diagnostic& d : w.diagnostics()) st.add(d);
            } else if (w.value()) {
                clips.emplace(n.id.raw, *w.value());
            } else if (curves.count(n.id.raw) != 0) {
                st.add(block("SCR.CODEGEN.TIMELINE", node_name(n.id), node_name(n.id) + " samples a curve but is not a timeline clip."));
            }
        }
        if (!st.ok()) return std::vector<Diagnostic>(st.diagnostics().begin(), st.diagnostics().end());
    }
    if (!curves.empty()) detail::emit_curve_sampler(o);
    if (plan.writes_start_threads) o << "static EXECUTION_THREAD* start_thread(EXECUTION_GRAPH* g, i64 node);\n\n";
    // One entry point per node, under the shipped spelling. The node is a local, as in the shipped
    // bodies, filled from its literals and variables before Execute pushes its ports.
    std::map<u64, std::vector<const TraceCall*>> traces;
    for (const TraceCall& c : graph.node_traces) {
        if (c.accessor.empty()) traces[c.node].push_back(&c);   // an accessor's opening trace is written in the accessor
    }
    const std::map<std::string, std::string> trace_variable_members = detail::stock_variable_members(graph);
    for (const NodeInstance& n : graph.nodes) {
        if (detail::is_expression_node(n, schema) || detail::is_variable_reference(n, schema)) continue;   // evaluated from a port, never stepped to
        if (operands.count(n.id.raw) != 0) continue;
        const auto inputs = plan.node_inputs.find(n.id.raw);
        const auto writes = plan.writes.find(n.id.raw);
        const bool is_write_node = writes != plan.writes.end();
        const auto intrinsic = flow.bodies.find(n.id.raw);
        std::vector<const TraceCall*> pre_trace, post_trace;
        if (const auto tr = traces.find(n.id.raw); tr != traces.end()) {
            const bool after_inputs = std::any_of(tr->second.begin(), tr->second.end(), [](const TraceCall* c) { return c->after_inputs; });
            if ((intrinsic != flow.bodies.end() && after_inputs) || is_write_node || clips.count(n.id.raw) != 0) {
                return std::vector{block("SCR.CODEGEN.TRACE", node_name(n.id),
                                         node_name(n.id) + " writes a per-node trace from a body kind codegen emits without one.")};
            }
            for (const TraceCall* c : tr->second) {
                for (const TraceArg& a : c->args) {
                    if (a.kind == TraceArg::Kind::Computed) {
                        return std::vector{block("SCR.CODEGEN.TRACE", node_name(n.id),
                                                 node_name(n.id) + " writes a log line with a computed value, which only an engine expression can.")};
                    }
                    if (a.kind == TraceArg::Kind::Data && a.text.starts_with("variable_") && !trace_variable_members.contains(a.text)) {
                        return std::vector{block("SCR.CODEGEN.TRACE", node_name(n.id),
                                                 node_name(n.id) + " traces `" + a.text + "`, which names no variable of the graph.")};
                    }
                }
                (c->after_inputs ? post_trace : pre_trace).push_back(c);
            }
            if (lift_kind_off("node_trace_emitted")) (post_trace.empty() ? pre_trace : post_trace).pop_back();
        }
        if (intrinsic != flow.bodies.end() && !is_write_node) {
            o << "extern \"C\" i64 " << detail::execute_symbol(n.id) << "(EXECUTION_THREAD& t) {\n";
            detail::emit_trace(o, pre_trace, trace_variable_members);
            // an intrinsic whose input step does the work (FLOW_SETPARAM) runs it first
            if (const auto x = expr_plan.node_inputs.find(n.id.raw); x != expr_plan.node_inputs.end()) {
                for (const std::string& l : x->second) o << "    " << l << "\n";
            }
            for (const std::string& l : intrinsic->second) o << "    " << l << "\n";
            o << "}\n";
            continue;
        }
        const std::vector<std::string>* lines = is_write_node ? &writes->second
                                                : inputs != plan.node_inputs.end() ? &inputs->second
                                                                                   : nullptr;
        bool reads_data = false;
        if (lines != nullptr) {
            for (const std::string& l : *lines) reads_data |= l.find("d->") != std::string::npos;
        }
        const auto clip = clips.find(n.id.raw);
        if (clip != clips.end() && !is_write_node && intrinsic != flow.bodies.end()) {
            return std::vector{block("SCR.CODEGEN.TIMELINE", node_name(n.id),
                                     node_name(n.id) + " is a timeline clip on a node kind that cannot be one.")};
        }
        std::vector<std::string> samples;
        if (clip != clips.end()) {
            const auto fed = curves.find(n.id.raw);
            const std::vector<const ExpressionRoot*> none;
            const Status st = detail::clip_samples(n, clip->second, fed == curves.end() ? none : fed->second,
                                                   [](std::string_view port) { return "m_" + port_member(port); }, samples);
            if (!st.ok()) return std::vector<Diagnostic>(st.diagnostics().begin(), st.diagnostics().end());
        }
        o << "extern \"C\" i64 " << (clip != clips.end() ? detail::timeline_node_symbol(n.id) : detail::execute_symbol(n.id))
          << "(EXECUTION_THREAD& t) {\n";
        detail::emit_trace(o, pre_trace, trace_variable_members);
        if (reads_data) o << "    EXECUTION_DATA* d = t.graph->data;\n";
        if (is_write_node && flow.deferred_writes.count(n.id.raw) != 0) {
            o << "    if (t.needsdelayinit) return -1;\n";
        }
        if (!is_write_node) o << "    " << n.type_class << " n{};\n";
        if (lines != nullptr) {
            for (const std::string& l : *lines) o << "    " << l << "\n";
        }
        if (const auto x = expr_plan.node_inputs.find(n.id.raw); x != expr_plan.node_inputs.end() && !is_write_node) {
            if (flow.early_yields.count(n.id.raw) != 0) o << "    if (t.needsdelayinit) return -1;\n";
            for (const std::string& l : x->second) o << "    " << l << "\n";
        }
        for (const std::string& l : samples) o << "    " << l << "\n";
        // a deferred Bind node fills its inputs first, then yields before Execute
        if (!is_write_node && flow.deferred_writes.count(n.id.raw) != 0) {
            o << "    if (t.needsdelayinit) return -1;\n";
        }
        if (clip != clips.end()) {
            if (is_write_node) o << "    return 0;\n}\n";
            else detail::emit_clip_execute(o);
            detail::emit_clip_wrapper(o, n.id, clip->second);
            continue;
        }
        detail::emit_trace(o, post_trace, trace_variable_members);
        o << (is_write_node ? "    return 0;\n}\n" : "    return n.Execute(t);\n}\n");
    }
    o << "\nstatic i64 execute_node(EXECUTION_THREAD& t) {\n";
    for (const NodeInstance& n : graph.nodes) {
        if (detail::is_expression_node(n, schema) || detail::is_variable_reference(n, schema)) continue;
        if (operands.count(n.id.raw) != 0) continue;
        o << "    if (t.currentnode == " << signed_id(n.id) << ") return "
          << (clips.count(n.id.raw) != 0 ? detail::timeline_symbol(n.id) : detail::execute_symbol(n.id)) << "(t);\n";
    }
    o << "    return 0;\n}\n\n";

    // The thread loop, from the shape every shipped `execute_thread` has: run the node, ask
    // next_node where its exit goes, re-arm the thread's timing from the graph clock, and retire
    // the thread when there is no successor.
    o << "static i64 execute_thread(EXECUTION_THREAD& t) {\n"
      << "    if (t.currentnode == -1) return 0;\n"
      << "    i64 pin = 0;\n"
      << "    do {\n"
      << "        pin = execute_node(t);\n"
      << "        if (pin == -1) return pin;\n"
      << "        const i64 nxt = next_node(t.currentnode, static_cast<u64>(pin));\n"
      << "        EXECUTION_GRAPH* g = t.graph;\n"
      << "        t.currentnode = nxt;\n"
      << "        t.nodestate = 0;\n"
      << "        t.timelinestarttime = g->gametime;\n"
      << "        t.spawnedthread = -1;\n"
      << "        t.endtime = 0;\n"
      << "        t.starttime = g->gametime;\n"
      << "        if (nxt == -1) free_thread(t);\n"
      << "    } while (t.currentnode != -1);\n"
      << "    return pin;\n}\n\n";
    o << flow.runtime;

    // ★ THE 35 SLOTS THE DLL MUST FILL, each with the body stock gives an equivalent graph (read from the shipped modules,
    //   all 567): the engine calls several with UNINITIALISED out-parameters, so every one is written.
    //   The thread walks loop the pool where a one-thread stock module tests `threads` once.
    //   save/load write and read stock's stream (codegen_saveload.cpp).
    o << flow.init_checkpoint
      << "static void stop_graph(EXECUTION_GRAPH* g) {\n"
      << "    const i64 now = g->gametime;\n"
      << "    g->aborting = true;\n"
      << "    g->gametime = now + 0xFFFFFFFFLL;\n"
      << "    for (int i = 0; i < " << flow.thread_count << "; ++i) {\n"
      << "        EXECUTION_THREAD& t = g->threads[i];\n"
      << "        t.endtime = now + 0xFFFFFFFFLL;\n"
      << "        if (t.currentnode != -1) free_thread(t);\n"
      << "    }\n"
      << "    g->gametime = now;\n"
      << "    g->aborting = false;\n"
      << "}\n"
      << "using FreeFn = void (*)(void*, void*);\n"
      << "static void shutdown_graph(EXECUTION_GRAPH* g) {\n"
      << "    g->shuttingdown = true;\n"
      << "    stop_graph(g);\n"
      << "    const FreeFn release = reinterpret_cast<FreeFn>(g->free_);\n"
      << "    for (int i = 0; i < " << flow.thread_count << "; ++i) {\n"
      << "        release(g->context, g->threads[i].nodebuffer);\n"
      << "        g->threads[i].nodebuffer = nullptr;\n"
      << "    }\n"
      << "    release(g->context, g->threaddata);\n"
      << "    g->threaddata = nullptr;\n"
      << "    release(g->context, g->threads);\n"
      << "    g->threads = nullptr;\n"
      << "    release(g->context, g->data);\n"
      << "    g->data = nullptr;\n"
      << "    g->shuttingdown = false;\n"
      << "}\n"
      << detail::emit_save_load(graph, flow, plan)
      << "static void script_jump_threads_to_time(EXECUTION_GRAPH* g, i64 time, i64 group) {\n"
      << "    if (!g->threads) return;\n"
      << "    for (int i = 0; i < " << flow.thread_count << "; ++i) {\n"
      << "        EXECUTION_THREAD& t = g->threads[i];\n"
      << "        if (t.updategroup != group) continue;\n"
      << "        t.endtime = -1;\n"
      << "        t.starttime = -1;\n"
      << "        t.timelinestarttime = g->gametime - time;\n"
      << "    }\n"
      << "}\n"
      << "static void script_short_circuit_timelines(EXECUTION_GRAPH* g, i64 group) {\n"
      << "    if (!g->threads) return;\n"
      << "    for (int i = 0; i < " << flow.thread_count << "; ++i) {\n"
      << "        EXECUTION_THREAD& t = g->threads[i];\n"
      << "        if (t.updategroup != group) continue;\n"
      << "        t.fastforward = true;\n"
      << "        t.endtime = g->gametime;\n"
      << "    }\n"
      << "}\n"
      << flow.function_exports
      << "static void script_clear_update_group(EXECUTION_GRAPH* g, i64 group) {\n"
      << "    if (!g->threads) return;\n"
      << "    for (int i = 0; i < " << flow.thread_count << "; ++i) {\n"
      << "        if (g->threads[i].updategroup == group) g->threads[i].updategroup = -1;\n"
      << "    }\n"
      << "}\n"
      << "static int script_get_thread_count() { return " << flow.thread_count << "; }\n"
      << "static int script_get_thread_data_count() { return " << flow.thread_data_count << "; }\n"
      << "static u64 script_get_global_data_len() { return sizeof(EXECUTION_DATA); }\n"
      << "static u64 script_get_thread_data_len() { return " << thread_data_len(graph.thread_sizing, flow.join_nodes.size() + flow.repeat_nodes.size()) << "; }\n"
      << "static void script_state_names(i64, i64** names, i64**, int* count) { *names = nullptr; *count = 0; }\n"
      << "static void script_state_components(i64** names, int* count) { *names = nullptr; *count = 0; }\n"
      << "static int script_get_metadata(i64 name, i64 type, void* value) {\n"
      << "    if (static_cast<u64>(type) != 0xC8E8D0B1A899ECFEULL) return 0;\n"
      << "    if (static_cast<u64>(name) != 0x1757E34CFEE649ULL && static_cast<u64>(name) != 0x3A836AFE4672AF48ULL) return 0;\n"
      << "    *static_cast<int*>(value) = 0;\n"
      << "    return 1;\n"
      << "}\n\n";

    // ★ Slot INDEX is offset/8, and the order below is the measured `seq`. The 19 engine-supplied
    //   slots are read, never written; the six debugger slots are left alone, as all 567 shipped
    //   modules leave them.
    o << "extern \"C\" __declspec(dllexport) void setup_bindings(EXECUTION_BINDINGS* b) {\n";
    struct Slot { int index; const char* fn; };
    const Slot slots[] = {
        {4, "init_allocate"}, {5, "init_run_initialize_threads"}, {6, "init_checkpoint"},
        {7, "init_autorun"}, {8, "init_run"}, {9, "stop_graph"}, {10, "shutdown_graph"},
        {11, "execute_graph"}, {13, "save_graph"}, {14, "load_graph"}, {15, "script_get_variable"},
        {16, "script_set_variable"}, {17, "script_function_exists"},
        {18, "script_function_num_params"}, {19, "script_function_param_name"},
        {20, "script_function_param_type"}, {21, "script_function_get_param"},
        {22, "script_function_set_param"}, {23, "script_function_call"},
        {24, "script_function_rebind"}, {25, "script_function_shutdown_threads"},
        {26, "script_jump_threads_to_time"}, {27, "script_short_circuit_timelines"},
        {28, "script_manual_update_function_thread"}, {29, "script_manual_update_update_group"},
        {30, "script_clear_update_group"}, {43, "script_get_thread_count"},
        {44, "script_get_thread_data_count"}, {45, "script_get_global_data_len"},
        {46, "script_get_thread_data_len"}, {47, "script_state_names"},
        {48, "script_state_components"}, {49, "event_handler"}, {50, "script_debug_names"},
        {51, "script_get_metadata"}};
    static_assert(sizeof(slots) / sizeof(slots[0]) == 35, "the DLL fills 35 of 60, measured");
    for (const Slot& sl : slots) {
        o << "    b->slot[" << sl.index << "] = reinterpret_cast<void*>(&" << sl.fn << ");\n";
    }
    o << "    write_log = b->slot[12]; node_executed = b->slot[52]; thread_finished = b->slot[53];\n";
    if (flow.calls_external) o << "    for (int i = 0; i < 12; ++i) ext_bindings[i] = b->slot[31 + i];\n";
    for (const std::string& t : types) {
        const TypeSchema& s = schema.at(t);
        if (s.unbound && !detail::g_mutant_bind_unbound) continue;
        o << "    " << t << "::Bind(reinterpret_cast<" << (s.is_expression ? "LookupE" : "LookupN")
          << ">(b->slot[" << (s.is_expression ? 1 : 0) << "]), reinterpret_cast<BindFn>(b->slot["
          << (s.is_expression ? 3 : 2) << "]));\n";
    }
    o << "}\n";

    GeneratedModule m;
    m.cpp = o.str();
    if (const std::vector<std::string> missing = undefined_accessors(m.cpp);
        !missing.empty() && !lift_kind_off("codegen_accessor_defined")) {
        std::string names;
        for (const std::string& n : missing) names += (names.empty() ? "`" : ", `") + n + "`";
        out.add(block("SCR.CODEGEN.ACCESSOR_NOT_EMITTED", asset,
                      "the module calls " + names + ", which no planner emitted: a computed input whose source the "
                      "graph does not carry. It is refused here, not handed to the compiler."));
        return out;
    }
    m.types = std::move(types);
    m.exit_rows = table.value().size();
    m.save_keys = detail::save_section_keys(graph, flow, plan);
    m.shapes = flow.shapes;
    m.shapes.insert(m.shapes.end(), plan.shapes.begin(), plan.shapes.end());
    m.shapes.insert(m.shapes.end(), expr_plan.shapes.begin(), expr_plan.shapes.end());
    return Result<GeneratedModule>(std::move(m));
}

Result<GeneratedModule> generate_cpp(const ScriptGraph& graph, const SchemaTable& schema,
                                     std::span<const std::string> expression_types) {
    return generate_module(graph, schema, expression_types, nullptr);
}

CodegenCensus codegen_refusals(const ScriptGraph& graph, const SchemaTable& schema,
                               std::span<const std::string> expression_types) {
    CodegenCensus census;
    const Result<GeneratedModule> gen = generate_module(graph, schema, expression_types, &census.unreached);
    if (!gen.ok()) census.refusals.assign(gen.diagnostics().begin(), gen.diagnostics().end());
    if (detail::g_mutant_census_first_refusal_only && census.refusals.size() > 1) census.refusals.resize(1);
    return census;
}

}  // namespace echo::script
