// S2 differential: literals, variables, variable->port reads and variable writes.
//
// For each gamemode script the stock graph is lifted (recon/script_lift + recon/script_data_edges),
// emitted by the product codegen with the real port schema, built freestanding, and then BOTH
// modules run on the CPU against one fake engine:
//   1. setup_bindings, with our lookup and a recording setter behind every port;
//   2. init_allocate, then every variable read back through script_get_variable -- the defaults;
//   3. every variable set to one shared pattern through script_set_variable and read back;
//   4. every node's execute_node_<id>, recording the port values pushed through the setters, the
//      node-function calls, the return value and every variable afterwards (the writes).
// Equal records on every step is the bar, not equal bytes. Step 2 is reported apart: the lift
// carries no variable defaults, so a stock default that is not zero is a lift gap (S9), not a
// codegen verdict. Two ablations must go red: one literal changed, one variable read dropped.

#include "interpreted.hpp"
#include "dll_store.hpp"
#include "harness.hpp"
#include "module_abi.hpp"

#include <scr/ingest.hpp>
#include <scr/json.hpp>

#include <echo/foundation/keys.hpp>
#include <echo/scripting/build.hpp>
#include <echo/scripting/codegen.hpp>
#include <echo/scripting/contract_bridge.hpp>
#include <echo/scripting/data_edges.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <echo/document-model/document.hpp>
#include <echo/scripting/flow_facts.hpp>
#include <echo/scripting/lift_facts.hpp>
#include <echo/scripting/lift_switches.hpp>
#include <echo/scripting/script_module.hpp>
#include <echo/scripting/stock_lift.hpp>

#include <windows.h>
#include <intrin.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <charconv>
#include <chrono>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace fs = std::filesystem;
namespace es = echo::script;
using echo::i64;
using echo::u64;
using echo::u8;
using echo::u32;


namespace {

using module_abi::Bindings;
using module_abi::Graph;
using module_abi::Kind;
using module_abi::kKinds;
using module_abi::Thread;

std::string hex(u64 v) {
    std::string s(16, '0');
    for (std::size_t i = s.size(); v != 0; v >>= 4) s[--i] = "0123456789abcdef"[v & 15];
    return s;
}

// The shipped entry-point spelling: execute_node_<hex>, minimal width.
std::string execute_name(u64 id) {
    char b[40];
    std::snprintf(b, sizeof(b), "execute_node_%llx", static_cast<unsigned long long>(id));
    return b;
}

// Every variable of every run record passes through here; a snprintf per byte cost seconds a script.
std::string hex_bytes(const void* p, std::size_t n) {
    static constexpr char kDigits[] = "0123456789abcdef";
    const auto* bytes = static_cast<const u8*>(p);
    std::string s(n * 2, '\0');
    for (std::size_t i = 0; i < n; ++i) {
        s[2 * i] = kDigits[bytes[i] >> 4];
        s[2 * i + 1] = kDigits[bytes[i] & 15];
    }
    return s;
}

unsigned member_size(int code) {
    switch (code) {
        case 0: case 1: return 4;
        case 2: case 3: case 5: return 8;
        case 4: return 1;
        case 6: return 64;
        case 7: return 24;
        default: return 0;
    }
}

// ---- the fake engine: one registry of ports, one log, shared by both modules ------------------

struct Port { std::string name; int code; bool read = false; };   // read: bound as an expression output
std::vector<Port> g_ports;
std::map<std::pair<u64, std::string>, int> g_port_index;
// Record text. While a pure class is active, every byte appended is escaped losslessly (kPureEscape, kPureOpen
// and kPureClose each become kPureEscape and a digit), so the only raw marks in a record are the ones
// log_pure_call writes. With no pure class active it appends as std::string does: records are as before.
struct RecordText : std::string {
    using std::string::operator=;
    RecordText& operator+=(std::string_view text);
};
RecordText g_log;

// R-PURE-ORDER. An engine expression call the evidence proves pure (its engine function writes only its output
// buffer, and the script's `Get` it reads its inputs through writes only *dest) is logged between these marks,
// keyed by its class: kPureOpen CLASS ":" ef{...} kPureClose. A run of adjacent marked calls is compared as a
// multiset of (class, inputs, values read): sorted before the compare, so every call still counts, with
// repetition. Anything unmarked (an impure call, any other record text) keeps its place and bounds the runs, so
// no pure call moves across a call that could change what it reads.
constexpr char kPureEscape = '\x1d';
constexpr char kPureOpen = '\x1e';
constexpr char kPureClose = '\x1f';
constexpr char kPureMarks[] = {kPureOpen, kPureClose, '\0'};
constexpr char kEscapedBytes[] = {kPureEscape, kPureOpen, kPureClose, '\0'};
struct PureCall {
    const char* name;
    u64 typehash;
    const char* get_evidence;
    const char* function_evidence;   // empty: the engine function is unread, so the call is not pure
};
constexpr PureCall kPureCalls[] = {
    {"R15NETINT", 0x7a814a0a9b21489cull,
     "catalog README stage 14 (Get is a leaf: no calls, no stack frame); EXPRESSION_GET_READ.tsv, EXPRESSION_INPUTS.tsv "
     "(the body copies the members instanced, localvars, componentname, name, actorname into *dest)",
     ""},   // R15NETINT::function__ is in echovr.exe and has not been read there
};
std::set<u64> g_assumed_pure;   // --assume-pure: harness rows only (the oracle refuses it with --census-cache)
bool g_pure_unwired = false;     // --harness-mutant pure_unwired: the lookup hands every class the unmarked call
std::size_t g_pure_calls_compared = 0;   // marked calls sorted into a compared record or pass, for --expect-pure-reads

bool table_has_proven_entry() {
    for (const PureCall& c : kPureCalls) {
        if (*c.get_evidence && *c.function_evidence) return true;
    }
    return false;
}
bool pure_order_active() { return table_has_proven_entry() || !g_assumed_pure.empty(); }

// The table entry of a class whose calls are logged as pure, or null.
const PureCall* pure_entry(u64 typehash) {
    if (g_pure_unwired) return nullptr;
    for (const PureCall& c : kPureCalls) {
        if (c.typehash == typehash && ((*c.get_evidence && *c.function_evidence) || g_assumed_pure.count(typehash))) return &c;
    }
    return nullptr;
}

RecordText& RecordText::operator+=(std::string_view text) {
    if (!pure_order_active()) {
        append(text);
        return *this;
    }
    for (std::size_t at = 0;;) {
        const std::size_t special = text.find_first_of(kEscapedBytes, at);
        append(text.substr(at, special - at));
        if (special == std::string_view::npos) return *this;
        push_back(kPureEscape);
        push_back(static_cast<char>('0' + (text[special] - kPureEscape)));
        at = special + 1;
    }
}

void log_pure_call(RecordText& log, const PureCall& c, std::string_view call) {
    log.push_back(kPureOpen);
    log += c.name;
    log += ":";
    log += call;
    log.push_back(kPureClose);
}

// The log as unmarked calls would have written it (pick_ports reads `port=value;` entries).
std::string without_pure_marks(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (std::size_t at = 0; at < s.size();) {
        const std::size_t mark = s.find_first_of(kPureMarks, at);
        out.append(s.substr(at, mark - at));
        if (mark == std::string_view::npos) break;
        const std::size_t key = s[mark] == kPureOpen ? s.find(':', mark) : std::string_view::npos;
        at = key == std::string_view::npos ? mark + 1 : key + 1;
    }
    return out;
}
const std::string& log_for_ports(std::string& scratch) {
    if (!pure_order_active()) return g_log;
    scratch = without_pure_marks(g_log);
    return scratch;
}

// Sorts each run of adjacent marked calls in place, marks kept, and returns how many calls it sorted. A mark
// that does not bound one whole CLASS:ef{...} call (the refill mask can put a `?` over one) leaves the record
// byte for byte, in call order: unknown means not pure.
std::size_t sort_pure_calls(std::string& s) {
    if (!pure_order_active() || s.find_first_of(kPureMarks) == std::string::npos) return 0;
    const std::string_view text(s);
    std::string out;
    out.reserve(s.size());
    std::vector<std::string_view> run;
    std::size_t sorted = 0;
    const auto flush = [&] {
        std::sort(run.begin(), run.end());
        for (const std::string_view call : run) out += call;
        sorted += run.size();
        run.clear();
    };
    for (std::size_t at = 0; at < s.size();) {
        const std::size_t open = s.find_first_of(kPureMarks, at);
        if (open == std::string::npos) {
            flush();
            out += text.substr(at);
            break;
        }
        const std::size_t close = s.find_first_of(kPureMarks, open + 1);
        if (s[open] != kPureOpen || close == std::string::npos || s[close] != kPureClose) return 0;
        const std::string_view call = text.substr(open + 1, close - open - 1);
        const std::size_t key = call.find(':');
        if (key == std::string_view::npos || call.substr(key + 1, 3) != "ef{" || call.back() != '}') return 0;
        if (open != at) {
            flush();
            out += text.substr(at, open - at);
        }
        run.push_back(text.substr(open, close - open + 1));
        at = close + 1;
    }
    flush();
    s = std::move(out);
    return sorted;
}

// A body whose routing loops (a mutant can wire one) never returns; every callback it makes spends from
// this budget, refilled by each guarded call, and the call faults when it runs out.
std::size_t g_callbacks_per_call = 100'000;   // --harness-mutant cut_early: 500
std::size_t g_callbacks_left = g_callbacks_per_call;
// Two loops cut before they did anything look equal: a script with one of stock's that recorded less than this is not judged.
constexpr std::size_t kFewestRecorded = 1'000;
bool g_cut_too_early = false;
// A read of an engine output is not recorded, and a rebuild may read one output more or less often than stock. Spent
// from the same budget, such reads stop the two sides of an endless loop at different steps. They have a budget of their
// own between two recorded calls: both sides stop at the same recorded call, never earlier than on one budget.
std::size_t g_reads_left = g_callbacks_per_call;
void out_of_callbacks() { RaiseException(0xE0C0FFEE, EXCEPTION_NONCONTINUABLE, 0, nullptr); }
void spend_callback() {
    g_reads_left = g_callbacks_per_call;
    if (--g_callbacks_left == 0) out_of_callbacks();
}
void spend_read() {
    if (--g_reads_left == 0) out_of_callbacks();
}
bool stopped_at_limit() { return g_callbacks_left == 0 || g_reads_left == 0; }
std::size_t recorded_calls() { return g_callbacks_per_call - g_callbacks_left; }

bool g_engine_lives = false;   // --frames: an engine step waits some frames and leaves by any of its exits, by its number and time
u64  g_live_time = 0;
std::map<u64, std::vector<u64>> g_live_pins;   // stock's step -> its exits
bool g_interpreted_now = false;                // the module under test runs in the player's host
std::size_t g_long_frames = 0;                 // --frames
bool g_measure_speed = false;                  // --speed
// While ours runs under the oracle: our node id -> stock's where the numbering differs.
const std::map<u64, u64>* g_stock_of_ours = nullptr;
bool g_engine_nodes_wait = false;   // the parked save: every engine node keeps its thread waiting

int g_threads_now = 0;   // threads of the graph under test, 0 for one that is only driven
// The turn each running thread of the graph under test carries from its for loop. A body that waits for a function it called
// keeps its own, and the function's threads carry none, so all are looked at.
std::string live_turns(const void* thread) {
    std::string s;
    const Graph* graph = thread != nullptr ? static_cast<const Thread*>(thread)->graph : nullptr;
    if (graph == nullptr || graph->threads == nullptr) return s;
    for (int i = 0; i < g_threads_now; ++i) {
        const Thread& t = static_cast<const Thread*>(graph->threads)[i];
        if (t.currentnode != -1 && t.iteratorcount != 0) s += "i" + std::to_string(i) + ":" + std::to_string(t.iteratorcount) + ";";
    }
    return s;
}

i64 fake_nodefunction(void* thread, void*) {
    spend_callback();
    g_log += "nf;" + live_turns(thread);
    if (g_engine_lives) {
        Thread& t = *static_cast<Thread*>(thread);
        u64 node = static_cast<u64>(t.currentnode);
        if (g_stock_of_ours != nullptr)
            if (const auto it = g_stock_of_ours->find(node & 0xFFFFFFFFull); it != g_stock_of_ours->end()) node = (node & ~0xFFFFFFFFull) | it->second;
        u64 draw = (node ^ static_cast<u64>(t.starttime) * 0x9E3779B97F4A7C15ull) * 0xD6E8FEB86659FD93ull;
        draw ^= draw >> 32;
        if (t.nodestate <= 0) {
            if (draw % 5 == 0) return 0;
            t.nodestate = 1;
            return -1;
        }
        if (++t.nodestate <= static_cast<i64>(1 + draw / 5 % 7)) return -1;
        const auto pins = g_live_pins.find(node);
        return pins == g_live_pins.end() ? 0 : static_cast<i64>(pins->second[draw / 35 % pins->second.size()]);
    }
    if (!g_engine_nodes_wait) return 0;
    // As LoadLevel does while its level loads: the first entry marks the node begun, every entry waits.
    static_cast<Thread*>(thread)->nodestate = 1;
    return -1;
}
std::set<u64> g_get_vocabulary;   // every input name hash any shipped `Get` answers
constexpr int kValueTypes = 8;
// Every name under every value type, in one order. A `Get`'s first call in a run finds out which it answers. The others are
// asked at every call too, but looked at together. Past kFewestRecorded calls of one entry they take turns, one in
// kOpenTurns each time: asking all of them was 85 % of the time of an endless loop.
struct GetQuestion {
    i64 name;
    int type;
};
struct GetQuestions {
    std::vector<GetQuestion> answered, open;
    std::size_t turn = 0;
};
constexpr std::size_t kOpenTurns = 16;
std::map<const void*, GetQuestions> g_get_questions;
bool g_get_answered_late = false;   // a `Get` answered a question its first call left open: the script is not compared
bool g_expr_zero = false;           // every engine expression output reads as zero
bool g_small_counts = false;        // an engine expression's whole number reads as 0 to 1023
std::optional<u64> g_expr_fill;     // every 8-byte engine expression output reads as this (a switch's case key)
// A boundary pass: every integer input reads `i`, every number input `f` (bit patterns), so a compare
// meets its constant (or its other operand) exactly and one step either side. A value pass also sets
// every flag input to `flag` (0 or 1); elsewhere a flag reads a byte of the output buffer.
// A symbol pass leaves the numbers alone and puts a compared constant in each symbol input it names
// ("var <variable>", or "port <member>" for an engine output), the rest patterned: the pattern never
// holds a constant a compare tests. One body's compares get every combination of their constants, so
// `a == x && b == y` meets both at once. Each runs with every flag at 0 and at 1, so a flag the
// compare is combined with does not mask it.
struct BoundaryInput {
    u32 i;
    u32 f;
    int flag = -1;
    std::map<std::string, u64> symbols;
    // A text pass (HELPER_CLASS_DESIGN 4.7): the one text input `text_input` ("var <name>", "port <member>" or
    // "fparam <offset>") reads `text`; every other input keeps its pattern.
    std::string text_input;
    std::string text;
    // A divisor pass: these sources of one divisor ("var <hash>", "port <member>", "fparam <offset>") at
    // zero and everything else patterned, so no other divide by zero faults the body before this one.
    std::set<std::string> zeroed;
    auto operator<=>(const BoundaryInput&) const = default;
};
const BoundaryInput* g_boundary = nullptr;
bool g_text_corpus_boundary = false;   // --text-corpus boundary: the text passes run too
std::set<std::string> g_operator_inputs;   // "hash/" of each engine input an operator root computes
std::set<u64> g_expression_node_ids;       // the expression nodes of the graph under test
std::size_t g_thread_data_len = 16;   // the module under test's script_get_thread_data_len
constexpr std::size_t kLoopCounters = 12;   // where a thread data block's loop counters begin
bool g_lost_loop_counters = false;    // must-fail: ours comes out of a load with every loop counter 0
bool g_loop_counters = true;          // false in the probes that keep some nodes alone
const std::map<u64, u64>* g_our_ids = nullptr;   // the inverse of g_stock_of_ours

// A node's full id carries its slot above the 32-bit id the graph numbers; only the id is renamed.
u64 our_node(u64 stock) {
    if (g_our_ids == nullptr) return stock;
    const auto it = g_our_ids->find(stock & 0xFFFFFFFFull);
    return it == g_our_ids->end() ? stock : (stock & ~0xFFFFFFFFull) | it->second;
}

// The oracle drives a shuffle from its first deal and never past its last exit, and a random draw only from
// the start times its run gives, so both are judged where they are read: stock's and our compiled bodies
// must lift as the same SHUFFLE or RANDOM_BRANCH, the recognizer running each on wrapped states or on
// chosen start times. Empty when they agree.
std::string drawn_exit_difference(const es::ScriptModule& stock, const es::ScriptModule& ours, const std::map<u64, u64>& our_ids) {
    const auto shuffles = [](const es::ScriptModule& m) {
        std::map<std::string, std::map<std::string, es::FactValue>> out;
        for (es::FlowNodeRow& n : es::lift_flow_nodes(m).nodes) {
            if (n.kind == "SHUFFLE" || n.kind == "RANDOM_BRANCH") out.emplace(n.fn, std::move(n.fields));
        }
        return out;
    };
    const auto theirs = shuffles(stock);
    if (theirs.empty()) return {};
    const auto mine = shuffles(ours);
    constexpr std::string_view prefix = "execute_node_";
    for (const auto& [fn, fields] : theirs) {
        u64 id = std::strtoull(fn.c_str() + prefix.size(), nullptr, 16);
        if (const auto renamed = our_ids.find(id); renamed != our_ids.end()) id = renamed->second;
        char ours_fn[40];
        std::snprintf(ours_fn, sizeof ours_fn, "execute_node_%llx", static_cast<unsigned long long>(id));
        const auto it = mine.find(ours_fn);
        if (it == mine.end()) return "flow: " + fn + " is stock's SHUFFLE or RANDOM_BRANCH; our " + ours_fn + " does not run as one";
        if (it->second != fields) {
            // counts and exits read by a person: numbers in decimal (FWR-86)
            const auto row = [](const std::map<std::string, es::FactValue>& f) {
                std::string s;
                for (const auto& [k, v] : f) {
                    const std::optional<u64> n = v.bits_value();
                    s += (s.empty() ? "" : " ") + k + "=" + (n ? std::to_string(*n) : v.text());
                }
                return s;
            };
            return "flow: " + fn + " draws as " + row(fields) + "; ours as " + row(it->second);
        }
    }
    return {};
}

// Every 16-digit hex token naming one of our renumbered nodes, spelled as stock's node instead, so our
// records read in stock's numbering. Tokens are whole runs of 16 hex digits, as hex() prints an id.
void to_stock_numbering(std::string& s, const std::map<u64, u64>& stock_of_ours) {
    if (stock_of_ours.empty()) return;
    const auto is_hex = [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); };
    for (std::size_t i = 0; i < s.size();) {
        if (!is_hex(s[i])) { ++i; continue; }
        std::size_t end = i;
        while (end < s.size() && is_hex(s[end])) ++end;
        if (end - i == 16) {
            // next_node and currentnode can carry a slot above the 32-bit node id
            const u64 v = std::stoull(s.substr(i, 16), nullptr, 16);
            const auto it = stock_of_ours.find(v & 0xFFFFFFFFull);
            if (it != stock_of_ours.end()) s.replace(i, 16, hex((v & ~0xFFFFFFFFull) | it->second));
        }
        i = end;
    }
}

int expr_value_size(int valtype) {
    switch (valtype) {
        case 0: case 1: return 4;
        case 2: case 3: case 5: return 8;
        case 4: return 1;
        case 6: return 64;
        case 7: return 24;
        default: return 0;
    }
}

// The host has one `Get` for all expressions, so there the type tells them apart.
const void* question_key(void* inputs, void* get_raw) { return g_interpreted_now ? interpreted::asked_type(inputs) : get_raw; }

// The engine side of an expression: ask `Get` for every input name the corpus knows under every
// value type, log what it answers, and derive the whole output buffer from those answers, so a
// wrong input reaches every value later pulled out of it. A text pointer is compared as its text.
void log_expr_call(const void* thread, const PureCall* pure, void* outbuf, void* inputs, void* get_raw) {
    spend_callback();
    const auto get = reinterpret_cast<void (*)(void*, i64, int, void*)>(get_raw);
    std::string asked = "ef{";
    using Answer = std::array<u8, 96>;
    constexpr auto filled = [](u8 with) {
        Answer answer{};
        answer.fill(with);
        return answer;
    };
    static constexpr Answer untouched_a = filled(0xA5), untouched_b = filled(0x5A);
    const auto untouched = [](const Answer& x, const Answer& y) { return x == untouched_a && y == untouched_b; };
    Answer a = untouched_a, b = untouched_b, open_a = untouched_a, open_b = untouched_b;
    const auto ask = [&](const GetQuestion& q) {   // records the answer; false when there is none
        get(inputs, q.name, q.type, a.data());
        get(inputs, q.name, q.type, b.data());
        if (untouched(a, b)) return false;
        bool wrote = false;
        for (std::size_t i = 0; i < a.size(); ++i) wrote |= a[i] == b[i];
        if (wrote) {
            std::string v;
            if (q.type == 5 && std::memcmp(a.data(), b.data(), 8) == 0) {
                const char* s = nullptr;
                std::memcpy(&s, a.data(), 8);
                v = s ? "\"" + std::string(s, strnlen(s, 64)) + "\"" : "null";
            } else {
                // a vector input answers under the float type with all its lanes, so log every byte written
                int n = expr_value_size(q.type);
                for (int i = n; i < static_cast<int>(a.size()); ++i) n = a[i] == b[i] ? i + 1 : n;
                for (int i = 0; i < n; ++i) v += a[i] == b[i] ? hex_bytes(&a[i], 1) : "..";
            }
            asked += hex(static_cast<u64>(q.name)) + "/" + std::to_string(q.type) + "=" + v + ";";
        }
        a = untouched_a;
        b = untouched_b;
        return true;
    };
    GetQuestions& known = g_get_questions[question_key(inputs, get_raw)];
    if (known.open.empty() && known.answered.empty()) {
        GetQuestions first;   // apart from `known`: an input's own engine calls may ask the same `Get` meanwhile
        for (const u64 h : g_get_vocabulary) {
            for (int type = 0; type < kValueTypes; ++type) {
                const GetQuestion q{static_cast<i64>(h), type};
                (ask(q) ? first.answered : first.open).push_back(q);
            }
        }
        known = std::move(first);
    } else {
        for (const GetQuestion& q : known.answered) ask(q);
        const bool deep = recorded_calls() > kFewestRecorded;
        for (std::size_t i = g_engine_lives ? known.open.size() : deep ? known.turn++ % kOpenTurns : 0; i < known.open.size(); i += deep ? kOpenTurns : 1) {
            get(inputs, known.open[i].name, known.open[i].type, open_a.data());
            get(inputs, known.open[i].name, known.open[i].type, open_b.data());
        }
    }
    g_get_answered_late |= !untouched(open_a, open_b);
    asked += live_turns(thread) + "}";
    if (pure) log_pure_call(g_log, *pure, asked);
    else g_log += asked;
    auto* out = static_cast<u8*>(outbuf);
    if (g_expr_zero) {
        std::memset(out, 0, 768);
        return;
    }
    if (g_expr_fill) {
        for (int i = 0; i < 768; i += 8) std::memcpy(out + i, &*g_expr_fill, 8);
        return;
    }
    u64 seed = 0xcbf29ce484222325ull ^ (g_engine_lives ? g_live_time * 0x9E3779B97F4A7C15ull : 0);
    for (const char c : asked) seed = (seed ^ static_cast<u8>(c)) * 0x100000001b3ull;
    for (int i = 0; i < 768; ++i) {
        seed ^= seed << 13;
        seed ^= seed >> 7;
        seed ^= seed << 17;
        out[i] = static_cast<u8>(seed);
    }
}

// An expression output travels the other way: out of the engine's buffer into the caller's value.
const char* fake_text(u8 k) {
    static char texts[256][8];
    std::snprintf(texts[k], sizeof texts[k], "t%u", static_cast<unsigned>(k));
    return texts[k];
}
void fake_getter(void* outbuf, int offset, void* value) {
    spend_read();
    if (offset < 0 || offset >= static_cast<int>(g_ports.size())) {
        g_log += "bad-offset;";
        return;
    }
    const int code = g_ports[static_cast<std::size_t>(offset)].code;
    const u8* src = static_cast<const u8*>(outbuf) + (offset * 8) % 512;
    const bool divisor_pass = g_boundary != nullptr && !g_boundary->zeroed.empty();
    const bool symbol_pass = g_boundary != nullptr && !g_boundary->symbols.empty();
    const bool text_pass = g_boundary != nullptr && !g_boundary->text_input.empty();
    const bool text_here = text_pass && (code == 5 || code == 6) &&
                           g_boundary->text_input == "port " + g_ports[static_cast<std::size_t>(offset)].name;
    const auto compared = symbol_pass && code == 2 ? g_boundary->symbols.find("port " + g_ports[static_cast<std::size_t>(offset)].name)
                                                   : std::map<std::string, u64>::const_iterator{};
    if (divisor_pass && code <= 2 && g_boundary->zeroed.count("port " + g_ports[static_cast<std::size_t>(offset)].name)) {
        std::memset(value, 0, code == 2 ? 8 : 4);
    } else if (text_here && code == 5) {
        const char* s = g_boundary->text.c_str();
        std::memcpy(value, &s, 8);
    } else if (text_here) {
        auto* d = static_cast<char*>(value);
        const std::size_t n = (std::min)(g_boundary->text.size(), std::size_t{63});
        std::memcpy(d, g_boundary->text.data(), n);
        d[n] = 0;
    } else if (symbol_pass && code == 2 && compared != g_boundary->symbols.end()) {
        std::memcpy(value, &compared->second, 8);
    } else if (g_boundary != nullptr && !symbol_pass && !text_pass && !divisor_pass && (code == 0 || code == 1)) {
        std::memcpy(value, code == 0 ? &g_boundary->i : &g_boundary->f, 4);
    } else if (g_boundary != nullptr && code == 4 && g_boundary->flag >= 0) {
        *static_cast<u8*>(value) = static_cast<u8>(g_boundary->flag);
    } else if (code == 5) {
        const char* s = fake_text(src[0]);
        std::memcpy(value, &s, 8);
    } else if (code == 6) {
        auto* d = static_cast<char*>(value);
        for (int i = 0; i < 15; ++i) d[i] = static_cast<char>('a' + src[i] % 26);
        d[15] = 0;
    } else if (code == 1) {
        // Raw bits are a tiny, huge or NaN float about half the time, which the arithmetic they
        // feed absorbs (0.5 * 1e-30 + x == x): keep the random sign and mantissa, bound the exponent.
        u32 bits = 0;
        std::memcpy(&bits, src, 4);
        bits = (bits & 0x807FFFFFu) | (123u + (bits >> 23 & 15u)) << 23;
        std::memcpy(value, &bits, 4);
    } else if (code == 0 && (g_small_counts || g_engine_lives)) {
        u32 count = 0;
        std::memcpy(&count, src, 4);
        count &= g_engine_lives ? 7 : 1023;
        std::memcpy(value, &count, 4);
    } else {
        std::memcpy(value, src, member_size(code));
    }
}

// The EXTERNALFUNCTIONNODE bindings (slots 31..42): each call is recorded with its arguments, and the
// answers follow the node scenario, so every branch of a call into another actor's script is taken: a
// missing function (1), a refused slot (2), an owned update group (0), a callee still running (first
// step) then done.
std::string bytes_hex(const u8* p, std::size_t n);
struct ActorArg { u64 gamespace_idx[2]; u64 nodeid; };
struct MemSlot { int a, b; };
int g_ext_scenario = 0;
int g_ext_pending = 0;
std::map<u64, u32> g_ext_arg_sizes;   // parameter name -> bytes, from the graph's external calls
constexpr u32 kTextArgument = 64;     // the size the lift gives a text argument's buffer
std::string ext_args(const ActorArg& a, i64 target) {
    return "a=" + hex(a.gamespace_idx[0]) + "/" + hex(a.gamespace_idx[1]) + "/" + hex(a.nodeid) + ",t=" + hex(static_cast<u64>(target));
}
std::string slot_text(MemSlot s) { return std::to_string(s.a) + "/" + std::to_string(s.b); }
bool fake_ext_exists(Thread*, ActorArg a, i64 target, i64 function) {
    spend_callback();
    g_log += "xexists(" + ext_args(a, target) + ",f=" + hex(static_cast<u64>(function)) + ");";
    return g_ext_scenario != 1;
}
i64 fake_ext_genupdategroup(Thread*, ActorArg a, i64 target) {
    spend_callback();
    g_log += "xgroup(" + ext_args(a, target) + ");";
    return 40 + g_ext_scenario;
}
void fake_ext_reserveslot(Thread*, ActorArg a, i64 target, i64 function, bool release, bool flag, MemSlot* s) {
    spend_callback();
    g_log += "xreserve(" + ext_args(a, target) + ",f=" + hex(static_cast<u64>(function)) + "," + std::to_string(release) +
             std::to_string(flag) + ",in=" + slot_text(*s) + ");";
    *s = g_ext_scenario == 2 ? MemSlot{5, -1} : MemSlot{7, 3};
    g_ext_pending = 1;
}
void fake_ext_freeslot(Thread*, ActorArg a, i64 target, MemSlot s) {
    spend_callback();
    g_log += "xfree(" + ext_args(a, target) + ",s=" + slot_text(s) + ");";
}
void fake_ext_getparam(Thread*, ActorArg a, i64 target, i64 name, MemSlot s, void*) {
    spend_callback();
    g_log += "xgetparam(" + ext_args(a, target) + "," + hex(static_cast<u64>(name)) + ",s=" + slot_text(s) + ");";
}
void fake_ext_setparam(Thread*, ActorArg a, i64 target, i64 name, void* value, MemSlot s) {
    spend_callback();
    const auto size = g_ext_arg_sizes.find(static_cast<u64>(name));
    // a text argument is the address of a 64-byte buffer; the callee reads it up to the terminator, and
    // stock leaves the bytes after it uninitialized
    const auto* bytes = static_cast<const u8*>(value);
    const std::string shown = size == g_ext_arg_sizes.end()  ? std::string("?")
                              : size->second == kTextArgument ? "text:" + bytes_hex(bytes, static_cast<u32>(std::find(bytes, bytes + kTextArgument, u8{0}) - bytes))
                                                              : bytes_hex(bytes, size->second);
    g_log += "xsetparam(" + ext_args(a, target) + "," + hex(static_cast<u64>(name)) + "=" + shown + ",s=" + slot_text(s) + ");";
}
void fake_ext_call(Thread*, ActorArg a, i64 target, MemSlot s, i64 group, bool flag) {
    spend_callback();
    g_log += "xcall(" + ext_args(a, target) + ",s=" + slot_text(s) + ",g=" + std::to_string(group) + "," + std::to_string(flag) + ");";
}
void fake_ext_manualupdate(Thread*, ActorArg a, i64 target, i64 group) {
    spend_callback();
    g_log += "xstep(" + ext_args(a, target) + ",g=" + std::to_string(group) + ");";
}
int fake_ext_sentinelvalue(Thread*, ActorArg a, i64 target, MemSlot s) {
    spend_callback();
    g_log += "xsentinel(" + ext_args(a, target) + ",s=" + slot_text(s) + ")=" + std::to_string(g_ext_pending) + ";";
    return g_ext_pending > 0 ? g_ext_pending-- : 0;
}
bool fake_ext_shouldownthread(Thread*, ActorArg a, i64 target) {
    spend_callback();
    g_log += "xown(" + ext_args(a, target) + ");";
    return g_ext_scenario == 0;
}
void fake_reportcue(Thread*, i64 cue) {
    spend_callback();
    g_log += "xcue(" + hex(static_cast<u64>(cue)) + ");";
}
void fake_propagatecues(Thread*, ActorArg a, i64 target, MemSlot s) {
    spend_callback();
    g_log += "xcues(" + ext_args(a, target) + ",s=" + slot_text(s) + ");";
}
void bind_external(Bindings& b) {
    void* const fakes[] = {reinterpret_cast<void*>(&fake_ext_exists), reinterpret_cast<void*>(&fake_ext_genupdategroup),
                           reinterpret_cast<void*>(&fake_ext_reserveslot), reinterpret_cast<void*>(&fake_ext_freeslot),
                           reinterpret_cast<void*>(&fake_ext_getparam), reinterpret_cast<void*>(&fake_ext_setparam),
                           reinterpret_cast<void*>(&fake_ext_call), reinterpret_cast<void*>(&fake_ext_manualupdate),
                           reinterpret_cast<void*>(&fake_ext_sentinelvalue), reinterpret_cast<void*>(&fake_ext_shouldownthread),
                           reinterpret_cast<void*>(&fake_reportcue), reinterpret_cast<void*>(&fake_propagatecues)};
    for (int i = 0; i < 12; ++i) b.slot[31 + i] = fakes[i];
}

void* fake_lookup(i64) { return reinterpret_cast<void*>(&fake_nodefunction); }
void fake_exprfunction(void* thread, void* outbuf, void* inputs, void* get_raw) { log_expr_call(thread, nullptr, outbuf, inputs, get_raw); }
// One engine function per table entry, so a call knows its own class: no state carries from one call to the next.
using ExprFunction = void (*)(void*, void*, void*, void*);
template <std::size_t I>
void fake_pure_exprfunction(void* thread, void* outbuf, void* inputs, void* get_raw) {
    log_expr_call(thread, &kPureCalls[I], outbuf, inputs, get_raw);
}
template <std::size_t... I>
constexpr std::array<ExprFunction, sizeof...(I)> pure_expr_functions(std::index_sequence<I...>) {
    return {&fake_pure_exprfunction<I>...};
}
constexpr auto kPureExprFunctions = pure_expr_functions(std::make_index_sequence<std::size(kPureCalls)>{});
void* fake_exprlookup(i64 typehash) {
    const PureCall* pure = pure_entry(static_cast<u64>(typehash));
    return reinterpret_cast<void*>(pure ? kPureExprFunctions[static_cast<std::size_t>(pure - kPureCalls)] : &fake_exprfunction);
}
void fake_log(...) {}
// write_log: the format is recorded, so a refusal message is compared as text. A level other than 8
// is a node's own trace, whose arguments are behaviour too: it is recorded formatted.
void record_log(const char*, int level, const char* format, ...) {
    spend_callback();
    std::string text = format ? format : "";
    // the player's host passes a function's name where a compiled script has it in the format
    if ((level != 8 || interpreted::in_use()) && format) {
        char buf[1024];
        va_list args;
        va_start(args, format);
        const int len = std::vsnprintf(buf, sizeof buf, format, args);
        va_end(args);
        if (len >= 0) text.assign(buf, std::min<std::size_t>(static_cast<std::size_t>(len), sizeof buf - 1));
    }
    g_log += "log" + std::to_string(level) + ":" + text + ";";
}

// Text travels by pointer (code 5) or inline (code 6); both are compared as the text itself.
void fake_setter(void*, int offset, void* value) {
    spend_callback();
    if (offset < 0 || offset >= static_cast<int>(g_ports.size())) {
        g_log += "bad-offset;";
        return;
    }
    const Port& p = g_ports[static_cast<std::size_t>(offset)];
    g_log += p.name + "=";
    if (p.code == 5) {
        const char* s = *static_cast<const char* const*>(value);
        g_log += s ? "\"" + std::string(s) + "\"" : "null";
    } else if (p.code == 6) {
        g_log += "\"" + std::string(static_cast<const char*>(value), strnlen(static_cast<const char*>(value), 64)) + "\"";
    } else if (p.code == 3) {
        // Stock stores a sound symbol with a dword write into its 8-byte slot; the upper half is
        // whatever the stack held, so only the written half is compared.
        g_log += hex_bytes(value, 4);
    } else {
        g_log += hex_bytes(value, member_size(p.code));
    }
    g_log += ";";
}

void fake_bind(i64 typehash, const char* name, int code, int* offset, void** setter) {
    auto key = std::make_pair(static_cast<u64>(typehash), std::string(name));
    auto it = g_port_index.find(key);
    if (it != g_port_index.end() && g_ports[static_cast<std::size_t>(it->second)].code != code) {   // the same text, held in another way
        key.second += "/" + std::to_string(code);
        it = g_port_index.find(key);
    }
    if (it == g_port_index.end()) {
        it = g_port_index.emplace(key, static_cast<int>(g_ports.size())).first;
        g_ports.push_back({name, code});
    }
    *offset = it->second;
    *setter = reinterpret_cast<void*>(&fake_setter);
}

void fake_bind_expression(i64 typehash, const char* name, int code, int* offset, void** getter) {
    fake_bind(typehash, name, code, offset, getter);
    g_ports[static_cast<std::size_t>(*offset)].read = true;
    *getter = reinterpret_cast<void*>(&fake_getter);
}

std::vector<void*> g_blocks;
void* fake_alloc(void*, u64 n) {
    spend_callback();
    void* p = std::malloc(n + 16);
    std::memset(p, 0xCD, n + 16);   // uninitialised reads show up as a difference
    g_blocks.push_back(p);
    return p;
}

// ---- guarded calls: a fault in stock code is a finding about that body, not a harness crash -----

using SetupFn = void (*)(Bindings*);
using GraphFn = void (*)(Graph*);
using ExecFn = i64 (*)(Thread*);
using GetFn = int (*)(Graph*, i64, i64, void*);
using SetFn = int (*)(Graph*, i64, i64, void*, bool*, i64);

// Stock leaves some node bytes unwritten (a dword store into a qword member), so they hold whatever
// the stack held. Every guarded call first fills the stack it is about to use; running stock under
// two fills tells the bytes stock never wrote from the ones it did.
u8 g_stack_fill = 0xA5;

// A Send Event calls its own DLL's event_handler directly, never through the engine, so a send leaves
// a trace only through a listener of the same graph that it starts. To compare every send, whether or
// not this graph hears it, event_handler's entry is patched for the run with a jump to record_send,
// which logs the whole 56-byte event into g_log and calls through. The patch is lifted around the
// call; a call that faults leaves it lifted, and the next guarded call puts it back.
constexpr std::size_t kEventSize = 56;   // EXECUTION_GRAPH_EVENT: name, actor (24), actorname, component, userdata

struct SendHook {
    u8* entry = nullptr;
    u8 saved[12]{};
    u8 jump[12]{};
    bool armed = false;
};
SendHook g_send_hook;
bool g_delivering = false;   // the harness itself is handing event_handler an event: not a send
bool g_sends_unrecorded = false;   // stock's event_handler was too short to patch, so the interpreted side doesn't record either

void write_code(u8* at, const u8 (&bytes)[12]) {
    DWORD old = 0;
    VirtualProtect(at, sizeof bytes, PAGE_EXECUTE_READWRITE, &old);
    std::memcpy(at, bytes, sizeof bytes);
    VirtualProtect(at, sizeof bytes, old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, sizeof bytes);
}
void arm_send_hook() {
    if (g_send_hook.entry == nullptr || g_send_hook.armed) return;
    write_code(g_send_hook.entry, g_send_hook.jump);
    g_send_hook.armed = true;
}
void disarm_send_hook() {
    if (g_send_hook.entry == nullptr || !g_send_hook.armed) return;
    write_code(g_send_hook.entry, g_send_hook.saved);
    g_send_hook.armed = false;
}
void record_send(Graph* g, void* event) {
    if (!g_delivering) g_log += "send(" + hex_bytes(event, kEventSize) + ");";
    disarm_send_hook();
    reinterpret_cast<void (*)(Graph*, void*)>(g_send_hook.entry)(g, event);
    arm_send_hook();
}

void record_interpreted_send(const void* event) {
    if (!g_delivering && !g_sends_unrecorded) g_log += "send(" + hex_bytes(event, kEventSize) + ");";
}

// For one exercise() of a module: event_handler hooked from construction to destruction. A handler
// shorter than the 12-byte jump is patched only over the int3 padding after it; otherwise sends stay
// unrecorded and `unpatchable` says so, for the run record to show.
class SendRecording {
public:
    SendRecording(void* event_handler, u32 length) {
        if (event_handler == nullptr) return;
        u8* const entry = static_cast<u8*>(event_handler);
        for (u32 i = length; i < sizeof g_send_hook.jump; ++i) {
            if (entry[i] != 0xCC) {
                unpatchable = true;
                return;
            }
        }
        g_send_hook = SendHook{entry};
        std::memcpy(g_send_hook.saved, entry, sizeof g_send_hook.saved);
        const u64 target = reinterpret_cast<u64>(&record_send);
        g_send_hook.jump[0] = 0x48;   // mov rax, imm64
        g_send_hook.jump[1] = 0xB8;
        std::memcpy(g_send_hook.jump + 2, &target, sizeof target);
        g_send_hook.jump[10] = 0xFF;   // jmp rax
        g_send_hook.jump[11] = 0xE0;
        arm_send_hook();
    }
    ~SendRecording() {
        disarm_send_hook();
        g_send_hook = SendHook{};
    }
    SendRecording(const SendRecording&) = delete;
    SendRecording& operator=(const SendRecording&) = delete;
    bool unpatchable = false;
};

// A script function's parameter block, ending at a no-access page. A body that reads past its block then
// faults instead of reading whatever the harness keeps beside it, which differs between stock's run and
// ours: 59d6fe10's rebind once got a 128-byte block, and its fourth text parameter (at +192) read the
// boundary pass number left on the stack. Its node bodies then got a 256-byte block, and a body reading the
// third text parameter (+256) read a harness local: 07 in stock's run, 02 in ours.
constexpr std::size_t kPage = 4096;
bool g_short_rebind_block = false;   // must-fail: rebind gets that 128-byte block again
bool g_short_node_block = false;     // must-fail: node bodies get that 256-byte block again
std::array<const u8*, 4> g_guard_pages{};
volatile bool g_param_overrun = false;

LONG CALLBACK note_param_overrun(EXCEPTION_POINTERS* e) {
    const EXCEPTION_RECORD& r = *e->ExceptionRecord;
    if (r.ExceptionCode != EXCEPTION_ACCESS_VIOLATION || r.NumberParameters < 2) return EXCEPTION_CONTINUE_SEARCH;
    const auto* at = reinterpret_cast<const u8*>(r.ExceptionInformation[1]);
    for (const u8* page : g_guard_pages) {
        if (page != nullptr && at >= page && at < page + kPage) g_param_overrun = true;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

class ParamBlock {
public:
    explicit ParamBlock(std::size_t bytes) : size_(bytes) {
        static const PVOID handler = AddVectoredExceptionHandler(1, note_param_overrun);
        const std::size_t body = (bytes + kPage - 1) / kPage * kPage;
        base_ = static_cast<u8*>(VirtualAlloc(nullptr, body + kPage, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        DWORD was = 0;
        const auto slot = std::find(g_guard_pages.begin(), g_guard_pages.end(), nullptr);
        if (handler == nullptr || base_ == nullptr || !VirtualProtect(base_ + body, kPage, PAGE_NOACCESS, &was) ||
            slot == g_guard_pages.end()) {
            std::fprintf(stderr, "cannot place a %zu-byte parameter block before a guard page\n", bytes);
            std::exit(3);
        }
        guard_ = base_ + body;
        *slot = guard_;
        data_ = guard_ - bytes;
    }
    ~ParamBlock() {
        std::replace(g_guard_pages.begin(), g_guard_pages.end(), static_cast<const u8*>(guard_), static_cast<const u8*>(nullptr));
        VirtualFree(base_, 0, MEM_RELEASE);
    }
    ParamBlock(const ParamBlock&) = delete;
    ParamBlock& operator=(const ParamBlock&) = delete;
    u8* data() { return data_; }
    std::size_t size() const { return size_; }
    u8& operator[](std::size_t i) { return data_[i]; }

private:
    u8* base_ = nullptr;
    u8* guard_ = nullptr;
    u8* data_ = nullptr;
    std::size_t size_;
};

// Room for every parameter whatever its kind and padding: the largest kind, a text, is 64 bytes.
std::size_t param_block_bytes(const es::FunctionDefinition& fd) { return std::max<std::size_t>(512, 128 * fd.params.size()); }

// A body outside the function steps may belong to any of the script's functions.
std::size_t largest_param_block(const es::ScriptGraph& g) {
    std::size_t bytes = 512;
    for (const es::FunctionDefinition& fd : g.functions) bytes = (std::max)(bytes, param_block_bytes(fd));
    return bytes;
}

// Each 256 bytes shifted from the last, so a read 256 bytes off its parameter shows.
u8 node_param_byte(std::size_t i, int scenario) { return static_cast<u8>(i * 13 + 5 + scenario + (i >> 8) * 0x3B); }

std::string function_name(const es::FunctionDefinition& fd) {
    return fd.display.empty() ? "an unnamed script function" : "script function " + fd.display;
}

// A call keeps its state and then the callee's parameter block in its node buffer: five texts alone are 336 bytes
// (f762837d). An external callee is not among the script's functions, so the call's own values count too.
std::size_t node_buffer_bytes(const es::ScriptGraph& g, const es::NodeInstance& n) {
    const auto wired = std::count_if(g.data_edges.begin(), g.data_edges.end(), [&](const auto& e) { return e.dst.node.raw == n.id.raw; });
    return 128 + (std::max)(largest_param_block(g), 128 * (n.port_values.size() + static_cast<std::size_t>(wired)));
}

void check_param_overrun(const std::string& reader, bool stock) {
    if (!g_param_overrun) return;
    std::printf("PARAM-BLOCK-OVERRUN: %s read past the parameter block it was given (%s)\n", reader.c_str(),
                stock ? "stock's body: the harness gave it too short a block" : "ours: a codegen defect");
    std::fflush(stdout);
    std::exit(3);
}

__declspec(noinline) void fill_stack() {
    if (interpreted::in_use()) interpreted::forget_cut_call();
    arm_send_hook();
    g_callbacks_left = g_callbacks_per_call;
    g_reads_left = g_callbacks_per_call;
    // One `rep stosb`: a volatile byte loop took ~10 us a call, and setting the pattern makes a call per
    // variable, which cost a 566-body script over 280 s.
    u8 area[32 * 1024];
    __stosb(area, g_stack_fill, sizeof(area));
}

bool guarded_setup(SetupFn f, Bindings* b) {
    fill_stack();
    __try { f(b); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
bool guarded_graph(GraphFn f, Graph* g) {
    fill_stack();
    __try { f(g); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
// init_checkpoint as an entry guarded_graph can call
using CheckpointFn = void (*)(Graph*, i64);
CheckpointFn g_init_checkpoint = nullptr;
i64          g_checkpoint = 0;
void start_from_checkpoint(Graph* g) { g_init_checkpoint(g, g_checkpoint); }
bool guarded_event(void (*f)(Graph*, void*), Graph* g, void* ev) {
    fill_stack();
    bool ok = true;
    g_delivering = true;
    __try { f(g, ev); } __except (EXCEPTION_EXECUTE_HANDLER) { ok = false; }
    g_delivering = false;
    return ok;
}
struct Fault { u32 code; const void* at; u64 address; };
Fault g_last_fault{};
int note_fault(const EXCEPTION_POINTERS* e) {
    const EXCEPTION_RECORD& r = *e->ExceptionRecord;
    g_last_fault = {r.ExceptionCode, r.ExceptionAddress, r.NumberParameters >= 2 ? static_cast<u64>(r.ExceptionInformation[1]) : 0};
    return EXCEPTION_EXECUTE_HANDLER;
}
bool guarded_exec(ExecFn f, Thread* t, i64* ret) {
    fill_stack();
    __try { *ret = f(t); return true; } __except (note_fault(GetExceptionInformation())) { return false; }
}
bool guarded_set(SetFn f, Graph* g, i64 name, i64 type, void* value, bool* changed, i64 id = 0, int* ret = nullptr) {
    fill_stack();
    __try {
        const int r = f(g, name, type, value, changed, id);
        if (ret) *ret = r;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
bool guarded_count(int (*f)(), int* out) {
    fill_stack();
    __try { *out = f(); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
using FunctionCallFn = bool (*)(Graph*, u64, int*, void*, i64, u64, void*, u64, bool);
bool guarded_function_call(FunctionCallFn f, Graph* g, u64 name, int* sentinel, bool* out) {
    fill_stack();
    __try {
        *out = f(g, name, sentinel, nullptr, 0, 0, nullptr, 0, true);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

template <class F> void trampoline(void* f) { (*static_cast<F*>(f))(); }
bool guarded_call(void (*f)(void*), void* ctx) {
    fill_stack();
    __try { f(ctx); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
template <class F> bool guarded(F& f) { return guarded_call(&trampoline<F>, &f); }

struct Module {
    HMODULE h{};
    const es::ScriptModule* meta{};   // null: the script runs in the player's host
    void* at(const std::string& symbol) const {
        if (meta == nullptr) return interpreted::symbol(symbol);
        const auto it = meta->symbols().find(symbol);
        return it == meta->symbols().end() ? nullptr
                                           : reinterpret_cast<char*>(h) + it->second;
    }
};

struct VarProbe { std::string name; u64 name_hash; const Kind* kind; bool authored_default; std::optional<u64> id_key; };

std::vector<VarProbe> probes_for(const es::ScriptGraph& g) {
    std::vector<VarProbe> out;
    for (const es::ScriptVariable& v : g.variables) {
        if (v.ref.cls != es::ReferentClass::Variable || !v.ref.var_kind) continue;
        const std::string kind(es::var_kind_name(*v.ref.var_kind));
        for (const Kind& k : kKinds) {
            std::string lower = kind;
            std::transform(lower.begin(), lower.end(), lower.begin(), [](char c) { return static_cast<char>(std::tolower(c)); });
            if (lower != k.name) continue;
            const std::string h = v.ref.name.substr(v.ref.name.rfind('_') + 1);
            out.push_back({v.ref.name, std::stoull(h, nullptr, 16), &k, v.default_value.has_value(), v.id_key});
        }
    }
    return out;
}

// The engine sets and gets any variable stock's EXECUTION_DATA holds (`variable_<kind>_<name hash>`),
// whether or not a node of the graph reads it, so each one the graph lacks is driven too. Answers a
// member the harness cannot drive; empty when all are driven.
std::string add_stock_members(std::vector<VarProbe>& vars, const es::ScriptModule& stock) {
    const std::string block = "EXECUTION_DATA";
    const auto members = es::pdb_struct_members(stock, std::span<const std::string>(&block, 1));
    const auto layout = members.find(block);
    if (layout == members.end()) return "stock's PDB has no EXECUTION_DATA";
    const std::string prefix = "variable_";
    for (const es::DataVariable& m : layout->second) {
        if (!m.name.starts_with(prefix)) continue;
        if (std::any_of(vars.begin(), vars.end(), [&](const VarProbe& v) { return v.name == m.name; })) continue;
        const std::size_t cut = m.name.rfind('_');
        const std::string kind = cut > prefix.size() ? m.name.substr(prefix.size(), cut - prefix.size()) : "";
        const Kind* known = nullptr;
        for (const Kind& k : kKinds) {
            if (kind == k.name) known = &k;
        }
        const std::string digits = m.name.substr(cut + 1);
        if (known == nullptr || digits.empty() || digits.size() > 16 || digits.find_first_not_of("0123456789abcdef") != std::string::npos) {
            return "stock holds " + m.name + ", a variable the harness cannot drive";
        }
        vars.push_back({m.name, std::stoull(digits, nullptr, 16), known, false, std::nullopt});
    }
    return {};
}

std::string read_variables(GetFn get, Graph* g, const std::vector<VarProbe>& vars) {
    RecordText s;   // a variable's name is the script's own text
    for (const VarProbe& v : vars) {
        u8 buf[80];
        std::memset(buf, 0xEE, sizeof(buf));
        const int r = get ? get(g, static_cast<i64>(v.name_hash), static_cast<i64>(v.kind->typehash), buf) : -1;
        if (std::strcmp(v.kind->name, "string") == 0) {
            // a string variable is handed out by pointer: its text is compared, not its address
            const char* text = r == 1 ? *reinterpret_cast<const char* const*>(buf) : nullptr;
            s += v.name + ":" + std::to_string(r) + ":" + (text ? hex_bytes(text, strnlen(text, 64)) : "-") + ";";
            continue;
        }
        s += v.name + ":" + std::to_string(r) + ":" + hex_bytes(buf, v.kind->size) + ";";
    }
    return s;
}

// The bytes the shared pattern gives variable i; returns how many read_variables prints.
std::size_t pattern_bytes(const std::vector<VarProbe>& vars, std::size_t i, u8 (&buf)[80]) {
    std::memset(buf, 0, sizeof buf);
    const VarProbe& v = vars[i];
    if (std::strcmp(v.kind->name, "string") == 0) {
        std::snprintf(reinterpret_cast<char*>(buf), 64, "s2-%zu", i);
        return strnlen(reinterpret_cast<char*>(buf), 64);
    }
    if (std::strcmp(v.kind->name, "flag") == 0) {
        buf[0] = static_cast<u8>(i & 1);
    } else if (v.kind->size % 4 == 0 && std::strcmp(v.kind->name, "symbol") != 0 &&
               std::strcmp(v.kind->name, "actor") != 0) {
        for (unsigned k = 0; k < v.kind->size / 4; ++k) {
            const float f = 1.5f + static_cast<float>(i * 4 + k);
            std::memcpy(buf + 4 * k, &f, 4);
        }
    } else {
        for (unsigned k = 0; k < v.kind->size; ++k) buf[k] = static_cast<u8>(0x11 * (i + 1) + k);
    }
    return v.kind->size;
}

bool g_set_faulted = false;   // some module's set export faulted on the pattern since exercise() began

void write_pattern(SetFn set, Graph* g, const std::vector<VarProbe>& vars) {
    if (!set) return;
    for (std::size_t i = 0; i < vars.size(); ++i) {
        u8 buf[80];
        pattern_bytes(vars, i, buf);
        bool changed = false;
        const char* text = reinterpret_cast<const char*>(buf);   // a string is set from a `const char*`
        void* value = std::strcmp(vars[i].kind->name, "string") == 0 ? static_cast<void*>(&text) : buf;
        if (!guarded_set(set, g, static_cast<i64>(vars[i].name_hash), static_cast<i64>(vars[i].kind->typehash), value, &changed)) {
            g_set_faulted = true;
        }
    }
}

// What read_variables prints when every set of the pattern took effect.
std::string pattern_image(const std::vector<VarProbe>& vars) {
    std::string s;
    for (std::size_t i = 0; i < vars.size(); ++i) {
        u8 buf[80];
        const std::size_t n = pattern_bytes(vars, i, buf);
        s += vars[i].name + ":1:" + hex_bytes(buf, n) + ";";
    }
    return s;
}

// The boundary passes for a graph's compares: for each integer constant an operator root compares
// against, c-1, c and c+1; for each number constant, the floats either side of it and itself; and 0
// for both, which also puts two non-constant operands level with each other. A graph that divides gets
// the 0 pass too, and a pass per divisor source with only that source at zero, so a divide meets a zero
// divisor even where another divide by zero would fault the body first.
struct ValueInput { u32 i; float f; int flag; };
constexpr ValueInput kValueInputs[] = {{0xFFFFFFFFu, -2.5f, 0}, {0x00018000u, 2.5f, 1}};
// The symbol inputs an operator body compares against its constants ("var <name>" or "port <member>"),
// each with the constants it meets, through the arms of a select; then every combination of them, each
// input on one of its constants or left patterned, all-patterned excepted. Past kMaxCombinations, each
// input alone on each of its constants.
std::size_t step_operand(const std::vector<std::string_view>& steps, std::string_view arg) {
    return arg.starts_with('#') ? std::strtoull(std::string(arg.substr(1)).c_str(), nullptr, 10) + 1 : steps.size();   // steps[0] is the type
}
std::vector<std::string_view> step_args(std::string_view step) {
    std::vector<std::string_view> out;
    for (std::size_t at = step.find(' '); at != std::string_view::npos;) {
        const std::size_t next = step.find(' ', at + 1);
        out.push_back(step.substr(at + 1, next == std::string_view::npos ? next : next - at - 1));
        at = next;
    }
    return out;
}

std::vector<std::map<std::string, u64>> symbol_combinations(const std::vector<std::string_view>& steps) {
    constexpr std::size_t kMaxCombinations = 64;
    const auto operand = [&](std::string_view arg) { return step_operand(steps, arg); };
    const auto args = step_args;
    std::map<std::string, std::set<u64>> candidates;
    const auto collect = [&](auto&& self, std::size_t k, u64 constant, int depth) -> void {
        if (k >= steps.size() || depth > 16) return;
        const std::string_view s = steps[k];
        if (s.starts_with("var ")) {
            candidates["var " + std::string(s.substr(4))].insert(constant);
        } else if (s.starts_with("port ")) {
            candidates["port " + std::string(s.substr(s.rfind(' ') + 1))].insert(constant);
        } else if (s.starts_with("fparam q ")) {
            candidates["fparam " + std::string(s.substr(9))].insert(constant);
        } else if (s.starts_with("sel ")) {
            const std::vector<std::string_view> a = args(s);
            if (a.size() == 3) {
                self(self, operand(a[1]), constant, depth + 1);
                self(self, operand(a[2]), constant, depth + 1);
            }
        }
    };
    const auto constant_of = [&](std::size_t k) -> std::optional<u64> {
        if (k >= steps.size() || steps[k].size() != 18 || !steps[k].starts_with("q ")) return std::nullopt;
        return std::strtoull(std::string(steps[k].substr(2)).c_str(), nullptr, 16);
    };
    for (const std::string_view s : steps) {
        if (!s.starts_with("qieq ") && !s.starts_with("qine ")) continue;
        const std::vector<std::string_view> a = args(s);
        if (a.size() != 2) continue;
        const std::size_t l = operand(a[0]), r = operand(a[1]);
        if (const auto c = constant_of(r)) collect(collect, l, *c, 0);
        if (const auto c = constant_of(l)) collect(collect, r, *c, 0);
    }
    std::vector<std::map<std::string, u64>> out;
    std::size_t combinations = 1;
    for (const auto& [input, constants] : candidates) combinations = (std::min)(combinations * (constants.size() + 1), kMaxCombinations + 1);
    if (combinations > kMaxCombinations) {
        for (const auto& [input, constants] : candidates) {
            for (const u64 c : constants) out.push_back({{input, c}});
        }
        return out;
    }
    out.emplace_back();
    for (const auto& [input, constants] : candidates) {
        const std::size_t before = out.size();
        for (std::size_t k = 0; k < before; ++k) {
            for (const u64 c : constants) {
                std::map<std::string, u64> more = out[k];
                more[input] = c;
                out.push_back(std::move(more));
            }
        }
    }
    out.erase(out.begin());
    return out;
}

constexpr std::string_view kDivides[] = {"fdiv", "fdivz", "idiv", "irem"};

// Where each divisor an operator body divides by comes from, through the arms of a select and the
// conversions that keep a zero: "var <hash>", "port <member>" or "fparam <offset>".
std::set<std::string> divisor_sources(const std::vector<std::string_view>& steps) {
    static constexpr std::string_view kKeepZero[] = {"i2f", "f2i", "q2f", "b2i"};
    std::set<std::string> out;
    const auto collect = [&](auto&& self, std::size_t k, int depth) -> void {
        if (k >= steps.size() || depth > 16) return;
        const std::string_view s = steps[k];
        const std::string_view op = s.substr(0, s.find(' '));
        const std::vector<std::string_view> a = step_args(s);
        if (op == "var" && a.size() == 1 && a[0].size() >= 16) {
            const std::string_view hash = a[0].substr(a[0].size() - 16);
            if (hash.find_first_not_of("0123456789abcdef") == std::string_view::npos) out.insert("var " + std::string(hash));
        } else if (op == "port" && !a.empty()) {
            out.insert("port " + std::string(a.back()));
        } else if (op == "fparam" && a.size() == 2) {
            out.insert("fparam " + std::string(a[1]));
        } else if (op == "sel" && a.size() == 3) {
            self(self, step_operand(steps, a[1]), depth + 1);
            self(self, step_operand(steps, a[2]), depth + 1);
        } else if (a.size() == 1 && std::find(std::begin(kKeepZero), std::end(kKeepZero), op) != std::end(kKeepZero)) {
            self(self, step_operand(steps, a[0]), depth + 1);
        }
    };
    for (const std::string_view s : steps) {
        const std::string_view op = s.substr(0, s.find(' '));
        if (std::find(std::begin(kDivides), std::end(kDivides), op) == std::end(kDivides)) continue;
        const std::vector<std::string_view> a = step_args(s);
        if (a.size() == 2) collect(collect, step_operand(steps, a[1]), 0);
    }
    return out;
}

// Every operator DAG our module computes: those that feed a port and those whose value a log line prints.
std::vector<std::string_view> operator_bodies(const es::ScriptGraph& g) {
    std::vector<std::string_view> out;
    for (const es::ExpressionRoot& r : g.expression_roots) {
        if (r.body.starts_with("op:")) out.push_back(r.body);
    }
    for (const es::TraceCall& call : g.node_traces) {
        for (const es::TraceArg& arg : call.args) {
            if (arg.kind == es::TraceArg::Kind::Computed) out.push_back(arg.text);
        }
    }
    return out;
}

std::vector<BoundaryInput> boundary_inputs(const es::ScriptGraph& g) {
    static constexpr std::string_view kCompares[] = {"fgt", "fge", "fne", "igt", "ige", "ilt", "ile", "ieq", "ine"};
    static constexpr std::string_view kSymbolCompares[] = {"qieq", "qine"};
    std::set<BoundaryInput> out;
    const auto add_int = [&](std::int32_t c) {
        for (const i64 d : {-1, 0, 1}) {
            const std::int32_t v = static_cast<std::int32_t>(static_cast<u32>(c) + static_cast<u32>(d));
            out.insert({static_cast<u32>(v), std::bit_cast<u32>(static_cast<float>(v))});
        }
    };
    const auto add_float = [&](float c) {
        if (!std::isfinite(c)) return;
        for (const float v : {std::nextafter(c, -INFINITY), c, std::nextafter(c, INFINITY)}) {
            const bool fits = std::fabs(v) < 2.1e9f;
            out.insert({fits ? static_cast<u32>(static_cast<std::int32_t>(v)) : 0u, std::bit_cast<u32>(v)});
        }
    };
    for (const std::string_view body : operator_bodies(g)) {
        std::vector<std::string_view> steps;
        for (std::size_t at = 0; at < body.size();) {
            const std::size_t semi = (std::min)(body.find(';', at), body.size());
            steps.push_back(body.substr(at, semi - at));
            at = semi + 1;
        }
        const auto has_op = [&](auto&& ops) {
            return std::any_of(steps.begin(), steps.end(), [&](std::string_view s) {
                return std::find(std::begin(ops), std::end(ops), s.substr(0, s.find(' '))) != std::end(ops);
            });
        };
        if (has_op(kSymbolCompares)) {
            for (std::map<std::string, u64>& symbols : symbol_combinations(steps)) {
                for (const int flag : {0, 1}) out.insert({0, 0, flag, symbols});
            }
        }
        const bool compares = has_op(kCompares);
        const bool divides = has_op(kDivides) && !es::lift_kind_off("judge_divide_zero");
        if (divides) {
            for (const std::string& source : divisor_sources(steps)) out.insert(BoundaryInput{.i = 0, .f = 0, .flag = -1, .zeroed = {source}});
        }
        if (!compares && !divides) continue;
        add_int(0);
        add_float(0.0f);
        if (!compares) continue;
        for (const std::string_view s : steps) {
            if (s.size() != 10 || s[1] != ' ' || (s[0] != 'i' && s[0] != 'f')) continue;
            const u32 bits = static_cast<u32>(std::strtoul(std::string(s.substr(2)).c_str(), nullptr, 16));
            if (s[0] == 'i') add_int(static_cast<std::int32_t>(bits));
            else add_float(std::bit_cast<float>(bits));
        }
    }
    // The value passes, for every graph: a sign extension and a zero extension disagree on -1 and
    // 0x18000 (its bit 15 set), truncation, flooring and rounding disagree on -2.5 and 2.5, and a branch
    // on an engine flag or a flag variable takes each side.
    for (const ValueInput& v : kValueInputs) out.insert({v.i, std::bit_cast<u32>(v.f), v.flag});
    return {out.begin(), out.end()};
}

// The text corpus of 4.7: 4.6.3's texts (the fold-boundary characters around A-Z and a-z, mixed case,
// UTF-8, 62 and 63 bytes), 0x80 and 0xC8 0x61, a 63-byte run of one character, and each text constant
// the graph's operators hold with its case variants, one character more and one less, so a compare
// meets its constant exactly and just beside it.
std::vector<std::string> text_corpus(const es::ScriptGraph& g) {
    constexpr std::size_t kMaxText = 63;
    std::set<std::string> out{"", "a", "Z", "\x80", "\xC8" "a", "\xFF", std::string(kMaxText, 'x')};
    out.insert(std::begin(kBoundaryTexts), std::end(kBoundaryTexts));
    out.insert(boundary_text_of_length(kMaxText - 1));
    out.insert(boundary_text_of_length(kMaxText));
    const auto mapped = [](std::string s, auto f) {
        for (char& c : s) c = f(c);
        return s;
    };
    const auto upper = [](char c) { return c >= 'a' && c <= 'z' ? static_cast<char>(c - 0x20) : c; };
    const auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 0x20) : c; };
    const auto swapped = [&](char c) { return upper(c) != c ? upper(c) : lower(c); };
    for (const std::string_view body : operator_bodies(g)) {
        for (std::size_t at = body.find(";s "); at != std::string_view::npos; at = body.find(";s ", at + 1)) {
            const std::size_t end = (std::min)(body.find(';', at + 1), body.size());
            const std::string hexed(body.substr(at + 3, end - at - 3));
            if (hexed.size() % 2 != 0 || hexed.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos) continue;
            std::string c;
            for (std::size_t k = 0; k + 1 < hexed.size() && c.size() < kMaxText; k += 2) {
                c += static_cast<char>(std::strtoul(hexed.substr(k, 2).c_str(), nullptr, 16));
            }
            out.insert(c);
            out.insert(mapped(c, upper));
            out.insert(mapped(c, lower));
            out.insert(mapped(c, swapped));
            if (c.size() < kMaxText) out.insert(c + "a");
            if (!c.empty()) out.insert(c.substr(0, c.size() - 1));
        }
    }
    return {out.begin(), out.end()};
}

bool logs_computed_values(const es::ScriptGraph& g) {
    return std::ranges::any_of(g.node_traces, [](const es::TraceCall& call) {
        return std::ranges::any_of(call.args, [](const es::TraceArg& arg) { return arg.kind == es::TraceArg::Kind::Computed; });
    });
}

// Under --text-corpus boundary, and always for a script whose log lines print computed values (the other passes never
// hand it an empty text): each text input the module reads, in turn, over the corpus. The inputs
// are the text variables, the text expression outputs the module bound, and each text parameter an
// operator reads. Stock is exercised first and the port registry keeps its bindings, so ours, run
// second, has at least stock's inputs; a text port only ours binds adds passes and the records differ.
std::vector<BoundaryInput> text_boundary_inputs(const es::ScriptGraph& g, const std::vector<VarProbe>& vars) {
    if (!g_text_corpus_boundary && !logs_computed_values(g)) return {};
    std::set<std::string> inputs;
    for (const VarProbe& v : vars) {
        if (std::strcmp(v.kind->name, "string") == 0) inputs.insert("var " + v.name);
    }
    for (const Port& p : g_ports) {
        if (p.read && (p.code == 5 || p.code == 6)) inputs.insert("port " + p.name);
    }
    for (const std::string_view body : operator_bodies(g)) {
        for (std::size_t at = body.find(";fparam s "); at != std::string_view::npos; at = body.find(";fparam s ", at + 1)) {
            inputs.insert("fparam " + std::to_string(std::strtoul(std::string(body.substr(at + 10)).c_str(), nullptr, 10)));
        }
    }
    std::vector<BoundaryInput> out;
    if (inputs.empty()) return out;
    const std::vector<std::string> corpus = text_corpus(g);
    for (const std::string& input : inputs) {
        for (const std::string& text : corpus) {
            BoundaryInput b{0, 0};
            b.text_input = input;
            b.text = text;
            out.push_back(std::move(b));
        }
    }
    return out;
}

std::vector<BoundaryInput> all_boundary_inputs(const es::ScriptGraph& g, const std::vector<VarProbe>& vars) {
    std::vector<BoundaryInput> out = boundary_inputs(g);
    std::vector<BoundaryInput> text = text_boundary_inputs(g, vars);
    out.insert(out.end(), std::make_move_iterator(text.begin()), std::make_move_iterator(text.end()));
    return out;
}

// What a boundary pass keeps of a node body's record: its SHA-256 (first 128 bits) behind kDigestMark, so a
// script's records stay a few dozen bytes per pass however many passes the corpus makes. The mask below never
// masks inside a digest: a pass whose stock record follows the stack fill is compared whole.
constexpr char kDigestMark = '\x02';
constexpr std::size_t kDigestHex = 32;
std::string pass_digest(std::string_view pass) {
    const std::string sha = es::container_sha256(std::span(reinterpret_cast<const u8*>(pass.data()), pass.size()));
    return kDigestMark + sha.substr(0, kDigestHex);
}

std::string run_digest(std::string log) {
    if (g_stock_of_ours != nullptr) to_stock_numbering(log, *g_stock_of_ours);
    g_pure_calls_compared += sort_pure_calls(log);
    return pass_digest(log);
}

// What a faulted entry records. One stopped at the limit is compared by all it did until then: how many recorded calls
// it made, and their whole log, kept as a boundary pass is.
std::string fault_text() {
    if (!stopped_at_limit()) return "FAULTED";
    g_cut_too_early |= recorded_calls() < kFewestRecorded;
    const std::string calls = std::to_string(recorded_calls());
    std::fprintf(stderr, " [stopped at the limit after %s calls]", calls.c_str());
    return "FAULTED at the limit after " + calls + " calls " + run_digest(g_log);
}

// The variables for a boundary pass: integers at `b.i`, numbers (each component) at `b.f`, flags at
// `b.flag` when it is set, the rest at the shared pattern. A symbol pass sets its flags and its one
// symbol variable only.
void write_boundary(SetFn set, Graph* g, const std::vector<VarProbe>& vars, const BoundaryInput& b) {
    write_pattern(set, g, vars);
    if (!set) return;
    const auto store = [&](const VarProbe& v, void* value) {
        bool changed = false;
        if (!guarded_set(set, g, static_cast<i64>(v.name_hash), static_cast<i64>(v.kind->typehash), value, &changed)) g_set_faulted = true;
    };
    if (!b.text_input.empty()) {
        for (const VarProbe& v : vars) {
            if (b.text_input != "var " + v.name) continue;
            const char* text = b.text.c_str();   // a string is set from a `const char*`
            store(v, &text);
        }
        return;
    }
    for (const VarProbe& v : vars) {
        if (!b.zeroed.empty()) {
            u8 zero[80]{};
            if (b.zeroed.count("var " + hex(v.name_hash))) store(v, zero);
            continue;
        }
        const std::string_view kind = v.kind->name;
        const bool number = kind == "real" || kind == "real2" || kind == "real3" || kind == "real4";
        if (kind == "flag" && b.flag >= 0) {
            u8 flag = static_cast<u8>(b.flag);
            store(v, &flag);
        } else if (!b.symbols.empty()) {
            const auto compared = b.symbols.find("var " + v.name);
            if (compared == b.symbols.end()) continue;
            u64 symbol = compared->second;
            store(v, &symbol);
        } else if (kind == "int" || number) {
            u8 buf[80]{};
            for (unsigned k = 0; k < v.kind->size / 4; ++k) std::memcpy(buf + 4 * k, number ? &b.f : &b.i, 4);
            store(v, buf);
        }
    }
}

// A function's parameter block for a boundary pass: each parameter an operator root reads
// (`fparam <type> <offset>`) at the boundary value of its type, every other byte the integer's.
void fill_boundary_params(const es::ScriptGraph& g, const BoundaryInput& b, ParamBlock& block) {
    u8* const params = block.data();
    const std::size_t size = block.size();
    if (!b.zeroed.empty()) {
        for (std::size_t at = 0; at < size; ++at) params[at] = node_param_byte(at, 0);
        for (const std::string& source : b.zeroed) {
            if (!source.starts_with("fparam ")) continue;
            const std::size_t offset = std::strtoul(source.c_str() + 7, nullptr, 10);
            if (offset + 4 <= size) std::memset(params + offset, 0, 4);
        }
        return;
    }
    if (!b.text_input.empty()) {
        // a text pass: the plain pattern, with the one text parameter it names
        for (std::size_t i = 0; i < size; ++i) params[i] = node_param_byte(i, 0);
        if (!b.text_input.starts_with("fparam ")) return;
        const std::size_t offset = std::strtoul(b.text_input.c_str() + 7, nullptr, 10);
        if (offset + 64 > size) return;
        std::memset(params + offset, 0, 64);
        std::memcpy(params + offset, b.text.data(), (std::min)(b.text.size(), std::size_t{63}));
        return;
    }
    for (std::size_t at = 0; at + 4 <= size; at += 4) std::memcpy(params + at, &b.i, 4);
    for (const es::ExpressionRoot& r : g.expression_roots) {
        if (!r.body.starts_with("op:")) continue;
        for (std::size_t at = r.body.find(";fparam "); at != std::string::npos; at = r.body.find(";fparam ", at + 1)) {
            const char type = r.body[at + 8];
            const std::size_t offset = std::strtoul(r.body.c_str() + at + 10, nullptr, 10);
            if ((type == 'f' || type == 'i') && offset + 4 <= size) std::memcpy(params + offset, type == 'f' ? &b.f : &b.i, 4);
            if (type == 'b' && b.flag >= 0 && offset < size) params[offset] = static_cast<u8>(b.flag);
            if (type == 's' && offset + 64 <= size) {
                // a text unlike the background and every other offset's, so a read 8 bytes off shows
                char text[64]{};
                std::snprintf(text, sizeof text, "param@%zu i=%u", offset, b.i);
                std::memcpy(params + offset, text, sizeof text);
            }
        }
    }
    // a symbol parameter compared against a constant: the boundary passes it the constant
    for (const auto& [key, symbol] : b.symbols) {
        if (!key.starts_with("fparam ")) continue;
        const std::size_t offset = std::strtoul(key.c_str() + 7, nullptr, 10);
        if (offset + 8 <= size) std::memcpy(params + offset, &symbol, 8);
    }
}

// The lift carries no variable defaults (S9), and stock's show in every body run on a fresh graph.
// Stock's defaults are captured once and set into ours before those runs, so a body is compared on
// its own behaviour; the defaults themselves are still compared, and reported as the lift gap.
enum class Defaults { Keep, Capture, Apply };
Defaults g_defaults_mode = Defaults::Keep;
std::vector<std::array<u8, 80>> g_stock_defaults;

void capture_defaults(GetFn get, Graph* g, const std::vector<VarProbe>& vars) {
    g_stock_defaults.assign(vars.size(), {});
    for (std::size_t i = 0; i < vars.size() && get; ++i) {
        u8* slot = g_stock_defaults[i].data();
        get(g, static_cast<i64>(vars[i].name_hash), static_cast<i64>(vars[i].kind->typehash), slot);
        if (std::strcmp(vars[i].kind->name, "string") == 0) {
            // get hands out a pointer into stock's graph, which is freed before ours runs: keep the text
            // itself behind the pointer, as a `const char*` set takes it
            const char* text = *reinterpret_cast<const char* const*>(slot);
            char* kept = reinterpret_cast<char*>(slot + sizeof(char*));
            const std::size_t n = text ? strnlen(text, 63) : 0;
            std::memcpy(kept, text ? text : "", n);
            kept[n] = 0;
            *reinterpret_cast<char**>(slot) = kept;
        }
    }
}

void apply_defaults(SetFn set, Graph* g, const std::vector<VarProbe>& vars) {
    for (std::size_t i = 0; i < vars.size() && i < g_stock_defaults.size() && set; ++i) {
        bool changed = false;
        set(g, static_cast<i64>(vars[i].name_hash), static_cast<i64>(vars[i].kind->typehash), g_stock_defaults[i].data(),
            &changed, 0);
    }
}

struct Run {
    std::string defaults;                      // variables straight after init_allocate
    std::string after_set;                     // variables after the shared pattern was set
    std::map<u64, std::string> nodes;          // node -> its execution record; absent = not run
    std::map<u64, std::string> timelines;      // clip node -> its thread entry run over time; absent = no entry
    std::map<u64, std::string> operator_ports; // node -> what it pushed on the ports operator roots feed
    std::map<u64, std::string> operator_inputs; // node -> the operator-computed engine inputs it evaluated with
    std::string graph;                        // thread counts, autorun, execute_graph, events
    std::string id_sets;                      // sets by id key alone, and by a name with another variable's key
    std::string persist;                      // a driven graph's save, decoded, then a fresh graph loaded from it and driven on
    std::string persist_cross;                // the same load, from stock's save
    std::set<u64> faulted;
    std::size_t boundary_passes{};            // boundary inputs each node body also ran under
    bool setup_ok{}, allocate_ok{}, set_faulted{};
};

using Event = es::FlowEvent;

// ---- save / load: the engine's checkpoint and net-rejoin stream (cscriptcs.cpp SaveLoad) ----------

constexpr std::size_t kNodeBuffer = 4096;
constexpr std::size_t kMaxSave = 786432;   // the engine's save buffer; a bigger save is refused
using SaveFn = void (*)(Graph*, char*, int*);
std::vector<char> g_stock_save;   // stock's save, kept from its run for ours to load
SaveSites g_stock_save_sites;     // what stock's save held that a broken load could lose
int g_stock_shutdown_logged = 0;
bool g_cross_load = true;         // false when ours numbers nodes differently: stock's save names stock's nodes

struct SaveReader {
    const std::vector<char>& b;
    std::size_t at = 0;
    bool ok = true;
    template <class T> T take() {
        T v{};
        if (at + sizeof(T) > b.size()) { ok = false; return v; }
        std::memcpy(&v, b.data() + at, sizeof(T));
        at += sizeof(T);
        return v;
    }
    std::string bytes(std::size_t n) {
        if (at + n > b.size()) { ok = false; return {}; }
        const std::string s = hex_bytes(b.data() + at, n);
        at += n;
        return s;
    }
};

// Ours' records are renamed to stock's numbering only after the run, so entries are sorted as they will
// read then: a rebuild that numbers nodes differently lists node-keyed entries in stock's order.
std::string joined(std::vector<std::string> items) {
    std::vector<std::pair<std::string, std::string>> by_stock_name;
    by_stock_name.reserve(items.size());
    for (std::string& i : items) {
        std::string name = i;
        if (g_stock_of_ours != nullptr) to_stock_numbering(name, *g_stock_of_ours);
        by_stock_name.emplace_back(std::move(name), std::move(i));
    }
    std::sort(by_stock_name.begin(), by_stock_name.end());
    std::string s;
    for (const auto& [name, i] : by_stock_name) s += i + ",";
    return s;
}

// From two decoded streams, a freshly allocated graph's and the driven graph's: how many running
// threads the driven save holds, and the variables it saves with a value other than the fresh one.
SaveSites save_sites(const std::string& fresh, const std::string& driven) {
    SaveSites out;
    if (const std::size_t at = driven.find(";threads "); at != std::string::npos) out.threads = std::atoi(driven.c_str() + at + 9);
    const auto values = [](const std::string& decoded) {
        std::map<u64, std::string> v;
        for (int section = 6; section < 17; ++section) {
            const std::string open = "}s" + std::to_string(section) + "{";
            const std::size_t begin = decoded.find(open);
            if (begin == std::string::npos) continue;
            const std::size_t end = decoded.find('}', begin + open.size());
            std::istringstream items(decoded.substr(begin + open.size(), end - begin - open.size()));
            for (std::string item; std::getline(items, item, ',');) {
                const std::size_t eq = item.find('=');
                if (eq != std::string::npos) v[std::stoull(item.substr(0, eq), nullptr, 16)] = item.substr(eq + 1);
            }
        }
        return v;
    };
    const std::map<u64, std::string> before = values(fresh);
    for (const auto& [key, value] : values(driven)) {
        const auto was = before.find(key);
        if (was == before.end() || was->second != value) out.changed.push_back(key);
    }
    return out;
}

// The stream decoded section by section, each section's entries sorted, so two modules keeping the
// same state in a different member order read the same; it says where the bytes stop making sense.
std::string decode_save(const std::vector<char>& bytes, const es::ScriptGraph& g) {
    std::set<u64> own_functions;
    for (const es::FunctionDefinition& f : g.functions) own_functions.insert(f.name_hash);
    SaveReader r{bytes};
    std::string s = "v" + std::to_string(r.take<u8>());
    s += " seed " + std::to_string(r.take<int>()) + ";";
    // value size per section; -1 a group of entries, -2 a shuffle, -3 a string
    static constexpr int kSizes[17] = {4, -1, -1, 4, 4, -2, 4, 8, 12, 16, 16, 4, 8, 4, 1, -3, 24};
    for (int section = 0; section < 17 && r.ok; ++section) {
        const int count = r.take<int>();
        std::vector<std::string> items;
        for (int i = 0; i < count && r.ok; ++i) {
            const u64 key = r.take<u64>();
            std::string item = hex(key) + "=";
            if (kSizes[section] == -1) {
                const int n = r.take<int>();
                std::vector<std::string> inner;
                for (int k = 0; k < n && r.ok; ++k) {
                    const u64 sub = r.take<u64>();
                    inner.push_back(hex(sub) + "=" + r.bytes(4));
                }
                item += "[" + joined(inner) + "]";
            } else if (kSizes[section] == -2) {
                const int n = r.take<int>();
                item += r.bytes(4 + 4 * static_cast<std::size_t>(n > 0 ? n : 0));
            } else if (kSizes[section] == -3) {
                std::size_t end = r.at;
                while (end < bytes.size() && bytes[end] != 0) ++end;
                item += r.bytes(end - r.at);
                r.take<u8>();
            } else {
                item += r.bytes(static_cast<std::size_t>(kSizes[section]));
            }
            items.push_back(item);
        }
        s += "s" + std::to_string(section) + "{" + joined(items) + "}";
    }
    const int threads = r.ok ? r.take<int>() : 0;
    s += ";threads " + std::to_string(threads) + ":";
    for (int i = 0; i < threads && r.ok; ++i) {
        const int index = r.take<int>();
        const int data_index = r.take<int>();
        s += "t" + std::to_string(index) + " d" + std::to_string(data_index);
        for (int f = 0; f < 18 && r.ok; ++f) s += "," + hex(r.take<u64>());
        const u8 manual = r.take<u8>();
        const i64 spawned = r.take<i64>();
        s += ",m" + std::to_string(manual) + ",sp" + std::to_string(spawned) + ";";
    }
    const int data = r.ok ? r.take<int>() : 0;
    s += "data " + std::to_string(data) + ":";
    for (int i = 0; i < data && r.ok; ++i) {
        const u64 userdata = r.take<u64>();
        const int refs = r.take<int>();
        s += "u" + hex(userdata) + ",r" + std::to_string(refs);
        for (int section = 0; section < 8 && r.ok; ++section) {
            const int count = r.take<int>();
            std::vector<std::string> items;
            for (int k = 0; k < count && r.ok; ++k) {
                const u64 key = r.take<u64>();
                items.push_back(hex(key) + "=" + r.bytes(section == 7 ? 1 : 4));
            }
            s += "{" + joined(items) + "}";
        }
        s += ";";
    }
    s += "calls:";
    while (r.ok && r.at < bytes.size()) {
        const int sentinel = r.take<int>();
        const u64 name = r.take<u64>();
        s += std::to_string(sentinel) + "/" + hex(name);
        if (own_functions.count(name) != 0) {
            const u64 args = r.take<u64>();
            s += "/" + std::to_string(args);
            if (args != 0) { s += " arguments not decoded"; break; }
        }
        s += ";";
    }
    if (!r.ok) s += " runs past the saved bytes";
    return s;
}

// A listener filtered on a component variable hears the component the variable holds now.
void listened_component(const Event& e, GetFn get, Graph* g, const std::vector<VarProbe>& vars, u8 (&ev)[56]) {
    for (const VarProbe& v : vars) {
        if (!e.component_var.empty() && v.name == e.component_var && get) {
            get(g, static_cast<i64>(v.name_hash), static_cast<i64>(v.kind->typehash), ev + 40);
        }
    }
}

// The 56-byte event the engine hands event_handler, for listener `e` on graph `g`.
void make_event(const Event& e, GetFn get, Graph* g, const std::vector<VarProbe>& vars, u8 (&ev)[56]) {
    std::memset(ev, 0, sizeof(ev));
    std::memcpy(ev, &e.name, 8);
    for (const VarProbe& v : vars) {
        if (!e.actor_var.empty() && v.name == e.actor_var && get) {
            get(g, static_cast<i64>(v.name_hash), static_cast<i64>(v.kind->typehash), ev + 8);
        }
    }
    if (e.actor_const) std::memcpy(ev + 24, &*e.actor_const, 8);
    std::memcpy(ev + 32, ev + 24, 8);
    const u64 component = e.component.value_or(0x1234);
    const u64 userdata = 0x55;
    std::memcpy(ev + 40, &component, 8);
    std::memcpy(ev + 48, &userdata, 8);
    listened_component(e, get, g, vars, ev);
}

// The engine sets a variable from a CR row by name OR by the row's id (script_set_variable's alternate
// key). Each candidate key (0, every name hash, every lifted id key, one no variable has) is set under a
// name no variable has, then under every variable's name with the ids a CR row can carry for it (0, its
// name, its own key, one no variable has), each with its own value; the call's answer and the variables
// after each type's run are recorded. A name with another variable's key is not driven: stock answers
// it by the order of its compare chain, which the graph does not carry.
std::string id_key_sets(SetFn set, GetFn get, Graph* g, const std::vector<VarProbe>& vars) {
    constexpr u64 kNoName = 0x5EED0000C0FFEE11ULL;
    constexpr u64 kNoKey = 0x1D0000000000AB1DULL;
    std::set<u64> keys{0, kNoKey};
    std::set<u64> types;
    for (const VarProbe& v : vars) {
        keys.insert(v.name_hash);
        if (v.id_key) keys.insert(*v.id_key);
        types.insert(v.kind->typehash);
    }
    std::string s;
    unsigned probe = 0;
    const auto one = [&](u64 name, u64 type, u64 key, const VarProbe* as) {
        u8 buf[80];
        std::memset(buf, static_cast<int>(0x40 + (++probe % 0xA0)), sizeof buf);
        char text[16];
        std::snprintf(text, sizeof text, "id-%u", probe);
        const char* text_ptr = text;
        const bool string = as ? std::strcmp(as->kind->name, "string") == 0 : false;
        bool changed = false;
        int ret = -1;
        if (!guarded_set(set, g, static_cast<i64>(name), static_cast<i64>(type), string ? static_cast<void*>(&text_ptr) : buf,
                         &changed, static_cast<i64>(key), &ret)) {
            g_set_faulted = true;
            s += fault_text() + ";";
            return;
        }
        s += std::to_string(ret);
    };
    for (const u64 type : types) {
        const VarProbe* of_type = nullptr;
        for (const VarProbe& v : vars) {
            if (v.kind->typehash == type) of_type = &v;
        }
        s += "type " + hex(type) + " by id:";
        for (const u64 key : keys) one(kNoName, type, key, of_type);
        s += ";" + read_variables(get, g, vars) + "by name:";
        for (const VarProbe& v : vars) {
            if (v.kind->typehash != type) continue;
            std::set<u64> row_ids{0, kNoKey, v.name_hash};
            if (v.id_key) row_ids.insert(*v.id_key);
            for (const u64 key : row_ids) one(v.name_hash, type, key, &v);
            s += "/";
        }
        s += ";" + read_variables(get, g, vars);
    }
    return s;
}

// The distinct `ef{...}` upstream expression evaluations of a node record (the inputs each upstream
// node was evaluated with). Order and repetition are left out: evaluating a node again with the same
// inputs, or in another order, feeds nothing different, so it cannot excuse a changed operator value.
std::set<std::string> upstream_evaluations(const std::string& record) {
    std::set<std::string> out;
    for (std::size_t at = record.find("ef{"); at != std::string::npos; at = record.find("ef{", at + 1)) {
        out.insert(record.substr(at, record.find('}', at) - at + 1));
    }
    return out;
}

// The answers `Get` gave, in each upstream evaluation of a record, for the engine inputs an operator
// root computes (g_operator_inputs), sorted: the operator's verdict is the value, not the call order.
std::string operator_input_answers(const std::string& record) {
    std::vector<std::string> answers;
    for (std::size_t at = record.find("ef{"); at != std::string::npos; at = record.find("ef{", at + 1)) {
        const std::size_t end = record.find('}', at);
        std::string picked;
        for (std::size_t e = at + 3; e < end;) {
            const std::size_t semi = (std::min)(record.find(';', e), end);
            const std::string entry = record.substr(e, semi - e);
            if (g_operator_inputs.count(entry.substr(0, entry.find('/') + 1))) picked += entry + ";";
            e = semi + 1;
        }
        if (!picked.empty()) answers.push_back(picked);
    }
    std::sort(answers.begin(), answers.end());
    std::string out;
    for (const std::string& a : answers) out += "{" + a + "}";
    return out;
}

// The `port=value;` entries of a node record whose port is one of `ports` (`.` read as `_`, the
// member spelling); the `ef{...}` upstream evaluations are skipped whole.
std::string pick_ports(const std::string& log, const std::set<std::string>& ports) {
    std::string out;
    int depth = 0;
    std::size_t start = 0;
    for (std::size_t i = 0; i < log.size(); ++i) {
        if (log[i] == '{') ++depth;
        if (log[i] == '}') {
            --depth;
            start = i + 1;
        }
        if (depth != 0 || log[i] != ';') continue;
        const std::string entry = log.substr(start, i + 1 - start);
        start = i + 1;
        std::string name = entry.substr(0, entry.find('='));
        std::replace(name.begin(), name.end(), '.', '_');
        if (entry.find('=') != std::string::npos && ports.count(name)) out += entry;
    }
    return out;
}

// The flow-visible state: every thread in use, its position, its source and its thread data, the
// loop counters after the data's 12-byte prefix included.
std::string thread_table(const Graph& g, int count) {
    std::string s;
    const auto* td = static_cast<const char*>(g.threaddata);
    const std::size_t stride = g_thread_data_len;
    for (int i = 0; i < count; ++i) {
        const Thread& t = static_cast<const Thread*>(g.threads)[i];
        if (t.currentnode == -1 && t.data == nullptr) continue;
        const long long data = t.data ? (reinterpret_cast<const char*>(t.data) - td) / static_cast<long long>(stride) : -1;
        s += "t" + std::to_string(i) + ":" + hex(static_cast<u64>(t.currentnode)) + "," + std::to_string(t.nodestate) +
             "," + std::to_string(t.spawnedthread) + "," + hex(static_cast<u64>(t.sourceactor)) + "," +
             hex(static_cast<u64>(t.sourcecomponent)) + "," + (t.sentinels[1] ? "ev" : "-") + ",d" +
             std::to_string(data) + ",f" + (t.sentinels[2] ? "c" : "-") + (t.sentinels[3] ? "s" : "-") +
             (t.functioncalldata ? "p" : "-") + ",m" + hex(static_cast<u64>(t.rootexternalfunctioncallmemslot)) + "/" +
             hex(static_cast<u64>(t.externalfunctioncallmemslot)) + ",g" + std::to_string(t.updategroup) +
             (t.manualupdate ? ",M" : ",-") + ",i" + std::to_string(t.iteratorcount);
        if (t.sentinels[4]) {
            s += ",w@" + std::to_string(static_cast<const char*>(t.sentinels[4]) - (t.data ? static_cast<const char*>(t.data) : td));
        }
        struct ThreadData { void* userdata; int refcount; int pad; };
        if (t.data) {
            const auto* d = static_cast<const ThreadData*>(t.data);
            s += ",u" + hex(reinterpret_cast<u64>(d->userdata)) + ",r" + std::to_string(d->refcount);
            for (std::size_t at = kLoopCounters; g_loop_counters && at + 4 <= stride; at += 4) {
                int counter;
                std::memcpy(&counter, static_cast<const char*>(t.data) + at, 4);
                s += ",c" + std::to_string(counter);
            }
        }
        s += ";";
    }
    return s;
}

std::string bytes_hex(const u8* p, std::size_t n) {
    static const char* digits = "0123456789abcdef";
    std::string s;
    for (std::size_t i = 0; i < n; ++i) { s += digits[p[i] >> 4]; s += digits[p[i] & 15]; }
    return s;
}

void free_blocks() {
    for (void* p : g_blocks) std::free(p);
    g_blocks.clear();
}

// Thread 0 at a loop node, as a running thread: it holds a thread data block of its own.
void enter_loop(const Graph& graph, Thread& t, i64 node, u8* index, u8* params) {
    t.data = graph.threaddata;
    const i64 no_userdata = -1;
    const int one = 1;
    std::memcpy(graph.threaddata, &no_userdata, 8);
    std::memcpy(static_cast<char*>(graph.threaddata) + 8, &one, 4);
    t.currentnode = node;
    t.nodebuffer = index;
    t.functioncalldata = params;
    t.updategroup = -1;
    t.manualupdate = false;
}

// A for loop entered a few turns before its end, or run whole over few turns, so it ends by itself far below the limit: the
// index each body gets, the turn it stops at and what it leaves are compared. A body that waits is entered again, and the
// graph's other threads run in between, where a body that forks goes on.
template <class Fresh>
std::string run_loop_ends(ExecFn entry, GraphFn run_others, i64 node, const es::ScriptGraph& g, Fresh& fresh, Graph& graph, int threads,
                          GetFn get, SetFn set, const std::vector<VarProbe>& vars) {
    struct Span { int done, turns; };
    static constexpr Span kSpans[] = {{1, 3}, {0, 100}, {997, 3}, {0, 3'000}, {20'000, 3}, {0x40000000, 3}};
    constexpr int kMostEntries = 40;
    constexpr i64 kBetweenEntries = 5'000'000;
    std::string record;
    ParamBlock params(largest_param_block(g));
    bool cut = false;
    for (const auto& [done, turns] : kSpans) {
        if (cut) break;   // loops inside this one count as far, so the later spans would be cut as well
        for (const int flag : {0, 1}) {
            record += "[from " + std::to_string(done) + "+" + std::to_string(turns) + "/" + std::to_string(flag) + "]";
            if (!fresh()) return record + "allocate FAULTED;";
            const BoundaryInput input{static_cast<u32>(done + turns), std::bit_cast<u32>(1.5f), flag};
            write_boundary(set, &graph, vars, input);
            fill_boundary_params(g, input, params);
            std::vector<u8> index(kNodeBuffer, 0);
            std::memcpy(index.data(), &done, sizeof done);
            Thread& t = static_cast<Thread*>(graph.threads)[0];
            enter_loop(graph, t, node, index.data(), params.data());
            t.nodestate = 1;
            t.manualupdate = true;   // run_others leaves it alone
            g_log.clear();
            g_boundary = &input;
            i64 ret = 0;
            bool ran = guarded_exec(entry, &t, &ret);
            for (int entries = 1; ran && ret == -1 && entries < kMostEntries; ++entries) {
                graph.gametime += kBetweenEntries;
                g_log += "|";
                ran = guarded_graph(run_others, &graph) && guarded_exec(entry, &t, &ret);
            }
            g_boundary = nullptr;
            cut |= !ran && stopped_at_limit();
            record += ran ? run_digest(g_log + "ret=" + std::to_string(ret) + ",index=" + bytes_hex(index.data(), sizeof done) + ";" +
                                       thread_table(graph, threads) + read_variables(get, &graph, vars))
                          : fault_text();
            record += ";";
            free_blocks();
        }
    }
    return record;
}

bool r_nodes_seen(const Run& r, u64 node) { return r.nodes.count(node) != 0; }

std::string timeline_name(u64 id) {
    char b[48];
    std::snprintf(b, sizeof b, "execute_timeline_%llx", static_cast<unsigned long long>(id));
    return b;
}

std::optional<i64> clip_port(const es::NodeInstance& n, std::string_view port) {
    for (const auto& [name, v] : n.port_values) {
        if (name == port) return static_cast<i64>(v.bits);
    }
    return std::nullopt;
}

// A clip's thread entry (`execute_timeline_<id>`) as its SPAWN_WAIT arms it, stepped over time: before,
// at the edges of and through its window, and past it, at a fixed grid and the window the graph names.
// Then a fast-forward, an aborting graph, and a thread spawned after its window. Each step records the
// ports pushed, the return, the thread's timing fields, the result the clip leaves and the variables.
template <class Fresh>
std::string run_timeline(ExecFn entry, const es::NodeInstance& n, Fresh& fresh, Graph& graph, int threads, GetFn get,
                         const std::vector<VarProbe>& vars) {
    constexpr i64 kStart = 1000;
    std::set<i64> times;
    for (i64 k = -1; k <= 40; ++k) times.insert(kStart + k * 33333);
    const auto start = clip_port(n, "clip.start_us"), end = clip_port(n, "clip.end_us");
    if (start && end && *start >= 0 && *end >= *start && *end < (i64{1} << 40)) {
        for (const i64 at : {*start - 1, *start, *start + (*end - *start) / 3, *start + 2 * (*end - *start) / 3, *end - 1, *end, *end + 1}) {
            times.insert(kStart + at);
        }
    }
    std::string record;
    struct Pass { const char* name; bool fastforward, aborting, late; i64 state; int sentinel; };
    static constexpr Pass kPasses[] = {
        {"run", false, false, false, 1, 1}, {"alone", false, false, false, 1, 0}, {"first", false, false, false, 0, 1},
        {"ff", true, false, false, 1, 1},   {"abort", false, true, false, 0, 1},  {"late", false, false, true, 0, 1},
    };
    for (const Pass& pass : kPasses) {
        if (!fresh()) return record + pass.name + ":no graph;";
        std::vector<u8> nodebuffer(256);
        i64 result = 0;
        int sentinel = pass.sentinel;
        Thread& t = static_cast<Thread*>(graph.threads)[0];
        t.currentnode = static_cast<i64>(our_node(n.id.raw));
        t.nodestate = pass.state;
        t.nodebuffer = nodebuffer.data();
        t.timelinestarttime = kStart;
        t.spawntime = pass.late ? kStart + (i64{1} << 41) : kStart;
        t.starttime = -1;
        t.endtime = -1;
        t.overridetime = 0;   // the arming leaves it; only a fast-forward writes it
        t.timeline_result = &result;
        t.sentinels[0] = &sentinel;
        t.fastforward = pass.fastforward;
        // as arming a thread clears them: a delayed-init clip body must get past its yield
        t.manualupdate = t.initializeinprogress = t.needsdelayinit = false;
        graph.aborting = pass.aborting;
        record += std::string(pass.name) + "{";
        for (const i64 at : times) {
            graph.gametime = at;
            g_log.clear();
            i64 ret = 0;
            if (!guarded_exec(entry, &t, &ret)) {
                record += fault_text();
                break;
            }
            record += "@" + std::to_string(at - kStart) + ":" + g_log + "ret=" + std::to_string(ret) + ",st" + std::to_string(t.nodestate) +
                      ",s" + std::to_string(t.starttime) + ",e" + std::to_string(t.endtime) + ",o" + std::to_string(t.overridetime) +
                      ",r" + std::to_string(result) + ",n" + std::to_string(sentinel) + ";";
            if (pass.fastforward || pass.aborting || pass.late) break;   // these leave on their first step
        }
        t.nodebuffer = nullptr;
        t.timeline_result = nullptr;
        t.sentinels[0] = nullptr;
        record += "}" + thread_table(graph, threads) + read_variables(get, &graph, vars);
        free_blocks();
    }
    return record;
}

Bindings engine_bindings() {
    Bindings b{};
    b.slot[0] = reinterpret_cast<void*>(&fake_lookup);
    b.slot[1] = reinterpret_cast<void*>(&fake_exprlookup);
    b.slot[2] = reinterpret_cast<void*>(&fake_bind);
    b.slot[3] = reinterpret_cast<void*>(&fake_bind_expression);
    b.slot[12] = reinterpret_cast<void*>(&record_log);
    b.slot[52] = reinterpret_cast<void*>(&fake_log);
    b.slot[53] = reinterpret_cast<void*>(&fake_log);
    bind_external(b);
    return b;
}

Run exercise(const Module& m, const es::ScriptGraph& g, const std::vector<VarProbe>& vars,
             const std::vector<Event>& events, bool bodies_only = false, bool inputs_only = false) {
    Run r;
    g_set_faulted = false;
    g_get_questions.clear();   // by address, and another module may be loaded there now
    g_interpreted_now = m.meta == nullptr;
    // The external-call fakes answer by scenario, and only the node passes set it: the graph passes before
    // them must not see the scenario the previous run (or script) ended on.
    g_ext_scenario = 0;
    g_ext_pending = 0;
    Bindings b = engine_bindings();
    g_ext_arg_sizes.clear();
    for (const es::NodeInstance& n : g.nodes) {
        if (n.type_class != "FLOW_CALLEXTERNAL") continue;
        std::map<std::string, u64> ports;
        for (const auto& [port, v] : n.port_values) ports[port] = v.bits;
        for (u64 k = 0; k < ports["external.count"]; ++k) {
            const std::string arg = "external.arg." + std::to_string(k);
            g_ext_arg_sizes[ports[arg + ".name"]] = static_cast<u32>(ports[arg + ".size"]);
        }
    }
    const auto setup = m.meta ? reinterpret_cast<SetupFn>(GetProcAddress(m.h, "setup_bindings")) : reinterpret_cast<SetupFn>(&interpreted::setup);
    r.setup_ok = setup && guarded_setup(setup, &b);
    if (!r.setup_ok) return r;
    // The engine reaches variables through the bound slots, never by symbol: a DLL may export a
    // second, untyped script_set_variable under the same name.
    const auto get = reinterpret_cast<GetFn>(b.slot[15]);
    const auto set = reinterpret_cast<SetFn>(b.slot[16]);

    int threads = 0, thread_data = 0;
    const auto count = [&](int slot, int& out) {
        if (b.slot[slot] && !guarded_count(reinterpret_cast<int (*)()>(b.slot[slot]), &out)) out = -1;
    };
    count(43, threads);
    count(44, thread_data);
    g_thread_data_len = b.slot[46] ? reinterpret_cast<u64 (*)()>(b.slot[46])() : 16;
    g_loop_counters = !bodies_only && !inputs_only;
    if (g_loop_counters) r.graph += "thread data " + std::to_string(g_thread_data_len) + ";";
    r.graph = "threads " + std::to_string(threads) + "/" + std::to_string(thread_data) + ";";
    u32 handler_length = 0;
    if (m.meta) {
        const auto found = m.meta->proc_lengths().find("event_handler");
        if (found != m.meta->proc_lengths().end()) handler_length = found->second;
    }
    const SendRecording sends(m.at("event_handler"), handler_length);
    if (m.meta) g_sends_unrecorded = sends.unpatchable;
    if (g_sends_unrecorded) r.graph += "sends unrecorded (event_handler too short to patch);";
    if (threads < 0 || thread_data < 0) return r;

    Graph graph{};
    const auto fresh = [&]() {
        graph = Graph{};
        graph.name = "s3";
        g_threads_now = threads;
        graph.alloc = reinterpret_cast<void*>(&fake_alloc);
        graph.nodesize = 256;
        graph.gametime = 1000;
        graph.deltatime = 16667;   // nonzero, so a body that scales by the frame time is compared
        return b.slot[4] && guarded_graph(reinterpret_cast<GraphFn>(b.slot[4]), &graph);
    };
    r.allocate_ok = fresh();
    if (!r.allocate_ok) return r;
    // As the engine calls it: an allocated graph, a live sentinel, silentlyfail, and a name no
    // function carries (a function-less script answers 1, stock with functions refuses the name).
    if (b.slot[23]) {
        int sentinel = 0;
        bool answer = false;
        const bool ran = guarded_function_call(reinterpret_cast<FunctionCallFn>(b.slot[23]), &graph, 0, &sentinel, &answer);
        r.graph += std::string("function_call(unknown)=") + (ran ? std::to_string(answer) : "FAULTED") + ",sentinel " +
                   std::to_string(sentinel) + ";";
    }
    r.defaults = read_variables(get, &graph, vars);
    if (g_defaults_mode == Defaults::Capture) capture_defaults(get, &graph, vars);
    write_pattern(set, &graph, vars);
    r.set_faulted = g_set_faulted;
    if (r.set_faulted) return r;
    r.after_set = read_variables(get, &graph, vars);
    free_blocks();
    if (!bodies_only && !inputs_only && set && fresh()) {
        write_pattern(set, &graph, vars);
        r.id_sets = id_key_sets(set, get, &graph, vars);
        r.set_faulted |= g_set_faulted;
        free_blocks();
        if (r.set_faulted) return r;
    }

    if (!bodies_only && !inputs_only) {
        // The graph entries: autorun, one step of every running thread, the initialize pass, then init_run.
        const auto run_entry = [&](GraphFn entry, const char* label) {
            g_log.clear();
            if (!entry || !guarded_graph(entry, &graph)) {
                r.graph += std::string(label) + ":" + fault_text() + ";";
                return;
            }
            r.graph += std::string(label) + ":" + g_log + thread_table(graph, threads) + read_variables(get, &graph, vars);
        };
        const auto run_graph = [&](int slot, const char* label) { run_entry(reinterpret_cast<GraphFn>(b.slot[slot]), label); };
        // Again once per boundary input: an entry thread may write a variable only when it meets a
        // compared constant (`x = x != none ? x : fallback`), which the pattern never is.
        const std::vector<BoundaryInput> gate_boundaries = all_boundary_inputs(g, vars);
        for (std::size_t pass = 0; pass <= gate_boundaries.size(); ++pass) {
            const BoundaryInput* boundary = pass > 0 ? &gate_boundaries[pass - 1] : nullptr;
            const std::string tag = boundary != nullptr ? " b" + std::to_string(pass - 1) : std::string();
            if (fresh()) {
                if (boundary != nullptr) write_boundary(set, &graph, vars, *boundary);
                else write_pattern(set, &graph, vars);
                g_boundary = boundary;
                run_graph(7, ("autorun" + tag).c_str());
                run_graph(11, ("execute_graph" + tag).c_str());
                for (int i = 0; i < threads; ++i) {
                    Thread& t = static_cast<Thread*>(graph.threads)[i];
                    if (t.currentnode != -1) t.initializeinprogress = true;
                }
                run_graph(5, ("initialize" + tag).c_str());
                // stepped again only when init_run started a thread, so a script without one is probed as before
                std::vector<bool> idle(static_cast<std::size_t>(threads));
                for (int i = 0; i < threads; ++i) idle[i] = static_cast<Thread*>(graph.threads)[i].currentnode == -1;
                run_graph(8, ("run" + tag).c_str());
                bool started = false;
                for (int i = 0; i < threads; ++i) started |= idle[i] && static_cast<Thread*>(graph.threads)[i].currentnode != -1;
                if (started) run_graph(11, ("execute_graph run" + tag).c_str());
                g_boundary = nullptr;
            }
            free_blocks();
        }

        // Each checkpoint init_checkpoint starts from, in a fresh graph and in one loaded from a save, then a
        // name it does not know.
        std::vector<u64> checkpoints;
        for (const es::NodeInstance& n : g.nodes) {
            for (const auto& [port, v] : n.port_values) {
                if (port == "entry.checkpoint") checkpoints.push_back(v.bits);
            }
        }
        if (!checkpoints.empty()) checkpoints.push_back(0x1234);
        for (const u64 name : checkpoints) {
            for (const bool loaded : {false, true}) {
                if (!fresh()) break;
                write_pattern(set, &graph, vars);
                graph.loadedsave = loaded;
                g_init_checkpoint = reinterpret_cast<CheckpointFn>(b.slot[6]);
                g_checkpoint = static_cast<i64>(name);
                run_entry(&start_from_checkpoint, ("checkpoint " + hex(name) + (loaded ? " loaded" : "")).c_str());
                run_graph(11, "execute_graph checkpoint");
                free_blocks();
            }
        }

        // Every listener's event, twice (the second meets the listener's limit), then missing the
        // component filter, then missing the actor filter; the event carries the patterned actor variable when it has one.
        for (const Event& e : events) {
            u8 ev[56];
            const u64 component = e.component.value_or(0x1234);
            const u64 userdata = 0x55;
            const auto handler = reinterpret_cast<void (*)(Graph*, void*)>(b.slot[49]);
            // A gated listener runs its gate again with every engine output zero, then once per boundary
            // input: the gate is a compare the node bodies never evaluate, and the pattern never meets its constant.
            const int passes = e.gated ? 2 + static_cast<int>(gate_boundaries.size()) : 1;
            for (int pass = 0; pass < passes; ++pass) {
                g_expr_zero = pass == 1;
                const BoundaryInput* boundary = pass >= 2 ? &gate_boundaries[static_cast<std::size_t>(pass - 2)] : nullptr;
                if (!fresh()) break;
                if (boundary != nullptr) write_boundary(set, &graph, vars, *boundary);
                else write_pattern(set, &graph, vars);
                g_boundary = boundary;
                const std::string pass_tag = (g_expr_zero ? "z" : "") + (boundary != nullptr ? "b" + std::to_string(pass - 2) : std::string());
                std::memset(ev, 0, sizeof(ev));
                std::memcpy(ev, &e.name, 8);
                if (!e.actor_var.empty()) {
                    for (const VarProbe& v : vars) {
                        if (v.name == e.actor_var && get) get(&graph, static_cast<i64>(v.name_hash), static_cast<i64>(v.kind->typehash), ev + 8);
                    }
                }
                if (e.actor_const) std::memcpy(ev + 24, &*e.actor_const, 8);
                std::memcpy(ev + 32, ev + 24, 8);
                std::memcpy(ev + 40, &component, 8);
                listened_component(e, get, &graph, vars, ev);
                std::memcpy(ev + 48, &userdata, 8);
                u8 matching[56];
                std::memcpy(matching, ev, sizeof(ev));
                // The missed actor and component filters go first: once a matching event has started the
                // thread, the listener's limit would hold off the next start whether or not the filter is there.
                for (const int k : {3, 2, 0, 1}) {
                    std::memcpy(ev, matching, sizeof(ev));
                    if (k == 2) {
                        u64 other = 0;
                        std::memcpy(&other, ev + 40, 8);
                        other ^= 1;
                        std::memcpy(ev + 40, &other, 8);
                    }
                    if (k == 3) {
                        for (int at : {8, 24, 32}) ev[at] ^= 1;   // gamespace, nodeid, actorname
                    }
                    g_log.clear();
                    if (!guarded_event(handler, &graph, ev)) { r.graph += "event:" + fault_text() + ";"; break; }
                    r.graph += "event " + hex(e.name) + "#" + std::to_string(k) + pass_tag + ":" + g_log +
                               thread_table(graph, threads);
                }
                // the threads the events started: through an initialize pass (where a delayed-init node
                // holds), then stepped as the next frames would step them
                for (int i = 0; i < threads; ++i) {
                    Thread& t = static_cast<Thread*>(graph.threads)[i];
                    if (t.currentnode != -1) t.initializeinprogress = true;
                }
                run_graph(5, "initialize after the event");
                for (int frame = 0; frame < 3; ++frame) run_graph(11, "after the event");
                free_blocks();
                g_boundary = nullptr;
            }
            g_expr_zero = false;
            g_boundary = nullptr;

            // same_actor matches on nodeid alone when either side's gamespace is -1: the event's, then
            // the filter variable's, each on a fresh graph, with idx and actorname changed so only that rule
            // can fire the listener.
            const VarProbe* filter = nullptr;
            for (const VarProbe& v : vars) {
                if (v.name == e.actor_var) filter = &v;
            }
            for (int side = 0; side < 2 && filter != nullptr && get && set; ++side) {
                if (!fresh()) break;
                write_pattern(set, &graph, vars);
                const i64 no_gamespace = -1;
                u8 actor[24];
                get(&graph, static_cast<i64>(filter->name_hash), static_cast<i64>(filter->kind->typehash), actor);
                std::memcpy(ev + 8, actor, 24);
                if (e.actor_const) std::memcpy(ev + 24, &*e.actor_const, 8);
                std::memcpy(ev + 32, ev + 24, 8);
                std::memcpy(ev + 40, &component, 8);
                listened_component(e, get, &graph, vars, ev);
                ev[16] ^= 1;
                ev[32] ^= 1;
                if (side == 0) {
                    std::memcpy(ev + 8, &no_gamespace, 8);
                } else {
                    std::memcpy(actor, &no_gamespace, 8);
                    bool changed = false;
                    set(&graph, static_cast<i64>(filter->name_hash), static_cast<i64>(filter->kind->typehash), actor, &changed, 0);
                }
                g_log.clear();
                if (!guarded_event(handler, &graph, ev)) { r.graph += "event gamespace -1:" + fault_text() + ";"; break; }
                r.graph += "event " + hex(e.name) + " gamespace -1 on " + (side == 0 ? "event" : "filter") + ":" + g_log +
                           thread_table(graph, threads);
                free_blocks();
            }
        }

        // Every script function, as the engine drives one: the exported tables, the parameter block
        // both ways, three external calls (the third silently failing), a rebind, a manual update of
        // the function's thread, its update group, and a shutdown by memslot.
        for (const es::FunctionDefinition& fd : g.functions) {
            if (!fresh()) break;
            write_pattern(set, &graph, vars);
            const u64 f = fd.name_hash;
            std::string rec = "function " + hex(f) + ":";
            const auto step = [&](const char* label, auto&& call) {
                g_log.clear();
                const bool ran = guarded(call);
                check_param_overrun(function_name(fd), g_defaults_mode != Defaults::Apply);
                if (!ran) { rec += std::string(label) + ":" + fault_text() + ";"; return false; }
                if (g_defaults_mode == Defaults::Capture && std::string_view(label) == "shutdown" && !g_log.empty()) ++g_stock_shutdown_logged;
                rec += std::string(label) + ":" + g_log + thread_table(graph, threads);
                return true;
            };
            u64 n = 0;
            auto tables = [&] {
                rec += std::to_string(reinterpret_cast<bool (*)(u64)>(b.slot[17])(f)) +
                       std::to_string(reinterpret_cast<bool (*)(u64)>(b.slot[17])(f ^ 1)) + ",";
                n = reinterpret_cast<u64 (*)(u64)>(b.slot[18])(f);
                rec += "n" + std::to_string(n);
                for (u64 i = 0; i < n && i < 64; ++i) {
                    rec += "," + hex(reinterpret_cast<u64 (*)(u64, u64)>(b.slot[19])(f, i)) + ":" +
                           hex(reinterpret_cast<u64 (*)(u64, u64)>(b.slot[20])(f, i));
                }
                rec += ";";
            };
            if (!step("tables", tables)) { r.graph += rec; continue; }
            ParamBlock mem(param_block_bytes(fd)), value(g_short_rebind_block ? 128 : param_block_bytes(fd));
            alignas(16) u8 out[128];
            for (std::size_t i = 0; i < mem.size(); ++i) mem[i] = static_cast<u8>(i * 7 + 1);
            for (std::size_t i = 0; i < value.size(); ++i) value[i] = static_cast<u8>((0xA0 ^ i) + (i >> 8) * 0x3B);
            for (const es::FunctionParam& p : fd.params) {
                auto roundtrip = [&] {
                    std::memset(out, 0, sizeof(out));
                    reinterpret_cast<void (*)(Graph*, u64, u64, const void*, void*)>(b.slot[21])(&graph, f, p.name, mem.data(), out);
                    // a flag is 0 or 1 in the game; the host makes it one, a compiled script copies the byte
                    const u64 type = reinterpret_cast<u64 (*)(u64, u64)>(b.slot[20])(f, static_cast<u64>(&p - fd.params.data()));
                    u8 flag = 1;
                    reinterpret_cast<void (*)(u64, u64, void*, void*)>(b.slot[22])(f, p.name, type == 0xC8C33E483C7F1FB7ull ? &flag : value.data(), mem.data());
                    rec += hex(p.name) + " get " + bytes_hex(out, sizeof(out)) + ";";
                };
                if (!step("param", roundtrip)) break;
            }
            rec += "mem " + bytes_hex(mem.data(), mem.size()) + ";";
            int s1 = 0, s2 = 0, s3 = 5, rebound = 0;
            const i64 memslot = 0x0000000500000003LL;
            const auto call = [&](int* sentinel, bool silently) {
                return [&, sentinel, silently] {
                    const bool ok = reinterpret_cast<FunctionCallFn>(b.slot[23])(&graph, f, sentinel, mem.data(), memslot, 7, nullptr, 0, silently);
                    rec += "ret" + std::to_string(ok) + ",s" + std::to_string(s1) + "/" + std::to_string(s2) + "/" +
                           std::to_string(s3) + ";";
                };
            };
            auto c1 = call(&s1, false), c2 = call(&s2, false), c3 = call(&s3, true);
            auto rebind = [&] {
                rebound = s1 + s2 + (s3 == 6);   // the game saves the counter with the call: the threads that count in it
                reinterpret_cast<void (*)(Graph*, int*, void*, i64)>(b.slot[24])(&graph, &rebound, value.data(), memslot);
            };
            auto manual = [&] {
                reinterpret_cast<void (*)(Graph*, int*)>(b.slot[28])(&graph, &rebound);
                rec += "s" + std::to_string(rebound) + ";" + read_variables(get, &graph, vars);
            };
            auto group = [&] { reinterpret_cast<void (*)(Graph*, i64)>(b.slot[29])(&graph, 7); };
            auto tick = [&] { reinterpret_cast<GraphFn>(b.slot[11])(&graph); };
            // Stock's shutdown repeats while any thread's node answers -1, without bound; a mutated graph can
            // make that last forever. Past the deadline the threads are taken out of the memslot so the pass
            // ends, and the record says it hung (stock's own graphs never do).
            // The watchdog's state lives out here: a fault inside the guarded call skips the lambda's destructors.
            std::atomic<bool> finished{false}, hung{false};
            std::thread watchdog;
            auto shutdown = [&] {
                watchdog = std::thread([&] {
                    for (int waited = 0; !finished && waited < 200; ++waited) Sleep(50);
                    if (finished || !graph.threads) return;
                    hung = true;
                    auto* ts = static_cast<volatile Thread*>(graph.threads);
                    for (int i = 0; i < threads; ++i) ts[i].rootexternalfunctioncallmemslot = ~memslot;
                });
                reinterpret_cast<void (*)(Graph*, i64)>(b.slot[25])(&graph, memslot);
                finished = true;
                rec += (hung ? "HUNG,s" : "s") + std::to_string(s1) + "/" + std::to_string(s2) + "/" + std::to_string(rebound) + ";";
            };
            step("call", c1) && step("call", c2) && step("call", c3) && step("rebind", rebind) &&
                step("manual", manual) && step("call", c1) && step("execute_graph", tick) && step("group", group) &&
                step("execute_graph", tick) && step("call", c2) && step("shutdown", shutdown);
            finished = true;
            if (watchdog.joinable()) watchdog.join();
            std::fprintf(stderr, "  function %s: %s, %zu characters\n", hex(f).c_str(),
                         rec.find("FAULTED") == std::string::npos ? "ran" : "FAULTED", rec.size());
            r.graph += rec;
            free_blocks();
        }

        // Save and load, as the engine does at a checkpoint or a net rejoin: a graph is driven until
        // threads wait on their events, saved, and the bytes are loaded into a fresh graph at a later
        // clock that is then driven on. Ours is loaded from stock's save as well.
        const auto save = reinterpret_cast<SaveFn>(b.slot[13]);
        const auto load = reinterpret_cast<SaveFn>(b.slot[14]);
        const auto handler = reinterpret_cast<void (*)(Graph*, void*)>(b.slot[49]);
        const auto drive = [&](const char* label, int slot) {
            g_log.clear();
            if (!b.slot[slot] || !guarded_graph(reinterpret_cast<GraphFn>(b.slot[slot]), &graph)) return std::string(label) + ":" + fault_text() + ";";
            return std::string(label) + ":" + g_log + thread_table(graph, threads) + read_variables(get, &graph, vars);
        };
        const auto fire_all = [&]() {
            std::string s;
            for (const Event& e : events) {
                u8 ev[56];
                make_event(e, get, &graph, vars, ev);
                g_log.clear();
                if (!handler || !guarded_event(handler, &graph, ev)) return s + "event:" + fault_text() + ";";
                s += "event " + hex(e.name) + ":" + g_log + thread_table(graph, threads);
            }
            return s;
        };
        const auto reload = [&](const std::vector<char>& from, bool with_events = true) {
            if (from.empty()) return std::string("no save to load");
            if (!fresh()) return std::string("load: allocate FAULTED");
            graph.gametime = 1000 + 4321000;
            std::vector<char> buffer(from);
            buffer.resize(kMaxSave, 0);
            int used = m.meta ? -7 : static_cast<int>(from.size());   // as the game does; a compiled script doesn't look
            auto call = [&] { load(&graph, buffer.data(), &used); };
            if (!guarded(call)) return std::string("load:FAULTED");
            for (int i = 0; g_lost_loop_counters && g_defaults_mode == Defaults::Apply && i < thread_data; ++i) {
                std::memset(static_cast<char*>(graph.threaddata) + g_thread_data_len * i + kLoopCounters, 0, g_thread_data_len - kLoopCounters);
            }
            std::string s = "load " + std::to_string(used) + (used == static_cast<int>(from.size()) ? "" : " NOT the saved size") +
                            (graph.loadedsave ? ",loadedsave" : "") + ",seed " + std::to_string(graph.seed) + ":" +
                            thread_table(graph, threads) + read_variables(get, &graph, vars);
            s += drive("execute_graph", 11);
            graph.gametime += 2000000;
            s += drive("execute_graph", 11);
            if (with_events) s += fire_all();
            s += drive("execute_graph", 11);
            return s;
        };
        // A save while a loop's body waits, and one more with every loop's counter set: a body that can't wait leaves its own at 0.
        // The counter is all that tells a loaded loop its body still runs.
        const auto save_in_loop = [&](ExecFn entry, i64 node, int flag) {
            const BoundaryInput few{3, std::bit_cast<u32>(1.5f), flag};
            std::vector<u8> index(kNodeBuffer, 0);
            ParamBlock params(largest_param_block(g));
            const auto at_loop = [&] {
                if (!fresh()) return false;
                write_boundary(set, &graph, vars, few);
                fill_boundary_params(g, few, params);
                enter_loop(graph, static_cast<Thread*>(graph.threads)[0], node, index.data(), params.data());
                return true;
            };
            const auto save_here = [&](std::string& s) {
                std::vector<char> bytes(kMaxSave, static_cast<char>(0xCD));
                int used = 0;
                auto call = [&] { save(&graph, bytes.data(), &used); };
                s += thread_table(graph, threads);
                if (!guarded(call) || used < 0 || static_cast<std::size_t>(used) > kMaxSave) {
                    s += "save:FAULTED or out of the engine's buffer;";
                    return std::vector<char>{};
                }
                bytes.resize(static_cast<std::size_t>(used));
                s += "save " + std::to_string(used) + ":" + decode_save(bytes, g) + ";";
                return bytes;
            };
            if (!at_loop()) return std::string("allocate FAULTED;");
            g_log.clear();
            g_engine_nodes_wait = true;
            g_boundary = &few;
            i64 ret = 0;
            const bool ran = guarded_exec(entry, static_cast<Thread*>(graph.threads), &ret);
            g_engine_nodes_wait = false;
            std::string s = ran ? g_log + "ret=" + std::to_string(ret) + ";" : fault_text() + ";";
            if (ran || at_loop()) {
                const std::vector<char> waiting = save_here(s);
                char* counters = static_cast<char*>(static_cast<Thread*>(graph.threads)->data);
                for (std::size_t at = kLoopCounters; counters != nullptr && at + 4 <= g_thread_data_len; at += 4) {
                    const int counter = 3 + static_cast<int>(at - kLoopCounters) / 4;
                    std::memcpy(counters + at, &counter, 4);
                }
                const std::vector<char> counting = save_here(s);
                // no events: the thread put at the loop holds a data block that no listener counts, so an event may find none left
                s += reload(waiting, false) + reload(counting, false);
            }
            g_boundary = nullptr;
            return s;
        };
        if (save && load && fresh()) {
            std::vector<char> fresh_bytes(kMaxSave, 0);
            int fresh_used = -1;
            auto save_fresh = [&] { save(&graph, fresh_bytes.data(), &fresh_used); };
            if (!guarded(save_fresh) || fresh_used < 0 || static_cast<std::size_t>(fresh_used) > kMaxSave) fresh_used = 0;
            fresh_bytes.resize(static_cast<std::size_t>(fresh_used));
            write_pattern(set, &graph, vars);
            graph.seed = 0x5EED;
            std::string s = drive("autorun", 7);
            s += drive("execute_graph", 11);
            s += fire_all();
            // Each function called and left to run, so the save holds the threads it parks.
            ParamBlock call_mem(largest_param_block(g));
            for (std::size_t i = 0; i < call_mem.size(); ++i) call_mem[i] = static_cast<u8>(i * 7 + 1);
            std::vector<int> call_sentinels(g.functions.size(), 0);
            for (std::size_t i = 0; i < g.functions.size(); ++i) {
                const u64 f = g.functions[i].name_hash;
                bool returned = false;
                auto call = [&] {
                    returned = reinterpret_cast<FunctionCallFn>(b.slot[23])(&graph, f, &call_sentinels[i], call_mem.data(),
                                                                           0x0000000500000003LL, 7, nullptr, 0, false);
                };
                g_log.clear();
                const bool called = b.slot[23] && guarded(call);
                check_param_overrun(function_name(g.functions[i]), g_defaults_mode != Defaults::Apply);
                if (!called) {
                    s += "call " + hex(f) + ":" + fault_text() + ";";
                    break;
                }
                s += "call " + hex(f) + ":ret" + std::to_string(returned) + "," + g_log + thread_table(graph, threads);
            }
            graph.gametime += 1500000;
            std::vector<char> bytes(kMaxSave, static_cast<char>(0xCD));
            int used = 0;
            auto call = [&] { save(&graph, bytes.data(), &used); };
            if (!guarded(call) || used < 0 || static_cast<std::size_t>(used) > kMaxSave) {
                r.persist = s + "save:FAULTED or out of the engine's buffer";
            } else {
                bytes.resize(static_cast<std::size_t>(used));
                if (char dir[MAX_PATH]; GetEnvironmentVariableA("MODLOAD_DUMP_SAVES", dir, MAX_PATH) > 0) {
                    static int saves_dumped = 0;
                    std::ofstream(std::string(dir) + "\\save_" + std::to_string(saves_dumped++) + ".bin", std::ios::binary)
                        .write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
                }
                r.persist = s + "save " + std::to_string(used) + ":" + decode_save(bytes, g) + ";" + reload(bytes);
                if (g_defaults_mode == Defaults::Capture) {
                    g_stock_save = bytes;
                    g_stock_save_sites = save_sites(decode_save(fresh_bytes, g), decode_save(bytes, g));
                }
                if (!g_cross_load) r.persist_cross = "not loaded: the rebuild numbers nodes differently";
                else r.persist_cross = reload(g_defaults_mode == Defaults::Apply ? g_stock_save : bytes);
            }
            // Saved again with every engine node waiting, as a level load keeps its thread: the instant
            // fake engine above never leaves a thread parked on an engine node, the game does.
            if (fresh()) {
                write_pattern(set, &graph, vars);
                graph.seed = 0x5EED;
                g_engine_nodes_wait = true;
                std::string p = drive("autorun", 7);
                p += drive("execute_graph", 11);
                p += fire_all();
                g_engine_nodes_wait = false;
                graph.gametime += 1500000;
                std::vector<char> parked(kMaxSave, static_cast<char>(0xCD));
                int parked_used = 0;
                auto save_parked = [&] { save(&graph, parked.data(), &parked_used); };
                if (!guarded(save_parked) || parked_used < 0 || static_cast<std::size_t>(parked_used) > kMaxSave) {
                    r.persist += " parked:" + p + "save:FAULTED or out of the engine's buffer";
                } else {
                    parked.resize(static_cast<std::size_t>(parked_used));
                    const std::string decoded = decode_save(parked, g);
                    r.persist += " parked:" + p + "save " + std::to_string(parked_used) + ":" + decoded + ";" + reload(parked);
                    if (g_defaults_mode == Defaults::Capture) {
                        const SaveSites parked_sites = save_sites(decode_save(fresh_bytes, g), decoded);
                        g_stock_save_sites.threads = (std::max)(g_stock_save_sites.threads, parked_sites.threads);
                    }
                }
            } else {
                r.persist += " parked: allocate FAULTED";
            }
            for (const es::NodeInstance& n : g.nodes) {
                if (n.type_class != "FLOW_FORLOOP" && n.type_class != "FLOW_WHILE") continue;
                const i64 node = static_cast<i64>(our_node(n.id.raw));
                const auto entry = reinterpret_cast<ExecFn>(m.at(execute_name(our_node(n.id.raw))));
                if (entry == nullptr) continue;
                for (const int flag : {0, 1}) {
                    r.persist += " in loop " + hex(n.id.raw) + "/" + std::to_string(flag) + ":" + save_in_loop(entry, node, flag);
                }
            }
        }
        free_blocks();
    }

    // Every node body under three conditions: the patterned variables with the node re-entered,
    // zeroed variables on first entry, and an initialize pass that asked for a delayed init. Then once
    // per boundary input, so a compare whose operator changed at its boundary pushes something else.
    const std::vector<BoundaryInput> boundaries = all_boundary_inputs(g, vars);
    r.boundary_passes = boundaries.size();
    // the parameter block for the bodies that read the enclosing function's parameters
    ParamBlock params(g_short_node_block ? 256 : largest_param_block(g));
    for (const es::NodeInstance& n : g.nodes) {
        const auto fn = reinterpret_cast<ExecFn>(m.at(execute_name(our_node(n.id.raw))));
        if (fn == nullptr) continue;
        std::string record, pushed, answered;
        bool answers_seen = false;
        std::set<std::string> fed;
        for (const es::ExpressionRoot& root : g.expression_roots) {
            if (root.dst.node == n.id && root.body.starts_with("op:")) {
                std::string port = root.dst.port;
                std::replace(port.begin(), port.end(), '.', '_');
                fed.insert(port);
            }
        }
        // A while is stepped twice (the spawn, then the step or the respawn) and also run on an ending
        // thread, the only way it leaves.
        const bool loop = n.type_class == "FLOW_WHILE" || n.type_class == "FLOW_FORLOOP";
        // A switch is also run once with its variable (or its engine expression's output) on each case
        // key, so every case's pin is compared.
        std::vector<u64> case_keys;
        const VarProbe* switched = nullptr;
        bool switched_on_expression = false;
        if (n.type_class == "FLOW_SWITCH") {
            for (const auto& [port, v] : n.port_values) {
                if (port.rfind("switch.key.", 0) == 0) case_keys.push_back(v.bits);
                if (port == "value.expression") switched_on_expression = v.bits != 0;
            }
            for (const es::VariablePortEdge& e : g.variable_port_edges) {
                if (e.dst.node != n.id || e.dst.port != "value") continue;
                for (const VarProbe& v : vars) {
                    if (v.name == e.referent.name) switched = &v;
                }
            }
            if ((switched == nullptr || set == nullptr) && !switched_on_expression) case_keys.clear();
        }
        // The operator probe adds a pass with every engine output zero, so a select on an engine
        // flag (arena's matchisprivate) is also taken the other way.
        // An external call also runs past its end time (3), and each scenario steps it twice: the call,
        // then the latched or waiting step.
        const bool external = n.type_class == "FLOW_CALLEXTERNAL";
        const int plain_scenarios = loop || external ? 4 : 3 + static_cast<int>(case_keys.size()) + (inputs_only ? 1 : 0);
        // A for loop also runs once with every engine output zero: a count read from the engine is then 0
        // and the bound is reached in the first step. A random engine count lies far past what two steps
        // reach, so without this pass an off-by-one bound never shows.
        const int zero_count_scenario = n.type_class == "FLOW_FORLOOP" ? plain_scenarios : -1;
        const int base_scenarios = plain_scenarios + (zero_count_scenario >= 0 ? 1 : 0);
        const int scenarios = base_scenarios + static_cast<int>(boundaries.size());
        // A loop to an engine's number is cut in pass 0. With the variables at their defaults (pass 1) its body may call
        // nothing, so no limit would end it before two billion rounds (e2559f42, node 21ea4a4): it gets a small number there.
        bool cut_in_first_pass = false;
        for (int scenario = 0; scenario < scenarios && !r.faulted.count(n.id.raw); ++scenario) {
            g_small_counts = scenario == 1 && cut_in_first_pass;
            if (!fresh()) break;
            const BoundaryInput* boundary = scenario >= base_scenarios ? &boundaries[static_cast<std::size_t>(scenario - base_scenarios)] : nullptr;
            if (boundary != nullptr) write_boundary(set, &graph, vars, *boundary);
            else if (scenario != 1 || bodies_only) write_pattern(set, &graph, vars);
            else if (g_defaults_mode == Defaults::Apply) apply_defaults(set, &graph, vars);
            if (scenario >= 3 && scenario < 3 + static_cast<int>(case_keys.size())) {
                bool changed = false;
                u64 key = case_keys[static_cast<std::size_t>(scenario - 3)];
                if (switched_on_expression) g_expr_fill = key;
                else set(&graph, static_cast<i64>(switched->name_hash), static_cast<i64>(switched->kind->typehash), &key, &changed, 0);
            }
            ParamBlock nodebuffer(node_buffer_bytes(g, n));
            Thread& t = static_cast<Thread*>(graph.threads)[0];
            if (loop || n.type_class == "FLOW_CALLFUNCTION" || n.type_class == "FLOW_FORK" || n.type_class == "FLOW_SPAWNWAIT") {
                // a running thread holds a thread data block, which a loop's body thread, a called
                // function's thread and every thread a fork or spawn arms share (without one, stock's
                // `++data->refcount` faulted and those bodies were never compared)
                t.data = graph.threaddata;
                const i64 no_userdata = -1;
                const int one = 1;
                std::memcpy(graph.threaddata, &no_userdata, 8);
                std::memcpy(static_cast<char*>(graph.threaddata) + 8, &one, 4);
            }
            t.currentnode = static_cast<i64>(our_node(n.id.raw));
            // a boundary pass re-enters the node, as the patterned pass does, so it pushes its inputs
            t.nodestate = scenario == 0 || boundary != nullptr ? 1 : 0;
            t.needsdelayinit = scenario == 2;
            t.nodebuffer = nodebuffer.data();
            if (boundary != nullptr) fill_boundary_params(g, *boundary, params);
            else for (std::size_t i = 0; i < params.size(); ++i) params[i] = scenario == 1 ? 0 : node_param_byte(i, scenario);
            t.functioncalldata = params.data();
            if ((loop || external) && scenario == 3) t.endtime = graph.gametime;
            g_ext_scenario = scenario;
            g_ext_pending = 0;
            g_log.clear();
            i64 ret = 0;
            const bool zero_count = scenario == zero_count_scenario;
            g_expr_zero = (inputs_only && scenario == plain_scenarios - 1) || zero_count;
            g_boundary = boundary;
            if (!m.meta) interpreted::take_arguments(&t, nodebuffer.data());
            const bool ran = guarded_exec(fn, &t, &ret);
            cut_in_first_pass |= scenario == 0 && stopped_at_limit();
            check_param_overrun("a " + n.type_class + " node", g_defaults_mode != Defaults::Apply);
            g_expr_zero = false;
            g_expr_fill.reset();
            if (!ran && (boundary != nullptr || zero_count || stopped_at_limit())) {
                // a body faulting on an extreme input is compared as that fault; each pass runs on a fresh graph,
                // so the passes after it still run (a zero divisor met after another divide by zero faulted)
                record += "[" + std::to_string(scenario) + "]" + fault_text() + ";";
                g_boundary = nullptr;
                free_blocks();
                continue;
            }
            if (!ran) {
                r.faulted.insert(n.id.raw);
                if (GetEnvironmentVariableA("MODLOAD_DUMP_FAULTS", nullptr, 0) > 0) {
                    std::fprintf(stderr, "\n  FAULT %s node %s %s scenario %d: code %08x at rva %llx, address %llx\n", m.meta ? m.meta->asset().c_str() : "interpreted",
                                 hex(n.id.raw).c_str(), n.type_class.c_str(), scenario,
                                 g_last_fault.code,
                                 static_cast<unsigned long long>(static_cast<const char*>(g_last_fault.at) - reinterpret_cast<const char*>(m.h)),
                                 static_cast<unsigned long long>(g_last_fault.address));
                }
                break;
            }
            if ((loop && scenario != 3) || external) {
                const std::string first = g_log + "ret=" + std::to_string(ret) + ";" + thread_table(graph, threads);
                g_log.clear();
                g_expr_zero = zero_count;
                const bool stepped = guarded_exec(fn, &t, &ret);
                cut_in_first_pass |= scenario == 0 && stopped_at_limit();
                check_param_overrun("a " + n.type_class + " node", g_defaults_mode != Defaults::Apply);
                g_expr_zero = false;
                if (!stepped && (zero_count || stopped_at_limit())) {
                    record += "[" + std::to_string(scenario) + "]" + fault_text() + ";";
                    g_boundary = nullptr;
                    free_blocks();
                    continue;
                }
                if (!stepped) {
                    r.faulted.insert(n.id.raw);
                    break;
                }
                g_log = first + "|" + g_log;
            }
            g_boundary = nullptr;
            // A call's sentinel and parameter block, and a for loop's index, live in the node buffer.
            if (!m.meta) interpreted::show_arguments(&t, nodebuffer.data());
            const std::string call_block = n.type_class == "FLOW_CALLFUNCTION" || n.type_class == "FLOW_FORLOOP" || external
                                               ? "nb=" + bytes_hex(nodebuffer.data(), nodebuffer.size()) + ";"
                                               : std::string();
            t.nodebuffer = nullptr;
            t.functioncalldata = nullptr;
            // ours is renumbered to stock's ids before its digest is taken, as its whole record is after the run
            const auto keep = [&](std::string& into, std::string pass, bool renumber) {
                into += "[" + std::to_string(scenario) + "]";
                if (boundary == nullptr) {
                    into += pass;
                    return;
                }
                if (renumber && g_stock_of_ours != nullptr) to_stock_numbering(pass, *g_stock_of_ours);
                g_pure_calls_compared += sort_pure_calls(pass);
                into += pass_digest(pass);
            };
            if (inputs_only) {
                std::string unmarked;
                keep(pushed, pick_ports(log_for_ports(unmarked), fed), false);
                const std::string answers = operator_input_answers(g_log);
                answers_seen |= !answers.empty();
                keep(answered, answers, false);
                keep(record, g_log + read_variables(get, &graph, vars), true);
            } else {
                keep(record, g_log + "ret=" + std::to_string(ret) + ";" + call_block + thread_table(graph, bodies_only ? 1 : threads) +
                                 read_variables(get, &graph, vars),
                     true);
            }
            free_blocks();
        }
        g_boundary = nullptr;
        g_small_counts = false;
        free_blocks();
        if (n.type_class == "FLOW_FORLOOP" && !bodies_only && !inputs_only && !r.faulted.count(n.id.raw)) {
            record += run_loop_ends(fn, reinterpret_cast<GraphFn>(b.slot[11]), static_cast<i64>(our_node(n.id.raw)), g, fresh, graph, threads, get, set, vars);
        }
        if (!r.faulted.count(n.id.raw)) {
            r.nodes[n.id.raw] = record;
            if (!fed.empty()) r.operator_ports[n.id.raw] = pushed;
            if (answers_seen) r.operator_inputs[n.id.raw] = answered;
            if (!fed.empty() && GetEnvironmentVariableA("MODLOAD_DUMP_OPS", nullptr, 0) > 0) {
                std::fprintf(stderr, "\n  ops %s %s\n    record %s", hex(n.id.raw).c_str(), pushed.c_str(),
                             record.substr(0, 900).c_str());
            }
        }
    }
    if (!inputs_only) {
        for (const es::NodeInstance& n : g.nodes) {
            if (const auto entry = reinterpret_cast<ExecFn>(m.at(timeline_name(our_node(n.id.raw))))) {
                r.timelines[n.id.raw] = run_timeline(entry, n, fresh, graph, threads, get, vars);
            }
        }
    }
    r.set_faulted = g_set_faulted;
    check_param_overrun("a script function", g_defaults_mode != Defaults::Apply);
    return r;
}

// ---- --frames: a whole script over many frames in a made-up game that answers the same to both sides -----------------

struct LongRun {
    std::vector<u64> digests;   // one a frame: every call into the game with its values, the threads, the variables
    std::string      shown;     // the frame asked for, as text
    std::size_t      cut = 0, threads_seen = 0;
};

u64 digest_of(std::string_view text) {
    u64 h = 0xcbf29ce484222325ull;
    for (const char c : text) h = (h ^ static_cast<u8>(c)) * 0x100000001b3ull;
    return h;
}

std::string thread_times(const Graph& g, int count) {
    std::string s;
    for (int i = 0; i < count; ++i) {
        const Thread& t = static_cast<const Thread*>(g.threads)[i];
        if (t.currentnode == -1) continue;
        for (const i64 time : {t.spawntime, t.timelinestarttime, t.starttime, t.endtime, t.overridetime}) s += std::to_string(time) + ",";
        s += (t.sentinels[0] ? "l" : "-") + std::string(t.sentinels[5] ? "f" : "-") + (t.sentinels[6] ? "r" : "-") + ";";
    }
    return s;
}

LongRun run_long(const Module& m, const es::ScriptGraph& g, const std::vector<VarProbe>& vars, const std::vector<Event>& events,
                 std::size_t frames, std::size_t show) {
    LongRun r;
    g_get_questions.clear();
    g_interpreted_now = m.meta == nullptr;
    Bindings b = engine_bindings();
    const auto setup = m.meta ? reinterpret_cast<SetupFn>(GetProcAddress(m.h, "setup_bindings")) : reinterpret_cast<SetupFn>(&interpreted::setup);
    int threads = 0;
    if (!setup || !guarded_setup(setup, &b) || !guarded_count(reinterpret_cast<int (*)()>(b.slot[43]), &threads)) return r;
    g_thread_data_len = reinterpret_cast<u64 (*)()>(b.slot[46])();
    g_loop_counters = true;
    g_threads_now = threads;
    const auto get = reinterpret_cast<GetFn>(b.slot[15]);
    const auto set = reinterpret_cast<SetFn>(b.slot[16]);
    const auto handler = reinterpret_cast<void (*)(Graph*, void*)>(b.slot[49]);
    u32 handler_length = 0;
    if (m.meta) {
        const auto found = m.meta->proc_lengths().find("event_handler");
        if (found != m.meta->proc_lengths().end()) handler_length = found->second;
    }
    const SendRecording sends(m.at("event_handler"), handler_length);
    if (m.meta) g_sends_unrecorded = sends.unpatchable;

    Graph graph{};
    graph.name = "s3";
    graph.alloc = reinterpret_cast<void*>(&fake_alloc);
    graph.nodesize = 4096;
    graph.gametime = 1000;
    graph.deltatime = 16667;
    graph.seed = 0x5EED;
    if (!guarded_graph(reinterpret_cast<GraphFn>(b.slot[4]), &graph)) return r;
    write_pattern(set, &graph, vars);
    ParamBlock call_mem(largest_param_block(g));
    for (std::size_t i = 0; i < call_mem.size(); ++i) call_mem[i] = static_cast<u8>(i * 7 + 1);
    std::vector<int> call_sentinels(g.functions.size() + 1, 0);

    g_engine_lives = true;
    std::string text;
    const auto entry = [&](int slot) {
        if (!guarded_graph(reinterpret_cast<GraphFn>(b.slot[slot]), &graph)) {
            text += fault_text();
            ++r.cut;
        }
    };
    for (std::size_t frame = 0; frame < frames; ++frame) {
        g_log.clear();
        text.clear();
        g_ext_scenario = static_cast<int>(frame / 16 % 4);
        g_live_time = static_cast<u64>(graph.gametime);
        if (frame == 0) entry(7);
        if (frame <= 1) entry(5);
        if (frame == 1) entry(8);
        if (frame % 5 == 2 && !events.empty()) {
            const Event& e = events[frame / 5 % events.size()];
            u8 ev[56];
            make_event(e, get, &graph, vars, ev);
            if (!guarded_event(handler, &graph, ev)) text += fault_text();
        }
        if (frame % 11 == 3 && !g.functions.empty()) {
            const std::size_t k = frame / 11 % g.functions.size();
            auto call = [&] {
                text += std::to_string(reinterpret_cast<FunctionCallFn>(b.slot[23])(&graph, g.functions[k].name_hash, &call_sentinels[k], call_mem.data(),
                                                                                    0x0000000500000003LL, 7, nullptr, 0, frame % 2 != 0));
            };
            if (!guarded(call)) text += fault_text();
        }
        if (frame % 401 == 400) write_pattern(set, &graph, vars);
        if (frame % 3 == 1) {
            auto group = [&] { reinterpret_cast<void (*)(Graph*, i64)>(b.slot[29])(&graph, 7); };
            if (!guarded(group)) text += fault_text();
        }
        entry(11);
        for (int i = 0; i < threads; ++i) r.threads_seen = (std::max)(r.threads_seen, static_cast<std::size_t>(i + 1) * (static_cast<Thread*>(graph.threads)[i].currentnode != -1));
        text += g_log + thread_table(graph, threads) + thread_times(graph, threads) + read_variables(get, &graph, vars) +
                bytes_hex(call_mem.data(), call_mem.size());
        for (const int sentinel : call_sentinels) text += "," + std::to_string(sentinel);
        if (g_stock_of_ours != nullptr) to_stock_numbering(text, *g_stock_of_ours);
        sort_pure_calls(text);
        r.digests.push_back(digest_of(text));
        if (frame == show) {
            r.shown = text;
            break;
        }
        graph.gametime += 16667;
    }
    g_engine_lives = false;
    entry(10);
    free_blocks();
    return r;
}

std::string compare_long(const Module& stock, const Module& ours, const es::ScriptGraph& g, const std::vector<VarProbe>& vars,
                         const std::vector<Event>& events, u64 asset) {
    g_live_pins.clear();
    if (const auto table = es::emit_exit_table(g); table.ok())
        for (const es::ExitTableEntry& e : table.value()) g_live_pins[e.from.raw].push_back(e.pin_key);
    const auto stocks = [&](u8 fill, std::size_t show) {
        g_stack_fill = fill;
        g_our_ids = nullptr;
        const auto* numbering = std::exchange(g_stock_of_ours, nullptr);
        LongRun r = run_long(stock, g, vars, events, g_long_frames, show);
        g_stock_of_ours = numbering;
        return r;
    };
    const std::size_t none = g_long_frames;
    const LongRun refill = stocks(0x5A, none), a = stocks(0xA5, none);
    const LongRun b = run_long(ours, g, vars, events, g_long_frames, none);
    std::size_t equal = 0;
    while (equal < a.digests.size() && equal < b.digests.size() && a.digests[equal] == b.digests[equal]) ++equal;
    std::size_t own = 0;   // from here on the game's script itself follows what happens to lie on the stack
    while (own < a.digests.size() && own < refill.digests.size() && a.digests[own] == refill.digests[own]) ++own;
    std::printf("FRAMES %s equal %zu of %zu, stock with itself %zu, cut %zu/%zu, threads %zu, exits %s\n", hex(asset).c_str(), equal, g_long_frames, own,
                a.cut, b.cut, a.threads_seen, interpreted::exits_used().c_str());
    if (equal == g_long_frames || equal >= own) return {};
    const std::string x = stocks(0xA5, equal).shown, y = run_long(ours, g, vars, events, g_long_frames, equal).shown;
    std::size_t at = 0;
    while (at < x.size() && at < y.size() && x[at] == y[at]) ++at;
    const std::size_t from = at > 200 ? at - 200 : 0;
    return "frame " + std::to_string(equal) + "\n      stock " + x.substr(from, 500) + "\n      ours  " + y.substr(from, 500);
}

// ---- --speed: the same work in a game that costs next to nothing ------------------------------------------------------

std::size_t g_quick_asks = 0;
bool        g_quick_ends = false;   // a compiled script's shutdown runs its threads until every step has left
i64 quick_step(void* thread, void*) {
    if (g_quick_ends) return 0;
    static_cast<Thread*>(thread)->nodestate = 1;
    return -1;
}
void quick_expression(void*, void* outbuf, void* inputs, void* get_raw) {
    ++g_quick_asks;
    const auto get = reinterpret_cast<void (*)(void*, i64, int, void*)>(get_raw);
    alignas(16) u8 answer[96];
    for (const GetQuestion& q : g_get_questions[question_key(inputs, get_raw)].answered) get(inputs, q.name, q.type, answer);
    std::memset(outbuf, 0, 768);
}
void* quick_lookup(i64) { return reinterpret_cast<void*>(&quick_step); }
void* quick_expression_lookup(i64) { return reinterpret_cast<void*>(&quick_expression); }
void quick_copy(void* to, int offset, void* value) {
    std::memcpy(static_cast<u8*>(to) + offset * 8 % 192, value, member_size(g_ports[static_cast<std::size_t>(offset)].code));
}
void quick_read(void* from, int offset, void* value) {
    if (g_ports[static_cast<std::size_t>(offset)].code == 5) {
        static const char* none = "";
        std::memcpy(value, &none, 8);
    } else {
        std::memcpy(value, static_cast<u8*>(from) + offset * 8 % 512, member_size(g_ports[static_cast<std::size_t>(offset)].code));
    }
}
void quick_bind(i64 type, const char* name, int code, int* offset, void** setter) {
    fake_bind(type, name, code, offset, setter);
    *setter = reinterpret_cast<void*>(&quick_copy);
}
void quick_bind_expression(i64 type, const char* name, int code, int* offset, void** getter) {
    fake_bind(type, name, code, offset, getter);
    *getter = reinterpret_cast<void*>(&quick_read);
}
void quick_log(const char*, int, const char*, ...) {}

struct Speed { double bodies_ns = 0, frame_ns = 0; std::size_t bodies = 0, asks = 0, alive = 0; };

// The questions each expression answers must be known: run after exercise() of the same module.
Speed measure(const Module& m, const es::ScriptGraph& g, const std::vector<VarProbe>& vars, const std::vector<Event>& events) {
    Speed s;
    g_interpreted_now = m.meta == nullptr;
    Bindings b = engine_bindings();
    b.slot[0] = reinterpret_cast<void*>(&quick_lookup);
    b.slot[1] = reinterpret_cast<void*>(&quick_expression_lookup);
    b.slot[2] = reinterpret_cast<void*>(&quick_bind);
    b.slot[3] = reinterpret_cast<void*>(&quick_bind_expression);
    b.slot[12] = reinterpret_cast<void*>(&quick_log);
    const auto setup = m.meta ? reinterpret_cast<SetupFn>(GetProcAddress(m.h, "setup_bindings")) : reinterpret_cast<SetupFn>(&interpreted::setup);
    int threads = 0;
    if (!guarded_setup(setup, &b) || !guarded_count(reinterpret_cast<int (*)()>(b.slot[43]), &threads)) return s;
    const auto get = reinterpret_cast<GetFn>(b.slot[15]);
    Graph graph{};
    graph.name = "s3";
    graph.alloc = reinterpret_cast<void*>(&fake_alloc);
    graph.nodesize = 4096;
    graph.gametime = 1000;
    graph.deltatime = 16667;
    if (!guarded_graph(reinterpret_cast<GraphFn>(b.slot[4]), &graph)) return s;
    write_pattern(reinterpret_cast<SetFn>(b.slot[16]), &graph, vars);
    using Clock = std::chrono::steady_clock;
    const auto best_of = [](auto&& work) {
        double best = 1e18;
        for (int k = 0; k < 5; ++k) {
            const auto from = Clock::now();
            work();
            best = (std::min)(best, std::chrono::duration<double, std::nano>(Clock::now() - from).count());
        }
        return best;
    };

    ParamBlock params(largest_param_block(g));
    for (const es::NodeInstance& n : g.nodes) {
        if (n.type_class.rfind("FLOW_", 0) == 0) continue;
        const auto fn = reinterpret_cast<ExecFn>(m.at(execute_name(our_node(n.id.raw))));
        if (fn == nullptr) continue;
        Thread& t = static_cast<Thread*>(graph.threads)[0];
        t.currentnode = static_cast<i64>(our_node(n.id.raw));
        t.data = graph.threaddata;
        t.functioncalldata = params.data();
        t.needsdelayinit = false;
        t.endtime = 0;
        t.nodestate = 1;
        i64 ret = 0;
        g_quick_asks = 0;
        if (guarded_exec(fn, &t, &ret)) {
            s.asks += g_quick_asks;
            ++s.bodies;
            auto hundred = [&] {
                for (int k = 0; k < 100; ++k) {
                    t.nodestate = 1;
                    fn(&t);
                }
            };
            s.bodies_ns += best_of([&] { guarded(hundred); }) / 100;
        }
        t.currentnode = -1;
        t.data = nullptr;
        t.functioncalldata = nullptr;
    }

    // As in a match: what the script starts by itself and what its events start waits on the game's steps.
    guarded_graph(reinterpret_cast<GraphFn>(b.slot[7]), &graph);
    guarded_graph(reinterpret_cast<GraphFn>(b.slot[5]), &graph);
    guarded_graph(reinterpret_cast<GraphFn>(b.slot[8]), &graph);
    for (const Event& e : events) {
        u8 ev[56];
        make_event(e, get, &graph, vars, ev);
        guarded_event(reinterpret_cast<void (*)(Graph*, void*)>(b.slot[49]), &graph, ev);
    }
    for (int k = 0; k < 10; ++k, graph.gametime += 16667) guarded_graph(reinterpret_cast<GraphFn>(b.slot[11]), &graph);
    for (int i = 0; i < threads; ++i) s.alive += static_cast<Thread*>(graph.threads)[i].currentnode != -1;
    const auto update = reinterpret_cast<GraphFn>(b.slot[11]);
    auto hundred = [&] {
        for (int k = 0; k < 100; ++k, graph.gametime += 16667) update(&graph);
    };
    s.frame_ns = best_of([&] { guarded(hundred); }) / 100;
    g_quick_ends = true;
    guarded_graph(reinterpret_cast<GraphFn>(b.slot[10]), &graph);
    g_quick_ends = false;
    free_blocks();
    return s;
}

// ---- lifting, schema and the per-script comparison -------------------------------------------

std::vector<std::vector<std::string>> read_tsv(const fs::path& p) {
    std::vector<std::vector<std::string>> rows;
    std::ifstream in(p);
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#') continue;
        std::vector<std::string> row;
        std::stringstream ss(line);
        std::string cell;
        while (std::getline(ss, cell, '\t')) row.push_back(cell);
        rows.push_back(std::move(row));
    }
    return rows;
}

es::SchemaTable load_schema(const fs::path& catalog) {
    std::map<u64, std::string> kind_by_hash;
    for (const auto& r : read_tsv(catalog / "SCRIPT_TYPE_CATALOG.tsv")) {
        if (r.size() >= 3 && r[0] != "name") kind_by_hash[std::stoull(r[1], nullptr, 16)] = r[2];
    }
    es::SchemaTable schema;
    for (const auto& r : read_tsv(catalog / "DLL_BIND_TYPES.tsv")) {
        if (r.size() < 4 || r[0] == "class") continue;
        es::TypeSchema s;
        s.typehash = std::stoull(r[1], nullptr, 16);
        const auto k = kind_by_hash.find(s.typehash);
        s.is_expression = k != kind_by_hash.end() && k->second == "expression";
        schema[r[0]] = std::move(s);
    }
    std::map<std::string, std::vector<std::pair<int, es::PortSpec>>> staged;   // Bind call order
    for (const auto& r : read_tsv(catalog / "DLL_BIND_PORTS.tsv")) {
        if (r.size() < 6 || r[0] == "class" || schema.count(r[0]) == 0) continue;
        staged[r[0]].push_back({std::atoi(r[5].c_str()), es::PortSpec{r[1], std::atoi(r[2].c_str())}});
    }
    for (auto& [cls, ports] : staged) {
        std::sort(ports.begin(), ports.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        for (auto& p : ports) schema[cls].ports.push_back(std::move(p.second));
    }
    // An expression's inputs: which classes' `Get` was read (an empty dispatch is a real answer),
    // the hashes it answers in order, and the member and value type behind each.
    for (const auto& r : read_tsv(catalog / "EXPRESSION_GET_READ.tsv")) {
        if (r.size() < 2 || r[0] == "class" || r[0].rfind("##", 0) == 0) continue;
        if (const auto s = schema.find(r[0]); s != schema.end()) s->second.get_inputs.emplace();
    }
    for (const auto& r : read_tsv(catalog / "EXPRESSION_GET_DISPATCH.tsv")) {
        if (r.size() < 4 || r[0] == "class" || r[0].rfind("##", 0) == 0) continue;
        const u64 h = std::stoull(r[3], nullptr, 16);
        g_get_vocabulary.insert(h);
        if (const auto s = schema.find(r[0]); s != schema.end() && s->second.get_inputs) s->second.get_inputs->push_back(h);
    }
    for (const auto& r : read_tsv(catalog / "EXPRESSION_INPUTS.tsv")) {
        if (r.size() < 9 || r[0] == "class" || r[0].rfind("##", 0) == 0) continue;
        if (r[8] != "1") continue;   // the DLLs disagree on this class: its inputs stay unread
        if (const auto s = schema.find(r[0]); s != schema.end()) {
            s->second.input_members.push_back({std::stoull(r[1], nullptr, 16), r[6], std::atoi(r[2].c_str()),
                                               static_cast<echo::u32>(std::atoi(r[5].c_str()))});
        }
    }
    return schema;
}

const es::PortSpec* port_of(const es::SchemaTable& schema, const es::ScriptGraph& g, const es::PortRef& dst) {
    for (const es::NodeInstance& n : g.nodes) {
        if (n.id.raw != dst.node.raw) continue;
        const auto s = schema.find(n.type_class);
        if (s == schema.end()) return nullptr;
        for (const es::PortSpec& p : s->second.ports) {
            if (p.name == dst.port || es::port_member(p.name) == dst.port) return &p;
        }
    }
    return nullptr;
}

// The literal pool of a lifted graph: the bytes at each .rdata RVA the lift names, read from the
// mapped stock image, as wide as the port (text up to its terminator).
void fill_pool(es::ScriptGraph& g, const es::SchemaTable& schema, HMODULE stock, std::size_t image_size) {
    const auto base = reinterpret_cast<const char*>(stock);
    const auto take = [&](u64 rva, unsigned size, bool text) {
        if (rva >= image_size || rva + (text ? 1 : size) > image_size) return;
        std::vector<u8> bytes;
        if (text) {
            for (u64 i = rva; i < image_size && i < rva + 256 && base[i] != 0; ++i) bytes.push_back(static_cast<u8>(base[i]));
        } else {
            bytes.assign(base + rva, base + rva + size);
        }
        g.literal_pool.emplace(rva, std::move(bytes));
    };
    for (const es::LiteralBinding& lit : g.literal_bindings) {
        if (!lit.value.is_rdata) continue;
        const es::PortSpec* p = port_of(schema, g, lit.dst);
        if (p) {
            take(lit.value.bits, member_size(p->type_code), p->type_code == 5 || p->type_code == 6);
            continue;
        }
        for (const es::NodeInstance& n : g.nodes) {
            const auto s = n.id.raw == lit.dst.node.raw ? schema.find(n.type_class) : schema.end();
            if (s == schema.end()) continue;
            for (const auto& in : s->second.input_members) {
                if (in.member == lit.dst.port) take(lit.value.bits, in.size, in.valtype == 5 || in.valtype == 6);
            }
        }
    }
    for (const es::VariableWriteEdge& w : g.variable_writes) {
        if (w.source.kind == es::PlaceKind::RData && w.source.width > 0) take(w.source.bits, w.source.width, false);
    }
}

std::map<std::string, std::string> g_example;   // refusal code -> one message, for the summary

// The lifted facts of `asset`, ingested and assembled; nullopt with `status` saying why not.
std::optional<es::ScriptGraph> assemble_lifted(const fs::path& recon, u64 asset, std::string& status) {
    const fs::path exec_json = recon / "script_lift" / "graphs" / (hex(asset) + ".json");
    const fs::path data_json = recon / "script_data_edges" / "graphs" / (hex(asset) + ".json");
    if (!fs::exists(exec_json) || !fs::exists(data_json)) { status = "no lift (asset has no fact files)"; return std::nullopt; }
    scr::IngestResult ing = scr::ingest_script(exec_json, data_json);
    if (!ing.status.ok()) { status = "lift: " + ing.status.diagnostics().front().code; return std::nullopt; }
    auto assembled = es::assemble_graph(ing.facts);
    if (!assembled.ok()) { status = "assemble: " + assembled.diagnostics().front().code + " " + assembled.diagnostics().front().message; return std::nullopt; }
    return std::move(assembled.value());
}

// Codegen reads the graph as the editor stores it, so `compiled` goes through GraphIR first. Empty on
// success, else why the round trip refused.
std::string through_contract(const es::ScriptGraph& compiled, es::ScriptGraph& stored) {
    const auto ir = es::to_contract_ir(compiled);
    if (!ir.ok()) {
        g_example.emplace(ir.diagnostics().front().code, ir.diagnostics().front().message.substr(0, 220));
        return "contract: " + ir.diagnostics().front().code;
    }
    stored = es::from_contract_ir(ir.value());
    if (stored.functions != compiled.functions || stored.variable_writes != compiled.variable_writes) {
        return "contract: the GraphIR round trip dropped a function or a variable write";
    }
    return {};
}
std::set<u64> g_inlined_branches;   // Branch nodes whose condition MSVC inlined into the body

bool apply_flow_facts(es::ScriptGraph& g, const fs::path& file, const es::ScriptModule& stock, std::string& why,
                      std::vector<Event>& events);

struct Outcome {
    std::string status;   // "equal", "differs", or why the script was not compared
    bool   defaults_gap{};
    std::size_t nodes_compared{}, stock_faults{}, literals{}, var_reads{}, var_writes{}, variables{};
    std::size_t masked_chars{};
    std::string first_difference;
    bool   no_s2_channels{};
    std::size_t data_edges{}, expression_nodes{};
    std::size_t flow_nodes{}, expression_branches{};
    std::size_t delayed_binds{};   // Bind nodes that yield (-1) while a delayed init is pending
    std::size_t gated_listeners{}, swappable_links{};
    std::size_t routes_compared{};
    std::size_t functions{}, function_params{};
    std::size_t calls{}, call_args{}, retargetable_calls{}, inlined_branches{};
    std::size_t loops{}, switches{};
    std::set<std::string> differing;   // every record that differs, by its label
    // Every loop (switch) node record and the routing identical: a script that differs elsewhere can
    // still carry the loop (switch) ablation, judged on the records that were identical.
    bool loops_identical{}, switches_identical{};
    std::size_t const_writes{};
    std::size_t operator_roots{}, whole_records_equal{}, upstream_gaps{}, input_nodes_compared{};
    bool swappable_input_selects{};
    bool swappable_text_selects{};
    bool swappable_compares{};
    bool swappable_accessors{};
    std::size_t input_roots_kept{}, input_roots_total{};   // operators into an engine input, kept by the probe of all
    bool swappable_components{};   // a kept vector root whose .x and .y compute different things
    bool swappable_lanes{};        // a vector port with two literal lanes of different values
    bool set_export_gap{};
    std::size_t graph_nodes{};
};

bool is_operator_root(const es::ExpressionRoot& r) { return r.body.starts_with("op:"); }
bool is_delayed_bind(const es::NodeInstance& n) {
    return n.type_class.rfind("FLOW_", 0) != 0 && std::any_of(n.port_values.begin(), n.port_values.end(),
                                                               [](const auto& p) { return p.first == "delayinit"; });
}
// Every expression accessor already yields on a pending delayed init (stock tests after each one), so
// only a delayed Bind node fed by none yields by its flag alone; dropping the flag elsewhere changes nothing.
bool yields_by_its_flag_alone(const es::ScriptGraph& g, const es::NodeInstance& n) {
    return is_delayed_bind(n) &&
           std::none_of(g.data_edges.begin(), g.data_edges.end(), [&](const es::DataEdge& e) { return e.dst.node == n.id; }) &&
           std::none_of(g.expression_roots.begin(), g.expression_roots.end(),
                        [&](const es::ExpressionRoot& r) { return r.dst.node == n.id; });
}
bool is_gated_listener(const es::NodeInstance& n) {
    return std::any_of(n.port_values.begin(), n.port_values.end(),
                       [](const auto& p) { return p.first == "listen.gate.expression"; });
}
bool swap_two_exec_links_of(es::ScriptGraph& g, bool apply);
bool is_call(const es::NodeInstance& n) { return n.type_class == "FLOW_CALLFUNCTION"; }
bool is_constant_argument(const std::pair<std::string, es::ConstValue>& p) {
    return p.first.starts_with("arg.") && !p.first.ends_with(".fparam");
}
bool is_expression_branch(const es::NodeInstance& n) {
    return n.type_class == "FLOW_BRANCH" && std::any_of(n.port_values.begin(), n.port_values.end(),
                                                        [](const auto& p) { return p.first == "condition.expression"; });
}

// The nodes an operator root's DAG pulls an output from (`port node_<hex> <member>` leaves).
std::vector<u64> operator_sources(const es::ExpressionRoot& r) {
    std::vector<u64> out;
    for (std::size_t at = r.body.find("port node_"); at != std::string::npos; at = r.body.find("port node_", at + 1)) {
        out.push_back(std::strtoull(r.body.c_str() + at + 10, nullptr, 16));
    }
    return out;
}

// No generable script reaches the compare with an operator root, so the operator probe compares the
// nodes the lifted roots feed, alone: each such node with every node its inputs pull from, provided
// none of them has an input S4 cannot emit (a derived binding or an unlifted root), and none is a node
// the probe cannot isolate: a flow intrinsic, a type with no recovered schema, or a variable writer.
// Execution edges are cut, so the node records compare the inputs each body pushes, not where it goes next.
std::size_t keep_only_operator_consumers(es::ScriptGraph& g, const es::SchemaTable& schema,
                                        const std::set<u64>& refused = {}) {
    std::set<u64> blocked = refused;
    for (const es::NodeInstance& n : g.nodes) {
        if (n.type_class.empty() || n.type_class.starts_with("FLOW_") || !schema.count(n.type_class)) blocked.insert(n.id.raw);
    }
    std::set<std::string> writers;
    for (const es::VariableWriteEdge& w : g.variable_writes) writers.insert(w.body);
    for (const es::NodeInstance& n : g.nodes) {
        if (writers.count(execute_name(n.id.raw))) blocked.insert(n.id.raw);
    }
    std::map<u64, std::vector<u64>> sources;
    for (const es::DerivedBinding& d : g.derived_bindings) blocked.insert(d.dst.node.raw);
    for (const es::ExpressionRoot& r : g.expression_roots) {
        if (!is_operator_root(r)) {
            blocked.insert(r.dst.node.raw);
            continue;
        }
        for (const u64 src : operator_sources(r)) sources[r.dst.node.raw].push_back(src);
    }
    std::map<u64, std::vector<u64>> consumers;
    for (const es::DataEdge& e : g.data_edges) {
        sources[e.dst.node.raw].push_back(e.src.node.raw);
        consumers[e.src.node.raw].push_back(e.dst.node.raw);
    }
    for (const es::ExpressionRoot& r : g.expression_roots) {
        if (!is_operator_root(r)) continue;
        for (const u64 src : operator_sources(r)) consumers[src].push_back(r.dst.node.raw);
    }
    std::set<u64> expression_nodes;
    for (const es::NodeInstance& n : g.nodes) {
        const auto s = schema.find(n.type_class);
        if (s != schema.end() && s->second.is_expression) expression_nodes.insert(n.id.raw);
    }
    // An operator into an engine node's input is computed only where a consumer evaluates that node,
    // so the consumers are what the probe keeps and compares.
    std::vector<u64> seeds;
    for (const es::ExpressionRoot& r : g.expression_roots) {
        if (!is_operator_root(r)) continue;
        std::vector<u64> at{r.dst.node.raw};
        std::set<u64> walked;
        while (!at.empty()) {
            const u64 n = at.back();
            at.pop_back();
            if (!walked.insert(n).second) continue;
            if (!expression_nodes.count(n)) {
                seeds.push_back(n);
            } else {
                for (const u64 c : consumers[n]) at.push_back(c);
            }
        }
    }

    std::set<u64> kept;
    for (const u64 seed : seeds) {
        if (kept.count(seed)) continue;
        std::set<u64> closure;
        std::vector<u64> todo{seed};
        bool ok = true;
        while (ok && !todo.empty()) {
            const u64 n = todo.back();
            todo.pop_back();
            if (!closure.insert(n).second) continue;
            ok = blocked.count(n) == 0;
            for (const u64 src : sources[n]) todo.push_back(src);
        }
        if (ok) kept.insert(closure.begin(), closure.end());
    }
    const auto keep = [&](const es::PortRef& p) { return kept.count(p.node.raw) != 0; };
    std::erase_if(g.nodes, [&](const es::NodeInstance& n) { return !kept.count(n.id.raw); });
    std::erase_if(g.data_edges, [&](const es::DataEdge& e) { return !keep(e.dst); });
    std::erase_if(g.variable_port_edges, [&](const es::VariablePortEdge& e) { return !keep(e.dst); });
    std::erase_if(g.literal_bindings, [&](const es::LiteralBinding& e) { return !keep(e.dst); });
    std::erase_if(g.expression_roots, [&](const es::ExpressionRoot& e) { return !keep(e.dst); });
    std::erase_if(g.accessor_orders, [&](const es::AccessorOrder& o) { return !kept.count(o.node.raw); });
    g.variable_writes.clear();
    g.derived_bindings.clear();
    g.execution_edges.clear();
    g.functions.clear();
    g.attachments.clear();
    g.thread_sizing.thread_count = 1;
    g.thread_sizing.thread_data_count = 1;
    return static_cast<std::size_t>(std::count_if(g.expression_roots.begin(), g.expression_roots.end(), is_operator_root));
}

// The ablation for the operator probe: the first operator root's result inverted (a flag), negated
// (a real) or its low bit flipped (an int), so any path through it changes the value pushed.
void invert_one_operator_result(es::ScriptGraph& g) {
    for (es::ExpressionRoot& r : g.expression_roots) {
        if (!is_operator_root(r)) continue;
        const char type = r.body[3];
        const std::size_t count = static_cast<std::size_t>(std::count(r.body.begin(), r.body.end(), ';'));
        const std::string last = "#" + std::to_string(count - 1);
        if (type == 'b') r.body += ";not " + last;
        else if (type == 'f') r.body += ";fneg " + last;
        else if (type == 'i') r.body += ";i 00000001;ixor " + last + " #" + std::to_string(count);
        else continue;
        return;
    }
}

// The engine-input ablation: the two arms of the first select in an operator computed into an
// expression node's input swapped (arena's BALANCEQUERY key, matchisprivate ? Q1 : Q2 made ? Q2 : Q1).
// Returns whether such a select with two different arms exists.
bool swap_input_select_arms_of(es::ScriptGraph& g, bool apply) {
    for (es::ExpressionRoot& r : g.expression_roots) {
        if (!is_operator_root(r) || !g_expression_node_ids.count(r.dst.node.raw)) continue;
        std::vector<std::string> nodes;
        for (std::size_t at = 3; at <= r.body.size();) {
            const std::size_t semi = (std::min)(r.body.find(';', at), r.body.size());
            nodes.push_back(r.body.substr(at, semi - at));
            at = semi + 1;
        }
        for (std::string& n : nodes) {
            if (!n.starts_with("sel #")) continue;
            char* at = n.data() + 5;
            const std::size_t c = std::strtoul(at, &at, 10);
            const std::size_t x = *at == ' ' && at[1] == '#' ? std::strtoul(at + 2, &at, 10) : nodes.size();
            const std::size_t y = *at == ' ' && at[1] == '#' ? std::strtoul(at + 2, &at, 10) : nodes.size();
            if (x >= nodes.size() || y >= nodes.size() || nodes[x] == nodes[y]) continue;
            if (!apply) return true;
            n = "sel #" + std::to_string(c) + " #" + std::to_string(y) + " #" + std::to_string(x);
            std::string body = "op:";
            for (std::size_t k = 0; k < nodes.size(); ++k) body += (k ? ";" : "") + nodes[k];
            r.body = body;
            return true;
        }
    }
    return false;
}
void swap_input_select_arms(es::ScriptGraph& g) { swap_input_select_arms_of(g, true); }

// The boundary ablation: the first ordered compare in an operator root swapped for its boundary
// neighbour (> for >=, < for <=), which differs only where its operands are level. Returns whether
// such a compare exists.
bool swap_one_compare_of(es::ScriptGraph& g, bool apply) {
    static constexpr std::pair<std::string_view, std::string_view> kSwaps[] = {
        {";igt ", ";ige "}, {";ige ", ";igt "}, {";ilt ", ";ile "}, {";ile ", ";ilt "}, {";fgt ", ";fge "}, {";fge ", ";fgt "},
    };
    for (es::ExpressionRoot& r : g.expression_roots) {
        if (!is_operator_root(r)) continue;
        std::size_t first = std::string::npos;
        std::string_view replacement;
        for (const auto& [from, to] : kSwaps) {
            const std::size_t at = r.body.find(from);
            if (at < first) {
                first = at;
                replacement = to;
            }
        }
        if (first == std::string::npos) continue;
        if (apply) {
            r.body.replace(first, replacement.size(), replacement);
            std::fprintf(stderr, "  compare ablation on %s.%s: %s\n", hex(r.dst.node.raw).c_str(), r.dst.port.c_str(), r.body.c_str());
        }
        return true;
    }
    return false;
}
void swap_one_compare(es::ScriptGraph& g) { swap_one_compare_of(g, true); }

// The text ablation: the two text constants of the first text select swapped (arena's 1bc7be9b.value,
// value_out != 0 ? "BEST OF" : "ALL" made ? "ALL" : "BEST OF"). Returns whether such a select exists.
bool swap_text_select_arms_of(es::ScriptGraph& g, bool apply) {
    for (es::ExpressionRoot& r : g.expression_roots) {
        if (!r.body.starts_with("op:s;")) continue;
        std::vector<std::string> nodes;
        for (std::size_t at = 5; at <= r.body.size();) {
            const std::size_t semi = (std::min)(r.body.find(';', at), r.body.size());
            nodes.push_back(r.body.substr(at, semi - at));
            at = semi + 1;
        }
        for (std::string& n : nodes) {
            if (!n.starts_with("sel #")) continue;
            char* at = n.data() + 5;
            const std::size_t c = std::strtoul(at, &at, 10);
            const std::size_t x = *at == ' ' && at[1] == '#' ? std::strtoul(at + 2, &at, 10) : nodes.size();
            const std::size_t y = *at == ' ' && at[1] == '#' ? std::strtoul(at + 2, &at, 10) : nodes.size();
            if (x >= nodes.size() || y >= nodes.size() || nodes[x] == nodes[y]) continue;
            if (!nodes[x].starts_with("s ") || !nodes[y].starts_with("s ")) continue;
            if (!apply) return true;
            n = "sel #" + std::to_string(c) + " #" + std::to_string(y) + " #" + std::to_string(x);
            std::string body = "op:s";
            for (const std::string& k : nodes) body += ";" + k;
            r.body = body;
            return true;
        }
    }
    return false;
}
void swap_text_select_arms(es::ScriptGraph& g) { swap_text_select_arms_of(g, true); }

// The order ablation: the first two ports of the first recorded accessor order swapped (arena's
// 18171ec8 then evaluates excludepeer before peer). Returns whether an order of two ports exists.
bool swap_two_accessors_of(es::ScriptGraph& g, bool apply) {
    for (es::AccessorOrder& o : g.accessor_orders) {
        if (o.ports.size() < 2) continue;
        if (apply) std::swap(o.ports[0], o.ports[1]);
        return true;
    }
    return false;
}
void swap_two_accessors(es::ScriptGraph& g) { swap_two_accessors_of(g, true); }

// The vector ablation: the .x and .y component DAGs of one vector root swapped. Returns whether
// a vector root with two different component DAGs exists (the swap would otherwise be a no-op).
bool swap_two_components_of(es::ScriptGraph& g, bool apply) {
    for (es::ExpressionRoot& x : g.expression_roots) {
        if (!is_operator_root(x) || !x.dst.port.ends_with(".x")) continue;
        const std::string y_port = x.dst.port.substr(0, x.dst.port.size() - 1) + "y";
        for (es::ExpressionRoot& y : g.expression_roots) {
            if (y.dst.node != x.dst.node || y.dst.port != y_port || !is_operator_root(y) || y.body == x.body) continue;
            if (apply) std::swap(x.body, y.body);
            return true;
        }
    }
    return false;
}
void swap_two_vector_components(es::ScriptGraph& g) { swap_two_components_of(g, true); }

// The lane ablation: two literal lanes of one vector port (`color.x`, `color.y`) swapped. Returns
// whether two lanes of one port hold different values (the swap would otherwise be a no-op).
bool swap_two_literal_lanes_of(es::ScriptGraph& g, bool apply) {
    const auto value = [&](const es::LiteralBinding& l) {
        if (!l.value.is_rdata) return std::vector<u8>(reinterpret_cast<const u8*>(&l.value.bits),
                                                      reinterpret_cast<const u8*>(&l.value.bits) + 8);
        const auto p = g.literal_pool.find(l.value.bits);
        return p == g.literal_pool.end() ? std::vector<u8>{} : p->second;
    };
    for (es::LiteralBinding& a : g.literal_bindings) {
        const std::size_t dot = a.dst.port.rfind('.');
        if (dot == std::string::npos) continue;
        for (es::LiteralBinding& b : g.literal_bindings) {
            if (&a == &b || b.dst.node.raw != a.dst.node.raw || b.dst.port.size() != a.dst.port.size() ||
                b.dst.port.compare(0, dot + 1, a.dst.port, 0, dot + 1) != 0 || value(a) == value(b)) {
                continue;
            }
            if (apply) std::swap(a.value, b.value);
            return true;
        }
    }
    return false;
}
void swap_two_literal_lanes(es::ScriptGraph& g) { swap_two_literal_lanes_of(g, true); }

// No generable script carries a variable write, so the writer probe compares each script's
// set-variable nodes alone: the nodes whose every write codegen can emit, and every variable.
bool keep_only_writers(es::ScriptGraph& g) {
    std::map<std::string, unsigned> size;
    for (const VarProbe& v : probes_for(g)) size[v.name] = v.kind->size;
    // A set-variable whose `value` accessor is a lifted operator over probed variables, the graph
    // and constants alone needs no other node, so its body is probed with that accessor emitted.
    const auto reads_only_probed = [&](const std::string& body) {
        for (std::size_t at = body.find("var "); at != std::string::npos; at = body.find("var ", at + 4)) {
            if (at != 0 && body[at - 1] != ':' && body[at - 1] != ';') continue;
            const std::size_t end = body.find(';', at);
            if (!size.count(body.substr(at + 4, end == std::string::npos ? end : end - at - 4))) return false;
        }
        return true;
    };
    std::set<std::string> self_contained;
    for (const es::ExpressionRoot& r : g.expression_roots) {
        if (r.dst.port == "value" && is_operator_root(r) && operator_sources(r).empty() && reads_only_probed(r.body)) {
            self_contained.insert(execute_name(r.dst.node.raw));
        }
    }
    std::set<std::string> refused;
    for (const es::VariableWriteEdge& w : g.variable_writes) {
        const auto dst = size.find(w.referent.name);
        bool ok = dst != size.end();
        if (ok && (w.source.kind == es::PlaceKind::Const || w.source.kind == es::PlaceKind::RData)) {
            ok = w.source.width == dst->second && w.source.at == 0;
        } else if (ok && w.source.kind == es::PlaceKind::Referent) {
            ok = size.count(w.source.referent.name) != 0 && w.source.referent.var_kind == w.referent.var_kind;
        } else if (ok && w.source.kind == es::PlaceKind::Expression) {
            const std::string own = "expression_" + w.body.substr(std::string_view("execute_node_").size()) + "_value";
            ok = w.source.name == own && self_contained.count(w.body) != 0;
        } else {
            ok = false;
        }
        if (!ok) refused.insert(w.body);
    }
    std::vector<es::VariableWriteEdge> writes;
    std::set<std::string> writers;
    for (const es::VariableWriteEdge& w : g.variable_writes) {
        if (refused.count(w.body) == 0) {
            writes.push_back(w);
            writers.insert(w.body);
        }
    }
    std::vector<es::NodeInstance> nodes;
    for (const es::NodeInstance& n : g.nodes) {
        const bool set_variable = n.type_class.empty() || n.type_class == "FLOW_SETVARIABLE";
        if (set_variable && writers.count(execute_name(n.id.raw)) != 0) nodes.push_back(n);
    }
    std::set<std::string> kept;
    for (const es::NodeInstance& n : nodes) kept.insert(execute_name(n.id.raw));
    std::erase_if(writes, [&](const es::VariableWriteEdge& w) { return kept.count(w.body) == 0; });
    if (nodes.empty()) return false;
    g.nodes = std::move(nodes);
    g.variable_writes = std::move(writes);
    g.execution_edges.clear();
    g.data_edges.clear();
    g.variable_port_edges.clear();
    g.literal_bindings.clear();
    g.derived_bindings.clear();
    std::erase_if(g.expression_roots, [&](const es::ExpressionRoot& r) {
        const std::string body = execute_name(r.dst.node.raw);
        return r.dst.port != "value" || kept.count(body) == 0 || self_contained.count(body) == 0;
    });
    std::erase_if(g.accessor_orders, [&](const es::AccessorOrder& o) { return kept.count(execute_name(o.node.raw)) == 0; });
    g.functions.clear();
    g.attachments.clear();
    g.thread_sizing.thread_count = 1;
    g.thread_sizing.thread_data_count = 1;
    return true;
}

Outcome run_script(const es::MsvcToolset& toolset, const es::SchemaTable& schema, u64 asset,
                   const fs::path& container, const fs::path& recon, const fs::path& work,
                   void (*ablate)(es::ScriptGraph&) = nullptr, bool writers_only = false,
                   bool operators_only = false, const LiftedRebuild* rebuild = nullptr, const OracleLift* oracle = nullptr) {
    // Port offsets pick the slice of the fake output buffer a port reads, so they are numbered per
    // script: a script's values must not depend on which scripts ran before it.
    g_ports.clear();
    g_port_index.clear();
    // Node ids repeat across scripts, so the inlined-branch set must hold this script's branches only.
    g_inlined_branches.clear();
    Outcome o;
    std::optional<es::ScriptGraph> assembled = oracle ? std::optional(oracle->lifted) : assemble_lifted(recon, asset, o.status);
    if (!assembled) return o;
    es::ScriptGraph g = std::move(*assembled);
    o.graph_nodes = g.nodes.size();
    if (writers_only) {
        es::ScriptGraph probe = g;
        if (!keep_only_writers(probe)) { o.status = "no set-variable node whose writes all emit"; return o; }
    }
    if (operators_only) {
        es::ScriptGraph probe = g;
        if (keep_only_operator_consumers(probe, schema) == 0) { o.status = "no operator root whose inputs all emit"; return o; }
    }
    o.no_s2_channels = g.literal_bindings.empty() && g.variable_port_edges.empty() &&
                       g.variable_writes.empty() && g.variables.empty();

    auto stock_meta = es::ScriptModule::open(read_bytes(container), hex(asset));
    if (!stock_meta.ok()) { o.status = "stock container unreadable"; return o; }
    const fs::path stock_dll = work / "stock" / (hex(asset) + ".dll");
    fs::create_directories(stock_dll.parent_path());
    {
        std::ofstream out(stock_dll, std::ios::binary);
        const auto dll = stock_meta.value().dll();
        out.write(reinterpret_cast<const char*>(dll.data()), static_cast<std::streamsize>(dll.size()));
    }
    Module stock{LoadLibraryExW(stock_dll.wstring().c_str(), nullptr, DONT_RESOLVE_DLL_REFERENCES), &stock_meta.value()};
    if (!stock.h) { o.status = "stock module does not map"; return o; }
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(
        reinterpret_cast<const char*>(stock.h) + reinterpret_cast<const IMAGE_DOS_HEADER*>(stock.h)->e_lfanew);
    std::fputs(" pool", stderr);
    if (!oracle) fill_pool(g, schema, stock.h, nt->OptionalHeader.SizeOfImage);
    std::fputs(" flow", stderr);
    std::vector<Event> events;
    std::string why;
    // The flow facts also say which set-variable bodies hold their write during a delayed init, so
    // the writer probe needs them too.
    // The operator probe cuts the flow, so a script with no flow facts is still probed.
    if (oracle) {
        events = oracle->applied.events;
        g_inlined_branches.insert(oracle->applied.inlined_branches.begin(), oracle->applied.inlined_branches.end());
    } else if (!apply_flow_facts(g, recon / "script_flow" / "graphs" / (hex(asset) + ".json"), stock_meta.value(), why, events) &&
               !(operators_only && why == "no flow facts")) {
        o.status = why;
        FreeLibrary(stock.h);
        return o;
    }
    if (writers_only) {
        events.clear();
        if (!keep_only_writers(g)) {
            o.status = "no set-variable node whose writes all emit";
            FreeLibrary(stock.h);
            return o;
        }
    }
    // The probe keeps a node only if everything it needs emits; a kept node codegen still refuses
    // (a vector literal port S2 does not emit, an engine input no member answers) is named by the
    // refusal, blocked, and the selection redone, so one such node does not unprobe the script.
    const es::ScriptGraph unpruned = operators_only ? g : es::ScriptGraph{};
    std::set<u64> refused_nodes;
    if (operators_only) {
        events.clear();
        o.operator_roots = keep_only_operator_consumers(g, schema);
    }
    // Both modules are driven by the graph as lifted: an ablation changes what ours was generated
    // from, never how the harness exercises a node.
    es::ScriptGraph lifted;
regenerate:
    if (operators_only) o.swappable_components = swap_two_components_of(g, false);
    o.swappable_lanes = swap_two_literal_lanes_of(g, false);
    for (const es::NodeInstance& n : g.nodes) o.flow_nodes += n.type_class.rfind("FLOW_", 0) == 0;
    for (const es::NodeInstance& n : g.nodes) o.expression_branches += is_expression_branch(n);
    for (const es::NodeInstance& n : g.nodes) o.delayed_binds += yields_by_its_flag_alone(g, n);
    for (const es::NodeInstance& n : g.nodes) o.gated_listeners += is_gated_listener(n);
    o.swappable_links = swap_two_exec_links_of(g, false);
    o.swappable_accessors = swap_two_accessors_of(g, false);
    o.functions = g.functions.size();
    for (const es::FunctionDefinition& fd : g.functions) o.function_params = (std::max)(o.function_params, fd.params.size());
    for (const es::NodeInstance& n : g.nodes) {
        o.calls += is_call(n);
        o.call_args += is_call(n) && std::any_of(n.port_values.begin(), n.port_values.end(), is_constant_argument);
        o.retargetable_calls += is_call(n) && std::count_if(g.functions.begin(), g.functions.end(), [](const auto& f) {
                                                    return f.params.empty();
                                                }) >= 2;
        o.inlined_branches += is_expression_branch(n) && g_inlined_branches.count(n.id.raw);
        o.loops += n.type_class == "FLOW_WHILE";
        o.switches += n.type_class == "FLOW_SWITCH";
    }
    g_expression_node_ids.clear();
    for (const es::NodeInstance& n : g.nodes) {
        const auto s = schema.find(n.type_class);
        if (s != schema.end() && s->second.is_expression) g_expression_node_ids.insert(n.id.raw);
    }
    if (operators_only) {
        o.swappable_input_selects = swap_input_select_arms_of(g, false);
        o.swappable_text_selects = swap_text_select_arms_of(g, false);
        o.swappable_compares = swap_one_compare_of(g, false);
        const auto input_roots = [&](const es::ScriptGraph& x) {
            std::set<u64> expression;
            for (const es::NodeInstance& n : x.nodes) {
                const auto s = schema.find(n.type_class);
                if (s != schema.end() && s->second.is_expression) expression.insert(n.id.raw);
            }
            return static_cast<std::size_t>(std::count_if(x.expression_roots.begin(), x.expression_roots.end(), [&](const es::ExpressionRoot& r) {
                return is_operator_root(r) && expression.count(r.dst.node.raw) != 0;
            }));
        };
        o.input_roots_total = input_roots(unpruned);
        o.input_roots_kept = input_roots(g);
    }
    if (ablate) {
        lifted = g;
        ablate(g);
    }
    const es::ScriptGraph& driven = ablate ? lifted : g;
    if (GetEnvironmentVariableA("MODLOAD_DUMP_NODES", nullptr, 0) > 0) {
        for (const es::NodeInstance& n : g.nodes) std::fprintf(stderr, "\n  node %s `%s`", hex(n.id.raw).c_str(), n.type_class.c_str());
    }

    o.literals = g.literal_bindings.size();
    o.var_reads = g.variable_port_edges.size();
    o.var_writes = g.variable_writes.size();
    for (const es::VariableWriteEdge& w : g.variable_writes) o.const_writes += w.source.kind == es::PlaceKind::Const;
    o.variables = g.variables.size();
    o.data_edges = g.data_edges.size();
    for (const es::NodeInstance& n : g.nodes) {
        const auto s = schema.find(n.type_class);
        o.expression_nodes += s != schema.end() && s->second.is_expression;
    }
    // A probe that keeps some nodes alone keeps only the loops among them, and sizes for those.
    if (writers_only || operators_only) {
        g.thread_sizing.while_count = static_cast<echo::u32>(std::count_if(
            g.nodes.begin(), g.nodes.end(), [](const es::NodeInstance& n) { return n.type_class == "FLOW_WHILE"; }));
        g.thread_sizing.for_count = static_cast<echo::u32>(std::count_if(
            g.nodes.begin(), g.nodes.end(), [](const es::NodeInstance& n) { return n.type_class == "FLOW_FORLOOP"; }));
    }
    std::fputs(" gen", stderr);
    std::string cpp = oracle ? oracle->cpp : std::string();
    if (cpp.empty()) {
        // --import-all compiles the graph rebuilt from the lift; both sides are still exercised under the
        // lifted graph's node ids and variables, which the rebuild must keep.
        es::ScriptGraph rebuilt;
        if (rebuild != nullptr) {
            auto r = (*rebuild)(asset, g);
            if (!r.ok()) {
                o.status = "rebuild: " + r.diagnostics().front().code;
                o.first_difference = r.diagnostics().front().message.substr(0, 600);
                FreeLibrary(stock.h);
                return o;
            }
            rebuilt = std::move(r.value());
        }
        const es::ScriptGraph& compiled = rebuild != nullptr ? rebuilt : g;
        es::ScriptGraph stored;
        o.status = through_contract(compiled, stored);
        if (!o.status.empty()) {
            FreeLibrary(stock.h);
            return o;
        }
        const auto gen = es::generate_cpp(stored, schema);
        if (!gen.ok()) {
            std::set<std::string> codes;
            const bool print_all = GetEnvironmentVariableA("MODLOAD_REFUSALS", nullptr, 0) > 0;
            for (const echo::Diagnostic& d : gen.diagnostics()) {
                codes.insert(d.code);
                g_example.emplace(d.code, d.message.substr(0, 220));
                if (print_all) std::printf("  refusal %s %s: %s\n", hex(asset).c_str(), d.code.c_str(), d.message.c_str());
            }
            if (operators_only) {
                const std::size_t before = refused_nodes.size();
                for (const echo::Diagnostic& d : gen.diagnostics()) {
                    for (std::size_t at = d.message.find("0x"); at != std::string::npos; at = d.message.find("0x", at + 2)) {
                        const std::size_t end = d.message.find_first_not_of("0123456789abcdef", at + 2);
                        if (end - at - 2 == 8 && !(end < d.message.size() && d.message[end] == 'U')) {
                            refused_nodes.insert(std::strtoull(d.message.c_str() + at + 2, nullptr, 16));
                        }
                    }
                }
                if (refused_nodes.size() > before) {
                    g = unpruned;
                    o.operator_roots = keep_only_operator_consumers(g, schema, refused_nodes);
                    if (o.operator_roots == 0) {
                        o.status = "no operator root whose inputs all emit";
                        FreeLibrary(stock.h);
                        return o;
                    }
                    goto regenerate;
                }
            }
            o.status = "refused";
            for (const std::string& c : codes) o.status += " " + c;
            FreeLibrary(stock.h);
            return o;
        }
        cpp = gen.value().cpp;
    }
    const auto key = echo::keys::map_scoped("s2_literals", hex(asset) + (writers_only ? "_writers" : operators_only ? "_operators" : "") + (ablate ? "_ablated" : "") + (oracle && !oracle->cpp.empty() ? "_oracle" : ""));
    std::optional<es::ScriptModule> our_meta;
    fs::path our_dll;
    if (interpreted::in_use()) {
        if (const std::string why_not = interpreted::open(cpp, &record_interpreted_send); !why_not.empty()) {
            o.status = "NOT INTERPRETED " + why_not;
            FreeLibrary(stock.h);
            return o;
        }
    } else {
        const auto built = dll_store::build_script_dll(toolset, cpp, key.value(), work / "ours");
        if (!built.ok()) {
            o.status = "BUILD FAILED " + built.diagnostics().front().code + ": " + built.diagnostics().front().message.substr(0, 300);
            FreeLibrary(stock.h);
            return o;
        }
        our_dll = built.value().dll;
        auto opened = es::ScriptModule::open(package(our_dll, built.value().pdb), "ours");
        if (!opened.ok()) { o.status = "BUILD FAILED: our module does not read back"; FreeLibrary(stock.h); return o; }
        our_meta = std::move(opened.value());
    }
    if (oracle && our_meta) {
        if (std::string shuffled = drawn_exit_difference(stock_meta.value(), *our_meta, oracle->our_ids); !shuffled.empty()) {
            o.status = "differs";
            o.first_difference = std::move(shuffled);
            FreeLibrary(stock.h);
            return o;
        }
    }
    Module ours{our_meta ? LoadLibraryExW(our_dll.wstring().c_str(), nullptr, DONT_RESOLVE_DLL_REFERENCES) : interpreted::module(),
                our_meta ? &*our_meta : nullptr};

    // Routing: next_node on both sides for every (node, pin) key the lifted table holds, and pins 0..3
    // of every node, so a swapped or dropped link differs even where every node body is equal.
    std::string stock_routes, our_routes;
    if (!writers_only && !operators_only) {
        using NextNodeFn = i64 (*)(i64, u64);
        const auto stock_next = reinterpret_cast<NextNodeFn>(stock.at("next_node"));
        const auto our_next = ours.h ? reinterpret_cast<NextNodeFn>(ours.at("next_node")) : nullptr;
        std::set<std::pair<u64, u64>> keys;
        if (const auto table = es::emit_exit_table(g); table.ok()) {
            for (const es::ExitTableEntry& e : table.value()) keys.insert({e.from.raw, e.pin_key});
        }
        for (const es::NodeInstance& n : g.nodes) {
            for (u64 pin = 0; pin < 4; ++pin) keys.insert({n.id.raw, pin});
        }
        std::map<u64, u64> stock_of_ours;
        if (oracle) {
            for (const auto& [stock_id, our_id] : oracle->our_ids) stock_of_ours[our_id] = stock_id;
        }
        const auto our_node_at = [&](u64 stock_id) {
            const auto it = oracle->our_ids.find(stock_id & 0xFFFFFFFFull);
            return it == oracle->our_ids.end() ? stock_id : (stock_id & ~0xFFFFFFFFull) | it->second;
        };
        const auto stock_node = [&](u64 our_id) {
            const auto it = stock_of_ours.find(our_id & 0xFFFFFFFFull);
            return it == stock_of_ours.end() ? our_id : (our_id & ~0xFFFFFFFFull) | it->second;
        };
        if (stock_next == nullptr) {
            stock_routes = "stock exports no next_node";
        } else {
            for (const auto& [from, pin] : keys) {
                stock_routes += hex(from) + "/" + hex(pin) + ">" + hex(static_cast<u64>(stock_next(static_cast<i64>(from), pin))) + ";";
                if (our_next) {
                    our_routes += hex(from) + "/" + hex(pin) + ">" +
                                  hex(stock_node(static_cast<u64>(our_next(static_cast<i64>(oracle ? our_node_at(from) : from), pin)))) + ";";
                }
            }
            o.routes_compared = keys.size();
        }
    }

    std::vector<VarProbe> vars = probes_for(g);
    if (!writers_only && !operators_only) {
        if (const std::string missing = add_stock_members(vars, stock_meta.value()); !missing.empty()) {
            o.status = missing;
            return o;
        }
    }
    if (writers_only) {
        // The writer probe patterns and reads only what the writes touch: a variable's default and
        // its set/get export are compared by the main run, not here.
        std::set<std::string> touched;
        for (const es::VariableWriteEdge& w : g.variable_writes) {
            touched.insert(w.referent.name);
            if (w.source.kind == es::PlaceKind::Referent) touched.insert(w.source.referent.name);
        }
        // a written value an operator computes from a variable starts from the pattern too, not from
        // the defaults, which the lift does not carry for a variable only an operator reads
        for (const es::ExpressionRoot& r : g.expression_roots) {
            if (!is_operator_root(r)) continue;
            for (std::size_t at = r.body.find(";var "); at != std::string::npos; at = r.body.find(";var ", at + 1)) {
                touched.insert(r.body.substr(at + 5, r.body.find_first_of("; ", at + 5) - at - 5));
            }
        }
        std::erase_if(vars, [&](const VarProbe& v) { return touched.count(v.name) == 0; });
    }
    // An operator computed into an engine input is seen only as what `Get` answers for that input when
    // a consumer evaluates the node, so the probe compares those answers by the input's name hash.
    g_operator_inputs.clear();
    for (const es::ExpressionRoot& r : operators_only ? g.expression_roots : std::vector<es::ExpressionRoot>{}) {
        const es::NodeInstance* dst = nullptr;
        for (const es::NodeInstance& n : g.nodes) {
            if (n.id == r.dst.node) dst = &n;
        }
        const auto s = dst != nullptr ? schema.find(dst->type_class) : schema.end();
        if (!is_operator_root(r) || s == schema.end() || !s->second.is_expression) continue;
        std::string member = r.dst.port;
        std::replace(member.begin(), member.end(), '.', '_');
        bool named = false;
        for (const es::TypeSchema::Input& in : s->second.input_members) {
            if (in.member != member) continue;
            g_operator_inputs.insert(hex(in.hash) + "/");
            named = true;
        }
        if (!named) {
            o.status = "an operator input " + hex(r.dst.node.raw) + "." + r.dst.port + " has no input name hash";
            FreeLibrary(stock.h);
            if (ours.h) FreeLibrary(ours.h);
            return o;
        }
    }
    std::fputs(" stock", stderr);
    g_cross_load = !oracle || oracle->our_ids.empty();
    g_stock_save.clear();
    g_stock_save_sites = {};
    g_stock_shutdown_logged = 0;
    g_stack_fill = 0x5A;
    g_get_answered_late = false;
    g_cut_too_early = false;
    const Run refill = exercise(stock, driven, vars, events, writers_only, operators_only);
    const bool stock_cut_too_early = g_cut_too_early;
    free_blocks();
    g_stack_fill = 0xA5;
    g_defaults_mode = Defaults::Capture;
    Run a = exercise(stock, driven, vars, events, writers_only, operators_only);
    std::fprintf(stderr, " (%zu boundary passes) ours", a.boundary_passes);
    g_defaults_mode = Defaults::Apply;
    std::map<u64, u64> stock_of_ours;
    if (oracle) {
        for (const auto& [stock_id, our_id] : oracle->our_ids) stock_of_ours[our_id] = stock_id;
    }
    g_our_ids = oracle ? &oracle->our_ids : nullptr;
    g_stock_of_ours = &stock_of_ours;
    Run b = ours.h ? exercise(ours, driven, vars, events, writers_only, operators_only) : Run{};
    std::string long_difference;
    if (ours.meta == nullptr && ours.h != nullptr && (g_long_frames != 0 || g_measure_speed)) {
        if (g_measure_speed) {
            const Speed interpreted_speed = measure(ours, driven, vars, events);
            const auto* our_ids = std::exchange(g_our_ids, nullptr);
            exercise(stock, driven, vars, events, writers_only, operators_only);   // finds out again what each expression answers
            const Speed native = measure(stock, driven, vars, events);
            g_our_ids = our_ids;
            std::printf("SPEED %s bodies %zu asks %zu native %.0f interpreted %.0f ns; threads %zu/%zu frame native %.0f interpreted %.0f ns\n", hex(asset).c_str(),
                        native.bodies, native.asks, native.bodies_ns, interpreted_speed.bodies_ns, native.alive, interpreted_speed.alive, native.frame_ns,
                        interpreted_speed.frame_ns);
        }
        if (g_long_frames != 0) long_difference = compare_long(stock, ours, driven, vars, events, asset);
    }
    g_our_ids = nullptr;
    g_stock_of_ours = nullptr;
    if (!stock_of_ours.empty()) {
        to_stock_numbering(b.graph, stock_of_ours);
        to_stock_numbering(b.persist, stock_of_ours);
        for (auto& [node, record] : b.nodes) to_stock_numbering(record, stock_of_ours);
        for (auto& [node, record] : b.timelines) to_stock_numbering(record, stock_of_ours);
    }
    g_defaults_mode = Defaults::Keep;
    free_blocks();
    if (g_get_answered_late || stock_cut_too_early) {
        o.status = stock_cut_too_early ? "a loop of stock's was cut before it did enough to compare"
                                       : "an engine input answered a name it had left open before";
        FreeLibrary(stock.h);
        if (ours.h) FreeLibrary(ours.h);
        return o;
    }
    // A character that follows the stack fill in stock is not stock's value; it is left out of
    // the compare on both sides.
    const auto mask = [&](std::string& x, const std::string& x_refill, std::string& y) {
        if (x.size() != x_refill.size()) return;
        for (std::size_t i = 0; i < x.size(); ++i) {
            if (x[i] == kDigestMark && x_refill[i] == kDigestMark) {
                i += kDigestHex;
                continue;
            }
            if (x[i] == x_refill[i]) continue;
            x[i] = '?';
            if (i < y.size()) y[i] = '?';
            ++o.masked_chars;
        }
    };
    mask(a.graph, refill.graph, b.graph);
    mask(a.persist, refill.persist, b.persist);
    mask(a.persist_cross, refill.persist_cross, b.persist_cross);
    for (auto& [node, record] : a.nodes) {
        const auto r = refill.nodes.find(node);
        const auto y = b.nodes.find(node);
        std::string none;
        if (r != refill.nodes.end()) mask(record, r->second, y != b.nodes.end() ? y->second : none);
    }
    // After the mask, which lines stock up with its refill run character by character in call order.
    for (Run* run : {&a, &b}) {
        for (std::string* record : {&run->graph, &run->persist, &run->persist_cross}) g_pure_calls_compared += sort_pure_calls(*record);
        for (auto& [node, record] : run->nodes) g_pure_calls_compared += sort_pure_calls(record);
        for (auto& [node, record] : run->timelines) g_pure_calls_compared += sort_pure_calls(record);
    }

    o.status = "equal";
    const auto differ = [&](const std::string& what, const std::string& x, const std::string& y) {
        if (x == y) return;
        o.differing.insert(what);
        std::size_t at = 0;
        while (at < x.size() && at < y.size() && x[at] == y[at]) ++at;
        if (GetEnvironmentVariableA("MODLOAD_DUMP_DIFF", nullptr, 0) > 0) {
            std::ofstream(work / ("diff_" + hex(asset) + ".txt"), std::ios::app)
                << what << " at " << at << "\nstock " << x << "\nours  " << y << "\n";
        }
        const std::size_t from = at > 160 ? at - 160 : 0;
        if (o.status == "equal") {
            o.first_difference = what + " (from char " + std::to_string(from) + ")\n      stock " + x.substr(from, 400) +
                                 "\n      ours  " + y.substr(from, 400);
        }
        o.status = "differs";
    };
    if (oracle && !oracle->only_nodes.empty()) {
        if (!a.setup_ok || !a.allocate_ok) {
            o.status = "stock setup/allocate faulted";
        } else if (!b.setup_ok || !b.allocate_ok) {
            o.status = "differs";
            o.first_difference = "our setup_bindings or init_allocate faulted";
        } else {
            for (const u64 node : oracle->only_nodes) {
                const auto x = a.nodes.find(node);
                if (x == a.nodes.end()) {
                    o.status = "stock ran no body for node " + hex(node);
                    break;
                }
                const auto y = b.nodes.find(node);
                ++o.nodes_compared;
                differ("node " + hex(node), x->second,
                       y != b.nodes.end() ? y->second : b.faulted.count(node) ? "FAULTED" : "no execute_node symbol");
                const auto xi = a.operator_inputs.find(node), yi = b.operator_inputs.find(node);
                if (xi == a.operator_inputs.end() && yi == b.operator_inputs.end()) continue;
                ++o.input_nodes_compared;
                differ("operator inputs of node " + hex(node), xi != a.operator_inputs.end() ? xi->second : "not run",
                       yi != b.operator_inputs.end() ? yi->second : "not run");
            }
        }
        FreeLibrary(stock.h);
        if (ours.h) FreeLibrary(ours.h);
        return o;
    }
    if (!a.setup_ok || !a.allocate_ok) {
        o.status = "stock setup/allocate faulted";
    } else if (a.set_faulted) {
        o.status = "stock set export faulted on the variable pattern";
    } else if (!b.setup_ok || !b.allocate_ok || b.set_faulted) {
        o.status = "differs";
        o.first_difference = "our setup_bindings, init_allocate or set export faulted";
    } else if (a.after_set != b.after_set && b.after_set == pattern_image(vars)) {
        // Stock's set export did not store the pattern while ours holds exactly it (45e0bd498ff97370
        // stores any real through its first slot when the last argument is 0), so the two sides
        // would run the bodies from different states: reported, not compared.
        o.status = "set-export gap";
        o.set_export_gap = true;
    } else {
        o.defaults_gap = a.defaults != b.defaults;
        if (o.defaults_gap && GetEnvironmentVariableA("MODLOAD_DUMP_DIFF", nullptr, 0) > 0) {
            std::ofstream(work / ("diff_" + hex(asset) + ".txt"), std::ios::app)
                << "defaults\nstock " << a.defaults << "\nours  " << b.defaults << "\n";
        }
        if (!writers_only) differ("variables after set", a.after_set, b.after_set);
        if (!writers_only && !operators_only) differ("variables set by id key", a.id_sets, b.id_sets);
        // routing before the graph entries and the state stream: a routing change also shows in the threads
        // the entries step and in the saved thread state, and the first difference should name the cause
        if (!writers_only && !operators_only) differ("next_node routing", stock_routes, our_routes);
        // the operator probe cut the functions and the flow, so its graph entries are not the script's
        if (!writers_only && !operators_only) differ("graph entries", a.graph, b.graph);
        if (!writers_only && !operators_only) differ("save and load", a.persist, b.persist);
        if (!writers_only && !operators_only) differ("load of stock's save", a.persist_cross, b.persist_cross);
        o.stock_faults = a.faulted.size();
        if (GetEnvironmentVariableA("MODLOAD_DUMP_DIFF", nullptr, 0) > 0) {
            std::ofstream faults(work / ("diff_" + hex(asset) + ".txt"), std::ios::app);
            for (u64 node : a.faulted) faults << "stock faulted on node " << hex(node) << "\n";
        }
        // The operator probe's verdict is the values pushed on the ports operator roots feed; the rest
        // of each record (unbound-port defaults, upstream evaluation order) is S2/S3's, counted apart.
        for (const auto& [node, pushed] : operators_only ? a.operator_ports : std::map<u64, std::string>{}) {
            const auto ours_pushed = b.operator_ports.find(node);
            const auto whole = b.nodes.find(node);
            // An operator reading an upstream expression output whose own inputs already differ is
            // an upstream gap, not an operator verdict: the upstream node got a different input.
            if (whole != b.nodes.end() && ours_pushed != b.operator_ports.end() && pushed != ours_pushed->second &&
                upstream_evaluations(whole->second) != upstream_evaluations(a.nodes.at(node))) {
                ++o.upstream_gaps;
                std::fprintf(stderr, "\n  upstream gap %s node %s\n    stock %s\n    ours  %s\n    stock record %s\n    ours  record %s\n",
                             hex(asset).c_str(), hex(node).c_str(), pushed.substr(0, 300).c_str(),
                             ours_pushed->second.substr(0, 300).c_str(), a.nodes.at(node).substr(0, 600).c_str(),
                             whole->second.substr(0, 600).c_str());
                continue;
            }
            ++o.nodes_compared;
            differ("operator ports of node " + hex(node), pushed,
                   ours_pushed != b.operator_ports.end() ? ours_pushed->second : "not run");
            o.whole_records_equal += whole != b.nodes.end() && whole->second == a.nodes.at(node);
        }
        // The engine inputs an operator computes have no excuse: their answers are the operator's value.
        std::set<u64> answering;
        for (const auto& [node, answers] : a.operator_inputs) answering.insert(node);
        for (const auto& [node, answers] : b.operator_inputs) answering.insert(node);
        for (const u64 node : answering) {
            const auto x = a.operator_inputs.find(node);
            const auto y = b.operator_inputs.find(node);
            ++o.nodes_compared;
            ++o.input_nodes_compared;
            differ("operator inputs of node " + hex(node), x != a.operator_inputs.end() ? x->second : "not run",
                   y != b.operator_inputs.end() ? y->second : "not run");
        }
        for (const auto& [node, record] : operators_only ? std::map<u64, std::string>{} : a.nodes) {
            const auto ours_record = b.nodes.find(node);
            if (GetEnvironmentVariableA("MODLOAD_DUMP_RECORDS", nullptr, 0) > 0) {
                std::ofstream(work / ("records_" + hex(asset) + ".txt"), std::ios::app)
                    << hex(node) << "\nstock " << record << "\nours  " << (ours_record != b.nodes.end() ? ours_record->second : "-") << "\n";
            }
            if (ours_record == b.nodes.end()) {
                differ("node " + hex(node), record, b.faulted.count(node) ? "FAULTED" : "no execute_node symbol");
                continue;
            }
            ++o.nodes_compared;
            differ("node " + hex(node), record, ours_record->second);
        }
        std::set<u64> clips;
        for (const auto& [node, record] : a.timelines) clips.insert(node);
        for (const auto& [node, record] : b.timelines) clips.insert(node);
        for (const u64 node : operators_only ? std::set<u64>{} : clips) {
            const auto x = a.timelines.find(node), y = b.timelines.find(node);
            if (GetEnvironmentVariableA("MODLOAD_DUMP_TIMELINES", nullptr, 0) > 0) {
                std::ofstream(work / ("timelines_" + hex(asset) + ".txt"), std::ios::app)
                    << hex(node) << "\nstock " << (x != a.timelines.end() ? x->second : "-") << "\nours  "
                    << (y != b.timelines.end() ? y->second : "-") << "\n";
            }
            ++o.nodes_compared;
            differ("timeline clip " + hex(node), x != a.timelines.end() ? x->second : "no execute_timeline symbol",
                   y != b.timelines.end() ? y->second : "no execute_timeline symbol");
        }
    }
    const auto all_identical = [&](std::string_view cls) {
        if (o.differing.count("next_node routing")) return false;
        for (const es::NodeInstance& n : g.nodes) {
            if (n.type_class == cls && (o.differing.count("node " + hex(n.id.raw)) || !r_nodes_seen(a, n.id.raw))) return false;
        }
        return true;
    };
    o.loops_identical = o.loops > 0 && all_identical("FLOW_WHILE");
    o.switches_identical = o.switches > 0 && all_identical("FLOW_SWITCH");
    if (!long_difference.empty() && o.status == "equal") {
        o.status = "differs";
        o.first_difference = std::move(long_difference);
    }
    if (writers_only && o.nodes_compared == 0 && o.status == "equal") o.status = "no writer body compared";
    if (operators_only && o.nodes_compared == 0 && o.status == "equal") o.status = "no operator consumer compared";
    FreeLibrary(stock.h);
    if (ours.h) FreeLibrary(ours.h);
    return o;
}

std::optional<u64> hex_value(std::string_view s) {
    if (s.size() < 3 || s.substr(0, 2) != "0x") return std::nullopt;
    u64 v = 0;
    for (char c : s.substr(2)) {
        const int d = std::isdigit(static_cast<unsigned char>(c)) ? c - '0'
                      : (c >= 'a' && c <= 'f')                     ? c - 'a' + 10
                                                                    : -1;
        if (d < 0) return std::nullopt;
        v = v * 16 + static_cast<u64>(d);
    }
    return v;
}

struct Facts {
    const scr::Json& j;
    u32 member(u32 obj, std::string_view name) const {
        for (u32 k = 0; k < j.size(obj); ++k) {
            if (j.key(obj, k) == name) return j.value_at(obj, k);
        }
        return ~0u;
    }
    std::string text(u32 obj, std::string_view name) const {
        const u32 v = member(obj, name);
        return v == ~0u || j.type(v) != scr::JType::String ? std::string() : std::string(j.as_string(v));
    }
};

// tools/script_flow_rows.py's text form: strings as they are, true/false, and compact key-sorted
// JSON for lists and objects.
void flow_field_json(const scr::Json& j, u32 v, std::string& out) {
    switch (j.type(v)) {
    case scr::JType::Null: out += "null"; break;
    case scr::JType::Bool: out += j.as_bool(v) ? "true" : "false"; break;
    case scr::JType::Number: {
        bool ok = false;
        const u64 n = j.as_u64(v, ok);
        char b[32];
        if (ok) std::snprintf(b, sizeof(b), "%llu", static_cast<unsigned long long>(n));
        else std::snprintf(b, sizeof(b), "%.17g", j.as_double(v));
        out += b;
        break;
    }
    case scr::JType::String:
        out += '"';
        for (const char c : j.as_string(v)) {
            if (c == '"' || c == '\\') out += '\\';
            out += c;
        }
        out += '"';
        break;
    case scr::JType::Array:
        out += '[';
        for (u32 i = 0; i < j.size(v); ++i) {
            if (i) out += ',';
            flow_field_json(j, j.at(v, i), out);
        }
        out += ']';
        break;
    case scr::JType::Object: {
        std::vector<u32> order(j.size(v));
        for (u32 i = 0; i < j.size(v); ++i) order[i] = i;
        std::sort(order.begin(), order.end(), [&](u32 a, u32 b) { return j.key(v, a) < j.key(v, b); });
        out += '{';
        for (std::size_t i = 0; i < order.size(); ++i) {
            if (i) out += ',';
            out += '"';
            out += j.key(v, order[i]);
            out += "\":";
            flow_field_json(j, j.value_at(v, order[i]), out);
        }
        out += '}';
        break;
    }
    }
}

std::optional<std::string> bytes_of_hex(std::string_view s) {
    if (s.size() % 2 != 0) return std::nullopt;
    std::string out;
    for (std::size_t i = 0; i < s.size(); i += 2) {
        unsigned char b = 0;
        const auto [end, ec] = std::from_chars(s.data() + i, s.data() + i + 2, b, 16);
        if (ec != std::errc{} || end != s.data() + i + 2) return std::nullopt;
        out.push_back(static_cast<char>(b));
    }
    return out;
}

// A committed graph's field as the lift's typed value: a "0x" string is a hex number, a `text` member holds hex
// bytes, const_lanes is a comma-separated run of hex numbers, and a bool is text at the top level.
es::FactValue flow_fact(const scr::Json& j, u32 v, std::string_view key, bool nested) {
    switch (j.type(v)) {
    case scr::JType::String: {
        const std::string_view s = j.as_string(v);
        if (key == "text") {
            if (const std::optional<std::string> raw = bytes_of_hex(s)) return es::FactValue::bytes(*raw);
        }
        if (key == "const_lanes") {
            es::FactValue lanes = es::FactValue::run();
            for (std::size_t at = 0; at < s.size();) {
                const std::size_t end = (std::min)(s.find(',', at), s.size());
                const std::string_view lane = s.substr(at, end - at);
                const std::optional<u64> bits = hex_value(lane);
                lanes.add(bits ? es::FactValue::bits(*bits) : es::FactValue(lane));
                at = end + 1;
            }
            return lanes;
        }
        if (const std::optional<u64> h = hex_value(s)) return es::FactValue::bits(*h);
        return es::FactValue(s);
    }
    case scr::JType::Bool:
        if (nested) return es::FactValue::boolean(j.as_bool(v));
        return es::FactValue(j.as_bool(v) ? "true" : "false");
    case scr::JType::Number: {
        bool ok = false;
        const u64 n = j.as_u64(v, ok);
        if (ok) return es::FactValue::integer(static_cast<echo::i64>(n));
        std::string out;
        flow_field_json(j, v, out);
        return es::FactValue(std::move(out));
    }
    case scr::JType::Array: {
        es::FactValue list = es::FactValue::list();
        for (u32 i = 0; i < j.size(v); ++i) list.add(flow_fact(j, j.at(v, i), {}, true));
        return list;
    }
    case scr::JType::Object: {
        es::FactValue object = es::FactValue::object();
        for (u32 m = 0; m < j.size(v); ++m) object.add(std::string(j.key(v, m)), flow_fact(j, j.value_at(v, m), j.key(v, m), true));
        return object;
    }
    case scr::JType::Null: break;
    }
    return es::FactValue("null");
}

// Reads recon/script_flow/graphs/<asset>.json into the C++ flow facts the runtime lift produces, then
// applies them through es::apply_flow_facts, so the committed graphs prove the editor's path.
bool read_flow_facts(const fs::path& file, es::FlowFacts& out, std::string& why) {
    std::string text;
    {
        std::ifstream in(file, std::ios::binary);
        if (!in) { why = "no flow facts"; return false; }
        text.assign(std::istreambuf_iterator<char>(in), {});
    }
    scr::Json j;
    std::string err;
    if (!j.parse(std::move(text), err)) { why = "flow facts: " + err; return false; }
    const Facts f{j};
    const u32 root = j.root();
    const auto hex_list = [&](u32 list) {
        std::vector<u64> ids;
        for (u32 i = 0; list != ~0u && i < j.size(list); ++i) ids.push_back(*hex_value(j.as_string(j.at(list, i))));
        return ids;
    };
    const auto flag = [&](u32 obj, const char* name) {
        const u32 m = f.member(obj, name);
        return m != ~0u && j.as_bool(m);
    };
    const u32 residue = f.member(root, "graph_residue");
    for (u32 i = 0; residue != ~0u && i < j.size(residue); ++i) out.header.residue.emplace_back("graph_residue");
    bool ok = false;
    out.header.thread_count = static_cast<echo::u32>(j.as_u64(f.member(root, "thread_count"), ok));
    out.header.thread_data_count = static_cast<echo::u32>(j.as_u64(f.member(root, "thread_data_count"), ok));
    out.header.autorun = hex_list(f.member(root, "autorun"));
    out.header.initialize = hex_list(f.member(root, "initialize"));

    const u32 fs = f.member(root, "functions");
    for (u32 i = 0; fs != ~0u && i < j.size(fs); ++i) {
        const u32 x = j.at(fs, i);
        es::FlowFunction fn;
        fn.name = *hex_value(f.text(x, "name"));
        fn.start = *hex_value(f.text(x, "start"));
        fn.limit = static_cast<echo::u32>(j.as_u64(f.member(x, "limit"), ok));
        fn.display = f.text(x, "display");
        fn.accepted = hex_list(f.member(x, "accepted"));
        const u32 ps = f.member(x, "params"), names = f.member(x, "paramnames"), types = f.member(x, "paramtypes");
        if (j.size(names) != j.size(ps) || j.size(types) != j.size(ps)) {
            why = "flow: function " + hex(fn.name) + " parameter tables disagree with its block";
            return false;
        }
        for (u32 k = 0; k < j.size(ps); ++k) {
            const u32 p = j.at(ps, k);
            const std::string token = f.text(p, "kind");
            const Kind* kind = nullptr;
            for (const Kind& c : kKinds) {
                if (token == c.name) kind = &c;
            }
            std::optional<es::VarKind> vk;
            for (int v = 0; v <= static_cast<int>(es::VarKind::Rotation); ++v) {
                std::string name(es::var_kind_name(static_cast<es::VarKind>(v)));
                std::transform(name.begin(), name.end(), name.begin(), [](char c) { return static_cast<char>(std::tolower(c)); });
                if (name == token) vk = static_cast<es::VarKind>(v);
            }
            const u64 pname = *hex_value(f.text(p, "name"));
            if (kind == nullptr || !vk || *hex_value(j.as_string(j.at(names, k))) != pname ||
                *hex_value(j.as_string(j.at(types, k))) != kind->typehash) {
                why = "flow: function " + hex(fn.name) + " parameter " + hex(pname) +
                      " is not in the exported tables' order, or its kind is unknown";
                return false;
            }
            fn.params.push_back({pname, *vk, static_cast<echo::u32>(j.as_u64(f.member(p, "offset"), ok)), kind->size});
        }
        out.functions.push_back(std::move(fn));
    }

    const u32 ls = f.member(root, "listeners");
    for (u32 i = 0; ls != ~0u && i < j.size(ls); ++i) {
        const u32 l = j.at(ls, i);
        es::FlowListener x;
        x.node = *hex_value(f.text(l, "node"));
        x.event = *hex_value(f.text(l, "event"));
        x.limit = *hex_value(f.text(l, "limit"));
        x.component = hex_value(f.text(l, "component"));
        x.actor_const = hex_value(f.text(l, "actor_const"));
        x.gate = f.text(l, "gate");
        x.actor_var = f.text(l, "actor_var");
        x.component_var = f.text(l, "component_var");
        out.listeners.push_back(std::move(x));
    }

    const u32 fn = f.member(root, "nodes");
    for (u32 k = 0; fn != ~0u && k < j.size(fn); ++k) {
        const u32 v = j.value_at(fn, k);
        es::FlowNodeRow row;
        row.fn = std::string(j.key(fn, k));
        for (u32 m = 0; m < j.size(v); ++m) {
            const std::string key(j.key(v, m));
            if (key == "kind") {
                row.kind = std::string(j.as_string(j.value_at(v, m)));
            } else {
                row.fields[key] = flow_fact(j, j.value_at(v, m), key, false);
            }
        }
        out.nodes.nodes.push_back(std::move(row));
    }
    return true;
}

bool apply_flow_facts(es::ScriptGraph& g, const fs::path& file, const es::ScriptModule& stock, std::string& why,
                      std::vector<Event>& events) {
    es::FlowFacts facts;
    if (!read_flow_facts(file, facts, why)) return false;
    // recon's flow JSON carries no variable defaults; read them from allocate_graph as the runtime lift does
    es::FlowFacts code = es::lift_flow_facts(stock);
    facts.variable_defaults = std::move(code.variable_defaults);
    facts.defaults_residue = std::move(code.defaults_residue);
    // nor the counter members save/load write
    facts.counter_members = std::move(code.counter_members);
    for (es::FlowListener& l : facts.listeners) {
        const auto read = std::find_if(code.listeners.begin(), code.listeners.end(), [&](const es::FlowListener& c) { return c.node == l.node && c.event == l.event; });
        if (read != code.listeners.end()) l.counter = read->counter;
    }
    es::FlowApplied applied;
    const bool ok = es::apply_flow_facts(g, facts, applied, why);
    g_inlined_branches.insert(applied.inlined_branches.begin(), applied.inlined_branches.end());
    events.insert(events.end(), applied.events.begin(), applied.events.end());
    return ok;
}

void change_one_literal(es::ScriptGraph& g) {
    for (es::LiteralBinding& l : g.literal_bindings) {
        if (!l.value.is_rdata) { l.value.bits ^= 1; return; }
    }
}

// The expression ablation: one expression input fed something else. A literal on an input is
// changed; failing that, a variable read into an input reads another variable of its kind; failing
// that, an edge between two expressions is dropped, which codegen refuses as an unset input.
void change_one_expression_input(es::ScriptGraph& g) {
    std::set<u64> fed;
    for (const es::DataEdge& e : g.data_edges) fed.insert(e.src.node.raw);
    for (es::LiteralBinding& l : g.literal_bindings) {
        if (fed.count(l.dst.node.raw) && !l.value.is_rdata) { l.value.bits ^= 1; return; }
    }
    for (es::VariablePortEdge& e : g.variable_port_edges) {
        if (!fed.count(e.dst.node.raw)) continue;
        for (const es::Variable& v : g.variables) {
            if (v.ref.name != e.referent.name && v.ref.var_kind == e.referent.var_kind) { e.referent = v.ref; return; }
        }
    }
    for (auto e = g.data_edges.begin(); e != g.data_edges.end(); ++e) {
        if (fed.count(e->dst.node.raw)) { g.data_edges.erase(e); return; }
    }
}

void change_one_variable_write(es::ScriptGraph& g) {
    for (es::VariableWriteEdge& w : g.variable_writes) {
        if (w.source.kind == es::PlaceKind::Const) { w.source.bits ^= 1; return; }
    }
}

void drop_one_variable_read(es::ScriptGraph& g) {
    if (!g.variable_port_edges.empty()) g.variable_port_edges.erase(g.variable_port_edges.begin());
}

// The flow ablation: a branch with its exits swapped, else an exit stub leaving by the wrong pin.
// The function ablations: one more concurrent call allowed, and a parameter block's first two members swapped.
void raise_one_function_limit(es::ScriptGraph& g) {
    if (!g.functions.empty()) ++g.functions.front().concurrency_k;
}

void swap_two_function_params(es::ScriptGraph& g) {
    for (es::FunctionDefinition& fd : g.functions) {
        if (fd.params.size() >= 2) { std::swap(fd.params[0], fd.params[1]); return; }
    }
}

// The expression-branch ablation: one branch on its node's `condition` accessor tests the other polarity.
void invert_one_expression_branch(es::ScriptGraph& g) {
    for (es::NodeInstance& n : g.nodes) {
        if (!is_expression_branch(n)) continue;
        for (auto& [port, v] : n.port_values) {
            if (port == "negate") { v.bits ^= 1; return; }
        }
    }
}

// The call ablations: one constant argument changed, or one call sent to another function.
void change_one_call_argument(es::ScriptGraph& g) {
    for (es::NodeInstance& n : g.nodes) {
        if (!is_call(n)) continue;
        for (auto& p : n.port_values) {
            if (is_constant_argument(p)) { p.second.bits ^= 1; return; }
        }
    }
}
void retarget_one_call(es::ScriptGraph& g) {
    for (es::NodeInstance& n : g.nodes) {
        if (!is_call(n)) continue;
        for (auto& [port, v] : n.port_values) {
            if (port != "call.function") continue;
            for (const es::FunctionDefinition& f : g.functions) {
                if (f.name_hash != v.bits && f.params.empty()) { v.bits = f.name_hash; return; }
            }
        }
    }
}
// One call stepped past as if it were an exit to pin 0: the callee never runs.
void drop_one_call(es::ScriptGraph& g) {
    for (es::NodeInstance& n : g.nodes) {
        if (!is_call(n)) continue;
        n.type_class = "FLOW_EXIT";
        n.port_values = {{"pin", es::ConstValue{false, 0}}};
        return;
    }
}
// A branch whose condition stock inlined, routed the other way.
void invert_one_inlined_branch(es::ScriptGraph& g) {
    for (es::NodeInstance& n : g.nodes) {
        if (!is_expression_branch(n) || !g_inlined_branches.count(n.id.raw)) continue;
        for (auto& [port, v] : n.port_values) {
            if (port == "negate") { v.bits ^= 1; return; }
        }
    }
}

// The delayed-init ablation: one Bind node runs its Execute even while a delayed init is pending.
void drop_one_bind_delay(es::ScriptGraph& g) {
    for (es::NodeInstance& n : g.nodes) {
        if (!yields_by_its_flag_alone(g, n)) continue;
        std::fprintf(stderr, "  delayed-init ablation on node %s\n", hex(n.id.raw).c_str());
        std::erase_if(n.port_values, [](const auto& p) { return p.first == "delayinit"; });
        return;
    }
}

// Two execution edges trade targets: every node body is unchanged, only next_node routes differently.
bool swap_two_exec_links_of(es::ScriptGraph& g, bool apply) {
    for (std::size_t i = 0; i < g.execution_edges.size(); ++i) {
        for (std::size_t k = i + 1; k < g.execution_edges.size(); ++k) {
            if (g.execution_edges[i].to == g.execution_edges[k].to) continue;
            if (apply) std::swap(g.execution_edges[i].to, g.execution_edges[k].to);
            return true;
        }
    }
    return false;
}
void swap_two_exec_links(es::ScriptGraph& g) { swap_two_exec_links_of(g, true); }

void drop_one_listener_gate(es::ScriptGraph& g) {
    for (es::NodeInstance& n : g.nodes) {
        if (is_gated_listener(n)) {
            // the listener and its accessor go together, so the graph still generates, ungated
            std::erase_if(n.port_values, [](const auto& p) { return p.first == "listen.gate.expression"; });
            std::erase_if(g.expression_roots, [&](const es::ExpressionRoot& r) {
                return r.dst.node == n.id && r.dst.port == "shouldexecute";
            });
            std::erase_if(g.data_edges, [&](const es::DataEdge& e) {
                return e.dst.node == n.id && e.dst.port == "shouldexecute";
            });
            return;
        }
    }
}

// The loop ablation: one while's exit (pin 1) routed to where its body starts (pin 0).
void misroute_one_loop_exit(es::ScriptGraph& g) {
    for (const es::NodeInstance& n : g.nodes) {
        if (n.type_class != "FLOW_WHILE") continue;
        es::ExecutionEdge* exit = nullptr;
        const es::ExecutionEdge* body = nullptr;
        for (es::ExecutionEdge& e : g.execution_edges) {
            if (e.from != n.id || !e.pin.has_ordinal) continue;
            if (e.pin.ordinal == 1) exit = &e;
            if (e.pin.ordinal == 0) body = &e;
        }
        if (exit && body && exit->to != body->to) {
            exit->to = body->to;
            return;
        }
    }
}

// The switch ablation: the first case's pin swapped with the next case's pin that leads elsewhere.
void swap_two_switch_pins(es::ScriptGraph& g) {
    for (es::NodeInstance& n : g.nodes) {
        if (n.type_class != "FLOW_SWITCH") continue;
        std::vector<es::ConstValue*> pins;
        for (auto& [port, v] : n.port_values) {
            if (port.rfind("switch.pin.", 0) == 0) pins.push_back(&v);
        }
        for (std::size_t i = 1; i < pins.size(); ++i) {
            if (pins[i]->bits == pins[0]->bits) continue;
            std::swap(pins[0]->bits, pins[i]->bits);
            return;
        }
    }
}

void misroute_one_flow_exit(es::ScriptGraph& g) {
    for (const char* cls : {"FLOW_BRANCH", "FLOW_EXIT"}) {
        for (es::NodeInstance& n : g.nodes) {
            if (n.type_class != cls) continue;
            for (auto& [port, v] : n.port_values) {
                if (port == "pin_true" || port == "pin") { v.bits ^= 1; return; }
            }
        }
    }
}

// One row per script of the set: whether the whole script round-trips (lift -> codegen -> compile ->
// every probe identical to stock), and whether its lifted operator roots do on their own.
struct RoundTripRow {
    std::size_t graph_nodes{};
    std::string script, script_detail;
    std::string operators{"not_probed"}, operator_detail;
};

std::string tsv_field(const std::string& s) {
    std::string out = s.substr(0, 160);
    for (char& c : out) {
        if (c == '\t' || c == '\n' || c == '\r') c = ' ';
    }
    return out;
}

void record_outcome(std::string& verdict, std::string& detail, const Outcome& o) {
    if (o.status == "equal") {
        verdict = "identical";
    } else if (o.status == "differs") {
        verdict = "differs";
        detail = tsv_field(o.first_difference);
    } else {
        verdict = "refused";
        detail = tsv_field(o.status);
    }
}

void write_roundtrip_status(const fs::path& path, const std::map<u64, RoundTripRow>& rows, std::size_t identical) {
    if (path.has_parent_path()) fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary);
    out << "# generated by: mod_load --literals <corpus> recon tools/script-harness/catalog <work> --all --status <this file>\n"
        << "# script=identical rows are the proven set: " << identical << " scripts. Do not edit by hand.\n"
        << "asset\tgraph_nodes\tscript\tscript_detail\toperator_probe\toperator_detail\n";
    for (const auto& [asset, r] : rows) {
        out << hex(asset) << '\t' << (r.graph_nodes ? std::to_string(r.graph_nodes) : "-") << '\t' << r.script << '\t'
            << r.script_detail << '\t' << r.operators << '\t' << r.operator_detail << '\n';
    }
}

// The assets a published status file lists as identical; nullopt when the file is missing or malformed.
std::optional<std::set<u64>> read_proven_set(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return std::nullopt;
    std::set<u64> proven;
    bool header = false;
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        if (!header) {
            if (!line.starts_with("asset\tgraph_nodes\tscript\t")) return std::nullopt;
            header = true;
            continue;
        }
        const std::size_t tab1 = line.find('\t');
        const std::size_t tab2 = tab1 == std::string::npos ? tab1 : line.find('\t', tab1 + 1);
        const std::size_t tab3 = tab2 == std::string::npos ? tab2 : line.find('\t', tab2 + 1);
        if (tab3 == std::string::npos) return std::nullopt;
        if (line.compare(tab2 + 1, tab3 - tab2 - 1, "identical") == 0) {
            proven.insert(std::strtoull(line.substr(0, tab1).c_str(), nullptr, 16));
        }
    }
    if (!header) return std::nullopt;
    return proven;
}

// --chain's must-fail: the exits of one named branch swapped (or one exit stub leaving by its other pin).
bool flip_exit_of(es::ScriptGraph& g, u64 node) {
    for (es::NodeInstance& n : g.nodes) {
        if (n.id.raw != node || (n.type_class != "FLOW_BRANCH" && n.type_class != "FLOW_EXIT")) continue;
        for (auto& [port, v] : n.port_values) {
            if (port == "pin_true" || port == "pin") { v.bits ^= 1; return true; }
        }
    }
    return false;
}

}  // namespace

bool lift_for_chain(const fs::path& corpus, const fs::path& recon, const fs::path& catalog, const fs::path& work, u64 asset,
                    u64 flip_node, LiftedScript& out, std::string& why) {
    const es::SchemaTable schema = load_schema(catalog);
    const std::map<u64, fs::path> containers = index_containers(corpus / "StreamingScriptWin10");
    const auto container = containers.find(asset);
    if (container == containers.end()) { why = "the corpus has no container for " + hex(asset); return false; }
    std::optional<es::ScriptGraph> g = assemble_lifted(recon, asset, why);
    if (!g) return false;

    auto stock_meta = es::ScriptModule::open(read_bytes(container->second), hex(asset));
    if (!stock_meta.ok()) { why = "the stock container is unreadable"; return false; }
    out.stock_dll = work / "stock" / (hex(asset) + ".dll");
    fs::create_directories(out.stock_dll.parent_path());
    {
        std::ofstream file(out.stock_dll, std::ios::binary | std::ios::trunc);
        const auto dll = stock_meta.value().dll();
        file.write(reinterpret_cast<const char*>(dll.data()), static_cast<std::streamsize>(dll.size()));
        if (!file) { why = "could not write " + out.stock_dll.string(); return false; }
    }
    const HMODULE stock = LoadLibraryExW(out.stock_dll.wstring().c_str(), nullptr, DONT_RESOLVE_DLL_REFERENCES);
    if (stock == nullptr) { why = "the stock module does not map"; return false; }
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(reinterpret_cast<const char*>(stock) +
                                                                 reinterpret_cast<const IMAGE_DOS_HEADER*>(stock)->e_lfanew);
    fill_pool(*g, schema, stock, nt->OptionalHeader.SizeOfImage);
    FreeLibrary(stock);
    std::vector<Event> events;
    if (!apply_flow_facts(*g, recon / "script_flow" / "graphs" / (hex(asset) + ".json"), stock_meta.value(), why, events)) return false;
    if (flip_node != 0 && !flip_exit_of(*g, flip_node)) {
        why = "--flip " + hex(flip_node) + " names no branch or exit stub of the lifted graph";
        return false;
    }

    es::ScriptGraph stored;
    why = through_contract(*g, stored);
    if (!why.empty()) return false;
    const auto gen = es::generate_cpp(stored, schema);
    if (!gen.ok()) {
        why = "codegen refused:";
        for (const echo::Diagnostic& d : gen.diagnostics()) why += " " + d.code + " (" + d.message.substr(0, 160) + ")";
        return false;
    }
    out.cpp = gen.value().cpp;
    out.types = gen.value().types;
    out.variables.clear();
    for (const VarProbe& v : probes_for(*g)) {
        char line[160];
        std::snprintf(line, sizeof line, "%016llx %016llx %u %s", static_cast<unsigned long long>(v.name_hash),
                      static_cast<unsigned long long>(v.kind->typehash), v.kind->size, v.name.c_str());
        out.variables.emplace_back(line);
    }
    return true;
}

OracleOutcome oracle_differential(const es::MsvcToolset& toolset, const es::SchemaTable& schema, u64 asset,
                                  const fs::path& container, const fs::path& work, const OracleLift& lift) {
    const Outcome o = run_script(toolset, schema, asset, container, {}, work, nullptr, false, false, nullptr, &lift);
    SaveSites sites = g_stock_save_sites;
    sites.shutdown_logged = g_stock_shutdown_logged;
    return {o.status, o.first_difference, o.defaults_gap, o.nodes_compared, o.routes_compared, o.stock_faults, o.masked_chars, sites};
}

es::SchemaTable load_harness_schema(const fs::path& catalog) { return load_schema(catalog); }

void set_text_corpus_boundary(bool on) { g_text_corpus_boundary = on; }

bool assume_pure_call(std::string_view name) {
    for (const PureCall& c : kPureCalls) {
        if (name != c.name) continue;
        g_assumed_pure.insert(c.typehash);
        return true;
    }
    return false;
}

std::size_t pure_calls_compared() { return g_pure_calls_compared; }

// mod_load --pure-order-selftest: the record compare of R-PURE-ORDER on call logs written through the record
// writers. Each case says whether stock's and ours' records must compare equal once pure runs are sorted.
// With no pure class active every record must come through byte for byte.
int run_pure_order_selftest() {
    struct Case {
        const char* name;
        std::string stock, ours;
        bool equal;
        bool untouched = false;   // the sort must leave both records byte for byte
    };
    int failures = 0;
    const auto check = [&](const char* regime, const Case& c) {
        std::string x = c.stock, y = c.ours;
        sort_pure_calls(x);
        sort_pure_calls(y);
        const bool equal = x == y;
        const bool nothing_dropped = x.size() == c.stock.size() && y.size() == c.ours.size();
        const bool untouched = !c.untouched || (x == c.stock && y == c.ours);
        const bool ok = equal == c.equal && nothing_dropped && untouched;
        std::printf("%s %s, %s: %s%s\n", ok ? "ok" : "FAIL", regime, c.name, equal ? "equivalent" : "differs",
                    untouched ? "" : " (the sort changed a record it must leave alone)");
        failures += ok ? 0 : 1;
    };
    const auto text = [](std::string_view s) {
        RecordText r;
        r += s;
        return std::string(r);
    };
    const std::string open(1, kPureOpen), close(1, kPureClose);
    // what a script string can hold: raw mark bytes spelling two marked calls
    const std::string forged_a = open + "R15NETINT:ef{aa/0=01000000;}" + close, forged_b = open + "R15NETINT:ef{bb/0=02000000;}" + close;
    const auto forgeries = [&](bool untouched) {
        return std::vector<Case>{
            {"records differ only in a 0x1f byte", text("xsetparam(a,1=\"A\x1f" "B\");"), text("xsetparam(a,1=\"AB\");"), false, untouched},
            {"records differ only in 0x1e against 0x1f", text("p=\"A\x1e" "B\";"), text("p=\"A\x1f" "B\";"), false, untouched},
            {"an ef{} text read differs only in a 0x1e byte", text("ef{aa/5=\"X\x1e\";}"), text("ef{aa/5=\"X\";}"), false, untouched},
            {"script text spelling two marked calls, reordered", text(forged_b + forged_a), text(forged_a + forged_b), false, untouched},
            {"records differ only in a 0x1d byte", text("p=\"A\x1d" "1B\";"), text("p=\"A\x1e" "B\";"), false, untouched},
            {"control: a plain byte differs", text("p=\"AB\";"), text("p=\"AC\";"), false, untouched},
            {"control: the same record holding mark bytes", text(forged_a + "\x1d"), text(forged_a + "\x1d"), true, untouched},
        };
    };

    if (pure_order_active()) {
        std::printf("FAIL the selftest must start with no pure class assumed\n");
        ++failures;
    } else if (table_has_proven_entry()) {
        std::printf("note: the pure-call table has a proven entry, so there is no empty-table regime to check\n");
    } else {
        for (const Case& c : forgeries(true)) check("empty table", c);
    }

    g_assumed_pure.insert(kPureCalls[0].typehash);
    const PureCall& netint = kPureCalls[0];
    const PureCall probe{"R15NETPROBE", 1, "selftest", "selftest"};
    const auto pure = [](const PureCall& c, std::string_view inputs) {
        RecordText r;
        log_pure_call(r, c, "ef{" + std::string(inputs) + "}");
        return std::string(r);
    };
    const std::string p1 = pure(netint, "aa/0=01000000;"), p2 = pure(netint, "bb/0=02000000;"), p3 = pure(netint, "cc/0=03000000;");
    const std::string p2_value = pure(netint, "bb/0=07000000;");
    const std::string set = text("xsetparam(a,1=05,s=0);"), call = text("xcall(a,s=0,g=1,0);");
    const std::string q1 = text("ef{aa/0=01000000;}"), q2 = text("ef{bb/0=02000000;}");
    // the refill mask puts a `?` over each character stock's own rerun disagrees on
    const auto masked = [](std::string s, std::size_t at) {
        s[at] = '?';
        return s;
    };
    const std::string no_ef = masked(p1, p1.find("ef{")), no_brace = masked(p1, p1.size() - 2);
    const std::string no_class = open + "ef{aa/0=01000000;}" + close;
    const std::string between_closes = close + "R15NETINT:ef{aa/0=01000000;}" + close;
    std::vector<Case> cases = {
        {"pure reads reordered", p1 + p2 + p3 + "ret=0;", p3 + p1 + p2 + "ret=0;", true},
        {"pure reads reordered on both sides of an impure call", p1 + p2 + call + p3 + p1, p2 + p1 + call + p1 + p3, true},
        {"pure read repeated the same number of times", p1 + p1 + p2, p1 + p2 + p1, true},
        {"two classes' reads reordered", pure(netint, "aa/0=01;") + pure(probe, "bb/0=02;"), pure(probe, "bb/0=02;") + pure(netint, "aa/0=01;"), true},
        {"two classes swap the values they read", pure(netint, "aa/0=01;") + pure(probe, "aa/0=02;"), pure(netint, "aa/0=02;") + pure(probe, "aa/0=01;"), false},
        {"impure calls reordered", p1 + set + call, p1 + call + set, false},
        {"impure calls reordered, pure runs alike", p1 + p2 + set + call + p3, p2 + p1 + call + set + p3, false},
        {"pure read moved across an impure call", p1 + set + p2, p1 + p2 + set, false},
        {"pure read with a different value", p1 + p2 + p3, p3 + p1 + p2_value, false},
        {"pure read missing", p1 + p2 + p3, p3 + p1, false},
        {"pure read extra", p1 + p2, p2 + p1 + p1, false},
        {"pure read repeated a different number of times", p1 + p1 + p2, p1 + p2 + p2, false},
        {"reads not proven pure reordered", q1 + q2, q2 + q1, false},
        {"pure reads reordered beside script text holding mark bytes", p1 + p2 + text("xsetparam(a,1=\"A\x1f" "B\");"), p2 + p1 + text("xsetparam(a,1=\"AB\");"), false},
        {"pure reads reordered among script text spelling marked calls", p1 + text(forged_b) + p2 + text(forged_a), p2 + text(forged_a) + p1 + text(forged_b), false},
        {"a masked ef{ keeps call order", no_ef + p2, p2 + no_ef, false, true},
        {"a masked closing } keeps call order", no_brace + p2, p2 + no_brace, false, true},
        {"a marked call without its class keeps call order", no_class + p2, p2 + no_class, false, true},
        {"a call between two closing marks keeps call order", between_closes + between_closes + p2, p2 + between_closes + between_closes, false, true},
        {"a stray closing mark keeps call order", p1 + p2 + close, p2 + p1 + close, false, true},
    };
    if (cases[0].stock == cases[0].ours) {
        std::printf("FAIL the reordered case is the same record before sorting\n");
        ++failures;
    }
    for (Case& c : forgeries(false)) cases.push_back(std::move(c));
    for (const Case& c : cases) check("R15NETINT assumed pure", c);
    g_assumed_pure.clear();
    std::printf(failures ? "PURE-ORDER FAIL: %d case(s)\n" : "PURE-ORDER PASS: %d failure(s)\n", failures);
    return failures ? 1 : 0;
}

void set_long_run(std::size_t frames, bool speed) {
    g_long_frames = frames;
    g_measure_speed = speed;
}

bool set_harness_mutant(const std::string& name) {
    if (name == "short_rebind_block") g_short_rebind_block = true;
    else if (name == "short_node_block") g_short_node_block = true;
    else if (name == "pure_unwired") g_pure_unwired = true;
    else if (name == "cut_early") g_callbacks_per_call = 500;
    else if (name == "lost_loop_counters") g_lost_loop_counters = true;
    else return false;
    return true;
}

bool rebuilt_differentials(const fs::path& corpus, const es::NodeCatalog& catalog, const fs::path& catalog_dir, const fs::path& work,
                           const std::vector<u64>& assets, const LiftedRebuild& rebuild, const RebuiltVerdict& verdict,
                           std::string& why, void (*plant_flow)(es::FlowFacts&)) {
    const auto toolset = es::find_script_toolset();
    if (!toolset.ok()) {
        why = toolset.diagnostics().front().message;
        return false;
    }
    const es::SchemaTable schema = load_schema(catalog_dir);
    const std::map<u64, fs::path> containers = index_containers(corpus / "StreamingScriptWin10");
    for (const u64 asset : assets) {
        const auto c = containers.find(asset);
        if (c == containers.end()) {
            verdict(asset, "no container ships", "", 0);
            continue;
        }
        es::StockGraphLift lift = es::lift_stock_graph(read_bytes(c->second), asset, catalog, false, true, plant_flow);
        if (!lift.flow_applied) {
            verdict(asset, "lift: " + lift.reason, "", 0);
            continue;
        }
        const OracleLift subject{std::move(lift.lifted), std::move(lift.applied), {}};
        const Outcome o = run_script(toolset.value(), schema, asset, c->second, {}, work, nullptr, false, false, &rebuild, &subject);
        verdict(asset, o.status, o.first_difference, o.nodes_compared);
    }
    return true;
}

// mod_load --literals <corpus-dir> <recon-dir> <catalog-dir> <work-dir> [--all] [--status <tsv>] [--expect <tsv>]
// --status writes the per-script round-trip table; --expect fails the run unless the scripts identical now are
// exactly the ones that table lists as identical.
int run_literal_differential(int argc, char** argv) {
    if (argc < 6) {
        std::printf("usage: mod_load --literals <corpus-dir> <recon-dir> <catalog-dir> <work-dir> [--all] "
                    "[--status <tsv>] [--expect <tsv>]\n");
        return 2;
    }
    bool all = false;
    fs::path status_path, expect_path;
    for (int i = 6; i < argc; ++i) {
        if (std::strcmp(argv[i], "--all") == 0) {
            all = true;
        } else if (std::strcmp(argv[i], "--status") == 0 && i + 1 < argc) {
            status_path = argv[++i];
        } else if (std::strcmp(argv[i], "--expect") == 0 && i + 1 < argc) {
            expect_path = argv[++i];
        } else {
            std::printf("unknown or incomplete option: %s\n", argv[i]);
            return 2;
        }
    }
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    SetUnhandledExceptionFilter([](EXCEPTION_POINTERS* e) -> LONG {
        HMODULE mod = nullptr;
        char path[MAX_PATH] = "?";
        const auto at = reinterpret_cast<const char*>(e->ExceptionRecord->ExceptionAddress);
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, at, &mod)) {
            GetModuleFileNameA(mod, path, MAX_PATH);
        }
        std::fprintf(stderr, "\nUNHANDLED 0x%08lx at %s+0x%llx, access 0x%llx\n", e->ExceptionRecord->ExceptionCode, path,
                     static_cast<unsigned long long>(at - reinterpret_cast<const char*>(mod)),
                     static_cast<unsigned long long>(e->ExceptionRecord->NumberParameters > 1 ? e->ExceptionRecord->ExceptionInformation[1] : 0));
        return EXCEPTION_CONTINUE_SEARCH;
    });
    const fs::path corpus = argv[2], recon = argv[3], catalog = argv[4], work = argv[5];
    fs::create_directories(work);
    const auto toolset = es::find_script_toolset();
    if (!toolset.ok()) { std::printf("%s\n", toolset.diagnostics().front().message.c_str()); return 1; }
    const es::SchemaTable schema = load_schema(catalog);
    const std::map<u64, fs::path> containers = index_containers(corpus / "StreamingScriptWin10");
    std::set<u64> assets;
    std::string why;
    if (all) {
        for (const auto& kv : containers) assets.insert(kv.first);
    } else if (!gamemode_assets(corpus, assets, why)) {
        std::printf("REFUSED: %s\n", why.c_str());
        return 1;
    }
    std::printf("toolset MSVC %s; schema %zu types; %zu scripts in the %s set\n", toolset.value().version.c_str(),
                schema.size(), assets.size(), all ? "full" : "gamemode");

    std::map<std::string, std::size_t> refusals;
    std::map<u64, RoundTripRow> status_rows;
    std::size_t equal = 0, differs = 0, before = 0, gaps = 0, nodes = 0, faults = 0, lits = 0, reads = 0, writes = 0, vars = 0, masked = 0;
    std::vector<std::string> failures;
    std::optional<u64> gate_subject, link_subject;
    std::optional<u64> literal_subject, read_subject, flow_subject, expression_subject, function_subject, param_subject,
        branch_subject, lane_subject, delay_subject, call_subject, retarget_subject, inlined_subject, drop_call_subject,
        loop_subject, switch_subject, order_subject;
    std::set<std::string> loop_baseline, switch_baseline;   // what already differed on those subjects
    std::size_t data_edges = 0, expression_nodes = 0;
    std::size_t flow_nodes = 0, functions = 0;
    char only[32] = {};
    GetEnvironmentVariableA("MODLOAD_ONLY", only, sizeof(only));
    for (const u64 asset : assets) {
        if (only[0] && hex(asset) != only) continue;
        const auto c = containers.find(asset);
        if (c == containers.end()) {
            ++refusals["no container ships"];
            status_rows[asset] = {0, "refused", "no container ships"};
            continue;
        }
        std::fprintf(stderr, "%s\n", hex(asset).c_str());
        const Outcome o = run_script(toolset.value(), schema, asset, c->second, recon, work);
        std::fprintf(stderr, "\n= %s %s\n", hex(asset).c_str(), o.status.c_str());
        RoundTripRow& row = status_rows[asset];
        row.graph_nodes = o.graph_nodes;
        record_outcome(row.script, row.script_detail, o);
        if (o.status == "equal" || o.status == "differs") {
            if (!loop_subject && o.loops_identical) loop_subject = asset, loop_baseline = o.differing;
            if (!switch_subject && o.switches_identical) switch_subject = asset, switch_baseline = o.differing;
            before += o.no_s2_channels;
            gaps += o.defaults_gap;
            nodes += o.nodes_compared;
            faults += o.stock_faults;
            masked += o.masked_chars;
            lits += o.literals; reads += o.var_reads; writes += o.var_writes; vars += o.variables;
            flow_nodes += o.flow_nodes;
            data_edges += o.data_edges;
            expression_nodes += o.expression_nodes;
            functions += o.functions;
        }
        if (o.status == "equal") {
            ++equal;
            if (!literal_subject && o.literals > 0) literal_subject = asset;
            if (!gate_subject && o.gated_listeners > 0) gate_subject = asset;
            if (!link_subject && o.swappable_links) link_subject = asset;
            if (!order_subject && o.swappable_accessors) order_subject = asset;
            if (!read_subject && o.var_reads > 0) read_subject = asset;
            if (!flow_subject && o.flow_nodes > 0) flow_subject = asset;
            if (!branch_subject && o.expression_branches > 0) branch_subject = asset;
            if (!delay_subject && o.delayed_binds > 0) delay_subject = asset;
            if (!lane_subject && o.swappable_lanes) lane_subject = asset;
            if (!expression_subject && o.data_edges > 0) expression_subject = asset;
            if (!function_subject && o.functions > 0) function_subject = asset;
            if (!param_subject && o.function_params >= 2) param_subject = asset;
            if (!call_subject && o.call_args > 0) call_subject = asset;
            if (!drop_call_subject && o.calls > 0) drop_call_subject = asset;
            if (!retarget_subject && o.retargetable_calls > 0) retarget_subject = asset;
            if (!inlined_subject && o.inlined_branches > 0) inlined_subject = asset;
        } else if (o.status == "differs") {
            ++differs;
            failures.push_back(hex(asset) + ": " + o.first_difference);
        } else {
            ++refusals[o.status];
        }
        if (o.defaults_gap) std::printf("  lift gap: defaults  %s (stock allocate_graph sets a default the lift does not carry)\n", hex(asset).c_str());
        if (o.set_export_gap) std::printf("  set-export gap %s: stock's script_set_variable does not store the pattern, ours does (reported, not compared)\n", hex(asset).c_str());
    }

    // Variable writes, from the whole corpus: the first kWriterScripts scripts with a comparable
    // set-variable node, each compared on its writer bodies alone.
    constexpr std::size_t kWriterScripts = 16;
    std::size_t w_equal = 0, w_differs = 0, w_writes = 0, w_nodes = 0, w_vars = 0;
    std::optional<u64> write_subject;
    std::vector<std::string> w_failures, w_set_gaps;
    for (const auto& [asset, container] : containers) {
        if (w_equal + w_differs == kWriterScripts) break;
        const Outcome o = run_script(toolset.value(), schema, asset, container, recon, work, nullptr, true);
        if (o.set_export_gap) w_set_gaps.push_back(hex(asset));
        if (o.status != "equal" && o.status != "differs") continue;
        w_writes += o.var_writes;
        w_nodes += o.nodes_compared;
        w_vars += o.variables;
        std::fprintf(stderr, "\n= writers %s %s\n", hex(asset).c_str(), o.status.c_str());
        if (o.status == "equal") {
            ++w_equal;
            if (!write_subject && o.const_writes > 0) write_subject = asset;
        } else {
            ++w_differs;
            w_failures.push_back(hex(asset) + ": " + o.first_difference);
        }
    }

    // Operator roots, from the whole corpus: every script with a lifted root whose inputs all emit,
    // compared on the nodes those roots feed.
    std::size_t op_equal = 0, op_differs = 0, op_roots = 0, op_nodes = 0, op_faults = 0, op_whole = 0, op_upstream = 0;
    std::size_t op_input_nodes = 0;
    std::optional<u64> operator_subject, vector_subject, input_select_subject, text_select_subject, compare_subject;
    std::vector<std::string> op_failures;
    std::map<std::string, std::size_t> op_refusals;
    for (const auto& [asset, container] : containers) {
        const Outcome o = run_script(toolset.value(), schema, asset, container, recon, work, nullptr, false, true);
        if (const auto row = status_rows.find(asset); row != status_rows.end()) {
            record_outcome(row->second.operators, row->second.operator_detail, o);
            if (row->second.operators == "refused") row->second.operators = "not_probed";
        }
        if (o.status != "equal" && o.status != "differs") {
            ++op_refusals[o.status.substr(0, 90)];
            continue;
        }
        std::fprintf(stderr, "\n= operators %s %s (engine-input operators kept %zu of %zu, consumers compared on them %zu)\n",
                     hex(asset).c_str(), o.status.c_str(), o.input_roots_kept, o.input_roots_total, o.input_nodes_compared);
        op_roots += o.operator_roots;
        op_nodes += o.nodes_compared;
        op_whole += o.whole_records_equal;
        op_input_nodes += o.input_nodes_compared;
        op_upstream += o.upstream_gaps;
        op_faults += o.stock_faults;
        if (o.status == "equal") {
            ++op_equal;
            // an ablation subject whose records match whole, so a changed operator cannot pass as an upstream gap
            const bool clean = o.whole_records_equal == o.nodes_compared - o.input_nodes_compared && o.upstream_gaps == 0;
            if (!operator_subject && clean) operator_subject = asset;
            if (!vector_subject && clean && o.swappable_components) vector_subject = asset;
            if (!input_select_subject && o.input_nodes_compared > 0 && o.swappable_input_selects) input_select_subject = asset;
            if (!text_select_subject && o.swappable_text_selects) text_select_subject = asset;
            if (!compare_subject && o.swappable_compares) compare_subject = asset;
        } else {
            ++op_differs;
            op_failures.push_back(hex(asset) + ": " + o.first_difference);
        }
    }

    std::size_t caught = 0;
    const std::pair<const char*, std::pair<std::optional<u64>, void (*)(es::ScriptGraph&)>> ablations[] = {
        {"one operator result inverted", {operator_subject, &invert_one_operator_result}},
        {"two vector components swapped", {vector_subject, &swap_two_vector_components}},
        {"two select arms of an engine-input operator swapped", {input_select_subject, &swap_input_select_arms}},
        {"two texts of a text select swapped", {text_select_subject, &swap_text_select_arms}},
        {"one compare swapped for its boundary neighbour", {compare_subject, &swap_one_compare}},
        {"one literal changed", {literal_subject, &change_one_literal}},
        {"two vector literal lanes swapped", {lane_subject, &swap_two_literal_lanes}},
        {"one variable read dropped", {read_subject, &drop_one_variable_read}},
        {"one flow exit misrouted", {flow_subject, &misroute_one_flow_exit}},
        {"one expression branch inverted", {branch_subject, &invert_one_expression_branch}},
        {"one Bind node's delayed-init yield dropped", {delay_subject, &drop_one_bind_delay}},
        {"one expression input changed", {expression_subject, &change_one_expression_input}},
        {"two accessors of one node evaluated in swapped order", {order_subject, &swap_two_accessors}},
        {"one function limit raised", {function_subject, &raise_one_function_limit}},
        {"two function parameters swapped", {param_subject, &swap_two_function_params}},
        {"one call dropped", {drop_call_subject, &drop_one_call}},
        {"one call argument changed", {call_subject, &change_one_call_argument}},
        {"one call sent to another function", {retarget_subject, &retarget_one_call}},
        {"one inlined branch inverted", {inlined_subject, &invert_one_inlined_branch}},
        {"one variable write changed", {write_subject, &change_one_variable_write}},
        {"one listener gate dropped", {gate_subject, &drop_one_listener_gate}},
        {"one loop exit sent into its body", {loop_subject, &misroute_one_loop_exit}},
        {"two switch case pins swapped", {switch_subject, &swap_two_switch_pins}},
        {"two execution links swapped", {gate_subject ? gate_subject : link_subject, &swap_two_exec_links}}};
    std::size_t ablation_count = sizeof(ablations) / sizeof(ablations[0]);
    for (const auto& [label, subject_fn] : ablations) {
        const auto& [subject, fn] = subject_fn;
        // A gated listener reaches the identical set only once a script carrying one round-trips.
        if (!subject && fn == &drop_one_listener_gate) {
            std::printf("  ablation %s: not applicable, no identical script has a gated listener\n", label);
            --ablation_count;
            continue;
        }
        // Likewise a call passing a constant, or two parameterless functions to swap between.
        if (!subject && (fn == &change_one_call_argument || fn == &retarget_one_call)) {
            std::printf("  ablation %s: not applicable, no identical script has such a call\n", label);
            --ablation_count;
            continue;
        }
        if (!subject) { std::printf("  ablation %s: **NO SUBJECT**\n", label); continue; }
        const bool writers = fn == &change_one_variable_write;
        const bool operators = fn == &invert_one_operator_result || fn == &swap_two_vector_components ||
                               fn == &swap_input_select_arms || fn == &swap_text_select_arms || fn == &swap_one_compare;
        const Outcome o =
            run_script(toolset.value(), schema, *subject, containers.at(*subject), recon, work, fn, writers, operators);
        // On a subject that already differed elsewhere, only a record that was identical going red counts.
        const std::set<std::string>* baseline = fn == &misroute_one_loop_exit ? &loop_baseline
                                              : fn == &swap_two_switch_pins  ? &switch_baseline
                                                                             : nullptr;
        const bool red = o.status == "differs" &&
                         (baseline == nullptr || std::any_of(o.differing.begin(), o.differing.end(), [&](const std::string& d) {
                             return !baseline->count(d);
                         }));
        caught += red;
        std::string shown = red ? o.first_difference.substr(0, 160) : o.status;
        if (red && baseline != nullptr) {
            for (const std::string& d : o.differing) {
                if (!baseline->count(d)) { shown = d + ", identical before the ablation"; break; }
            }
        }
        std::printf("  ablation on %s, %s: %s (%s)\n", hex(*subject).c_str(), label, red ? "CAUGHT" : "**MISSED**",
                    shown.c_str());
    }

    std::printf("\nscripts in set                    %zu\n", assets.size());
    std::printf("generable before S2+S3            0 (S2 report: nothing reached the compare)\n");
    (void)before;
    std::printf("generable now and compared        %zu\n", equal + differs);
    std::printf("  identical on every probe        %zu\n", equal);
    std::printf("  differing                       %zu\n", differs);
    for (const std::string& f : failures) std::printf("    DIFF %s\n", f.c_str());
    std::printf("  of which lift gap: defaults     %zu (reported, not a verdict)\n", gaps);
    std::printf("exercised: %zu literals, %zu variable reads, %zu variable writes, %zu variables, %zu flow intrinsic nodes, %zu node bodies x3 scenarios (%zu stock bodies faulted, skipped)\n",
                lits, reads, writes, vars, flow_nodes, nodes, faults);
    std::printf("exercised (S4): %zu data edges, %zu expression nodes\n", data_edges, expression_nodes);
    std::printf("variable writes (writer probe, set-variable bodies alone): %zu scripts compared | identical %zu | differing %zu | %zu writes in %zu nodes, %zu variables\n",
                w_equal + w_differs, w_equal, w_differs, w_writes, w_nodes, w_vars);
    for (const std::string& f : w_failures) std::printf("    DIFF %s\n", f.c_str());
    for (const std::string& a : w_set_gaps) {
        std::printf("    set-export gap %s: stock's script_set_variable leaves a written variable at its default, so the writer bodies would start from different states (reported, not compared)\n", a.c_str());
    }
    std::printf("operator probe (S4, lifted operator roots, the nodes they feed alone): %zu scripts compared | identical %zu | "
                "differing %zu | %zu operator roots into %zu nodes x4 scenarios (%zu of them compared on the engine inputs "
                "an operator computes; %zu stock bodies faulted, skipped); "
                "whole node records also identical: %zu of %zu; upstream gaps (an upstream expression node fed differently, "
                "reported, not a verdict): %zu nodes\n",
                op_equal + op_differs, op_equal, op_differs, op_roots, op_nodes, op_input_nodes, op_faults, op_whole,
                op_nodes - op_input_nodes, op_upstream);
    for (const std::string& f : op_failures) std::printf("    DIFF %s\n", f.c_str());
    {
        std::vector<std::pair<std::size_t, std::string>> by_count;
        for (const auto& [k, v] : op_refusals) by_count.push_back({v, k});
        std::sort(by_count.rbegin(), by_count.rend());
        for (std::size_t i = 0; i < by_count.size() && i < 8; ++i) {
            std::printf("    not probed %4zu  %s\n", by_count[i].first, by_count[i].second.c_str());
        }
    }
    std::printf("script functions exercised: %zu (tables, parameter block, 5 calls, rebind, manual update, update group, shutdown)\n", functions);
    std::printf("stock bytes that follow the stack fill, left out of the compare: %zu characters\n", masked);
    std::printf("not generable, by first refusal:\n");
    std::vector<std::pair<std::size_t, std::string>> sorted;
    for (const auto& [k, v] : refusals) sorted.push_back({v, k});
    std::sort(sorted.rbegin(), sorted.rend());
    for (const auto& [v, k] : sorted) std::printf("  %4zu  %s\n", v, k.c_str());
    for (const auto& [code, msg] : g_example) std::printf("  e.g. %s: %s\n", code.c_str(), msg.c_str());
    std::printf("ablations caught                  %zu / %zu\n", caught, ablation_count);

    // The published proven set must match this run exactly: a script dropping out is a regression, and a
    // script newly identical means the published table is stale (SV4 and SV5 read it).
    bool proven_set_matches = true;
    if (!expect_path.empty()) {
        const auto proven = read_proven_set(expect_path);
        if (!proven) {
            std::printf("proven set: **%s missing or malformed**\n", expect_path.string().c_str());
            proven_set_matches = false;
        } else {
            std::size_t lost = 0, gained = 0;
            for (const u64 asset : *proven) {
                const auto row = status_rows.find(asset);
                if (row == status_rows.end() || row->second.script != "identical") {
                    ++lost;
                    std::printf("    NO LONGER IDENTICAL %s (%s)\n", hex(asset).c_str(),
                                row == status_rows.end() ? "not in this run's set" : row->second.script_detail.c_str());
                }
            }
            for (const auto& [asset, r] : status_rows) {
                if (r.script == "identical" && !proven->contains(asset)) {
                    ++gained;
                    std::printf("    NEWLY IDENTICAL %s (not in the published table: regenerate it with --status)\n",
                                hex(asset).c_str());
                }
            }
            proven_set_matches = lost == 0 && gained == 0;
            std::printf("proven set (%s): %zu published, %zu identical now, %zu lost, %zu unpublished: %s\n",
                        expect_path.string().c_str(), proven->size(), equal, lost, gained,
                        proven_set_matches ? "MATCHES" : "**MISMATCH**");
        }
    }
    if (!status_path.empty()) {
        write_roundtrip_status(status_path, status_rows, equal);
        std::printf("round-trip status: %zu scripts, %zu identical -> %s\n", status_rows.size(), equal,
                    status_path.string().c_str());
    }

    const bool pass = differs == 0 && caught == ablation_count && equal > 0 && w_differs == 0 && w_equal > 0 &&
                      op_differs == 0 && op_equal > 0 && proven_set_matches;
    std::printf("\n%s\n", pass ? "S2+S3+S4 DIFFERENTIAL = 0" : "S2+S3+S4 DIFFERENTIAL FAILED");
    return pass ? 0 : 1;
}

// ---- SV2: graphs authored through the editor's edit API, run against hand-written expectations ----
//
// Each graph is built edit by edit exactly as the Graph panel builds it, lowered and generated by the
// product path (es::generate), built, loaded, and driven on the CPU against the fake engine above:
// variables set through the bound setter, On Start, execute_graph ticks and events through the bound
// event handler. What the module did (variables read back, ports pushed) is compared with values
// written by hand from the graph's meaning. Each ablation changes one wire, one operator, one write
// target or one exit through the same edit API and must be caught.

namespace {

struct Authoring {
    const es::NodeCatalog& cat;
    es::AuthoredGraph g;
    std::string failure;

    void apply(es::Edit e, const std::string& what) {
        if (!failure.empty()) return;
        if (!e.graph) {
            failure = what + ": " + e.refusal;
            return;
        }
        g = std::move(*e.graph);
    }
    u32 add(std::string_view type) {
        const u32 id = g.next_id();
        apply(es::add_node(g, cat, type, 0, 0), "add " + std::string(type));
        return id;
    }
    u32 variable_node(std::string_view type, std::string_view var) {
        const u32 id = add(type);
        apply(es::set_node_variable(g, cat, id, var), "bind " + std::string(var));
        return id;
    }
    void variable(std::string_view name, es::VarKind kind) { apply(es::add_variable(g, name, kind), "variable " + std::string(name)); }
    void exec(u32 from, u32 exit, u32 to) { apply(es::connect_exec(g, cat, from, exit, to), "exec"); }
    void wire(u32 from, std::string_view out, u32 to, std::string_view in) {
        apply(es::connect_data(g, cat, from, out, to, in), "wire into " + std::string(in));
    }
    void literal(u32 node, std::string_view port, es::Literal value) {
        apply(es::set_literal(g, cat, node, port, std::move(value)), "literal " + std::string(port));
    }
};

es::Literal real_literal(float f) { return {es::PinType::Real, std::bit_cast<u32>(f), {}}; }
es::Literal int_literal(int i) { return {es::PinType::Int, static_cast<u32>(i), {}}; }
es::Literal bool_literal(bool b) { return {es::PinType::Bool, b ? 1u : 0u, {}}; }
es::Literal event_literal(u64 h) { return {es::PinType::Symbol, h, {}}; }

// One authored module, loaded and bound, with one live graph.
class AuthoredModule {
public:
    ~AuthoredModule() {
        free_blocks();
        if (h_) FreeLibrary(h_);
    }

    bool open(const es::MsvcToolset& toolset, const es::AuthoredGraph& g, const es::NodeCatalog& cat,
              const std::string& name, const fs::path& work, std::string& why) {
        const echo::model::Document doc{};
        const auto gen = es::generate(g, cat, doc, name);
        if (!gen.ok()) {
            for (const auto& d : gen.diagnostics()) why += d.code + ": " + d.message + " ";
            return false;
        }
        const auto lowered = es::lower(g, cat, doc, name);
        vars_ = probes_for(lowered.value());
        const auto key = echo::keys::map_scoped("sv2_authored", name);
        const auto built = es::build_script_dll(toolset, gen.value().cpp, key.value(), work / name);
        if (!built.ok()) {
            why = "build: " + built.diagnostics().front().message.substr(0, 400);
            return false;
        }
        pe_clean_ = es::pe_validate(read_bytes(built.value().dll), name).ok();
        const auto meta = es::ScriptModule::open(package(built.value().dll, built.value().pdb), name);
        if (!meta.ok()) {
            why = "the built module does not read back";
            return false;
        }
        symbols_ = meta.value().symbols();
        h_ = LoadLibraryExW(built.value().dll.wstring().c_str(), nullptr, DONT_RESOLVE_DLL_REFERENCES);
        const auto setup = h_ ? reinterpret_cast<SetupFn>(GetProcAddress(h_, "setup_bindings")) : nullptr;
        b_.slot[0] = reinterpret_cast<void*>(&fake_lookup);
        b_.slot[1] = reinterpret_cast<void*>(&fake_exprlookup);
        b_.slot[2] = reinterpret_cast<void*>(&fake_bind);
        b_.slot[3] = reinterpret_cast<void*>(&fake_bind_expression);
        b_.slot[12] = reinterpret_cast<void*>(&record_log);
        b_.slot[52] = reinterpret_cast<void*>(&fake_log);
        b_.slot[53] = reinterpret_cast<void*>(&fake_log);
        if (setup == nullptr || !guarded_setup(setup, &b_)) {
            why = "setup_bindings did not run";
            return false;
        }
        g_threads_now = 0;
        graph_ = Graph{};
        graph_.name = "sv2";
        graph_.alloc = reinterpret_cast<void*>(&fake_alloc);
        graph_.nodesize = 256;
        graph_.gametime = 1000;
        if (!call(4)) {
            why = "init_allocate faulted";
            return false;
        }
        g_log.clear();
        return true;
    }

    bool pe_clean() const noexcept { return pe_clean_; }

    void set(const std::string& var, const void* bytes) {
        const VarProbe* v = probe(var);
        bool changed = false;
        u8 buf[80]{};
        std::memcpy(buf, bytes, v->kind->size);
        reinterpret_cast<SetFn>(b_.slot[16])(&graph_, static_cast<i64>(v->name_hash), static_cast<i64>(v->kind->typehash),
                                             buf, &changed, 0);
    }
    template <class T> T get(const std::string& var) {
        const VarProbe* v = probe(var);
        u8 buf[80]{};
        reinterpret_cast<GetFn>(b_.slot[15])(&graph_, static_cast<i64>(v->name_hash), static_cast<i64>(v->kind->typehash), buf);
        T out{};
        std::memcpy(&out, buf, sizeof(T) < v->kind->size ? sizeof(T) : v->kind->size);
        return out;
    }

    // One node body run again as the engine resumes a node that asked to wait (nodestate 1): the fake
    // engine's node functions finish on first entry, where a Delay pushes nothing.
    bool resume(u32 node) {
        const auto sym = symbols_.find(execute_name(node));
        if (sym == symbols_.end()) return false;
        const auto fn = reinterpret_cast<ExecFn>(reinterpret_cast<char*>(h_) + sym->second);
        ParamBlock nodebuffer(kPage);
        Thread& t = static_cast<Thread*>(graph_.threads)[0];
        const Thread saved = t;
        t.graph = &graph_;
        t.currentnode = node;
        t.nodestate = 1;
        t.needsdelayinit = false;
        t.nodebuffer = nodebuffer.data();
        i64 ret = 0;
        const bool ran = guarded_exec(fn, &t, &ret);
        t = saved;
        return ran;
    }

    // The entries, then execute_graph a few times: the fake engine's nodes all finish at once.
    bool autorun() { return call(7) && ticks(); }
    bool event(u64 name) {
        u8 ev[56]{};
        std::memcpy(ev, &name, 8);
        const u64 component = 0x1234;
        std::memcpy(ev + 40, &component, 8);
        return b_.slot[49] && guarded_event(reinterpret_cast<void (*)(Graph*, void*)>(b_.slot[49]), &graph_, ev) && ticks();
    }

private:
    bool call(int slot) { return b_.slot[slot] && guarded_graph(reinterpret_cast<GraphFn>(b_.slot[slot]), &graph_); }
    bool ticks() {
        for (int i = 0; i < 4; ++i) {
            graph_.gametime += 100;
            if (!call(11)) return false;
        }
        return true;
    }
    const VarProbe* probe(const std::string& authored) const {
        for (const VarProbe& v : vars_) {
            if (v.name.rfind(authored + "_", 0) == 0 && v.name.find('_', authored.size() + 1) == std::string::npos) return &v;
        }
        std::fprintf(stderr, "no variable %s in the module\n", authored.c_str());
        std::abort();
    }

    HMODULE h_{};
    Bindings b_{};
    Graph graph_{};
    std::unordered_map<std::string, u32> symbols_;
    std::vector<VarProbe> vars_;
    bool pe_clean_{};
};

std::string real_text(float f) {
    char b[32];
    std::snprintf(b, sizeof b, "%g", static_cast<double>(f));
    return b;
}

// The value the module last pushed into a Bind port named `port`, as the fake setter logged it.
std::string pushed(const std::string& port) {
    const std::string key = port + "=";
    const std::size_t at = g_log.rfind(key);
    if (at == std::string::npos) return "(none)";
    return g_log.substr(at + key.size(), g_log.find(';', at) - at - key.size());
}

enum class Variant { Stock, WrongOperator, SwappedInputs, WrongTarget, SwappedExits, WrongEvent };

// Case A, "team score >= N -> end round": a goal event adds one to `score`; when score >= target the
// graph sends the round-over event, whose own listener sets `ended`.
es::AuthoredGraph score_graph(const es::NodeCatalog& cat, u64 goal, u64 round_over, Variant v, std::string& failure) {
    Authoring a{cat, {}, {}};
    a.variable("score", es::VarKind::Int);
    a.variable("target", es::VarKind::Int);
    a.variable("ended", es::VarKind::Bool);
    const u32 on_goal = a.add("OnEvent");
    a.literal(on_goal, "event", event_literal(goal));
    const u32 set_score = a.variable_node("SetVariable", v == Variant::WrongTarget ? "target" : "score");
    const u32 add = a.add("AddIntegers");
    a.wire(a.variable_node("GetVariable", "score"), "value", add, "a");
    a.literal(add, "b", int_literal(1));
    a.wire(add, "result", set_score, "value");
    a.exec(on_goal, 0, set_score);
    const u32 branch = a.add("Branch");
    a.exec(set_score, 0, branch);
    const u32 compare = a.add(v == Variant::WrongOperator ? "GreaterInteger" : "GreaterOrEqualInteger");
    const u32 score = a.variable_node("GetVariable", "score");
    const u32 target = a.variable_node("GetVariable", "target");
    a.wire(v == Variant::SwappedInputs ? target : score, "value", compare, "a");
    a.wire(v == Variant::SwappedInputs ? score : target, "value", compare, "b");
    a.wire(compare, "result", branch, "condition");
    const u32 send = a.add("SendEvent");
    a.literal(send, "event", event_literal(round_over));
    a.exec(branch, 0, send);
    const u32 on_round_over = a.add("OnEvent");
    a.literal(on_round_over, "event", event_literal(round_over));
    const u32 set_ended = a.variable_node("SetVariable", "ended");
    a.literal(set_ended, "value", bool_literal(true));
    a.exec(on_round_over, 0, set_ended);
    failure = a.failure;
    return a.g;
}

// Case B, a timer: On Start -> Delay(time = wait * 2 - |-0.5|) -> done = true. Three operators deep.
es::AuthoredGraph timer_graph(const es::NodeCatalog& cat, Variant v, std::string& failure) {
    Authoring a{cat, {}, {}};
    a.variable("wait", es::VarKind::Real);
    a.variable("done", es::VarKind::Bool);
    const u32 start = a.add("OnStart");
    const u32 delay = a.add("DelayNode");
    a.exec(start, 0, delay);
    const u32 scale = a.add(v == Variant::WrongOperator ? "AddNumbers" : "MultiplyNumbers");
    a.wire(a.variable_node("GetVariable", "wait"), "value", scale, "a");
    a.literal(scale, "b", real_literal(2.0f));
    const u32 half = a.add("AbsNumber");
    a.literal(half, "value", real_literal(-0.5f));
    const u32 less = a.add("SubtractNumbers");
    a.wire(v == Variant::SwappedInputs ? half : scale, "result", less, "a");
    a.wire(v == Variant::SwappedInputs ? scale : half, "result", less, "b");
    a.wire(less, "result", delay, "time");
    const u32 set_done = a.variable_node("SetVariable", "done");
    a.literal(set_done, "value", bool_literal(true));
    a.exec(delay, 0, set_done);
    failure = a.failure;
    return a.g;
}

// Case C, an event-triggered write behind a flag: On Event -> Branch(armed) -> hits += 1 ->
// last = float(hits) * 0.5.
es::AuthoredGraph counter_graph(const es::NodeCatalog& cat, u64 hit, Variant v, std::string& failure) {
    Authoring a{cat, {}, {}};
    a.variable("armed", es::VarKind::Bool);
    a.variable("hits", es::VarKind::Int);
    a.variable("last", es::VarKind::Real);
    const u32 on_hit = a.add("OnEvent");
    a.literal(on_hit, "event", event_literal(hit));
    const u32 branch = a.add("Branch");
    a.exec(on_hit, 0, branch);
    a.wire(a.variable_node("GetVariable", "armed"), "value", branch, "condition");
    const u32 set_hits = a.variable_node("SetVariable", "hits");
    a.exec(branch, v == Variant::SwappedExits ? 1 : 0, set_hits);
    const u32 add = a.add("AddIntegers");
    a.wire(a.variable_node("GetVariable", "hits"), "value", add, "a");
    a.literal(add, "b", int_literal(1));
    a.wire(add, "result", set_hits, "value");
    const u32 set_last = a.variable_node("SetVariable", "last");
    a.exec(set_hits, 0, set_last);
    const u32 to_real = a.add("IntegerToNumber");
    a.wire(a.variable_node("GetVariable", "hits"), "value", to_real, "value");
    const u32 times = a.add("MultiplyNumbers");
    a.wire(to_real, "result", times, "a");
    a.literal(times, "b", real_literal(0.5f));
    a.wire(times, "result", set_last, "value");
    failure = a.failure;
    return a.g;
}

// Case D, SV3's launch graph (tests/l1_maps_main.cpp sv3, the same edits): On Start -> end_after = 120 ->
// Debug Print ARMED -> Delay(time <- end_after) -> Debug Print FORCE-END -> Send Event Global(end_round).
es::AuthoredGraph end_round_graph(const es::NodeCatalog& cat, u64 end_round, u64 other, Variant v, std::string& failure) {
    Authoring a{cat, {}, {}};
    a.variable("end_after", es::VarKind::Real);
    a.variable("spare", es::VarKind::Real);
    const u32 start = a.add("OnStart");
    const u32 set = a.variable_node("SetVariable", v == Variant::WrongTarget ? "spare" : "end_after");
    a.literal(set, "value", real_literal(120.0f));
    a.exec(start, 0, set);
    const u32 armed = a.add("DebugPrintNode");
    a.literal(armed, "message", {es::PinType::FixedText, 0, "EMK2-SV3-ARMED"});
    a.exec(set, 0, armed);
    const u32 delay = a.add("DelayNode");
    a.wire(a.variable_node("GetVariable", "end_after"), "value", delay, "time");
    a.exec(armed, 0, delay);
    const u32 fired = a.add("DebugPrintNode");
    a.literal(fired, "message", {es::PinType::FixedText, 0, "EMK2-SV3-FORCE-END"});
    a.exec(delay, 0, fired);
    const u32 send = a.add("SendEventGlobalNode");
    a.literal(send, "name", event_literal(v == Variant::WrongEvent ? other : end_round));
    a.exec(fired, 0, send);
    failure = a.failure;
    return a.g;
}

// The pushes into the ports that carry the graph's meaning, in the order the module made them.
std::string pushes_of(const std::string& log) {
    static const std::string kPorts[] = {"message=", "time=", "name="};
    std::string out;
    for (std::size_t at = 0; at < log.size();) {
        const std::size_t end = log.find(';', at);
        const std::string item = log.substr(at, end == std::string::npos ? std::string::npos : end - at);
        for (const std::string& port : kPorts) {
            if (item.rfind(port, 0) == 0) out += item + ";";
        }
        if (end == std::string::npos) break;
        at = end + 1;
    }
    return out;
}

struct Observed {
    std::string text;
    bool ran{};
    bool pe_clean{};
};

Observed observe(const es::MsvcToolset& toolset, const es::NodeCatalog& cat, const fs::path& work, char which, Variant v,
                 u64 ev1, u64 ev2) {
    static int serial = 0;
    std::string failure;
    const es::AuthoredGraph g = which == 'A' ? score_graph(cat, ev1, ev2, v, failure)
                              : which == 'B' ? timer_graph(cat, v, failure)
                              : which == 'D' ? end_round_graph(cat, ev1, ev2, v, failure)
                                             : counter_graph(cat, ev1, v, failure);
    Observed o;
    if (!failure.empty()) {
        o.text = "EDIT REFUSED " + failure;
        return o;
    }
    const auto reread = es::parse_graph(es::serialize(g));
    if (!reread.has_value() || !(reread.value() == g)) {
        o.text = "SAVE/REOPEN CHANGED THE GRAPH";
        return o;
    }
    AuthoredModule m;
    std::string why;
    if (!m.open(toolset, g, cat, std::string("sv2_") + which + std::to_string(serial++), work, why)) {
        o.text = "NOT BUILT " + why;
        return o;
    }
    o.pe_clean = m.pe_clean();
    std::string& t = o.text;
    if (which == 'A') {
        const int zero = 0, three = 3;
        m.set("score", &zero);
        m.set("target", &three);
        for (int goal = 1; goal <= 4; ++goal) {
            if (!m.event(ev1)) return t += "FAULTED", o;
            t += "goal" + std::to_string(goal) + ":score=" + std::to_string(m.get<int>("score")) +
                 ",ended=" + std::to_string(m.get<u8>("ended")) + ";";
        }
    } else if (which == 'B') {
        const float wait = 1.25f;
        m.set("wait", &wait);
        const auto delay = std::find_if(g.nodes.begin(), g.nodes.end(), [](const es::GraphNode& n) { return n.type == "DelayNode"; });
        if (!m.autorun() || !m.resume(delay->id)) return t += "FAULTED", o;
        t += "time=" + pushed("time") + ",done=" + std::to_string(m.get<u8>("done")) + ";";
    } else if (which == 'D') {
        // Autorun enters every engine node once (one nodefunction call each, nothing pushed on first
        // entry); resuming each engine node in chain order shows what it hands the engine.
        if (!m.autorun()) return t += "FAULTED", o;
        std::size_t entered = 0;
        for (std::size_t at = g_log.find("nf;"); at != std::string::npos; at = g_log.find("nf;", at + 3)) ++entered;
        t += "entered=" + std::to_string(entered) + "|";
        for (const es::GraphNode& n : g.nodes) {
            if (n.type != "DebugPrintNode" && n.type != "DelayNode" && n.type != "SendEventGlobalNode") continue;
            g_log.clear();
            if (!m.resume(n.id)) return t += "FAULTED", o;
            t += pushes_of(g_log) + "|";
        }
        // The send was resumed last: its target ports must be the unset symbol, a broadcast.
        t += "actor=" + pushed("actor") + ",component=" + pushed("component") + ";end_after=" + real_text(m.get<float>("end_after")) + ";";
    } else {
        const u8 off = 0, on = 1;
        m.set("armed", &off);
        for (int hit = 1; hit <= 3; ++hit) {
            if (hit == 2) m.set("armed", &on);
            if (!m.event(ev1)) return t += "FAULTED", o;
            t += "hit" + std::to_string(hit) + ":hits=" + std::to_string(m.get<int>("hits")) + ",last=" +
                 real_text(m.get<float>("last")) + ";";
        }
    }
    o.ran = true;
    return o;
}

}  // namespace

int run_authored_check(int argc, char** argv) {
    if (argc < 5) {
        std::fprintf(stderr, "usage: mod_load --authored <catalog-dir> <exit-pins.tsv> <work-dir>\n");
        return 2;
    }
    const fs::path work = argv[4];
    const auto cat = es::NodeCatalog::load(argv[2], argv[3]);
    if (!cat.has_value()) {
        std::printf("%s\n", cat.diagnostics().front().message.c_str());
        return 1;
    }
    const auto toolset = es::find_script_toolset();
    if (!toolset.ok()) {
        std::printf("%s\n", toolset.diagnostics().front().message.c_str());
        return 1;
    }
    // Two stock event names: the most-listened one (the goal), and the most-sent other one (round over).
    u64 listened = 0, sent = 0;
    for (const auto& e : cat.value().events()) {
        if (listened == 0 && e.listeners > 0) listened = e.hash;
    }
    for (const auto& e : cat.value().events()) {
        if (sent == 0 && e.sends > 0 && e.hash != listened) sent = e.hash;
    }
    if (listened == 0 || sent == 0) {
        std::printf("the stock events table (data/script_events.tsv) is missing or empty\n");
        return 1;
    }
    const float two = 2.0f;   // 1.25 * 2 - |-0.5|
    const std::string score_ok = "goal1:score=1,ended=0;goal2:score=2,ended=0;goal3:score=3,ended=1;goal4:score=4,ended=1;";
    const std::string timer_ok = "time=" + hex_bytes(&two, 4) + ",done=1;";
    const std::string counter_ok = "hit1:hits=0,last=0;hit2:hits=1,last=0.5;hit3:hits=2,last=1;";
    // SV3: the arena rules script's end-round request (rad_hash of its debug name, SV2 fix round).
    const u64 force_end_round = 0x6eb64549b82e85aeull, round_over = 0x2734410ed9528b14ull;
    const float end_after = 120.0f;
    const std::string end_round_ok = "entered=4|message=\"EMK2-SV3-ARMED\";|time=" + hex_bytes(&end_after, 4) +
                                     ";|message=\"EMK2-SV3-FORCE-END\";|name=" + hex_bytes(&force_end_round, 8) +
                                     ";|actor=ffffffffffffffff,component=ffffffffffffffff;end_after=120;";
    struct Row { char which; Variant variant; const char* label; const std::string& expected; };
    const Row rows[] = {
        {'A', Variant::Stock, "score >= N -> end round", score_ok},
        {'A', Variant::WrongOperator, "ablation: >= replaced by >", score_ok},
        {'A', Variant::SwappedInputs, "ablation: compare inputs swapped", score_ok},
        {'A', Variant::WrongTarget, "ablation: the +1 written to target, not score", score_ok},
        {'B', Variant::Stock, "timer: Delay(wait * 2 - |-0.5|)", timer_ok},
        {'B', Variant::WrongOperator, "ablation: * replaced by +", timer_ok},
        {'B', Variant::SwappedInputs, "ablation: subtraction inputs swapped", timer_ok},
        {'C', Variant::Stock, "event -> Branch(armed) -> hits += 1, last = hits * 0.5", counter_ok},
        {'C', Variant::SwappedExits, "ablation: Branch true/false exits swapped", counter_ok},
        {'D', Variant::Stock, "SV3: start -> 120 s -> send nevt_force_end_round", end_round_ok},
        {'D', Variant::WrongTarget, "ablation: 120 written to spare, not end_after", end_round_ok},
        {'D', Variant::WrongEvent, "ablation: sends nevt_round_over instead", end_round_ok},
    };
    std::printf("events: goal %s, round-over %s; toolset MSVC %s\n", hex(listened).c_str(), hex(sent).c_str(),
                toolset.value().version.c_str());
    int failures = 0;
    for (const Row& r : rows) {
        const Observed o = r.which == 'D' ? observe(toolset.value(), cat.value(), work, r.which, r.variant, force_end_round, round_over)
                                          : observe(toolset.value(), cat.value(), work, r.which, r.variant, listened, sent);
        const bool ablation = r.variant != Variant::Stock;
        const bool pass = o.ran && (ablation ? o.text != r.expected : o.text == r.expected && o.pe_clean);
        failures += !pass;
        std::printf("%s  %c %-55s %s\n", pass ? "PASS" : "FAIL", r.which, r.label, o.text.c_str());
        if (!pass && !ablation) {
            std::printf("      expected %s%s\n      engine log %s\n", r.expected.c_str(),
                        o.pe_clean ? "" : " and a pe_validate-clean DLL", g_log.substr(0, 600).c_str());
        }
    }
    std::printf("\n%s\n", failures == 0 ? "SV2 AUTHORED CHECK PASSED" : "SV2 AUTHORED CHECK FAILED");
    return failures == 0 ? 0 : 1;
}
