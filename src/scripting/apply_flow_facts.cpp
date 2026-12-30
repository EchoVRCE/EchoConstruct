#include <echo/scripting/flow_facts.hpp>
#include <echo/scripting/script_module.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <echo/scripting/lift_switches.hpp>
#include "codegen_internal.hpp"

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <map>
#include <optional>
#include <set>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace echo::script {
namespace {

std::string hex16(u64 v) {
    char b[24];
    std::snprintf(b, sizeof(b), "%016llx", static_cast<unsigned long long>(v));
    return b;
}

std::string execute_name(u64 id) {
    char b[40];
    std::snprintf(b, sizeof(b), "execute_node_%llx", static_cast<unsigned long long>(id));
    return b;
}

void set_port(NodeInstance& n, const std::string& port, u64 v) {
    using Const = std::remove_cvref_t<decltype(n.port_values.front().second)>;
    n.port_values.emplace_back(port, Const{false, v});
}

struct ParamSlot {
    u64 name;
    u32 offset, size;
    VarKind kind{};
};

std::optional<u64> bits_of(std::string_view s) {
    if (s.starts_with("0x")) s.remove_prefix(2);
    if (s.empty() || s.size() > 16) return std::nullopt;
    u64 v = 0;
    for (const char c : s) {
        const int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (d < 0) return std::nullopt;
        v = v << 4 | static_cast<u64>(d);
    }
    return v;
}

std::optional<u64> bits_of(const FactValue* v) { return v != nullptr ? v->bits_value() : std::nullopt; }

// A count, offset or size; a negative one is no such value.
std::optional<u64> count_of(const FactValue* v) {
    const std::optional<i64> n = v != nullptr ? v->int_value() : std::nullopt;
    return n && *n >= 0 ? std::optional<u64>(static_cast<u64>(*n)) : std::nullopt;
}

std::string text_of(const FactValue* v) { return v != nullptr ? v->text() : std::string(); }

std::optional<std::vector<u8>> bytes_of(const FactValue* v) {
    const std::optional<std::string_view> raw = v != nullptr ? v->bytes_value() : std::nullopt;
    if (!raw) return std::nullopt;
    return std::vector<u8>(reinterpret_cast<const u8*>(raw->data()), reinterpret_cast<const u8*>(raw->data()) + raw->size());
}

// One store into a called function's parameter block: a constant (MSVC may merge neighbouring
// constant stores into one), a graph variable, or a parameter of the calling function.
struct CallArg {
    u32                offset = 0;
    u32                size = 0;
    std::optional<u64> constant;
    std::string        var;
    std::string        member;   // var: the member passed instead of the whole variable ("nodeid")
    std::optional<u64> fparam;   // the caller's parameter offset
    std::optional<std::vector<u8>> text;   // an image string copied into a text parameter
    bool               computed = false;   // what the call node's own params accessor returns
};

struct SwitchCase {
    u64 key = 0;
    u64 pin = 0;
};

// EVENT_SEND_INLINED: one listener dispatch of the inlined event_handler.
struct InlineStart {
    u64         node = 0;
    u64         limit = 0;
    std::string counter;
    std::string actor_var;   // the listener's actor filter the body tests, if any
};

// A FlowNodeRow with its fields read into values.
struct ExternalArg {
    u64                name = 0;
    u32                size = 0;
    std::optional<u64> constant;
    std::string        var;
    std::optional<std::vector<u8>> text;   // copied into a 64-byte buffer whose address is passed
    std::string        expr;   // the call node's own accessor input that computes it
    std::string        output;   // that accessor inlined: the engine node output whose x, y and z it passes, or the whole actor
    std::string        output_class;   // the engine class of a whole actor output's evaluation
    std::optional<u64> fparam;   // that accessor inlined: the enclosing function's parameter offset it reads
    std::vector<u64>   lanes;    // a constant vector: each float's bits
};

struct BodyFacts {
    u64         id = 0;   // execute_node_<id>
    std::string kind;
    bool        delayinit = false;
    bool        delayinit_early = false;   // the yield comes before the first accessor call
    bool        expr_yield = false;   // EXPR_DEP: the body yields on needsdelayinit after its accessor
    bool        yield_after_inputs = false;   // EXPR_DEP: the yield follows the last input accessor

    std::optional<u64> pin;                  // STUB, EVENT_SEND, FORK
    std::optional<u64> fork_pin;             // FORK: the exit the new thread starts at
    std::optional<u64> fork_count;           // FORK: threads forked, at fork_pin onwards (absent: 1)
    std::optional<u64> bound;                // FORLOOP, REPEAT: the iterations, a decimal field
    std::optional<u64> counter_at;           // REPEAT: its counter's thread-data offset
    std::optional<u64> shuffle_count;        // SHUFFLE: its exits, the length of `shuffle_out_<id>`
    bool               reshuffle = false;    // SHUFFLE: it reshuffles each time it wraps
    std::optional<u64> random_count;         // RANDOM_BRANCH: the exits `starttime % N` draws from
    std::optional<u64> byname_count, byname_size, byname_value;   // SET_BY_NAME: the variables, their size, the value
    bool               counted = false;      // FORLOOP: the bound is the `count` accessor; REPEAT: the `value` accessor
    std::optional<u64> pin_true, pin_false;  // COND_VAR, COND_EXPR
    bool               negate = false;
    bool               inlined = false;      // COND_EXPR whose condition MSVC inlined
    std::string        var;                  // COND_VAR, SWITCH_VAR
    std::string        cls;                  // NODEFN, BIND_INLINED
    std::string        member;               // TOGGLE: the data member the body flips; LIMIT: the one it counts in
    std::optional<u64> runs;                 // LIMIT: how many runs leave by exit 0
    std::optional<u64> arrivals, slot;       // JOIN: the arrivals that release it, its counter's thread-data offset
    std::string        counter;              // VARWRITE_DELEGATE: the listener's `variabledelegate_*` counter
    std::optional<u64> start;                // VARWRITE_DELEGATE: the node the listener's thread starts at

    // EVENT_SEND
    std::optional<u64> event_name, event_component, event_userdata;
    bool               event_name_accessor = false;   // the name is what the node's `name` accessor returns
    std::string        event_actor;       // `data-><variable>`
    std::string        event_actor_name;  // the field the actor is written to
    std::vector<InlineStart> starts;      // EVENT_SEND_INLINED: the listeners it starts, in body order

    // SWITCH_VAR; no cases when the table was not read
    std::optional<std::vector<SwitchCase>> cases;
    std::optional<u64>                     switch_default;

    // FUNCALL; no function when the callee was not read
    std::optional<u64>   function;
    std::optional<u64>   function_start;
    std::vector<CallArg> args;
    std::vector<u32>     unread_params;   // parameter-block offsets the body writes by code the argument scan does not read
    std::vector<CallArg> copies;          // var: the variable an output slot is copied into once the call returns

    // FUNCTION_OUTPUT: a variable set from the function's parameter block at this byte offset
    std::optional<u64>   param_offset;
    std::optional<u64>   param_size;
    std::string          param_var;
    // EXPR_DEP: the function's parameter at this byte offset set from the node's own `value` accessor
    std::optional<u64>   param_out;
    // FUNCTION_OUTPUT: that parameter copied from this variable instead, or set to these bits
    std::string          out_var;
    std::optional<u64>   out_const;
    std::vector<u64>     out_lanes;   // a vector output's constant lanes, in lane order

    // SPAWN_WAIT: the nodes it starts a thread at, and per node whether a fast-forward skips it
    std::vector<u64> spawn_nodes, spawn_skip;

    // SPAWN calling another actor's script function; no function when the shape was not read
    std::optional<u64>       ext_function, ext_target, ext_actor_node, ext_actor_fparam, ext_actor_node_fparam;
    bool                     ext_wait = false;
    std::vector<ExternalArg> ext_outputs;   // each output's name and the variable getparam reads it back into
    std::string              ext_actor, ext_why;
    std::string              ext_actor_node_var;   // the actor's node id read from this variable
    std::string              ext_actor_output, ext_actor_class;   // the actor: this whole output of an inlined evaluation of that class
    bool                     ext_actor_accessor = false;   // the actor: what the node's own actor accessor returns
    std::string              ext_target_var;   // the target read from this variable instead of ext_target
    bool                     ext_flag = false;  // reserveslot's and call's flag
    std::vector<ExternalArg> ext_args;
};

bool read_body(const FlowNodeRow& row, BodyFacts& b, std::string& why) {
    const auto digits = node_body_digits(row.fn);
    const auto id = digits ? bits_of(*digits) : std::nullopt;
    if (!id) {
        why = "flow: body `" + row.fn + "` is not an execute_node_<id>";
        return false;
    }
    b.id = *id;
    b.kind = row.kind;
    const auto field = [&](const char* key) -> const FactValue* {
        const auto it = row.fields.find(key);
        return it == row.fields.end() ? nullptr : &it->second;
    };
    const auto text = [&](const char* key) { return text_of(field(key)); };
    bool bad = false;
    const auto json = [&](const char* key, FactValue::Kind kind) -> const FactValue* {
        const FactValue* v = field(key);
        if (v == nullptr || v->kind() == kind) return v;
        why = "flow: body " + row.fn + " field `" + key + "` is not " + (kind == FactValue::Kind::List ? "a list" : "an object");
        bad = true;
        return nullptr;
    };
    b.delayinit = text("delayinit") == "true";
    b.delayinit_early = text("delayinit_early") == "true";
    b.expr_yield = text("expr_yield") == "true";
    b.yield_after_inputs = text("yield_after_inputs") == "true";
    b.pin = bits_of(field("pin"));
    b.fork_pin = bits_of(field("fork_pin"));
    b.fork_count = bits_of(field("fork_count"));
    b.counter_at = bits_of(field("counter_at"));
    b.arrivals = bits_of(field("arrivals"));
    b.slot = bits_of(field("slot"));
    b.runs = bits_of(field("runs"));
    b.shuffle_count = bits_of(field("shuffle_count"));
    b.reshuffle = text("reshuffle") == "true";
    b.random_count = bits_of(field("random_count"));
    b.byname_count = bits_of(field("byname_count"));
    b.byname_size = bits_of(field("byname_size"));
    b.byname_value = bits_of(field("byname_value"));
    if (const std::string s = text("bound"); !s.empty()) {
        u64 parsed = 0;
        const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), parsed);
        if (ec == std::errc() && end == s.data() + s.size()) b.bound = parsed;
    }
    b.counted = text("count") == "accessor";
    b.param_offset = bits_of(field("fparam"));
    b.param_size = bits_of(field("size"));
    b.param_var = text("var");
    b.param_out = bits_of(field("param_out"));
    b.out_var = text("out_var");
    b.out_const = bits_of(field("const"));
    if (const FactValue* lanes = field("const_lanes"); lanes != nullptr && lanes->kind() == FactValue::Kind::Run) {
        for (const FactValue& lane : lanes->items()) {
            const std::optional<u64> bits = lane.bits_value();
            if (!bits) {
                b.out_lanes.clear();
                break;
            }
            b.out_lanes.push_back(*bits);
        }
    }
    b.pin_true = bits_of(field("pin_true"));
    b.pin_false = bits_of(field("pin_false"));
    b.negate = text("negate") == "true";
    b.inlined = text("inlined") == "true";
    b.var = text("var");
    b.cls = text("cls");
    b.counter = text("counter");
    b.member = text("member");
    b.start = bits_of(field("start"));
    if (const FactValue* fields = json("fields", FactValue::Kind::Object)) {
        const FactValue* sent_name = fields->member("name");
        b.event_name_accessor = sent_name != nullptr && sent_name->text() == "accessor";
        b.event_name = b.event_name_accessor ? std::nullopt : bits_of(sent_name);
        b.event_component = bits_of(fields->member("component"));
        b.event_userdata = bits_of(fields->member("userdata"));
        if (const FactValue* actor = fields->member("actor")) b.event_actor = actor->text();
        if (const FactValue* name = fields->member("actorname")) b.event_actor_name = name->text();
    } else if (bad) {
        return false;
    }
    if (const FactValue* cases = json("cases", FactValue::Kind::List)) {
        b.cases.emplace();
        for (const FactValue& c : cases->items()) {
            const auto key = bits_of(c.member("key")), pin = bits_of(c.member("pin"));
            if (!key || !pin) {
                why = "flow: switch body " + row.fn + " has a case without a key or pin";
                return false;
            }
            b.cases->push_back({*key, *pin});
        }
        b.switch_default = bits_of(field("default"));
    } else if (bad) {
        return false;
    }
    if (const FactValue* starts = json("starts", FactValue::Kind::List)) {
        for (const FactValue& s : starts->items()) {
            const auto node = bits_of(s.member("node")), limit = bits_of(s.member("limit"));
            const FactValue* counter = s.member("counter");
            if (!node || !limit || counter == nullptr) {
                why = "flow: inlined send " + row.fn + " has a start without its node, limit or counter";
                return false;
            }
            b.starts.push_back({*node, *limit, counter->text(), text_of(s.member("actor_var"))});
        }
    } else if (bad) {
        return false;
    }
    const auto hex_list = [&](const char* key, std::vector<u64>& out) {
        const FactValue* list = json(key, FactValue::Kind::List);
        if (list == nullptr) return !bad;
        for (const FactValue& item : list->items()) {
            const auto bits = item.bits_value();
            if (!bits) {
                why = "flow: body " + row.fn + " field `" + key + "` holds an item that is not a hex value";
                return false;
            }
            out.push_back(*bits);
        }
        return true;
    };
    if (!hex_list("nodes", b.spawn_nodes) || !hex_list("skip", b.spawn_skip)) return false;
    b.ext_why = text("ext_why");
    if (row.fields.count("ext_function")) {
        b.ext_function = bits_of(field("ext_function"));
        b.ext_target = bits_of(field("ext_target"));
        b.ext_target_var = text("ext_target_var");
        b.ext_flag = text("ext_flag") == "true";
        b.ext_wait = text("ext_wait") == "true";
        b.ext_actor = text("ext_actor");
        b.ext_actor_node = bits_of(field("ext_actor_node"));
        b.ext_actor_node_var = text("ext_actor_node_var");
        b.ext_actor_output = text("ext_actor_output");
        b.ext_actor_class = text("ext_actor_class");
        b.ext_actor_accessor = text("ext_actor_accessor") == "true";
        if (const std::string actor_fparam = text("ext_actor_fparam"); !actor_fparam.empty()) b.ext_actor_fparam = std::stoull(actor_fparam);
        if (const std::string node_fparam = text("ext_actor_node_fparam"); !node_fparam.empty()) b.ext_actor_node_fparam = std::stoull(node_fparam);
        const FactValue* params = json("ext_params", FactValue::Kind::List);
        if (params == nullptr) {
            if (!bad) why = "flow: body " + row.fn + " has no ext_params";
            return false;
        }
        for (const FactValue& p : params->items()) {
            ExternalArg arg;
            const auto name = bits_of(p.member("name"));
            const std::optional<u64> size = count_of(p.member("size"));
            if (!name || !size) {
                why = "flow: body " + row.fn + " has an external argument without a name or size";
                return false;
            }
            arg.name = *name;
            arg.size = static_cast<u32>(*size);
            arg.constant = bits_of(p.member("const"));
            arg.var = text_of(p.member("var"));
            arg.expr = text_of(p.member("expr"));
            arg.output = text_of(p.member("output"));
            arg.output_class = text_of(p.member("class"));
            arg.fparam = count_of(p.member("fparam"));
            if (const FactValue* lanes = p.member("lanes")) {
                for (const FactValue& lane : lanes->items()) arg.lanes.push_back(bits_of(&lane).value_or(0));
            }
            if (const FactValue* t = p.member("text")) {
                arg.text = bytes_of(t);
                if (!arg.text) {
                    why = "flow: body " + row.fn + " has an external text argument that is not hex bytes";
                    return false;
                }
            }
            b.ext_args.push_back(std::move(arg));
        }
        if (const FactValue* outputs = json("ext_outputs", FactValue::Kind::List)) {
            for (const FactValue& o : outputs->items()) {
                const auto name = bits_of(o.member("name"));
                const std::string var = text_of(o.member("var"));
                if (!name || var.empty()) {
                    why = "flow: body " + row.fn + " has an external output without a name or variable";
                    return false;
                }
                ExternalArg output;
                output.name = *name;
                output.var = var;
                b.ext_outputs.push_back(std::move(output));
            }
        } else if (bad) {
            return false;
        }
    }
    if (row.fields.count("function")) {
        b.function = bits_of(field("function"));
        b.function_start = bits_of(field("start"));
        if (const FactValue* args = json("args", FactValue::Kind::List)) {
            for (const FactValue& a : args->items()) {
                CallArg arg;
                if (const auto v = count_of(a.member("offset"))) arg.offset = static_cast<u32>(*v);
                if (const auto v = count_of(a.member("size"))) arg.size = static_cast<u32>(*v);
                arg.constant = bits_of(a.member("const"));
                arg.var = text_of(a.member("var"));
                arg.member = text_of(a.member("member"));
                if (const auto v = count_of(a.member("fparam"))) arg.fparam = *v;
                arg.computed = a.member("computed") != nullptr;
                if (const FactValue* t = a.member("text")) {
                    arg.text = bytes_of(t);
                    if (!arg.text) {
                        why = "flow: body " + row.fn + " passes a function a text argument that is not hex bytes";
                        return false;
                    }
                }
                b.args.push_back(std::move(arg));
            }
        } else if (bad) {
            return false;
        }
        if (const FactValue* unread = json("unread_params", FactValue::Kind::List)) {
            for (const FactValue& o : unread->items()) b.unread_params.push_back(static_cast<u32>(count_of(&o).value_or(0)));
        } else if (bad) {
            return false;
        }
        if (const FactValue* copies = json("copies", FactValue::Kind::List)) {
            for (const FactValue& c : copies->items()) {
                CallArg copy;
                if (const auto v = count_of(c.member("offset"))) copy.offset = static_cast<u32>(*v);
                if (const auto v = count_of(c.member("size"))) copy.size = static_cast<u32>(*v);
                copy.var = text_of(c.member("var"));
                if (const auto v = count_of(c.member("fparam"))) copy.fparam = *v;
                b.copies.push_back(std::move(copy));
            }
        } else if (bad) {
            return false;
        }
    }
    return true;
}

class FlowApplier {
public:
    FlowApplier(ScriptGraph& g, std::string& why) : g_(g), why_(why) {
        for (NodeInstance& n : g_.nodes) nodes_[n.id.raw] = &n;
    }

    bool run(const FlowFacts& f, FlowApplied& out);

    // Stock allocate_graph's default for each variable, where it differs from what codegen gives a
    // variable without one: zero, ~0 for a symbol, and an actor's {-1, -1, 0xFFFF, name hash}.
    bool apply_defaults(const FlowFacts& f) {
        if (!f.defaults_residue.empty()) {
            why_ = "flow: variable defaults not read: " + f.defaults_residue.front();
            return false;
        }
        if (!f.id_keys_residue.empty()) {
            why_ = "flow: variable id keys not read: " + f.id_keys_residue.front();
            return false;
        }
        for (const std::string& member : f.data_variables) {
            if (var_ref(member) == nullptr && add_unlifted(member) == nullptr) {
                why_ = "flow: EXECUTION_DATA holds " + member + ", a variable of no kind the graph carries";
                return false;
            }
        }
        for (ScriptVariable& v : g_.variables) {
            if (v.ref.cls != ReferentClass::Variable || !v.ref.var_kind) continue;
            if (const std::optional<u64> key = f.id_key_of(v.ref.name)) v.id_key = key;
            const auto stored = f.variable_defaults.find(v.ref.name);
            if (stored == f.variable_defaults.end()) continue;
            const std::vector<u8>& bytes = stored->second;
            const std::size_t cut = v.ref.name.rfind('_');
            const std::optional<u64> name_hash = cut == std::string::npos ? std::nullopt : bits_of(v.ref.name.substr(cut + 1));
            std::vector<u8> implicit(bytes.size(), 0);
            const bool actor = *v.ref.var_kind == VarKind::Actor;
            if (actor && bytes.size() == 24 && name_hash) {
                std::fill(implicit.begin(), implicit.begin() + 14, u8{0xFF});
                std::memcpy(implicit.data() + 16, &*name_hash, 8);
            } else if (*v.ref.var_kind == VarKind::Symbol) {
                std::fill(implicit.begin(), implicit.end(), u8{0xFF});
            }
            if (bytes == implicit) continue;
            u64 bits = 0;
            if (actor) {
                if (bytes.size() != 24 || !std::equal(bytes.begin(), bytes.begin() + 16, implicit.begin())) {
                    why_ = "flow: " + v.ref.name + "'s default is not an unbound actor";
                    return false;
                }
                std::memcpy(&bits, bytes.data() + 16, 8);   // the node id slot
            } else {
                if (bytes.size() > 8) {
                    // a wide default (a real4's lanes) is pooled; .rdata RVAs key the rest of the pool
                    const u64 key = std::max<u64>(g_.literal_pool.empty() ? 0 : g_.literal_pool.rbegin()->first + 1, u64{1} << 32);
                    g_.literal_pool.emplace(key, bytes);
                    v.default_value = ConstValue{true, key};
                    continue;
                }
                std::memcpy(&bits, bytes.data(), bytes.size());
            }
            v.default_value = ConstValue{false, bits};
        }
        return true;
    }

private:
    bool missing(const BodyFacts& v, const char* field) {
        why_ = "flow: " + v.kind + " body " + execute_name(v.id) + " has no " + field;
        return false;
    }

    // An inlined Send Event carries no name: it is the event of the listeners it starts, which must be
    // every listener of that event, in event_handler's order, each with the filter the body tests (none or its
    // actor variable). Its actorname is its actor's nodeid, as the body's filter tests and an event_handler
    // send writes.
    bool name_inlined_send(BodyFacts& v, const std::vector<FlowListener>& listeners) {
        const auto refuse = [&](const std::string& what) {
            why_ = "flow: inlined send " + execute_name(v.id) + " " + what;
            return false;
        };
        const auto first = std::ranges::find(listeners, v.starts.front().node, &FlowListener::node);
        if (first == listeners.end()) return refuse("starts " + hex16(v.starts.front().node) + ", which no listener starts at");
        std::size_t k = 0;
        for (const FlowListener& l : listeners) {
            if (l.event != first->event) continue;
            const bool same_filter = !l.actor_const && !l.component && l.component_var.empty() && l.gate.empty() &&
                                     k < v.starts.size() && l.actor_var == v.starts[k].actor_var;
            if (k == v.starts.size() || l.node != v.starts[k].node || l.limit != v.starts[k].limit || l.counter != v.starts[k].counter || !same_filter) {
                return refuse("does not start exactly the listeners of " + hex16(first->event) + ", with their filters, in event_handler's order");
            }
            ++k;
        }
        if (k != v.starts.size()) return refuse("starts a listener of another event");
        v.event_name = first->event;
        v.event_actor_name = "event.actor.nodeid";
        return true;
    }

    const ScriptVariable* var_ref(const std::string& name) const {
        for (const ScriptVariable& v : g_.variables) {
            if (v.ref.name == name) return &v;
        }
        return nullptr;
    }

    // A variable only event_handler or a flow body reads never reaches the node-body lift, but stock
    // allocate_graph still holds it; its PDB name carries its kind.
    const ScriptVariable* add_unlifted(const std::string& var) {
        const std::string prefix = "variable_";
        const std::size_t cut = var.rfind('_');
        if (var.rfind(prefix, 0) != 0 || cut == std::string::npos || cut <= prefix.size()) return nullptr;
        const std::string token = var.substr(prefix.size(), cut - prefix.size());
        for (int k = 0; k <= static_cast<int>(VarKind::Rotation); ++k) {
            const auto kind = static_cast<VarKind>(k);
            std::string name(var_kind_name(kind));
            std::transform(name.begin(), name.end(), name.begin(), [](char c) { return static_cast<char>(std::tolower(c)); });
            if (name != token) continue;
            ScriptVariable v{};
            v.ref = {ReferentClass::Variable, var, kind};
            g_.variables.push_back(std::move(v));
            return &g_.variables.back();
        }
        return nullptr;
    }

    bool read_var(u64 node, const std::string& var, const std::string& port) {
        const ScriptVariable* v = var_ref(var);
        if (v == nullptr) v = add_unlifted(var);
        if (v == nullptr) {
            why_ = "flow: variable " + var + " has no kind in its name";
            return false;
        }
        const VariablePortEdge edge{v->ref, {NodeId{node}, port}};
        for (const VariablePortEdge& e : g_.variable_port_edges) {
            if (e == edge) return true;   // the lift already carries this read
        }
        // The lift saw only the accessor (a root it could not name); the flow facts name its variable.
        std::erase_if(g_.expression_roots, [&](const ExpressionRoot& r) { return r.dst == edge.dst; });
        g_.variable_port_edges.push_back(edge);
        return true;
    }

    // The lift wires a variable an external call passes onto the call's params input k; the argument
    // port read_var gives it replaces that read.
    void drop_params_input_read(u64 node, std::size_t k, const std::string& var) {
        const ScriptVariable* v = var_ref(var);
        if (v == nullptr) return;
        std::erase_if(g_.variable_port_edges, [&](const VariablePortEdge& e) {
            if (e.dst.node.raw != node || !(e == VariablePortEdge{v->ref, e.dst})) return false;
            const auto input = detail::parse_external_param_input(e.dst.port);
            return (input && input->first == k) || (v->ref.var_kind && detail::vector_param_input(k, *v->ref.var_kind) == e.dst.port) ||
                   e.dst.port == detail::vector_param_input(k, VarKind::Rotation);
        });
    }

    // Argument k of external call node `n` is a vector its accessor computes: one root per component, a whole
    // vector output taken apart where there is only that. A real3 whole output stays one wire.
    bool vector_argument(NodeInstance& n, std::size_t k, const std::string& input) {
        const std::string port = "external.arg." + std::to_string(k);
        for (const VarKind kind : {VarKind::Real3, VarKind::Real4, VarKind::Rotation}) {
            if (detail::vector_param_input(k, kind) != input) continue;
            if (const DataEdge* whole = lone_input_edge(n.id.raw, input)) {
                if (kind == VarKind::Real3) {
                    set_port(n, port + ".expression", static_cast<u64>(detail::parse_external_param_input(input)->second->type_code));
                    return true;
                }
                char leaf[40];
                std::snprintf(leaf, sizeof leaf, "op:f;port node_%08x ", static_cast<unsigned>(whole->src.node.node_hash()));
                const std::string output = whole->src.port;
                std::erase_if(g_.data_edges, [&](const DataEdge& e) { return e.dst.node == n.id && e.dst.port == input; });
                for (const char axis : std::string_view("xyzw")) {
                    g_.expression_roots.push_back({PortRef{n.id, input + "." + axis}, leaf + output + "." + axis});
                }
            }
            if (!computed_by_component(n.id.raw, k, kind)) break;
            set_port(n, port + ".components", static_cast<u64>(kind));
            return true;
        }
        why_ = "flow: body " + execute_name(n.id.raw) + " passes argument " + std::to_string(k) + " from `" + input +
               "`, whose components the lift did not all read";
        return false;
    }

    // An external call whose params accessor returns a constant: MSVC inlined it, so the body passes the
    // constant and never calls the accessor, which the op lift still reads as a root on params input k.
    // When every such root is a lone constant leaf, and the leaves inside the passed bytes agree with the
    // argument, the roots are that dead accessor; bytes past the argument's size (a real3 input passed to a
    // 4-byte parameter) the call never passes. Roots that disagree stay, and import refuses them as before.
    void drop_params_constant_roots(u64 node, std::size_t k, u64 constant, u32 size) {
        if (lift_kind_off("external_constant_accessor")) return;
        const std::string prefix = "params_" + std::to_string(k) + "_";
        std::vector<const ExpressionRoot*> roots;
        for (const ExpressionRoot& r : g_.expression_roots) {
            if (r.dst.node.raw == node && r.dst.port.starts_with(prefix)) roots.push_back(&r);
        }
        if (roots.empty()) return;
        for (const ExpressionRoot* r : roots) {
            // a lone leaf is `op:<t>;<t> <hex>`
            const std::string_view body = r->body;
            if (body.size() < 8 || !body.starts_with("op:") || body[4] != ';' || body[5] != body[3] || body[6] != ' ') return;
            const u32 width = body[3] == 'q' ? 8 : body[3] == 'f' || body[3] == 'i' ? 4 : body[3] == 'b' ? 1 : 0;
            u64 leaf{};
            const auto [end, ec] = std::from_chars(body.data() + 7, body.data() + body.size(), leaf, 16);
            if (width == 0 || ec != std::errc{} || end != body.data() + body.size()) return;
            const std::size_t dot = r->dst.port.find('.');
            u32 offset = 0;
            if (dot != std::string::npos) {
                const std::string_view axis = std::string_view(r->dst.port).substr(dot + 1);
                const std::size_t lane = std::string_view("xyzw").find(axis);
                if (axis.size() != 1 || lane == std::string_view::npos || width != 4) return;
                offset = static_cast<u32>(4 * lane);
            }
            if (offset >= size) continue;
            if (offset + width > size || offset + width > 8) return;
            const u64 mask = width >= 8 ? ~0ull : (1ull << (8 * width)) - 1;
            if (((constant >> (8 * offset)) & mask) != (leaf & mask)) return;
        }
        std::erase_if(g_.expression_roots, [&](const ExpressionRoot& r) { return r.dst.node.raw == node && r.dst.port.starts_with(prefix); });
    }

    // An input whose accessor stock inlined into the node body reaches the graph as a root, or as a data
    // edge where the accessor only copies one output; codegen emits the accessor from either.
    bool accessor_fed(u64 id, std::string_view port) const {
        const auto into = [&](const PortRef& dst) { return dst.node.raw == id && dst.port == port; };
        return std::any_of(g_.expression_roots.begin(), g_.expression_roots.end(), [&](const ExpressionRoot& r) { return into(r.dst); }) ||
               std::any_of(g_.data_edges.begin(), g_.data_edges.end(), [&](const DataEdge& e) { return into(e.dst); });
    }

    // Node `id`'s count accessor (`port`) returns an int variable unchanged: the lift kept that read as an edge, and
    // the loop takes it as the accessor's root.
    bool count_from_variable(u64 id, std::string_view port) {
        const auto read = std::find_if(g_.variable_port_edges.begin(), g_.variable_port_edges.end(), [&](const VariablePortEdge& e) {
            return e.dst.node.raw == id && e.dst.port == port && e.referent.var_kind == VarKind::Int;
        });
        if (read == g_.variable_port_edges.end() || lift_kind_off("forloop_count_variable")) return false;
        g_.expression_roots.push_back({read->dst, "op:i;var " + read->referent.name});
        g_.variable_port_edges.erase(read);
        return true;
    }

    // Call node `id`'s text parameter k is a variable its kept accessor copies whole: the call reads it itself.
    bool text_from_variable(u64 id, std::size_t k, const std::string& arg) {
        const auto read = std::find_if(g_.variable_port_edges.begin(), g_.variable_port_edges.end(), [&](const VariablePortEdge& e) {
            return e.dst.node.raw == id && e.dst.port == "params_" + std::to_string(k) + "_stringvalue" && e.referent.var_kind == VarKind::String;
        });
        if (read == g_.variable_port_edges.end() || lift_kind_off("funcall_text_variable")) return false;
        read->dst.port = arg;
        return true;
    }

    // The kind of the one root or data edge into call node `id`'s params input k, if there is exactly one.
    std::optional<const detail::ExternalParamKind*> computed_argument(u64 id, std::size_t k) const {
        std::optional<const detail::ExternalParamKind*> found;
        int sources = 0;
        const auto consider = [&](const PortRef& dst) {
            const auto input = dst.node.raw == id ? detail::parse_external_param_input(dst.port) : std::nullopt;
            if (!input || input->first != k) return;
            ++sources;
            found = input->second;
        };
        for (const ExpressionRoot& r : g_.expression_roots) consider(r.dst);
        for (const DataEdge& e : g_.data_edges) consider(e.dst);
        if (sources != 1) return std::nullopt;
        return found;
    }

    // Call node `id`'s params input k is a vector whose accessor the lift read as one root per component,
    // every component once.
    bool computed_by_component(u64 id, std::size_t k, VarKind kind) const {
        const std::string input = detail::vector_param_input(k, kind);
        const u32 lanes = kind == VarKind::Rotation ? 4 : slot_lanes(kind);
        if (input.empty() || lift_kind_off("funcall_vector_components")) return false;
        u32 seen = 0;
        for (const ExpressionRoot& r : g_.expression_roots) {
            if (r.dst.node.raw != id || !r.dst.port.starts_with(input + ".")) continue;
            const std::size_t lane = r.dst.port.size() == input.size() + 2 ? std::string_view("xyzw").find(r.dst.port.back()) : std::string_view::npos;
            if (lane >= lanes || (seen & 1u << lane) != 0) return false;
            seen |= 1u << lane;
        }
        return seen == (1u << lanes) - 1;
    }

    // Stock copies a whole actor variable into a 24-byte parameter as three qwords (gamespace, idx with
    // genidx, nodeid), and stores a vector the call node's accessor computes lane by lane. Each such run
    // of stores, when it is all the slot holds, becomes the slot's one argument.
    static u32 vector_lanes(std::string_view var) {
        return var.starts_with("variable_real2_") ? 2 : var.starts_with("variable_real3_") ? 3 : var.starts_with("variable_real4_") ? 4 : 0;
    }

    static u32 slot_lanes(VarKind kind) {
        return kind == VarKind::Real2 ? 2 : kind == VarKind::Real3 ? 3 : kind == VarKind::Real4 ? 4 : 0;
    }

    // a rotation parameter is forwarded as its four floats, like a real4
    static u32 forwarded_lanes(VarKind kind) {
        return kind == VarKind::Rotation && !lift_kind_off("funcall_fparam_rotation") ? 4 : slot_lanes(kind);
    }

    static std::vector<CallArg> whole_slot_args(std::vector<CallArg> args, const std::vector<ParamSlot>& slots) {
        const auto at = [&](u32 offset) {
            return std::find_if(args.begin(), args.end(), [&](const CallArg& a) { return a.offset == offset; });
        };
        for (const ParamSlot& s : slots) {
            const auto inside = [&](const CallArg& a) { return a.offset >= s.offset && a.offset < s.offset + s.size; };
            const auto first = at(s.offset);
            if (first == args.end() || first->size == s.size) continue;
            CallArg whole{};
            whole.offset = s.offset;
            whole.size = s.size;
            std::ptrdiff_t parts = 0;
            if (s.size == 24 && first->size == 8 && first->member.empty() && first->var.starts_with("variable_actor_") &&
                !lift_kind_off("funcall_actor_arg")) {
                const auto member_of_first = [&](u32 offset, std::string_view member) {
                    const auto it = at(offset);
                    return it != args.end() && it->size == 8 && it->var == first->var && it->member == member;
                };
                if (!member_of_first(s.offset + 8, "idx") || !member_of_first(s.offset + 16, "nodeid")) continue;
                whole.var = first->var;
                parts = 3;
            } else if (first->size == 4 && first->member.empty() && vector_lanes(first->var) * 4 == s.size &&
                       !lift_kind_off("funcall_vector_lanes")) {
                // a vector variable copied lane by lane: lane x reads as the whole variable, then members y, z, w
                static constexpr std::string_view names = "xyzw";
                bool copied = true;
                for (u32 o = s.offset + 4; o < s.offset + s.size; o += 4) {
                    const auto lane = at(o);
                    copied = copied && lane != args.end() && lane->size == 4 && lane->var == first->var &&
                             lane->member == names.substr((o - s.offset) / 4, 1);
                }
                if (!copied) continue;
                whole.var = first->var;
                parts = s.size / 4;
            } else if (first->computed && s.size >= 8 && s.size <= 16 && s.size % 4 == 0 && !lift_kind_off("funcall_computed_lanes")) {
                bool lanes = true;
                for (u32 o = s.offset; o < s.offset + s.size; o += 4) {
                    const auto lane = at(o);
                    lanes = lanes && lane != args.end() && lane->computed && lane->size == 4;
                }
                if (!lanes) continue;
                whole.computed = true;
                parts = s.size / 4;
            } else if (first->computed && first->size == 8 && s.kind == VarKind::Actor && s.size == 24 &&
                       !lift_kind_off("funcall_computed_actor")) {
                // an actor the call node's accessor computes, stored as its three qwords
                const auto computed_qword = [&](u32 offset) {
                    const auto it = at(offset);
                    return it != args.end() && it->computed && it->size == 8;
                };
                if (!computed_qword(s.offset + 8) || !computed_qword(s.offset + 16)) continue;
                whole.computed = true;
                parts = 3;
            } else if (first->constant && *first->constant == ~u64{0} && first->size == 8 && s.kind == VarKind::Actor && s.size == 24 &&
                       !lift_kind_off("funcall_computed_actor_unbound")) {
                // the same actor made from a node id: the accessor compiled into the call leaves its first qword a constant
                const auto second = at(s.offset + 8), third = at(s.offset + 16);
                if (second == args.end() || !second->computed || second->size != 8 || third == args.end() || !third->computed || third->size != 8)
                    continue;
                whole.computed = true;
                parts = 3;
            } else if (first->fparam && first->size == 8 && s.kind == VarKind::Actor && s.size == 24 &&
                       !lift_kind_off("funcall_fparam_actor")) {
                // the caller's own actor parameter forwarded as its three qwords, in order
                const auto forwarded_qword = [&](u32 offset) {
                    const auto it = at(offset);
                    return it != args.end() && it->size == 8 && it->fparam && *it->fparam == *first->fparam + (offset - s.offset);
                };
                if (!forwarded_qword(s.offset + 8) || !forwarded_qword(s.offset + 16)) continue;
                whole.fparam = first->fparam;
                parts = 3;
            } else if (first->fparam && first->size == 4 && forwarded_lanes(s.kind) * 4 == s.size && !lift_kind_off("funcall_fparam_lanes")) {
                // the caller's own vector parameter forwarded lane by lane (851528d6): the lanes read
                // consecutive floats of the caller's block in order, so the slot passes one whole parameter
                bool forwarded = true;
                for (u32 o = s.offset + 4; o < s.offset + s.size; o += 4) {
                    const auto lane = at(o);
                    forwarded = forwarded && lane != args.end() && lane->size == 4 && lane->fparam &&
                                *lane->fparam == *first->fparam + (o - s.offset);
                }
                if (!forwarded) continue;
                whole.fparam = first->fparam;
                parts = s.size / 4;
            } else {
                continue;
            }
            if (std::count_if(args.begin(), args.end(), inside) != parts) continue;   // a lane stored twice
            std::erase_if(args, inside);
            args.push_back(std::move(whole));
        }
        return args;
    }

    // A vector output returned as the calling function's own, copied one float at a time, is one copy.
    static std::vector<CallArg> whole_slot_copies(std::vector<CallArg> copies, const std::vector<ParamSlot>& slots) {
        if (lift_kind_off("call_output_real3")) return copies;
        for (const ParamSlot& s : slots) {
            if (s.kind != VarKind::Real3) continue;
            const auto first = std::find_if(copies.begin(), copies.end(), [&](const CallArg& c) { return c.offset == s.offset; });
            if (first == copies.end() || !first->fparam) continue;
            const u64 into = *first->fparam;
            const auto lane = [&](const CallArg& c) {
                return c.size == 4 && c.fparam && c.offset >= s.offset && c.offset < s.offset + s.size && *c.fparam == into + (c.offset - s.offset);
            };
            if (std::count_if(copies.begin(), copies.end(), lane) != 3) continue;
            std::erase_if(copies, lane);
            CallArg whole{};
            whole.offset = s.offset;
            whole.size = s.size;
            whole.fparam = into;
            copies.push_back(std::move(whole));
        }
        return copies;
    }

    // af1fb0ae copies its text arguments into the parameter block by code the argument scan does not read; a
    // text parameter the body never writes (2ac65d95) passes empty text in stock too
    // A callee this module did not read has no slots here; operator[] would add it to param_slots_ with no
    // function_nodes_ entry, and output_type reads both maps by the same names.
    std::optional<u64> unread_text_param(const BodyFacts& v) const {
        const auto callee = param_slots_.find(*v.function);
        if (callee == param_slots_.end()) return std::nullopt;
        for (const ParamSlot& s : callee->second) {
            if (s.kind != VarKind::String) continue;
            const auto inside = [&](u32 offset) { return offset >= s.offset && offset < s.offset + s.size; };
            if (std::none_of(v.unread_params.begin(), v.unread_params.end(), inside)) continue;
            if (std::none_of(v.args.begin(), v.args.end(), [&](const CallArg& a) {
                    return a.offset < s.offset + s.size && s.offset < a.offset + a.size;
                }))
                return s.name;
        }
        return std::nullopt;
    }

    // A script function called from inside the graph; its arguments are the stores into the callee's
    // parameter block. False leaves the node unemitted.
    // Bytes `offset`.. of the caller's block are one whole parameter of `like`'s size and kind in every
    // function that reaches `node`.
    bool every_caller_owns(u64 node, u64 offset, const ParamSlot& like) {
        std::size_t callers = 0, owned = 0;
        for (const auto& [function, reached] : function_nodes_) {
            if (!reached.contains(node)) continue;
            ++callers;
            const std::vector<ParamSlot>& own = param_slots_[function];
            owned += std::any_of(own.begin(), own.end(),
                                 [&](const ParamSlot& p) { return p.offset == offset && p.size == like.size && p.kind == like.kind; });
        }
        return callers != 0 && owned == callers;
    }

    bool lift_call(NodeInstance& n, const BodyFacts& v) {
        const u64 callee = *v.function;
        const auto def = std::find_if(g_.functions.begin(), g_.functions.end(),
                                      [&](const FunctionDefinition& d) { return d.name_hash == callee; });
        if (def == g_.functions.end() || def->start_node.raw != v.function_start.value_or(0)) return false;
        const std::vector<ParamSlot>& slots = param_slots_[callee];
        const auto arg_port = [](u64 param) { return "arg." + hex16(param); };
        // Constant stores fill the block's bytes in any chunking (a zero real3 and the real before it go as
        // qwords); each slot they touch is set whole from its bytes, a vector one lane by lane.
        const std::vector<CallArg> whole_args = whole_slot_args(v.args, slots);
        std::map<u32, u8> constant_bytes;
        for (const CallArg& a : whole_args) {
            if (!a.constant) continue;
            bool touches = false, splits = false;
            for (const ParamSlot& s : slots) {
                if (s.offset + s.size <= a.offset || s.offset >= a.offset + a.size) continue;
                touches = true;
                splits = splits || s.offset < a.offset || s.offset + s.size > a.offset + a.size;
            }
            if (!touches || (splits && lift_kind_off("funcall_constant_bytes"))) return false;
            for (u32 b = 0; b < a.size; ++b) constant_bytes[a.offset + b] = static_cast<u8>(*a.constant >> (8 * b));
        }
        const auto take = [&](u32 from, u32 size) {
            u64 bits = 0;
            for (u32 b = 0; b < size; ++b) bits |= u64{constant_bytes.extract(from + b).mapped()} << (8 * b);
            return bits;
        };
        for (const ParamSlot& s : slots) {
            std::size_t covered = 0;
            for (u32 b = s.offset; b < s.offset + s.size; ++b) covered += constant_bytes.count(b);
            if (covered == 0) continue;
            if (covered != s.size) return false;
            const u32 lanes = s.kind == VarKind::Real2 ? 2 : s.kind == VarKind::Real3 ? 3 : s.kind == VarKind::Real4 ? 4 : 0;
            if (lanes * 4 == s.size) {
                for (u32 i = 0; i < lanes; ++i) set_port(n, arg_port(s.name) + "." + "xyzw"[i], take(s.offset + 4 * i, 4));
            } else if (s.size <= 8) {
                set_port(n, arg_port(s.name), take(s.offset, s.size));
            } else {
                return false;
            }
        }
        // a store into padding that is not zero
        if (std::any_of(constant_bytes.begin(), constant_bytes.end(), [](const auto& b) { return b.second != 0; })) return false;
        for (const CallArg& a : whole_args) {
            if (a.constant) continue;
            const auto slot = std::find_if(slots.begin(), slots.end(),
                                           [&](const ParamSlot& s) { return s.offset == a.offset && s.size == a.size; });
            if (slot == slots.end()) return false;
            if (a.computed) {
                // the operator or data lift must have the accessor on `params_<k>_<kind>value`
                const std::size_t k = static_cast<std::size_t>(slot - slots.begin());
                if (computed_by_component(v.id, k, slot->kind)) {
                    set_port(n, arg_port(slot->name) + ".components", 1);
                    continue;
                }
                if (slot->kind == VarKind::String && !computed_argument(v.id, k) && text_from_variable(v.id, k, arg_port(slot->name))) continue;
                const auto kind = computed_argument(v.id, k);
                if (!kind || (*kind)->size != a.size) return false;
                set_port(n, arg_port(slot->name) + ".expression", static_cast<u64>((*kind)->type_code));
                continue;
            }
            if (a.text) {
                const u64 key = std::max<u64>(g_.literal_pool.empty() ? 0 : g_.literal_pool.rbegin()->first + 1, u64{1} << 32);
                g_.literal_pool.emplace(key, *a.text);
                n.port_values.emplace_back(arg_port(slot->name), ConstValue{true, key});
                continue;
            }
            if (!a.var.empty()) {
                if (!a.member.empty()) {
                    // an actor variable's nodeid: the only member a call passes, 8 bytes
                    if (a.member != "nodeid" || a.size != 8 || !a.var.starts_with("variable_actor_")) return false;
                    set_port(n, arg_port(slot->name) + ".nodeid", 1);
                }
                if (!read_var(v.id, a.var, arg_port(slot->name))) return false;
                continue;
            }
            if (!a.fparam) return false;
            const u64 from_offset = *a.fparam;
            set_port(n, arg_port(slot->name) + ".fparam", from_offset);
            // The operator lift saw the same argument as the port's own accessor, `fparam <k> <off>`;
            // the two lifts must agree before the call carries it.
            const std::string port = "params_" + std::to_string(slot - slots.begin()) + "_";
            const u32 lanes = forwarded_lanes(slot->kind);
            const auto on_port = [&](const ExpressionRoot& r) { return r.dst.node.raw == v.id && r.dst.port.starts_with(port); };
            std::erase_if(g_.expression_roots, [&](const ExpressionRoot& r) {
                if (!on_port(r) || r.body.size() < 4) return false;
                if (lanes != 0) {
                    // a vector slot's accessor reads one float per lane: `params_<k>_real3value.y` is `fparam f <off+4>`
                    const std::size_t lane = r.dst.port.size() >= 2 && r.dst.port[r.dst.port.size() - 2] == '.'
                                                 ? std::string_view("xyzw").substr(0, lanes).find(r.dst.port.back())
                                                 : std::string_view::npos;
                    return lane != std::string_view::npos && r.body == "op:f;fparam f " + std::to_string(from_offset + 4 * lane);
                }
                const std::string k(1, r.body[3]);
                return r.body == "op:" + k + ";fparam " + k + " " + std::to_string(from_offset);
            });
            if (lanes != 0 && std::any_of(g_.expression_roots.begin(), g_.expression_roots.end(), on_port)) {
                why_ = "flow: FUNCALL body " + execute_name(v.id) + " forwards the caller's vector at parameter offset " +
                       std::to_string(from_offset) + ", which its kept `" + port + "*` accessor does not read lane by lane";
                return false;
            }
            // the lanes or qwords must be one whole parameter of every function the call sits in, of the slot's kind
            if (lanes != 0 || (slot->kind == VarKind::Actor && !lift_kind_off("funcall_fparam_actor_owned"))) {
                if (!every_caller_owns(v.id, from_offset, *slot)) {
                    why_ = "flow: FUNCALL body " + execute_name(v.id) + " forwards parameter bytes " + std::to_string(from_offset) + ".." +
                           std::to_string(from_offset + slot->size) + ", which are not one whole parameter of its function of that kind";
                    return false;
                }
            }
        }
        // An output copied into a variable once the call returns: the variable reads the call's `out.<param>`,
        // a Set Variable on the call's output pin in the editor. It must be one whole slot of the callee's kind.
        for (const CallArg& c : whole_slot_copies(v.copies, slots)) {
            const auto slot = std::find_if(slots.begin(), slots.end(), [&](const ParamSlot& s) { return s.offset == c.offset && s.size == c.size; });
            if (c.fparam) {
                // An output copied into the caller's own block: the function the call sits in returns it, a Set
                // Function Output on the call's output pin in the editor.
                if (lift_kind_off("call_output_param") || slot == slots.end() || !every_caller_owns(v.id, *c.fparam, *slot)) {
                    why_ = "flow: FUNCALL body " + execute_name(v.id) + " copies a call output into its function's parameter bytes " +
                           std::to_string(*c.fparam) + ".." + std::to_string(*c.fparam + c.size) +
                           ", which are not one whole parameter of the callee's kind and of every function the call sits in";
                    return false;
                }
                set_port(n, "out." + hex16(slot->name) + ".fparam", *c.fparam);
                continue;
            }
            const ScriptVariable* var = var_ref(c.var);
            if (var == nullptr) var = add_unlifted(c.var);
            if (lift_kind_off("call_output_store") || slot == slots.end() || var == nullptr || var->ref.var_kind != slot->kind) {
                why_ = "flow: FUNCALL body " + execute_name(v.id) + " copies a call output into " + c.var +
                       ", which is not one whole parameter of the callee's kind";
                return false;
            }
            const std::string body = execute_name(v.id);
            std::erase_if(g_.variable_writes, [&](const VariableWriteEdge& w) { return w.body == body && w.referent.name == c.var; });
            g_.variable_port_edges.push_back({var->ref, {NodeId{v.id}, "out." + hex16(slot->name)}});
        }
        order_computed_texts(v, slots);
        n.type_class = "FLOW_CALLFUNCTION";
        set_port(n, "call.function", callee);
        return true;
    }

    // Texts computed by accessors the call's body inlined leave no accessor call to order by: stock evaluates each
    // just before it copies the text into its parameter, so the accessors run in the order of the copies.
    void order_computed_texts(const BodyFacts& v, const std::vector<ParamSlot>& slots) {
        const auto ordered = [&](const AccessorOrder& o) { return o.node.raw == v.id; };
        if (lift_kind_off("funcall_text_order") || std::any_of(g_.accessor_orders.begin(), g_.accessor_orders.end(), ordered)) return;
        AccessorOrder order{NodeId{v.id}, {}};
        for (const CallArg& a : v.args) {
            const auto slot = std::find_if(slots.begin(), slots.end(), [&](const ParamSlot& s) { return s.offset == a.offset && s.size == a.size; });
            if (a.computed && slot != slots.end() && slot->kind == VarKind::String)
                order.ports.push_back("params_" + std::to_string(slot - slots.begin()) + "_stringvalue");
        }
        if (order.ports.size() > 1) g_.accessor_orders.push_back(std::move(order));
    }

    // The node's kept accessor for `input` reads lanes x, y and z of one node's `output` and nothing else
    // (the evaluation its body inlined): those three roots become one edge from that node's whole output.
    bool wire_inlined_output(u64 node, const std::string& input, const std::string& output) {
        const std::optional<std::string> source = inlined_output_source(node, input, output);
        constexpr std::string_view prefix = "node_";
        u64 hash = 0;
        if (!source || !source->starts_with(prefix) || source->size() != prefix.size() + 8 ||
            std::from_chars(source->data() + prefix.size(), source->data() + source->size(), hash, 16).ptr != source->data() + source->size())
            return false;
        const NodeInstance* from = nullptr;
        for (const NodeInstance& n : g_.nodes) {
            if (n.id.node_hash() != hash) continue;
            if (from != nullptr) return false;
            from = &n;
        }
        if (from == nullptr) return false;
        std::erase_if(g_.expression_roots, [&](const ExpressionRoot& r) { return r.dst.node.raw == node && r.dst.port.starts_with(input); });
        g_.data_edges.push_back({PortRef{from->id, output}, PortRef{NodeId{node}, input}});
        return true;
    }

    // The node's kept accessor for `input` copies output `output` of one `cls` node whole (an actor): the data
    // lift's one edge into that input, with no root or variable read beside it, is the evaluation its body inlined.
    bool inlined_actor_output(u64 node, const std::string& input, const std::string& output, const std::string& cls) const {
        const DataEdge* edge = lone_input_edge(node, input);
        if (edge == nullptr || edge->src.port != output) return false;
        const auto from = std::find_if(g_.nodes.begin(), g_.nodes.end(), [&](const NodeInstance& n) { return n.id == edge->src.node; });
        return from != g_.nodes.end() && from->type_class == cls;
    }

    // The data lift's one edge into `input`, with no root or variable read beside it; none otherwise.
    const DataEdge* lone_input_edge(u64 node, const std::string& input) const {
        const DataEdge* edge = nullptr;
        for (const DataEdge& e : g_.data_edges) {
            if (e.dst.node.raw != node || e.dst.port != input) continue;
            if (edge != nullptr) return nullptr;
            edge = &e;
        }
        const auto into = [&](const PortRef& dst) { return dst.node.raw == node && dst.port.starts_with(input); };
        if (std::any_of(g_.expression_roots.begin(), g_.expression_roots.end(), [&](const ExpressionRoot& r) { return into(r.dst); }) ||
            std::any_of(g_.variable_port_edges.begin(), g_.variable_port_edges.end(), [&](const VariablePortEdge& r) { return into(r.dst); }))
            return nullptr;
        return edge;
    }

    std::optional<std::string> inlined_output_source(u64 node, const std::string& input, const std::string& output) const {
        std::string source;
        unsigned seen = 0;
        for (const ExpressionRoot& r : g_.expression_roots) {
            if (r.dst.node.raw != node || !r.dst.port.starts_with(input)) continue;
            if (r.dst.port.size() != input.size() + 2 || r.dst.port[input.size()] != '.') return std::nullopt;
            const char lane = r.dst.port.back();
            constexpr std::string_view head = "op:f;port ";
            const std::size_t space = r.body.find(' ', head.size());
            if ((lane != 'x' && lane != 'y' && lane != 'z') || !r.body.starts_with(head) || space == std::string::npos ||
                r.body.substr(space + 1) != output + "." + lane)
                return std::nullopt;
            const std::string from = r.body.substr(head.size(), space - head.size());
            const unsigned bit = 1u << (lane - 'x');
            if ((!source.empty() && from != source) || (seen & bit) != 0) return std::nullopt;
            source = from;
            seen |= bit;
        }
        if (seen != 7) return std::nullopt;
        return source;
    }

    // The node's kept accessor for `input` is a lone `fparam` leaf at `offset`: the read its body inlined.
    bool inlined_parameter_root(u64 node, const std::string& input, u64 offset) const {
        const PortRef dst{NodeId{node}, input};
        std::size_t roots = 0;
        bool leaf = false;
        for (const ExpressionRoot& r : g_.expression_roots) {
            if (!(r.dst == dst)) continue;
            ++roots;
            const std::string t = r.body.size() < 4 ? std::string() : r.body.substr(3, 1);
            leaf = !t.empty() && r.body == "op:" + t + ";fparam " + t + " " + std::to_string(offset);
        }
        return roots == 1 && leaf;
    }

    bool vector_fed(u64 id) const {
        const auto into = [&](const PortRef& dst) { return dst.node.raw == id && dst.port.starts_with("value"); };
        return std::any_of(g_.expression_roots.begin(), g_.expression_roots.end(), [&](const ExpressionRoot& r) { return into(r.dst); }) ||
               std::any_of(g_.data_edges.begin(), g_.data_edges.end(), [&](const DataEdge& e) { return into(e.dst); }) ||
               std::any_of(g_.variable_port_edges.begin(), g_.variable_port_edges.end(), [&](const VariablePortEdge& e) { return into(e.dst); });
    }

    // A vector output whose stored lanes are the node's own `value` accessor, inlined: one constant root per
    // lane (`value.x` ..) holding the very bits the body stores, and nothing else into the node.
    bool constant_lane_roots(const BodyFacts& v) const {
        if (v.out_lanes.empty() || !v.param_size || *v.param_size != 4 * v.out_lanes.size() || lift_kind_off("function_output_vector")) return false;
        std::size_t roots = 0;
        for (const ExpressionRoot& r : g_.expression_roots) {
            if (r.dst.node.raw != v.id) continue;
            const std::size_t lane = r.dst.port.size() == 7 && r.dst.port.starts_with("value.") ? std::string_view("xyzw").find(r.dst.port[6])
                                                                                                 : std::string_view::npos;
            char want[24];
            if (lane < v.out_lanes.size()) std::snprintf(want, sizeof want, "op:f;f %08x", static_cast<unsigned>(v.out_lanes[lane]));
            if (lane >= v.out_lanes.size() || r.body != want) return false;
            ++roots;
        }
        return roots == v.out_lanes.size() && std::none_of(g_.data_edges.begin(), g_.data_edges.end(), [&](const DataEdge& e) { return e.dst.node.raw == v.id; });
    }

    // Whether the function output at (offset, size) is a real2/3/4 in every module function that has one
    // there.
    bool vector_output(u64 offset, u64 size) const {
        bool found = false;
        for (const auto& [name, slots] : param_slots_) {
            for (const ParamSlot& s : slots) {
                if (s.offset != offset || s.size != size) continue;
                if (s.kind != VarKind::Real2 && s.kind != VarKind::Real3 && s.kind != VarKind::Real4) return false;
                found = true;
            }
        }
        return found;
    }

    // A variable set from the function's parameter. The data lift saw the stores, and names their source
    // as the node's own value accessor when the image keeps one (a lone `fparam` leaf at the same offset,
    // or the accessor itself when the op lift could not read it, e.g. a 24-byte actor return) or as unknown. The body's write edges become one copy from the parameter block, and that accessor's
    // root goes with them: the body never calls it.
    // The value letter of the function output at (offset, size) in `node`, the one every module function
    // that runs the node agrees on there. The body does not say which function it runs in, so that is read
    // from the exits: the functions whose start node reaches it and have a parameter there, or every
    // function when none does (a type every function agrees on is kept).
    std::optional<char> output_type(u64 node, u64 offset, u64 size) const {
        const auto has_slot = [&](u64 name) {
            const std::vector<ParamSlot>& slots = param_slots_.at(name);
            return std::any_of(slots.begin(), slots.end(), [&](const ParamSlot& s) { return s.offset == offset && s.size == size; });
        };
        const auto runs = [&](u64 name) { return function_nodes_.at(name).count(node) != 0 && has_slot(name); };
        const bool reached = !lift_kind_off("function_output_reaching_type") &&
                             std::any_of(param_slots_.begin(), param_slots_.end(), [&](const auto& f) { return runs(f.first); });
        std::optional<char> found;
        for (const auto& [name, slots] : param_slots_) {
            if (reached && !runs(name)) continue;
            for (const ParamSlot& s : slots) {
                if (s.offset != offset || s.size != size) continue;
                const char letter = s.kind == VarKind::Int ? 'i' : s.kind == VarKind::Real ? 'f' : s.kind == VarKind::Flag ? 'b' : s.kind == VarKind::Symbol ? 'q' : 0;
                if (letter == 0 || (found && *found != letter)) return std::nullopt;
                found = letter;
            }
        }
        return found;
    }

    bool read_parameter(const BodyFacts& v) {
        const std::string body = execute_name(v.id);
        const PortRef value{NodeId{v.id}, "value"};
        const auto parameter_leaf = [&](const ExpressionRoot& r) {
            if (r.body.size() < 4) return false;
            const std::string t = r.body.substr(3, 1);
            return r.body == "op:" + t + ";fparam " + t + " " + std::to_string(*v.param_offset);
        };
        // an actor parameter: the recognizer read the nodeid copy and the -1 index words (bytes 8..14)
        const bool actor_parameter = v.param_var.starts_with("variable_actor_") && v.param_size && *v.param_size == 8;
        if (actor_parameter && lift_kind_off("function_output_actor_parameter")) return false;
        // stock names the actor form's input `newnodeid`, so its root is found by what it reads
        const auto root = std::find_if(g_.expression_roots.begin(), g_.expression_roots.end(), [&](const ExpressionRoot& r) {
            return actor_parameter ? r.dst.node.raw == v.id && parameter_leaf(r) : r.dst == value;
        });
        // a vector parameter: one root per lane, `value.x` .. reading the parameter's floats in lane order
        // a rotation parameter is copied as its four numbers, like a real4
        const bool rotation = v.param_var.starts_with("variable_rotation_") && !lift_kind_off("function_output_rotation_parameter");
        const u32 lanes = rotation ? 4 : vector_lanes(v.param_var);
        u32 lanes_seen = 0;
        bool lanes_read = lanes > 0 && root == g_.expression_roots.end();
        for (const ExpressionRoot& r : g_.expression_roots) {
            if (!lanes_read || r.dst.node.raw != v.id || !r.dst.port.starts_with("value.")) continue;
            const std::size_t lane = r.dst.port.size() == 7 ? std::string_view("xyzw").find(r.dst.port[6]) : std::string_view::npos;
            const u32 bit = lane < lanes ? 1u << lane : 0;
            lanes_read = bit != 0 && !(lanes_seen & bit) &&
                         r.body == "op:f;fparam f " + std::to_string(*v.param_offset + 4 * lane);
            lanes_seen |= bit;
        }
        lanes_read = lanes_read && lanes_seen == (1u << lanes) - 1;
        const std::string accessor_name =
            "expression_" + body.substr(13) + "_" + (root != g_.expression_roots.end() ? root->dst.port : std::string("value"));
        const bool dead_root = lanes_read || (root != g_.expression_roots.end() && (parameter_leaf(*root) || root->body == accessor_name));
        const auto written = std::find_if(g_.variable_writes.begin(), g_.variable_writes.end(),
                                          [&](const VariableWriteEdge& w) { return w.body == body; });
        if (written == g_.variable_writes.end() || !v.param_size) return false;
        for (const VariableWriteEdge& w : g_.variable_writes) {
            if (w.body != body) continue;
            const bool accessor = w.source.kind == PlaceKind::Expression && w.source.name == accessor_name && dead_root;
            // the data lift states the -1's register width (0FFFFh in 32 bits), not the 16-bit store's
            const bool index_fill = actor_parameter && w.source.kind == PlaceKind::Const && w.source.at >= 8 &&
                                    w.source.at < 14 && (w.source.bits & 0xFFFF) == 0xFFFF;
            if (w.referent.name != v.param_var || (w.source.kind != PlaceKind::Unknown && !accessor && !index_fill)) return false;
        }
        VariableWriteEdge copy = *written;
        copy.source = {};
        copy.source.kind = PlaceKind::Param;
        copy.source.bits = *v.param_offset;
        copy.source.width = static_cast<u32>(*v.param_size);
        std::erase_if(g_.variable_writes, [&](const VariableWriteEdge& w) { return w.body == body; });
        if (lanes_read) {
            std::erase_if(g_.expression_roots, [&](const ExpressionRoot& r) { return r.dst.node.raw == v.id && r.dst.port.starts_with("value."); });
        } else if (dead_root) {
            g_.expression_roots.erase(root);
        }
        g_.variable_writes.push_back(std::move(copy));
        return true;
    }

    // Stock's actor Set Variable from an engine expression: the `newnodeid` accessor returns the node id,
    // stored whole, then 16-bit -1 stores at bytes 8, 10 and 12 (idx, poolidx, genidx's low half). It is
    // lifted as the plain `value` write of an 8-byte result, which codegen_vars stores in that form.
    void actor_nodeid_write(u64 node) {
        if (lift_kind_off("set_variable_actor_nodeid")) return;
        const std::string body = execute_name(node);
        const std::string accessor = "expression_" + body.substr(13) + "_newnodeid";
        const PortRef from{NodeId{node}, "newnodeid"};
        const PortRef value{NodeId{node}, "value"};
        const VariableWriteEdge* copy = nullptr;
        u32 fills = 0;
        for (const VariableWriteEdge& w : g_.variable_writes) {
            if (w.body != body) continue;
            if (!w.referent.name.starts_with("variable_actor_")) return;
            const Place& s = w.source;
            if (s.kind == PlaceKind::Expression && s.name == accessor && copy == nullptr) {
                copy = &w;
            } else if (s.kind == PlaceKind::Const && (s.at == 8 || s.at == 10 || s.at == 12) && (s.bits & 0xFFFF) == 0xFFFF) {
                fills |= 1u << (s.at - 8) / 2;   // the lift states the register's width, not the 16-bit store's
            } else {
                return;
            }
        }
        if (copy == nullptr || fills != 0b111 ||
            std::any_of(g_.variable_writes.begin(), g_.variable_writes.end(),
                        [&](const VariableWriteEdge& w) { return w.body == body && w.referent.name != copy->referent.name; }))
            return;
        const bool value_fed = std::any_of(g_.data_edges.begin(), g_.data_edges.end(), [&](const DataEdge& e) { return e.dst == value; }) ||
                               std::any_of(g_.expression_roots.begin(), g_.expression_roots.end(), [&](const ExpressionRoot& r) { return r.dst == value; });
        if (value_fed) return;
        VariableWriteEdge write = *copy;
        write.source.name = "expression_" + body.substr(13) + "_value";
        write.source.width = 8;
        std::erase_if(g_.variable_writes, [&](const VariableWriteEdge& w) { return w.body == body; });
        g_.variable_writes.push_back(std::move(write));
        for (DataEdge& e : g_.data_edges) {
            if (e.dst == from) e.dst = value;
        }
        for (ExpressionRoot& r : g_.expression_roots) {
            if (r.dst == from) r.dst = value;
        }
    }

    bool writes_variable(u64 node) const {
        const std::string body = execute_name(node);
        return std::any_of(g_.variable_writes.begin(), g_.variable_writes.end(),
                           [&](const VariableWriteEdge& w) { return w.body == body; });
    }

    bool writes_expression(u64 node) const {
        const std::string body = execute_name(node);
        for (const VariableWriteEdge& w : g_.variable_writes) {
            if (w.body == body && w.source.kind == PlaceKind::Expression) return true;
        }
        return false;
    }

    bool apply_node(NodeInstance& n, const BodyFacts& v, bool autorun, bool listener, FlowApplied& out);

    // A Play Timeline step nothing else in the module names: stock compiled it no body, no execute_node
    // case and no next_node row, so its thread ends on its first run (execute_node's default 0, then
    // next_node's -1). It is the body-less step FLOW_NOBODY stands for, with no exit.
    // An entry step that leads nowhere has no next_node row either, and is declared the same way.
    bool declare_unrouted_steps(const FlowFacts& f) {
        std::set<u64> steps;
        if (!lift_kind_off("entry_unrouted_step")) {
            for (const std::vector<u64>* entries : {&f.header.autorun, &f.header.initialize, &f.header.run}) {
                std::copy_if(entries->begin(), entries->end(), std::inserter(steps, steps.end()), [&](u64 id) { return !nodes_.count(id); });
            }
        }
        for (const FlowNodeRow& row : f.nodes.nodes) {
            if (row.kind != "SPAWN_WAIT" || lift_kind_off("spawn_wait_bodiless_step")) continue;
            BodyFacts v;
            if (!read_body(row, v, why_)) return false;
            for (const u64 target : v.spawn_nodes) {
                if (!nodes_.count(target)) steps.insert(target);
            }
        }
        if (steps.empty()) return true;
        for (const u64 raw : steps) {
            NodeInstance step;
            step.id = NodeId{raw};
            const auto at = std::upper_bound(g_.nodes.begin(), g_.nodes.end(), step,
                                             [](const NodeInstance& a, const NodeInstance& b) { return node_id_less(a.id, b.id); });
            g_.nodes.insert(at, std::move(step));
        }
        nodes_.clear();
        for (NodeInstance& n : g_.nodes) nodes_[n.id.raw] = &n;
        return true;
    }

    ScriptGraph&                           g_;
    std::string&                           why_;
    std::map<u64, NodeInstance*>           nodes_;
    std::map<u64, std::vector<ParamSlot>>  param_slots_;
    std::map<u64, std::set<u64>>           function_nodes_;   // by function name: the nodes its start reaches over the exits
    std::map<std::string, std::vector<const FlowResume*>> resumes_;   // by the counter they increment
    std::map<u64, u64>                     repeat_slots_;   // a repeat's counter offset in the thread data
    std::map<u64, u64>                     join_slots_;   // a join's counter offset in the thread data
};

bool FlowApplier::apply_node(NodeInstance& n, const BodyFacts& v, bool autorun, bool listener, FlowApplied& out) {
    const std::string& kind = v.kind;
    const auto branch = [&]() {
        if (!v.pin_true) return missing(v, "pin_true");
        if (!v.pin_false) return missing(v, "pin_false");
        n.type_class = "FLOW_BRANCH";
        set_port(n, "pin_true", *v.pin_true);
        set_port(n, "pin_false", *v.pin_false);
        set_port(n, "negate", v.negate ? 1 : 0);
        return true;
    };
    if (kind == "STUB") {
        if (!v.pin) return missing(v, "pin");
        n.type_class = autorun ? "FLOW_AUTORUN" : listener ? "FLOW_ONEVENT" : "FLOW_EXIT";
        set_port(n, "pin", *v.pin);
    } else if (kind == "COND_VAR") {
        if (!branch()) return false;
        return read_var(v.id, v.var, "condition");
    } else if (kind == "COND_EXPR") {
        // the branch tests what the node's own `condition` accessor returns
        if (!branch()) return false;
        set_port(n, "condition.expression", 1);
        if (v.inlined) out.inlined_branches.insert(v.id);
    } else if (kind == "FORK") {
        if (!v.pin) return missing(v, "pin");
        if (!v.fork_pin) return missing(v, "fork_pin");
        n.type_class = "FLOW_FORK";
        set_port(n, "pin", *v.pin);
        set_port(n, "fork.pin", *v.fork_pin);
        if (v.fork_count) set_port(n, "fork.count", *v.fork_count);
    } else if (kind == "WAIT_UNTIL") {
        if (!v.pin) return missing(v, "pin");
        n.type_class = "FLOW_WAITUNTIL";
        set_port(n, "pin", *v.pin);
        set_port(n, "condition.expression", 1);
    } else if (kind == "EVENT_SEND" || kind == "EVENT_SEND_INLINED") {
        if (!v.pin) return missing(v, "pin");
        n.type_class = "FLOW_SENDEVENT";
        set_port(n, "pin", *v.pin);
        if (kind == "EVENT_SEND_INLINED") set_port(n, "dispatch.inline", 1);
        if (v.event_name_accessor) {
            if (!accessor_fed(v.id, "name")) {
                why_ = "flow: " + execute_name(v.id) + " sends the name its `name` accessor returns, which nothing lifted computes";
                return false;
            }
            set_port(n, "name.expression", 1);
        }
        const std::pair<const char*, const std::optional<u64>*> fields[] = {
            {v.event_name_accessor ? nullptr : "name", &v.event_name}, {"component", &v.event_component}, {"userdata", &v.event_userdata}};
        for (const auto& [port, value] : fields) {
            if (port == nullptr) continue;
            if (!*value) {
                why_ = std::string("flow: event field ") + port + " is not a constant";
                return false;
            }
            set_port(n, port, **value);
        }
        if (v.event_actor.rfind("data->", 0) != 0 || v.event_actor_name != "event.actor.nodeid") {
            why_ = "flow: event actor is not a variable";
            return false;
        }
        return read_var(v.id, v.event_actor.substr(6), "actor");
    } else if (kind == "NODEFN" || kind == "BIND_INLINED") {
        n.type_class = v.cls;
    } else if (kind == "VARWRITE_DI") {
        actor_nodeid_write(v.id);
        n.type_class = "FLOW_SETVARIABLE";
        set_port(n, "delayinit", 1);
    } else if ((kind == "SWITCH_VAR" || kind == "SWITCH_EXPR") && v.cases) {
        if (!v.switch_default) return missing(v, "default");
        n.type_class = "FLOW_SWITCH";
        set_port(n, "switch.default", *v.switch_default);
        set_port(n, "switch.count", v.cases->size());
        for (std::size_t i = 0; i < v.cases->size(); ++i) {
            set_port(n, "switch.key." + std::to_string(i), (*v.cases)[i].key);
            set_port(n, "switch.pin." + std::to_string(i), (*v.cases)[i].pin);
        }
        if (kind == "SWITCH_VAR") return read_var(v.id, v.var, "value");
        // the switch keys on what the node's own `condition` accessor returns
        set_port(n, "value.expression", 1);
    } else if (kind == "SPAWN_WAIT") {
        if (v.spawn_nodes.empty() || v.spawn_nodes.size() != v.spawn_skip.size()) return missing(v, "nodes and skip lists");
        for (const u64 target : v.spawn_nodes) {
            if (!nodes_.count(target)) {
                why_ = "flow: SPAWN_WAIT body " + execute_name(v.id) + " starts a thread at " + hex16(target) +
                       ", which is not a node of the graph";
                return false;
            }
        }
        n.type_class = "FLOW_SPAWNWAIT";
        set_port(n, "spawn.count", v.spawn_nodes.size());
        for (std::size_t i = 0; i < v.spawn_nodes.size(); ++i) {
            set_port(n, "spawn.node." + std::to_string(i), v.spawn_nodes[i]);
            set_port(n, "spawn.skip." + std::to_string(i), v.spawn_skip[i]);
        }
    } else if ((kind == "SPAWN" || kind == "EXPR_DEP") && v.ext_function && (v.ext_target || !v.ext_target_var.empty())) {
        n.type_class = "FLOW_CALLEXTERNAL";
        set_port(n, "external.function", *v.ext_function);
        if (v.ext_target) set_port(n, "external.target", *v.ext_target);
        else if (!read_var(v.id, v.ext_target_var, "external.target")) return false;
        set_port(n, "external.wait", v.ext_wait ? 1 : 0);
        if (v.ext_flag) set_port(n, "external.flag", 1);
        set_port(n, "external.count", v.ext_args.size());
        for (std::size_t i = 0; i < v.ext_args.size(); ++i) {
            const ExternalArg& a = v.ext_args[i];
            const std::string port = "external.arg." + std::to_string(i);
            set_port(n, port + ".name", a.name);
            set_port(n, port + ".size", a.size);
            if (a.text) {
                const u64 key = std::max<u64>(g_.literal_pool.empty() ? 0 : g_.literal_pool.rbegin()->first + 1, u64{1} << 32);
                g_.literal_pool.emplace(key, *a.text);
                n.port_values.emplace_back(port, ConstValue{true, key});
            } else if (!a.lanes.empty()) {
                const VarKind lane_kind = a.lanes.size() == 3 ? VarKind::Real3 : VarKind::Real4;
                const std::string input = detail::vector_param_input(i, lane_kind);
                std::erase_if(g_.expression_roots, [&](const ExpressionRoot& r) { return r.dst.node == n.id && r.dst.port.starts_with(input); });
                for (std::size_t lane = 0; lane < a.lanes.size(); ++lane) {
                    char leaf[24];
                    std::snprintf(leaf, sizeof leaf, "op:f;f %08x", static_cast<unsigned>(a.lanes[lane]));
                    g_.expression_roots.push_back({PortRef{n.id, input + "." + "xyzw"[lane]}, leaf});
                }
                set_port(n, port + ".components", static_cast<u64>(lane_kind));
            } else if (!a.expr.empty() && a.output.empty() && a.size >= 12 && a.size <= 16) {
                if (!vector_argument(n, i, a.expr)) return false;
            } else if (!a.expr.empty()) {
                const auto input = detail::parse_external_param_input(a.expr);
                if (!input || input->first != i || input->second->size != a.size) {
                    why_ = "flow: body " + execute_name(v.id) + " passes argument " + std::to_string(i) + " from `" + a.expr +
                           "`, which is not its " + std::to_string(a.size) + "-byte params input";
                    return false;
                }
                if (!a.output_class.empty()) {
                    if ((input->second->word != "actor" && input->second->word != "symbol") || !inlined_actor_output(v.id, a.expr, a.output, a.output_class)) {
                        why_ = "flow: body " + execute_name(v.id) + " passes argument " + std::to_string(i) + " as the whole output `" + a.output +
                               "` of an inlined " + a.output_class + ", which is not the one source of its kept `" + a.expr + "` accessor";
                        return false;
                    }
                } else if (!a.output.empty() && !wire_inlined_output(v.id, a.expr, a.output)) {
                    why_ = "flow: body " + execute_name(v.id) + " passes argument " + std::to_string(i) + " as the lanes of output `" +
                           a.output + "`, which its kept `" + a.expr + "` accessor does not read alone";
                    return false;
                }
                if (a.fparam && !inlined_parameter_root(v.id, a.expr, *a.fparam)) {
                    why_ = "flow: body " + execute_name(v.id) + " passes argument " + std::to_string(i) + " from parameter offset " +
                           std::to_string(*a.fparam) + ", which its kept `" + a.expr + "` accessor does not read alone";
                    return false;
                }
                set_port(n, port + ".expression", static_cast<u64>(input->second->type_code));
            } else if (a.constant) {
                set_port(n, port, *a.constant);
                drop_params_constant_roots(v.id, i, *a.constant, a.size);
            } else {
                drop_params_input_read(v.id, i, a.var);
                if (!read_var(v.id, a.var, port)) return false;
            }
        }
        // an inlined evaluation leaves no accessor call to order by: stock evaluates each computed argument
        // just before its setparam, so the accessors run in argument order
        const auto inlined = [](const ExternalArg& a) { return !a.output.empty(); };
        const auto ordered = [&](const AccessorOrder& o) { return o.node.raw == v.id; };
        const bool actor_inlined = !v.ext_actor_output.empty();
        if ((actor_inlined || std::any_of(v.ext_args.begin(), v.ext_args.end(), inlined)) &&
            std::none_of(g_.accessor_orders.begin(), g_.accessor_orders.end(), ordered)) {
            AccessorOrder order{NodeId{v.id}, {}};
            if (actor_inlined) order.ports.push_back("actor");   // evaluated before the first binding
            for (const ExternalArg& a : v.ext_args) {
                if (!a.expr.empty()) order.ports.push_back(a.expr);
            }
            g_.accessor_orders.push_back(std::move(order));
        }
        if (!v.ext_outputs.empty()) set_port(n, "external.out.count", v.ext_outputs.size());
        for (std::size_t i = 0; i < v.ext_outputs.size(); ++i) {
            const std::string port = "external.out." + std::to_string(i);
            set_port(n, port + ".name", v.ext_outputs[i].name);
            if (!read_var(v.id, v.ext_outputs[i].var, port)) return false;
        }
        if (v.ext_actor_node) {
            set_port(n, "external.actor", *v.ext_actor_node);
            return true;
        }
        if (actor_inlined) {
            if (!inlined_actor_output(v.id, "actor", v.ext_actor_output, v.ext_actor_class)) {
                why_ = "flow: body " + execute_name(v.id) + " calls into the whole output `" + v.ext_actor_output + "` of an inlined " +
                       v.ext_actor_class + ", which is not the one source of its kept `actor` accessor";
                return false;
            }
            set_port(n, "external.actor.expression", 1);
            return true;
        }
        if (v.ext_actor_accessor) {
            if (lone_input_edge(v.id, "actor") == nullptr) {
                why_ = "flow: body " + execute_name(v.id) + " calls into the actor its `actor` accessor computes, which is not one node's output";
                return false;
            }
            set_port(n, "external.actor.expression", 1);
            return true;
        }
        if (v.ext_actor_node_fparam) {
            std::erase_if(g_.expression_roots, [&](const ExpressionRoot& r) { return r.dst == PortRef{n.id, "actor"}; });
            set_port(n, "external.actor.nodefparam", *v.ext_actor_node_fparam);
            return true;
        }
        if (v.ext_actor_fparam) {
            if (!inlined_parameter_root(v.id, "actor", *v.ext_actor_fparam)) {
                why_ = "flow: body " + execute_name(v.id) + " calls into the actor at parameter offset " + std::to_string(*v.ext_actor_fparam) +
                       ", which its kept `actor` accessor does not read alone";
                return false;
            }
            set_port(n, "external.actor.fparam", *v.ext_actor_fparam);
            return true;
        }
        return read_var(v.id, v.ext_actor_node_var.empty() ? v.ext_actor : v.ext_actor_node_var, "external.actor");
    } else if (kind == "TOGGLE") {
        // stock names a toggle's byte after its node, so codegen emits it from the node's id alone
        const std::string body = execute_name(v.id);
        if (v.member != "toggle_" + body.substr(13)) {
            why_ = "flow: " + body + " flips `" + v.member + "`, not a toggle named after its node";
            return false;
        }
        n.type_class = "FLOW_TOGGLE";
        std::erase_if(g_.variable_writes, [&](const VariableWriteEdge& w) { return w.body == body && w.referent.name == v.member; });
    } else if (kind == "LIMIT" && v.runs) {
        const std::string body = execute_name(v.id);
        if (v.member != "limit_" + body.substr(13)) {
            why_ = "flow: " + body + " counts in `" + v.member + "`, not a limit named after its node";
            return false;
        }
        n.type_class = "FLOW_LIMIT";
        set_port(n, "count", *v.runs);
        std::erase_if(g_.variable_writes, [&](const VariableWriteEdge& w) { return w.body == body && w.referent.name == v.member; });
    } else if (kind == "SHUFFLE" && v.shuffle_count) {
        // the members are named after the node, so codegen emits them from its id, count and reshuffle
        n.type_class = "FLOW_SHUFFLE";
        set_port(n, "shuffle.count", *v.shuffle_count);
        set_port(n, "shuffle.reshuffle", v.reshuffle ? 1 : 0);
        const std::string body = execute_name(v.id);
        std::erase_if(g_.variable_writes, [&](const VariableWriteEdge& w) {
            return w.body == body && w.referent.cls == ReferentClass::Shuffle && w.referent.name.ends_with("_" + body.substr(13));
        });
    } else if (kind == "RANDOM_BRANCH" && v.random_count) {
        n.type_class = "FLOW_RANDOM";
        set_port(n, "random.count", *v.random_count);
    } else if (kind == "WAIT_EVENT") {
        // stock names the counter after its node, and event_handler resumes the node on one event
        const std::string body = execute_name(v.id);
        if (v.member != "event_" + body.substr(13)) {
            why_ = "flow: " + body + " waits on `" + v.member + "`, not a counter named after its node";
            return false;
        }
        std::set<u64> events;
        std::set<std::pair<std::string, std::optional<u64>>> actors;   // each resume's actor filter, none as {"", nullopt}
        bool guarded = false;
        if (const auto it = resumes_.find(v.member); it != resumes_.end()) {
            for (const FlowResume* r : it->second) {
                events.insert(r->event);
                actors.insert({r->actor_var, r->actor_const});
                guarded = guarded || r->guarded;
            }
        }
        if (events.size() != 1 || guarded || actors.size() != 1) {
            why_ = "flow: " + body + " waits on `" + v.member + "`, which event_handler " +
                   (events.empty()       ? "never increments"
                    : guarded            ? "increments behind an actor test"
                    : events.size() != 1 ? "increments on several events"
                                         : "increments behind different actor tests");
            return false;
        }
        n.type_class = "FLOW_WAITEVENT";
        set_port(n, "event", *events.begin());
        // event_handler counts the event only when it comes from the filter's actor, as a listener's filter
        const auto& [actor_var, actor_const] = *actors.begin();
        if (actor_const) set_port(n, "actor_const", *actor_const);
        if (!actor_var.empty() && !read_var(v.id, actor_var, "actor")) return false;
        std::erase_if(g_.variable_writes, [&](const VariableWriteEdge& w) { return w.body == body && w.referent.name == v.member; });
    } else if (kind == "JOIN" && v.arrivals && v.slot) {
        n.type_class = "FLOW_JOIN";
        set_port(n, "count", *v.arrivals);
        join_slots_[v.id] = *v.slot;
    } else if (kind == "WHILE") {
        n.type_class = "FLOW_WHILE";
        ++g_.thread_sizing.while_count;
        // stock inlines the node's `condition` accessor and tests it before each spawn
        if (accessor_fed(v.id, "condition")) set_port(n, "condition.expression", 1);
    } else if (kind == "REPEAT" && v.counter_at && (!v.counted || accessor_fed(v.id, "value") || count_from_variable(v.id, "value"))) {
        n.type_class = "FLOW_REPEAT";
        repeat_slots_[v.id] = *v.counter_at;
        // no count: it repeats until its thread ends
        if (v.bound) set_port(n, "bound", *v.bound);
        else if (v.counted) set_port(n, "value.expression", 1);
    } else if (kind == "FORLOOP" && (v.bound || (v.counted && (accessor_fed(v.id, "count") || count_from_variable(v.id, "count"))))) {
        n.type_class = "FLOW_FORLOOP";
        ++g_.thread_sizing.for_count;
        if (v.bound) set_port(n, "bound", *v.bound);
        else set_port(n, "count.expression", 1);
    } else if (const std::optional<u64> unread_text = kind == "FUNCALL" && v.function ? unread_text_param(v) : std::nullopt) {
        why_ = "flow: FUNCALL body " + execute_name(v.id) + " writes text parameter " + hex16(*unread_text) +
               " by code the call lift does not read, so the call would pass an empty text";
        return false;
    } else if (kind == "FUNCALL" && v.function && lift_call(n, v)) {
        // emitted by codegen_flow as FLOW_CALLFUNCTION
    } else if (kind == "SET_BY_NAME") {
        // a Set Variable whose variable its `name` input picks: stock expands it over every variable of the
        // kind, so the node holds the kind and the value, and codegen lists the graph's variables again
        if (!v.byname_count || !v.byname_size || !v.byname_value || !v.delayinit) {
            return missing(v, "variable count, size and value, with the delayed-init yield");
        }
        if (!accessor_fed(v.id, "name")) return missing(v, "`name` accessor");
        const std::string body = execute_name(v.id);
        std::set<std::string> named;
        std::optional<VarKind> var_kind;
        for (const VariableWriteEdge& w : g_.variable_writes) {
            if (w.body != body) continue;
            const auto var = std::find_if(g_.variables.begin(), g_.variables.end(),
                                          [&](const ScriptVariable& s) { return s.ref.name == w.referent.name; });
            if (var == g_.variables.end() || !var->ref.var_kind || (var_kind && *var_kind != *var->ref.var_kind)) {
                why_ = "flow: " + body + " sets a variable by name, and `" + w.referent.name + "` is not a declared variable of its kind";
                return false;
            }
            var_kind = var->ref.var_kind;
            named.insert(w.referent.name);
        }
        if (!var_kind || named.size() != *v.byname_count) {
            why_ = "flow: " + body + " sets one of " + std::to_string(*v.byname_count) + " variables by name, but the data lift saw " +
                   std::to_string(named.size()) + " written";
            return false;
        }
        n.type_class = "FLOW_SETBYNAME";
        set_port(n, "byname.kind", static_cast<u64>(*var_kind));
        set_port(n, "byname.size", *v.byname_size);
        set_port(n, "byname.value", *v.byname_value);
        set_port(n, "byname.count", *v.byname_count);
        std::erase_if(g_.variable_writes, [&](const VariableWriteEdge& w) { return w.body == body; });
    } else if (kind == "FUNCTION_OUTPUT" && v.param_out && v.param_size && !v.out_var.empty() && v.delayinit && !writes_variable(v.id)) {
        // a function's output copied from a variable, held while a delayed init is asked for
        n.type_class = "FLOW_SETPARAM";
        set_port(n, "param.offset", *v.param_out);
        set_port(n, "param.size", *v.param_size);
        return read_var(v.id, v.out_var, "value");
    } else if (kind == "FUNCTION_OUTPUT" && v.param_out && v.param_size && v.out_const && !v.delayinit && !writes_variable(v.id) &&
               !accessor_fed(v.id, "value")) {
        // a function's output set to a constant, its value pin unwired: stock stores the bits with no
        // delayed-init yield
        const std::optional<char> type = output_type(v.id, *v.param_out, *v.param_size);
        if (!type) return missing(v, "single output type (number, flag or symbol) that every module function running it agrees on at that offset");
        n.type_class = "FLOW_SETPARAM";
        set_port(n, "param.offset", *v.param_out);
        set_port(n, "param.size", *v.param_size);
        set_port(n, "param.type", static_cast<u64>(*type));
        set_port(n, "value", *v.out_const);
    } else if (kind == "FUNCTION_OUTPUT" && v.param_out && v.param_size && !v.out_lanes.empty() && !v.delayinit && !writes_variable(v.id) &&
               !vector_fed(v.id)) {
        // a function's vector output set to constants, its value pin unwired: stock stores the lanes with no
        // delayed-init yield
        if (!vector_output(*v.param_out, *v.param_size) || *v.param_size != 4 * v.out_lanes.size()) {
            return missing(v, "real2, real3 or real4 output that every module function agrees on at that offset");
        }
        n.type_class = "FLOW_SETPARAM";
        set_port(n, "param.offset", *v.param_out);
        set_port(n, "param.size", *v.param_size);
        set_port(n, "param.type", static_cast<u64>('v'));
        for (std::size_t lane = 0; lane < v.out_lanes.size(); ++lane) set_port(n, std::string("value.") + "xyzw"[lane], v.out_lanes[lane]);
    } else if (kind == "FUNCTION_OUTPUT" && v.param_offset && read_parameter(v)) {
        // a set-variable node whose value is the parameter; the delayed-init form holds its write
        if (v.delayinit) n.type_class = "FLOW_SETVARIABLE";
    } else if (v.param_out && v.param_size && !writes_variable(v.id) &&
               ((kind == "EXPR_DEP" && v.expr_yield) ||
                (kind == "FUNCTION_OUTPUT" && v.delayinit && (accessor_fed(v.id, "value") || constant_lane_roots(v))))) {
        // a function's output set from the node's own `value` accessor (FUNCTION_OUTPUT: inlined), held
        // while a delayed init is asked for
        n.type_class = "FLOW_SETPARAM";
        set_port(n, "param.offset", *v.param_out);
        set_port(n, "param.size", *v.param_size);
        if (!v.delayinit) set_port(n, "delayinit", 1);   // run() set it for a FUNCTION_OUTPUT's delayinit field
    } else if (kind == "FUNCTION_OUTPUT" && !v.param_offset && !v.param_out && writes_expression(v.id) &&
               !lift_kind_off("function_output_expression_write")) {
        // a Set Variable inside a function whose inlined value computes from a parameter (a plain copy is
        // read_parameter's); like EXPR_DEP's, the delayed-init form yields before the write
        actor_nodeid_write(v.id);
        if (v.delayinit) {
            n.type_class = "FLOW_SETVARIABLE";
            set_port(n, "delayinit", 1);
        }
    } else if (kind == "EXPR_DEP" && writes_expression(v.id)) {
        // a set-variable node whose value is an expression accessor: S4 emits its write. One that
        // yields after the accessor is the delayed-init form, like VARWRITE_DI.
        actor_nodeid_write(v.id);
        // a value picked between two constants also shows as a store of one of them
        std::set<std::string> by_accessor;
        const auto ours = [body = execute_name(v.id)](const VariableWriteEdge& w) { return w.body == body; };
        for (const VariableWriteEdge& w : g_.variable_writes) {
            if (ours(w) && w.source.kind == PlaceKind::Expression) by_accessor.insert(w.referent.name);
        }
        std::erase_if(g_.variable_writes, [&](const VariableWriteEdge& w) {
            return ours(w) && w.source.kind == PlaceKind::RData && by_accessor.contains(w.referent.name);
        });
        if (v.expr_yield) {
            n.type_class = "FLOW_SETVARIABLE";
            set_port(n, "delayinit", 1);
        }
    } else if (kind == "VARWRITE_DELEGATE") {
        // a set-variable node that starts its variable's change listener; the counter's write is the
        // listener's, not the node's
        const std::optional<SaveCounter> c = save_counter_of(v.counter);
        if (!c || !c->variable || !v.start) return missing(v, "counter and start");
        if (!nodes_.count(*v.start)) {
            why_ = "flow: " + execute_name(v.id) + " starts its variable's listener at " + hex16(*v.start) +
                   ", which is not a node of the graph";
            return false;
        }
        const std::string body = execute_name(v.id);
        const auto ours = [&](const VariableWriteEdge& w) { return w.body == body; };
        const std::size_t counted = std::erase_if(g_.variable_writes, [&](const VariableWriteEdge& w) {
            return ours(w) && w.referent.cls == ReferentClass::VariableDelegate && w.referent.name == v.counter;
        });
        // the data lift sees the variable's store once per path into it: both arms of the listener test
        const auto value = std::find_if(g_.variable_writes.begin(), g_.variable_writes.end(), ours);
        const bool one_store = value != g_.variable_writes.end() && value->referent.name == v.var &&
                               std::all_of(value, g_.variable_writes.end(), [&](const VariableWriteEdge& w) { return !ours(w) || w == *value; });
        if (one_store) g_.variable_writes.erase(std::remove_if(std::next(value), g_.variable_writes.end(), ours), g_.variable_writes.end());
        if (counted == 0 || !one_store) {
            why_ = "flow: " + body + " writes other than `" + v.var + "` and its listener counter `" + v.counter + "`:";
            for (const VariableWriteEdge& w : g_.variable_writes) {
                if (ours(w)) why_ += " " + w.referent.name;
            }
            why_ += " (" + std::to_string(counted) + " counter writes)";
            return false;
        }
        set_port(n, "delegate.node", c->group);
        set_port(n, "delegate.key", c->key);
        set_port(n, "delegate.start", *v.start);
    } else if (kind == "VARWRITE_STRING" && writes_variable(v.id)) {
        // a text copied into a string variable: a set-variable node like VARWRITE
    } else if (kind != "VARWRITE") {
        n.type_class = "UNEMITTED_" + kind;
    }
    return true;
}

bool FlowApplier::run(const FlowFacts& f, FlowApplied& out) {
    if (const std::string unrecognized = unrecognized_summary(f.nodes); !unrecognized.empty()) {
        why_ = unrecognized;
        return false;
    }
    if (!f.header.residue.empty() || !f.table_residue.empty()) {
        const std::string& first = f.header.residue.empty() ? f.table_residue.front() : f.header.residue.front();
        why_ = "flow: graph-level residue (event_handler/init_autorun/function shape not modelled): " + first;
        return false;
    }
    g_.thread_sizing.thread_count = f.header.thread_count.value_or(0);
    g_.thread_sizing.thread_data_count = f.header.thread_data_count.value_or(0);

    for (const FlowFunction& fn : f.functions) {
        FunctionDefinition def{};
        def.name_hash = fn.name;
        def.start_node = NodeId{fn.start};
        def.concurrency_k = fn.limit;
        def.full_start = NodeId{fn.full_start};
        def.full_k = fn.full_limit;
        def.display = fn.display;
        def.accepted = fn.accepted;
        std::vector<ParamSlot>& slots = param_slots_[fn.name];
        for (const FlowParam& p : fn.params) {
            def.params.push_back({p.name, p.kind, p.actor_name});
            slots.push_back({p.name, p.offset, p.size, p.kind});
        }
        g_.functions.push_back(std::move(def));
    }
    std::map<u64, std::vector<u64>> exits;
    for (const ExecutionEdge& e : g_.execution_edges) exits[e.from.raw].push_back(e.to.raw);
    for (const FlowFunction& fn : f.functions) {
        std::set<u64>& reached = function_nodes_[fn.name];
        std::vector<u64> todo{fn.start};
        if (fn.full_limit != 0) todo.push_back(fn.full_start);
        while (!todo.empty()) {
            const u64 node = todo.back();
            todo.pop_back();
            if (!reached.insert(node).second) continue;
            if (const auto next = exits.find(node); next != exits.end()) todo.insert(todo.end(), next->second.begin(), next->second.end());
        }
    }

    const std::set<u64> autorun(f.header.autorun.begin(), f.header.autorun.end());
    std::map<u64, std::vector<const FlowListener*>> listeners;
    for (const FlowListener& l : f.listeners) {
        if (listeners[l.node].empty()) g_.listener_order.push_back(NodeId{l.node});
        listeners[l.node].push_back(&l);
    }

    if (!declare_unrouted_steps(f)) return false;

    for (const FlowResume& r : f.resumes) resumes_[r.counter].push_back(&r);
    std::set<u64> bodies;
    for (const FlowNodeRow& row : f.nodes.nodes) {
        BodyFacts v;
        if (!read_body(row, v, why_)) return false;
        if (v.kind == "EVENT_SEND_INLINED" && !name_inlined_send(v, f.listeners)) return false;
        bodies.insert(v.id);
        const auto it = nodes_.find(v.id);
        if (it == nodes_.end()) {
            if (autorun.count(v.id) || listeners.count(v.id)) {
                why_ = "flow: an entry node has no node in the lift";
                return false;
            }
            continue;
        }
        NodeInstance& n = *it->second;
        // a Bind node keeps the class its lift gave it; the flow facts add only its delayed-init yield
        // an EXPR_DEP row marks only the early yield: flow_facts.py has no delayinit field for that kind
        if (v.delayinit || v.delayinit_early) set_port(n, "delayinit", 1);
        // a bound node fills its inputs, yields, then runs
        if (v.yield_after_inputs && !n.type_class.empty()) set_port(n, "delayinit", 1);
        if (v.delayinit_early) set_port(n, "delayinit_early", 1);
        if (!n.type_class.empty()) continue;
        if (!apply_node(n, v, autorun.count(v.id) > 0, listeners.count(v.id) > 0, out)) return false;
    }
    // A node the shipped module has no execute_node body for: its dispatcher falls through to pin 0.
    for (NodeInstance& n : g_.nodes) {
        if (n.type_class.empty() && !bodies.count(n.id.raw)) n.type_class = "FLOW_NOBODY";
    }
    for (const auto& [node, at_node] : listeners) {
        const auto it = nodes_.find(node);
        if (it == nodes_.end()) {
            why_ = "flow: an entry node has no node in the lift";
            return false;
        }
        NodeInstance& n = *it->second;
        for (std::size_t k = 0; k < at_node.size(); ++k) {
            // Stock may start several listeners at one node: the first keeps `listen.*`, the next `listen.<k>.*`.
            const std::string listen = k == 0 ? "listen." : "listen." + std::to_string(k) + ".";
            const FlowListener* l = at_node[k];
            FlowEvent e{l->event, {}, l->component, l->actor_const};
            set_port(n, listen + "event", e.name);
            set_port(n, listen + "limit", l->limit);
            if (l->once) set_port(n, listen + "once", 1);
            if (e.component) set_port(n, listen + "component", *e.component);
            if (e.actor_const) set_port(n, listen + "actor_const", *e.actor_const);
            if (l->gate == "shouldexecute" && l->gate_node) {
                if (!nodes_.count(*l->gate_node)) {
                    why_ = "flow: a listener's gate node has no node in the lift";
                    return false;
                }
                set_port(n, listen + "gate.by", *l->gate_node);
                e.gated = true;
            } else if (l->gate == "shouldexecute") {
                set_port(n, listen + "gate.expression", 1);
                e.gated = true;
            } else if (!l->gate.empty()) {
                why_ = "flow: listener gate `" + l->gate + "` is not modelled";
                return false;
            }
            if (!l->actor_var.empty()) {
                e.actor_var = l->actor_var;
                if (!read_var(node, l->actor_var, listen + "actor")) return false;
            }
            // the node's `component` or `actor` accessor, which the listener calls on the started thread
            for (const std::string port : {"component", "actor"}) {
                if (!(port == "actor" ? l->actor_expression : l->component_expression)) continue;
                const auto into_port = [&](const PortRef& dst) { return dst.node.raw == node && dst.port == port; };
                const bool wired = std::any_of(g_.data_edges.begin(), g_.data_edges.end(), [&](const DataEdge& d) { return into_port(d.dst); }) ||
                                   std::any_of(g_.expression_roots.begin(), g_.expression_roots.end(),
                                               [&](const ExpressionRoot& r) { return into_port(r.dst); });
                if (k != 0 || !wired) {
                    why_ = "flow: a listener filters on its node's `" + port + "` accessor, which the lift did not read";
                    return false;
                }
                set_port(n, listen + port + ".expression", 1);
            }
            if (!l->component_var.empty()) {
                e.component_var = l->component_var;
                if (!read_var(node, l->component_var, listen + "component")) return false;
            }
            out.events.push_back(std::move(e));
        }
    }
    // Stock's counters where they differ from codegen's default (`event_<listener>`), and those no
    // listener counts with, so save and load write the stream stock writes.
    std::set<std::string_view> counted;
    for (const FlowListener& l : f.listeners) {
        counted.insert(l.counter);
        std::optional<SaveCounter> c = save_counter_of(l.counter);
        if (!c || (c->group == 0 && c->key == l.node)) continue;
        c->node = l.node;
        g_.save_counters.push_back(*c);
    }
    for (const std::string& member : f.counter_members) {
        if (!counted.count(member)) g_.save_counters.push_back(*save_counter_of(member));
    }
    // A body that starts a listener (an inlined Send Event) names its counter, which codegen emits as
    // that listener's own counter, not a variable of the graph.
    std::erase_if(g_.variables, [&](const ScriptVariable& v) { return v.ref.cls == ReferentClass::Event && counted.count(v.ref.name); });
    // Stock lays the join counters first in the thread data, from offset 12 and ascending by node, and
    // codegen does the same; a counter anywhere else is not stock's layout.
    u64 join_slot = 12;
    for (const auto& [id, slot] : join_slots_) {
        if (slot != join_slot) {
            why_ = "flow: " + execute_name(id) + " counts its arrivals at thread-data offset " + std::to_string(slot) +
                   ", not at " + std::to_string(join_slot) + " where stock's layout puts it";
            return false;
        }
        join_slot += 4;
    }
    // A toggle's byte, a limit's counter and a wait-for-event's counter are their node's state, which codegen emits with the node.
    std::set<std::string> toggles, limits, waits, shuffles;
    for (const NodeInstance& n : g_.nodes) {
        if (n.type_class == "FLOW_TOGGLE") toggles.insert("toggle_" + execute_name(n.id.raw).substr(13));
        if (n.type_class == "FLOW_LIMIT") limits.insert("limit_" + execute_name(n.id.raw).substr(13));
        if (n.type_class == "FLOW_WAITEVENT") waits.insert("event_" + execute_name(n.id.raw).substr(13));
        if (n.type_class == "FLOW_SHUFFLE") {
            const std::string id = execute_name(n.id.raw).substr(13);
            for (const char* member : {"shuffle_idx_", "shuffle_rng_", "shuffle_out_"}) shuffles.insert(member + id);
        }
    }
    std::erase_if(g_.variables, [&](const ScriptVariable& v) { return v.ref.cls == ReferentClass::Event && waits.count(v.ref.name); });
    std::erase_if(g_.variables, [&](const ScriptVariable& v) { return v.ref.cls == ReferentClass::Toggle && toggles.count(v.ref.name); });
    std::erase_if(g_.variables, [&](const ScriptVariable& v) { return v.ref.cls == ReferentClass::Limit && limits.count(v.ref.name); });
    std::erase_if(g_.variables, [&](const ScriptVariable& v) { return v.ref.cls == ReferentClass::Shuffle && shuffles.count(v.ref.name); });
    // Stock lays the repeat counters after the while and for loop counters, ascending by node, as codegen
    // does; a counter anywhere else is not that layout.
    u64 repeat_slot = 12 + 4 * (u64{g_.thread_sizing.while_count} + g_.thread_sizing.for_count);
    for (const auto& [id, slot] : repeat_slots_) {
        if (slot != repeat_slot) {
            why_ = "flow: " + execute_name(id) + " counts its body at thread-data offset " + std::to_string(slot) + ", not at " +
                   std::to_string(repeat_slot) + " where stock's layout puts it";
            return false;
        }
        repeat_slot += 4;
    }
    // The initialize pass starts its thread at any node, a Bind node included.
    for (const u64 id : f.header.initialize) {
        const auto it = nodes_.find(id);
        if (it == nodes_.end()) {
            why_ = "flow: an entry node has no node in the lift";
            return false;
        }
        set_port(*it->second, "entry.initialize", 1);
    }
    for (const u64 id : f.header.run) {
        const auto it = nodes_.find(id);
        if (it == nodes_.end()) {
            why_ = "flow: an entry node has no node in the lift";
            return false;
        }
        set_port(*it->second, "entry.run", 1);
    }
    std::set<u64> checkpoint_nodes;
    for (const CheckpointEntry& c : f.header.checkpoints) {
        const auto it = nodes_.find(c.node);
        if (it == nodes_.end()) {
            why_ = "flow: an entry node has no node in the lift";
            return false;
        }
        if (!checkpoint_nodes.insert(c.node).second) {
            why_ = "flow: two checkpoints start at " + execute_name(c.node);
            return false;
        }
        set_port(*it->second, "entry.checkpoint", c.checkpoint);
    }
    return true;
}

}  // namespace

std::string unrecognized_summary(const FlowNodes& n) {
    if (n.unrecognized.empty()) return {};
    const std::size_t count = n.unrecognized.size();
    std::string out = std::to_string(count) + (count == 1 ? " node body" : " node bodies") + " not yet recognized: kinds ";
    bool any = false;
    for (const FlowKind& k : flow_node_kinds()) {
        if (k.recognized) continue;
        out += (any ? ", " : "") + std::string(k.kind);
        any = true;
    }
    if (!any) out += "outside every recognizer's pattern";
    if (!n.reason.empty()) out += " (" + n.reason + ")";
    return out;
}

bool apply_flow_facts(ScriptGraph& g, const FlowFacts& f, FlowApplied& out, std::string& why) {
    FlowApplier applier(g, why);
    return applier.run(f, out) && applier.apply_defaults(f);
}

}  // namespace echo::script
