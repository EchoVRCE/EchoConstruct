// `mod_load --drive`: run an emitted graph DLL under the engine's own scheduling, frame by frame.
//
// Everything the host does here is a port of the game's own scheduling:
//   start      slot 4, slot 5 until 0, slot 6(-1), slot 7, flag 0x10
//   instantiate graph flag 0x8 = (SScriptCD::SProperties.component_flags >> 4) & 1
//   per frame  a graph is updated only if its component is enabled
//              (dense index < enabled count) and its flag 0x10 is set;
//              then skipped while the clock's pause bit (+0x50 & 1) is set unless
//              flag 0x8; deltatime/gametime = flag 0x8 ? clock[14]/clock[5] : clock[13]/clock[6];
//              flag 0x10 = slot11() > 0, so a graph returning <= 0 goes dormant.
//   event      gametime sampled as above, slot 49, then flag 0x10 set,
//              so every delivered event sets a dormant graph updating again.
//   DelayNode  time at offset 0, bound by a float setter.
// The clock's pause bit is set by CR15Game::Pause and cleared by Resume.
//
// Engine expressions are not modelled, inttostring aside (modelled_text): an expression answers what an I1
// scenario's `value` rows stub, else zero. Each (class, port) gets its own offset in the evaluation buffer, the shape the engine's per-class
// Bind gives; nodes of one class are told apart by their Get-answered inputs.

#include "harness.hpp"
#include "scenario.hpp"

#include <windows.h>

#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <fstream>
#include <map>
#include <sstream>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {

using i64 = std::int64_t;
using u64 = std::uint64_t;

struct Thread {
    void* graph; void* data; i64 currentnode; i64 nodestate; i64 spawntime; i64 timelinestarttime;
    i64 starttime; i64 endtime; i64 overridetime; i64 spawnedthread; i64 sourceactor; i64 sourcecomponent;
    i64* timeline_result; int* s0; int* s1; int* s2; int* s3; int* s4; int* s5; int* s6; int* s7;
    i64 iteratorcount; unsigned char* nodebuffer; i64 r0; i64 r1; void* fcd; i64 updategroup;
    bool manualupdate; bool fastforward; bool initializeinprogress; bool needsdelayinit; int threadindex;
};
static_assert(sizeof(Thread) == 224);
static_assert(offsetof(Thread, nodebuffer) == 176);

struct Graph {
    const char* name; void* alloc; void* free_; void* context; u64 prefabid; void* lookup; void* lookupcontext;
    int seed; int nodesize; int maxinit; int maxupdate; i64 starttime; i64 deltatime; i64 gametime;
    bool aborting; bool loadedsave; bool shuttingdown; bool initstarted; int pad_;
    void* data; Thread* threads; void* threaddata; void* debugctxt;
};
static_assert(sizeof(Graph) == 136);
static_assert(offsetof(Graph, gametime) == 88);

struct ActorVar { i64 gamespace; int idx; int genidx; i64 nodeid; };
static_assert(sizeof(ActorVar) == 24);

// EXECUTION_GRAPH_EVENT, the shipped PDB layout (codegen_flow.cpp).
struct GraphEvent { i64 name; ActorVar actor; i64 actorname; i64 component; u64 userdata; };
static_assert(sizeof(GraphEvent) == 56);

struct Bindings { void* slot[60]; };
using NodeFn = i64 (*)(Thread&, void*);
using SetFn = void (*)(void*, int, void*);
using GetFn = void (*)(void*, i64, int, void*);
using ExprFn = void (*)(Thread&, void*, void*, GetFn);

constexpr u64 kDelayNode = 0x609cf5c8db2f1f51ull;
constexpr u64 kDebugPrintNode = 0xb82537513827aecfull;
constexpr u64 kWaitAFrameNode = 0xef4e1de61d610e41ull;
constexpr i64 kFrameUs = 11111;   // 90 Hz
constexpr unsigned kFlagRealClock = 0x8, kFlagActive = 0x10;
constexpr int kExpressionBuffer = 768;   // the `ob_<node>` buffer the codegen hands every evaluation
constexpr int kClassPool = 256;
constexpr int kNodeBuffer = 256;   // Graph::nodesize, the node buffer every thread is given

struct PrintSeen { std::string text; i64 frame; };

struct BoundPort { std::string name; int code; int offset; };

struct BoundClass {
    u64 hash{};
    std::string name;   // upper case, or the hash in hex when the catalogue does not name it
    std::vector<BoundPort> ports;
    NodeFn base{};
    int next_offset = -1;   // where this class's next port goes
};

// One CR15NetVarCS value as the last R15NetSet<kind> left it.
struct NetVar {
    std::vector<unsigned char> value;
    double t{};
};

struct TraceSeen {
    i64 frame;
    int cls;
    std::vector<std::vector<unsigned char>> values;   // per port of the class, in bind order
};

struct Host {
    int print_message_offset = -1;
    int next_expression_offset = 0;
    // Expression outputs. Distinct: every (class, port) its own offset across the module, so a port read
    // from the wrong class differs. PerClass: each class's outputs from 0, the layout of the engine's
    // per-class Bind, which a module binding more outputs than one evaluation buffer holds needs.
    // Shared: every output at 0, a mutant.
    enum class ExprOffsets { Distinct, PerClass, Shared } expression_offsets = ExprOffsets::Distinct;
    i64 frame = -1;   // -1 during start
    std::vector<PrintSeen> prints;
    std::vector<BoundClass> nodes, expressions;
    std::vector<TraceSeen> traces;
    const Scenario* scenario = nullptr;
    const ScenarioCatalog* catalog = nullptr;
    std::string expression_error;
    const char* image_lo = nullptr;   // the driven module, so a pushed pointer into it prints as what it names
    const char* image_hi = nullptr;
    bool net_vars = false;
    std::map<std::string, NetVar> net_store;   // kind + selector bytes
} g_host;

double seconds_at(i64 frame) { return frame < 0 ? 0.0 : static_cast<double>(frame * kFrameUs) / 1e6; }

int port_size(int code) {
    switch (code) {
    case 0: case 1: return 4;
    case 4: return 1;
    case 6: return 64;
    case 7: return 24;
    default: return 8;
    }
}

std::string class_name(u64 hash) {
    if (g_host.catalog != nullptr) {
        if (const auto it = g_host.catalog->class_of_hash.find(hash); it != g_host.catalog->class_of_hash.end()) return it->second;
    }
    char buf[24];
    std::snprintf(buf, sizeof buf, "0x%016llx", static_cast<unsigned long long>(hash));
    return buf;
}

int class_index(std::vector<BoundClass>& classes, u64 hash) {
    for (std::size_t i = 0; i < classes.size(); ++i) if (classes[i].hash == hash) return static_cast<int>(i);
    if (classes.size() == kClassPool) {
        std::printf("DRIVE FAIL: the DLL binds over %d classes of one kind; raise kClassPool\n", kClassPool);
        std::exit(1);
    }
    classes.push_back({hash, class_name(hash), {}, nullptr});
    return static_cast<int>(classes.size() - 1);
}

// True while the delay has not elapsed.
bool delay_waiting(const Thread* t, float seconds) {
    const auto* g = static_cast<const Graph*>(t->graph);
    if (t->endtime && t->endtime <= g->gametime) return false;
    const i64 elapsed = t->overridetime == -1 ? g->gametime - t->starttime : t->overridetime;
    return static_cast<float>(static_cast<int>(elapsed)) * 0.000001f < seconds;
}

i64 delay_node(Thread& t, void*) {
    auto* seconds = reinterpret_cast<float*>(t.nodebuffer);
    auto** owner = reinterpret_cast<Thread**>(t.nodebuffer + 4);
    const auto* g = static_cast<const Graph*>(t.graph);
    switch (t.nodestate) {
    case 0: *seconds = 1.0f; *owner = &t; t.nodestate = 1; return -1;
    case 1: t.nodestate = 2; [[fallthrough]];
    case 2: {
        const bool waiting = delay_waiting(*owner, *seconds);
        if (t.fastforward) return 0;
        if (t.endtime > 0) return g->gametime < t.endtime ? -1 : 0;
        return waiting ? -1 : 0;
    }
    case 3: return 0;
    default: return 0;
    }
}

// The first update after the visit yields, the next one completes. The engine also
// completes at once under a gamespace condition; this host does not model that condition.
i64 wait_a_frame_node(Thread& t, void*) {
    int waited = 0;
    switch (t.nodestate) {
    case 0:
        std::memcpy(t.nodebuffer + 9, &waited, sizeof waited);
        t.nodestate = 1;
        return -1;
    case 1: t.nodestate = 2; [[fallthrough]];
    case 2: {
        std::memcpy(&waited, t.nodebuffer + 9, sizeof waited);
        const i64 r = waited ? 0 : -1;
        waited = 1;
        std::memcpy(t.nodebuffer + 9, &waited, sizeof waited);
        if (t.fastforward) return 0;
        if (t.endtime > 0) return static_cast<const Graph*>(t.graph)->gametime < t.endtime ? -1 : 0;
        return r;
    }
    default: return 0;
    }
}

// The engine's instant-node shape (DebugPrint and the rest): first visit -1, then 0.
i64 instant_node(Thread& t, void*) {
    if (t.nodestate <= 0) { t.nodestate = 1; return -1; }
    return 0;
}

i64 debug_print_node(Thread& t, void*) {
    if (t.nodestate <= 0) { t.nodestate = 1; return -1; }
    const char* text = g_host.print_message_offset >= 0 ? reinterpret_cast<const char*>(t.nodebuffer + g_host.print_message_offset) : "";
    g_host.prints.push_back({std::string(text, strnlen(text, 63)), g_host.frame});
    if (g_host.prints.size() > 100000) {
        std::printf("DRIVE FAIL: over 100000 prints, a graph loop that never yields\n");
        std::exit(1);
    }
    std::printf("  frame %lld: PRINT %s\n", static_cast<long long>(g_host.frame), g_host.prints.back().text.c_str());
    return 0;
}

std::string format_value(int code, const unsigned char* p) {
    char buf[96];
    switch (code) {
    case 0: { int v; std::memcpy(&v, p, 4); std::snprintf(buf, sizeof buf, "%d", v); break; }
    case 1: { float v; std::memcpy(&v, p, 4); std::snprintf(buf, sizeof buf, "%g", v); break; }
    case 4: std::snprintf(buf, sizeof buf, "%d", p[0] != 0 ? 1 : 0); break;
    case 6: return std::string(reinterpret_cast<const char*>(p), strnlen(reinterpret_cast<const char*>(p), 63));
    case 7: { ActorVar a; std::memcpy(&a, p, 24); std::snprintf(buf, sizeof buf, "0x%016llx", static_cast<unsigned long long>(a.nodeid)); break; }
    default: {
        u64 v;
        std::memcpy(&v, p, 8);
        const char* at = reinterpret_cast<const char*>(v);
        // Two modules place their constants at different addresses: a pointer into the image is
        // compared by the text it points at.
        if (at >= g_host.image_lo && at < g_host.image_hi) {
            std::size_t n = 0;
            while (at + n < g_host.image_hi && n < 63 && at[n] >= 0x20 && at[n] < 0x7f) ++n;
            if (at + n < g_host.image_hi && at[n] == '\0') return "@\"" + std::string(at, n) + "\"";
            std::snprintf(buf, sizeof buf, "@image+0x%llx", static_cast<unsigned long long>(at - g_host.image_lo));
            break;
        }
        std::snprintf(buf, sizeof buf, "0x%016llx", static_cast<unsigned long long>(v));
        break;
    }
    }
    return buf;
}

// A node function is entered with its ports pushed on the call where nodestate is 1 (the generated
// Execute: first call, push, second call). That entry is the traced one.
// R15NetSet<kind> writes and R15Net<kind> reads one store, CR15NetVarCS, picked by the same selector ports
// (libr15: CR15NetSetReal::Enter -> CR15NetVarCS::SetReal; CR15NetReal::operator() -> CR15NetVarCS::Real,
// 0 when there is no such value; likewise Flag, Int and Symbol).
constexpr std::array<const char*, 5> kNetVarSelector = {"localvars", "instanced", "actorname", "componentname", "name"};

const char* net_var_kind(const std::string& cls, const std::string& prefix) {
    for (const char* kind : {"FLAG", "INT", "REAL", "SYMBOL"}) {
        if (cls == prefix + kind) return kind;
    }
    return nullptr;
}

const BoundPort* port_named(const BoundClass& c, const char* name) {
    const auto it = std::find_if(c.ports.begin(), c.ports.end(), [&](const BoundPort& p) { return p.name == name; });
    return it == c.ports.end() ? nullptr : &*it;
}

void store_net_var(const BoundClass& c, const char* kind, const unsigned char* nodebuffer) {
    std::string key = kind;
    for (const char* member : kNetVarSelector) {
        const BoundPort* port = port_named(c, member);
        if (port == nullptr) {
            std::printf("DRIVE FAIL: %s binds no %s port, so its net variable cannot be keyed\n", c.name.c_str(), member);
            std::exit(1);
        }
        key.append(reinterpret_cast<const char*>(nodebuffer + port->offset), static_cast<std::size_t>(port_size(port->code)));
    }
    const BoundPort* value = port_named(c, "value");
    if (value == nullptr) {
        std::printf("DRIVE FAIL: %s binds no value port\n", c.name.c_str());
        std::exit(1);
    }
    const unsigned char* at = nodebuffer + value->offset;
    g_host.net_store[key] = {{at, at + port_size(value->code)}, seconds_at(g_host.frame)};
}

i64 enter_node(int index, Thread& t, void* p) {
    const BoundClass& c = g_host.nodes[index];
    if (t.nodestate == 1) {
        TraceSeen seen{g_host.frame, index, {}};
        std::string line;
        for (const BoundPort& port : c.ports) {
            const unsigned char* at = t.nodebuffer + port.offset;
            seen.values.emplace_back(at, at + port_size(port.code));
            line += " port=" + port.name + ":" + format_value(port.code, at);
        }
        std::printf("TRACE t=%.3f class=%s%s\n", seconds_at(g_host.frame), c.name.c_str(), line.c_str());
        g_host.traces.push_back(std::move(seen));
        if (g_host.net_vars) {
            if (const char* kind = net_var_kind(c.name, "R15NETSET")) store_net_var(c, kind, t.nodebuffer);
        }
    }
    return c.base(t, p);
}

template <int I>
i64 node_trampoline(Thread& t, void* p) { return enter_node(I, t, p); }

void evaluate_expression(int index, Thread& t, void* out, void* inputs, GetFn get);

template <int I>
void expression_trampoline(Thread& t, void* out, void* inputs, GetFn get) { evaluate_expression(I, t, out, inputs, get); }

template <int... I>
constexpr std::array<NodeFn, sizeof...(I)> node_pool(std::integer_sequence<int, I...>) { return {&node_trampoline<I>...}; }
template <int... I>
constexpr std::array<ExprFn, sizeof...(I)> expression_pool(std::integer_sequence<int, I...>) { return {&expression_trampoline<I>...}; }
constexpr auto kNodePool = node_pool(std::make_integer_sequence<int, kClassPool>{});
constexpr auto kExpressionPool = expression_pool(std::make_integer_sequence<int, kClassPool>{});

NodeFn node_function(i64 hash) {
    const int i = class_index(g_host.nodes, static_cast<u64>(hash));
    BoundClass& c = g_host.nodes[i];
    if (static_cast<u64>(hash) == kDelayNode) c.base = &delay_node;
    else if (static_cast<u64>(hash) == kDebugPrintNode) c.base = &debug_print_node;
    else if (static_cast<u64>(hash) == kWaitAFrameNode) c.base = &wait_a_frame_node;
    else c.base = &instant_node;
    return kNodePool[i];
}

void set1(void* b, int o, void* s) { std::memcpy(static_cast<char*>(b) + o, s, 1); }
void set4(void* b, int o, void* s) { std::memcpy(static_cast<char*>(b) + o, s, 4); }
void set8(void* b, int o, void* s) { std::memcpy(static_cast<char*>(b) + o, s, 8); }
void set24(void* b, int o, void* s) { std::memcpy(static_cast<char*>(b) + o, s, 24); }
void set64(void* b, int o, void* s) { std::memcpy(static_cast<char*>(b) + o, s, 64); }

// An expression's setter runs the other way: the generated Evaluate copies its output OUT of the buffer.
void get1(void* b, int o, void* d) { std::memcpy(d, static_cast<char*>(b) + o, 1); }
void get4(void* b, int o, void* d) { std::memcpy(d, static_cast<char*>(b) + o, 4); }
void get8(void* b, int o, void* d) { std::memcpy(d, static_cast<char*>(b) + o, 8); }
void get24(void* b, int o, void* d) { std::memcpy(d, static_cast<char*>(b) + o, 24); }
void get64(void* b, int o, void* d) { std::memcpy(d, static_cast<char*>(b) + o, 64); }

// The engine answers a bind by the class's member, so one (class, port) asked twice gets one offset: a
// module binds DebugPrintNode, DebugPrintErrorNode and DebugPrintWarningNode all under one type hash.
const BoundPort* bound_before(const BoundClass& c, const char* port, int code) {
    for (const BoundPort& p : c.ports) {
        if (p.name != port) continue;
        if (p.code != code) {
            std::printf("DRIVE FAIL: %s.%s bound as type %d and as type %d\n", c.name.c_str(), port, p.code, code);
            std::exit(1);
        }
        return &p;
    }
    return nullptr;
}

void bind_port(i64 hash, const char* port, int code, int* offset, SetFn* setter) {
    const int size = port_size(code);
    BoundClass& cls = g_host.nodes[class_index(g_host.nodes, static_cast<u64>(hash))];
    if (const BoundPort* p = bound_before(cls, port, code)) {
        *offset = p->offset;
    } else {
        if (static_cast<u64>(hash) == kDelayNode) {
            *offset = 0;   // the node keeps its thread pointer at +4
        } else {
            // Each class from its own start, as the engine's per-class Bind lays out a node: one thread
            // buffer holds whichever node runs, so module-wide offsets would only overrun it.
            if (cls.next_offset < 0) cls.next_offset = 16;
            *offset = cls.next_offset;
            cls.next_offset += (size + 7) & ~7;
            if (cls.next_offset > kNodeBuffer) {
                std::printf("DRIVE FAIL: node ports overrun the %d-byte node buffer at %s.%s\n", kNodeBuffer, cls.name.c_str(), port);
                std::exit(1);
            }
        }
        cls.ports.push_back({port, code, *offset});
    }
    if (static_cast<u64>(hash) == kDebugPrintNode && std::strcmp(port, "message") == 0) g_host.print_message_offset = *offset;
    // The engine's float setter for code 1 is a plain 4-byte store; code 0 would get
    // the int->float converter, which this host does not model, so a time bound as code 0 reads as bits.
    switch (size) {
    case 1: *setter = set1; break;
    case 4: *setter = set4; break;
    case 24: *setter = set24; break;
    case 64: *setter = set64; break;
    default: *setter = set8; break;
    }
}

ExprFn expression_lookup(i64 hash) { return kExpressionPool[class_index(g_host.expressions, static_cast<u64>(hash))]; }

void bind_expression(i64 hash, const char* port, int code, int* offset, SetFn* setter) {
    const int size = port_size(code);
    BoundClass& cls = g_host.expressions[class_index(g_host.expressions, static_cast<u64>(hash))];
    if (cls.next_offset < 0) cls.next_offset = 0;
    int* next = g_host.expression_offsets == Host::ExprOffsets::PerClass ? &cls.next_offset : &g_host.next_expression_offset;
    if (const BoundPort* p = bound_before(cls, port, code)) {
        *offset = p->offset;
    } else if (g_host.expression_offsets == Host::ExprOffsets::Shared) {
        *offset = 0;
    } else {
        *offset = *next;
        *next += (size + 7) & ~7;
        if (*next > kExpressionBuffer) {
            std::printf("DRIVE FAIL: expression outputs overrun the %d-byte evaluation buffer\n", kExpressionBuffer);
            std::exit(1);
        }
    }
    if (bound_before(cls, port, code) == nullptr) cls.ports.push_back({port, code, *offset});
    switch (size) {
    case 1: *setter = get1; break;
    case 4: *setter = get4; break;
    case 24: *setter = get24; break;
    case 64: *setter = get64; break;
    default: *setter = get8; break;
    }
}

// A literal as `size` bytes of port type `code`; nullopt when the text is not such a value.
std::optional<std::vector<unsigned char>> encode(int code, const std::string& text) {
    std::vector<unsigned char> out(static_cast<std::size_t>(port_size(code)), 0);
    if (code == 1) {
        char* end = nullptr;
        const float f = static_cast<float>(std::strtod(text.c_str(), &end));
        if (text.empty() || *end != '\0') return std::nullopt;
        std::memcpy(out.data(), &f, 4);
        return out;
    }
    if (code == 6) {
        if (text.size() > 63) return std::nullopt;
        std::memcpy(out.data(), text.data(), text.size());
        return out;
    }
    const auto v = parse_symbol_or_number(text);
    if (!v) return std::nullopt;
    if (code == 4) {
        out[0] = *v != 0 ? 1 : 0;
    } else if (code == 7) {
        const ActorVar a{-1, -1, 0xFFFF, static_cast<i64>(*v)};
        std::memcpy(out.data(), &a, 24);
    } else {
        std::memcpy(out.data(), &*v, std::min<std::size_t>(out.size(), 8));
    }
    return out;
}

// Valtypes of Get-answered inputs, mapped onto the port codes `encode` speaks.
int code_of_valtype(int valtype) { return valtype == 5 ? 6 : valtype; }

bool inputs_match(const ScenarioValue& v, void* inputs, GetFn get) {
    if (v.in.empty()) return true;
    const auto& members = g_host.catalog->inputs.at(v.cls);   // drive() checked every in: port exists
    for (const auto& [port, text] : v.in) {
        const ExpressionInput& in = members.at(port);
        const auto want = encode(code_of_valtype(in.valtype), text);
        unsigned char got[64];
        std::memset(got, 0xCD, sizeof got);
        get(inputs, static_cast<i64>(in.hash), in.valtype, got);
        if (!want || std::memcmp(got, want->data(), want->size()) != 0) return false;
    }
    return true;
}

// The store entry a net getter's selector inputs name, or nullptr.
const NetVar* net_var_read(const char* kind, void* inputs, GetFn get) {
    const std::string cls = std::string("R15NET") + kind;
    static const std::map<std::string, ExpressionInput> kNone;
    const auto members = g_host.catalog->inputs.find(cls);
    const auto& inputs_of_class = members == g_host.catalog->inputs.end() ? kNone : members->second;
    std::string key = kind;
    for (const char* member : kNetVarSelector) {
        const auto in = inputs_of_class.find(member);
        if (in == inputs_of_class.end()) {
            std::printf("DRIVE FAIL: the catalogue has no %s input %s, so its net variable cannot be keyed\n", cls.c_str(), member);
            std::exit(1);
        }
        unsigned char got[64]{};
        get(inputs, static_cast<i64>(in->second.hash), in->second.valtype, got);
        key.append(reinterpret_cast<const char*>(got), static_cast<std::size_t>(port_size(code_of_valtype(in->second.valtype))));
    }
    const auto it = g_host.net_store.find(key);
    return it == g_host.net_store.end() ? nullptr : &it->second;
}

// inttostring is modelled so a clock or score text can be checked whole: base 10, a minus sign when negative. Its
// numleadingzeros pad was never probed in game, so a non-zero pad fails the run rather than being guessed.
std::optional<std::string> modelled_text(const BoundClass& c, const BoundPort& port, void* inputs, GetFn get) {
    if (c.name != "INTTOSTRING" || port.name != "value_out" || g_host.catalog == nullptr) return std::nullopt;
    const auto members = g_host.catalog->inputs.find(c.name);
    if (members == g_host.catalog->inputs.end()) return std::nullopt;
    const auto read_int = [&](const char* member) -> std::optional<std::int32_t> {
        const auto in = members->second.find(member);
        if (in == members->second.end()) return std::nullopt;
        unsigned char got[64]{};
        get(inputs, static_cast<i64>(in->second.hash), in->second.valtype, got);
        std::int32_t v;
        std::memcpy(&v, got, sizeof v);
        return v;
    };
    const std::optional<std::int32_t> number = read_int("value_in");
    if (!number) return std::nullopt;
    if (const std::optional<std::int32_t> pad = read_int("numleadingzeros"); pad && *pad != 0) {
        g_host.expression_error = "inttostring numleadingzeros " + std::to_string(*pad) + ": the pad is not modelled (never probed in game)";
        return std::nullopt;
    }
    return std::to_string(*number);
}

void evaluate_expression(int index, Thread&, void* out, void* inputs, GetFn get) {
    const BoundClass& c = g_host.expressions[index];
    auto* buffer = static_cast<unsigned char*>(out);
    const double now = seconds_at(g_host.frame);
    const char* net_kind = g_host.net_vars && g_host.catalog != nullptr ? net_var_kind(c.name, "R15NET") : nullptr;
    // Ports are written in bind order, so outputs sharing an offset clobber each other as they would in
    // a buffer the engine laid out that way.
    for (const BoundPort& port : c.ports) {
        std::vector<unsigned char> value(static_cast<std::size_t>(port_size(port.code)), 0);
        if (const std::optional<std::string> text = modelled_text(c, port, inputs, get)) {
            std::memcpy(value.data(), text->data(), (std::min)(text->size(), value.size() - 1));
        }
        double row_t = -1;   // the newest scenario row that answered: a write from outside the graph
        if (g_host.scenario != nullptr) {
            for (const ScenarioValue& v : g_host.scenario->values) {
                if (v.t > now + 1e-9 || v.cls != c.name || v.out_port != port.name || !inputs_match(v, inputs, get)) continue;
                const auto bytes = encode(port.code, v.value);
                if (!bytes) {
                    g_host.expression_error = "value " + v.cls + " " + v.out_port + " '" + v.value + "' is not a value of port type " +
                                              std::to_string(port.code);
                    continue;
                }
                value = *bytes;
                row_t = (std::max)(row_t, v.t);
            }
        }
        if (net_kind != nullptr && port.name == "value_out") {
            // The newer write wins: the graph's own R15NetSet, or the scenario row standing for the game.
            if (const NetVar* stored = net_var_read(net_kind, inputs, get); stored != nullptr && stored->t >= row_t) {
                std::fill(value.begin(), value.end(), static_cast<unsigned char>(0));
                std::memcpy(value.data(), stored->value.data(), (std::min)(value.size(), stored->value.size()));
            }
        }
        std::memcpy(buffer + port.offset, value.data(), value.size());
    }
}

void write_log(const char*, int, const char*, ...) {}
void checkpoint_noop(Thread&, i64) {}
void thread_noop(Thread&) {}
void* host_alloc(void*, u64 n) { return std::calloc(1, n); }
void host_free(void*, void* p) { std::free(p); }

struct PauseSpan { double from, to; };

struct Expect {
    std::string text;
    enum Kind { Any, At, Never } kind = Any;
    double seconds = 0;
};

// The engine's clock: [5] real time, [6] game time, [13]/[14] their deltas,
// +0x50 bit 0 paused. Both advance every frame here; only the pause bit is modelled as a gate.
struct Clock { i64 real = 5'000'000, game = 5'000'000; bool paused = false; };

bool paused_at(const std::vector<PauseSpan>& spans, double t) {
    for (const PauseSpan& s : spans) if (t >= s.from && t < s.to) return true;
    return false;
}

int usage() {
    std::printf("usage: mod_load --drive <dll> <seconds> [--component-flags N] [--pause FROM:TO]... [--disabled]\n"
                "                [--host level-owner [--host-rule off]] <TEXT | TEXT@SECONDS | !TEXT>...\n"
                "       mod_load --drive <dll> <scenario.scn> --catalog <dir> [--expr-offsets shared] [--per-class-offsets] [--budget-seconds S]\n"
                "                [--vars <file>]  (each line: name hash, type hash, size, name) [--net-vars]\n"
                "  --net-vars: R15NetSet<Flag|Int|Real|Symbol> nodes write one store that R15Net<kind> expressions\n"
                "  read, keyed by localvars, instanced, actorname, componentname and name (CR15NetVarCS in libr15).\n"
                "  A scenario value row still answers when it is newer than the graph's own write.\n"
                "                [--pause FROM:TO]... [--disabled] [--host level-owner [--host-rule off]]\n"
                "  TEXT@S: printed within one frame of S seconds after the first update; !TEXT: never printed.\n"
                "  --host level-owner: the graph is attached to the level's owner actor. VERIFIED in game (L8a\n"
                "  rung B; rung A showed split rows tick): a graph there never updates, so the component stays\n"
                "  disabled. --host-rule off drops that rule (the mutant that shows the expectation can fail).\n"
                "  --expr-offsets shared: every expression output bound at offset 0 (the pre-SC2 host, a mutant).\n"
                "  --per-class-offsets: each expression class's outputs bound from 0, as the engine's per-class Bind does\n"
                "  (node ports always are).\n");
    return 64;
}

constexpr u64 kStringType = 0x41d2d429082a0919ULL;   // the string variable type script_set_variable keys on

struct DriveResult { bool loaded{}; std::string error; double wall_seconds{}; };

// A graph variable read back through the module's getter (slot 15) as the frames pass.
struct VarSpec { u64 hash{}, type{}; unsigned size{}; std::string name; };

struct HostOptions {
    double seconds{};
    unsigned component_flags{};
    bool component_enabled = true;
    std::vector<PauseSpan> pauses;
    std::vector<ScenarioEvent> events;
    std::vector<ScenarioSetVar> setvars;
    std::vector<VarSpec> vars;
    bool net_vars = false;
};

std::optional<std::vector<VarSpec>> read_var_specs(const std::string& file) {
    std::ifstream in(file);
    if (!in) return std::nullopt;
    std::vector<VarSpec> out;
    for (std::string line; std::getline(in, line);) {
        std::istringstream row(line);
        VarSpec v;
        std::string hash, type;
        if (!(row >> hash >> type >> v.size >> v.name) || v.size == 0 || v.size > 64) return std::nullopt;
        v.hash = std::strtoull(hash.c_str(), nullptr, 16);
        v.type = std::strtoull(type.c_str(), nullptr, 16);
        out.push_back(std::move(v));
    }
    return out;
}

void print_vars(const char* when, i64 frame, void* getter, Graph& g, const std::vector<VarSpec>& vars) {
    if (vars.empty()) return;
    using VarGetFn = int (*)(Graph*, i64, i64, void*);
    std::string line;
    for (const VarSpec& v : vars) {
        unsigned char buf[80];
        std::memset(buf, 0xEE, sizeof buf);
        const int r = getter ? reinterpret_cast<VarGetFn>(getter)(&g, static_cast<i64>(v.hash), static_cast<i64>(v.type), buf) : -1;
        // A string is handed out by pointer and reads up to its terminator: the bytes after it are
        // whatever the setter left.
        const unsigned char* bytes = buf;
        std::size_t n = v.size;
        if (v.size == 64) {
            const char* text = r == 1 ? *reinterpret_cast<const char* const*>(buf) : "";
            bytes = reinterpret_cast<const unsigned char*>(text);
            n = strnlen(text, 64);
        }
        std::string hex;
        for (std::size_t i = 0; i < n; ++i) {
            char two[3];
            std::snprintf(two, sizeof two, "%02x", bytes[i]);
            hex += two;
        }
        line += " " + v.name + "=" + std::to_string(r) + ":" + hex;
    }
    std::printf("VARS %s frame=%lld%s\n", when, static_cast<long long>(frame), line.c_str());
}

DriveResult drive(const std::string& dll, const HostOptions& o) {
    const HMODULE module = LoadLibraryA(dll.c_str());
    if (module == nullptr) return {false, "LoadLibrary(" + dll + ") failed, GetLastError=" + std::to_string(GetLastError())};
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(reinterpret_cast<const char*>(module) +
                                                                 reinterpret_cast<const IMAGE_DOS_HEADER*>(module)->e_lfanew);
    g_host.image_lo = reinterpret_cast<const char*>(module);
    g_host.image_hi = g_host.image_lo + nt->OptionalHeader.SizeOfImage;
    const auto setup = reinterpret_cast<void (*)(Bindings*)>(GetProcAddress(module, "setup_bindings"));
    if (setup == nullptr) return {false, "no setup_bindings export"};
    Bindings b{};
    b.slot[0] = reinterpret_cast<void*>(&node_function);
    b.slot[1] = reinterpret_cast<void*>(&expression_lookup);
    b.slot[2] = reinterpret_cast<void*>(&bind_port);
    b.slot[3] = reinterpret_cast<void*>(&bind_expression);
    b.slot[12] = reinterpret_cast<void*>(&write_log);
    b.slot[52] = reinterpret_cast<void*>(&checkpoint_noop);
    b.slot[53] = reinterpret_cast<void*>(&thread_noop);
    setup(&b);
    if (g_host.scenario != nullptr) {
        for (const ScenarioValue& v : g_host.scenario->values) {
            const auto bound = std::find_if(g_host.expressions.begin(), g_host.expressions.end(),
                                            [&](const BoundClass& c) { return c.name == v.cls; });
            const bool has_port = bound != g_host.expressions.end() &&
                                  std::any_of(bound->ports.begin(), bound->ports.end(), [&](const BoundPort& p) { return p.name == v.out_port; });
            if (!has_port) return {false, "value row " + v.cls + " " + v.out_port + ": the DLL binds no such expression output"};
            const auto members = g_host.catalog->inputs.find(v.cls);
            for (const auto& [port, text] : v.in) {
                if (members == g_host.catalog->inputs.end() || members->second.count(port) == 0) {
                    return {false, "value row " + v.cls + ": in:" + port + " is not a Get-answered input of the class"};
                }
            }
        }
    }

    const bool real_clock = (o.component_flags >> 4) & 1;
    unsigned graph_flags = real_clock ? kFlagRealClock : 0;
    Clock clock;
    const auto sample_clock = [&](Graph& g, i64 dt) {
        g.deltatime = dt;
        g.gametime = (graph_flags & kFlagRealClock) ? clock.real : clock.game;
    };
    const auto start = std::chrono::steady_clock::now();

    Graph g{};
    g.name = "drive";
    g.alloc = reinterpret_cast<void*>(&host_alloc);
    g.free_ = reinterpret_cast<void*>(&host_free);
    g.nodesize = kNodeBuffer;
    sample_clock(g, 0);
    reinterpret_cast<void (*)(Graph*)>(b.slot[4])(&g);
    for (int guard = 0; reinterpret_cast<i64 (*)(Graph*)>(b.slot[5])(&g) != 0 && guard < 100; ++guard) {}
    reinterpret_cast<void (*)(Graph*, i64)>(b.slot[6])(&g, -1);
    reinterpret_cast<void (*)(Graph*)>(b.slot[7])(&g);
    graph_flags |= kFlagActive;
    print_vars("start", -1, b.slot[15], g, o.vars);

    const auto handler = reinterpret_cast<void (*)(Graph*, GraphEvent*)>(b.slot[49]);
    std::size_t next_event = 0, next_setvar = 0;
    const auto set_variable = reinterpret_cast<int (*)(Graph*, i64, i64, void*, bool*, i64)>(b.slot[16]);
    const i64 frames = static_cast<i64>(o.seconds * 1e6 / kFrameUs);
    i64 updates = 0, skipped_paused = 0, dormant_at = -1;
    bool event_frame = false;   // the variables are read once the frame that received an event is over
    for (g_host.frame = 0; g_host.frame < frames; ++g_host.frame) {
        if (event_frame) print_vars("after-event", g_host.frame - 1, b.slot[15], g, o.vars);
        event_frame = false;
        clock.real += kFrameUs;
        clock.game += kFrameUs;
        const double now = seconds_at(g_host.frame);
        clock.paused = paused_at(o.pauses, now);
        for (; next_setvar < o.setvars.size() && o.setvars[next_setvar].t <= now + 1e-9; ++next_setvar) {
            const ScenarioSetVar& v = o.setvars[next_setvar];
            const char* text = v.text.c_str();
            bool changed = false;
            const int stored = set_variable ? set_variable(&g, static_cast<i64>(v.name), static_cast<i64>(kStringType), &text, &changed, 0) : 0;
            char name[20];
            std::snprintf(name, sizeof name, "0x%016llx", static_cast<unsigned long long>(v.name));
            if (!stored) return {false, std::string("setvar ") + name + ": the module has no such string variable"};
            std::printf("  frame %lld: SETVAR %s=%s\n", static_cast<long long>(g_host.frame), name, text);
        }
        // A received event reaches the graph's own listeners and the global ones alike: both arrive
        // through slot 49, whether or not the graph is updating this frame.
        for (; next_event < o.events.size() && o.events[next_event].t <= now + 1e-9; ++next_event) {
            const i64 from = o.events[next_event].from;
            GraphEvent ev{static_cast<i64>(o.events[next_event].name), {-1, -1, 0xFFFF, from}, from, -1, ~0ull};
            std::printf("  frame %lld: EVENT %s\n", static_cast<long long>(g_host.frame), o.events[next_event].text.c_str());
            g.gametime = (graph_flags & kFlagRealClock) ? clock.real : clock.game;   // before slot 49
            if (handler != nullptr) handler(&g, &ev);
            event_frame = true;
            if (!(graph_flags & kFlagActive)) {
                graph_flags |= kFlagActive;
                std::printf("  frame %lld: the event wakes the dormant graph\n", static_cast<long long>(g_host.frame));
            }
        }
        if (!o.component_enabled || !(graph_flags & kFlagActive)) continue;
        if (!(graph_flags & kFlagRealClock) && clock.paused) { ++skipped_paused; continue; }
        sample_clock(g, kFrameUs);
        const int r = reinterpret_cast<int (*)(Graph*)>(b.slot[11])(&g);
        ++updates;
        if (r > 0) continue;
        graph_flags &= ~kFlagActive;
        dormant_at = g_host.frame;
        std::printf("  frame %lld: execute_graph returned %d, the graph goes dormant\n", static_cast<long long>(g_host.frame), r);
    }
    print_vars("end", g_host.frame, b.slot[15], g, o.vars);
    const double wall = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    std::printf("frames=%lld updates=%lld skipped_while_paused=%lld dormant_at_frame=%lld component_flags=0x%x flag8=%d enabled=%d wall=%.3fs\n",
                static_cast<long long>(frames), static_cast<long long>(updates), static_cast<long long>(skipped_paused),
                static_cast<long long>(dormant_at), o.component_flags, real_clock ? 1 : 0, o.component_enabled ? 1 : 0, wall);
    return {true, g_host.expression_error, wall};
}

// True when the trace entry is of the check's class and every named port holds the named value.
bool trace_matches(const TraceSeen& seen, const ScenarioCheck& c) {
    const BoundClass& cls = g_host.nodes[seen.cls];
    if (cls.name != c.cls) return false;
    const double t = seconds_at(seen.frame);
    if (t < c.lo - 1e-9 || t > c.hi + 1e-9) return false;
    for (const auto& [port, text] : c.ports) {
        std::size_t k = 0;
        while (k < cls.ports.size() && cls.ports[k].name != port) ++k;
        if (k == cls.ports.size()) return false;
        const int code = cls.ports[k].code;
        const std::vector<unsigned char>& got = seen.values[k];
        if (code == 1) {
            float f;
            std::memcpy(&f, got.data(), 4);
            if (std::fabs(f - std::strtod(text.c_str(), nullptr)) > 1e-4 * (std::max)(1.0, std::fabs(std::strtod(text.c_str(), nullptr)))) return false;
            continue;
        }
        if (format_value(code, got.data()) == text) continue;
        const auto want = encode(code, text);
        if (!want || std::memcmp(want->data(), got.data(), want->size()) != 0) return false;
    }
    return true;
}

int scenario_verdict(const Scenario& s, const DriveResult& r, double budget) {
    std::string first_failure;
    if (!r.loaded) first_failure = r.error;
    for (const ScenarioCheck& c : s.checks) {
        if (!r.loaded) break;
        const auto hit = std::find_if(g_host.traces.begin(), g_host.traces.end(), [&](const TraceSeen& t) { return trace_matches(t, c); });
        const auto count = c.writes < 0 ? 0 : std::count_if(g_host.traces.begin(), g_host.traces.end(), [&](const TraceSeen& t) { return trace_matches(t, c); });
        const bool ok = c.writes >= 0 ? count == c.writes : c.forbid ? hit == g_host.traces.end() : hit != g_host.traces.end();
        const std::string seen = c.writes >= 0               ? std::to_string(count) + " entries"
                                 : hit == g_host.traces.end() ? "no matching entry"
                                                              : "entered at t=" + std::to_string(seconds_at(hit->frame)).substr(0, 7);
        std::printf("  %s: %s (%s)\n", c.line.c_str(), ok ? "PASS" : "FAIL", seen.c_str());
        if (!ok && first_failure.empty()) first_failure = c.line + " (" + seen + ")";
    }
    if (first_failure.empty() && !r.error.empty()) first_failure = r.error;
    if (first_failure.empty() && budget > 0 && r.wall_seconds > budget) {
        first_failure = "drove " + std::to_string(r.wall_seconds) + " s of wall clock, over the " + std::to_string(budget) + " s budget";
    }
    if (first_failure.empty()) {
        std::printf("DRIVE PASS %s\n", s.name.c_str());
        return 0;
    }
    std::printf("DRIVE FAIL %s: %s\n", s.name.c_str(), first_failure.c_str());
    return 1;
}

bool ends_with(const std::string& s, const char* tail) {
    const std::size_t n = std::strlen(tail);
    return s.size() >= n && s.compare(s.size() - n, n, tail) == 0;
}

}  // namespace

int run_drive(int argc, char** argv) {
    if (argc < 4) return usage();
    const std::string dll = argv[2];
    const bool scenario_mode = ends_with(argv[3], ".scn");
    HostOptions o;
    o.seconds = scenario_mode ? 0 : std::atof(argv[3]);
    bool level_owner_host = false;
    bool host_rule = true;
    auto expression_offsets = Host::ExprOffsets::Distinct;
    double budget_seconds = 0;
    std::string catalog_dir;
    std::vector<Expect> expects;
    for (int i = 4; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--component-flags" && i + 1 < argc && !scenario_mode) {
            o.component_flags = static_cast<unsigned>(std::strtoul(argv[++i], nullptr, 0));
        } else if (a == "--pause" && i + 1 < argc) {
            const std::string span = argv[++i];
            const auto colon = span.find(':');
            if (colon == std::string::npos) return usage();
            const std::string to = span.substr(colon + 1);
            o.pauses.push_back({std::atof(span.substr(0, colon).c_str()), to == "end" ? 1e300 : std::atof(to.c_str())});
        } else if (a == "--disabled") {
            o.component_enabled = false;
        } else if (a == "--host" && i + 1 < argc) {
            if (std::string(argv[++i]) != "level-owner") return usage();
            level_owner_host = true;
        } else if (a == "--host-rule" && i + 1 < argc && std::string(argv[i + 1]) == "off") {
            ++i;
            host_rule = false;
        } else if (a == "--catalog" && i + 1 < argc && scenario_mode) {
            catalog_dir = argv[++i];
        } else if (a == "--expr-offsets" && i + 1 < argc && std::string(argv[i + 1]) == "shared") {
            ++i;
            expression_offsets = Host::ExprOffsets::Shared;
        } else if (a == "--per-class-offsets") {
            expression_offsets = Host::ExprOffsets::PerClass;
        } else if (a == "--net-vars" && scenario_mode) {
            o.net_vars = true;
        } else if (a == "--vars" && i + 1 < argc && scenario_mode) {
            const auto vars = read_var_specs(argv[++i]);
            if (!vars) {
                std::printf("DRIVE FAIL: %s is not a variable list\n", argv[i]);
                return 1;
            }
            o.vars = *vars;
        } else if (a == "--budget-seconds" && i + 1 < argc && scenario_mode) {
            budget_seconds = std::atof(argv[++i]);
        } else if (a.rfind("--", 0) == 0 || scenario_mode) {
            return usage();
        } else if (a[0] == '!') {
            expects.push_back({a.substr(1), Expect::Never, 0});
        } else if (const auto at = a.rfind('@'); at != std::string::npos) {
            expects.push_back({a.substr(0, at), Expect::At, std::atof(a.c_str() + at + 1)});
        } else {
            expects.push_back({a, Expect::Any, 0});
        }
    }
    if (level_owner_host) {
        std::printf("  host is the level owner: %s\n",
                    host_rule ? "the component stays disabled (VERIFIED in game, L8a rung B)" : "--host-rule off, driven anyway");
        if (host_rule) o.component_enabled = false;
    }
    g_host.expression_offsets = expression_offsets;

    if (scenario_mode) {
        std::string why;
        if (catalog_dir.empty()) {
            std::printf("DRIVE FAIL: a scenario needs --catalog <dir>\n");
            return 1;
        }
        const auto s = parse_scenario(argv[3], why);
        const auto cat = s ? load_scenario_catalog(catalog_dir, why) : std::nullopt;
        if (!s || !cat) {
            std::printf("DRIVE FAIL: %s\n", why.c_str());
            return 1;
        }
        g_host.scenario = &*s;
        g_host.catalog = &*cat;
        g_host.net_vars = o.net_vars;
        o.seconds = s->seconds;
        o.component_flags = s->host_flags;
        o.events = s->events;
        o.setvars = s->setvars;
        return scenario_verdict(*s, drive(dll, o), budget_seconds);
    }

    const DriveResult r = drive(dll, o);
    if (!r.loaded) {
        std::printf("DRIVE FAIL: %s\n", r.error.c_str());
        return 1;
    }
    int failed = 0;
    for (const Expect& e : expects) {
        const PrintSeen* seen = nullptr;
        for (const PrintSeen& p : g_host.prints) if (p.text == e.text) { seen = &p; break; }
        bool ok = false;
        std::string detail = seen ? "frame " + std::to_string(seen->frame) : "not printed";
        switch (e.kind) {
        case Expect::Any: ok = seen != nullptr; break;
        case Expect::Never: ok = seen == nullptr; break;
        case Expect::At: {
            const i64 want = static_cast<i64>(e.seconds * 1e6 / kFrameUs + 0.5);
            ok = seen != nullptr && seen->frame >= want - 1 && seen->frame <= want + 1;
            detail += ", expected frame " + std::to_string(want) + " +-1";
            break;
        }
        }
        std::printf("  expect %s%s%s: %s (%s)\n", e.kind == Expect::Never ? "!" : "", e.text.c_str(),
                    e.kind == Expect::At ? ("@" + std::to_string(e.seconds)).c_str() : "", ok ? "PASS" : "FAIL", detail.c_str());
        failed += !ok;
    }
    std::printf("DRIVE %s\n", failed ? "FAIL" : "PASS");
    return failed ? 1 : 0;
}
