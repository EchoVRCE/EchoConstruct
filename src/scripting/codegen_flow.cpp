// S3: flow intrinsics. The thread pool, the graph entries (autorun, event listeners), and the
// intrinsic node bodies (exit, variable branch, event send, deferred set-variable), each in the
// shape of the shipped DLL-side code (start_thread, event_handler,
// execute_graph, init_run_initialize_threads and the execute_node bodies they belong to).

#include "codegen_internal.hpp"
#include <echo/foundation/id_name.hpp>
#include <echo/scripting/lift_switches.hpp>

#include <algorithm>
#include <cstdio>
#include <iomanip>
#include <map>
#include <set>
#include <sstream>

namespace echo::script::detail {

namespace {

constexpr std::string_view kExit = "FLOW_EXIT";
constexpr std::string_view kAutorun = "FLOW_AUTORUN";
constexpr std::string_view kOnEvent = "FLOW_ONEVENT";
constexpr std::string_view kBranch = "FLOW_BRANCH";
constexpr std::string_view kSendEvent = "FLOW_SENDEVENT";
constexpr std::string_view kSetVariable = "FLOW_SETVARIABLE";
// A node the shipped compiler emits no body for (the lift sees it only in the exit table): the
// dispatcher falls through to pin 0.
constexpr std::string_view kNoBody = "FLOW_NOBODY";
constexpr std::string_view kCallFunction = "FLOW_CALLFUNCTION";
constexpr std::string_view kSwitch = "FLOW_SWITCH";
constexpr std::string_view kWhile = "FLOW_WHILE";
constexpr std::string_view kForLoop = "FLOW_FORLOOP";
constexpr std::string_view kRepeat = "FLOW_REPEAT";
constexpr std::string_view kShuffle = "FLOW_SHUFFLE";
constexpr std::string_view kRandom = "FLOW_RANDOM";
constexpr std::string_view kSetByName = "FLOW_SETBYNAME";
constexpr std::string_view kSpawnWait = "FLOW_SPAWNWAIT";
constexpr std::string_view kCallExternal = "FLOW_CALLEXTERNAL";
constexpr std::size_t kTextArgument = 64;   // the frame buffer stock copies a text argument into
constexpr std::string_view kWaitUntil = "FLOW_WAITUNTIL";
constexpr std::string_view kSetParam = "FLOW_SETPARAM";
constexpr std::string_view kFork = "FLOW_FORK";
constexpr std::string_view kToggle = "FLOW_TOGGLE";
constexpr std::string_view kLimit = "FLOW_LIMIT";
constexpr std::string_view kWaitEvent = "FLOW_WAITEVENT";
constexpr std::string_view kJoin = "FLOW_JOIN";

std::string i64_literal(u64 v) { return "static_cast<i64>(" + hex_u64(v) + ")"; }

class FlowPlanner {
public:
    explicit FlowPlanner(const ScriptGraph& g) : g_(g) {}

    Result<FlowPlan> run() {
        for (const FunctionDefinition& f : g_.functions) plan_function(f);
        for (const VariablePortEdge& e : g_.variable_port_edges) reads_[e.dst.node.raw][e.dst.port] = &e;

        for (const NodeInstance& n : g_.nodes) {
            if (is_flow_intrinsic(n.type_class)) plan_node(n);
            else if (value(n, "delayinit", false).value_or(0) != 0) {
                plan_.deferred_writes.insert(n.id.raw);
                if (value(n, "delayinit_early", false).value_or(0) != 0) plan_.early_yields.insert(n.id.raw);
            }
            // Any node can be a listener's entry, a Bind node included: the listener only starts a
            // thread there.
            for (std::size_t k = 0; value(n, listen_port(k, "event"), false); ++k) plan_listener(n, k);
            if (value(n, "entry.initialize", false)) initialize_.push_back(n.id);
            if (value(n, "entry.run", false)) run_.push_back(n.id);
            if (const auto checkpoint = value(n, "entry.checkpoint", false)) checkpoints_.emplace_back(*checkpoint, n.id);
        }
        order_listeners();
        // stock starts its threads in unsigned id order; the nodes come in signed order
        const auto unsigned_less = [](NodeId a, NodeId b) { return a.raw < b.raw; };
        std::sort(autorun_.begin(), autorun_.end(), unsigned_less);
        std::sort(initialize_.begin(), initialize_.end(), unsigned_less);
        for (const InlineSend& s : inline_sends_) plan_inline_dispatch(s);
        // Each while counts its body threads in the thread data; a sizing that disagrees would put
        // the counters somewhere the engine did not allocate.
        std::sort(plan_.join_nodes.begin(), plan_.join_nodes.end());
        std::sort(plan_.limit_nodes.begin(), plan_.limit_nodes.end());
        std::sort(plan_.while_nodes.begin(), plan_.while_nodes.end());
        if (plan_.while_nodes.size() != g_.thread_sizing.while_count) {
            refuse("SCR.CODEGEN.CHANNEL_UNSUPPORTED",
                   "the graph sizes its thread data for " + std::to_string(g_.thread_sizing.while_count) +
                       " while loops but holds " + std::to_string(plan_.while_nodes.size()) + ".");
        }
        std::sort(plan_.forloop_nodes.begin(), plan_.forloop_nodes.end());
        std::sort(plan_.repeat_nodes.begin(), plan_.repeat_nodes.end());
        std::sort(plan_.shuffles.begin(), plan_.shuffles.end(), [](const auto& a, const auto& b) { return a.node < b.node; });
        if (plan_.forloop_nodes.size() != g_.thread_sizing.for_count) {
            refuse("SCR.CODEGEN.CHANNEL_UNSUPPORTED",
                   "the graph sizes its thread data for " + std::to_string(g_.thread_sizing.for_count) +
                       " for loops but holds " + std::to_string(plan_.forloop_nodes.size()) + ".");
        }
        const u32 entries = static_cast<u32>(autorun_.size() + run_.size() + checkpoints_.size()) + listener_threads_;
        plan_.thread_count = g_.thread_sizing.thread_count != 0 ? g_.thread_sizing.thread_count
                                                                : (entries == 0 ? 1 : entries);
        plan_.thread_data_count = g_.thread_sizing.thread_data_count != 0
                                      ? g_.thread_sizing.thread_data_count
                                      : plan_.thread_count;
        Result<FlowPlan> out;
        if (!st_.ok()) {
            for (const Diagnostic& d : st_.diagnostics()) out.add(d);
            return out;
        }
        emit_runtime();
        emit_function_exports();
        return Result<FlowPlan>(std::move(plan_));
    }

private:
    void refuse(const char* code, const std::string& msg) { st_.add(block(code, g_.asset, msg)); }

    bool writes_expression(NodeId n) const {
        const std::string body = detail::execute_symbol(n);
        return std::any_of(g_.variable_writes.begin(), g_.variable_writes.end(), [&](const VariableWriteEdge& w) {
            return w.body == body && w.source.kind == PlaceKind::Expression;
        });
    }

    // A parameter whose value chooses which code the node emits, not only a value inside it: read here, the
    // choice becomes the node's proof key, so equal keys keep meaning equal code.
    std::optional<u64> shape(const NodeInstance& n, std::string_view port, bool required = true) {
        const std::optional<u64> v = value(n, port, required);
        record_shape(n, port, v ? std::to_string(*v) : "-");
        return v;
    }
    // the choice is the value the code is emitted from, so an unset parameter keys as its default
    u64 shape(const NodeInstance& n, std::string_view port, u64 unset) {
        const u64 v = value(n, port, false).value_or(unset);
        record_shape(n, port, std::to_string(v));
        return v;
    }
    void record_shape(const NodeInstance& n, std::string_view port, const std::string& choice) {
        plan_.shapes.push_back({n.id.raw, std::string(port) + "=" + choice});
    }

    std::optional<u64> value(const NodeInstance& n, std::string_view port, bool required = true) {
        for (const auto& [name, v] : n.port_values) {
            if (name != port) continue;
            if (v.is_rdata) {
                refuse("SCR.CODEGEN.FLOW_PARAMETER",
                       node_name(n.id) + " (" + n.type_class + ") port `" + std::string(port) +
                           "` holds pooled bytes; a flow parameter is an immediate.");
                return std::nullopt;
            }
            return v.bits;
        }
        if (required) {
            refuse("SCR.CODEGEN.FLOW_PARAMETER", node_name(n.id) + " (" + n.type_class +
                                                     ") has no value for port `" +
                                                     std::string(port) + "`.");
        }
        return std::nullopt;
    }

    // The variable read into an intrinsic's port, as a member of EXECUTION_DATA.
    // The kind of the params input the graph's own wire computes argument k on; the type code alone
    // does not tell a flag from a bool.
    const ExternalParamKind* computed_argument_kind(const NodeInstance& n, u64 k, int type_code) const {
        for (const ExpressionRoot& r : g_.expression_roots) {
            const auto input = r.dst.node == n.id ? parse_external_param_input(r.dst.port) : std::nullopt;
            if (input && input->first == k && carries_type_code(*input->second, type_code)) return input->second;
        }
        return external_param_kind(type_code);
    }

    const ScriptVariable* variable(const NodeInstance& n, const std::string& port) {
        const auto node = reads_.find(n.id.raw);
        if (node == reads_.end()) return nullptr;
        const auto edge = node->second.find(port);
        if (edge == node->second.end()) return nullptr;
        for (const ScriptVariable& v : g_.variables) {
            if (v.ref.name == edge->second->referent.name) return &v;
        }
        refuse("SCR.CODEGEN.FLOW_PARAMETER", node_name(n.id) + " reads variable `" +
                                                 edge->second->referent.name +
                                                 "`, which the graph does not declare.");
        return nullptr;
    }

    bool is_kind(const ScriptVariable& v, std::initializer_list<std::string_view> kinds) {
        if (!v.ref.var_kind) return false;
        for (std::string_view k : kinds) {
            if (var_kind_name(*v.ref.var_kind) == k) return true;
        }
        return false;
    }

    // The name hash a variable member `variable_<kind>_<16 hex>` is keyed by.
    static std::optional<u64> variable_key(std::string_view member) {
        const std::size_t us = member.rfind('_');
        if (us == std::string_view::npos || member.size() - us - 1 != 16) return std::nullopt;
        u64 key = 0;
        for (const char c : member.substr(us + 1)) {
            const int digit = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
            if (digit < 0) return std::nullopt;
            key = key << 4 | static_cast<u64>(digit);
        }
        return key;
    }

    // Stock's Set Variable whose variable its symbol `name` input picks: every variable of the kind is a
    // case keyed by its own name, and a name that is none of them sets nothing. The accessor runs before
    // the delayed-init yield, as stock's does.
    void plan_set_by_name(const NodeInstance& n, std::vector<std::string>& body) {
        const auto kind = value(n, "byname.kind"), size = value(n, "byname.size"), bits = value(n, "byname.value"),
                   count = value(n, "byname.count");
        if (!kind || !size || !bits || !count) return;
        const char* type = raw_type(static_cast<unsigned>(*size));
        std::vector<std::pair<u64, std::string>> cases;
        std::set<u64> keys;
        for (const ScriptVariable& v : g_.variables) {
            if (!v.ref.var_kind || static_cast<u64>(*v.ref.var_kind) != *kind) continue;
            const std::optional<u64> key = variable_key(v.ref.name);
            if (!key || var_size(*v.ref.var_kind) != *size || !keys.insert(*key).second) {
                refuse("SCR.CODEGEN.FLOW_PARAMETER", node_name(n.id) + " (FLOW_SETBYNAME) picks `" + v.ref.name +
                                                         "`, which is not one " + std::to_string(*size) + "-byte variable named by its own hash.");
                return;
            }
            cases.emplace_back(*key, v.ref.name);
        }
        if (type == nullptr || cases.size() != *count) {
            refuse("SCR.CODEGEN.FLOW_PARAMETER", node_name(n.id) + " (FLOW_SETBYNAME) picks among " + std::to_string(*count) +
                                                     " variables, but the graph declares " + std::to_string(cases.size()) + " of its kind.");
            return;
        }
        if (lift_kind_off("set_by_name_every_variable")) cases.pop_back();
        body.push_back("const u64 name = static_cast<u64>(" + expression_symbol(n.id, "name") + "(t));");
        body.push_back("if (t.needsdelayinit) return -1;");
        body.push_back("EXECUTION_DATA* d = t.graph->data;");
        body.push_back("switch (name) {");
        for (const auto& [key, member] : cases) {
            body.push_back("case " + hex_u64(key) + ": *reinterpret_cast<" + type + "*>(&d->" + member + ") = " + hex_u64(*bits) + "; return 0;");
        }
        body.push_back("}");
        body.push_back("return 0;");
    }

    // A switch on a symbol variable: no symbol (-1) and a key outside the table both take the default
    // pin. The table is searched in order, so a repeated key answers with its first pin, as stock's
    // linear search does.
    void plan_switch(const NodeInstance& n, std::vector<std::string>& body) {
        // keyed on the `condition` accessor (codegen_expr emits it, or refuses the graph), else on a variable
        const bool on_accessor = value(n, "value.expression", false).value_or(0) != 0;
        const ScriptVariable* v = on_accessor ? nullptr : variable(n, "value");
        if (!on_accessor && v == nullptr) {
            refuse("SCR.CODEGEN.FLOW_PARAMETER", node_name(n.id) + " (FLOW_SWITCH) has no variable on `value`.");
            return;
        }
        if (v != nullptr && !is_kind(*v, {"symbol"})) {
            refuse("SCR.CODEGEN.FLOW_PARAMETER", node_name(n.id) + " switches on `" + v->ref.name +
                                                     "`, which is not a symbol; the shipped switch keys on symbols only.");
            return;
        }
        const auto count = shape(n, "switch.count");
        const auto fallback = value(n, "switch.default");
        if (!count || !fallback) return;
        std::string table;
        for (u64 i = 0; i < *count; ++i) {
            const auto key = value(n, "switch.key." + std::to_string(i));
            const auto pin = value(n, "switch.pin." + std::to_string(i));
            if (!key || !pin) return;
            table += (i ? ", {" : "{") + hex_u64(*key) + ", " + hex_u64(*pin) + "}";
        }
        if (table.empty()) {
            refuse("SCR.CODEGEN.FLOW_PARAMETER", node_name(n.id) + " (FLOW_SWITCH) has an empty case table.");
            return;
        }
        if (on_accessor) {
            body.push_back("const u64 key = static_cast<u64>(" + expression_symbol(n.id, "condition") + "(t));");
        } else {
            body.push_back("EXECUTION_DATA* d = t.graph->data;");
            body.push_back("const u64 key = static_cast<u64>(d->" + v->ref.name + ");");
        }
        body.push_back("if (key == ~0ull) return " + i64_literal(*fallback) + ";");
        body.push_back("static const u64 cases[][2] = {" + table + "};");
        body.push_back("for (const auto& c : cases) {");
        body.push_back("    if (c[0] == key) return static_cast<i64>(c[1]);");
        body.push_back("}");
        body.push_back("return " + i64_literal(*fallback) + ";");
    }

    void plan_node(const NodeInstance& n) {
        std::vector<std::string>& body = plan_.bodies[n.id.raw];
        const std::string_view t = n.type_class;
        if (t == kNoBody) {
            body.push_back("return 0;");
            return;
        }
        if (t == kExit || t == kAutorun || t == kOnEvent) {
            const auto pin = value(n, "pin");
            if (pin) body.push_back("return " + i64_literal(*pin) + ";");
            if (t == kAutorun) autorun_.push_back(n.id);
            return;
        }
        if (t == kShuffle) {
            plan_shuffle(n, body);
            return;
        }
        if (t == kSetByName) {
            plan_set_by_name(n, body);
            return;
        }
        if (t == kRandom) {
            // stock draws the exit from the thread's start time alone: signed, so the C++ `%` is its own
            const auto count = shape(n, "random.count");
            if (!count || *count == 0 || *count > 4096) {
                refuse("SCR.CODEGEN.FLOW_PARAMETER", node_name(n.id) + " (Random) needs 'outputs' set to a number from 1 to 4096.");
                return;
            }
            const u64 draw = lift_kind_off("random_exact_count") ? *count + 1 : *count;
            body.push_back("return t.starttime % " + std::to_string(draw) + ";");
            return;
        }
        if (t == kToggle) {
            // stock's byte named after the node; save_graph leaves it out, so a load starts it cleared
            char member[40];
            std::snprintf(member, sizeof(member), "toggle_%llx", static_cast<unsigned long long>(n.id.raw));
            plan_.data_members.push_back(std::string("bool ") + member + ";");
            body.push_back("EXECUTION_DATA* d = t.graph->data;");
            body.push_back(std::string("d->") + member + " = !d->" + member + ";");
            body.push_back(std::string("return d->") + member + " ? 0 : 1;");
            return;
        }
        if (t == kLimit) {
            const auto runs = shape(n, "count");
            if (!runs) return;
            plan_.limit_nodes.push_back(n.id.raw);
            plan_.data_members.push_back("int " + limit_counter(n.id.raw) + ";");
            const std::string counter = "t.graph->data->" + limit_counter(n.id.raw);
            body.insert(body.end(), {"if (" + counter + " >= " + std::to_string(*runs) + ") return 1;", "++" + counter + ";", "return 0;"});
            return;
        }
        if (t == kJoin) {
            const auto arrivals = shape(n, "count");
            if (!arrivals) return;
            plan_.join_nodes.push_back(n.id.raw);
            const std::string counter = "t.data->" + join_counter(n.id.raw);
            body.insert(body.end(), {"if (t.endtime > 0) return 0;", "if (++" + counter + " == " + std::to_string(*arrivals) + ") {",
                                     "    " + counter + " = 0;", "    return 0;", "}", "return 1;"});
            return;
        }
        if (t == kWaitEvent) {
            const auto event = value(n, "event");
            const auto actor_const = value(n, "actor_const", false);
            const ScriptVariable* actor = variable(n, "actor");
            if (!event) return;
            if (actor != nullptr && (actor_const || !is_kind(*actor, {"actor"}))) {
                refuse("SCR.CODEGEN.FLOW_PARAMETER", node_name(n.id) + " waits for an event from `" + actor->ref.name +
                                                         "`, which is not one actor variable.");
                return;
            }
            waits_.push_back({n.id, *event, actor, actor_const});
            const std::string counter = "d->" + wait_counter(n.id.raw);
            body.insert(body.end(), {"if (t.endtime <= 0) {", "    EXECUTION_DATA* d = t.graph->data;", "    if (!t.nodestate) {",
                                     "        " + counter + " = 0;", "        t.nodestate = 1;", "    }",
                                     "    if (!" + counter + ") return -1;", "    --" + counter + ";", "}", "return 0;"});
            return;
        }
        if (t == kSwitch) {
            plan_switch(n, body);
            return;
        }
        if (t == kFork) {
            plan_fork(n, body);
            return;
        }
        if (t == kBranch) {
            const auto yes = value(n, "pin_true");
            const auto no = value(n, "pin_false");
            const auto negate = value(n, "negate", false);
            if (value(n, "condition.expression", false)) {
                // codegen_expr emits the accessor, or refuses the graph when it cannot
                if (!yes || !no) return;
                body.push_back(std::string("return ") + (negate.value_or(0) != 0 ? "!" : "") +
                               expression_symbol(n.id, "condition") + "(t) ? " + i64_literal(*yes) + " : " +
                               i64_literal(*no) + ";");
                return;
            }
            const ScriptVariable* v = variable(n, "condition");
            if (v == nullptr) {
                refuse("SCR.CODEGEN.FLOW_PARAMETER",
                       node_name(n.id) + " (FLOW_BRANCH) has no variable on `condition`.");
                return;
            }
            if (!is_kind(*v, {"flag", "int", "real", "symbol"})) {
                refuse("SCR.CODEGEN.FLOW_PARAMETER",
                       node_name(n.id) + " branches on `" + v->ref.name +
                           "`, which is not a scalar; the shipped branch tests a scalar only.");
                return;
            }
            if (!yes || !no) return;
            body.push_back("EXECUTION_DATA* d = t.graph->data;");
            body.push_back(std::string("return ") + (negate.value_or(0) != 0 ? "!" : "") + "d->" +
                           v->ref.name + " ? " + i64_literal(*yes) + " : " + i64_literal(*no) + ";");
            return;
        }
        if (t == kWaitUntil) {
            plan_wait_until(n, body);
            return;
        }
        if (t == kSendEvent) {
            const bool computed_name = value(n, "name.expression", false).value_or(0) != 0;
            const bool inline_dispatch = shape(n, "dispatch.inline", u64{0}) != 0;
            if (computed_name && inline_dispatch) {
                refuse("SCR.CODEGEN.FLOW_PARAMETER", node_name(n.id) + " dispatches inline an event whose name it computes; "
                                                                       "an inlined dispatch starts the listeners of one named event.");
                return;
            }
            const auto name = computed_name ? std::optional<u64>{0} : value(n, "name");
            const auto component = value(n, "component");
            const auto userdata = value(n, "userdata");
            const auto pin = value(n, "pin");
            const ScriptVariable* actor = variable(n, "actor");
            if (actor != nullptr && !is_kind(*actor, {"actor"})) {
                refuse("SCR.CODEGEN.FLOW_PARAMETER",
                       node_name(n.id) + " sends `" + actor->ref.name + "` as the event's actor.");
                return;
            }
            if (!name || !component || !userdata || !pin) return;
            body.push_back("EXECUTION_GRAPH_EVENT ev;");
            body.push_back(computed_name ? "ev.name = static_cast<i64>(" + expression_symbol(n.id, "name") + "(t));"
                                         : "ev.name = " + i64_literal(*name) + ";");
            body.push_back(actor != nullptr ? "ev.actor = t.graph->data->" + actor->ref.name + ";"
                                            : std::string("ev.actor = actor_var_t{-1, -1, 0xFFFF, -1};"));
            body.push_back("ev.actorname = ev.actor.nodeid;");
            body.push_back("ev.component = " + i64_literal(*component) + ";");
            body.push_back("ev.userdata = " + hex_u64(*userdata) + ";");
            if (inline_dispatch) {
                // the listeners' counters are numbered only once order_listeners has run
                inline_sends_.push_back({n.id.raw, *name, *pin});
                return;
            }
            body.push_back("event_handler(t.graph, &ev);");
            body.push_back("return " + i64_literal(*pin) + ";");
            return;
        }
        if (t == kCallFunction) {
            plan_call(n, body);
            return;
        }
        if (t == kWhile) {
            plan_while(n, body);
            return;
        }
        if (t == kForLoop) {
            plan_forloop(n, body);
            return;
        }
        if (t == kRepeat) {
            plan_repeat(n, body);
            return;
        }
        if (t == kSpawnWait) {
            plan_spawn_wait(n, body);
            return;
        }
        if (t == kCallExternal) {
            plan_call_external(n, body);
            return;
        }
        if (t == kSetParam && value(n, "param.type", false) == std::optional<u64>{'v'}) {
            // a vector output set to constants, its value pin unwired: stock stores each lane's bits, no yield
            const std::optional<u64> size = value(n, "param.size");
            const std::optional<u64> offset = value(n, "param.offset");
            std::vector<u64> lanes;
            for (u64 lane = 0; size && lane < *size / 4 && lane < 4; ++lane) {
                const std::optional<u64> bits = value(n, std::string("value.") + "xyzw"[lane], false);
                if (!bits) break;
                lanes.push_back(*bits);
            }
            if (!offset || !size || (*size != 8 && *size != 12 && *size != 16) || lanes.size() * 4 != *size) {
                refuse("SCR.CODEGEN.FLOW_PARAMETER", node_name(n.id) + " sets a vector function output without a constant for each of its lanes.");
                return;
            }
            for (std::size_t lane = 0; lane < lanes.size(); ++lane) {
                body.push_back("*reinterpret_cast<unsigned*>(static_cast<char*>(t.functioncalldata) + " + std::to_string(*offset + 4 * lane) +
                               ") = " + hex_u64(lanes[lane] & 0xFFFFFFFFu) + ";");
            }
            body.push_back("return 0;");
            return;
        }
        if (t == kSetParam && value(n, "param.type", false)) {
            // an output set to a constant, its value pin unwired: stock stores the bits with no delayed-init yield
            const std::optional<u64> size = value(n, "param.size");
            const std::optional<u64> offset = value(n, "param.offset");
            const std::optional<u64> bits = value(n, "value");
            const char* type = size == 1u ? "unsigned char" : size == 4u ? "unsigned" : size == 8u ? "u64" : nullptr;
            if (type == nullptr || !offset || !bits) {
                refuse("SCR.CODEGEN.FLOW_PARAMETER", node_name(n.id) + " sets a function output to a constant that is not a number, flag or symbol.");
                return;
            }
            if (lift_kind_off("function_output_literal_no_yield")) body.push_back("if (t.needsdelayinit) return -1;");
            body.push_back("*reinterpret_cast<" + std::string(type) + "*>(static_cast<char*>(t.functioncalldata) + " + std::to_string(*offset) +
                           ") = " + hex_u64(*bits) + ";");
            body.push_back("return 0;");
            return;
        }
        if (t == kSetParam) {
            // the `value` accessor's input step writes the output and yields on a delayed init (codegen_expr)
            const std::optional<u64> size = value(n, "param.size");
            // 8, 12 and 16 bytes also hold a real2, real3 or real4: its accessor (codegen_expr) or the variable's size says which
            const bool output_size = size == kTextArgument || size == 1u || size == 4u || size == 8u ||
                                     ((size == 12u || size == 16u) && !lift_kind_off("function_output_vector"));
            if (!output_size || !value(n, "param.offset") || value(n, "delayinit", false) != std::optional<u64>{1}) {
                refuse("SCR.CODEGEN.FLOW_PARAMETER", node_name(n.id) + " sets a function output that is not a text, number, flag, symbol or vector with stock's delayed-init yield.");
                return;
            }
            if (const ScriptVariable* src = variable(n, "value")) {
                // the output copied from a variable as loaded: stock yields first, then stores it
                const char* type = src->ref.var_kind ? var_ctype(*src->ref.var_kind) : nullptr;
                if (type == nullptr || var_size(*src->ref.var_kind) != *size) {
                    refuse("SCR.CODEGEN.FLOW_PARAMETER", node_name(n.id) + " sets a " + std::to_string(*size) + "-byte function output from `" +
                                                             src->ref.name + "`, which is not that size.");
                    return;
                }
                body.push_back("if (t.needsdelayinit) return -1;");
                body.push_back("*reinterpret_cast<" + std::string(type) + "*>(static_cast<char*>(t.functioncalldata) + " +
                               std::to_string(*value(n, "param.offset")) + ") = t.graph->data->" + src->ref.name + ";");
            }
            body.push_back("return 0;");
            return;
        }
        if (t == kSetVariable) {
            // Some shipped set-variable bodies hold their write while the initialize pass has asked
            // for a delayed init, returning -1 so the thread stops there; the others always write.
            plan_.bodies.erase(n.id.raw);
            // an expression write yields after its accessor instead (codegen_vars)
            if (value(n, "delayinit", false).value_or(0) != 0 && !writes_expression(n.id)) {
                plan_.deferred_writes.insert(n.id.raw);
            }
        }
    }

    static u32 vector_param_lanes(VarKind k) {
        return k == VarKind::Real2 ? 2 : k == VarKind::Real3 ? 3 : k == VarKind::Real4 ? 4 : 0;
    }

    static const char* raw_type(unsigned size) {
        switch (size) {
            case 1: return "unsigned char";
            case 2: return "unsigned short";
            case 4: return "unsigned int";
            case 8: return "u64";
            default: return nullptr;
        }
    }

    // A script function called from a node, as the shipped bodies inline it: the callee runs on a
    // thread of its own that shares the caller's thread data; its sentinel and parameter block sit in
    // the caller's node buffer, and the caller steps it each time it is stepped until it finishes.
    void plan_call(const NodeInstance& n, std::vector<std::string>& body) {
        const auto name = value(n, "call.function");
        if (!name) return;
        const auto def = std::find_if(g_.functions.begin(), g_.functions.end(),
                                      [&](const FunctionDefinition& f) { return f.name_hash == *name; });
        if (def == g_.functions.end()) {
            refuse("SCR.CODEGEN.FLOW_PARAMETER",
                   node_name(n.id) + " calls function " + foundation::id_name(*name, foundation::IdKind::Object) + ", which the graph does not define.");
            return;
        }
        std::vector<std::string> stores;
        for (const FunctionParam& p : def->params) {
            const std::string port = "arg." + hash_suffix(p.name);
            const std::string member = "args->" + param_member(p);
            // the authored port (`actor_41d2d33c`) spells part of the parameter's name; the members spell all of it
            record_shape(n, "param", hash_suffix(p.name));
            const char* raw = raw_type(var_size(p.kind));
            const ScriptVariable* v = variable(n, port);
            if (v != nullptr && value(n, port + ".nodeid", false).value_or(0) != 0) {
                // an actor variable's nodeid, stored into an 8-byte parameter as stock does
                if (!is_kind(*v, {"actor"}) || raw == nullptr || std::string_view(raw) != "u64") {
                    refuse("SCR.CODEGEN.FLOW_PARAMETER", node_name(n.id) + " passes `" + v->ref.name +
                                                             ".nodeid` to parameter " + foundation::id_name(p.name, foundation::IdKind::Pin) +
                                                             ", which is not an 8-byte scalar, or `" + v->ref.name +
                                                             "` is not an actor.");
                    return;
                }
                stores.push_back("*reinterpret_cast<u64*>(&" + member + ") = static_cast<u64>(t.graph->data->" +
                                 v->ref.name + ".nodeid);");
            } else if (v != nullptr) {
                if (!v->ref.var_kind || *v->ref.var_kind != p.kind) {
                    refuse("SCR.CODEGEN.FLOW_PARAMETER", node_name(n.id) + " passes `" + v->ref.name +
                                                             "`, which is not the kind of parameter " + foundation::id_name(p.name, foundation::IdKind::Pin) + ".");
                    return;
                }
                stores.push_back(member + " = t.graph->data->" + v->ref.name + ";");
            } else if (const auto code = value(n, port + ".expression", false)) {
                // codegen_expr emits the node's own params accessor from the wire, or refuses the graph
                const ExternalParamKind* kind = param_kind(p.kind);
                const ExternalParamKind* text = p.kind == VarKind::String ? external_param_kind(static_cast<int>(*code)) : nullptr;
                if (text != nullptr && text->size == kTextArgument) {
                    // stock copies the accessor's text as CFixedStringT<64> assigns: at most 63 characters and a
                    // terminator, leaving the rest of the buffer
                    const std::size_t k = static_cast<std::size_t>(&p - def->params.data());
                    stores.push_back("{ const string_t r = " + expression_symbol(n.id, external_param_input(k, *text)) +
                                     "(t); char* v = reinterpret_cast<char*>(&" + member +
                                     "); unsigned c = 0; for (; c < 63 && r.data[c] != 0; ++c) v[c] = r.data[c]; v[c] = 0; }");
                    continue;
                }
                const char* type = var_ctype(p.kind);
                const char* computed = member_type(static_cast<int>(*code));
                if (kind == nullptr || type == nullptr || computed == nullptr || std::string_view(type) != computed ||
                    std::string_view(type) != member_type(kind->type_code)) {
                    refuse("SCR.CODEGEN.FLOW_PARAMETER", node_name(n.id) + " computes parameter " + foundation::id_name(p.name, foundation::IdKind::Pin) +
                                                             " as a value of another kind.");
                    return;
                }
                const std::size_t k = static_cast<std::size_t>(&p - def->params.data());
                stores.push_back(member + " = " + expression_symbol(n.id, external_param_input(k, *kind)) + "(t);");
            } else if (value(n, port + ".components", false)) {
                // codegen_expr emits one accessor over the components, or refuses the graph
                const std::string input = vector_param_input(static_cast<std::size_t>(&p - def->params.data()), p.kind);
                if (input.empty()) {
                    refuse("SCR.CODEGEN.FLOW_PARAMETER", node_name(n.id) + " computes parameter " + foundation::id_name(p.name, foundation::IdKind::Pin) +
                                                             " by component, and it is not a vector.");
                    return;
                }
                stores.push_back("{ const auto r = " + expression_symbol(n.id, input) + "(t); copy_bytes(&" + member + ", &r, sizeof(r)); }");
            } else if (const auto from = value(n, port + ".fparam", false)) {
                // the caller's own parameter, copied as bytes: a flag keeps whatever byte it holds
                const std::string type = raw ? raw : var_ctype(p.kind);
                stores.push_back("*reinterpret_cast<" + type + "*>(&" + member + ") = *reinterpret_cast<const " +
                                 type + "*>(static_cast<const char*>(t.functioncalldata) + " +
                                 std::to_string(*from) + ");");
            } else if (const auto text = pooled(n, port)) {
                // stock copies at most 63 characters and a terminator, leaving the rest of the buffer
                const auto bytes = g_.literal_pool.find(text->bits);
                if (p.kind != VarKind::String || bytes == g_.literal_pool.end() || bytes->second.size() >= kTextArgument ||
                    std::find(bytes->second.begin(), bytes->second.end(), u8{0}) != bytes->second.end()) {
                    refuse("SCR.CODEGEN.FLOW_PARAMETER", node_name(n.id) + " passes parameter " + foundation::id_name(p.name, foundation::IdKind::Pin) +
                                                             " a text that is not at most 63 characters, or the parameter is not a text.");
                    return;
                }
                stores.push_back("copy_bytes(&" + member + ", \"" + escaped_bytes(bytes->second) + "\", " +
                                 std::to_string(bytes->second.size() + 1) + ");");
            } else if (const u32 lanes = vector_param_lanes(p.kind); lanes != 0 && value(n, port + ".x", false)) {
                // a constant vector, one float's bits per component
                for (u32 i = 0; i < lanes; ++i) {
                    const auto lane = value(n, port + "." + "xyzw"[i], false);
                    if (!lane) {
                        refuse("SCR.CODEGEN.FLOW_PARAMETER", node_name(n.id) + " sets only some components of vector parameter " + foundation::id_name(p.name, foundation::IdKind::Pin) + ".");
                        return;
                    }
                    stores.push_back("reinterpret_cast<unsigned int*>(&" + member + ")[" + std::to_string(i) +
                                     "] = static_cast<unsigned int>(" + hex_u64(*lane & 0xffffffffu) + ");");
                }
            } else if (const auto bits = value(n, port, false)) {
                if (raw == nullptr) {
                    refuse("SCR.CODEGEN.FLOW_PARAMETER", node_name(n.id) + " passes a constant to parameter " + foundation::id_name(p.name, foundation::IdKind::Pin) + ", whose kind is not a scalar.");
                    return;
                }
                stores.push_back("*reinterpret_cast<" + std::string(raw) + "*>(&" + member + ") = static_cast<" +
                                 raw + ">(" + hex_u64(*bits) + ");");
            }
        }
        // outputs copied into variables once the call returns (a Set Variable on the call's output pin)
        std::vector<std::string> copies;
        std::size_t copied_ports = 0;
        for (const FunctionParam& p : def->params) {
            if (const auto into = value(n, "out." + hash_suffix(p.name) + ".fparam", false);
                into && p.kind == VarKind::String && !lift_kind_off("call_output_text")) {
                // stock copies at most 63 characters and a terminator, leaving the rest of the buffer
                copies.push_back("{ const char* r = reinterpret_cast<const char*>(&reinterpret_cast<const " + funcdata(*def) + "*>(nb + 16)->" + param_member(p) +
                                 "); char* v = static_cast<char*>(t.functioncalldata) + " + std::to_string(*into) +
                                 "; unsigned c = 0; for (; c < 63 && r[c] != 0; ++c) v[c] = r[c]; v[c] = 0; }");
            } else if (into) {
                // the output the function this call sits in returns as its own, copied as bytes
                const unsigned lanes = p.kind == VarKind::Real3 && !lift_kind_off("call_output_real3") ? 3 : 1;
                const char* raw = raw_type(var_size(p.kind) / lanes);
                if (raw == nullptr || p.kind == VarKind::String || lift_kind_off("call_output_param")) {
                    refuse("SCR.CODEGEN.FLOW_PARAMETER", node_name(n.id) + " returns output " + foundation::id_name(p.name, foundation::IdKind::Pin) +
                                                             " as its function's own, and it is not a number, flag, symbol, real2 or real3.");
                    return;
                }
                for (unsigned lane = 0; lane < lanes; ++lane) {
                    const std::string from = "reinterpret_cast<const " + std::string(raw) + "*>(&reinterpret_cast<const " + funcdata(*def) +
                                             "*>(nb + 16)->" + param_member(p) + ")";
                    copies.push_back("*reinterpret_cast<" + std::string(raw) + "*>(static_cast<char*>(t.functioncalldata) + " +
                                     std::to_string(*into + 4 * lane) + ") = " + (lanes == 1 ? "*" + from : from + "[" + std::to_string(lane) + "]") + ";");
                }
            }
            const ScriptVariable* v = variable(n, "out." + hash_suffix(p.name));
            if (v == nullptr) continue;
            ++copied_ports;
            if (!v->ref.var_kind || *v->ref.var_kind != p.kind || p.kind == VarKind::String || (raw_type(var_size(p.kind)) == nullptr && p.kind != VarKind::Real3) ||
                lift_kind_off("call_output_store")) {
                refuse("SCR.CODEGEN.FLOW_PARAMETER", node_name(n.id) + " stores output " + foundation::id_name(p.name, foundation::IdKind::Pin) + " in `" + v->ref.name +
                                                         "`, which is not a number, flag or symbol of the output's kind.");
                return;
            }
            copies.push_back("t.graph->data->" + v->ref.name + " = reinterpret_cast<const " + funcdata(*def) + "*>(nb + 16)->" +
                             param_member(p) + ";");
        }
        if (const auto at = reads_.find(n.id.raw); at != reads_.end()) {
            const std::size_t out_ports = static_cast<std::size_t>(
                std::count_if(at->second.begin(), at->second.end(), [](const auto& r) { return r.first.starts_with("out."); }));
            if (out_ports != copied_ports) {
                refuse("SCR.CODEGEN.FLOW_PARAMETER", node_name(n.id) + " stores an output its function " + foundation::id_name(def->name_hash, foundation::IdKind::Object) + " does not have.");
                return;
            }
        }
        body.push_back("char* nb = static_cast<char*>(t.nodebuffer);");
        body.push_back("*reinterpret_cast<u64*>(nb + 8) = " + hex_u64(def->name_hash) + ";");
        body.push_back("if (t.spawnedthread == -1) {");
        // Stock writes through a null thread when the pool is full; the call waits for one instead.
        body.push_back("    EXECUTION_THREAD* c = arm_thread(t.graph);");
        body.push_back("    if (c == nullptr) return -1;");
        body.push_back("    c->currentnode = " + i64_literal(def->start_node.raw) + ";");
        body.push_back("    c->data = t.data;");
        body.push_back("    ++c->data->refcount__;");
        body.push_back("    c->function_complete_sentinel = reinterpret_cast<int*>(nb);");
        body.push_back("    *reinterpret_cast<int*>(nb) = 1;");
        if (!def->params.empty()) {
            body.push_back("    " + funcdata(*def) + "* args = reinterpret_cast<" + funcdata(*def) + "*>(nb + 16);");
            for (const std::string& s : stores) body.push_back("    " + s);
        }
        body.push_back("    c->functioncalldata = nb + 16;");
        body.push_back("    c->manualupdate = true;");
        body.push_back("    c->updategroup = t.updategroup;");
        body.push_back("    c->externalfunctioncallmemslot = -1;");
        body.push_back("    c->rootexternalfunctioncallmemslot = t.rootexternalfunctioncallmemslot;");
        body.push_back("    t.spawnedthread = c - t.graph->threads;");
        body.push_back("}");
        body.push_back("if (t.spawnedthread != -2) {");
        body.push_back("    EXECUTION_THREAD& c = t.graph->threads[t.spawnedthread];");
        body.push_back("    execute_thread(c);");
        body.push_back("    if (c.currentnode == -1) t.spawnedthread = -2;");
        body.push_back("}");
        if (copies.empty()) {
            body.push_back("return *static_cast<int*>(t.nodebuffer) <= 0 ? 0 : -1;");
            return;
        }
        // stock copies each output only once the function has returned, from the block it ran on
        body.push_back("if (*static_cast<int*>(t.nodebuffer) > 0) return -1;");
        for (const std::string& c : copies) body.push_back(c);
        body.push_back("return 0;");
    }

    // The shipped while: each step it spawns its body (pin 0) on a pool thread that shares the thread
    // data and is counted in the node's own counter, steps that thread, and spawns it again once the
    // count is back to zero. Stock evaluates the condition every step but tests it only before a spawn:
    // false leaves by pin 1, as does an ending thread. An unfed condition never ends the loop. A full
    // pool skips the spawn until a later step, as stock's does.
    void plan_while(const NodeInstance& n, std::vector<std::string>& body) {
        std::string test;
        if (value(n, "condition.expression", false)) {
            test = expression_symbol(n.id, "condition") + "(t)";
        } else if (const ScriptVariable* v = variable(n, "condition")) {
            if (!is_kind(*v, {"flag", "int", "real", "symbol"})) {
                refuse("SCR.CODEGEN.FLOW_PARAMETER", node_name(n.id) + " loops on `" + v->ref.name + "`, which is not a scalar.");
                return;
            }
            test = "t.graph->data->" + v->ref.name;
        } else if (const auto set = value(n, "condition", false)) {
            test = *set != 0 ? "true" : "false";
        }
        plan_.while_nodes.push_back(n.id.raw);
        const std::string counter = "t.data->" + while_counter(n.id.raw);
        body.push_back("if (t.endtime > 0) return 1;");
        if (!test.empty()) body.push_back("const bool loops = " + test + ";");
        body.push_back("if (t.spawnedthread == -1) {");
        if (!test.empty()) body.push_back("    if (!loops) return 1;");
        body.push_back("    if (EXECUTION_THREAD* c = arm_thread(t.graph)) {");
        body.push_back("        c->currentnode = next_node(t.currentnode, 0);");
        body.push_back("        c->externalfunctioncallmemslot = t.externalfunctioncallmemslot;");
        body.push_back("        c->rootexternalfunctioncallmemslot = t.rootexternalfunctioncallmemslot;");
        body.push_back("        c->functioncalldata = t.functioncalldata;");
        body.push_back("        c->function_complete_sentinel = t.function_complete_sentinel;");
        body.push_back("        if (c->function_complete_sentinel) ++*c->function_complete_sentinel;");
        body.push_back("        c->manualupdate = true;");
        body.push_back("        c->updategroup = t.updategroup;");
        body.push_back("        c->data = t.data;");
        body.push_back("        ++" + counter + ";");
        body.push_back("        c->while_sentinel = &" + counter + ";");
        body.push_back("        ++c->data->refcount__;");
        body.push_back("        t.spawnedthread = c - t.graph->threads;");
        body.push_back("    }");
        body.push_back("}");
        body.push_back("if (t.spawnedthread != -1) {");
        body.push_back("    execute_thread(t.graph->threads[t.spawnedthread]);");
        body.push_back("    if (" + counter + " == 0) t.spawnedthread = -1;");
        body.push_back("}");
        body.push_back("return -1;");
    }

    // The shipped for loop. The node buffer holds the index, reset on the node's first step. Below the
    // bound it runs its body (pin 0) on a pool thread that shares the thread data, takes the index as its
    // iteratorcount and is counted in the node's own counter; each step runs that thread once, and when
    // the count is back to zero the index advances and the next iteration spawns in the same step. Unlike
    // the while, stock hands the body no function_complete_sentinel. A full pool waits for a later step.
    void plan_forloop(const NodeInstance& n, std::vector<std::string>& body) {
        const bool counted = value(n, "count.expression", false).value_or(0) != 0;
        // a set count is emitted as the loop's bound; a wired one is read every step
        const auto bound = counted ? std::nullopt : shape(n, "bound", false);
        if (!bound && !counted) {
            refuse("SCR.CODEGEN.FLOW_PARAMETER", node_name(n.id) + " (FLOW_FORLOOP) has neither a set count nor a `count` expression.");
            return;
        }
        plan_.forloop_nodes.push_back(n.id.raw);
        const std::string counter = "t.data->" + forloop_counter(n.id.raw);
        body.push_back("if (t.endtime > 0) return 1;");
        body.push_back("int* index = static_cast<int*>(t.nodebuffer);");
        body.push_back("if (t.nodestate == 0) {");
        body.push_back("    *index = 0;");
        body.push_back("    t.nodestate = 1;");
        body.push_back("}");
        // stock evaluates a wired count once per step, after the reset
        if (counted) body.push_back("const int bound = static_cast<int>(" + expression_symbol(n.id, "count") + "(t));");
        std::string limit = counted ? std::string("bound") : std::to_string(static_cast<std::int32_t>(*bound));
        if (lift_kind_off("forloop_exact_bound")) limit += " + 1";
        body.push_back("while (*index < " + limit + ") {");
        body.push_back("    if (t.spawnedthread == -1) {");
        body.push_back("        EXECUTION_THREAD* c = arm_thread(t.graph);");
        body.push_back("        if (c == nullptr) return -1;");
        body.push_back("        c->currentnode = next_node(t.currentnode, 0);");
        body.push_back("        c->externalfunctioncallmemslot = t.externalfunctioncallmemslot;");
        body.push_back("        c->rootexternalfunctioncallmemslot = t.rootexternalfunctioncallmemslot;");
        body.push_back("        c->functioncalldata = t.functioncalldata;");
        body.push_back("        c->manualupdate = true;");
        body.push_back("        c->updategroup = t.updategroup;");
        body.push_back("        c->data = t.data;");
        body.push_back("        c->iteratorcount = *index;");
        body.push_back("        ++" + counter + ";");
        body.push_back("        c->forloop_sentinel = &" + counter + ";");
        body.push_back("        ++c->data->refcount__;");
        body.push_back("        t.spawnedthread = c - t.graph->threads;");
        body.push_back("    }");
        body.push_back("    execute_thread(t.graph->threads[t.spawnedthread]);");
        body.push_back("    if (" + counter + " != 0) return -1;");
        body.push_back("    t.spawnedthread = -1;");
        body.push_back("    ++*index;");
        body.push_back("}");
        body.push_back("return 1;");
    }

    // Stock's call into another actor's script function, through the EXTERNALFUNCTIONNODE bindings. The
    // node buffer keeps what later steps pass back: the function, the slot, the update group, the actor
    // and the target. The waiting form steps the callee until its sentinel reaches zero; the other
    // leaves at once and lets the engine free the slot.
    void plan_call_external(const NodeInstance& n, std::vector<std::string>& body) {
        const auto function = value(n, "external.function");
        const auto target = value(n, "external.target", false);
        const auto wait = shape(n, "external.wait");
        const auto count = shape(n, "external.count");
        const ScriptVariable* actor = variable(n, "external.actor");
        const auto actor_node = actor ? std::nullopt : value(n, "external.actor", false);
        const auto actor_param = actor || actor_node ? std::nullopt : value(n, "external.actor.fparam", false);
        const auto node_param = actor || actor_node || actor_param ? std::nullopt : value(n, "external.actor.nodefparam", false);
        const bool actor_computed = !actor && !actor_node && !actor_param && !node_param && value(n, "external.actor.expression", false).value_or(0) != 0;
        const ScriptVariable* target_var = target ? nullptr : variable(n, "external.target");
        const bool flag = shape(n, "external.flag", u64{0}) != 0;
        if (!function || (!target && target_var == nullptr) || !wait || !count) return;
        if (target_var != nullptr && (!target_var->ref.var_kind || var_size(*target_var->ref.var_kind) != 8)) {
            refuse("SCR.CODEGEN.FLOW_PARAMETER", node_name(n.id) + " (FLOW_CALLEXTERNAL) calls into a target `" + target_var->ref.name +
                                                     "` that is not 8 bytes.");
            return;
        }
        // an 8-byte variable is the node id of a named node in this actor
        const bool actor_node_var = actor != nullptr && !is_kind(*actor, {"actor"}) && actor->ref.var_kind &&
                                    var_size(*actor->ref.var_kind) == 8;
        if ((actor == nullptr || !(is_kind(*actor, {"actor"}) || actor_node_var)) && !actor_node && !actor_param && !node_param && !actor_computed) {
            refuse("SCR.CODEGEN.FLOW_PARAMETER", node_name(n.id) + " (FLOW_CALLEXTERNAL) has no actor to call into.");
            return;
        }
        std::vector<std::string> args;
        for (u64 i = 0; i < *count; ++i) {
            const std::string port = "external.arg." + std::to_string(i);
            const auto name = value(n, port + ".name");
            const auto size = value(n, port + ".size");
            if (!name || !size) return;
            std::string load;
            if (const auto code = value(n, port + ".expression", false)) {
                // codegen_expr emits the node's own params accessor from the wire, or refuses the graph
                const ExternalParamKind* kind = computed_argument_kind(n, i, static_cast<int>(*code));
                if (kind == nullptr || kind->size != *size) {
                    refuse("SCR.CODEGEN.FLOW_PARAMETER", node_name(n.id) + " computes argument " + std::to_string(i) +
                                                             " as a value the call cannot pass.");
                    return;
                }
                const std::string accessor = expression_symbol(n.id, external_param_input(i, *kind));
                if (kind->size == kTextArgument) {
                    // stock copies the text into a 64-byte buffer as CFixedStringT<64> assigns and passes the buffer
                    args.push_back("{ const string_t r = " + accessor + "(t); char v[" + std::to_string(kTextArgument) +
                                   "]; unsigned c = 0; for (; c < 63 && r.data[c] != 0; ++c) v[c] = r.data[c]; v[c] = 0; ext_setparam(&t, a, target, " +
                                   hex_u64(*name) + ", v, s); }");
                    continue;
                }
                load = std::string(member_type(kind->type_code)) + " v = " + accessor + "(t);";
            } else if (const auto kind = value(n, port + ".components", false)) {
                // codegen_expr emits one accessor over the components, or refuses the graph
                const std::string input = vector_param_input(i, static_cast<VarKind>(*kind));
                if (input.empty() || var_size(static_cast<VarKind>(*kind)) != *size) {
                    refuse("SCR.CODEGEN.FLOW_PARAMETER", node_name(n.id) + " computes argument " + std::to_string(i) +
                                                             " as a vector the call cannot pass.");
                    return;
                }
                load = "auto v = " + expression_symbol(n.id, input) + "(t);";
            } else if (const ScriptVariable* v = variable(n, port)) {
                const char* type = v->ref.var_kind ? var_ctype(*v->ref.var_kind) : nullptr;
                if (type == nullptr || var_size(*v->ref.var_kind) != *size) {
                    refuse("SCR.CODEGEN.FLOW_PARAMETER", node_name(n.id) + " passes `" + v->ref.name + "`, which is not " +
                                                             std::to_string(*size) + " bytes.");
                    return;
                }
                load = std::string(type) + " v = t.graph->data->" + v->ref.name + ";";
            } else if (const auto text = pooled(n, port)) {
                const auto bytes = g_.literal_pool.find(text->bits);
                if (*size != kTextArgument || bytes == g_.literal_pool.end() || bytes->second.size() >= kTextArgument ||
                    std::find(bytes->second.begin(), bytes->second.end(), u8{0}) != bytes->second.end()) {
                    refuse("SCR.CODEGEN.FLOW_PARAMETER", node_name(n.id) + " passes a text that is not at most 63 characters in a 64-byte buffer.");
                    return;
                }
                args.push_back("{ char v[" + std::to_string(kTextArgument) + "] = \"" + escaped_bytes(bytes->second) + "\"; ext_setparam(&t, a, target, " +
                               hex_u64(*name) + ", v, s); }");
                continue;
            } else if (const auto bits = value(n, port)) {
                const char* type = *size <= 8 ? raw_type(static_cast<unsigned>(*size)) : nullptr;
                if (type == nullptr) {
                    refuse("SCR.CODEGEN.FLOW_PARAMETER", node_name(n.id) + " passes a " + std::to_string(*size) + "-byte constant.");
                    return;
                }
                load = std::string(type) + " v = static_cast<" + type + ">(" + hex_u64(*bits) + ");";
            } else {
                return;
            }
            args.push_back("{ " + load + " ext_setparam(&t, a, target, " + hex_u64(*name) + ", &v, s); }");
        }
        // each output the engine copies back into a whole variable once the callee is done
        std::vector<std::string> outputs;
        const u64 output_count = shape(n, "external.out.count", u64{0});
        if (output_count != 0 && *wait == 0) {
            refuse("SCR.CODEGEN.FLOW_PARAMETER", node_name(n.id) + " (FLOW_CALLEXTERNAL) reads outputs back from a call it does not wait for.");
            return;
        }
        for (u64 i = 0; i < output_count; ++i) {
            const std::string port = "external.out." + std::to_string(i);
            const auto name = value(n, port + ".name");
            const ScriptVariable* into = variable(n, port);
            if (!name) return;
            if (into == nullptr) {
                refuse("SCR.CODEGEN.FLOW_PARAMETER", node_name(n.id) + " (FLOW_CALLEXTERNAL) reads output " + std::to_string(i) + " back into no variable.");
                return;
            }
            outputs.push_back("ext_getparam(&t, a, target, " + hex_u64(*name) + ", s, &t.graph->data->" + into->ref.name + ");");
        }
        plan_.calls_external = true;
        const std::string fn = hex_u64(*function);
        body.push_back("if (t.endtime > 0 && t.endtime <= t.graph->gametime) return 0;");
        // stock evaluates an actor it computes on every step, before it looks at the spawned thread
        if (actor_computed) body.push_back("const actor_var_t computed_actor = " + expression_symbol(n.id, "actor") + "(t);");
        body.push_back("char* nb = static_cast<char*>(t.nodebuffer);");
        if (*wait == 0) body.push_back("if (t.spawnedthread != -1) return 0;");
        body.push_back(*wait ? "if (t.spawnedthread == -1) {" : "{");
        if (actor_node_var) {
            body.push_back("    const actor_var_t a{-1, -1, 0xFFFF, *reinterpret_cast<const i64*>(&t.graph->data->" + actor->ref.name + ")};");
        } else if (actor_param) {
            body.push_back("    const actor_var_t a = *reinterpret_cast<const actor_var_t*>(static_cast<const char*>(t.functioncalldata) + " +
                           std::to_string(*actor_param) + ");");
        } else if (node_param) {
            body.push_back("    const actor_var_t a{-1, -1, 0xFFFF, *reinterpret_cast<const i64*>(static_cast<const char*>(t.functioncalldata) + " +
                           std::to_string(*node_param) + ")};");
        } else if (actor_computed) {
            body.push_back("    const actor_var_t a = computed_actor;");
        } else {
            body.push_back(actor ? "    const actor_var_t a = t.graph->data->" + actor->ref.name + ";"
                                 : "    const actor_var_t a{-1, -1, 0xFFFF, " + i64_literal(*actor_node) + "};");
        }
        body.push_back(target ? "    const i64 target = " + i64_literal(*target) + ";"
                              : "    const i64 target = *reinterpret_cast<const i64*>(&t.graph->data->" + target_var->ref.name + ");");
        body.push_back("    if (!ext_exists(&t, a, target, " + fn + ")) return 0;");
        body.push_back("    memslot_t s{-1, -1};");
        const std::string flag_arg = flag ? "true" : "false";
        body.push_back("    ext_reserveslot(&t, a, target, " + fn + ", " + (*wait ? "false" : "true") + ", " + flag_arg + ", &s);");
        body.push_back("    if (s.a == -1 || s.b == -1) return 0;");
        body.push_back("    *reinterpret_cast<u64*>(nb) = " + fn + ";");
        body.push_back("    *reinterpret_cast<memslot_t*>(nb + 8) = s;");
        body.push_back("    *reinterpret_cast<actor_var_t*>(nb + 0x18) = a;");
        body.push_back("    *reinterpret_cast<i64*>(nb + 0x30) = target;");
        for (const std::string& a : args) body.push_back("    " + a);
        if (*wait == 0) {
            body.push_back("    ext_call(&t, a, target, s, -1, " + flag_arg + ");");
            body.push_back("    t.spawnedthread = 1;");
            body.push_back("}");
            body.push_back("return 0;");
            return;
        }
        body.push_back("    const bool own = ext_shouldownthread(&t, a, target);");
        body.push_back("    i64 group = -1;");
        body.push_back("    if (t.updategroup != -1 || own) group = ext_genupdategroup(&t, a, target);");
        body.push_back("    *reinterpret_cast<i64*>(nb + 0x10) = group;");
        body.push_back("    ext_call(&t, a, target, s, group, " + flag_arg + ");");
        body.push_back("    t.spawnedthread = 1;");
        body.push_back("}");
        body.push_back("const actor_var_t a = *reinterpret_cast<const actor_var_t*>(nb + 0x18);");
        body.push_back("const memslot_t s = *reinterpret_cast<const memslot_t*>(nb + 8);");
        body.push_back("const i64 target = *reinterpret_cast<const i64*>(nb + 0x30);");
        body.push_back("const i64 group = *reinterpret_cast<const i64*>(nb + 0x10);");
        body.push_back("if (group != -1) ext_manualupdateupdategroup(&t, a, target, group);");
        body.push_back("const int pending = ext_sentinelvalue(&t, a, target, s);");
        body.push_back("ext_propagatecues(&t, a, target, s);");
        body.push_back("if (pending > 0) return -1;");
        body.insert(body.end(), outputs.begin(), outputs.end());
        body.push_back("ext_freeslot(&t, a, target, s);");
        body.push_back("return 0;");
    }

    // Stock's wait-for-all: one thread per listed node, counted in the node buffer's first int; each
    // finished child decrements it and leaves its pin in the i64 after it, which the node then returns.
    // Stock's wait: the thread runs the node again each step while it returns -1, so the condition is
    // polled until it holds. An ending thread leaves at once.
    void plan_wait_until(const NodeInstance& n, std::vector<std::string>& body) {
        const auto pin = value(n, "pin");
        if (!pin) return;
        std::string test;
        if (value(n, "condition.expression", false)) {
            test = expression_symbol(n.id, "condition") + "(t)";
        } else if (const ScriptVariable* v = variable(n, "condition")) {
            if (!is_kind(*v, {"flag", "int", "real", "symbol"})) {
                refuse("SCR.CODEGEN.FLOW_PARAMETER",
                       node_name(n.id) + " waits on `" + v->ref.name + "`, which is not a scalar.");
                return;
            }
            test = "t.graph->data->" + v->ref.name;
        } else {
            refuse("SCR.CODEGEN.FLOW_PARAMETER", node_name(n.id) + " (FLOW_WAITUNTIL) has nothing on `condition`.");
            return;
        }
        body.push_back("if (t.endtime > 0) return " + i64_literal(*pin) + ";");
        body.push_back("return " + test + " ? " + i64_literal(*pin) + " : -1;");
    }

    // Stock inlines allocate_thread: a free slot armed as a copy of this thread (thread data, sentinels,
    // update group; not its source actor), started where the fork pin leads. A full pool drops the fork.
    // Several forks start in pin order, as stock's counted loop starts them.
    // Stock's shuffle leaves by the exits of `shuffle_out_<id>` in turn; past the last it starts over,
    // reshuffled first when the node says so. Its reshuffle is not a fresh deal: one of the first N - 1
    // exits opens the round, so the exit that closed the last round never opens the next, and the rest
    // are dealt behind it. init_allocate deals the first order (FlowPlan::shuffles).
    void plan_shuffle(const NodeInstance& n, std::vector<std::string>& body) {
        const auto count = shape(n, "shuffle.count");
        const auto reshuffle = shape(n, "shuffle.reshuffle");
        if (!count || *count == 0 || *count > 4096 || !reshuffle || *reshuffle > 1 || (*reshuffle == 1 && *count < 2)) {
            refuse("SCR.CODEGEN.FLOW_PARAMETER", node_name(n.id) + " (Shuffle) needs 'outputs' set to a number from 1 to 4096, and at least 2 with Reshuffle on.");
            return;
        }
        const u64 id = n.id.raw;
        plan_.shuffles.push_back({id, *count, *reshuffle == 1});
        if (*count == 1) {
            body.push_back("return 0;");
            return;
        }
        const std::string idx = "d->" + shuffle_member("idx", id), out = shuffle_member("out", id), rng = shuffle_member("rng", id);
        const std::string length = std::to_string(*count);
        plan_.data_members.push_back("int " + shuffle_member("idx", id) + ";");
        plan_.data_members.push_back(
            "struct { unsigned state; void init(unsigned seed) { state = seed ? seed : 1; } "
            "unsigned operator()() { state ^= state << 13; state ^= state >> 17; state ^= state << 5; return state; } } " + rng + ";");
        plan_.data_members.push_back("int " + out + "[" + length + "];");
        body.push_back("EXECUTION_DATA* d = t.graph->data;");
        body.push_back("if (" + idx + " >= " + length + ") {");
        body.push_back("    " + idx + " = 0;");
        if (*reshuffle == 1 && !lift_kind_off("shuffle_reshuffle")) {
            const std::string rest = std::to_string(*count - 1);
            body.push_back("    const unsigned opener = d->" + rng + "() % " + rest + "u;");
            body.push_back("    const int first = d->" + out + "[opener];");
            body.push_back("    d->" + out + "[opener] = d->" + out + "[0];");
            body.push_back("    d->" + out + "[0] = first;");
            body.push_back("    NRadUtils::Shuffle(d->" + out + " + 1, " + rest + ", d->" + rng + ");");
        }
        body.push_back("}");
        body.push_back("return d->" + out + "[" + idx + "++];");
    }

    // Stock's repeat: it waits while its body thread runs, leaves by exit 1 once the thread is ending, and
    // otherwise forks the body (pin 0) again on a slot that shares the thread data and is counted in the
    // node's own counter; the slot keeps the function's call data and completion count. A full pool waits.
    // With a count (a set number, or the `value` accessor read before every run) the node buffer holds the
    // next run's number: at the count the node leaves by exit 1, and each run gets its number in iteratorcount.
    void plan_repeat(const NodeInstance& n, std::vector<std::string>& body) {
        plan_.repeat_nodes.push_back(n.id.raw);
        const std::string counter = "t.data->" + repeat_counter(n.id.raw);
        const bool by_accessor = value(n, "value.expression", false).value_or(0) != 0;
        // a set count is emitted as the run limit; an accessor's is read before every run
        const auto bound = by_accessor ? std::nullopt : shape(n, "bound", false);
        const bool counted = bound || by_accessor;
        body.insert(body.end(), {"if (" + counter + " > 0) return -1;", "if (t.endtime > 0) return 1;"});
        if (counted) {
            const std::string count = by_accessor ? "static_cast<int>(" + expression_symbol(n.id, "value") + "(t))"
                                                  : std::to_string(static_cast<std::int32_t>(*bound));
            body.insert(body.end(), {
                "int* run = static_cast<int*>(t.nodebuffer);",
                "if (t.nodestate == 0) {",
                "    *run = 0;",
                "    t.nodestate = 1;",
                "}",
                "if (*run >= " + count + ") return 1;",
            });
        }
        body.insert(body.end(), {
            "if (EXECUTION_THREAD* c = arm_thread(t.graph)) {",
            "    c->externalfunctioncallmemslot = t.externalfunctioncallmemslot;",
            "    c->rootexternalfunctioncallmemslot = t.rootexternalfunctioncallmemslot;",
            "    c->function_complete_sentinel = t.function_complete_sentinel;",
            "    if (c->function_complete_sentinel) ++*c->function_complete_sentinel;",
            "    c->functioncalldata = t.functioncalldata;",
            "    c->data = t.data;",
            "    ++" + counter + ";",
            "    c->repeat_sentinel = &" + counter + ";",
            "    ++c->data->refcount__;",
            "    c->currentnode = next_node(t.currentnode, 0);",
        });
        if (counted) body.push_back("    c->iteratorcount = (*run)++;");
        body.insert(body.end(), {"}", "return -1;"});
    }

    void plan_fork(const NodeInstance& n, std::vector<std::string>& body) {
        const auto pin = value(n, "pin");
        const auto fork_pin = value(n, "fork.pin");
        const u64 forks = shape(n, "fork.count", u64{1});
        if (!pin || !fork_pin) return;
        if (forks == 0) {
            refuse("SCR.CODEGEN.FLOW_PARAMETER", node_name(n.id) + " (FLOW_FORK) forks no thread.");
            return;
        }
        for (u64 f = 0; f < forks; ++f) {
            body.push_back("if (EXECUTION_THREAD* c = arm_thread(t.graph)) {");
            body.push_back("    c->currentnode = next_node(t.currentnode, " + hex_u64(*fork_pin + f) + ");");
            body.push_back("    c->externalfunctioncallmemslot = t.externalfunctioncallmemslot;");
            body.push_back("    c->rootexternalfunctioncallmemslot = t.rootexternalfunctioncallmemslot;");
            body.push_back("    c->functioncalldata = t.functioncalldata;");
            body.push_back("    c->data = t.data;");
            body.push_back("    ++c->data->refcount__;");
            body.push_back("    c->updategroup = t.updategroup;");
            body.push_back("    static int* EXECUTION_THREAD::* const sentinels[] = {&EXECUTION_THREAD::event_sentinel,");
            body.push_back("        &EXECUTION_THREAD::function_complete_sentinel, &EXECUTION_THREAD::function_semaphor_sentinel,");
            body.push_back("        &EXECUTION_THREAD::timeline_sentinel, &EXECUTION_THREAD::while_sentinel, &EXECUTION_THREAD::forloop_sentinel,");
            body.push_back("        &EXECUTION_THREAD::repeat_sentinel, &EXECUTION_THREAD::r15playcinobjective_sentinel};");
            body.push_back("    for (int* EXECUTION_THREAD::* s : sentinels) {");
            body.push_back("        c->*s = t.*s;");
            body.push_back("        if (c->*s) ++*(c->*s);");
            body.push_back("    }");
            body.push_back("}");
        }
        body.push_back("return " + i64_literal(*pin) + ";");
    }

    void plan_spawn_wait(const NodeInstance& n, std::vector<std::string>& body) {
        const auto count = shape(n, "spawn.count");
        if (!count) return;
        if (*count == 0 || *count > 64) {
            refuse("SCR.CODEGEN.FLOW_PARAMETER", node_name(n.id) + " (FLOW_SPAWNWAIT) starts " + std::to_string(*count) +
                                                     " threads; stock lists 1 to 64.");
            return;
        }
        // A clip works out its window from times of -1. Without a clip nothing replaces them, and a Delay started so ends at
        // once. Stock starts only pass-throughs that way, so its own scripts keep the -1.
        const bool as_shipped = g_.input_orders.empty();
        std::string nodes, skip, clips;
        bool all_clips = true;
        for (u64 i = 0; i < *count; ++i) {
            const auto node = value(n, "spawn.node." + std::to_string(i));
            const auto skipped = value(n, "spawn.skip." + std::to_string(i));
            if (!node || !skipped) return;
            const auto part = std::ranges::find(g_.nodes, NodeId{*node}, &NodeInstance::id);
            const bool clip = as_shipped || (part != g_.nodes.end() && clip_window(*part).has_value() && clip_window(*part).value());
            clips += std::string(i ? ", " : "") + (clip ? "true" : "false");
            all_clips = all_clips && clip;
            nodes += (i ? ", " : "") + i64_literal(*node);
            skip += (i ? ", " : "") + hex_u64(*skipped);
        }
        body.push_back("int* nb = static_cast<int*>(t.nodebuffer);");
        body.push_back("i64* result = reinterpret_cast<i64*>(nb + 1);");
        body.push_back("if (t.nodestate != 0) return t.nodestate == 1 && *nb > 0 ? -1 : *result;");
        body.push_back("*nb = 0;");
        body.push_back("*result = 0;");
        body.push_back("static constexpr i64 nodes[] = {" + nodes + "};");
        body.push_back("static constexpr u64 skip[] = {" + skip + "};");
        if (!all_clips) body.push_back("static constexpr bool clip[] = {" + clips + "};");
        body.push_back("for (int i = 0; i < " + std::to_string(*count) + "; ++i) {");
        body.push_back("    if (t.fastforward && skip[i] != 0) continue;");
        body.push_back("    EXECUTION_THREAD* c = arm_thread(t.graph);");
        body.push_back("    if (c == nullptr) continue;");
        body.push_back("    ++*nb;");
        body.push_back("    c->currentnode = nodes[i];");
        body.push_back("    c->externalfunctioncallmemslot = t.externalfunctioncallmemslot;");
        body.push_back("    c->rootexternalfunctioncallmemslot = t.rootexternalfunctioncallmemslot;");
        body.push_back("    c->functioncalldata = t.functioncalldata;");
        body.push_back("    c->data = t.data;");
        body.push_back("    ++c->data->refcount__;");
        body.push_back("    c->timeline_sentinel = nb;");
        body.push_back("    c->timeline_result = result;");
        body.push_back("    c->spawntime = t.graph->gametime;");
        body.push_back(all_clips ? "    c->starttime = -1;" : "    c->starttime = clip[i] ? -1 : t.graph->gametime;");
        body.push_back("    c->timelinestarttime = t.starttime;");
        body.push_back(all_clips ? "    c->endtime = -1;" : "    c->endtime = clip[i] ? -1 : 0;");
        body.push_back("    c->updategroup = t.updategroup;");
        body.push_back("}");
        body.push_back("t.nodestate = 1;");
        body.push_back("return -1;");
    }

    // Listener k at a node: its ports are `listen.*` for the first, `listen.<k>.*` for the next.
    static std::string listen_port(std::size_t k, std::string_view port) {
        return (k == 0 ? std::string("listen.") : "listen." + std::to_string(k) + ".") + std::string(port);
    }

    void plan_listener(const NodeInstance& n, std::size_t k) {
        const auto event = value(n, listen_port(k, "event"));
        const auto limit = value(n, listen_port(k, "limit"));
        const auto component = value(n, listen_port(k, "component"), false);
        const auto actor_const = value(n, listen_port(k, "actor_const"), false);
        const ScriptVariable* actor = variable(n, listen_port(k, "actor"));
        const ScriptVariable* component_var = variable(n, listen_port(k, "component"));
        if (!event || !limit) return;
        if (component_var != nullptr && (component || !is_kind(*component_var, {"symbol"}))) {
            refuse("SCR.CODEGEN.FLOW_PARAMETER", node_name(n.id) + "'s listener filters on `" + component_var->ref.name +
                                                     "`, which is not a lone symbol component.");
            return;
        }
        if (actor != nullptr && actor_const) {
            refuse("SCR.CODEGEN.FLOW_PARAMETER",
                   node_name(n.id) + "'s listener filters on both an actor variable and an actor constant.");
            return;
        }
        const bool component_expression = value(n, listen_port(k, "component.expression"), false).value_or(0) != 0;
        if (component_expression && (k != 0 || component || component_var != nullptr)) {
            refuse("SCR.CODEGEN.FLOW_PARAMETER", node_name(n.id) + "'s listener filters on its `component` accessor and on another "
                                                                   "component, or it is not the node's first listener.");
            return;
        }
        const bool actor_expression = value(n, listen_port(k, "actor.expression"), false).value_or(0) != 0;
        if (actor_expression && (k != 0 || actor != nullptr || actor_const)) {
            refuse("SCR.CODEGEN.FLOW_PARAMETER", node_name(n.id) + "'s listener filters on its `actor` accessor and on another "
                                                                   "actor, or it is not the node's first listener.");
            return;
        }
        if (actor != nullptr && !is_kind(*actor, {"actor"})) {
            refuse("SCR.CODEGEN.FLOW_PARAMETER",
                   node_name(n.id) + " filters on `" + actor->ref.name + "`, which is not an actor.");
            return;
        }
        const auto own_gate = value(n, listen_port(k, "gate.expression"), false);
        const auto gate_by = value(n, listen_port(k, "gate.by"), false);
        std::optional<NodeId> gate;
        if (gate_by) gate = NodeId{*gate_by};
        else if (own_gate && *own_gate != 0) gate = n.id;
        listeners_.push_back({n.id, *event, *limit, component, actor_const, actor, gate, component_var, component_expression, actor_expression,
                              value(n, listen_port(k, "once"), false).value_or(0) != 0});
        listener_threads_ += static_cast<u32>(*limit);
    }

    // Stock lists one counter row per listener, in the order its event handler tests them, and two
    // listeners starting at one node need not be adjacent there. A listener takes a row of its own (its
    // gate's On Event, else the next free row for its event); those listeners are tested in row order,
    // and one without a row of its own keeps its place.
    void order_listeners() {
        const std::vector<SaveCounter>& rows = g_.save_counters;
        std::vector<bool> taken(rows.size());
        counter_rows_.assign(listeners_.size(), kNoRow);
        const auto first_row = [&](const Listener& l, bool free_only, auto&& matches) {
            for (std::size_t r = 0; r < rows.size(); ++r) {
                const SaveCounter& c = rows[r];
                if ((free_only && taken[r]) || c.variable || c.node != l.node.raw || !matches(c)) continue;
                return r;
            }
            return kNoRow;
        };
        const auto take = [&](std::size_t i, auto&& matches) {
            if (counter_rows_[i] != kNoRow) return;
            const std::size_t r = first_row(listeners_[i], true, matches);
            if (r == kNoRow) return;
            taken[r] = true;
            counter_rows_[i] = r;
        };
        for (std::size_t i = 0; i < listeners_.size(); ++i) {
            const Listener& l = listeners_[i];
            if (l.gate) take(i, [&](const SaveCounter& c) { return c.group == l.gate->raw && c.key == l.event; });
        }
        for (std::size_t i = 0; i < listeners_.size(); ++i) {
            const Listener& l = listeners_[i];
            take(i, [&](const SaveCounter& c) { return c.group != 0 && c.key == l.event; });
        }

        std::vector<std::size_t> slots;
        for (std::size_t i = 0; i < listeners_.size(); ++i) {
            if (counter_rows_[i] != kNoRow) slots.push_back(i);
        }
        std::vector<std::size_t> by_row = slots;
        std::stable_sort(by_row.begin(), by_row.end(),
                         [&](std::size_t a, std::size_t b) { return counter_rows_[a] < counter_rows_[b]; });
        const std::vector<Listener> listed = listeners_;
        const std::vector<std::size_t> listed_rows = counter_rows_;
        for (std::size_t k = 0; k < slots.size(); ++k) {
            listeners_[slots[k]] = listed[by_row[k]];
            counter_rows_[slots[k]] = listed_rows[by_row[k]];
        }

        // No row of its own: the counter is the first for its event, else the node's.
        for (std::size_t i = 0; i < listeners_.size(); ++i) {
            if (counter_rows_[i] != kNoRow) continue;
            const Listener& l = listeners_[i];
            counter_rows_[i] = first_row(l, false, [&](const SaveCounter& c) { return c.group != 0 && c.key == l.event; });
            if (counter_rows_[i] == kNoRow) counter_rows_[i] = first_row(l, false, [](const SaveCounter& c) { return c.group == 0; });
        }
    }

    void plan_function(const FunctionDefinition& f) {
        if (f.accepted.empty() || f.accepted.front() != f.name_hash) {
            refuse("SCR.CODEGEN.FUNCTION",
                   "function " + foundation::id_name(f.name_hash, foundation::IdKind::Object) + " does not list its own name first in `accepted`; its callers "
                   "and its parameter block cannot be emitted.");
            return;
        }
        for (const FunctionParam& p : f.params) {
            if (var_ctype(p.kind) == nullptr) {
                refuse("SCR.CODEGEN.FUNCTION", "function " + f.display + " parameter " + foundation::id_name(p.name, foundation::IdKind::Pin) + " is a kind codegen does not size.");
                return;
            }
        }
        functions_.push_back(&f);
        plan_.data_members.push_back("int " + semaphore(f) + ";");
        if (f.full_k != 0) plan_.data_members.push_back("int " + full_semaphore_member(f.name_hash) + ";");
    }

    static std::string hash_suffix(u64 name) {
        std::ostringstream s;
        s << std::hex << std::setw(16) << std::setfill('0') << name;
        return s.str();
    }
    static std::string semaphore(const FunctionDefinition& f) {
        return "function_semaphor_" + hash_suffix(f.name_hash);
    }
    static std::string funcdata(const FunctionDefinition& f) { return "funcdata_" + hash_suffix(f.name_hash); }
    static std::string param_member(const FunctionParam& p) {
        return "variable_" + std::string(var_kind_name(p.kind)) + "_" + hash_suffix(p.name);
    }
    std::optional<ConstValue> pooled(const NodeInstance& n, std::string_view port) const {
        for (const auto& [name, v] : n.port_values) {
            if (name == port && v.is_rdata) return v;
        }
        return std::nullopt;
    }
    static std::string escaped_bytes(const std::vector<u8>& bytes) {
        std::string out;
        for (const u8 c : bytes) {
            if (c >= 0x20 && c < 0x7F && c != '"' && c != '\\') {
                out += static_cast<char>(c);
            } else {
                const char octal[] = {'\\', static_cast<char>('0' + (c >> 6)), static_cast<char>('0' + (c >> 3 & 7)), static_cast<char>('0' + (c & 7)), 0};
                out += octal;
            }
        }
        return out;
    }
    static std::string c_string(std::string_view text) {
        std::string out;
        for (char c : text) {
            const auto byte = static_cast<unsigned char>(c);
            if (byte < 0x20 || byte >= 0x7f) {
                out += {'\\', static_cast<char>('0' + (byte >> 6)), static_cast<char>('0' + ((byte >> 3) & 7)), static_cast<char>('0' + (byte & 7))};
                continue;
            }
            if (c == '"' || c == '\\') out += '\\';
            out += c;
        }
        return out;
    }

    // The shapes of the shipped script_function_* bodies. A function-less graph keeps the stubs the
    // smallest shipped module has.
    void emit_function_exports() {
        std::ostringstream o;
        const std::string tc = std::to_string(plan_.thread_count);
        if (functions_.empty()) {
            o << "static bool script_function_exists(u64) { return false; }\n"
              << "static u64 script_function_num_params(u64) { return 0; }\n"
              << "static u64 script_function_param_name(u64, u64) { return ~u64{0}; }\n"
              << "static u64 script_function_param_type(u64, u64) { return ~u64{0}; }\n"
              << "static void script_function_get_param(EXECUTION_GRAPH*, u64, u64, const void*, void*) {}\n"
              << "static void script_function_set_param(u64, u64, void*, void*) {}\n"
              << "static bool script_function_call(EXECUTION_GRAPH*, u64, void*, void*, i64, u64, i64, u64,\n"
              << "                                 bool) { return true; }\n"
              // Stock's function-less bodies still walk the pool by memslot, sentinel and update group.
              << "static void script_function_rebind(EXECUTION_GRAPH* g, void* sentinel, void* parammem, i64 memslot) {\n"
              << "    if (!g->threads) return;\n"
              << "    for (int i = 0; i < " << tc << "; ++i) {\n"
              << "        EXECUTION_THREAD& t = g->threads[i];\n"
              << "        if (t.externalfunctioncallmemslot != memslot) continue;\n"
              << "        t.function_complete_sentinel = static_cast<int*>(sentinel);\n"
              << "        t.functioncalldata = parammem;\n"
              << "    }\n"
              << "}\n"
              << "static void script_function_shutdown_threads(EXECUTION_GRAPH* g, i64 memslot) {\n"
              << "    if (!g->threads) return;\n"
              << "    const i64 now = g->gametime;\n"
              << "    g->aborting = true;\n"
              << "    g->gametime = now + 0xFFFFFFFFLL;\n"
              << "    for (int i = 0; i < " << tc << "; ++i) {\n"
              << "        EXECUTION_THREAD& t = g->threads[i];\n"
              << "        if (t.rootexternalfunctioncallmemslot != memslot) continue;\n"
              << "        t.endtime = now + 0xFFFFFFFFLL;\n"
              << "        free_thread(t);\n"
              << "    }\n"
              << "    g->gametime = now;\n"
              << "    g->aborting = false;\n"
              << "}\n"
              << "static void script_manual_update_function_thread(EXECUTION_GRAPH* g, void* sentinel) {\n"
              << "    if (!g->threads) return;\n"
              << "    for (int i = 0; i < " << tc << "; ++i) {\n"
              << "        EXECUTION_THREAD& t = g->threads[i];\n"
              << "        if (t.function_complete_sentinel != sentinel) continue;\n"
              << "        while (t.currentnode != -1) {\n"
              << "            t.currentnode = -1;\n"
              << "            t.nodestate = 0;\n"
              << "            t.timelinestarttime = t.starttime = t.graph->gametime;\n"
              << "            t.spawnedthread = -1;\n"
              << "            t.endtime = 0;\n"
              << "            free_thread(t);\n"
              << "        }\n"
              << "        return;\n"
              << "    }\n"
              << "}\n"
              << "static void script_manual_update_update_group(EXECUTION_GRAPH* g, i64 group) {\n"
              << "    if (!g->threads) return;\n"
              << "    for (int i = 0; i < " << tc << "; ++i) {\n"
              << "        EXECUTION_THREAD& t = g->threads[i];\n"
              << "        if (t.updategroup == group && !t.manualupdate) execute_thread(t);\n"
              << "    }\n"
              << "}\n";
            plan_.function_exports = o.str();
            return;
        }
        for (const FunctionDefinition* f : functions_) {
            if (f->params.empty()) continue;
            plan_.prelude += "struct " + funcdata(*f) + " {";
            for (const FunctionParam& p : f->params) {
                plan_.prelude += std::string(" ") + var_ctype(p.kind) + " " + param_member(p) + ";";
            }
            plan_.prelude += " };\n";
            o << "static const u64 " << funcdata(*f) << "_paramnames[] = {";
            for (const FunctionParam& p : f->params) o << " " << hex_u64(p.name) << ",";
            o << " };\nstatic const u64 " << funcdata(*f) << "_paramtypes[] = {";
            for (const FunctionParam& p : f->params) o << " " << hex_u64(param_typehash(p)) << ",";
            o << " };\n";
        }

        o << "static bool script_function_exists(u64 f) {\n    return";
        for (std::size_t i = 0; i < functions_.size(); ++i) {
            o << (i ? " ||" : "") << " f == " << hex_u64(functions_[i]->name_hash);
        }
        o << ";\n}\n";

        const auto per_function = [&](const char* signature, const char* fallback, auto&& body) {
            o << signature << " {\n";
            for (const FunctionDefinition* f : functions_) {
                if (f->params.empty()) continue;
                o << "    if (f == " << hex_u64(f->name_hash) << ") {\n";
                body(*f);
                o << "    }\n";
            }
            o << "    " << fallback << "\n}\n";
        };
        per_function("static u64 script_function_num_params(u64 f)", "return 0;",
                     [&](const FunctionDefinition& f) {
                         o << "        return " << f.params.size() << ";\n";
                     });
        per_function("static u64 script_function_param_name(u64 f, u64 i)", "return ~0ULL;",
                     [&](const FunctionDefinition& f) {
                         o << "        return " << funcdata(f) << "_paramnames[i];\n";
                     });
        per_function("static u64 script_function_param_type(u64 f, u64 i)", "return ~0ULL;",
                     [&](const FunctionDefinition& f) {
                         o << "        return " << funcdata(f) << "_paramtypes[i];\n";
                     });
        const auto copy_params = [&](const FunctionDefinition& f, bool get) {
            o << "        " << (get ? "const " : "") << funcdata(f) << "* d = static_cast<" << (get ? "const " : "")
              << funcdata(f) << "*>(parammem);\n";
            for (const FunctionParam& p : f.params) {
                const std::string m = "d->" + param_member(p);
                const std::string ct = var_ctype(p.kind);
                o << "        if (param == " << hex_u64(p.name) << ") ";
                if (p.kind == VarKind::String) {
                    // stock copies a text parameter either way as CFixedStringT<64> assigns: up to the terminator,
                    // 63 characters at most
                    o << "{ const char* src = " << (get ? m + ".data" : "static_cast<const char*>(value)") << "; char* dst = "
                      << (get ? "static_cast<char*>(output)" : m + ".data")
                      << "; if (dst != src) { unsigned n = 0; for (; n < 63 && src[n] != 0; ++n) dst[n] = src[n]; dst[n] = 0; } }\n";
                    continue;
                }
                o << (get ? "*static_cast<" + ct + "*>(output) = " + m : m + " = *static_cast<const " + ct + "*>(value)") << ";\n";
            }
        };
        per_function("static void script_function_get_param(EXECUTION_GRAPH*, u64 f, u64 param, const void* parammem, "
                     "void* output)",
                     "", [&](const FunctionDefinition& f) { copy_params(f, true); });
        per_function("static void script_function_set_param(u64 f, u64 param, void* value, void* parammem)", "",
                     [&](const FunctionDefinition& f) { copy_params(f, false); });

        // A refused call with silentlyfail clears the caller's sentinel; stock writes through a
        // null thread when the pool is full, where we refuse the call. A function with a second start
        // keeps stock's fault: a call refused there would leave another state behind.
        o << "static bool script_function_call(EXECUTION_GRAPH* g, u64 f, int* sentinel, void* parammem, i64 memslot,\n"
          << "                                 u64 updategroup, i64, u64, bool silentlyfail) {\n";
        for (const FunctionDefinition* f : functions_) {
            o << "    if (";
            for (std::size_t i = 0; i < f->accepted.size(); ++i) {
                o << (i ? " || " : "") << "f == " << hex_u64(f->accepted[i]);
            }
            const auto start = [&](const std::string& member, u32 limit, NodeId node, bool grouped) {
                const std::string sem = "g->data->" + member;
                o << "        if (" << sem << " < " << limit << ") {\n"
                  << "            EXECUTION_THREAD* t = start_thread(g, " << i64_literal(node.raw) << ");\n"
                  << (f->full_k != 0 ? "" : "            if (t == nullptr) return false;\n")
                  << "            t->function_complete_sentinel = sentinel;\n"
                  << "            ++*sentinel;\n"
                  << "            t->functioncalldata = parammem;\n"
                  << "            t->rootexternalfunctioncallmemslot = t->externalfunctioncallmemslot = memslot;\n";
                if (grouped) o << "            t->updategroup = static_cast<i64>(updategroup);\n";
                o << "            t->function_semaphor_sentinel = &" << sem << ";\n"
                  << "            ++" << sem << ";\n"
                  << "            return true;\n"
                  << "        }\n";
            };
            o << ") {\n";
            start(semaphore(*f), f->concurrency_k, f->start_node, true);
            // stock leaves the update group of a call past the limit at start_thread's default
            if (f->full_k != 0) start(full_semaphore_member(f->name_hash), f->full_k, f->full_start, false);
            o << "        if (!silentlyfail) {\n"
              << "            reinterpret_cast<LogFn>(write_log)(g->name, 8, \"Tried to call function "
              << c_string(f->display)
              << " externally but concurrent calls were set too low. Increase on FunctionDef node.\");\n"
              << "            return false;\n"
              << "        }\n"
              << "        *sentinel = 0;\n"
              << "    }\n";
        }
        o << "    return true;\n}\n";

        o << "static void script_function_rebind(EXECUTION_GRAPH* g, void* sentinel, void* parammem, i64 memslot) {\n"
          << "    if (!g->threads) return;\n"
          << "    for (int i = 0; i < " << tc << "; ++i) {\n"
          << "        EXECUTION_THREAD& t = g->threads[i];\n"
          << "        if (t.externalfunctioncallmemslot != memslot) continue;\n"
          << "        t.function_complete_sentinel = static_cast<int*>(sentinel);\n"
          << "        t.functioncalldata = parammem;\n"
          << "    }\n}\n"
          // The clock is pushed far ahead while the threads die, so anything keyed on endtime sees them expire.
          // Each thread's node runs once more, aborting; a node answering -1 is not done, and the pass repeats.
          << "static void script_function_shutdown_threads(EXECUTION_GRAPH* g, i64 memslot) {\n"
          << "    if (!g->threads) return;\n"
          << "    const i64 now = g->gametime;\n"
          << "    g->aborting = true;\n"
          << "    g->gametime = now + 0xFFFFFFFFLL;\n"
          << "    for (bool again = true; again;) {\n"
          << "        again = false;\n"
          << "        for (int i = 0; i < " << tc << "; ++i) {\n"
          << "            EXECUTION_THREAD& t = g->threads[i];\n"
          << "            if (t.rootexternalfunctioncallmemslot != memslot) continue;\n"
          << "            t.endtime = g->gametime;\n"
          << "            if (execute_node(t) == -1) again = true;\n"
          << "            else free_thread(t);\n"
          << "        }\n"
          << "    }\n"
          << "    g->gametime = now;\n"
          << "    g->aborting = false;\n}\n"
          << "static void script_manual_update_function_thread(EXECUTION_GRAPH* g, void* sentinel) {\n"
          << "    if (!g->threads) return;\n"
          << "    for (int i = 0; i < " << tc << "; ++i) {\n"
          << "        if (g->threads[i].function_complete_sentinel != sentinel) continue;\n"
          << "        execute_thread(g->threads[i]);\n"
          << "        return;\n"
          << "    }\n}\n"
          << "static void script_manual_update_update_group(EXECUTION_GRAPH* g, i64 group) {\n"
          << "    if (!g->threads) return;\n"
          << "    for (int i = 0; i < " << tc << "; ++i) {\n"
          << "        EXECUTION_THREAD& t = g->threads[i];\n"
          << "        if (t.updategroup == group && !t.manualupdate) execute_thread(t);\n"
          << "    }\n}\n";
        plan_.function_exports = o.str();
    }

    struct InlineSend {
        u64 node{}, name{}, pin{};
    };

    // Listener i's start as event_handler runs it, on the event `ev` reaches ("ev->" or "ev."). A
    // send that inlined the dispatch starts only its own event's listeners, so it has no name test.
    // The test that an event, `ev` its field prefix, comes from the filtered actor; empty with no filter.
    static std::string actor_filter(const std::string& ev, const ScriptVariable* actor, std::optional<u64> actor_const) {
        if (actor != nullptr) {
            const std::string var = "g->data->" + actor->ref.name;
            return "(same_actor(" + ev + "actor, " + var + ") || " + ev + "actorname == " + var + ".nodeid)";
        }
        if (actor_const) {
            const std::string k = i64_literal(*actor_const);
            return "(" + ev + "actor.nodeid == " + k + " || " + ev + "actorname == " + k + ")";
        }
        return {};
    }

    std::vector<std::string> listener_start(std::size_t i, const std::string& ev, bool test_name) {
        const Listener& l = listeners_[i];
        const std::string counter = "g->data->flow_listener_" + std::to_string(i);
        const std::string name_test =
            test_name ? "static_cast<u64>(" + ev + "name) == " + hex_u64(l.event) + " && " : std::string();
        std::vector<std::string> out = {
            "if (" + name_test + counter + " < " + std::to_string(l.limit) + ") {",
            "    EXECUTION_THREAD* s = start_thread(g, " + i64_literal(l.node.raw) + ");",
            "    if (s) {",
            "        s->data->userdata__ = reinterpret_cast<void*>(" + ev + "userdata);",
            "        s->sourceactor = " + ev + "actor.nodeid;",
            "        s->sourcecomponent = " + ev + "component;"};
        // The shipped filters: an actor (variable or constant), a component, or both, then the
        // gate's `shouldexecute` accessor (the listener's own or its On Event's) on the started thread. A miss gives the thread back.
        std::string filter = l.actor_expression ? "same_actor(" + ev + "actor, " + expression_symbol(l.node, "actor") + "(*s))"
                                                : actor_filter(ev, l.actor, l.actor_const);
        if (l.component) {
            filter += std::string(filter.empty() ? "" : " && ") + "static_cast<u64>(" + ev + "component) == " + hex_u64(*l.component);
        } else if (l.component_var != nullptr) {
            filter += std::string(filter.empty() ? "" : " && ") + "static_cast<u64>(" + ev + "component) == static_cast<u64>(g->data->" +
                      l.component_var->ref.name + ")";
        } else if (l.component_expression) {
            filter += std::string(filter.empty() ? "" : " && ") + "static_cast<u64>(" + ev + "component) == static_cast<u64>(" +
                      expression_symbol(l.node, "component") + "(*s))";
        }
        if (l.gate) filter += (filter.empty() ? "" : " && ") + expression_symbol(*l.gate, "shouldexecute") + "(*s)";
        const std::string indent = filter.empty() ? "        " : "            ";
        if (!filter.empty()) out.push_back("        if (" + filter + ") {");
        out.push_back(indent + "++" + counter + ";");
        if (!l.once) out.push_back(indent + "s->event_sentinel = &" + counter + ";");
        if (!filter.empty()) out.insert(out.end(), {"        } else {", "            free_thread(*s);", "        }"});
        out.insert(out.end(), {"    }", "}"});
        return out;
    }

    // A Send Event whose dispatch stock inlined: its body starts the listeners of its event itself,
    // in event_handler's order, and never calls event_handler.
    void plan_inline_dispatch(const InlineSend& send) {
        std::vector<std::string>& body = plan_.bodies[send.node];
        bool started = false;
        for (std::size_t i = 0; i < listeners_.size(); ++i) {
            if (listeners_[i].event != send.name) continue;
            if (!started) body.push_back("EXECUTION_GRAPH* g = t.graph;");
            started = true;
            const std::vector<std::string> lines = listener_start(i, "ev.", false);
            body.insert(body.end(), lines.begin(), lines.end());
        }
        if (!started) body.push_back("(void)ev;");
        body.push_back("return " + i64_literal(send.pin) + ";");
    }

    void emit_runtime() {
        std::ostringstream o;
        const std::string tc = std::to_string(plan_.thread_count);
        const std::string tdc = std::to_string(plan_.thread_data_count);
        plan_.prelude =
            "struct EXECUTION_GRAPH_EVENT { i64 name; actor_var_t actor; i64 actorname; i64 component; u64 userdata; };\n"
            "static_assert(sizeof(EXECUTION_GRAPH_EVENT) == 56, \"the shipped PDB layout\");\n"
            // Stock calls event_handler out of line from a Send Event body unless its import marks the
            // dispatch inlined; inlined here, a send would leave no call for the send recorder to see.
            "static __declspec(noinline) void event_handler(EXECUTION_GRAPH* g, void* raw);\n"
            "static EXECUTION_THREAD* arm_thread(EXECUTION_GRAPH* g);\n"
            "static EXECUTION_THREAD* start_thread(EXECUTION_GRAPH* g, i64 node);\n"
            "static bool same_actor(const actor_var_t& a, const actor_var_t& b);\n\n";
        o << "static bool same_actor(const actor_var_t& a, const actor_var_t& b) {\n"
          << "    if (a.gamespace == -1 || b.gamespace == -1) return a.nodeid == b.nodeid;\n"
          << "    return a.gamespace == b.gamespace && a.idx == b.idx && a.genidx == b.genidx;\n"
          << "}\n\n"
          // The pool search and the thread arming, as the shipped start_thread does them.
          << "static EXECUTION_THREAD* arm_thread(EXECUTION_GRAPH* g) {\n"
          << "    EXECUTION_THREAD* t = nullptr;\n"
          << "    for (int i = 0; i < " << tc << "; ++i) {\n"
          << "        if (g->threads[i].currentnode != -1) continue;\n"
          << "        t = &g->threads[i];\n"
          << "        t->spawntime = t->timelinestarttime = t->starttime = g->gametime;\n"
          << "        t->endtime = 0;\n"
          << "        t->overridetime = -1;\n"
          << "        t->nodestate = 0;\n"
          << "        t->spawnedthread = -1;\n"
          << "        t->timeline_sentinel = t->event_sentinel = t->function_complete_sentinel = nullptr;\n"
          << "        t->function_semaphor_sentinel = t->while_sentinel = t->forloop_sentinel = nullptr;\n"
          << "        t->repeat_sentinel = t->r15playcinobjective_sentinel = nullptr;\n"
          << "        t->iteratorcount = 0;\n"
          << "        t->rootexternalfunctioncallmemslot = t->externalfunctioncallmemslot = -1;\n"
          << "        t->functioncalldata = nullptr;\n"
          << "        t->manualupdate = t->fastforward = t->initializeinprogress = t->needsdelayinit = false;\n"
          << "        t->updategroup = -1;\n"
          << "        t->threadindex = i;\n"
          << "        break;\n"
          << "    }\n"
          << "    return t;\n"
          << "}\n\n"
          << "static EXECUTION_THREAD* start_thread(EXECUTION_GRAPH* g, i64 node) {\n"
          << "    EXECUTION_THREAD* t = arm_thread(g);\n"
          // Stock writes through a null thread here when the pool is full; we report it instead.
          << "    if (t == nullptr) return nullptr;\n"
          << "    t->currentnode = node;\n"
          << "    EXECUTION_THREAD_DATA* td = static_cast<EXECUTION_THREAD_DATA*>(g->threaddata);\n"
          << "    t->data = nullptr;\n"
          << "    for (int i = 0; i < " << tdc << "; ++i) {\n"
          << "        if (td[i].refcount__ != 0) continue;\n"
          << "        td[i].userdata__ = reinterpret_cast<void*>(static_cast<i64>(-1));\n"
          << "        td[i].refcount__ = 1;\n"
          << "        t->data = &td[i];\n"
          << "        break;\n"
          << "    }\n"
          << "    if (t->data) return t;\n"
          << "    free_thread(*t);\n"
          << "    return nullptr;\n"
          << "}\n\n";

        o << "static void event_handler(EXECUTION_GRAPH* g, void* raw) {\n";
        if (listeners_.empty() && waits_.empty()) o << "    (void)g; (void)raw;\n";
        else o << "    const EXECUTION_GRAPH_EVENT* ev = static_cast<const EXECUTION_GRAPH_EVENT*>(raw);\n";
        // Stock resumes a wait-for-event by counting the event once per thread standing on the node.
        for (const Wait& w : waits_) {
            const std::string filter = actor_filter("ev->", w.actor, w.actor_const);
            o << "    if (static_cast<u64>(ev->name) == " << hex_u64(w.event) << (filter.empty() ? "" : " && " + filter) << ") {\n"
              << "        for (int i = 0; i < " << tc << "; ++i) {\n"
              << "            if (g->threads[i].currentnode == " << i64_literal(w.node.raw) << ") ++g->data->" << wait_counter(w.node.raw) << ";\n"
              << "        }\n"
              << "    }\n";
        }
        for (std::size_t i = 0; i < listeners_.size(); ++i) {
            for (const std::string& line : listener_start(i, "ev->", true)) o << "    " << line << "\n";
        }
        o << "}\n\n";

        o << "static void init_autorun(EXECUTION_GRAPH* g) {\n";
        if (autorun_.empty()) o << "    (void)g;\n";
        for (const NodeId& n : autorun_) o << "    start_thread(g, " << i64_literal(n.raw) << ");\n";
        o << "}\n\n";

        o << "static void init_run(EXECUTION_GRAPH* g) {\n";
        if (run_.empty()) o << "    (void)g;\n";
        for (const NodeId& n : run_) o << "    start_thread(g, " << i64_literal(n.raw) << ");\n";
        o << "}\n\n";

        if (!checkpoints_.empty()) {
            std::ostringstream c;
            c << "static void init_checkpoint(EXECUTION_GRAPH* g, i64 name) {\n";
            for (const auto& [checkpoint, node] : checkpoints_) {
                c << "    if (!g->loadedsave && static_cast<u64>(name) == " << hex_u64(checkpoint) << ") {\n"
                  << "        if (EXECUTION_THREAD* t = start_thread(g, " << i64_literal(node.raw) << ")) execute_thread(*t);\n"
                  << "    }\n";
            }
            c << "}\n";
            plan_.init_checkpoint = c.str();
        }

        o << "static int execute_graph(EXECUTION_GRAPH* g) {\n"
          << "    int ran = 0;\n"
          << "    for (int i = 0; i < " << tc << "; ++i) {\n"
          << "        EXECUTION_THREAD& t = g->threads[i];\n"
          << "        if (t.manualupdate || t.updategroup != -1 || t.currentnode == -1) continue;\n"
          << "        ++ran;\n"
          << "        execute_thread(t);\n"
          << "    }\n"
          << "    return ran;\n"
          << "}\n\n";

        // One step per initializing thread: a thread still running after it blocked, and not
        // because it asked for a delayed init, is a blocking node in an Initialize thread.
        o << "using LogFn = void (*)(const char*, int, const char*, ...);\n"
          << "static i64 init_run_initialize_threads(EXECUTION_GRAPH* g) {\n"
          << "    i64 delayed_any = 0;\n"
          << "    if (!g->initstarted) {\n";
        for (const NodeId& n : initialize_) {
            o << "        start_thread(g, " << i64_literal(n.raw) << ")->initializeinprogress = true;\n";
        }
        o << "        g->initstarted = true;\n"
          << "    }\n"
          << "    for (int i = 0; i < " << tc << "; ++i) {\n"
          << "        EXECUTION_THREAD& t = g->threads[i];\n"
          << "        if (!t.initializeinprogress) continue;\n"
          << "        t.needsdelayinit = false;\n"
          << "        bool delayed = false;\n"
          << "        if (t.currentnode != -1) {\n"
          << "            t.endtime = g->gametime / 2;\n"
          << "            if (execute_thread(t) == -1 && t.needsdelayinit) delayed = true;\n"
          << "            else if (t.currentnode != -1)\n"
          << "                reinterpret_cast<LogFn>(write_log)(g->name, 8, \"Blocking node (%%08x) used in Initialize thread\", t.currentnode);\n"
          << "        }\n"
          << "        if (delayed) delayed_any = 1;\n"
          << "    }\n"
          << "    return delayed_any;\n"
          << "}\n\n";
        plan_.runtime = o.str();
        const auto saved = [&](const SaveCounter& s) {
            return std::any_of(plan_.saved_counters.begin(), plan_.saved_counters.end(), [&](const FlowPlan::SavedCounter& c) {
                return c.group == s.group && c.key == s.key && c.variable == s.variable;
            });
        };
        for (std::size_t i = 0; i < listeners_.size(); ++i) {
            const std::string member = "flow_listener_" + std::to_string(i);
            plan_.data_members.push_back("int " + member + ";");
            const std::size_t r = counter_rows_[i];
            const SaveCounter c = r == kNoRow ? SaveCounter{listeners_[i].node.raw, 0, listeners_[i].node.raw} : g_.save_counters[r];
            plan_.saved_counters.push_back({member, c.group, c.key});
            const u64 event = listeners_[i].event;
            if (std::find(plan_.listened_events.begin(), plan_.listened_events.end(), event) == plan_.listened_events.end()) {
                plan_.listened_events.push_back(event);
            }
        }
        // A counter whose listener an edit removed goes with it; one no listener ever had stays. A
        // wait-for-event's is stock's `event_<node>` in its place, or after the rest for a new node.
        const auto waits_on = [&](const SaveCounter& c) {
            return c.group == 0 && !c.variable && std::ranges::any_of(waits_, [&](const Wait& w) { return w.node.raw == c.key; });
        };
        for (const SaveCounter& c : g_.save_counters) {
            if (c.node != 0 || saved(c)) continue;
            const std::string member = waits_on(c) ? wait_counter(c.key) : "save_counter_" + std::to_string(plan_.saved_counters.size());
            plan_.data_members.push_back("int " + member + ";");
            plan_.saved_counters.push_back({member, c.group, c.key, c.variable});
        }
        for (const Wait& w : waits_) {
            if (!saved(SaveCounter{0, 0, w.node.raw})) {
                plan_.data_members.push_back("int " + wait_counter(w.node.raw) + ";");
                plan_.saved_counters.push_back({wait_counter(w.node.raw), 0, w.node.raw});
            }
            if (std::find(plan_.listened_events.begin(), plan_.listened_events.end(), w.event) == plan_.listened_events.end()) {
                plan_.listened_events.push_back(w.event);
            }
        }
    }

    struct Listener {
        NodeId                 node;
        u64                    event{};
        u64                    limit{};
        std::optional<u64>     component;
        std::optional<u64>     actor_const;
        const ScriptVariable*  actor{};
        std::optional<NodeId>  gate;   // the node whose `shouldexecute` accessor gates the started thread
        const ScriptVariable*  component_var{};
        bool                   component_expression{};   // the node's `component` accessor on the started thread
        bool                   actor_expression{};       // the node's `actor` accessor on the started thread
        bool                   once{};   // an ending thread is not counted back
    };

    const ScriptGraph& g_;
    Status st_;
    FlowPlan plan_;
    std::map<u64, std::map<std::string, const VariablePortEdge*>> reads_;
    std::vector<NodeId> autorun_;
    std::vector<NodeId> initialize_;
    std::vector<NodeId> run_;
    std::vector<std::pair<u64, NodeId>> checkpoints_;   // checkpoint name -> the node its thread starts at
    std::vector<const FunctionDefinition*> functions_;
    static constexpr std::size_t kNoRow = ~std::size_t{0};
    std::vector<Listener> listeners_;
    std::vector<InlineSend> inline_sends_;
    std::vector<std::size_t> counter_rows_;   // listeners_[i]'s row in g_.save_counters, or kNoRow
    struct Wait {
        NodeId                 node;
        u64                    event{};
        const ScriptVariable*  actor = nullptr;   // the actor the event must come from, as a listener's filter
        std::optional<u64>     actor_const;
    };
    std::vector<Wait> waits_;
    // stock's wait-for-event counter, named after its node
    static std::string wait_counter(u64 node) {
        char member[40];
        std::snprintf(member, sizeof(member), "event_%llx", static_cast<unsigned long long>(node));
        return member;
    }
    u32 listener_threads_{};
};

}  // namespace

bool is_flow_intrinsic(std::string_view type_class) {
    return type_class == kExit || type_class == kAutorun || type_class == kOnEvent ||
           type_class == kBranch || type_class == kSendEvent || type_class == kSetVariable ||
           type_class == kNoBody || type_class == kCallFunction || type_class == kSwitch ||
           type_class == kWhile || type_class == kSpawnWait || type_class == kCallExternal ||
           type_class == kWaitUntil || type_class == kFork || type_class == kSetParam || type_class == kForLoop || type_class == kRepeat ||
           type_class == kToggle || type_class == kWaitEvent || type_class == kJoin || type_class == kShuffle || type_class == kRandom ||
           type_class == kSetByName || type_class == kLimit;
}

std::string limit_counter(u64 node) {
    std::ostringstream o;
    o << "limit_" << std::hex << node;
    return o.str();
}

std::string join_counter(u64 node) {
    std::ostringstream o;
    o << "wait_" << std::hex << node << "__";
    return o.str();
}

std::string while_counter(u64 node) {
    std::ostringstream o;
    o << "while_" << std::hex << node << "_count__";
    return o.str();
}

std::string forloop_counter(u64 node) {
    std::ostringstream o;
    o << "forloop_" << std::hex << node << "_count__";
    return o.str();
}

std::string shuffle_member(const char* part, u64 node) {
    std::ostringstream o;
    o << "shuffle_" << part << "_" << std::hex << node;
    return o.str();
}

std::string repeat_counter(u64 node) {
    std::ostringstream o;
    o << "repeat_" << std::hex << node << "_count__";
    return o.str();
}

bool is_set_variable(const NodeInstance& n) {
    return n.type_class.empty() || n.type_class == kSetVariable;
}

Result<FlowPlan> plan_flow(const ScriptGraph& g) { return FlowPlanner(g).run(); }

}  // namespace echo::script::detail
