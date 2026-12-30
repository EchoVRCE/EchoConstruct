#include <echo/scripting/client_program.hpp>

#include "client_program_frames.hpp"
#include "codegen_internal.hpp"

#include <echo/foundation/primitives.hpp>

#include <algorithm>
#include <bit>
#include <cctype>
#include <charconv>
#include <cstdlib>
#include <iterator>
#include <map>
#include <optional>
#include <ranges>
#include <set>
#include <stdexcept>
#include <tuple>
#include <unordered_map>
#include <utility>

namespace echo::script {
namespace {

constexpr ClientOp kOps[] = {
    // constants
    {"const.f", 'f', "i", '*'}, {"const.i", 'i', "i", '*'}, {"const.b", 'b', "B", '*'}, {"const.q", 'q', "h", '*'},
    {"const.s", 's', "t", '*'}, {"const.a", 'a', "h", '*'},
    // state
    {"var", '?', "V", '*'}, {"var.part", '?', "Vp", '*'}, {"param", '?', "FA", '*'}, {"param.part", '?', "FAp", '*'},
    {"game.time", 'q', "", '*'}, {"game.delta", 'q', "", '*'}, {"game.seed", 'i', "", '*'}, {"game.closing", 'b', "", '*'},
    {"thread.start", 'q', "", '*'}, {"thread.spawn", 'q', "", '*'}, {"thread.timeline", 'q', "", '*'},
    {"thread.end", 'q', "", '*'}, {"thread.actor", 'q', "", '*'}, {"thread.loop", 'i', "", '*'},
    // real numbers
    {"f.add", 'f', "vv", '*'}, {"f.sub", 'f', "vv", '*'}, {"f.mul", 'f', "vv", '*'}, {"f.div", 'f', "vv", '*'},
    {"f.divz", 'f', "vv", '*'}, {"f.round", 'f', "vv", '*'}, {"f.powi", 'f', "vv", '*'}, {"f.lerp", 'f', "vvv", '*'},
    {"f.sin", 'f', "v", '*'}, {"f.invsqrt", 'f', "v", '*'}, {"f.acos", 'f', "v", '*'}, {"f.atan", 'f', "v", '*'},
    {"f.min", 'f', "vv", '*'}, {"f.max", 'f', "vv", '*'}, {"f.abs", 'f', "v", '*'}, {"f.neg", 'f', "v", '*'},
    {"f.gt", 'b', "vv", '*'}, {"f.ge", 'b', "vv", '*'}, {"f.ne", 'b', "vv", '*'}, {"f.unordered", 'b', "vv", '*'},
    {"f.eq_unordered", 'b', "vv", '*'},
    // flags and choice
    {"not", 'b', "v", '*'}, {"select", '?', "vvv", '*'}, {"b.to_i", 'i', "v", '*'},
    // whole numbers
    {"i.add", 'i', "vv", '*'}, {"i.sub", 'i', "vv", '*'}, {"i.mul", 'i', "vv", '*'}, {"i.and", 'i', "vv", '*'},
    {"i.or", 'i', "vv", '*'}, {"i.xor", 'i', "vv", '*'}, {"i.shl", 'i', "vv", '*'}, {"i.shr", 'i', "vv", '*'},
    {"i.sar", 'i', "vv", '*'}, {"i.mulhi", 'i', "vv", '*'}, {"i.div", 'i', "vv", '*'}, {"i.rem", 'i', "vv", '*'},
    {"i.eq", 'b', "vv", '*'}, {"i.ne", 'b', "vv", '*'}, {"i.ugt", 'b', "vv", '*'}, {"i.uge", 'b', "vv", '*'},
    {"i.ult", 'b', "vv", '*'}, {"i.ule", 'b', "vv", '*'}, {"i.gt", 'b', "vv", '*'}, {"i.ge", 'b', "vv", '*'},
    {"i.lt", 'b', "vv", '*'}, {"i.le", 'b', "vv", '*'},
    {"i.to_f", 'f', "v", '*'}, {"u.to_f", 'f', "v", '*'}, {"f.to_i", 'i', "v", '*'}, {"q.to_f", 'f', "v", '*'},
    {"q.low", 'i', "v", '*'}, {"q.sub", 'q', "vv", '*'}, {"q.eq", 'b', "vv", '*'}, {"q.ne", 'b', "vv", '*'},
    // objects
    {"a.space", 'q', "v", '*'}, {"a.index", 'i', "v", '*'}, {"a.index_high", 'i', "v", '*'},
    {"a.generation", 'i', "v", '*'}, {"a.name", 'q', "v", '*'}, {"a.join", 'a', "vvvv", '*'}, {"a.named", 'a', "v", '*'},
    // text
    {"s.first", 'i', "v", '*'}, {"s.join", 's', "vv", '*'}, {"s.compare", 'i', "vv", '*'},
    {"s.compare_nocase", 'i', "vv", '*'}, {"s.length", 'i', "v", '*'}, {"s.part", 's', "vvv", '*'}, {"s.upper", 's', "v", '*'},
    // several numbers in one value
    {"vec2", '2', "vv", '*'}, {"vec3", '3', "vvv", '*'}, {"vec4", '4', "vvvv", '*'}, {"asset", 'e', "vvvv", '*'},
    {"lane", '?', "vp", '*'},
    // the game's expressions
    {"ask", 'k', "E", 'v'}, {"in", '-', "knpv", 'v'}, {"in.bytes", '-', "knpb", 'v'}, {"in.text", '-', "knt", 'v'},
    {"ask.run", '-', "k", 'v'}, {"out", '?', "kn", 'v'}, {"ret", '-', "v", 'v'},
    // the game's log
    {"trace.arg", '-', "v", '*'}, {"trace", '-', "Bt", '*'},
    // steps: values and the game's steps
    {"value", '?', "C", 's'}, {"curve", 'f', "U", 's'}, {"delay", '-', "", 's'}, {"new", '-', "T", 's'},
    {"set", '-', "npv", 's'}, {"set.bytes", '-', "npb", 's'}, {"set.text", '-', "nt", 's'}, {"set.text_value", '-', "nv", 's'},
    {"run", '-', "", 's'}, {"run.clip", '-', "", 's'},
    {"store", '-', "Vpv", 's'}, {"store.bytes", '-', "Vpb", 's'}, {"store.param", '-', "FApv", 's'},
    {"store.name", '-', "Vv", 's'},     {"flag.by_name", '-', "vB", 's'}, {"watch", '-', "Wb", 's'},
    // steps: leaving
    {"leave", '-', "P", 's'}, {"leave.past", '-', "P", 's'}, {"leave.ending", '-', "P", 's'}, {"pick", '-', "vPP", 's'},
    {"hold_until", '-', "vP", 's'}, {"wait.event", '-', "", 's'}, {"case", '-', "hP", 's'}, {"switch", '-', "vPP", 's'},
    {"random", '-', "i", 's'}, {"toggle", '-', "", 's'}, {"limit", '-', "i", 's'}, {"shuffle", '-', "iB", 's'}, {"join", '-', "i", 's'},
    // steps: threads
    {"fork", '-', "P", 's'}, {"while", '-', "", 's'}, {"while.if", '-', "v", 's'}, {"for", '-', "v", 's'},
    {"repeat.begin", '-', "", 's'}, {"repeat", '-', "v", 's'}, {"repeat.ever", '-', "", 's'}, {"spawn", '-', "ShB", 's'}, {"spawn.run", '-', "", 's'},
    // steps: events and calls
    {"send", '-', "vvvh", 's'}, {"send.one", '-', "Lvvvh", 's'},
    {"call", '-', "F", 's'}, {"arg", '-', "Apv", 's'}, {"call.run", '-', "", 's'}, {"result", '?', "FAp", 's'},
    {"xcall", '-', "hvvBB", 's'}, {"xarg", '-', "hv", 's'}, {"xcall.run", '-', "", 's'}, {"xresult", '-', "hV", 's'},
    {"missing", '-', "", 's'},
};

// Sizes and alignments are those of the generated C++, which names a parameter by where it lies. They never reach the file.
constexpr ClientKind kKinds[] = {
    {"flag", 1, 1, 'b'}, {"int", 4, 4, 'i'}, {"real", 4, 4, 'f'}, {"symbol", 8, 8, 'q'}, {"soundsymbol", 4, 4, 'i'}, {"string", 64, 1, 's'},
    {"actor", 24, 8, 'a'}, {"real2", 8, 4, '2'}, {"real3", 12, 4, '3'}, {"real4", 16, 4, '4'}, {"rotation", 16, 4, '4'}, {"assetelement", 32, 8, 'e'},
};

struct Refused {
    std::string           why;
    std::optional<NodeId> step{};
};

struct NoParameter : Refused {};

[[noreturn]] void refuse_text(std::string_view text) { throw Refused{"`" + std::string(text.substr(0, 300)) + "`"}; }

u8 op_number(std::string_view name) {
    static const auto numbers = [] {
        std::unordered_map<std::string_view, u8> n;
        for (std::size_t k = 0; k < std::size(kOps); ++k) n.emplace(kOps[k].name, static_cast<u8>(k));
        return n;
    }();
    return numbers.at(name);
}

u8 kind_number(std::string_view name) {
    for (std::size_t k = 0; k < std::size(kKinds); ++k)
        if (kKinds[k].name == name) return static_cast<u8>(k);
    throw Refused{"a variable of the kind " + std::string(name)};
}

using Captures = std::vector<std::string_view>;

// '@' in the pattern takes a name or a number, '~' any text, both up to the first place where the pattern goes on.
bool match(std::string_view s, std::string_view pattern, Captures& got) {
    got.clear();
    while (!pattern.empty()) {
        const char c = pattern.front();
        if (c != '@' && c != '~') {
            if (s.empty() || s.front() != c) return false;
            s.remove_prefix(1);
            pattern.remove_prefix(1);
            continue;
        }
        pattern.remove_prefix(1);
        const std::string_view literal = pattern.substr(0, pattern.find_first_of("@~"));
        const std::size_t end = literal.size() < pattern.size() ? s.find(literal)
                                : s.ends_with(literal)          ? s.size() - literal.size()
                                                                : std::string_view::npos;
        if (end == std::string_view::npos) return false;
        const std::string_view taken = s.substr(0, end);
        const auto in_name = [](char ch) { return std::isalnum(static_cast<unsigned char>(ch)) != 0 || ch == '_' || ch == '.' || ch == '+' || ch == '-'; };
        if (c == '@' && (taken.empty() || !std::ranges::all_of(taken, in_name))) return false;
        got.push_back(taken);
        s.remove_prefix(end);
    }
    return s.empty();
}

std::string_view trimmed(std::string_view s) {
    while (!s.empty() && s.front() == ' ') s.remove_prefix(1);
    while (!s.empty() && s.back() == ' ') s.remove_suffix(1);
    return s;
}

u64 number(std::string_view s) {
    const std::string_view whole = s;
    while (!s.empty() && std::string_view("uUlL").find(s.back()) != std::string_view::npos) s.remove_suffix(1);
    const bool negative = s.starts_with('-');
    if (negative) s.remove_prefix(1);
    const bool hex = s.starts_with("0x");
    if (hex) s.remove_prefix(2);
    u64 v = 0;
    const auto [end, error] = std::from_chars(s.data(), s.data() + s.size(), v, hex ? 16 : 10);
    if (error != std::errc{} || end != s.data() + s.size()) refuse_text(whole);
    return negative ? 0 - v : v;
}

u64 hex_tail(std::string_view name) { return number("0x" + std::string(name.substr(name.rfind('_') + 1))); }

u32 real_bits(std::string_view s) { return std::bit_cast<u32>(std::strtof(std::string(s).c_str(), nullptr)); }

std::string unquoted(std::string_view s) {
    if (s.size() < 2 || s.front() != '"' || s.back() != '"') refuse_text(s);
    std::string out;
    for (std::size_t at = 1; at + 1 < s.size(); ++at) {
        if (s[at] != '\\') {
            out += s[at];
            continue;
        }
        const char c = s[++at];
        if (c == 'x') {
            out += static_cast<char>(number("0x" + std::string(s.substr(at + 1, 2))));
            at += 2;
        } else if (c >= '0' && c <= '7') {
            unsigned v = 0;
            for (int k = 0; k < 3 && s[at] >= '0' && s[at] <= '7'; ++k) v = v * 8 + static_cast<unsigned>(s[at++] - '0');
            --at;
            out += static_cast<char>(v);
        } else {
            out += c == 'n' ? '\n' : c == 't' ? '\t' : c == 'r' ? '\r' : c;
        }
    }
    return out;
}

std::string until_zero(std::string s) { return s.substr(0, s.find('\0')); }

// The parts of `s` between `separator`s that stand outside quotes, brackets and braces.
std::vector<std::string_view> split(std::string_view s, char separator) {
    std::vector<std::string_view> parts;
    int depth = 0;
    std::size_t from = 0;
    for (std::size_t at = 0; at < s.size(); ++at) {
        const char c = s[at];
        if (c == '"') {
            for (++at; at < s.size() && s[at] != '"'; ++at) at += s[at] == '\\' ? 1 : 0;
        } else if (c == '(' || c == '{' || c == '[') {
            ++depth;
        } else if (c == ')' || c == '}' || c == ']') {
            --depth;
        } else if (c == separator && depth == 0) {
            parts.push_back(trimmed(s.substr(from, at - from)));
            from = at + 1;
        }
    }
    if (const auto rest = trimmed(s.substr(from)); !rest.empty()) parts.push_back(rest);
    return parts;
}

// `a; { b; c; } { d; } e`: statements, a block being one of them.
std::vector<std::string_view> split_statements(std::string_view line) {
    std::vector<std::string_view> all;
    for (std::string_view part : split(line, ';')) {
        while (part.starts_with('{')) {
            int depth = 0;
            std::size_t at = 0;
            for (; at < part.size(); ++at) {
                depth += part[at] == '{' ? 1 : part[at] == '}' ? -1 : 0;
                if (depth == 0) break;
            }
            all.push_back(part.substr(0, at + 1));
            part = trimmed(part.substr(std::min(at + 1, part.size())));
        }
        if (!part.empty()) all.push_back(part);
    }
    return all;
}

std::string little(u64 v, u32 size) {
    std::string bytes;
    for (u32 k = 0; k < size; ++k) bytes += static_cast<char>(v >> (8 * k));
    return bytes;
}

u64 from_little(std::string_view bytes) {
    u64 v = 0;
    for (std::size_t k = 0; k < 8 && k < bytes.size(); ++k) v |= static_cast<u64>(static_cast<u8>(bytes[k])) << (8 * k);
    return v;
}

// The C++ type of the result, a space, and the generated text with a `$` for each value it uses; `order` says which
// operand each `$` is.
struct OperatorForm {
    std::string_view form, op, order;
};
constexpr OperatorForm kForms[] = {
    {"float ($ + $)", "f.add", "01"}, {"float ($ - $)", "f.sub", "01"}, {"float ($ * $)", "f.mul", "01"}, {"float ($ / $)", "f.div", "01"},
    {"float xf_realdiv(t, $, $)", "f.divz", "01"}, {"float xf_round($, $)", "f.round", "01"}, {"float xf_powi($, $)", "f.powi", "01"},
    {"float ((1.0f - $) * $ + $ * $)", "f.lerp", "2021"}, {"float xf_sin($)", "f.sin", "0"}, {"float xf_invsqrt($)", "f.invsqrt", "0"},
    {"float xf_invcos($)", "f.acos", "0"}, {"float xf_invtan($)", "f.atan", "0"},
    {"float ($ < $ ? $ : $)", "f.min", "0101"}, {"float ($ > $ ? $ : $)", "f.max", "0101"},
    {"float xf_bits(xf_raw($) & 0x7fffffffu)", "f.abs", "0"}, {"float xf_bits(xf_raw($) ^ 0x80000000u)", "f.neg", "0"},
    {"unsigned char !($ < $ || $ > $)", "f.eq_unordered", "0101"}, {"unsigned char ($ != $ || $ != $)", "f.unordered", "0011"},
    {"unsigned ($ + $)", "i.add", "01"}, {"unsigned ($ - $)", "i.sub", "01"}, {"unsigned ($ * $)", "i.mul", "01"},
    {"unsigned ($ & $)", "i.and", "01"}, {"unsigned ($ | $)", "i.or", "01"}, {"unsigned ($ ^ $)", "i.xor", "01"},
    {"unsigned ($ << ($ & 31u))", "i.shl", "01"}, {"unsigned ($ >> ($ & 31u))", "i.shr", "01"},
    {"unsigned static_cast<unsigned>(static_cast<int>($) >> ($ & 31u))", "i.sar", "01"},
    {"unsigned static_cast<unsigned>((static_cast<long long>(static_cast<int>($)) * static_cast<int>($)) >> 32)", "i.mulhi", "01"},
    {"unsigned static_cast<unsigned>(static_cast<int>($) / static_cast<int>($))", "i.div", "01"},
    {"unsigned static_cast<unsigned>(static_cast<int>($) % static_cast<int>($))", "i.rem", "01"},
    {"unsigned ($ == 0u ? 0u : static_cast<unsigned>(static_cast<long long>(static_cast<int>($)) / static_cast<int>($)))", "i.div", "101"},
    {"unsigned ($ == 0u ? 0u : static_cast<unsigned>(static_cast<long long>(static_cast<int>($)) % static_cast<int>($)))", "i.rem", "101"},
    {"unsigned char (static_cast<int>($) > static_cast<int>($))", "i.gt", "01"}, {"unsigned char (static_cast<int>($) >= static_cast<int>($))", "i.ge", "01"},
    {"unsigned char (static_cast<int>($) < static_cast<int>($))", "i.lt", "01"}, {"unsigned char (static_cast<int>($) <= static_cast<int>($))", "i.le", "01"},
    {"float static_cast<float>(static_cast<int>($))", "i.to_f", "0"}, {"float static_cast<float>($)", "u.to_f", "0"},
    {"float static_cast<float>(static_cast<long long>($))", "q.to_f", "0"}, {"unsigned long long ($ - $)", "q.sub", "01"},
    {"unsigned long long static_cast<unsigned long long>($.gamespace)", "a.space", "0"},
    {"unsigned static_cast<unsigned>(static_cast<unsigned short>($.idx))", "a.index", "0"},
    {"unsigned (static_cast<unsigned>($.idx) >> 16)", "a.index_high", "0"},
    {"unsigned static_cast<unsigned>(static_cast<unsigned short>($.genidx))", "a.generation", "0"},
    {"unsigned long long static_cast<unsigned long long>($.nodeid)", "a.name", "0"},
    {"actor_var_t actor_var_t{static_cast<i64>($), static_cast<int>($), static_cast<int>($), static_cast<i64>($)}", "a.join", "0123"},
    {"unsigned static_cast<unsigned>(static_cast<unsigned char>($.data[0]))", "s.first", "0"},
    {"string_t xs_concat($, $)", "s.join", "01"}, {"unsigned xs_compare($, $, true)", "s.compare", "01"},
    {"unsigned xs_compare($, $, false)", "s.compare_nocase", "01"}, {"unsigned xs_length($)", "s.length", "0"},
    {"string_t xs_substring($, $, $)", "s.part", "012"}, {"string_t xs_upper($)", "s.upper", "0"},
    {"real2_t real2_t{$, $}", "vec2", "01"}, {"real3_t real3_t{$, $, $}", "vec3", "012"}, {"real4_t real4_t{$, $, $, $}", "vec4", "0123"},
    {"assetelement_t assetelement_t{static_cast<i64>($), static_cast<i64>($), static_cast<i64>($), static_cast<i64>($)}", "asset", "0123"},
};

struct ReadForm {
    std::string_view text, op;
    char             type;
};
constexpr ReadForm kReads[] = {
    {"t.graph->gametime", "game.time", 'q'}, {"t.graph->deltatime", "game.delta", 'q'}, {"t.graph->seed", "game.seed", 'i'},
    {"t.graph->shuttingdown", "game.closing", 'b'}, {"t.starttime", "thread.start", 'q'}, {"t.spawntime", "thread.spawn", 'q'},
    {"t.timelinestarttime", "thread.timeline", 'q'}, {"t.endtime", "thread.end", 'q'}, {"t.sourceactor", "thread.actor", 'q'},
};

// Lines the generator writes the same way for every step of a kind; what the kind is, another line says.
bool is_fixed(std::string_view line) {
    static const std::set<std::string_view> lines = {
        "{", "}", "} else {", "EXECUTION_DATA* d = t.graph->data;", "EXECUTION_GRAPH* g = t.graph;",
        // a thread that takes over what its parent holds
        "if (c == nullptr) return -1;", "if (c == nullptr) continue;", "c->data = t.data;", "++c->data->refcount__;",
        "c->functioncalldata = t.functioncalldata;", "c->externalfunctioncallmemslot = t.externalfunctioncallmemslot;",
        "c->rootexternalfunctioncallmemslot = t.rootexternalfunctioncallmemslot;", "c->updategroup = t.updategroup;", "c->manualupdate = true;",
        "c->function_complete_sentinel = t.function_complete_sentinel;", "if (c->function_complete_sentinel) ++*c->function_complete_sentinel;",
        "t.spawnedthread = c - t.graph->threads;", "EXECUTION_THREAD* c = arm_thread(t.graph);", "if (EXECUTION_THREAD* c = arm_thread(t.graph)) {",
        "if (t.spawnedthread == -1) {", "if (t.spawnedthread != -1) {", "execute_thread(t.graph->threads[t.spawnedthread]);", "t.nodestate = 1;",
        "if (t.nodestate == 0) {", "t.spawnedthread = -1;", "t.spawnedthread = 1;",
        "static int* EXECUTION_THREAD::* const sentinels[] = {&EXECUTION_THREAD::event_sentinel,",
        "&EXECUTION_THREAD::function_complete_sentinel, &EXECUTION_THREAD::function_semaphor_sentinel,",
        "&EXECUTION_THREAD::timeline_sentinel, &EXECUTION_THREAD::while_sentinel, &EXECUTION_THREAD::forloop_sentinel,",
        "&EXECUTION_THREAD::repeat_sentinel, &EXECUTION_THREAD::r15playcinobjective_sentinel};",
        "for (int* EXECUTION_THREAD::* s : sentinels) {", "c->*s = t.*s;", "if (c->*s) ++*(c->*s);",
        // call
        "char* nb = static_cast<char*>(t.nodebuffer);", "c->function_complete_sentinel = reinterpret_cast<int*>(nb);", "*reinterpret_cast<int*>(nb) = 1;",
        "c->functioncalldata = nb + 16;", "c->externalfunctioncallmemslot = -1;", "if (t.spawnedthread != -2) {",
        "EXECUTION_THREAD& c = t.graph->threads[t.spawnedthread];", "execute_thread(c);", "if (c.currentnode == -1) t.spawnedthread = -2;",
        // call into another script
        "if (t.spawnedthread != -1) return 0;", "memslot_t s{-1, -1};", "if (s.a == -1 || s.b == -1) return 0;", "*reinterpret_cast<memslot_t*>(nb + 8) = s;",
        "*reinterpret_cast<actor_var_t*>(nb + 0x18) = a;", "*reinterpret_cast<i64*>(nb + 0x30) = target;", "i64 group = -1;",
        "const bool own = ext_shouldownthread(&t, a, target);", "if (t.updategroup != -1 || own) group = ext_genupdategroup(&t, a, target);",
        "*reinterpret_cast<i64*>(nb + 0x10) = group;", "const actor_var_t a = *reinterpret_cast<const actor_var_t*>(nb + 0x18);",
        "const memslot_t s = *reinterpret_cast<const memslot_t*>(nb + 8);", "const i64 target = *reinterpret_cast<const i64*>(nb + 0x30);",
        "const i64 group = *reinterpret_cast<const i64*>(nb + 0x10);", "if (group != -1) ext_manualupdateupdategroup(&t, a, target, group);",
        "const int pending = ext_sentinelvalue(&t, a, target, s);", "ext_propagatecues(&t, a, target, s);", "if (pending > 0) return -1;",
        "ext_freeslot(&t, a, target, s);",
        // events
        "EXECUTION_GRAPH_EVENT ev;", "ev.actorname = ev.actor.nodeid;", "if (s) {", "s->data->userdata__ = reinterpret_cast<void*>(ev.userdata);",
        "s->sourceactor = ev.actor.nodeid;", "s->sourcecomponent = ev.component;", "free_thread(*s);",
        "const EXECUTION_GRAPH_EVENT* ev = static_cast<const EXECUTION_GRAPH_EVENT*>(raw);", "s->data->userdata__ = reinterpret_cast<void*>(ev->userdata);",
        "s->sourceactor = ev->actor.nodeid;", "s->sourcecomponent = ev->component;", "if (t.endtime <= 0) {", "if (!t.nodestate) {",
        // loops and spawned threads
        "int* index = static_cast<int*>(t.nodebuffer);", "*index = 0;", "c->iteratorcount = *index;", "++*index;",
        "int* run = static_cast<int*>(t.nodebuffer);", "*run = 0;", "c->iteratorcount = (*run)++;",
        "int* nb = static_cast<int*>(t.nodebuffer);", "i64* result = reinterpret_cast<i64*>(nb + 1);", "*nb = 0;", "*result = 0;",
        "if (t.nodestate != 0) return t.nodestate == 1 && *nb > 0 ? -1 : *result;", "if (t.fastforward && skip[i] != 0) continue;", "++*nb;",
        "c->currentnode = nodes[i];", "c->timeline_sentinel = nb;", "c->timeline_result = result;", "c->spawntime = t.graph->gametime;",
        "c->starttime = -1;", "c->timelinestarttime = t.starttime;", "c->endtime = -1;",
        // switch
        "for (const auto& c : cases) {", "if (c[0] == key) return static_cast<i64>(c[1]);",
        // clip
        "if (r == -1) return -1;", "if (r != 0 && t.timeline_sentinel && *t.timeline_result == 0) *t.timeline_result = r;",
    };
    return lines.contains(line);
}

// The host's own part (docs/formats/client_script.md): the same text for every script, or worked out from what the
// program holds anyway.
bool is_host_part(std::string_view function) {
    static const std::set<std::string_view> names = {
        "expr_value_size", "text_param", "release_sentinel", "free_thread", "copy_bytes", "xf_bits", "xf_raw", "xf_realdiv", "xf_round", "xf_powi",
        "xf_sin", "xf_invsqrt", "xf_invcos", "xf_invtan", "xs_concat", "xs_compare", "xs_length", "xs_substring", "xs_upper", "xs_byte", "xs_utf8_step", "sample_curve", "Shuffle",
        "ext_exists", "ext_genupdategroup", "ext_reserveslot", "ext_freeslot", "ext_getparam", "ext_setparam", "ext_call",
        "ext_manualupdateupdategroup", "ext_sentinelvalue", "ext_shouldownthread", "ext_propagatecues", "execute_thread", "same_actor",
        "arm_thread", "start_thread", "execute_graph", "stop_graph", "shutdown_graph", "put_bytes", "put_i32", "put_u64", "put_i64", "put_text",
        "read_i32", "read_u64", "read_i64", "read_text", "skip_text", "saved_thread", "thread_of_buffer", "restore_thread", "load_graph",
        "is_call_node", "is_external_call", "is_own_function", "parks_loop_state", "argument_size", "put_call_arguments", "load_call_arguments",
        "script_get_variable", "script_function_exists", "script_function_num_params", "script_function_param_name", "script_function_param_type",
        "script_function_get_param", "script_function_set_param", "script_function_rebind", "script_function_shutdown_threads",
        "script_jump_threads_to_time", "script_short_circuit_timelines", "script_manual_update_function_thread", "script_manual_update_update_group",
        "script_clear_update_group", "script_get_thread_count", "script_get_thread_data_count", "script_get_global_data_len",
        "script_get_thread_data_len", "script_state_names", "script_state_components", "script_get_metadata", "setup_bindings",
    };
    return names.contains(function);
}

std::string function_name(std::string_view head) {
    if (const auto at = head.find("__declspec("); at != std::string_view::npos) head.remove_prefix(head.find(')', at) + 1);
    const std::string_view before = head.substr(0, head.find('('));
    const std::size_t at = before.find_last_of(" *&");
    return std::string(at == std::string_view::npos ? before : before.substr(at + 1));
}

class Translator {
public:
    explicit Translator(std::string_view cpp) {
        for (std::size_t from = 0; from < cpp.size();) {
            const std::size_t end = std::min(cpp.find('\n', from), cpp.size());
            const std::string_view line = cpp.substr(from, end - from);
            if (!trimmed(line).empty() && !trimmed(line).starts_with("//")) lines_.push_back(line);
            from = end + 1;
        }
    }

    ClientProgram translate() {
        find_functions();
        read_top();
        read_accessor_names();
        read_exits();
        read_steps();
        read_listeners();
        read_entries();
        read_outside_writes();
        find_block_owners();
        for (std::size_t k = 0; k < value_names_.size(); ++k) in_function(value_names_[k], [&] { translate_value(k); });
        for (std::size_t k = 0; k < p_.steps.size(); ++k) in_function(step_names_.at(p_.steps[k].id), [&] { translate_step_or_end(k); });
        read_saved();
        check_parameters();
        drop_unasked_types();
        return std::move(p_);
    }

private:
    using Body = std::vector<std::string_view>;
    template <class V> using Named = std::map<std::string, V, std::less<>>;
    static constexpr u8 kNoType = 0xff;
    struct ParameterBlock {
        std::size_t      function;
        std::vector<u32> at;
    };

    ClientProgram                                p_;
    Body                                         lines_;
    Named<std::pair<std::size_t, std::size_t>>   functions_;   // its lines, without the first and the closing one
    Named<std::string>                           literals_;
    Named<std::pair<u64, u64>>                   declared_;    // a variable's member -> its type's and its name's hash
    Named<std::size_t>                           variables_, step_types_, expression_types_, texts_, counters_, value_blocks_;
    Named<Named<u64>>                            ports_;       // struct -> member, or "#slot" of an input -> port name
    Named<std::vector<ClientProgram::Input>>     expression_inputs_;
    std::map<std::tuple<std::string, u64, u64>, u8> input_widths_;   // where the text answers with another width than the type's
    std::vector<std::string>                     value_names_;
    std::map<u64, std::string>                   step_names_;
    std::set<u64>                                empty_shuffles_;   // without exits; only the saved game knows what they are
    Named<ParameterBlock>                        parameter_blocks_;
    Named<std::size_t>                           watch_counters_;
    std::vector<std::optional<std::size_t>>      step_function_, value_function_;

    // the code in work
    ClientCode*                                  code_{};
    std::optional<std::size_t>                   here_function_;   // whose parameters it reads
    std::set<u64>                                only_ends_;       // steps whose own code found no place
    Named<u64>                                   locals_, inputs_;   // inputs_: of the game step, for the log
    std::vector<char>                            value_types_;
    u64                                          asks_{};
    std::size_t                                  at_{};            // its line
    std::vector<bool>                            framed_;          // its lines that stand in a group
    std::string                                  type_;            // the game step it fills
    std::optional<u64>                           switch_key_, loop_test_, loop_bound_;
    u64                                          switch_empty_{}, event_[4]{}, called_{}, xactor_{}, xtarget_{};
    bool                                         counted_repeat_{};
    std::size_t                                  xcall_{};
    Named<std::vector<u32>>                      curve_keys_;
    u32                                          clip_fps_{};

    template <class F> static void in_function(const std::string& name, F work) {
        // execute_node_<id>, execute_timeline_<id>, expression_<id>_<port>
        const std::size_t id = name.starts_with("execute_node_") ? 13 : name.starts_with("execute_timeline_") ? 17 : 11;
        const NodeId step{number("0x" + name.substr(id, name.find('_', id) - id))};
        try {
            work();
        } catch (const Refused& r) {
            throw Refused{r.why + " in " + name, step};
        } catch (const std::out_of_range&) {
            throw Refused{"something the text names but doesn't define in " + name, step};
        }
    }

    // ------------------------------------------------------------------ the text's functions

    void find_functions() {
        for (std::size_t k = 0; k < lines_.size(); ++k) {
            const std::string_view line = lines_[k];
            if (line.starts_with("struct ") && line.ends_with('{')) {
                while (k < lines_.size() && !lines_[k].starts_with('}')) ++k;
                continue;
            }
            const bool head = line.front() != ' ' && line.front() != '}' && line.find('(') != std::string_view::npos && !line.ends_with(';') &&
                              !line.starts_with("struct ") && !line.starts_with("static_assert");
            if (!head) continue;
            std::size_t open = k;
            while (open < lines_.size() && !lines_[open].ends_with('{') && !lines_[open].ends_with('}')) ++open;
            std::size_t close = open;
            if (open < lines_.size() && lines_[open].ends_with('{')) while (close < lines_.size() && !lines_[close].starts_with('}')) ++close;
            if (close >= lines_.size()) throw Refused{"a function without an end"};
            functions_.emplace(function_name(line), std::pair{std::min(open + 1, close), close});
            k = close;
        }
    }

    Body body(std::string_view name) const {
        Body lines;
        if (const auto at = functions_.find(name); at != functions_.end())
            for (std::size_t k = at->second.first; k < at->second.second; ++k) lines.push_back(trimmed(lines_[k]));
        return lines;
    }

    // ------------------------------------------------------------------ tables

    u64 text(std::string value) {
        const auto [at, fresh] = texts_.try_emplace(value, p_.texts.size());
        if (fresh) p_.texts.push_back(std::move(value));
        return at->second;
    }

    std::size_t variable_number(std::string_view member) const {
        const auto at = variables_.find(member);
        if (at == variables_.end()) throw Refused{"the variable " + std::string(member)};
        return at->second;
    }
    ClientProgram::Variable& variable(std::string_view member) { return p_.variables[variable_number(member)]; }

    void read_top() {
        Captures c;
        bool in_data = false;
        for (const std::string_view line : body("script_get_variable")) {
            if (match(line, "if (static_cast<u64>(type) == @ && static_cast<u64>(name) == @) { copy_bytes(value, &d->@, @); return 1; }", c)
                || match(line, "if (static_cast<u64>(type) == @ && static_cast<u64>(name) == @) { *static_cast<char**>(value) = d->@.data; return 1; }", c))
                declared_.emplace(c[2], std::pair{number(c[0]), number(c[1])});
        }
        for (const std::string_view raw : lines_) {
            const std::string_view line = trimmed(raw);
            if (match(line, "static const unsigned char @[~] = {~};", c) || match(line, "static const char @[~] = {~};", c)) {
                std::string& bytes = literals_[std::string(c[0])];
                for (const std::string_view b : split(c[2], ',')) bytes += static_cast<char>(number(b.starts_with("(char)") ? b.substr(6) : b));
            } else if (raw.starts_with("struct funcdata_")) {
                read_parameters(line);
            } else if (match(line, "static const u64 @_paramtypes[~] = {~};", c)) {
                const auto types = split(c[2], ',');
                const auto block = parameter_blocks_.find(c[0]);
                if (block == parameter_blocks_.end()) continue;
                auto& params = p_.functions[block->second.function].params;
                for (std::size_t k = 0; k < params.size() && k < types.size(); ++k) params[k].actor_name = number(types[k]) == static_cast<u64>(rad_hash("actorname"));
            } else if (raw == "struct EXECUTION_DATA {") {
                in_data = true;
            } else if (raw.starts_with('}')) {
                in_data = false;
            } else if (in_data) {
                read_member(line);
            }
        }
        for (const auto& [name, at] : functions_)
            if (name.ends_with("::Bind")) read_type(name.substr(0, name.size() - 6));
        order_types();
        for (const std::string_view line : body("init_allocate")) {
            if (match(line, "copy_bytes(&d->@, @, @);", c)) {
                variable(c[0]).initial = literal(c[1], number(c[2]));
            } else if (match(line, "d->@ = actor_var_t{-1, -1, 0xFFFF, static_cast<i64>(@)};", c)) {
                if (const u64 name = number(c[1]); name != variable(c[0]).name) variable(c[0]).initial = little(name, 8);
            } else if (match(line, "g->threads = static_cast<EXECUTION_THREAD*>(alloc(g->context, @ * sizeof(EXECUTION_THREAD)));", c)) {
                p_.threads = static_cast<u32>(number(c[0]));
            } else if (match(line, "g->threaddata = alloc(g->context, @ * sizeof(EXECUTION_THREAD_DATA));", c)) {
                p_.thread_data = static_cast<u32>(number(c[0]));
            }
        }
        read_functions();
        for (const std::string_view line : body("script_debug_names")) {
            if (match(line, "case @:", c)) p_.name_lists.push_back({number(c[0]), {}});
            else if (match(line, "list_@[@] = const_cast<char*>(~);", c) && !p_.name_lists.empty()) p_.name_lists.back().names.push_back(unquoted(c[2]));
        }
    }

    void read_member(std::string_view line) {
        const std::size_t space = line.rfind(' ');
        const std::string_view name = line.substr(space + 1, line.size() - space - 2);
        // a creator's variable carries its own name; what it is, the script's answer to the game says
        if (const auto known = declared_.find(name); known != declared_.end()) {
            const auto [type, hash] = known->second;
            for (int k = 0; k <= static_cast<int>(VarKind::Rotation); ++k) {
                const auto kind = static_cast<VarKind>(k);
                if (detail::var_typehash(kind) != type) continue;
                if (line.substr(0, space) != detail::var_ctype(kind)) refuse_text(line);
                variables_.emplace(name, p_.variables.size());
                p_.variables.push_back({kind_number(var_kind_name(kind)), hash, false, 0, {}});
                return;
            }
            refuse_text(line);
        }
        for (const std::string_view own : {"no_variables_", "function_semaphor_","flow_listener_", "save_counter_", "function_out_of_memory_semaphor_", "event_", "limit_", "toggle_", "shuffle_"})
            if (name.starts_with(own)) return;
        throw Refused{"the member " + std::string(name)};
    }

    void read_parameters(std::string_view line) {
        Captures c, k;
        if (!match(line, "struct @ { ~};", c)) refuse_text(line);
        ParameterBlock block{p_.functions.size(), {}};
        ClientProgram::Function f;
        f.names.push_back(hex_tail(c[0]));
        u32 at = 0;
        for (const std::string_view field : split(c[1], ';')) {
            const std::string_view member = field.substr(field.rfind(' ') + 1);
            if (!match(member, "variable_@_@", k)) throw Refused{"the parameter " + std::string(member)};
            const u8 kind = kind_number(k[0]);
            at = (at + kKinds[kind].align - 1) / kKinds[kind].align * kKinds[kind].align;
            block.at.push_back(at);
            at += kKinds[kind].size;
            f.params.push_back({kind, hex_tail(member), false});
        }
        parameter_blocks_.emplace(c[0], std::move(block));
        p_.functions.push_back(std::move(f));
    }

    void read_type(const std::string& type) {
        Captures c;
        for (const std::string_view line : body(type + "::Bind")) {
            if (match(line, "nodefunction = lookup(@);", c)) step_types_[type] = 0;
            else if (match(line, "function__ = lookup(@);", c)) expression_types_[type] = 0;
            else if (match(line, "callback(@, ~, @, &@_offset, &@);", c)) ports_[type][std::string(c[3])] = static_cast<u64>(rad_hash(unquoted(c[1])));
            else refuse_text(line);
        }
        // an expression's inputs, by slot: the text answers for them by name
        auto& inputs = expression_inputs_[type];
        for (const std::string_view line : body(type + "::Get")) {
            if (match(line, "if (static_cast<u64>(name) == @) slot = @;", c) || match(line, "else if (static_cast<u64>(name) == @) slot = @;", c)) {
                if (number(c[1]) != inputs.size()) refuse_text(line);
                ports_[type]["#" + std::string(c[1])] = number(c[0]);
                inputs.push_back({number(c[0]), kNoType, 0});
            } else if (match(line, "if (slot == @ && valtype == @) n = @;", c)) {
                input_widths_[{type, number(c[0]), number(c[1])}] = static_cast<u8>(number(c[2]));
            }
        }
    }

    // The types in the order the generated module binds them.
    void order_types() {
        Captures c, k;
        for (const std::string_view line : body("setup_bindings")) {
            if (!match(line, "~::Bind(~);", c)) continue;
            const std::string type(c[0]);
            const bool step_type = step_types_.contains(type);
            for (const std::string_view bind : body(type + "::Bind")) {
                if (!match(bind, "~ = lookup(@);", k)) continue;
                // two of the module's structs can stand for one type; the program holds it once
                const u64 hash = number(k[1]);
                if (step_type) {
                    const auto known = std::ranges::find(p_.step_types, hash);
                    step_types_[type] = static_cast<std::size_t>(known - p_.step_types.begin());
                    if (known == p_.step_types.end()) p_.step_types.push_back(hash);
                } else {
                    const auto& inputs = expression_inputs_.at(type);
                    const auto known = std::ranges::find_if(p_.expression_types, [&](const auto& t) { return t.hash == hash; });
                    expression_types_[type] = static_cast<std::size_t>(known - p_.expression_types.begin());
                    if (known == p_.expression_types.end()) p_.expression_types.push_back({hash, inputs});
                    else if (known->inputs.size() != inputs.size()) throw Refused{"two shapes of the expression type " + std::string(k[1])};
                }
            }
        }
    }

    void read_functions() {
        Captures c;
        ClientProgram::Function* f = nullptr;
        std::size_t place = 0;
        bool full = false;
        for (const std::string_view line : body("script_function_call")) {
            if (line.starts_with("if (f == ")) {
                std::vector<u64> names;
                for (std::size_t at = line.find("f == "); at != std::string_view::npos; at = line.find("f == ", at + 1))
                    names.push_back(number(line.substr(at + 5, line.find_first_of(" )", at + 5) - at - 5)));
                auto own = std::ranges::find_if(p_.functions, [&](const auto& g) { return g.names.front() == names.front(); });
                if (own == p_.functions.end()) own = p_.functions.insert(own, ClientProgram::Function{});   // it has no parameters
                // the file has them in this order: a saved game does too
                const std::size_t was = static_cast<std::size_t>(own - p_.functions.begin());
                if (was < place) throw Refused{"a function defined twice"};
                std::rotate(p_.functions.begin() + static_cast<std::ptrdiff_t>(place), own, own + 1);
                for (auto& [name, block] : parameter_blocks_) {
                    if (block.function == was) block.function = place;
                    else if (block.function >= place && block.function < was) ++block.function;
                }
                f = &p_.functions[place++];
                f->names = names;
            } else if (f == nullptr) {
                if (line.starts_with("if (g->data->") || line.find("start_thread") != std::string_view::npos) refuse_text(line);
            } else if (match(line, "if (g->data->@ < @) {", c)) {
                full = c[0].starts_with("function_out_of_memory_");
                (full ? f->full_running : f->running) = static_cast<u32>(number(c[1]));
            } else if (match(line, "EXECUTION_THREAD* t = start_thread(g, static_cast<i64>(@));", c)) {
                (full ? f->full_start : f->start) = number(c[0]);
            } else if (match(line, "reinterpret_cast<LogFn>(write_log)(g->name, 8, ~);", c)) {
                Captures k;
                const std::string message = unquoted(c[0]);
                if (!match(message, "Tried to call function ~ externally but concurrent calls were set too low. Increase on FunctionDef node.", k)) refuse_text(message);
                f->display = std::string(k[0]);
            }
        }
    }

    static u8 value_width(u8 type) {
        static constexpr u8 widths[] = {4, 4, 8, 8, 1, 8, 64, 24};   // expr_value_size in the generated text
        if (type >= std::size(widths)) throw Refused{"an input of the type " + std::to_string(type)};
        return widths[type];
    }

    void read_accessor_names() {
        for (const std::string_view line : lines_) {
            if (!line.starts_with("static ") || !line.ends_with('{') || line.find(" expression_") == std::string_view::npos) continue;
            if (!line.ends_with("(EXECUTION_THREAD& t) {")) refuse_text(line);
            const std::string name = function_name(line);
            if (value_blocks_.emplace(name, value_names_.size()).second) value_names_.push_back(name);
        }
        p_.values.resize(value_names_.size());
        value_function_.resize(value_names_.size());
    }

    void read_exits() {
        Captures c;
        u64 from = 0;
        for (const std::string_view line : body("next_node")) {
            if (match(line, "} else if (from == static_cast<i64>(@)) {", c) || match(line, "if (from == static_cast<i64>(@)) {", c)) from = number(c[0]);
            else if (match(line, "if (pin == @) return static_cast<i64>(@);", c)) p_.exits.push_back({from, number(c[0]), number(c[1])});
            else if (line != "}" && line != "} else {" && line != "return -1;" && !line.starts_with("if (from > ") && !line.starts_with("(void)")) refuse_text(line);
        }
    }

    void read_steps() {
        Captures c;
        for (const std::string_view line : body("execute_node")) {
            if (match(line, "if (t.currentnode == static_cast<i64>(@)) return @(t);", c)) {
                p_.steps.push_back({number(c[0]), {}});
                step_names_[number(c[0])] = std::string(c[1]);
            } else if (line != "return 0;" && line != "(void)t;") {
                refuse_text(line);
            }
        }
        std::ranges::sort(p_.steps, {}, &ClientProgram::Step::id);
        for (const std::string_view line : body("save_graph"))
            if (match(line, "put_u64(p, @); put_i32(p, 0); put_i32(p, 0);", c)) empty_shuffles_.insert(number(c[0]));
        std::map<u64, u64> own_starts;
        for (const auto& [id, name] : step_names_) {
            std::optional<u64> called, start;
            for (const std::string_view line : body(name)) {
                if (match(line, "*reinterpret_cast<u64*>(nb + 8) = @;", c)) called = number(c[0]);
                else if (match(line, "c->currentnode = static_cast<i64>(@);", c)) start = number(c[0]);
            }
            if (called && start) own_starts[*called] = *start;
        }
        for (auto& e : p_.exits) {
            e.from = step_number(e.from);
            e.to = step_number(e.to);
        }
        std::ranges::sort(p_.exits, {}, [](const ClientProgram::Exit& e) { return std::pair{e.from, e.pin}; });
        for (auto& f : p_.functions) {
            const auto inside = own_starts.find(f.names.front());
            if (inside != own_starts.end() && f.running != 0 && f.start != inside->second) throw Refused{"a function with two starts"};
            f.start = start_number(inside != own_starts.end() ? inside->second : f.start);
            if (f.full_running != 0) f.full_start = start_number(f.full_start);
        }
        step_function_.resize(p_.steps.size());
    }

    u64 step_number(u64 id) const {
        const auto at = std::ranges::lower_bound(p_.steps, id, {}, &ClientProgram::Step::id);
        if (at == p_.steps.end() || at->id != id) throw Refused{"a way to a step the script doesn't have"};
        return static_cast<u64>(at - p_.steps.begin());
    }

    // A function whose definition leads nowhere starts at a step that isn't there.
    u64 start_number(u64 id) const { return step_names_.contains(id) ? step_number(id) : kNoStep; }

    u64 value_block(std::string_view name) const {
        const auto at = value_blocks_.find(name);
        if (at == value_blocks_.end()) throw Refused{"the value " + std::string(name)};
        return at->second;
    }

    // ------------------------------------------------------------------ events and starts

    // A listener's test of the sent event: conditions joined by `&&`.
    void read_test(std::string_view test, ClientProgram::Condition& actor, ClientProgram::Condition& component, ClientProgram::Condition& gate) const {
        using Match = ClientProgram::Match;
        Captures c;
        std::string flat(test);   // `ev.` in a sending step, `ev->` in the event handler
        for (std::size_t at = flat.find("ev."); at != std::string::npos; at = flat.find("ev.", at)) flat.replace(at, 3, "ev->");
        for (std::size_t from = 0; from < flat.size();) {
            int depth = 0;
            std::size_t at = from;
            for (; at < flat.size() && !(depth == 0 && flat.compare(at, 4, " && ") == 0); ++at) depth += flat[at] == '(' ? 1 : flat[at] == ')' ? -1 : 0;
            const std::string_view part = std::string_view(flat).substr(from, at - from);
            from = at + 4;
            if (match(part, "(same_actor(ev->actor, g->data->@) || ev->actorname == g->data->@.nodeid)", c)) actor = {Match::Variable, variable_number(c[0])};
            else if (match(part, "(ev->actor.nodeid == static_cast<i64>(@) || ev->actorname == static_cast<i64>(@))", c)) actor = {Match::Constant, number(c[0])};
            else if (match(part, "same_actor(ev->actor, @(*s))", c)) actor = {Match::Value, value_block(c[0])};
            else if (match(part, "static_cast<u64>(ev->component) == static_cast<u64>(g->data->@)", c)) component = {Match::Variable, variable_number(c[0])};
            else if (match(part, "static_cast<u64>(ev->component) == static_cast<u64>(@(*s))", c)) component = {Match::Value, value_block(c[0])};
            else if (match(part, "static_cast<u64>(ev->component) == @", c)) component = {Match::Constant, number(c[0])};
            else if (match(part, "@(*s)", c)) gate = {Match::Value, value_block(c[0])};
            else refuse_text(part);
        }
    }

    void read_listeners() {
        Captures c;
        static const std::vector<Frame> frames = [] {
            std::vector<Frame> all = expanded(kListenerFrames);
            std::ranges::move(expanded(kEventHandlerFrames), std::back_inserter(all));
            return all;
        }();
        const Body lines = body("event_handler");
        const std::vector<bool> inside = in_frames(lines, frames);
        if (const auto outside = std::ranges::find(inside, false); lines.empty() || outside != inside.end())
            throw Refused{"another way to hear events: " + std::string(lines.empty() ? "" : lines[static_cast<std::size_t>(outside - inside.begin())])};
        // every group starts with one of the three tests below
        for (const std::string_view line : lines) {
            const bool opens = line.starts_with("if (static_cast<u64>(ev->name) == ");
            if (!opens && p_.waits.empty() && line.find("threads[i]") != std::string_view::npos) refuse_text(line);
            if (!opens && p_.listeners.empty() && !is_fixed(line) && (line.starts_with("if (") || line.starts_with("EXEC") || line.starts_with("s->"))
                && line.find("threads[i]") == std::string_view::npos) refuse_text(line);
            if (match(line, "if (static_cast<u64>(ev->name) == @ && g->data->@ < @) {", c)) {
                counters_.emplace(c[1], p_.listeners.size());
                ClientProgram::Listener& one = p_.listeners.emplace_back();
                one.event = number(c[0]);
                one.limit = static_cast<u32>(number(c[2]));
                one.once = true;   // until a line says that the thread's end counts down again
            } else if (match(line, "if (static_cast<u64>(ev->name) == @) {", c)) {
                p_.waits.push_back({number(c[0]), 0, {}});
            } else if (match(line, "if (static_cast<u64>(ev->name) == @ && ~) {", c)) {
                ClientProgram::Condition component, gate;
                ClientProgram::Wait& one = p_.waits.emplace_back();
                one.event = number(c[0]);
                read_test(std::string(c[1]), one.actor, component, gate);
                if (component != ClientProgram::Condition{} || gate != ClientProgram::Condition{}) refuse_text(line);
            } else if (match(line, "if (g->threads[i].currentnode == static_cast<i64>(@)) ++g->data->event_@;", c)) {
                p_.waits.back().step = step_number(number(c[0]));
            } else if (match(line, "EXECUTION_THREAD* s = start_thread(g, static_cast<i64>(@));", c)) {
                p_.listeners.back().step = step_number(number(c[0]));
            } else if (is_fixed(line) || match(line, "for (int i = 0; i < @; ++i) {", c) || line.starts_with("(void)g;")) {
                continue;
            } else if (match(line, "if (~) {", c)) {
                ClientProgram::Listener& one = p_.listeners.back();
                read_test(c[0], one.actor, one.component, one.gate);
            } else if (match(line, "++g->data->@;", c) || match(line, "s->event_sentinel = &g->data->@;", c)) {
                if (counters_.at(std::string(c[0])) + 1 != p_.listeners.size()) throw Refused{"a listener that counts for another"};
                if (line.starts_with("s->")) p_.listeners.back().once = false;
            } else {
                refuse_text(line);
            }
        }
    }

    void read_entries() {
        using When = ClientProgram::When;
        Captures c;
        const auto read = [&](std::string_view function, When when) {
            u64 checkpoint = 0;
            for (const std::string_view line : body(function)) {
                if (match(line, "if (!g->loadedsave && static_cast<u64>(name) == @) {", c)) checkpoint = number(c[0]);
                else if (match(line, "start_thread(g, static_cast<i64>(@));", c) || match(line, "start_thread(g, static_cast<i64>(@))->initializeinprogress = true;", c) ||
                         match(line, "if (EXECUTION_THREAD* t = start_thread(g, static_cast<i64>(@))) execute_thread(*t);", c))
                    p_.entries.push_back({when, checkpoint, step_number(number(c[0]))});
                else if (line.find("start_thread") != std::string_view::npos) refuse_text(line);
            }
        };
        read("init_run_initialize_threads", When::Initialize);
        read("init_autorun", When::Autorun);
        read("init_run", When::Run);
        read("init_checkpoint", When::Checkpoint);
    }

    // The writes that come from outside the script: a variable's second name, and the threads such a write starts.
    void read_outside_writes() {
        Captures c;
        constexpr std::string_view kById = "static_cast<u64>(id) == ", kWatch = "if (d->save_counter_";
        for (const std::string_view line : body("script_set_variable")) {
            if (!line.starts_with("if (static_cast<u64>(type) == ")) continue;
            if (const auto by_id = line.find(kById); by_id != std::string_view::npos) {
                std::optional<std::size_t> target;
                for (std::size_t at = line.find("d->"); at != std::string_view::npos; at = line.find("d->", at + 1)) {
                    const std::string_view rest = line.substr(at + 3);
                    if (const auto v = variables_.find(rest.substr(0, rest.find_first_of(" .,)"))); v != variables_.end()) target = v->second;
                }
                if (!target) refuse_text(line);
                const std::string_view id = line.substr(by_id + kById.size());
                p_.variables[*target].has_id = true;
                p_.variables[*target].id = number(id.substr(0, id.find(')')));
            }
            for (std::size_t at = line.find(kWatch); at != std::string_view::npos; at = line.find(kWatch, at + 1)) {
                std::string_view part = line.substr(at);
                part = part.substr(0, part.find(" } }") + 4);
                if (!match(part, "if (d->@ < @ && d->@ != ~) { EXECUTION_THREAD* s = start_thread(g, static_cast<i64>(@)); if (s) { ~} }", c)) refuse_text(part);
                p_.watches[watch(c[0], c[1], c[2], c[4])].from_outside = true;
            }
        }
    }

    u64 watch(std::string_view counter, std::string_view limit, std::string_view member, std::string_view start) {
        const auto [at, fresh] = watch_counters_.emplace(counter, p_.watches.size());
        if (fresh) p_.watches.push_back({variable_number(member), step_number(number(start)), static_cast<u32>(number(limit)), false});
        return at->second;
    }

    // A step reads the parameters of the function whose start leads to it, so its own text says only where they lie.
    void find_block_owners() {
        std::vector<std::vector<u64>> next(p_.steps.size());
        for (const auto& e : p_.exits) next[e.from].push_back(e.to);
        Captures c, n;
        for (std::size_t k = 0; k < p_.steps.size(); ++k)
            for (const std::string_view line : body(step_names_.at(p_.steps[k].id)))
                if (match(line, "static constexpr i64 nodes[] = {~};", c))
                    for (const std::string_view one : split(c[0], ','))
                        if (match(one, "static_cast<i64>(@)", n)) next[k].push_back(step_number(number(n[0])));
        for (std::size_t f = 0; f < p_.functions.size(); ++f) {
            std::vector<u64> open;
            if (p_.functions[f].start != kNoStep) open.push_back(p_.functions[f].start);
            if (p_.functions[f].full_running != 0 && p_.functions[f].full_start != kNoStep) open.push_back(p_.functions[f].full_start);
            while (!open.empty()) {
                const u64 at = open.back();
                open.pop_back();
                if (step_function_[at]) continue;
                step_function_[at] = f;
                open.insert(open.end(), next[at].begin(), next[at].end());
            }
        }
        for (std::size_t k = 0; k < p_.steps.size(); ++k) {
            const std::string& name = step_names_.at(p_.steps[k].id);
            for (const std::string& part : {name, name + "_node"})
                for (const std::string_view line : body(part))
                    for (std::size_t at = line.find("expression_"); at != std::string_view::npos; at = line.find("expression_", at + 1))
                        if (const auto v = value_blocks_.find(line.substr(at, line.find('(', at) - at)); v != value_blocks_.end()) value_function_[v->second] = step_function_[k];
        }
    }

    // ------------------------------------------------------------------ values

    u64 emit(std::string_view name, std::vector<u64> args = {}, std::string bytes = {}) {
        const u8 op = op_number(name);
        code_->push_back({op, std::move(args), std::move(bytes)});
        if (kOps[op].result == 'k') return asks_++;
        if (kOps[op].result == '-') return 0;
        value_types_.push_back(kOps[op].result);
        return value_types_.size() - 1;
    }
    u64 typed(u64 value, char type) {
        value_types_[value] = type;
        return value;
    }

    void start_code(ClientCode& code, std::optional<std::size_t> function) {
        code_ = &code;
        here_function_ = function;
        locals_.clear();
        inputs_.clear();
        value_types_.clear();
        asks_ = 0;
    }

    std::string literal(std::string_view name, u64 size) const { return literals_.at(std::string(name)).substr(0, size); }

    static char part_type(char whole, u64 part) { return part == kWholePart ? whole : whole == 'a' ? 'q' : 'f'; }
    static bool has_lanes(char type) { return type == '2' || type == '3' || type == '4'; }

    // A parameter by where it lies in its function's block. A step that nothing leads to names no function: then any
    // function with such a parameter will do, and check_parameters makes sure that nothing does lead to it.
    // The first of several reals lies where the whole does; `wanted` says which of the two is meant.
    std::vector<u64> parameter(u64 at, char wanted) const {
        for (const auto& [name, block] : parameter_blocks_) {
            if (here_function_ && block.function != here_function_) continue;
            const auto& params = p_.functions[block.function].params;
            for (std::size_t k = params.size(); k-- > 0;) {
                if (at < block.at[k]) continue;
                const u64 inside = at - block.at[k];
                const char whole = kKinds[params[k].kind].type;
                const bool lane = has_lanes(whole) && (wanted == 'f' || wanted == 'i');
                const u64 part = inside == 0 && !lane ? u64{kWholePart} : inside / 4;
                const bool fits = inside < kKinds[params[k].kind].size && inside % 4 == 0;
                if (fits && (here_function_ || wanted == '?' || lane || part_type(whole, part) == wanted)) return {block.function, k, part};
                break;
            }
        }
        throw NoParameter{{"a parameter that is not the function's"}};
    }

    u64 read_parameter(u64 at, char wanted = '?') {
        const auto p = parameter(at, wanted);
        const char type = part_type(kKinds[p_.functions[p[0]].params[p[1]].kind].type, p[2]);
        return p[2] == kWholePart ? typed(emit("param", {p[0], p[1]}), type) : typed(emit("param.part", p), type);
    }

    // A real of several is also copied as a whole number; the file says what it is.
    std::string_view stored_type(u64 at, std::string_view type) const {
        if (type_letter(type) != 'i') return type;
        const auto p = parameter(at, 'i');
        return has_lanes(kKinds[p_.functions[p[0]].params[p[1]].kind].type) ? "float" : type;
    }

    void store_parameter(u64 at, u64 value) {
        const auto p = parameter(at, value_types_[value]);
        emit("store.param", {p[0], p[1], p[2], value});
    }

    // Steps may be shared, but the parameters they use must lie at the same place in every function that leads to them,
    // and a start outside all functions has none.
    void check_parameters() const {
        std::vector<std::vector<u64>> next(p_.steps.size());
        for (const auto& e : p_.exits) next[e.from].push_back(e.to);
        const u8 spawn = op_number("spawn"), value = op_number("value");
        const std::set<u8> uses{op_number("param"), op_number("param.part"), op_number("store.param")};
        for (std::size_t k = 0; k < p_.steps.size(); ++k)
            for (const ClientInstruction& i : p_.steps[k].code)
                if (i.op == spawn) next[k].push_back(i.args[0]);
        const auto check = [&](const ClientCode& code, const ClientProgram::Function* f) {
            for (const ClientInstruction& i : code) {
                if (!uses.contains(i.op)) continue;
                const auto& named = p_.functions[i.args[0]].params;
                bool same = f != nullptr && f->params.size() > i.args[1];
                for (std::size_t k = 0; same && k <= i.args[1]; ++k) same = f->params[k].kind == named[k].kind;
                if (!same) throw Refused{"a step that uses a parameter and is reached without it"};
            }
        };
        const auto follow = [&](std::vector<u64> open, const ClientProgram::Function* f) {
            std::vector<bool> seen(p_.steps.size());
            while (!open.empty()) {
                const u64 at = open.back();
                open.pop_back();
                if (at == kNoStep || seen[at]) continue;
                seen[at] = true;
                if (only_ends_.contains(at)) throw Refused{"a step that uses a parameter and is reached without it"};
                check(p_.steps[at].code, f);
                for (const ClientInstruction& i : p_.steps[at].code)
                    if (i.op == value) check(p_.values[i.args[0]], f);
                open.insert(open.end(), next[at].begin(), next[at].end());
            }
        };
        std::vector<u64> outside;
        for (const auto& e : p_.entries) outside.push_back(e.step);
        for (const auto& l : p_.listeners) outside.push_back(l.step);
        for (const auto& w : p_.watches) outside.push_back(w.step);
        follow(std::move(outside), nullptr);
        for (const auto& f : p_.functions) follow(f.full_running != 0 ? std::vector{f.start, f.full_start} : std::vector{f.start}, &f);
    }

    static u64 part_number(std::string_view part) {
        static constexpr std::string_view parts[] = {"x", "y", "z", "w", "nodeid", "assettype", "assetname", "elementname", "elementtype"};
        const auto at = std::ranges::find(parts, part);
        if (at == std::end(parts)) throw Refused{"the part " + std::string(part)};
        return static_cast<u64>(at - parts);
    }

    u64 read_variable(std::string_view name) {
        const std::size_t dot = name.find('.');
        if (dot == std::string_view::npos) return typed(emit("var", {variable_number(name)}), kKinds[variable(name).kind].type);
        const u64 part = part_number(name.substr(dot + 1));
        return typed(emit("var.part", {variable_number(name.substr(0, dot)), part}), part < 4 ? 'f' : 'q');
    }

    // The module binds the types of questions that no step leads to as well. The file has no use for them.
    void drop_unasked_types() {
        const u8 ask = op_number("ask");
        std::vector<std::optional<u64>> place(p_.expression_types.size());
        std::vector<ClientProgram::ExpressionType> asked;
        for (ClientCode& code : p_.values)
            for (ClientInstruction& i : code) {
                if (i.op != ask) continue;
                auto& at = place[i.args[0]];
                if (!at) {
                    at = asked.size();
                    asked.push_back(p_.expression_types[i.args[0]]);
                }
                i.args[0] = *at;
            }
        for (const auto& type : asked)
            for (const auto& input : type.inputs)
                if (input.type == kNoType) throw Refused{"a question with an input that nothing sets"};
        p_.expression_types = std::move(asked);
    }

    std::vector<u64> result_of(std::string_view block, std::string_view member, u64 part) const {
        const std::size_t f = parameter_blocks_.at(std::string(block)).function;
        const auto& params = p_.functions[f].params;
        const auto at = std::ranges::find(params, hex_tail(member), &ClientProgram::Param::name);
        if (at == params.end()) throw Refused{"the parameter " + std::string(member)};
        return {f, static_cast<u64>(at - params.begin()), part};
    }

    u64 read_result(const std::vector<u64>& place) {
        return typed(emit("result", place), part_type(kKinds[p_.functions[place[0]].params[place[1]].kind].type, place[2]));
    }

    static bool is_whole_type(std::string_view type) {
        return type == "unsigned" || type == "unsigned int" || type == "int" || type == "i64" || type == "u64" || type == "unsigned long long";
    }

    // A value and, where the text has it, the wait that follows it.
    u64 value_then_delay(std::string_view e, std::string_view type) {
        constexpr std::string_view kDelay = "; if (t.needsdelayinit) return -1";
        const bool delayed = e.ends_with(kDelay);
        if (delayed) e.remove_suffix(kDelay.size());
        const u64 value = source(e, type);
        if (delayed) emit("delay");
        return value;
    }

    // What a condition asks: whether any bit of a whole number is set, whether a real isn't 0.
    u64 as_flag(u64 value) {
        switch (value_types_[value]) {
            case 'i': return emit("i.ne", {value, emit("const.i", {0})});
            case 'q': return emit("q.ne", {value, emit("const.q", {0})});
            case 'f': return emit("f.ne", {value, emit("const.f", {0})});
            default: return value;
        }
    }
    u64 condition(std::string_view e) { return as_flag(source(e, "unsigned char")); }

    // The value of an expression that is stored as `type`.
    u64 source(std::string_view e, std::string_view type) {
        e = trimmed(e);
        if (const auto at = locals_.find(e); at != locals_.end()) return at->second;
        for (const ReadForm& r : kReads)
            if (r.text == e) return emit(r.op);
        if (e == "static_cast<unsigned>(t.iteratorcount)") return emit("thread.loop");
        if (const auto made = operation(e, type)) return *made;
        Captures c;
        if (match(e, "xf_bits(@)", c)) return emit("const.f", {number(c[0])});
        if (match(e, "string_t{~}", c)) return emit("const.s", {text(until_zero(unquoted(c[0])))});
        if (match(e, "actor_var_t{-1, -1, 0xFFFF, ~}", c)) return emit("a.named", {source(c[0], "u64")});
        if (match(e, "@(t)", c) && value_blocks_.contains(c[0])) return typed(emit("value", {value_block(c[0])}), type_letter(result_type(c[0])));
        if (match(e, "d->@", c) || match(e, "t.graph->data->@", c)) return read_variable(c[0]);
        if (match(e, "text_param(static_cast<const unsigned char*>(t.functioncalldata) + @)", c) || match(e, "*(static_cast<const unsigned char*>(t.functioncalldata) + @)", c) ||
            match(e, "*reinterpret_cast<const ~*>(static_cast<const unsigned char*>(t.functioncalldata) + @)", c) ||
            match(e, "*reinterpret_cast<const ~*>(static_cast<const char*>(t.functioncalldata) + @)", c))
            return read_parameter(number(c.back()), type != "auto" && !type.empty() ? type_letter(type) : c.size() == 2 ? type_letter(c[0]) : '?');
        if (match(e, "reinterpret_cast<const unsigned int*>(&reinterpret_cast<const @*>(nb + 16)->@)[@]", c)) return read_result(result_of(c[0], c[1], number(c[2])));
        if (match(e, "reinterpret_cast<const @*>(nb + 16)->@", c)) return read_result(result_of(c[0], c[1], kWholePart));
        if (match(e, "static_cast<~>(~)", c) || match(e, "*reinterpret_cast<const ~*>(&~)", c)) {
            // the graph's own types already say what is stored, so a cast only has work where it narrows or converts
            const std::string to(c[0]);
            const bool reads_bytes = e.front() == '*';
            const u64 value = source(c[1], type == "auto" ? std::string_view(to) : type);
            const char from = value_types_[value];
            if (!reads_bytes && from == 'q' && (to == "unsigned" || to == "int")) return emit("q.low", {value});
            if (!reads_bytes && ((from == 'f' && is_whole_type(to)) || (from != 'f' && from != '?' && to == "float"))) refuse_text(e);
            return value;
        }
        if (e.starts_with('!')) return emit("not", {condition(e.substr(1))});
        if (e == "true" || e == "false") return emit("const.b", {e == "true" ? 1u : 0u});
        if (e.empty() || (e.front() != '-' && std::isdigit(static_cast<unsigned char>(e.front())) == 0)) refuse_text(e);
        const u64 bits = number(e);
        if (type == "unsigned char" || type == "bool") return emit("const.b", {bits & 0xff});
        if (type == "unsigned" || type == "unsigned int" || type == "int") return emit("const.i", {bits & 0xffffffffu});
        if (type == "float") return emit("const.f", {bits & 0xffffffffu});
        return emit("const.q", {bits});
    }

    std::optional<u64> operation(std::string_view e, std::string_view type) {
        std::string form;
        std::vector<u64> used;
        for (std::size_t at = 0; at < e.size();) {
            std::size_t end = at;
            while (end < e.size() && (std::isalnum(static_cast<unsigned char>(e[end])) != 0 || e[end] == '_')) ++end;
            if (end == at) {
                form += e[at++];
                continue;
            }
            const auto local = locals_.find(e.substr(at, end - at));
            if (local == locals_.end()) {
                form += e.substr(at, end - at);
            } else {
                form += '$';
                used.push_back(local->second);
            }
            at = end;
        }
        if (used.empty()) return std::nullopt;
        const char of = value_types_[used[0]];
        if (form == "(static_cast<void>($), $)") return used[1];   // the first is worked out anyway
        if (form == "($ ? $ : $)") return typed(emit("select", used), value_types_[used[1]]);
        if (type == "unsigned char" && form == "!$") return emit("not", {as_flag(used[0])});
        if (type == "unsigned char") {
            // the same sign compares reals, whole numbers and hashes
            static constexpr std::string_view signs[] = {"($ == $)", "($ != $)", "($ > $)", "($ >= $)", "($ < $)", "($ <= $)"};
            static constexpr std::string_view whole[] = {"i.eq", "i.ne", "i.ugt", "i.uge", "i.ult", "i.ule"};
            static constexpr std::string_view real[] = {"", "f.ne", "f.gt", "f.ge", "", ""}, hash[] = {"q.eq", "q.ne", "", "", "", ""};
            for (std::size_t k = 0; k < std::size(signs); ++k) {
                if (form != signs[k]) continue;
                const std::string_view op = of == 'i' ? whole[k] : of == 'f' ? real[k] : of == 'q' ? hash[k] : std::string_view{};
                if (op.empty()) refuse_text(e);
                return emit(op, used);
            }
        }
        if (type == "unsigned" && form == "static_cast<unsigned>($)" && of == 'b') return emit("b.to_i", used);
        if (type == "unsigned" && form == "static_cast<unsigned>(static_cast<int>($))" && of == 'f') return emit("f.to_i", used);
        const std::string whole_form = std::string(type) + " " + form;
        for (const OperatorForm& f : kForms) {
            if (f.form != whole_form) continue;
            std::vector<u64> operands(static_cast<std::size_t>(1 + *std::ranges::max_element(f.order) - '0'));
            for (std::size_t k = 0; k < used.size(); ++k) operands[static_cast<std::size_t>(f.order[k] - '0')] = used[k];
            for (std::size_t k = 0; k < used.size(); ++k)
                if (operands[static_cast<std::size_t>(f.order[k] - '0')] != used[k]) refuse_text(e);
            return emit(f.op, operands);
        }
        return std::nullopt;
    }

    std::string_view result_type(std::string_view accessor) const {
        const auto at = functions_.find(accessor);
        if (at == functions_.end()) throw Refused{"the value " + std::string(accessor)};
        const std::string_view head = lines_[at->second.first - 1];
        const std::string_view type = head.substr(7, head.find(" expression_") - 7);
        return type == "u64" ? "unsigned long long" : type;
    }

    static char type_letter(std::string_view type) {
        return type == "float" ? 'f' : type == "unsigned" || type == "int" || type == "unsigned int" ? 'i' : type == "unsigned char" || type == "bool" ? 'b'
             : type == "string_t" ? 's' : type == "actor_var_t" ? 'a' : type == "real2_t" ? '2' : type == "real3_t" ? '3'
             : type == "real4_t" || type == "rotation_t" ? '4' : type == "assetelement_t" ? 'e' : 'q';
    }

    // `const <type> <name> = <value>`; the type may have spaces in it.
    bool declaration(std::string_view s) {
        Captures c;
        if (!s.starts_with("const ")) return false;
        s.remove_prefix(6);
        const std::size_t equals = s.find(" = ");
        if (equals == std::string_view::npos) return false;
        const std::size_t space = s.rfind(' ', equals - 1);
        if (space == std::string_view::npos) return false;
        const std::string_view type = s.substr(0, space), name = s.substr(space + 1, equals - space - 1);
        const u64 value = source(s.substr(equals + 3), type);
        if (type != "auto") value_types_[value] = type_letter(type);
        locals_[std::string(name)] = value;
        return true;
    }

    // ------------------------------------------------------------------ the game's log

    bool trace(std::string_view s) {
        Captures c;
        if (!match(s, "reinterpret_cast<void (*)(const char*, int, const char*, ...)>(write_log)(t.graph->name, ~)", c)) return false;
        const auto args = split(c[0], ',');
        std::vector<u64> values;
        for (std::size_t k = 2; k < args.size(); ++k) values.push_back(trace_argument(args[k]));
        for (const u64 v : values) emit("trace.arg", {v});
        emit("trace", {number(args.at(0)), text(unquoted(args.at(1)))});
        return true;
    }

    u64 trace_argument(std::string_view e) {
        Captures c;
        if (e.starts_with('"')) return emit("const.s", {text(unquoted(e))});
        if (match(e, "reinterpret_cast<const char*>(&@)", c)) return source(c[0], "string_t");
        if (match(e, "*reinterpret_cast<const ~*>(reinterpret_cast<const char*>(&t.graph->data->@) + @)", c)) {
            const u64 at = number(c[2]);
            if (at == 0) return read_variable(c[1]);
            if (at == 16 && kKinds[variable(c[1]).kind].type == 'a') return read_variable(std::string(c[1]) + ".nodeid");
            if (at < 16 && at % 4 == 0) return read_variable(std::string(c[1]) + "." + "xyzw"[at / 4]);
            refuse_text(e);
        }
        if (match(e, "*reinterpret_cast<const ~*>(&n.@)", c)) return inputs_.at(std::string(c[1]));
        if (match(e, "static_cast<~>(~)", c)) return trace_argument(c[1]);
        return source(e, "unsigned");
    }

    // ------------------------------------------------------------------ value blocks

    struct Ask {
        u64         number;
        std::string type;
    };

    void translate_value(std::size_t index) {
        start_code(p_.values[index], value_function_[index]);
        const Body lines = body(value_names_[index]);
        const std::string result(result_type(value_names_[index]));
        Named<Ask> asks;
        Named<std::string> types;   // node -> its type, which the call after the inputs says
        Named<char> outputs;
        std::vector<Named<u64>> scopes;
        Captures c;
        for (const std::string_view line : lines)
            if (match(line, "~::function__(t, ob_@, in_@, &~::Get);", c)) types[std::string(c[1])] = std::string(c[0]);

        for (at_ = 0; at_ < lines.size(); ++at_) {
            const std::string_view line = lines[at_];
            if (line == "EXECUTION_DATA* d = t.graph->data;" || match(line, "alignas(16) unsigned char ob_@[768];", c) || 
                match(line, "static const unsigned char @[~] = {~};", c)) continue;
            if (line == "{") {
                scopes.push_back(locals_);
            } else if (line == "}") {
                if (scopes.empty()) refuse_text(line);
                locals_ = scopes.back();
                scopes.pop_back();
            } else if (match(line, "ExprInput in_@[@];", c)) {
                const std::string& type = types.at(std::string(c[0]));
                asks[std::string(c[0])] = {emit("ask", {expression_types_.at(type)}), type};
            } else if (match(line, "in_@[@].valtype = @;", c)) {
                const Ask& ask = asks.at(std::string(c[0]));
                auto& input = p_.expression_types[expression_types_.at(ask.type)].inputs.at(number(c[1]));
                const u8 valtype = static_cast<u8>(number(c[2]));
                if (input.type != kNoType && input.type != valtype) throw Refused{"an input asked for as two types"};
                input.type = valtype;
                const auto width = input_widths_.find({ask.type, number(c[1]), valtype});
                input.width = width != input_widths_.end() ? width->second : value_width(valtype);
            } else if (match(line, "~::function__(t, ob_@, in_@, &~::Get);", c)) {
                emit("ask.run", {asks.at(std::string(c[1])).number});
            } else if (match(line, "~ o_@{};", c)) {
                outputs["o_" + std::string(c[1])] = type_letter(c[0]);
            } else if (match(line, "~::@_func(ob_@, ~::@_offset, &@);", c)) {
                const Ask& ask = asks.at(std::string(c[2]));
                const std::string name(c[5]);
                locals_[name] = typed(emit("out", {ask.number, ports_.at(ask.type).at(std::string(c[1]))}), outputs.at(name));
            } else if (line == "{ ExprInput lane;") {
                // the next line fills the lane, the one after it says which one it is
                if (at_ + 2 >= lines.size() || !match(lines[at_ + 2], "copy_bytes(in_@[@].bytes + @, lane.bytes, 4); }", c)) refuse_text(line);
                const Ask& ask = asks.at(std::string(c[0]));
                fill(lines[at_ + 1], "lane", ask.number, input_port(ask, c[1]), number(c[2]) / 4);
                at_ += 2;
            } else if (const std::size_t in = line.find("in_0x"); in != std::string_view::npos && line.find("].bytes") != std::string_view::npos) {
                const std::size_t open = line.find('[', in), close = line.find(']', in);
                const Ask& ask = asks.at(std::string(line.substr(in + 3, open - in - 3)));
                fill(line, std::string(line.substr(in, close + 1 - in)), ask.number, input_port(ask, line.substr(open + 1, close - open - 1)), kWholePart);
            } else if (match(line, "return ~;", c)) {
                emit("ret", {source(c[0], result)});
            } else if (const std::string_view statement_text = line.substr(0, line.size() - 1); !trace(statement_text) && !declaration(statement_text)) {
                refuse_text(line);
            }
        }
    }

    u64 input_port(const Ask& ask, std::string_view slot) const { return ports_.at(ask.type).at("#" + std::string(slot)); }

    // One line that fills `slot`.bytes of an input.
    void fill(std::string_view line, const std::string& slot, u64 ask, u64 name, u64 part) {
        Captures c;
        std::string s(line);
        const std::string target = slot + ".bytes";
        const std::size_t at = s.find(target);
        if (at == std::string::npos) refuse_text(s);
        std::size_t end = at + target.size();
        if (s.compare(end, 3, " + ") == 0) {
            const std::size_t comma = s.find(',', end);
            const u64 offset = number(std::string_view(s).substr(end + 3, comma - end - 3));
            if (offset != 0) part = offset / 4;
            end = comma;
        }
        s.replace(at, end - at, "TO");
        const auto put = [&](u64 value) { emit("in", {ask, name, part, value}); };
        if (match(s, "copy_bytes(TO, &d->@, @);", c)) put(read_variable(c[0]));
        else if (match(s, "copy_bytes(TO, &@, @);", c)) put(source(c[0], "auto"));
        else if (match(s, "copy_bytes(TO, @, @);", c)) emit("in.bytes", {ask, name, part}, literal(c[0], number(c[1])));
        else if (match(s, "{ const char* p = reinterpret_cast<const char*>(@); copy_bytes(TO, &p, 8); }", c)) emit("in.text", {ask, name, text(until_zero(literals_.at(std::string(c[0]))))});
        else if (s == "{ const actor_var_t a{-1, -1, 0xFFFF, -1}; copy_bytes(TO, &a, 24); }") put(emit("const.a", {~u64{0}}));
        else if (match(s, "{ actor_var_t a{-1, -1, 0xFFFF, -1}; a.nodeid = static_cast<i64>(@); copy_bytes(TO, &a, 24); }", c)) put(emit("const.a", {number(c[0])}));
        else if (match(s, "{ const float v[] = {~}; copy_bytes(TO, v, @); }", c)) {
            const auto lanes = split(c[0], ',');
            for (std::size_t k = 0; k < lanes.size(); ++k) emit("in", {ask, name, k, source(lanes[k], "float")});
        } else if (match(s, "{ const ~ = ~; copy_bytes(TO, &@, @); }", c)) put(source(c[1], "auto"));
        else refuse_text(line);
    }

    // ------------------------------------------------------------------ steps

    static u64 pin(std::string_view s) {
        Captures c;
        return number(match(s, "static_cast<i64>(@)", c) ? c[0] : s);
    }

    void translate_step(std::size_t index) {
        const std::string& name = step_names_.at(p_.steps[index].id);
        start_code(p_.steps[index].code, step_function_[index]);
        switch_key_.reset();
        loop_test_.reset();
        loop_bound_.reset();
        xcall_ = 0;
        Body lines = body(name);
        if (name.starts_with("execute_timeline_")) {
            read_clip(lines, index);
            lines = body(name + "_node");
        }
        if (lines.empty()) throw Refused{"a step without a body"};
        if (lines == Body{"return 0;"} && empty_shuffles_.contains(p_.steps[index].id)) {
            emit("shuffle", {0, 0});
            return;
        }
        static const std::vector<Frame> frames = [] {
            std::vector<Frame> all = expanded(kFrames);
            std::ranges::move(expanded(kListenerFrames), std::back_inserter(all));
            return all;
        }();
        framed_ = in_frames(lines, frames);
        for (at_ = 0; at_ < lines.size(); ++at_) step_line(lines);
        // an opened call or event has to go out
        const auto has = [&](std::string_view op) { return std::ranges::find(*code_, op_number(op), &ClientInstruction::op) != code_->end(); };
        const auto says = [&](std::string_view line) { return std::ranges::find(lines, line) != lines.end(); };
        if (has("call") != has("call.run") || has("xcall") != has("xcall.run")) throw Refused{"a call that is never made"};
        if (says("EXECUTION_GRAPH_EVENT ev;") && !has("send") && !has("send.one") && !says("(void)ev;"))
            throw Refused{"an event that is never sent"};
    }

    // A changed wire can leave a step of a function that nothing leads to any more, and its parameters without a place.
    // It never runs, so it only has to end; check_parameters makes sure that nothing does lead to it.
    void translate_step_or_end(std::size_t index) {
        const std::size_t listeners = p_.listeners.size();
        try {
            translate_step(index);
        } catch (const NoParameter&) {
            if (step_function_[index] || p_.listeners.size() != listeners) throw;
            start_code(p_.steps[index].code, std::nullopt);
            p_.steps[index].code.clear();
            emit("leave", {0});
            only_ends_.insert(index);
        }
    }

    // ------------------------------------------------------------------ groups of lines (client_program_frames.hpp)

    using Frame = std::vector<std::string>;

    static std::vector<Frame> expanded(std::span<const std::string_view> templates) {
        std::vector<Frame> all;
        for (const std::string_view t : templates) {
            Frame with, without;
            for (const auto part : std::views::split(t, '\n')) {
                std::string line(part.begin(), part.end());
                const char mark = line.front();
                if (mark == '?' || mark == '!') line.erase(0, 1);
                if (mark != '!') with.push_back(line);
                if (mark != '?') without.push_back(line);
            }
            if (with != without) all.push_back(std::move(without));
            all.push_back(std::move(with));
        }
        return all;
    }

    // `same` is what '#' stands for in this group, once a line has said it.
    bool is_frame_line(std::string_view line, const std::string& wanted, std::string& same) const {
        if (wanted.find_first_of("@~#%") == std::string::npos) return line == wanted;
        std::string pattern = wanted;
        if (const auto threads = pattern.find("%;"); threads != std::string::npos) pattern.replace(threads, 1, std::to_string(p_.threads));
        Captures c;
        if (const auto first = pattern.find('#'); first != std::string::npos && same.empty()) {
            std::string open = pattern;
            std::ranges::replace(open, '#', '@');
            if (!match(line, open, c)) return false;
            same = c[static_cast<std::size_t>(std::count_if(pattern.begin(), pattern.begin() + static_cast<std::ptrdiff_t>(first), [](char ch) { return ch == '@' || ch == '~'; }))];
        }
        for (std::size_t at = pattern.find('#'); at != std::string::npos; at = pattern.find('#', at + same.size())) pattern.replace(at, 1, same);
        return match(line, pattern, c);
    }

    // How many lines from `at` on are this group; 0 when they aren't.
    std::size_t frame_length(const Body& lines, std::size_t at, const Frame& frame) const {
        std::string same;
        bool others = false;
        std::size_t k = at;
        for (const std::string& wanted : frame) {
            if (wanted == "...") {
                others = true;
                continue;
            }
            for (;; ++k) {
                if (k == lines.size()) return 0;
                if (is_frame_line(lines[k], wanted, same)) break;
                if (!others || is_fixed(lines[k])) return 0;
            }
            others = false;
            ++k;
        }
        return k - at;
    }

    std::vector<bool> in_frames(const Body& lines, const std::vector<Frame>& frames) const {
        std::vector<bool> inside(lines.size());
        for (std::size_t at = 0; at < lines.size();) {
            std::size_t length = 0;
            for (const Frame& f : frames) length = std::max(length, frame_length(lines, at, f));
            for (std::size_t k = 0; k < length; ++k) inside[at + k] = true;
            at += std::max<std::size_t>(length, 1);
        }
        return inside;
    }

    // Lines that only a group explains.
    static bool needs_frame(std::string_view line) {
        Captures c;
        if (is_fixed(line)) return true;
        static constexpr std::string_view patterns[] = {
            "c->currentnode = next_node(t.currentnode, @);", "++t.data->@;", "c->@ = &t.data->@;", "if (t.data->@ == 0) t.spawnedthread = -1;",
            "if (t.data->@ != 0) return -1;", "if (t.data->@ > 0) return -1;", "for (int i = 0; i < @; ++i) {", "while (*index < @) {",
            "if (*run >= ~) return 1;", "const bool loops = ~;", "if (!loops) return 1;", "d->event_@ = 0;", "if (!d->event_@) return -1;", "--d->event_@;",
            "ev.name = ~;", "ev.actor = ~;", "ev.component = ~;", "ev.userdata = ~;", "if (g->data->@ < @) {", "++g->data->@;", "s->event_sentinel = &g->data->@;",
            "*reinterpret_cast<u64*>(nb + 8) = @;", "c->currentnode = static_cast<i64>(@);", "@* args = reinterpret_cast<@*>(nb + 16);",
            "if (!ext_exists(~", "ext_reserveslot(~", "ext_call(~", "*reinterpret_cast<u64*>(nb) = @;", "const i64 r = n.Execute(t);",
            "static constexpr @ @[] = {~};", "const u64 key = ~;", "static const u64 cases[][2] = {~};",
        };
        return std::ranges::any_of(patterns, [&](std::string_view p) { return match(line, p, c); });
    }

    void read_clip(const Body& lines, u64 index) {
        Captures c;
        ClientProgram::Clip clip{index, 0, 0, 0};
        static const std::vector<Frame> frames = expanded(kClipFrames);
        if (lines.empty() || frame_length(lines, 0, frames[0]) != lines.size() || lines[5] != step_names_.at(p_.steps[index].id) + "_node(t);") throw Refused{"another way to run a clip"};
        for (const std::string_view line : lines) {
            if (match(line, "if (t.endtime == -1) t.endtime = t.timelinestarttime + static_cast<i64>(@);", c)) clip.end_us = static_cast<i64>(number(c[0]));
            else if (match(line, "if (t.starttime == -1) t.starttime = t.timelinestarttime + static_cast<i64>(@);", c)) clip.start_us = static_cast<i64>(number(c[0]));
            else if (match(line, "t.overridetime = static_cast<i64>(@);", c)) clip.length_us = static_cast<i64>(number(c[0]));
        }
        p_.clips.push_back(clip);
    }

    // Whether the step's last instruction already says how the step is left.
    bool has_left() const {
        static const std::set<std::string_view> last = {"leave", "pick", "hold_until", "wait.event", "switch", "random", "toggle", "limit", "shuffle", "join",
                                                        "while", "while.if", "for", "repeat", "repeat.ever", "spawn.run", "run", "call.run", "missing"};
        return !code_->empty() && last.contains(kOps[code_->back().op].name);
    }

    void step_line(const Body& lines) {
        const std::string_view line = lines[at_];
        Captures c;
        if (!framed_[at_] && needs_frame(line)) refuse_text(line);
        if (is_fixed(line) || line == "(void)ev;") return;
        if (line == "return 0;") {
            if (!has_left() || kOps[code_->back().op].name == "call.run") emit("leave", {0});
        } else if (line == "return -1;" || line == "return 1;") {
            if (!has_left()) refuse_text(line);
        } else if (line == "return n.Execute(t);") {
            // the game prints these without a look; the generator leaves an empty one out
            if (type_.starts_with("DEBUGPRINT") && type_ != "DEBUGPRINTLISTNODE") {
                const u64 input = static_cast<u64>(rad_hash(type_ == "DEBUGPRINTNODE" ? "nodeauthor" : "message"));
                const auto fills = [&](const ClientInstruction& i) { return kOps[i.op].name.starts_with("set") && i.args[0] == input; };
                if (std::ranges::none_of(*code_, fills)) emit("set.text", {input, text("")});
            }
            emit("run");
        } else if (line == "const i64 r = n.Execute(t);") {
            emit("run.clip");
        } else if (match(line, "~ n{};", c)) {
            type_ = std::string(c[0]);
            if (const auto type = step_types_.find(type_); type != step_types_.end()) {
                emit("new", {type->second});
            } else {
                // the script never asks the game for this step's function, so nothing can run it
                emit("missing");
                at_ = lines.size();
            }
        } else if (match(line, "const float frame = static_cast<float>(t.graph->gametime - t.timelinestarttime) * @ / 1e6f;", c)) {
            clip_fps_ = real_bits(c[0]);
        } else if (match(line, "static const float @[] = {~};", c)) {
            std::vector<u32>& keys = curve_keys_[std::string(c[0])];
            keys.clear();
            for (const std::string_view k : split(c[1], ',')) keys.push_back(real_bits(k));
        } else if (!call_line(line) && !argument_line(line) && !leave_line(lines) && !thread_line(lines) && !event_line(lines)) {
            statements(line);
        }
    }

    // The ways to leave a step.
    bool leave_line(const Body& lines) {
        const std::string_view line = lines[at_];
        constexpr std::string_view kNoKey = "if (key == ~0ull) return ";
        Captures c;
        if (line == "if (t.endtime > 0 && t.endtime <= t.graph->gametime) return 0;") {
            emit("leave.past", {0});
        } else if (match(line, "if (t.endtime > 0) return ~;", c)) {
            emit("leave.ending", {pin(c[0])});
        } else if (match(line, "return t.starttime % @;", c)) {
            emit("random", {number(c[0])});
        } else if (match(line, "return ~ ? ~ : ~;", c)) {
            const u64 test = condition(c[0]);
            if (c[2] == "-1") emit("hold_until", {test, pin(c[1])});
            else emit("pick", {test, pin(c[1]), pin(c[2])});
        } else if (match(line, "const u64 key = static_cast<u64>(~);", c)) {
            switch_key_ = source(c[0], "u64");
        } else if (line.starts_with(kNoKey)) {
            switch_empty_ = pin(line.substr(kNoKey.size(), line.size() - kNoKey.size() - 1));
        } else if (match(line, "static const u64 cases[][2] = {~};", c)) {
            Captures k;
            for (const std::string_view one : split(c[0], ',')) {
                if (!match(one, "{@, @}", k)) refuse_text(one);
                emit("case", {number(k[0]), number(k[1])});
            }
        } else if (match(line, "return static_cast<i64>(@);", c)) {
            if (switch_key_) emit("switch", {*switch_key_, number(c[0]), switch_empty_});
            else emit("leave", {number(c[0])});
        } else if (match(line, "d->toggle_@ = !d->toggle_@;", c)) {
            if (lines.at(++at_) != "return d->toggle_" + std::string(c[0]) + " ? 0 : 1;") refuse_text(lines[at_]);
            emit("toggle");
        } else if (match(line, "if (t.graph->data->limit_@ >= @) return 1;", c)) {
            if (lines.at(++at_) != "++t.graph->data->limit_" + std::string(c[0]) + ";") refuse_text(lines[at_]);
            emit("limit", {number(c[1])});
        } else if (match(line, "if (d->shuffle_idx_@ >= @) {", c)) {
            const u64 count = number(c[1]);
            const bool again = std::ranges::any_of(lines, [](std::string_view l) { return l.starts_with("NRadUtils::Shuffle(") || l.starts_with("const unsigned opener"); });
            if (!lines.back().starts_with("return d->shuffle_out_")) refuse_text(lines.back());
            at_ = lines.size();
            emit("shuffle", {count, again ? 1u : 0u});
        } else if (match(line, "if (++t.data->wait_@ == @) {", c)) {
            const std::string counter(c[0]);
            if (lines.at(at_ + 1) != "t.data->wait_" + counter + " = 0;" || lines.at(at_ + 2) != "return 0;" || lines.back() != "return 1;") refuse_text(line);
            emit("join", {number(c[1])});
            at_ = lines.size();
        } else if (match(line, "const u64 name = static_cast<u64>(~);", c)) {
            flag_by_name(lines, source(c[0], "u64"));
        } else {
            return false;
        }
        return true;
    }

    void flag_by_name(const Body& lines, u64 name) {
        Captures c;
        std::optional<u64> written;
        if (lines.at(at_ + 1) == "if (t.needsdelayinit) return -1;") {
            emit("delay");
            ++at_;
        }
        if (lines.at(at_ + 1) == "EXECUTION_DATA* d = t.graph->data;") ++at_;
        if (lines.at(at_ + 1) != "switch (name) {") refuse_text(lines[at_ + 1]);
        for (at_ += 2; match(lines.at(at_), "case @: *reinterpret_cast<unsigned char*>(&d->@) = @; return 0;", c); ++at_) {
            if (written && *written != number(c[2])) throw Refused{"flags set by name to different values"};
            written = number(c[2]);
            if (variable(c[1]).name != number(c[0])) throw Refused{"a flag set by another's name"};
        }
        if (!written) throw Refused{"a write by name with no flag"};
        emit("flag.by_name", {name, *written & 0xff});
        emit("leave", {0});
        at_ = lines.size();
    }

    // The steps that start threads.
    bool thread_line(const Body& lines) {
        const std::string_view line = lines[at_];
        Captures c;
        if (match(line, "c->currentnode = next_node(t.currentnode, @);", c)) {
            if (c[0] != "0") emit("fork", {number(c[0])});   // a loop's body hangs on its first exit
        } else if (match(line, "const bool loops = ~;", c)) {
            loop_test_ = condition(c[0]);
        } else if (line == "if (!loops) return 1;") {
            emit("while.if", {loop_test_.value()});
        } else if (match(line, "++t.data->while_@;", c)) {
            if (!loop_test_) emit("while");
        } else if (match(line, "const int bound = static_cast<int>(~);", c)) {
            loop_bound_ = source(c[0], "int");
        } else if (line == "while (*index < bound) {") {
            emit("for", {loop_bound_.value()});
        } else if (match(line, "while (*index < @) {", c)) {
            emit("for", {emit("const.i", {number(c[0]) & 0xffffffffu})});
        } else if (match(line, "if (t.data->repeat_@ > 0) return -1;", c)) {
            emit("repeat.begin");
            counted_repeat_ = false;
        } else if (match(line, "if (*run >= ~) return 1;", c)) {
            emit("repeat", {source(c[0], "int")});
            counted_repeat_ = true;
        } else if (match(line, "++t.data->repeat_@;", c)) {
            if (!counted_repeat_) emit("repeat.ever");
        } else if (match(line, "static constexpr i64 nodes[] = {~};", c)) {
            const auto nodes = split(c[0], ',');
            if (!match(lines.at(++at_), "static constexpr u64 skip[] = {~};", c)) refuse_text(lines[at_]);
            const auto skips = split(c[0], ',');
            std::vector<std::string_view> clips(nodes.size(), "true");
            if (match(lines.at(at_ + 1), "static constexpr bool clip[] = {~};", c)) {
                clips = split(c[0], ',');
                ++at_;
            }
            if (skips.size() != nodes.size() || clips.size() != nodes.size() || !match(lines.at(at_ + 1), "for (int i = 0; i < @; ++i) {", c) || number(c[0]) != nodes.size())
                refuse_text(line);
            for (std::size_t k = 0; k < nodes.size(); ++k) {
                if (clips[k] != "true" && clips[k] != "false") refuse_text(clips[k]);
                emit("spawn", {step_number(pin(nodes[k])), number(skips[k]), clips[k] == "true" ? 1u : 0u});
            }
            emit("spawn.run");
        } else {
            return match(line, "c->while_sentinel = &t.data->@;", c) || match(line, "if (t.data->while_@ == 0) t.spawnedthread = -1;", c) ||
                   match(line, "++t.data->forloop_@;", c) || match(line, "c->forloop_sentinel = &t.data->@;", c) || match(line, "if (t.data->forloop_@ != 0) return -1;", c) ||
                   match(line, "c->repeat_sentinel = &t.data->@;", c) || match(line, "for (int i = 0; i < @; ++i) {", c);
        }
        return true;
    }

    bool event_line(const Body& lines) {
        const std::string_view line = lines[at_];
        Captures c;
        if (match(line, "d->event_@ = 0;", c)) emit("wait.event");
        else if (match(line, "if (!d->event_@) return -1;", c) || match(line, "--d->event_@;", c)) return true;
        else if (match(line, "ev.name = ~;", c)) event_[0] = source(c[0], "u64");
        else if (match(line, "ev.actor = ~;", c)) event_[1] = source(c[0], "auto");
        else if (match(line, "ev.component = ~;", c)) event_[2] = source(c[0], "u64");
        else if (match(line, "ev.userdata = ~;", c)) event_[3] = number(c[0]);
        else if (line == "event_handler(t.graph, &ev);") emit("send", {event_[0], event_[1], event_[2], event_[3]});
        else if (match(line, "if (g->data->@ < @) {", c)) send_to_one(lines, std::string(c[0]), number(c[1]));
        else return false;
        return true;
    }

    // A sent event that only one listener can hear; the generator writes that listener into the sending step.
    void send_to_one(const Body& lines, const std::string& counter, u64 limit) {
        Captures c;
        ClientProgram::Listener one;
        one.direct = true;
        one.limit = static_cast<u32>(limit);
        one.event = constant_name(event_[0]);
        if (!match(lines.at(++at_), "EXECUTION_THREAD* s = start_thread(g, static_cast<i64>(@));", c)) refuse_text(lines[at_]);
        one.step = step_number(number(c[0]));
        for (++at_; lines.at(at_) != "++g->data->" + counter + ";"; ++at_) {
            if (is_fixed(lines[at_])) continue;
            if (!match(lines[at_], "if (~) {", c)) refuse_text(lines[at_]);
            read_test(c[0], one.actor, one.component, one.gate);
        }
        one.once = lines.at(at_ + 1) != "s->event_sentinel = &g->data->" + counter + ";";
        if (!one.once) ++at_;
        counters_.emplace(counter, p_.listeners.size());
        emit("send.one", {p_.listeners.size(), event_[0], event_[1], event_[2], event_[3]});
        p_.listeners.push_back(one);
    }

    u64 constant_name(u64 value) const {
        u64 made = 0;
        for (const ClientInstruction& i : *code_) {
            if (kOps[i.op].result == '-') continue;
            if (made++ == value && kOps[i.op].name == "const.q") return i.args[0];
        }
        throw Refused{"an event for one listener whose name is worked out"};
    }

    // Some originals pass "no object" as the four reals its first 16 bytes make.
    bool is_no_object(const ClientInstruction& value) const {
        if (value.op != op_number("value")) return false;
        const ClientCode none = {{op_number("const.f"), {0xffffffffu}, {}}, {op_number("const.f"), {0xffffu}, {}}, {op_number("vec4"), {0, 0, 0, 1}, {}}, {op_number("ret"), {2}, {}}};
        return p_.values[value.args[0]] == none;
    }

    ClientInstruction& open_xcall() {
        ClientInstruction& call = code_->at(xcall_);
        if (call.op != op_number("xcall")) throw Refused{"a call that was never opened"};
        return call;
    }

    bool call_line(std::string_view line) {
        Captures c, k;
        if (match(line, "*reinterpret_cast<u64*>(nb + 8) = @;", c)) {
            const u64 name = number(c[0]);
            const auto f = std::ranges::find_if(p_.functions, [&](const auto& g) { return std::ranges::find(g.names, name) != g.names.end(); });
            if (f == p_.functions.end()) throw Refused{"a call of a function the script doesn't have"};
            called_ = static_cast<u64>(f - p_.functions.begin());
            emit("call", {called_});
        } else if (match(line, "c->currentnode = static_cast<i64>(@);", c)) {
            if (p_.functions.at(called_).start != start_number(number(c[0]))) throw Refused{"a call that starts elsewhere"};
        } else if (match(line, "@* args = reinterpret_cast<@*>(nb + 16);", c)) {
            return true;
        } else if (line == "if (*static_cast<int*>(t.nodebuffer) > 0) return -1;") {
            emit("call.run");
        } else if (line == "return *static_cast<int*>(t.nodebuffer) <= 0 ? 0 : -1;") {
            emit("call.run");
            emit("leave", {0});
        } else if (match(line, "const actor_var_t a{-1, -1, 0xFFFF, ~};", c)) {
            xactor_ = match(c[0], "static_cast<i64>(@)", k) ? emit("const.a", {number(k[0])}) : emit("a.named", {source(c[0], "u64")});
        } else if (match(line, "const actor_var_t a = ~;", c)) {
            xactor_ = source(c[0], "auto");
        } else if (match(line, "const i64 target = ~;", c)) {
            xtarget_ = source(c[0], "u64");
        } else if (match(line, "if (!ext_exists(&t, a, target, @)) return 0;", c)) {
            xcall_ = code_->size();
            emit("xcall", {number(c[0]), xtarget_, xactor_, 0, 0});
        } else if (match(line, "ext_reserveslot(&t, a, target, @, @, @, &s);", c)) {
            // it lets go of the slot by itself when nobody waits for the call
            open_xcall().args[3] = c[1] == "false" ? 1 : 0;
            open_xcall().args[4] = c[2] == "true" ? 1 : 0;
        } else if (match(line, "*reinterpret_cast<u64*>(nb) = @;", c)) {
            if (number(c[0]) != open_xcall().args[0]) refuse_text(line);
        } else if (match(line, "ext_call(&t, a, target, s, @, @);", c)) {
            if ((c[1] == "true") != (open_xcall().args[4] != 0)) refuse_text(line);
            emit("xcall.run");
        } else if (match(line, "ext_getparam(&t, a, target, @, s, &t.graph->data->@);", c)) {
            emit("xresult", {number(c[0]), variable_number(c[1])});
        } else if (match(line, "{ const string_t r = ~; ~ ext_setparam(&t, a, target, @, v, s); }", c)) {
            const u64 value = source(c[0], "string_t");
            emit("xarg", {number(c[2]), value});
        } else if (match(line, "{ char v[@] = ~; ext_setparam(&t, a, target, @, v, s); }", c)) {
            const u64 value = emit("const.s", {text(until_zero(unquoted(c[1])))});
            emit("xarg", {number(c[2]), value});
        } else if (match(line, "{ ~ v = ~; ext_setparam(&t, a, target, @, &v, s); }", c)) {
            u64 value = source(c[1], c[0]);
            if (is_no_object(code_->back())) value = emit("const.a", {~u64{0}});
            emit("xarg", {number(c[2]), value});
        } else {
            return false;
        }
        return true;
    }

    void argument(std::string_view member, u64 part, u64 value) {
        const auto& params = p_.functions.at(called_).params;
        const auto at = std::ranges::find(params, hex_tail(member), &ClientProgram::Param::name);
        if (at == params.end()) throw Refused{"the parameter " + std::string(member)};
        emit("arg", {static_cast<u64>(at - params.begin()), part, value});
    }

    // Values into the called function's parameters, and texts that are copied byte by byte.
    bool argument_line(std::string_view line) {
        Captures c;
        if (match(line, "copy_bytes(&args->@, ~, @);", c)) argument(c[0], kWholePart, emit("const.s", {text(until_zero(unquoted(c[1])))}));
        else if (match(line, "reinterpret_cast<~*>(&args->@)[@] = ~;", c)) argument(c[1], number(c[2]), source(c[3], c[0]));
        else if (match(line, "*reinterpret_cast<~*>(&args->@) = ~;", c)) argument(c[1], kWholePart, source(c[2], c[0]));
        else if (match(line, "args->@ = ~;", c)) argument(c[0], kWholePart, source(c[1], "auto"));
        else if (match(line, "{ const string_t r = ~; char* v = reinterpret_cast<char*>(&args->@); ~}", c)) argument(c[1], kWholePart, source(c[0], "string_t"));
        else if (match(line, "{ const auto r = ~; copy_bytes(&args->@, &r, sizeof(r)); }", c)) argument(c[1], kWholePart, source(c[0], "auto"));
        else if (match(line, "{ const auto v = ~; static char text[~]; ~ n.@ = text; }", c)) {
            const u64 value = value_then_delay(c[0], "string_t");
            emit("set.text_value", {port(c[3]), value});
        } else if (match(line, "{ const char* r = reinterpret_cast<const char*>(&~); char* v = static_cast<char*>(t.functioncalldata) + @; ~}", c) ||
                   match(line, "{ const string_t r = ~; char* v = static_cast<char*>(t.functioncalldata) + @; ~}", c) ||
                   match(line, "{ const auto v = ~; char* out = static_cast<char*>(t.functioncalldata) + @; ~}", c)) {
            const u64 value = value_then_delay(c[0], "string_t");
            store_parameter(number(c[1]), value);
        } else if (match(line, "if (d->@ < @ && d->@ != static_cast<~>(@)) { EXECUTION_THREAD* s = start_thread(t.graph, static_cast<i64>(@)); if (s) { ~} }", c)) {
            const u32 size = kKinds[variable(c[2]).kind].size;
            emit("watch", {watch(c[0], c[1], c[2], c[5])}, little(number(c[4]), size));
        } else {
            return false;
        }
        return true;
    }

    u64 port(std::string_view member) const {   // `m_<port>`
        const auto& all = ports_.at(type_);
        const auto at = all.find(member.substr(2));
        if (at == all.end()) throw Refused{"the input " + std::string(member)};
        return at->second;
    }

    void statements(std::string_view line) {
        for (const std::string_view s : split_statements(line)) {
            if (s.starts_with('{') && s.ends_with('}')) {
                const auto outside = locals_;
                statements(trimmed(s.substr(1, s.size() - 2)));
                locals_ = outside;
            } else {
                statement(s);
            }
        }
    }

    u64 part_of(u64 value, u64 part) {
        if (value_types_[value] == 'a' && part == part_number("nodeid")) return emit("a.name", {value});
        return typed(emit("lane", {value, part}), part < 4 ? 'f' : 'q');
    }

    void set_input(std::string_view member, u64 value) {
        emit("set", {port(member), kWholePart, value});
        inputs_[std::string(member)] = value;
    }
    void store(std::string_view member, u64 value) {
        const std::size_t dot = member.find('.');
        const bool whole = dot == std::string_view::npos;
        if (whole && value_types_[value] == 'q' && kKinds[variable(member).kind].type == 'i') value = emit("q.low", {value});
        emit("store", {variable_number(member.substr(0, dot)), whole ? kWholePart : part_number(member.substr(dot + 1)), value});
    }

    void statement(std::string_view s) {
        Captures c;
        if (s == "if (t.needsdelayinit) return -1") emit("delay");
        else if (s.starts_with("static_assert(")) return;
        else if (match(s, "n.@.data[@] = 0", c) || match(s, "d->@.data[@] = 0", c)) return;   // a text always ends
        else if (match(s, "n.@.nodeid = ~", c)) set_input(c[0], emit("a.named", {source(c[1], "u64")}));
        else if (match(s, "copy_bytes(&n.@, &@, @)", c) || match(s, "copy_bytes(&n.@, &d->@, @)", c))
            set_input(c[0], s.find("&d->") != std::string_view::npos ? read_variable(c[1]) : source(c[1], "auto"));
        else if (match(s, "copy_bytes(&n.@, @, @)", c)) emit("set.bytes", {port(c[0]), kWholePart}, literal(c[1], number(c[2])));
        else if (match(s, "n.@ = sample_curve(@, @, @, @, frame)", c)) {
            ClientProgram::Curve curve{clip_fps_, real_bits(c[3]), real_bits(c[4]), curve_keys_.at(std::string(c[1]))};
            if (curve.keys.size() != number(c[2])) refuse_text(s);
            p_.curves.push_back(std::move(curve));
            set_input(c[0], emit("curve", {p_.curves.size() - 1}));
        } else if (match(s, "n.m_sku = lit_@", c))   // one original hands over a pointer, the step holds the text itself
            emit("set.bytes", {port("m_sku"), kWholePart}, literals_.at("lit_" + std::string(c[0])));
        else if (match(s, "n.@ = lit_@", c)) emit("set.text", {port(c[0]), text(until_zero(literals_.at("lit_" + std::string(c[1]))))});
        else if (match(s, "n.@ = @.@", c) && locals_.contains(c[1])) set_input(c[0], part_of(locals_.find(c[1])->second, part_number(c[2])));
        else if (match(s, "n.@ = ~", c)) set_input(c[0], source(c[1], "auto"));
        else if (match(s, "copy_bytes(reinterpret_cast<char*>(&d->@) + @, ~, @)", c)) store_part(c[0], number(c[1]), c[2].starts_with('"') ? unquoted(c[2]) : literal(c[2], number(c[3])));
        else if (match(s, "copy_bytes(&d->@.nodeid, &@, @)", c) || match(s, "d->@.nodeid = ~", c)) emit("store.name", {variable_number(c[0]), source(c[1], "u64")});
        else if (match(s, "copy_bytes(&*reinterpret_cast<~*>(static_cast<char*>(t.functioncalldata) + @), &@, @)", c)) store_parameter(number(c[1]), source(c[2], "auto"));
        else if (match(s, "copy_bytes(&d->@, &@, @)", c)) store(c[0], source(c[1], "auto"));
        else if (match(s, "copy_bytes(&d->@, static_cast<const char*>(t.functioncalldata) + @, @)", c)) store(c[0], read_parameter(number(c[1])));
        else if (match(s, "copy_bytes(&d->@, @, @)", c)) emit("store.bytes", {variable_number(c[0]), kWholePart}, literal(c[1], number(c[2])));
        else if (match(s, "d->@ = ~", c) || match(s, "t.graph->data->@ = ~", c)) store(c[0], source(c[1], "auto"));
        else if (match(s, "*reinterpret_cast<~*>(static_cast<char*>(t.functioncalldata) + @) = ~", c)) store_parameter(number(c[1]), source(c[2], stored_type(number(c[1]), c[0])));
        else if (!trace(s) && !declaration(s)) refuse_text(s);
    }

    // Some bytes of a variable. Of an object only one that is a name and nothing else has a place in the file.
    void store_part(std::string_view member, u64 at, const std::string& bytes) {
        const char type = kKinds[variable(member).kind].type;
        if (type != 'a') {
            const u64 lane = type == 'e' ? 8 : 4, first = type == 'e' ? part_number("assettype") : 0;
            if (std::string_view("234e").find(type) == std::string_view::npos || at % lane != 0 || bytes.size() % lane != 0) throw Refused{"a part of the variable " + std::string(member)};
            for (u64 k = 0; k < bytes.size(); k += lane)
                emit("store", {variable_number(member), first + (at + k) / lane, emit(type == 'e' ? "const.q" : "const.f", {from_little(std::string_view(bytes).substr(k, lane))})});
            return;
        }
        const std::string none("\xff\xff\xff\xff\xff\xff\xff\xff\xff\xff\xff\xff\xff\xff\0\0", 16);
        if (at == 16) store(member, emit("const.a", {from_little(bytes)}));
        else if (at + bytes.size() > none.size() || none.compare(at, bytes.size(), bytes) != 0) throw Refused{"an object that is more than a name"};
    }

    // ------------------------------------------------------------------ what a saved game holds

    void find_counter(std::string_view member, ClientProgram::SavedCounter& one) const {
        using Of = ClientProgram::SavedCounter::Of;
        if (const auto l = counters_.find(member); l != counters_.end()) {
            one.of = Of::Listener;
            one.index = l->second;
        } else if (const auto w = watch_counters_.find(member); w != watch_counters_.end()) {
            one.of = Of::Watch;
            one.index = w->second;
        }
    }

    // Three lists at the start of the save form: events by themselves, events by group, variables by group.
    void read_saved() {
        using In = ClientProgram::SavedCounter::In;
        const Body all = body("save_graph");
        Captures c;
        std::size_t at = static_cast<std::size_t>(std::ranges::find(all, "put_i32(p, g->seed);") - all.begin()) + 1;
        const auto count = [&] {
            if (!match(all.at(at), "put_i32(p, @);", c)) refuse_text(all[at]);
            ++at;
            return number(c[0]);
        };
        const auto counters = [&](u64 n, In in, u64 group) {
            for (u64 k = 0; k < n; ++k, ++at) {
                ClientProgram::SavedCounter one{ClientProgram::SavedCounter::Of::Nothing, 0, in, group, 0};
                if (match(all.at(at), "put_u64(p, @); put_i32(p, 0);", c)) one.key = number(c[0]);
                else if (match(all.at(at), "put_u64(p, @); put_i32(p, d->@);", c)) {
                    one.key = number(c[0]);
                    find_counter(c[1], one);
                } else refuse_text(all[at]);
                p_.saved.push_back(one);
            }
        };
        if (at < all.size()) {
            counters(count(), In::Events, 0);
            for (const In in : {In::EventGroups, In::VariableGroups}) {
                for (u64 groups = count(); groups > 0; --groups) {
                    if (!match(all.at(at), "put_u64(p, @); put_i32(p, @);", c)) refuse_text(all[at]);
                    ++at;
                    const u64 group = number(c[0]), n = number(c[1]);
                    if (n == 0) throw Refused{"an empty group of saved counters"};
                    counters(n, in, group);
                }
            }
        }
        static const std::set<std::string_view> read = {"next_node", "event_handler", "execute_node", "init_allocate", "init_autorun", "init_run", "init_run_initialize_threads",
                                                        "init_checkpoint", "script_set_variable", "script_function_call", "script_debug_names", "save_graph"};
        for (const auto& [name, where] : functions_) {
            const bool known = read.contains(name) || is_host_part(name) || name.find("::") != std::string::npos || name.starts_with("expression_") || name.starts_with("execute_");
            if (!known) throw Refused{"the function " + name};
        }
    }
};

// ---------------------------------------------------------------------- bytes

constexpr std::string_view kMagic = "ECSP";
constexpr u32              kVersion = 1;

int operand_size(char c) {
    switch (c) {
        case 'v': case 'k': case 'V': case 'C': case 'F': case 'T': case 'E': case 'L': case 'W': case 'U': case 'S': case 't': return 2;
        case 'n': case 'h': case 'P': return 8;
        case 'i': return 4;
        default: return 1;
    }
}

// One walk over the program for both directions, so that writing and reading can't differ.
struct Writer {
    std::string out;
    template <class T> void number(T& v, int size) {
        const u64 bits = static_cast<u64>(v);
        if (size < 8 && bits >> (8 * size) != 0) throw Refused{"a number too large for its place"};
        out += little(bits, static_cast<u32>(size));
    }
    void bytes(std::string& s, int size) {
        std::size_t n = s.size();
        number(n, size);
        out += s;
    }
    template <class T> void count(std::vector<T>& all, int size) {
        std::size_t n = all.size();
        number(n, size);
    }
};

struct Reader {
    std::string_view in;
    std::string_view take(u64 n) {
        if (n > in.size()) throw Refused{"it ends early"};
        const std::string_view s = in.substr(0, n);
        in.remove_prefix(n);
        return s;
    }
    template <class T> void number(T& v, int size) {
        const u64 bits = from_little(take(static_cast<u64>(size)));
        if constexpr (std::is_same_v<T, bool>) {
            if (bits > 1) throw Refused{"a flag is neither 0 nor 1"};
            v = bits == 1;
        } else {
            v = static_cast<T>(bits);
        }
    }
    void bytes(std::string& s, int size) {
        u64 n = 0;
        number(n, size);
        s = std::string(take(n));
    }
    template <class T> void count(std::vector<T>& all, int size) {
        u64 n = 0;
        number(n, size);
        if (n > in.size()) throw Refused{"it ends early"};   // every entry has at least one byte
        all.resize(n);
    }
};

template <class E> void check_last(E value, E last) {
    if (value > last) throw Refused{"a value the format doesn't know"};
}

template <class IO> void walk(IO& io, ClientCode& code) {
    io.count(code, 2);
    for (ClientInstruction& i : code) {
        io.number(i.op, 1);
        if (i.op >= std::size(kOps)) throw Refused{"an unknown instruction"};
        const std::string_view operands = kOps[i.op].operands;
        i.args.resize(operands.size() - (operands.ends_with('b') ? 1 : 0));
        std::size_t k = 0;
        for (const char c : operands) {
            if (c == 'b') io.bytes(i.bytes, 1);
            else io.number(i.args[k++], operand_size(c));
        }
    }
}

template <class IO> void walk(IO& io, ClientProgram::Condition& c) {
    using Match = ClientProgram::Match;
    io.number(c.kind, 1);
    check_last(c.kind, Match::Value);
    if (c.kind != Match::Any) io.number(c.of, c.kind == Match::Constant ? 8 : 2);
}

template <class IO> void walk(IO& io, ClientProgram& p) {
    const auto hashes = [&](std::vector<u64>& all, int size) {
        io.count(all, size);
        for (u64& h : all) io.number(h, 8);
    };
    io.number(p.threads, 2);
    io.number(p.thread_data, 2);
    hashes(p.step_types, 2);
    io.count(p.expression_types, 2);
    for (auto& type : p.expression_types) {
        io.number(type.hash, 8);
        io.count(type.inputs, 2);
        for (auto& input : type.inputs) {
            io.number(input.name, 8);
            io.number(input.type, 1);
            io.number(input.width, 1);
        }
    }
    io.count(p.texts, 2);
    for (std::string& s : p.texts) io.bytes(s, 2);
    io.count(p.name_lists, 1);
    for (auto& l : p.name_lists) {
        io.number(l.type, 8);
        io.count(l.names, 2);
        for (std::string& s : l.names) io.bytes(s, 1);
    }
    io.count(p.variables, 2);
    for (auto& v : p.variables) {
        io.number(v.kind, 1);
        io.number(v.name, 8);
        io.number(v.has_id, 1);
        if (v.has_id) io.number(v.id, 8);
        io.bytes(v.initial, 1);
    }
    io.count(p.functions, 2);
    for (auto& f : p.functions) {
        hashes(f.names, 1);
        io.bytes(f.display, 1);
        io.count(f.params, 1);
        for (auto& a : f.params) {
            io.number(a.kind, 1);
            io.number(a.name, 8);
            io.number(a.actor_name, 1);
        }
        io.number(f.running, 4);
        io.number(f.start, 2);
        io.number(f.full_running, 4);
        if (f.full_running != 0) io.number(f.full_start, 2);
    }
    io.count(p.curves, 2);
    for (auto& c : p.curves) {
        io.number(c.fps, 4);
        io.number(c.start, 4);
        io.number(c.end, 4);
        io.count(c.keys, 2);
        for (u32& k : c.keys) io.number(k, 4);
    }
    io.count(p.values, 2);
    for (ClientCode& code : p.values) walk(io, code);
    io.count(p.steps, 2);
    for (auto& s : p.steps) {
        io.number(s.id, 8);
        walk(io, s.code);
    }
    io.count(p.exits, 4);
    for (auto& e : p.exits) {
        io.number(e.from, 2);
        io.number(e.pin, 8);
        io.number(e.to, 2);
    }
    io.count(p.clips, 2);
    for (auto& c : p.clips) {
        io.number(c.step, 2);
        io.number(c.start_us, 8);
        io.number(c.end_us, 8);
        io.number(c.length_us, 8);
    }
    io.count(p.entries, 2);
    for (auto& e : p.entries) {
        io.number(e.when, 1);
        check_last(e.when, ClientProgram::When::Checkpoint);
        if (e.when == ClientProgram::When::Checkpoint) io.number(e.checkpoint, 8);
        io.number(e.step, 2);
    }
    io.count(p.listeners, 2);
    for (auto& l : p.listeners) {
        io.number(l.event, 8);
        io.number(l.limit, 4);
        io.number(l.step, 2);
        io.number(l.direct, 1);
        io.number(l.once, 1);
        walk(io, l.actor);
        walk(io, l.component);
        walk(io, l.gate);
    }
    io.count(p.waits, 2);
    for (auto& a : p.waits) {
        io.number(a.event, 8);
        io.number(a.step, 2);
        walk(io, a.actor);
    }
    io.count(p.watches, 2);
    for (auto& a : p.watches) {
        io.number(a.variable, 2);
        io.number(a.step, 2);
        io.number(a.limit, 4);
        io.number(a.from_outside, 1);
    }
    io.count(p.saved, 2);
    for (auto& s : p.saved) {
        io.number(s.of, 1);
        check_last(s.of, ClientProgram::SavedCounter::Of::Watch);
        if (s.of != ClientProgram::SavedCounter::Of::Nothing) io.number(s.index, 2);
        io.number(s.in, 1);
        check_last(s.in, ClientProgram::SavedCounter::In::VariableGroups);
        if (s.in != ClientProgram::SavedCounter::In::Events) io.number(s.group, 8);
        io.number(s.key, 8);
    }
}

std::vector<Diagnostic> refusal(std::string code, std::string why) {
    return {Diagnostic{Severity::Blocking, std::move(code), std::move(why), {}, {}}};
}

}  // namespace

std::span<const ClientOp>   client_ops() { return kOps; }
std::span<const ClientKind> client_kinds() { return kKinds; }

bool client_host_part(std::string_view head) { return is_host_part(function_name(head)); }

Result<ClientProgram> client_program(std::string_view cpp) {
    try {
        return Translator(cpp).translate();
    } catch (const Refused& r) {
        std::vector<Diagnostic> why = refusal("SCR.PROGRAM.NO_PLACE", "The program file has no place for " + r.why + ".");
        if (r.step) why.front().subject = node_name(*r.step);
        return why;
    } catch (const std::exception& e) {
        return refusal("SCR.PROGRAM.NO_PLACE", std::string("The generated script text is not as expected: ") + e.what() + ".");
    }
}

Result<std::string> write_client_program(ClientProgram p) {
    Writer w{std::string(kMagic) + little(kVersion, 4)};
    try {
        walk(w, p);
    } catch (const Refused& r) {
        return refusal("SCR.PROGRAM.TOO_LARGE", "The script is too large for a program file: " + r.why + ".");
    }
    return std::move(w.out);
}

Result<std::string> client_script_file(const GeneratedModule& made, const AuthoredGraph& graph, const NodeCatalog& catalog) {
    Result<ClientProgram> program = client_program(made.cpp);
    Result<std::string> bytes = program.has_value() ? write_client_program(std::move(program.value()))
                                                    : Result<std::string>(std::vector<Diagnostic>(program.diagnostics().begin(), program.diagnostics().end()));
    if (bytes.has_value()) return bytes;
    std::vector<Diagnostic> named(bytes.diagnostics().begin(), bytes.diagnostics().end());
    for (Diagnostic& d : named) d = name_backend_refusal(graph, catalog, std::move(d));
    return named;
}

Result<ClientProgram> read_client_program(std::string_view bytes) {
    const std::string head = std::string(kMagic) + little(kVersion, 4);
    if (!bytes.starts_with(head)) return refusal("SCR.PROGRAM.UNREADABLE", "This is not a script program of version 1.");
    Reader r{bytes.substr(head.size())};
    ClientProgram p;
    try {
        walk(r, p);
        if (!r.in.empty()) throw Refused{"bytes stand after its end"};
    } catch (const Refused& e) {
        return refusal("SCR.PROGRAM.UNREADABLE", "The script program can't be read: " + e.why + ".");
    }
    return p;
}

}  // namespace echo::script
