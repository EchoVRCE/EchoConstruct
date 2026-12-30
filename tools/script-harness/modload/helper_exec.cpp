// mod_load --helper-exec: every checked helper row (HELPER_CLASSES.tsv) run as our compiled node and as the game's own
// Execute on every corpus module carrying it, over one boundary corpus; plus the structure check, the written set, the
// sealed verdicts-only ledger and its regeneration compare (HELPER_CLASS_DESIGN 4.6).
// mod_load --helper-ledger-current: every checked row has a verdict at its current key in the sealed ledger (4.6.7).

#include "harness.hpp"
#include "module_abi.hpp"

#include <echo/document-model/document.hpp>
#include <echo/foundation/keys.hpp>
#include <echo/scripting/build.hpp>
#include <echo/scripting/codegen.hpp>
#include <echo/scripting/codegen_expr.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <echo/scripting/helper_classes.hpp>
#include <echo/scripting/lift_switches.hpp>
#include <echo/scripting/op_lift.hpp>
#include <echo/scripting/script_module.hpp>

#include <windows.h>
#include <intrin.h>

#include <algorithm>
#include <array>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <limits>
#include <map>
#include <optional>
#include <random>
#include <set>
#include <sstream>
#include <span>
#include <string>
#include <tuple>
#include <vector>

#include "../../../tests/scratch_guard.hpp"

namespace fs = std::filesystem;
namespace es = echo::script;
using echo::i64;
using echo::u32;
using echo::u64;
using echo::u8;

namespace {

using module_abi::Bindings;
using module_abi::Graph;
using module_abi::Thread;

constexpr std::size_t kStructBytes = 1024;
constexpr u64 kSeeds[] = {1, 2, 3};
constexpr int kRandomPerSeed = 4096;
constexpr u8 kWrittenPresets[] = {0xA5, 0x5A};

using Value = std::string;   // a member's bytes; a text is its bytes without the NUL
using Vector = std::vector<Value>;

std::string hex16(u64 v) {
    char b[24];
    std::snprintf(b, sizeof b, "%016llx", static_cast<unsigned long long>(v));
    return b;
}

std::string hex_bytes(const Value& v) {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string s;
    for (const char c : v) {
        s += kDigits[static_cast<u8>(c) >> 4];
        s += kDigits[static_cast<u8>(c) & 15];
    }
    return s.empty() ? "-" : s;
}

template <class T> Value raw(const T& x) { return Value(reinterpret_cast<const char*>(&x), sizeof x); }
Value float_bits(u32 bits) { return raw(bits); }
Value of_float(float f) { return raw(f); }

std::vector<std::string> split(const std::string& s, char sep) {
    std::vector<std::string> out;
    std::size_t from = 0;
    for (;;) {
        const std::size_t at = s.find(sep, from);
        out.push_back(s.substr(from, at == std::string::npos ? std::string::npos : at - from));
        if (at == std::string::npos) return out;
        from = at + 1;
    }
}

std::vector<std::string> read_lines(const fs::path& p) {
    std::vector<std::string> out;
    std::ifstream in(p, std::ios::binary);
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        out.push_back(std::move(line));
    }
    return out;
}

std::string read_file(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

bool write_file(const fs::path& p, const std::string& text) {
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
    return static_cast<bool>(out);
}

std::string first_message(std::span<const echo::Diagnostic> d) {
    return d.empty() ? std::string("(no diagnostic)") : d.front().code + ": " + d.front().message;
}

std::string friendly_of(const es::HelperClass& row) { return row.friendly.empty() ? row.cls : row.friendly; }

std::string kind_name(es::HelperKind k) {
    switch (k) {
        case es::HelperKind::Row: return "row";
        case es::HelperKind::Routine: return "routine";
        case es::HelperKind::Data: return "data";
        case es::HelperKind::InlineOnly: return "inline-only";
    }
    return "row";
}

char verdict_letter(es::HelperVerdictKind v) {
    switch (v) {
        case es::HelperVerdictKind::Pass: return 'P';
        case es::HelperVerdictKind::Fail: return 'F';
        case es::HelperVerdictKind::CannotConfirm: return 'C';
        default: return 'N';
    }
}

// ---- members, from MODULE_CLASS_PORTS.tsv (offsets from the struct's start; members start at 8) ----------------------

struct Member { std::string name; int offset = 0; int size = 0; char type = 0; bool output = false; };
using ClassMembers = std::map<std::string, std::vector<Member>>;

char type_of_code(int code) {
    switch (code) {
        case 0: return 'i';
        case 1: return 'f';
        case 4: return 'b';
        case 6: return 's';
        case 7: return 'a';
        case 2: case 3: case 5: return 'q';
        default: return 0;
    }
}

ClassMembers read_class_members(const fs::path& catalog) {
    ClassMembers out;
    for (const std::string& line : read_lines(catalog / "MODULE_CLASS_PORTS.tsv")) {
        if (line.empty() || line.starts_with('#') || line.starts_with("class\t")) continue;
        const std::vector<std::string> f = split(line, '\t');
        if (f.size() < 8) continue;
        Member m{f[2], std::atoi(f[3].c_str()), std::atoi(f[4].c_str()), type_of_code(std::atoi(f[6].c_str())), f[7] == "1"};
        if (m.type != 0 && m.size > 0 && m.offset >= 0 && m.offset + m.size <= static_cast<int>(kStructBytes)) out[f[0]].push_back(m);
    }
    return out;
}

const Member* member_named(const std::vector<Member>& members, const std::string& name) {
    for (const Member& m : members) if (m.name == name) return &m;
    return nullptr;
}

// ---- the boundary corpus (4.6.3): our own values; harvested constants join it at run time, in memory only ------------

struct Corpus { std::map<char, std::vector<Value>> of; };

void add_unique(std::vector<Value>& list, Value v) {
    if (std::find(list.begin(), list.end(), v) == list.end()) list.push_back(std::move(v));
}

Value patterned_actor() {
    Value a(24, '\0');
    for (int k = 0; k < 24; ++k) a[k] = static_cast<char>(0x11 + 7 * k);
    return a;
}

Corpus make_corpus(const std::set<u64>& harvested) {
    Corpus c;
    std::vector<Value>& f = c.of['f'];
    for (const float v : {0.0f, -0.0f, 1.0f, -1.0f, std::nextafter(1.0f, 2.0f), std::nextafter(1.0f, 0.0f), 0.5f, -0.5f, 1.5f, 2.0f,
                          -3.25f, 1e-38f, std::numeric_limits<float>::denorm_min() * 3, FLT_MAX,
                          std::numeric_limits<float>::infinity(), -std::numeric_limits<float>::infinity(),
                          std::numeric_limits<float>::quiet_NaN()}) {
        add_unique(f, of_float(v));
    }
    std::vector<Value>& i = c.of['i'];
    for (const int v : {0, 1, -1, 2, 7, 63, 64, INT_MIN, INT_MAX}) add_unique(i, raw(v));
    // every index into the 7-byte default text, on and one past both ends (STRINGSUBSTRING's (6, 5) presence row)
    for (int v = -2; v <= 8; ++v) add_unique(i, raw(v));
    c.of['b'] = {Value(1, '\0'), Value(1, '\1')};
    std::vector<Value>& q = c.of['q'];
    for (const u64 v : {0ull, 1ull, ~0ull, 0xC8C33E4828761FBCull, 0x41D2D429082A0919ull}) add_unique(q, raw(v));
    std::vector<Value>& s = c.of['s'];
    for (const char* t : kBoundaryTexts) add_unique(s, t);
    add_unique(s, boundary_text_of_length(62));
    add_unique(s, boundary_text_of_length(63));
    std::vector<Value>& a = c.of['a'];
    add_unique(a, Value(24, '\0'));
    add_unique(a, patterned_actor());
    for (int k = 0; k < 24; ++k) {
        Value one(24, '\0');
        one[k] = '\x5C';
        add_unique(a, one);
    }
    for (int k = 0; k < 24; ++k) {
        Value changed = patterned_actor();
        changed[k] = static_cast<char>(~changed[k]);
        add_unique(a, changed);
    }
    for (const u64 h : harvested) {
        add_unique(q, raw(h));
        const bool fits32 = h <= 0xFFFFFFFFull || h >= 0xFFFFFFFF80000000ull;
        if (!fits32) continue;
        const u32 bits = static_cast<u32>(h);
        for (const u32 b : {bits, bits - 1, bits + 1}) add_unique(f, float_bits(b));
        const int as_int = static_cast<int>(bits);
        for (const int v : {as_int, as_int - 1, as_int + 1}) add_unique(i, raw(v));
    }
    return c;
}

// Set A and set B (RA5b, c): never equal on an input, unequal across lanes, the texts non-empty.
Value default_value(char type, std::size_t n, bool set_b) {
    const float fn = static_cast<float>(n);
    switch (type) {
        case 'f': return of_float(set_b ? -(0.75f + 0.5f * fn) : 0.25f + 0.5f * fn);
        case 'i': return raw(static_cast<int>(set_b ? 3 * n + 5 : n + 2));
        case 'b': return Value(1, set_b ? '\0' : '\1');
        case 's': return set_b ? "Q" : "Ab9_xYz";
        case 'a': return set_b ? Value(24, '\0') : patterned_actor();
        default: return raw(static_cast<u64>(set_b ? 0 : 1));
    }
}

std::size_t type_size(char type) {
    switch (type) {
        case 'f': case 'i': return 4;
        case 'b': return 1;
        case 'q': return 8;
        case 'a': return 24;
        default: return 64;
    }
}

// The corpus self-check row: each type's corpus non-empty, the text edge cases present, A and B apart everywhere, and
// no set A default zero (set B's flag, actor and symbol are 0 by the design's own values).
std::string corpus_problem(const Corpus& c) {
    for (const char t : {'f', 'i', 'b', 'q', 's', 'a'}) {
        if (c.of.at(t).empty()) return std::string("the ") + t + " corpus is empty";
        for (std::size_t n = 0; n < 12; ++n) {
            const Value a = default_value(t, n, false), b = default_value(t, n, true);
            if (a == b) return std::string("set A equals set B for a ") + t + " input " + std::to_string(n);
            if (std::all_of(a.begin(), a.end(), [](char ch) { return ch == 0; })) return std::string("set A is zero for a ") + t + " input";
            if ((t == 'f' || t == 'i' || t == 's') && std::all_of(b.begin(), b.end(), [](char ch) { return ch == 0; })) {
                return std::string("set B is zero for a ") + t + " input";
            }
        }
    }
    const std::vector<Value>& s = c.of.at('s');
    for (const Value& need : {boundary_text_of_length(62), boundary_text_of_length(63), Value("\xFF")}) {
        if (std::find(s.begin(), s.end(), need) == s.end()) return "the text corpus lacks a " + std::to_string(need.size()) + "-byte case";
    }
    return {};
}

struct Input { std::string member; char type; std::optional<Value> fixed; };

std::string lane_group(const std::string& member) {
    const std::size_t dot = member.rfind('.');
    if (dot == std::string::npos || dot + 2 != member.size() || std::string_view("xyzw").find(member.back()) == std::string_view::npos) return {};
    return member.substr(0, dot);
}

Value random_value(char type, const std::vector<Value>& corpus, std::mt19937_64& gen) {
    const u64 r = gen();
    if ((r & 1) && !corpus.empty()) return corpus[(r >> 1) % corpus.size()];
    const bool bounded = (r >> 1) & 1;
    switch (type) {
        case 'f':
            return bounded ? of_float(static_cast<float>(static_cast<double>((r >> 8) & 0xFFFFFF) / 0xFFFFFF * 8.0 - 4.0))
                           : float_bits(static_cast<u32>(r >> 32));
        case 'i': return bounded ? raw(static_cast<int>((r >> 8) % 201) - 100) : raw(static_cast<int>(r >> 32));
        case 'b': return Value(1, static_cast<char>((r >> 2) & 1));
        case 'q': return raw(gen());
        case 'a': {
            Value a;
            for (int k = 0; k < 3; ++k) a += raw(gen());
            return a;
        }
        default: {
            Value s;
            const std::size_t n = (r >> 8) % 64;
            for (std::size_t k = 0; k < n; ++k) {
                const u64 b = gen();
                s += bounded ? static_cast<char>(0x20 + b % 95) : static_cast<char>(1 + b % 255);
            }
            return s;
        }
    }
}

// The fixed order of 4.6.3: 1-wise, 2-wise with the boolean crossing, vector cases, then the seeds. Nothing truncated.
std::vector<Vector> make_vectors(const std::vector<Input>& inputs, const Corpus& c) {
    const std::size_t n = inputs.size();
    std::vector<Vector> out;
    Vector set[2];
    for (int b = 0; b < 2; ++b) {
        for (std::size_t k = 0; k < n; ++k) set[b].push_back(inputs[k].fixed ? *inputs[k].fixed : default_value(inputs[k].type, k, b == 1));
    }
    std::vector<std::size_t> varied, flags;
    for (std::size_t k = 0; k < n; ++k) {
        if (inputs[k].fixed) continue;
        varied.push_back(k);
        if (inputs[k].type == 'b') flags.push_back(k);
    }
    const auto corpus = [&](std::size_t k) -> const std::vector<Value>& { return c.of.at(inputs[k].type); };
    for (const Vector& base : set) {
        for (const std::size_t k : varied) {
            for (const Value& v : corpus(k)) {
                Vector x = base;
                x[k] = v;
                out.push_back(std::move(x));
            }
        }
    }
    for (const Vector& base : set) {
        for (std::size_t p = 0; p < varied.size(); ++p) {
            for (std::size_t r = p + 1; r < varied.size(); ++r) {
                const std::size_t k = varied[p], l = varied[r];
                std::vector<std::size_t> crossing;
                for (const std::size_t fl : flags) if (fl != k && fl != l) crossing.push_back(fl);
                for (const Value& v : corpus(k)) {
                    for (const Value& w : corpus(l)) {
                        Vector x = base;
                        x[k] = v;
                        x[l] = w;
                        if (crossing.empty()) {
                            out.push_back(std::move(x));
                            continue;
                        }
                        for (const std::size_t fl : crossing) {
                            for (const char bit : {'\0', '\1'}) {
                                Vector y = x;
                                y[fl] = Value(1, bit);
                                out.push_back(std::move(y));
                            }
                        }
                    }
                }
            }
        }
    }
    std::map<std::string, std::vector<std::size_t>> groups;
    for (const std::size_t k : varied) {
        if (const std::string g = lane_group(inputs[k].member); !g.empty() && inputs[k].type == 'f') groups[g].push_back(k);
    }
    for (const auto& [name, lanes] : groups) {
        std::vector<float> ref;
        for (const auto& [other, other_lanes] : groups) {
            if (other == name || other_lanes.size() != lanes.size()) continue;
            for (const std::size_t k : other_lanes) {
                float f;
                std::memcpy(&f, set[0][k].data(), 4);
                ref.push_back(f);
            }
            break;
        }
        if (ref.empty()) {
            for (const std::size_t k : lanes) {
                float f;
                std::memcpy(&f, set[0][k].data(), 4);
                ref.push_back(f);
            }
        }
        float length = 0;
        for (const float f : ref) length += f * f;
        length = std::sqrt(length);
        std::vector<std::vector<float>> cases;
        std::vector<float> parallel, opposite, perpendicular(ref.size(), 0.0f), zero(ref.size(), 0.0f), tiny;
        for (const float f : ref) {
            parallel.push_back(2 * f);
            opposite.push_back(-f);
            tiny.push_back(f / length * 1e-20f);
        }
        if (ref.size() >= 2) {
            perpendicular[0] = -ref[1];
            perpendicular[1] = ref[0];
        }
        cases = {parallel, opposite, perpendicular, zero, tiny};
        for (std::size_t lane = 0; lane < ref.size(); ++lane) {
            std::vector<float> nan = ref;
            nan[lane] = std::numeric_limits<float>::quiet_NaN();
            cases.push_back(nan);
        }
        for (const std::vector<float>& lanes_value : cases) {
            Vector x = set[0];
            for (std::size_t j = 0; j < lanes.size(); ++j) x[lanes[j]] = of_float(lanes_value[j]);
            out.push_back(std::move(x));
        }
    }
    for (const u64 seed : kSeeds) {
        std::mt19937_64 gen(seed);
        for (int r = 0; r < kRandomPerSeed; ++r) {
            Vector x = set[0];
            for (const std::size_t k : varied) x[k] = random_value(inputs[k].type, corpus(k), gen);
            out.push_back(std::move(x));
        }
    }
    return out;
}

std::vector<Input> inputs_of_members(const std::vector<Member>& members) {
    std::vector<Input> out;
    for (const Member& m : members) if (!m.output) out.push_back({m.name, m.type, std::nullopt});
    return out;
}

// The presence rows (RA5): asserted generated, by value, from the classes' own members, before anything runs.
std::string presence_problem(const ClassMembers& members, const Corpus& base) {
    const auto vectors_of = [&](const char* cls, std::vector<Input>& inputs) -> std::optional<std::vector<Vector>> {
        const auto it = members.find(cls);
        if (it == members.end()) return std::nullopt;
        inputs = inputs_of_members(it->second);
        return make_vectors(inputs, base);
    };
    const auto at = [](const std::vector<Input>& in, const std::string& name) {
        for (std::size_t k = 0; k < in.size(); ++k) if (in[k].member == name) return k;
        return in.size();
    };
    const auto missing = [&](const std::vector<Input>& in, std::initializer_list<const char*> names) -> std::string {
        for (const char* n : names) if (at(in, n) == in.size()) return std::string("no input ") + n;
        return {};
    };
    std::vector<Input> in;
    auto v = vectors_of("REAL4LERP", in);
    if (!v) return "REAL4LERP has no members in MODULE_CLASS_PORTS.tsv";
    if (std::string m = missing(in, {"start.x", "start.y", "start.z", "start.w", "end.x", "end.y", "end.z", "end.w", "blend", "clamp"}); !m.empty()) return "REAL4LERP: " + m;
    for (const float blend : {1.5f, -0.5f}) {
        const bool found = std::any_of(v->begin(), v->end(), [&](const Vector& x) {
            bool apart = false;
            for (const char lane : {'x', 'y', 'z', 'w'}) {
                apart |= x[at(in, std::string("start.") + lane)] != x[at(in, std::string("end.") + lane)];
            }
            return apart && x[at(in, "blend")] == of_float(blend) && x[at(in, "clamp")] == Value(1, '\1');
        });
        if (!found) return "no REAL4LERP vector with start != end, blend " + std::to_string(blend) + ", clamp 1";
    }
    v = vectors_of("STRINGSUBSTRING", in);
    if (!v) return "STRINGSUBSTRING has no members in MODULE_CLASS_PORTS.tsv";
    if (std::string m = missing(in, {"value_in", "start", "length"}); !m.empty()) return "STRINGSUBSTRING: " + m;
    for (const auto& [start, length] : {std::pair{1, 2}, std::pair{6, 5}}) {
        const bool found = std::any_of(v->begin(), v->end(), [&](const Vector& x) {
            return x[at(in, "value_in")] == "Ab9_xYz" && x[at(in, "start")] == raw(start) && x[at(in, "length")] == raw(length);
        });
        if (!found) return "no STRINGSUBSTRING vector (\"Ab9_xYz\", " + std::to_string(start) + ", " + std::to_string(length) + ")";
    }
    v = vectors_of("ACTOREQUAL", in);
    if (!v) return "ACTOREQUAL has no members in MODULE_CLASS_PORTS.tsv";
    if (std::string m = missing(in, {"value_left", "value_right"}); !m.empty()) return "ACTOREQUAL: " + m;
    const bool found = std::any_of(v->begin(), v->end(), [&](const Vector& x) {
        const Value& l = x[at(in, "value_left")];
        const Value& r = x[at(in, "value_right")];
        for (int k = 0; k < 24; ++k) if ((l[k] != r[k]) != (k == 23)) return false;
        return true;
    });
    if (!found) return "no ACTOREQUAL vector with two actors differing in byte 23 only";
    return {};
}

std::map<std::string, Value> domain_values(const es::HelperClass& row) {
    std::map<std::string, Value> out;
    std::istringstream words(row.domain);
    for (std::string w; words >> w;) {
        const std::size_t eq = w.find('=');
        if (eq == std::string::npos) continue;
        const std::string member = w.substr(0, eq), text = w.substr(eq + 1);
        for (const es::HelperPort& p : row.inputs) {
            if (p.member != member) continue;
            if (p.type == 'f') out[member] = of_float(std::strtof(text.c_str(), nullptr));
            else if (p.type == 'i') out[member] = raw(static_cast<int>(std::strtol(text.c_str(), nullptr, 0)));
            else if (p.type == 'b') out[member] = Value(1, text == "1" || text == "true" ? '\1' : '\0');
            else if (p.type == 'q') out[member] = raw(static_cast<u64>(std::strtoull(text.c_str(), nullptr, 0)));
            else out[member] = text;
        }
    }
    return out;
}

void row_literal_constants(const es::HelperClass& row, std::set<u64>& out) {
    for (const std::string& step : row.steps) {
        std::istringstream words(step);
        std::string op, arg;
        if ((words >> op >> arg) && (op == "f" || op == "i" || op == "q")) out.insert(std::strtoull(arg.c_str(), nullptr, 16));
    }
}

// Equal bits; floats also equal when both are NaN; a text by its bytes up to and including the NUL.
bool same_output(char type, const Value& ours, const Value& stock) {
    if (type == 'f' && ours.size() == 4 && stock.size() == 4) {
        float a, b;
        std::memcpy(&a, ours.data(), 4);
        std::memcpy(&b, stock.data(), 4);
        if (std::isnan(a) && std::isnan(b)) return true;
    }
    return ours == stock;
}

Value text_member(const char* p, std::size_t size) {
    const std::size_t n = strnlen(p, size);
    Value v(p, n);
    if (n < size) v += '\0';
    return v;
}

// ---- guarded calls: a fault in either module is a verdict about that body, never a harness crash ----------------------

using SetupFn = void (*)(Bindings*);
using GraphFn = void (*)(Graph*);
using ExecFn = i64 (*)(Thread*);
using GetFn = int (*)(Graph*, i64, i64, void*);
using SetFn = int (*)(Graph*, i64, i64, void*, bool*, i64);
using ExecuteFn = void (*)(void*);

// A body reading a stack byte it never wrote reads this, never the last call's leftovers: the ledger stays deterministic.
__declspec(noinline) void fill_stack() {
    u8 area[4096];
    __stosb(area, 0x3C, sizeof area);
}

bool guarded_setup(SetupFn f, Bindings* b) {
    fill_stack();
    __try { f(b); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
bool guarded_graph(GraphFn f, Graph* g) {
    fill_stack();
    __try { f(g); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
i64 g_last_exec = 0;
bool guarded_exec(ExecFn f, Thread* t) {
    fill_stack();
    __try { g_last_exec = f(t); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
bool guarded_set(SetFn f, Graph* g, i64 name, i64 type, void* value) {
    fill_stack();
    bool changed = false;
    __try { f(g, name, type, value, &changed, 0); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
bool guarded_get(GetFn f, Graph* g, i64 name, i64 type, void* out, int* ret) {
    fill_stack();
    __try { *ret = f(g, name, type, out); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
bool guarded_execute(ExecuteFn f, void* self) {
    fill_stack();
    __try { f(self); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// ---- the fake engine our module binds against: no engine node is in the graph, so nothing here is called per vector ----

i64 fake_nodefunction(void*, void*) { return 0; }
i64 fake_exprfunction(void*, void*) { return 0; }
void* fake_lookup(i64) { return reinterpret_cast<void*>(&fake_nodefunction); }
void* fake_exprlookup(i64) { return reinterpret_cast<void*>(&fake_exprfunction); }
void fake_log(...) {}
void fake_setter(void*, int, void*) {}
void fake_bind(i64, const char*, int, int* offset, void** setter) {
    *offset = 0;
    *setter = reinterpret_cast<void*>(&fake_setter);
}
std::vector<void*> g_blocks;
void* fake_alloc(void*, u64 n) {
    void* p = std::malloc(n + 16);
    std::memset(p, 0xCD, n + 16);
    g_blocks.push_back(p);
    return p;
}

void* symbol_at(HMODULE h, const es::ScriptModule& meta, const std::string& name) {
    const auto it = meta.symbols().find(name);
    return it == meta.symbols().end() ? nullptr : reinterpret_cast<char*>(h) + it->second;
}

// ---- one row's state through the run ------------------------------------------------------------------------------------

struct RowRun {
    es::HelperClass row;
    std::vector<Input> inputs;
    std::vector<Member> members;   // MODULE_CLASS_PORTS, offset order
    std::vector<Vector> vectors;
    std::vector<std::vector<Value>> ours;   // per vector, per row output
    std::vector<std::vector<Value>> ours_text_in;   // per vector: each text input's 64 bytes as our set left them
    std::set<u64> constants;
    std::vector<fs::path> modules;   // containers carrying the body
    u32 modules_run = 0;
    std::string exec_why, structure_why;
    bool exec_failed = false, exec_not_run = false, structure_failed = false, structure_not_run = false, cannot_confirm = false;
    std::optional<std::set<std::string>> written;
    double ours_ms = 0, stock_ms = 0;
};

void fail_exec(RowRun& r, std::string why) {
    if (r.exec_failed) return;
    r.exec_failed = true;
    r.exec_why = std::move(why);
}

std::string member_list(const std::vector<Member>& members, const std::set<std::string>& names) {
    std::string out;
    for (const Member& m : members) if (names.contains(m.name)) out += (out.empty() ? "" : ",") + m.name;
    return out.empty() ? "-" : out;
}

// ---- ours: every checked row in one synthetic graph built through the generic graph ops ----------------------------

std::optional<es::VarKind> kind_for(es::PinType t) {
    for (const es::VarKind k : {es::VarKind::Int, es::VarKind::Real, es::VarKind::Bool, es::VarKind::Symbol,
                                es::VarKind::Actor, es::VarKind::String}) {
        if (es::pin_type_accepts(t, k)) return k;
    }
    return std::nullopt;
}

struct OursVar { std::string name; u64 hash = 0; u64 typehash = 0; };
struct OursRow {
    RowRun* run = nullptr;
    std::vector<OursVar> in, out;
    std::vector<u32> sets;
};

std::string build_ours_graph(const es::NodeCatalog& cat, std::vector<OursRow>& rows, es::AuthoredGraph& g) {
    std::string why;
    const auto apply = [&](es::Edit e) {
        if (!e.graph) {
            why = e.refusal;
            return false;
        }
        g = std::move(*e.graph);
        return true;
    };
    g = {};
    if (!apply(es::add_node(g, cat, es::kOnStartType, 0, 0))) return "On Start: " + why;
    u32 last = g.nodes.back().id;
    for (OursRow& r : rows) {
        const es::HelperClass& row = r.run->row;
        const es::NodeTypeInfo* entry = nullptr;
        for (const es::NodeTypeInfo& t : cat.entries()) if (t.name == row.cls) entry = &t;
        if (!entry) return row.cls + ": no catalogue entry";
        if (!apply(es::add_node(g, cat, row.cls, 0, 200))) return row.cls + ": " + why;
        const u32 id = g.nodes.back().id;
        const auto port_kind = [&](const std::string& port) -> std::optional<es::VarKind> {
            for (const es::CatalogPort& p : entry->ports) if (p.name == port) return kind_for(p.type);
            return std::nullopt;
        };
        for (std::size_t k = 0; k < row.inputs.size(); ++k) {
            const auto kind = port_kind(row.inputs[k].member);
            if (!kind) return row.cls + ": no variable kind feeds " + row.inputs[k].member;
            const std::string var = "h" + std::to_string(id) + "_in" + std::to_string(k);
            if (!apply(es::add_variable(g, var, *kind)) || !apply(es::connect_variable(g, cat, var, id, row.inputs[k].member))) {
                return row.cls + " " + row.inputs[k].member + ": " + why;
            }
            r.in.push_back({var});
        }
        for (std::size_t k = 0; k < row.outputs.size(); ++k) {
            const auto kind = port_kind(row.outputs[k].member);
            if (!kind) return row.cls + ": no variable kind takes " + row.outputs[k].member;
            const std::string var = "h" + std::to_string(id) + "_out" + std::to_string(k);
            if (!apply(es::add_variable(g, var, *kind)) || !apply(es::add_node(g, cat, es::kSetVariableType, 0, 0))) return row.cls + ": " + why;
            const u32 set = g.nodes.back().id;
            if (!apply(es::set_node_variable(g, cat, set, var)) || !apply(es::connect_data(g, cat, id, row.outputs[k].member, set, "value")) ||
                !apply(es::connect_exec(g, cat, last, 0, set))) {
                return row.cls + " " + row.outputs[k].member + ": " + why;
            }
            r.out.push_back({var});
            r.sets.push_back(set);
            last = set;
        }
    }
    return {};
}

// The lowered graph names each authored variable `<name>_<name hash>` (graph_commands.cpp variable_member).
std::string bind_variable_hashes(const es::AuthoredGraph& g, const es::NodeCatalog& cat, std::vector<OursRow>& rows) {
    auto lowered = es::lower(g, cat, echo::model::Document{}, "helper_exec");
    if (!lowered.has_value()) return "lower: " + first_message(lowered.diagnostics());
    std::map<std::string, std::pair<u64, u64>> by_name;
    for (const es::ScriptVariable& v : lowered.value().variables) {
        if (v.ref.cls != es::ReferentClass::Variable || !v.ref.var_kind) continue;
        std::string kind(es::var_kind_name(*v.ref.var_kind));
        std::transform(kind.begin(), kind.end(), kind.begin(), [](char c) { return static_cast<char>(std::tolower(c)); });
        u64 typehash = 0;
        for (const module_abi::Kind& known : module_abi::kKinds) if (kind == known.name) typehash = known.typehash;
        if (typehash == 0) return "variable kind " + kind + " has no type hash";
        const std::size_t cut = v.ref.name.rfind('_');
        by_name[v.ref.name.substr(0, cut)] = {std::stoull(v.ref.name.substr(cut + 1), nullptr, 16), typehash};
    }
    for (OursRow& r : rows) {
        for (auto* list : {&r.in, &r.out}) {
            for (OursVar& v : *list) {
                const auto it = by_name.find(v.name);
                if (it == by_name.end()) return "variable " + v.name + " was not lowered";
                v.hash = it->second.first;
                v.typehash = it->second.second;
            }
        }
    }
    return {};
}

struct BuiltOurs { fs::path dll, pdb; };

std::optional<BuiltOurs> build_ours(const es::MsvcToolset& toolset, const es::AuthoredGraph& g, const es::NodeCatalog& cat,
                                    const fs::path& work, std::string& why) {
    auto generated = es::generate(g, cat, echo::model::Document{}, "helper_exec");
    if (!generated.has_value()) {
        why = "codegen refuses: " + first_message(generated.diagnostics());
        return std::nullopt;
    }
    const std::string& cpp = generated.value().cpp;
    u64 h = 0xcbf29ce484222325ull;
    for (const char c : cpp) h = (h ^ static_cast<u8>(c)) * 0x100000001b3ull;
    const fs::path dir = work / "ours" / hex16(h);   // cached by the generated source
    auto key = echo::keys::map_scoped("helper_exec", hex16(h));
    if (!key.has_value()) {
        why = "no module key";
        return std::nullopt;
    }
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        fs::path pdb = e.path();
        if (e.path().extension() == ".dll" && fs::exists(pdb.replace_extension(".pdb"))) return BuiltOurs{e.path(), pdb};
    }
    auto built = es::build_script_dll(toolset, cpp, key.value(), dir);
    if (!built.ok()) {
        why = "codegen refuses: build: " + first_message(built.diagnostics());
        return std::nullopt;
    }
    return BuiltOurs{built.value().dll, built.value().pdb};
}

std::string run_ours(const BuiltOurs& built, std::vector<OursRow>& rows) {
    const HMODULE h = LoadLibraryW(built.dll.wstring().c_str());
    if (!h) return "our module does not load";
    auto meta = es::ScriptModule::open(package(built.dll, built.pdb), "helper_exec");
    if (!meta.has_value()) return "our module does not open";
    Bindings b{};
    b.slot[0] = reinterpret_cast<void*>(&fake_lookup);
    b.slot[1] = reinterpret_cast<void*>(&fake_exprlookup);
    b.slot[2] = reinterpret_cast<void*>(&fake_bind);
    b.slot[3] = reinterpret_cast<void*>(&fake_bind);
    b.slot[12] = reinterpret_cast<void*>(&fake_log);
    b.slot[52] = reinterpret_cast<void*>(&fake_log);
    b.slot[53] = reinterpret_cast<void*>(&fake_log);
    const auto setup = reinterpret_cast<SetupFn>(GetProcAddress(h, "setup_bindings"));
    if (!setup || !guarded_setup(setup, &b)) return "our setup_bindings faulted";
    Graph graph{};
    graph.name = "helper_exec";
    graph.alloc = reinterpret_cast<void*>(&fake_alloc);
    graph.nodesize = 256;
    graph.gametime = 1000;
    graph.deltatime = 16667;
    if (!b.slot[4] || !guarded_graph(reinterpret_cast<GraphFn>(b.slot[4]), &graph) || !graph.threads) return "our graph does not allocate";
    const auto get = reinterpret_cast<GetFn>(b.slot[15]);
    const auto set = reinterpret_cast<SetFn>(b.slot[16]);
    if (!get || !set) return "our module binds no variable accessors";
    for (OursRow& r : rows) {
        const auto start = std::chrono::steady_clock::now();
        std::vector<ExecFn> fns;
        for (const u32 id : r.sets) {
            char name[40];
            std::snprintf(name, sizeof name, "execute_node_%llx", static_cast<unsigned long long>(id));
            const auto fn = reinterpret_cast<ExecFn>(symbol_at(h, meta.value(), name));
            if (!fn) {
                fail_exec(*r.run, std::string("our module has no ") + name);
                break;
            }
            fns.push_back(fn);
        }
        if (r.run->exec_failed) continue;
        r.run->ours.reserve(r.run->vectors.size());
        for (std::size_t j = 0; j < r.run->vectors.size() && !r.run->exec_failed; ++j) {
            const Vector& x = r.run->vectors[j];
            for (std::size_t k = 0; k < r.in.size(); ++k) {
                const char type = r.run->row.inputs[k].type;
                std::string bytes = x[k];
                const char* text = bytes.c_str();
                void* value = type == 's' ? static_cast<void*>(&text) : static_cast<void*>(bytes.data());
                if (!guarded_set(set, &graph, static_cast<i64>(r.in[k].hash), static_cast<i64>(r.in[k].typehash), value)) {
                    fail_exec(*r.run, "our variable set faulted on vector " + std::to_string(j));
                }
            }
            // A body may read past a text's end (SubString does), so stock is given the same 64 bytes our set left.
            std::vector<Value> text_in(r.in.size());
            for (std::size_t k = 0; k < r.in.size(); ++k) {
                if (r.run->row.inputs[k].type != 's') continue;
                alignas(16) u8 got[80];
                int ret = 0;
                if (!guarded_get(get, &graph, static_cast<i64>(r.in[k].hash), static_cast<i64>(r.in[k].typehash), got, &ret) || ret != 1) continue;
                const char* p = *reinterpret_cast<const char* const*>(got);
                if (p && std::string(p, strnlen(p, 64)) == x[k].substr(0, 63)) text_in[k] = Value(p, 64);
            }
            r.run->ours_text_in.push_back(std::move(text_in));
            for (std::size_t k = 0; k < fns.size() && !r.run->exec_failed; ++k) {
                Thread& t = static_cast<Thread*>(graph.threads)[0];
                // the allocator's fill byte would read as a pending delayed init, and the node would wait without running
                t.currentnode = static_cast<i64>(r.sets[k]);
                t.nodestate = 0;
                t.needsdelayinit = t.initializeinprogress = t.manualupdate = t.fastforward = false;
                if (!guarded_exec(fns[k], &t)) fail_exec(*r.run, "our compiled node faulted on vector " + std::to_string(j));
                else if (g_last_exec < 0) fail_exec(*r.run, "our compiled node waited on vector " + std::to_string(j));
            }
            std::vector<Value> outs;
            for (std::size_t k = 0; k < r.out.size() && !r.run->exec_failed; ++k) {
                alignas(16) u8 buf[80];
                std::memset(buf, 0xEE, sizeof buf);
                int ret = 0;
                if (!guarded_get(get, &graph, static_cast<i64>(r.out[k].hash), static_cast<i64>(r.out[k].typehash), buf, &ret) || ret != 1) {
                    fail_exec(*r.run, "our variable read failed on vector " + std::to_string(j));
                    break;
                }
                const char type = r.run->row.outputs[k].type;
                if (type == 's') {
                    const char* p = *reinterpret_cast<const char* const*>(buf);
                    outs.push_back(p ? text_member(p, 64) : Value());
                } else {
                    outs.emplace_back(reinterpret_cast<const char*>(buf), type_size(type));
                }
            }
            r.run->ours.push_back(std::move(outs));
        }
        r.run->ours_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    }
    return {};
}

// ---- stock: the module's own Execute on a 16-aligned struct, the inputs at their member offsets ----------------------

void fill_inputs(u8* buf, const RowRun& r, const Vector& x, const std::vector<const Member*>& at, const std::vector<Value>* text_in) {
    for (std::size_t k = 0; k < x.size(); ++k) {
        const Member& m = *at[k];
        if (r.inputs[k].type == 's' && text_in && k < text_in->size() && !(*text_in)[k].empty()) {
            std::memcpy(buf + m.offset, (*text_in)[k].data(), (std::min)((*text_in)[k].size(), static_cast<std::size_t>(m.size)));
        } else if (r.inputs[k].type == 's') {
            const std::size_t n = (std::min)(x[k].size(), static_cast<std::size_t>(m.size - 1));
            std::memcpy(buf + m.offset, x[k].data(), n);
            buf[m.offset + n] = 0;
        } else {
            std::memcpy(buf + m.offset, x[k].data(), (std::min)(x[k].size(), static_cast<std::size_t>(m.size)));
        }
    }
}

// The struct ends flush against a no-access page (and the page below its own is no-access too), so a stock body
// that writes past its members faults inside guarded_execute instead of corrupting the harness's memory.
u8* fenced_struct() {
    static u8* const at = []() -> u8* {
        SYSTEM_INFO si;
        GetSystemInfo(&si);
        const std::size_t page = si.dwPageSize;
        auto* base = static_cast<u8*>(VirtualAlloc(nullptr, 3 * page, MEM_RESERVE | MEM_COMMIT, PAGE_NOACCESS));
        DWORD old = 0;
        if (!base || !VirtualProtect(base + page, page, PAGE_READWRITE, &old)) return nullptr;
        return base + 2 * page - kStructBytes;
    }();
    return at;
}

// --helper-plant-overrun C: C's stock body is replaced by one that writes far past the struct (the fence's must-fail)
std::string g_plant_overrun;
bool g_plant_zero_text_tail = false;   // the old harness: stock's text inputs are zero past the NUL, ours keep what our set left

const std::vector<Value>* stock_text_in(const RowRun& r, std::size_t j) {
    return !g_plant_zero_text_tail && j < r.ours_text_in.size() ? &r.ours_text_in[j] : nullptr;
}
void planted_overrun(void* self) { std::memset(self, 0x5A, kStructBytes + 65536); }

// --helper-plant-death C: C's stock body ends the process with a /GS failure's status, which no SEH guard can contain
std::string g_plant_death;
void planted_death(void*) {
    std::fflush(stdout);
    TerminateProcess(GetCurrentProcess(), STATUS_STACK_BUFFER_OVERRUN);
}

// --helper-plant-constant C: after C's stock body a synthetic body overwrites the first output, but only when the first
// input holds kPlantedConstant (1975.0f), which is in no base list. Only the harvest can put it in the corpus.
std::string g_plant_constant;
constexpr u32 kPlantedConstant = 0x44F6E000;
std::vector<u8> g_planted_tail_code;
ExecuteFn g_planted_stock = nullptr;
ExecuteFn g_planted_tail = nullptr;
void planted_constant(void* self) {
    g_planted_stock(self);
    g_planted_tail(self);
}

void append_u32(std::vector<u8>& code, u32 v) {
    for (int k = 0; k < 4; ++k) code.push_back(static_cast<u8>(v >> (8 * k)));
}

std::string plant_constant_tail(const std::vector<Member>& members, const es::HelperClass& row) {
    const Member* in = row.inputs.empty() ? nullptr : member_named(members, row.inputs[0].member);
    const Member* out = row.outputs.empty() ? nullptr : member_named(members, row.outputs[0].member);
    if (!in || !out || in->size != 4 || out->size < 4) return "--helper-plant-constant needs a row whose first input and first output are 4-byte members";
    std::vector<u8> code{0x81, 0xB9};  // cmp dword [rcx+in], K
    append_u32(code, static_cast<u32>(in->offset));
    append_u32(code, kPlantedConstant);
    code.insert(code.end(), {0x75, 0x0A, 0xC7, 0x81});  // jne over the store; mov dword [rcx+out], ~K
    append_u32(code, static_cast<u32>(out->offset));
    append_u32(code, ~kPlantedConstant);
    code.push_back(0xC3);
    void* at = VirtualAlloc(nullptr, code.size(), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    DWORD was = 0;
    if (!at) return "the synthetic body could not be allocated";
    std::memcpy(at, code.data(), code.size());
    if (!VirtualProtect(at, code.size(), PAGE_EXECUTE_READ, &was)) return "the synthetic body could not be made executable";
    FlushInstructionCache(GetCurrentProcess(), at, code.size());
    g_planted_tail = reinterpret_cast<ExecuteFn>(at);
    g_planted_tail_code = std::move(code);
    return {};
}

std::string vector_text(const Vector& x) {
    std::string out;
    for (const Value& v : x) out += (out.empty() ? "" : " ") + hex_bytes(v);
    return out;
}

// The first fault is kept even after an earlier vector differed: the row is not run, and the fault says why.
// R-H2-1: the cause goes into the ledger and the user's text, so it names the body and import, never a module hash.
void cannot_confirm(RowRun& r, const std::string& cause) {
    if (r.cannot_confirm) return;
    r.cannot_confirm = true;
    r.exec_why = cause;
}

void note_stock_fault(RowRun& r, std::size_t vector, const std::string& fault) {
    std::printf("helper.exec: %s %s\n", r.row.cls.c_str(), fault.c_str());
    cannot_confirm(r, "stock body faulted (" + r.row.cls + "::Execute) on input vector " + std::to_string(vector) +
                          "; the fault was contained, so its results cannot be trusted");
}

// The import an IAT slot of the mapped module holds, as "<dll>'s <name>"; empty when no import descriptor owns the slot.
std::string import_at_slot(HMODULE h, u32 slot) {
    const auto* base = reinterpret_cast<const u8*>(h);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
    const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (dir.VirtualAddress == 0) return {};
    for (auto* d = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); d->Name != 0; ++d) {
        if (slot < d->FirstThunk || (slot - d->FirstThunk) % 8 != 0) continue;
        const u32 index = (slot - d->FirstThunk) / 8;
        const auto* names = reinterpret_cast<const u64*>(base + (d->OriginalFirstThunk ? d->OriginalFirstThunk : d->FirstThunk));
        for (u32 k = 0; names[k] != 0; ++k) {
            if (k != index) continue;
            const std::string dll = reinterpret_cast<const char*>(base + d->Name);
            if (IMAGE_SNAP_BY_ORDINAL64(names[k])) return dll + "'s import by ordinal " + std::to_string(IMAGE_ORDINAL64(names[k]));
            return dll + "'s " + reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + static_cast<u32>(names[k]))->Name;
        }
    }
    return {};
}

void run_stock_module(RowRun& r, HMODULE h, const es::ScriptModule& meta, const std::string& stem, std::ofstream& log) {
    const std::string sym = r.row.cls + "::Execute";
    auto fn = reinterpret_cast<ExecuteFn>(symbol_at(h, meta, sym));
    if (r.row.cls == g_plant_overrun) fn = &planted_overrun;
    else if (fn && r.row.cls == g_plant_death) fn = &planted_death;
    else if (fn && r.row.cls == g_plant_constant) {
        g_planted_stock = fn;
        fn = &planted_constant;
    }
    if (!fn) {
        r.exec_not_run = true;
        if (r.exec_why.empty()) r.exec_why = "no " + sym + " in " + stem;
        return;
    }
    for (const u32 slot : es::body_import_slots(meta, sym)) {
        if (const std::string import = import_at_slot(h, slot); !import.empty()) {
            std::printf("helper.exec: %s calls %s in %s, which the check cannot bind\n", sym.c_str(), import.c_str(), stem.c_str());
            cannot_confirm(r, "the game's " + sym + " calls " + import + ", an import the check cannot bind");
            return;
        }
    }
    std::vector<const Member*> in_at, out_at;
    for (const es::HelperPort& p : r.row.inputs) in_at.push_back(member_named(r.members, p.member));
    for (const es::HelperOutput& o : r.row.outputs) out_at.push_back(member_named(r.members, o.member));
    if (std::find(in_at.begin(), in_at.end(), nullptr) != in_at.end() || std::find(out_at.begin(), out_at.end(), nullptr) != out_at.end()) {
        fail_exec(r, "a row member is not a member of the game's class");
        return;
    }
    int struct_end = 0;
    for (const Member& m : r.members) struct_end = (std::max)(struct_end, m.offset + m.size);
    u8* const buf = fenced_struct();
    if (!buf) {
        r.exec_not_run = true;
        if (r.exec_why.empty()) r.exec_why = "the fenced struct buffer could not be allocated";
        return;
    }
    static u8 before[kStructBytes];
    std::set<std::string> written;
    bool compared = !r.exec_failed;
    const auto start = std::chrono::steady_clock::now();
    for (std::size_t j = 0; j < r.vectors.size(); ++j) {
        std::memset(buf, 0, kStructBytes);
        fill_inputs(buf, r, r.vectors[j], in_at, stock_text_in(r, j));
        if (!guarded_execute(fn, buf)) {
            note_stock_fault(r, j, "stock body faulted (" + sym + ") on " + stem + " vector " + std::to_string(j) + " inputs " + vector_text(r.vectors[j]));
            return;
        }
        if (compared) {
            for (std::size_t k = 0; k < out_at.size(); ++k) {
                const Member& m = *out_at[k];
                const char type = r.row.outputs[k].type;
                const Value stock = type == 's' ? text_member(reinterpret_cast<const char*>(buf + m.offset), static_cast<std::size_t>(m.size))
                                                : Value(reinterpret_cast<const char*>(buf + m.offset), static_cast<std::size_t>(m.size));
                if (j < r.ours.size() && k < r.ours[j].size() && same_output(type, r.ours[j][k], stock)) continue;
                fail_exec(r, "vector " + std::to_string(j) + " " + m.name + " differs on " + stem);
                if (log) {
                    log << r.row.cls << " " << stem << " vector " << j << " inputs";
                    for (const Value& v : r.vectors[j]) log << " " << hex_bytes(v);
                    log << " " << m.name << " ours " << (j < r.ours.size() && k < r.ours[j].size() ? hex_bytes(r.ours[j][k]) : "-")
                        << " stock " << hex_bytes(stock) << "\n";
                }
                compared = false;
                break;
            }
        }
        for (const u8 preset : kWrittenPresets) {
            std::memset(buf, preset, kStructBytes);
            fill_inputs(buf, r, r.vectors[j], in_at, stock_text_in(r, j));
            std::memcpy(before, buf, static_cast<std::size_t>(struct_end));
            if (!guarded_execute(fn, buf)) {
                note_stock_fault(r, j, "stock body faulted (" + sym + ") on " + stem + " vector " + std::to_string(j) + " inputs " + vector_text(r.vectors[j]));
                return;
            }
            for (const Member& m : r.members) {
                if (!written.contains(m.name) && std::memcmp(buf + m.offset, before + m.offset, static_cast<std::size_t>(m.size)) != 0) {
                    written.insert(m.name);
                }
            }
        }
    }
    r.stock_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    ++r.modules_run;
    if (!r.written) r.written = written;
    else if (*r.written != written) fail_exec(r, "the game's helper writes " + member_list(r.members, written) + " on " + stem);
}

// ---- the ledger: verdicts only, sorted, sealed ----------------------------------------------------------------------

std::string ledger_text(const std::vector<std::string>& lines) {
    std::string out = "# seal " + es::ledger_seal(lines) + "\n" + std::string(es::kHelperLedgerHeader) + "\n";
    for (const std::string& l : lines) out += l + "\n";
    return out;
}

std::string verdict_line(const es::HelperVerdict& v) {
    std::string writes;
    for (const std::string& w : v.writes) writes += (writes.empty() ? "" : ",") + w;
    return v.cls + "\t" + kind_name(v.kind) + "\t" + hex16(v.key) + "\t" + std::to_string(v.modules_with_body) + "\t" +
           std::to_string(v.modules_run) + "\t" + std::to_string(v.vectors) + "\t" + verdict_letter(v.exec) + "\t" +
           verdict_letter(v.structure) + "\t" + (writes.empty() ? "-" : writes) + "\t" + v.why;
}

std::string tab_free(std::string s) {
    std::replace(s.begin(), s.end(), '\t', ' ');
    std::replace(s.begin(), s.end(), '\n', ' ');
    std::replace(s.begin(), s.end(), '\r', ' ');
    return s;
}

// ---- scratch catalogues for the mutants: a copy of the catalogue dir with one edit ---------------------------------

// ReplaceOperand's member is "<step>=<input>": every step operand #<step> reads input <input> instead
enum class RowEdit { MutateLastStep, DropOutput, ReplaceOperand, ClearAlias };

std::string edit_table(const fs::path& tsv, const std::string& cls, RowEdit edit, const std::string& member) {
    std::vector<std::string> lines = read_lines(tsv);
    bool done = false;
    for (std::string& line : lines) {
        std::vector<std::string> f = split(line, '\t');
        if (f.size() != 12 || f[0] != cls || f[1] == "kind") continue;
        if (edit == RowEdit::ClearAlias) {
            f[7].clear();
        } else if (edit == RowEdit::DropOutput) {
            // 4.1 lists every member, so the dropped output stays in the row as an input (an in-out member already is one):
            // the row then describes its outputs without it, while the game's helper still writes it
            std::string kept, dropped;
            for (const std::string& o : split(f[5], ' ')) {
                if (o.empty()) continue;
                if (o.substr(0, o.find(':')) == member) dropped = o.substr(0, o.find('='));
                else kept += (kept.empty() ? "" : " ") + o;
            }
            if (dropped.empty()) continue;   // another kind's row of the class, without that output
            if (kept.empty()) return "the " + cls + " row has no output besides " + member;
            bool already_input = false;
            for (const std::string& i : split(f[4], ' ')) already_input |= !i.empty() && i.substr(0, i.find(':')) == member;
            if (!already_input) f[4] += (f[4].empty() ? "" : " ") + dropped;
            f[5] = kept;
        } else if (edit == RowEdit::ReplaceOperand) {
            const std::size_t eq = member.find('=');
            const std::string from = "#" + member.substr(0, eq), to = eq == std::string::npos ? std::string() : member.substr(eq + 1);
            std::string steps;
            bool replaced = false;
            for (const std::string& step : split(f[6], '|')) {
                std::string out;
                for (const std::string& w : split(step, ' ')) {
                    const bool hit = !to.empty() && w == from && !out.empty();
                    replaced |= hit;
                    out += (out.empty() ? "" : " ") + (hit ? to : w);
                }
                steps += (steps.empty() ? "" : "|") + out;
            }
            if (!replaced) continue;
            f[6] = steps;
        } else if (!f[6].empty()) {
            std::vector<std::string> steps = split(f[6], '|');
            const std::string mutated = es::mutated_step(steps.back());
            if (mutated.empty()) return "no other operation has the types of '" + steps.back() + "', and it has no two operands to swap";
            steps.back() = mutated;
            f[6].clear();
            for (const std::string& s : steps) f[6] += (f[6].empty() ? "" : "|") + s;
        } else {
            // an identity row: its first identity ref reads another input of the same type
            std::vector<std::string> outs = split(f[5], ' ');
            const std::vector<std::string> ins = split(f[4], ' ');
            bool swapped = false;
            for (std::string& o : outs) {
                const std::size_t eq = o.find('=');
                if (swapped || eq == std::string::npos || o[eq + 1] == '#' || o[eq + 1] == '?') continue;
                const std::size_t n = std::strtoul(o.c_str() + eq + 1, nullptr, 10);
                const char type = o[eq - 1];
                for (std::size_t m = 0; m < ins.size() && !swapped; ++m) {
                    if (m != n && !ins[m].empty() && ins[m].back() == type) {
                        o = o.substr(0, eq + 1) + std::to_string(m);
                        swapped = true;
                    }
                }
            }
            if (!swapped) return "the " + cls + " row has no input to swap";
            f[5].clear();
            for (const std::string& o : outs) f[5] += (f[5].empty() ? "" : " ") + o;
        }
        line.clear();
        for (const std::string& x : f) line += (line.empty() && &x == &f.front() ? "" : "\t") + x;
        done = true;
    }
    if (!done && edit == RowEdit::DropOutput) return "no " + cls + " row has the output " + member;
    if (!done && edit == RowEdit::ReplaceOperand) return "no " + cls + " row has a step operand to replace by " + member;
    if (!done) return "no " + cls + " row in " + tsv.string();
    std::string text;
    for (const std::string& l : lines) text += l + "\n";
    return write_file(tsv, text) ? std::string{} : "cannot write " + tsv.string();
}

// Each row of rows_file takes the place of the table's row of the same class and kind, or joins the table.
std::string put_rows(const fs::path& tsv, const fs::path& rows_file) {
    std::vector<std::string> lines = read_lines(tsv);
    std::size_t put = 0;
    for (const std::string& row : read_lines(rows_file)) {
        if (row.empty() || row.starts_with('#')) continue;
        const std::vector<std::string> f = split(row, '\t');
        if (f.size() != 12) return rows_file.string() + " has a row without 12 columns: " + tab_free(row);
        bool replaced = false;
        for (std::string& line : lines) {
            const std::vector<std::string> g = split(line, '\t');
            if (g.size() == 12 && g[0] == f[0] && g[1] == f[1]) line = row, replaced = true;
        }
        if (!replaced) lines.push_back(row);
        ++put;
    }
    if (put == 0) return rows_file.string() + " has no rows";
    std::string text;
    for (const std::string& l : lines) text += l + "\n";
    return write_file(tsv, text) ? std::string{} : "cannot write " + tsv.string();
}

std::optional<fs::path> scratch_catalog(const fs::path& catalog, const fs::path& work, std::string& why) {
    const fs::path dir = work / "catalog";
    std::error_code ec;
    if (!echo::test::claim_scratch(dir, {catalog})) {
        why = dir.string() + " is not a folder this tool may empty";
        return std::nullopt;
    }
    fs::copy(catalog, dir, fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
    if (ec) {
        why = "cannot copy the catalogue to " + dir.string() + ": " + ec.message();
        return std::nullopt;
    }
    return dir;
}

std::string flip_verdict(const fs::path& ledger_file, const std::string& cls, bool reseal, const fs::path& out_file) {
    std::string seal;
    std::vector<std::string> data;
    for (const std::string& line : read_lines(ledger_file)) {
        if (line.starts_with("# seal ")) seal = line.substr(7);
        else if (!line.empty() && !line.starts_with('#') && line != es::kHelperLedgerHeader) data.push_back(line);
    }
    bool flipped = false;
    for (std::string& line : data) {
        std::vector<std::string> f = split(line, '\t');
        if (f.size() != 10 || f[0] != cls || flipped) continue;
        f[6] = f[6] == "P" ? "F" : "P";
        line = f[0];
        for (std::size_t k = 1; k < f.size(); ++k) line += "\t" + f[k];
        flipped = true;
    }
    if (!flipped) return "no " + cls + " verdict in " + ledger_file.string();
    std::string text = ledger_text(data);
    if (!reseal) text = "# seal " + seal + text.substr(text.find('\n'));
    std::error_code ec;
    fs::create_directories(out_file.parent_path(), ec);
    return write_file(out_file, text) ? std::string{} : "cannot write " + out_file.string();
}

std::string first_difference(const std::string& ours, const std::string& theirs) {
    const std::vector<std::string> a = split(ours, '\n'), b = split(theirs, '\n');
    for (std::size_t k = 0; k < (std::max)(a.size(), b.size()); ++k) {
        const std::string x = k < a.size() ? a[k] : "(end)", y = k < b.size() ? b[k] : "(end)";
        if (x != y) return "line " + std::to_string(k + 1) + ": regenerated '" + tab_free(x) + "', checked in '" + tab_free(y) + "'";
    }
    return "line endings or a trailing byte";
}

bool take_lift_off(const std::string& list) {
    std::vector<std::string> kinds;
    for (const std::string& k : split(list, ',')) if (!k.empty()) kinds.push_back(k);
    if (const std::vector<std::string> unknown = es::set_lift_kinds_off(kinds); !unknown.empty()) {
        std::printf("FAIL helper.exec: unknown --lift-off kind %s\n", unknown.front().c_str());
        return false;
    }
    return true;
}

}  // namespace

// The helper check harness's grant (graph_commands.hpp): only in this executable do ExecCheck loads build checked rows
// ungated; the library's own definition (helper_exec_grant.cpp) is then never linked.
bool echo::script::detail::helper_exec_check_granted() noexcept { return true; }

// mod_load --helper-exec <corpus> <catalog-dir> <exit-pins> <work-dir> [--class C] [--write-ledger DIR] [--log FILE]
//   [--helper-rows FILE] [--helper-mutate-row C] [--helper-drop-output C:member] [--helper-empty-ledger] [--helper-exec-skip-stock] [--helper-plant-overrun C]
//   [--helper-plant-death C] [--helper-plant-constant C] [--helper-harvest-nothing] [--helper-corpus-drop-text N] [--helper-corpus-drop-real X] [--helper-export-probe]
//   [--compare-ledger FILE [--compare-flip C]] [--lift-off kind,...] [--helper-no-writeback] [--helper-replace-operand C:step=input] [--helper-plant-zero-text-tail]
int run_helper_exec(int argc, char** argv) {
    if (argc < 6) {
        std::printf("usage: mod_load --helper-exec <corpus> <catalog-dir> <exit-pins> <work-dir> [--class C] [--write-ledger DIR] "
                    "[--log FILE] [--helper-rows FILE] [--helper-mutate-row C] [--helper-drop-output C:member] [--helper-empty-ledger] "
                    "[--helper-exec-skip-stock] [--helper-plant-overrun C] [--helper-plant-death C] [--helper-plant-constant C] [--helper-harvest-nothing] "
                    "[--helper-corpus-drop-text N] [--helper-corpus-drop-real X] [--helper-export-probe] [--compare-ledger FILE [--compare-flip C]] [--lift-off kind,...] "
                    "[--helper-no-writeback] [--helper-replace-operand C:step=input] [--helper-plant-zero-text-tail]\n");
        return 64;
    }
    const fs::path corpus = argv[2], exit_pins = argv[4], work = argv[5];
    fs::path catalog = argv[3];
    std::set<std::string> only;
    std::optional<fs::path> ledger_dir, log_file, compare_file;
    std::string mutate_row, drop_output, replace_operand, compare_flip;
    std::optional<fs::path> rows_file;
    bool skip_stock = false, empty_ledger = false;
    std::optional<std::size_t> drop_text;
    std::optional<float> drop_real;
    bool export_probe = false;
    std::optional<u32> expect_modules;
    std::string skip_module;
    for (int i = 6; i < argc; ++i) {
        const std::string a = argv[i];
        const bool has_value = i + 1 < argc;
        if (a == "--helper-exec-skip-stock") skip_stock = true;
        else if (a == "--helper-empty-ledger") empty_ledger = true;
        else if (a == "--class" && has_value) only.insert(argv[++i]);
        else if (a == "--write-ledger" && has_value) ledger_dir = argv[++i];
        else if (a == "--log" && has_value) log_file = argv[++i];
        else if (a == "--compare-ledger" && has_value) compare_file = argv[++i];
        else if (a == "--compare-flip" && has_value) compare_flip = argv[++i];
        else if (a == "--helper-mutate-row" && has_value) mutate_row = argv[++i];
        else if (a == "--helper-drop-output" && has_value) drop_output = argv[++i];
        else if (a == "--helper-replace-operand" && has_value) replace_operand = argv[++i];
        else if (a == "--helper-no-writeback") es::detail::g_mutant_inout_no_writeback = true;
        else if (a == "--helper-rows" && has_value) rows_file = argv[++i];
        else if (a == "--expect-modules" && has_value) expect_modules = static_cast<u32>(std::strtoul(argv[++i], nullptr, 10));
        else if (a == "--helper-skip-module" && has_value) skip_module = argv[++i];
        else if (a == "--helper-plant-overrun" && has_value) g_plant_overrun = argv[++i];
        else if (a == "--helper-plant-zero-text-tail") g_plant_zero_text_tail = true;
        else if (a == "--helper-plant-death" && has_value) g_plant_death = argv[++i];
        else if (a == "--helper-plant-constant" && has_value) g_plant_constant = argv[++i];
        else if (a == "--helper-harvest-nothing") es::detail::g_mutant_harvest_nothing = true;
        else if (a == "--helper-export-probe") export_probe = true;
        else if (a == "--helper-corpus-drop-text" && has_value) drop_text = std::strtoull(argv[++i], nullptr, 10);
        else if (a == "--helper-corpus-drop-real" && has_value) drop_real = std::strtof(argv[++i], nullptr);
        else if (a == "--lift-off" && has_value) {
            if (!take_lift_off(argv[++i])) return 64;
        } else return std::printf("FAIL helper.exec: unknown argument %s\n", a.c_str()), 64;
    }
    if (!compare_flip.empty() && !compare_file) return std::printf("FAIL helper.exec: --compare-flip needs --compare-ledger\n"), 64;
    std::error_code ec;
    fs::create_directories(work, ec);

    const fs::path script_dir = corpus / "StreamingScriptWin10";
    const std::map<u64, fs::path> containers = fs::is_directory(script_dir, ec) ? index_containers(script_dir) : std::map<u64, fs::path>{};
    if (containers.empty()) {
        std::printf("FAIL helper.exec: the installed game's script modules were not found at %s, so the helper check results "
                    "cannot be confirmed\n", script_dir.string().c_str());
        return 3;
    }

    if (rows_file || !mutate_row.empty() || !drop_output.empty() || !replace_operand.empty() || empty_ledger) {
        std::string why;
        const auto scratch = scratch_catalog(catalog, work, why);
        if (!scratch) return std::printf("FAIL helper.exec: %s\n", why.c_str()), 1;
        catalog = *scratch;
        if (rows_file) why = put_rows(catalog / "HELPER_CLASSES.tsv", *rows_file);
        if (why.empty() && !mutate_row.empty()) {
            why = edit_table(catalog / "HELPER_CLASSES.tsv", mutate_row, RowEdit::MutateLastStep, {});
            // the mutated steps are no longer its alias's, so the scratch row stands as its own entry
            if (why.empty()) why = edit_table(catalog / "HELPER_CLASSES.tsv", mutate_row, RowEdit::ClearAlias, {});
        }
        if (why.empty() && !drop_output.empty()) {
            const std::size_t colon = drop_output.find(':');
            why = colon == std::string::npos ? "--helper-drop-output takes C:member"
                                             : edit_table(catalog / "HELPER_CLASSES.tsv", drop_output.substr(0, colon),
                                                          RowEdit::DropOutput, drop_output.substr(colon + 1));
        }
        if (why.empty() && !replace_operand.empty()) {
            const std::size_t colon = replace_operand.find(':');
            why = colon == std::string::npos ? "--helper-replace-operand takes C:step=input"
                                             : edit_table(catalog / "HELPER_CLASSES.tsv", replace_operand.substr(0, colon),
                                                          RowEdit::ReplaceOperand, replace_operand.substr(colon + 1));
        }
        if (why.empty() && empty_ledger) {
            why = write_file(catalog / "HELPER_LEDGER.tsv", ledger_text({})) ? "" : "cannot write the empty ledger";
        }
        if (!why.empty()) return std::printf("FAIL helper.exec: %s\n", why.c_str()), 1;
    }

    const ClassMembers members = read_class_members(catalog);
    Corpus base = make_corpus({});
    if (drop_text) std::erase(base.of['s'], boundary_text_of_length(*drop_text));
    if (drop_real) std::erase(base.of['f'], of_float(*drop_real));
    if (const std::string p = corpus_problem(base); !p.empty()) return std::printf("FAIL helper.corpus: %s\n", p.c_str()), 1;
    if (const std::string p = presence_problem(members, base); !p.empty()) return std::printf("FAIL helper.presence: %s\n", p.c_str()), 1;
    std::printf("helper.corpus: every type's corpus filled, sets A and B apart; presence rows generated\n");

    const auto table = es::load_helper_table(catalog);
    if (!table.has_value()) return std::printf("FAIL helper.exec: %s\n", first_message(table.diagnostics()).c_str()), 1;
    std::vector<RowRun> runs;
    for (const es::HelperClass& row : table.value().rows) {
        if (!es::is_checked(row) || (!only.empty() && !only.contains(row.cls))) continue;
        RowRun r;
        r.row = row;
        const std::map<std::string, Value> fixed = domain_values(row);
        for (const es::HelperPort& p : row.inputs) {
            const auto f = fixed.find(p.member);
            r.inputs.push_back({p.member, p.type, f == fixed.end() ? std::nullopt : std::optional<Value>(f->second)});
        }
        if (const auto m = members.find(row.cls); m != members.end()) r.members = m->second;
        std::sort(r.members.begin(), r.members.end(), [](const Member& a, const Member& b) { return a.offset < b.offset; });
        row_literal_constants(row, r.constants);
        runs.push_back(std::move(r));
    }
    for (const std::string& c : only) {
        if (std::none_of(runs.begin(), runs.end(), [&](const RowRun& r) { return r.row.cls == c; })) {
            return std::printf("FAIL helper.exec: %s is not a checked row\n", c.c_str()), 1;
        }
    }

    // Pass 1: the modules carrying each body, the structure verdict on each, and the harvested constants (memory only).
    const auto t0 = std::chrono::steady_clock::now();
    std::vector<std::string> unopened;
    for (const auto& [asset, path] : containers) {
        auto m = es::ScriptModule::open(read_bytes(path), hex16(asset));
        if (!m.has_value()) {
            unopened.push_back(hex16(asset) + " (" + first_message(m.diagnostics()) + ")");
            continue;
        }
        for (RowRun& r : runs) {
            if (!m.value().symbols().contains(r.row.cls + "::Execute")) continue;
            r.modules.push_back(path);
            const es::HelperStructure s = es::check_helper_structure(m.value(), r.row);
            r.constants.insert(s.constants.begin(), s.constants.end());
            if (s.verdict == es::HelperVerdictKind::Fail && !r.structure_failed) {
                r.structure_failed = true;
                r.structure_why = "'" + friendly_of(r.row) + "''s description differs from the game's helper at " + s.why + " on " + hex16(asset);
            } else if (s.verdict == es::HelperVerdictKind::NotRun && !r.structure_not_run) {
                r.structure_not_run = true;
                if (!r.structure_failed) {
                    r.structure_why = "the editor cannot read '" + friendly_of(r.row) + "''s game helper on " + hex16(asset) + ": " + s.why;
                }
            }
        }
    }
    if (!unopened.empty()) {
        std::printf("helper.exec: %zu game module(s) could not be opened, so no body in them is counted:", unopened.size());
        for (const std::string& u : unopened) std::printf(" %s", u.c_str());
        std::printf("\n");
    }
    for (RowRun& r : runs) {
        if (r.row.cls == g_plant_constant) {
            if (const std::string why = plant_constant_tail(r.members, r.row); !why.empty()) return std::printf("FAIL helper.exec: %s\n", why.c_str()), 1;
            es::harvest_code_constants(g_planted_tail_code, 0, r.constants);
        }
        r.vectors = make_vectors(r.inputs, make_corpus(r.constants));
        if (r.row.cls == g_plant_constant &&
            std::none_of(r.vectors.begin(), r.vectors.end(), [](const Vector& x) { return x[0] == raw(kPlantedConstant); })) {
            return std::printf("FAIL helper.harvest: the synthetic body's constant %08X reached no %s vector, so the harvest found nothing "
                               "and the body's planted difference would go unseen\n", kPlantedConstant, r.row.cls.c_str()), 1;
        }
        if (r.members.empty()) fail_exec(r, "the game's class has no members in MODULE_CLASS_PORTS.tsv");
    }
    const double pass1_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();

    // Ours: one graph for every row with an output, built and run once.
    const auto cat = es::NodeCatalog::load(catalog, exit_pins, es::ExpressionSweep::Required, es::HelperLedgerUse::ExecCheck);
    if (!cat.has_value()) return std::printf("FAIL helper.exec: catalogue: %s\n", first_message(cat.diagnostics()).c_str()), 1;
    const auto toolset = es::find_script_toolset();
    if (!toolset.ok()) return std::printf("FAIL helper.exec: %s\n", first_message(toolset.diagnostics()).c_str()), 1;
    std::vector<OursRow> ours;
    for (RowRun& r : runs) if (!r.row.outputs.empty() && !r.exec_failed) ours.push_back({&r});
    const auto build_and_run = [&](std::vector<OursRow>& rows) -> std::string {
        es::AuthoredGraph g;
        if (std::string why = build_ours_graph(cat.value(), rows, g); !why.empty()) return "codegen refuses: " + why;
        if (std::string why = bind_variable_hashes(g, cat.value(), rows); !why.empty()) return "codegen refuses: " + why;
        std::string why;
        const auto built = build_ours(toolset.value(), g, cat.value(), work, why);
        if (!built) return why;
        return run_ours(*built, rows);
    };
    if (!ours.empty()) {
        if (const std::string why = build_and_run(ours); !why.empty()) {
            // one row's refusal must not hide the others: each row alone, and the refused ones Fail
            for (OursRow& r : ours) {
                std::vector<OursRow> alone{{r.run}};
                r.run->ours.clear();
                if (const std::string own = build_and_run(alone); !own.empty()) fail_exec(*r.run, own);
            }
        }
    }

    // Pass 2: stock, on every module carrying each body.
    std::ofstream log;
    if (log_file) log.open(*log_file, std::ios::binary | std::ios::trunc);
    if (!skip_stock) {
        std::map<fs::path, std::vector<RowRun*>> by_module;
        for (RowRun& r : runs) for (const fs::path& p : r.modules) by_module[p].push_back(&r);
        const fs::path stock_dir = work / "stock";
        fs::create_directories(stock_dir, ec);
        bool skipped_module = false;
        for (const auto& [path, rows] : by_module) {
            const std::string stem = path.stem().string();
            if (!skip_module.empty() && _stricmp(stem.c_str(), skip_module.c_str()) == 0) {
                skipped_module = true;
                continue;
            }
            auto m = es::ScriptModule::open(read_bytes(path), stem);
            if (!m.has_value()) continue;
            const fs::path dll = stock_dir / (stem + ".dll");
            const auto image = m.value().dll();
            // Always rewritten: a reused work directory may hold a same-sized copy from before a game update.
            const bool copied = write_file(dll, std::string(reinterpret_cast<const char*>(image.data()), image.size()));
            const HMODULE h = copied ? LoadLibraryExW(dll.wstring().c_str(), nullptr, DONT_RESOLVE_DLL_REFERENCES) : nullptr;
            if (!h) {
                for (RowRun* r : rows) {
                    r->exec_not_run = true;
                    if (r->exec_why.empty()) r->exec_why = "the game's module " + stem + " does not map";
                }
                continue;
            }
            for (RowRun* r : rows) {
                if (r->exec_failed || r->exec_not_run || r->cannot_confirm) continue;
                // A fault outside the fenced struct (a smashed stack, a /GS failure) ends the process here, before any ledger is written.
                std::printf("helper.exec: running the game's %s::Execute from %s (if the run ends here, that body ended the process)\n",
                            r->row.cls.c_str(), stem.c_str());
                std::fflush(stdout);
                run_stock_module(*r, h, m.value(), stem, log);
            }
            FreeLibrary(h);
        }
        if (!skip_module.empty() && !skipped_module) {
            return std::printf("FAIL helper.exec: --helper-skip-module %s names no module carrying a checked body\n", skip_module.c_str()), 1;
        }
    }

    std::vector<es::HelperVerdict> verdicts;
    bool any_fail = false;
    for (RowRun& r : runs) {
        std::set<std::string> described;
        for (const es::HelperOutput& o : r.row.outputs) described.insert(o.member);
        if (skip_stock) {
            r.exec_not_run = true;
            if (r.exec_why.empty()) r.exec_why = "the game's helper was not run (--helper-exec-skip-stock)";
        }
        if (!r.cannot_confirm && !r.exec_failed && !r.exec_not_run && r.written && *r.written != described) {
            fail_exec(r, "'" + friendly_of(r.row) + "' describes its outputs as " + member_list(r.members, described) +
                             " but the game's helper writes " + member_list(r.members, *r.written));
        }
        if (r.modules.empty() && !r.exec_failed) {
            r.exec_not_run = true;
            r.exec_why = "no corpus module carries " + r.row.cls + "::Execute";
        }
        es::HelperVerdict v;
        v.cls = r.row.cls;
        v.kind = r.row.kind;
        v.key = r.row.key;
        v.modules_with_body = static_cast<u32>(r.modules.size());
        v.modules_run = r.modules_run;
        v.vectors = static_cast<u32>(r.vectors.size());
        v.exec = r.cannot_confirm ? es::HelperVerdictKind::CannotConfirm
                 : r.exec_failed  ? es::HelperVerdictKind::Fail
                 : r.exec_not_run ? es::HelperVerdictKind::NotRun
                                  : es::HelperVerdictKind::Pass;
        v.structure = r.structure_failed ? es::HelperVerdictKind::Fail
                      : r.structure_not_run || r.modules.empty() ? es::HelperVerdictKind::NotRun
                                                                 : es::HelperVerdictKind::Pass;
        if (r.written) v.writes.assign(r.written->begin(), r.written->end());
        std::sort(v.writes.begin(), v.writes.end(), [&](const std::string& a, const std::string& b) {
            const Member* ma = member_named(r.members, a);
            const Member* mb = member_named(r.members, b);
            return (ma ? ma->offset : 0) < (mb ? mb->offset : 0);
        });
        std::string why;
        if (v.exec != es::HelperVerdictKind::Pass) why = "exec: " + r.exec_why;
        if (v.structure != es::HelperVerdictKind::Pass) {
            why += (why.empty() ? "" : "; ") + std::string("structure: ") + (r.structure_why.empty() ? "no module carries the body" : r.structure_why);
        }
        v.why = why.empty() ? "-" : tab_free(why);
        std::string writes;
        for (const std::string& w : v.writes) writes += (writes.empty() ? "" : ",") + w;
        std::printf("HELPER %s %s key %s exec %c structure %c modules %u/%u vectors %u writes %s %s\n", v.cls.c_str(), kind_name(v.kind).c_str(),
                    hex16(v.key).c_str(), verdict_letter(v.exec), verdict_letter(v.structure), v.modules_run, v.modules_with_body, v.vectors,
                    writes.empty() ? "-" : writes.c_str(), v.why.c_str());
        std::printf("TIMING %s vectors %u ours_ms %.1f stock_ms_per_module %.2f\n", v.cls.c_str(), v.vectors, r.ours_ms,
                    r.modules_run ? r.stock_ms / r.modules_run : 0.0);
        if (v.exec == es::HelperVerdictKind::Fail || v.structure == es::HelperVerdictKind::Fail) {
            std::printf("FAIL helper.exec: %s Fail (exec %c structure %c)\n", v.cls.c_str(), verdict_letter(v.exec), verdict_letter(v.structure));
            any_fail = true;
        }
        if (v.modules_run == 0 && v.exec != es::HelperVerdictKind::CannotConfirm) {
            std::printf("FAIL helper.exec: modules_run 0 (%s)\n", v.cls.c_str());
            any_fail = true;
        }
        if (expect_modules && (v.modules_run != *expect_modules || v.modules_with_body != *expect_modules)) {
            std::printf("FAIL helper.exec: %s ran on %u of %u modules, expected %u of %u\n", v.cls.c_str(), v.modules_run, v.modules_with_body,
                        *expect_modules, *expect_modules);
            any_fail = true;
        }
        verdicts.push_back(std::move(v));
    }
    if (export_probe) {
        es::HelperLedger probe;
        probe.rows = verdicts;
        probe.sealed = true;
        for (const RowRun& r : runs) {
            const std::string refusal = es::helper_refusal(r.row, probe);
            if (refusal.empty()) std::printf("HELPER-EXPORT %s exports\n", r.row.cls.c_str());
            else std::printf("HELPER-EXPORT %s refused: %s\n", r.row.cls.c_str(), refusal.c_str());
            any_fail |= !refusal.empty();
        }
    }
    std::printf("TIMING pass1_ms %.0f\n", pass1_ms);
    std::sort(verdicts.begin(), verdicts.end(), [](const es::HelperVerdict& a, const es::HelperVerdict& b) {
        return std::tie(a.cls, a.kind) < std::tie(b.cls, b.kind);
    });
    std::vector<std::string> lines;
    for (const es::HelperVerdict& v : verdicts) lines.push_back(verdict_line(v));
    const std::string text = ledger_text(lines);
    if (ledger_dir) {
        fs::create_directories(*ledger_dir, ec);
        const fs::path out = *ledger_dir / "HELPER_LEDGER.tsv", part = *ledger_dir / "HELPER_LEDGER.tsv.part";
        if (!write_file(part, text)) return std::printf("FAIL helper.exec: cannot write the ledger\n"), 1;
        fs::rename(part, out, ec);
        if (ec) return std::printf("FAIL helper.exec: cannot put the ledger in place: %s\n", ec.message().c_str()), 1;
        std::printf("helper.ledger: %zu verdicts written to %s\n", lines.size(), (*ledger_dir / "HELPER_LEDGER.tsv").string().c_str());
    }
    if (compare_file) {
        fs::path against = *compare_file;
        if (!compare_flip.empty()) {
            against = work / "flipped" / "HELPER_LEDGER.tsv";
            if (const std::string why = flip_verdict(*compare_file, compare_flip, true, against); !why.empty()) {
                return std::printf("FAIL helper.ledger_regen: %s\n", why.c_str()), 1;
            }
        }
        if (!fs::exists(against)) return std::printf("FAIL helper.ledger_regen: no ledger at %s\n", against.string().c_str()), 1;
        const std::string checked_in = read_file(against);
        if (checked_in != text) {
            // the seal line differs whenever a verdict does, so name the first verdict difference too
            const auto past_seal = [](const std::string& t) { return t.starts_with("# seal ") ? t.substr(t.find('\n') + 1) : t; };
            const std::string ours_rest = past_seal(text), checked_rest = past_seal(checked_in);
            const std::string below = ours_rest == checked_rest ? "" : "; below the seal line, at " + first_difference(ours_rest, checked_rest);
            std::printf("FAIL helper.ledger_regen: the regenerated ledger differs from %s at %s%s\n", against.string().c_str(),
                        first_difference(text, checked_in).c_str(), below.c_str());
            return 1;
        }
        std::printf("helper.ledger_regen: the regenerated ledger equals %s byte for byte\n", against.string().c_str());
    }
    return any_fail ? 1 : 0;
}

// mod_load --helper-ledger-current <catalog-dir> <work-dir> [--helper-mutate-row C] [--flip-unsealed C]
int run_helper_ledger_current(int argc, char** argv) {
    if (argc < 4) {
        std::printf("usage: mod_load --helper-ledger-current <catalog-dir> <work-dir> [--helper-mutate-row C] [--flip-unsealed C]\n");
        return 64;
    }
    fs::path catalog = argv[2];
    const fs::path work = argv[3];
    std::string mutate_row, flip;
    for (int i = 4; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--helper-mutate-row" && i + 1 < argc) mutate_row = argv[++i];
        else if (a == "--flip-unsealed" && i + 1 < argc) flip = argv[++i];
        else return std::printf("FAIL helper.current: unknown argument %s\n", a.c_str()), 64;
    }
    if (!mutate_row.empty() || !flip.empty()) {
        std::string why;
        const auto scratch = scratch_catalog(catalog, work, why);
        if (!scratch) return std::printf("FAIL helper.current: %s\n", why.c_str()), 1;
        if (!mutate_row.empty()) why = edit_table(*scratch / "HELPER_CLASSES.tsv", mutate_row, RowEdit::MutateLastStep, {});
        if (why.empty() && !flip.empty()) why = flip_verdict(catalog / "HELPER_LEDGER.tsv", flip, false, *scratch / "HELPER_LEDGER.tsv");
        if (!why.empty()) return std::printf("FAIL helper.current: %s\n", why.c_str()), 1;
        catalog = *scratch;
    }
    const auto table = es::load_helper_table(catalog);
    if (!table.has_value()) return std::printf("FAIL helper.current: %s\n", first_message(table.diagnostics()).c_str()), 1;
    const auto ledger = es::load_helper_ledger(catalog);
    if (!ledger.has_value()) return std::printf("FAIL helper.current: %s\n", first_message(ledger.diagnostics()).c_str()), 1;
    bool ok = true;
    if (!ledger.value().sealed) {
        std::printf("FAIL helper.current: the ledger's seal does not match its lines (%s)\n", first_message(ledger.diagnostics()).c_str());
        ok = false;
    }
    std::size_t checked = 0;
    for (const es::HelperClass& row : table.value().rows) {
        if (!es::is_checked(row)) continue;
        ++checked;
        const std::string refusal = es::helper_refusal(row, ledger.value());
        const es::HelperVerdict* v = ledger.value().find(row.cls, row.kind, row.key);
        std::printf("HELPER-CURRENT %s %s key %s verdict %s refusal %s\n", row.cls.c_str(), kind_name(row.kind).c_str(), hex16(row.key).c_str(),
                    v ? "at-key" : "none", refusal.empty() ? "-" : refusal.c_str());
        if (!v && ledger.value().sealed) {
            std::printf("FAIL helper.current: %s has no verdict at its current key %s\n", row.cls.c_str(), hex16(row.key).c_str());
            ok = false;
        }
    }
    if (ok) std::printf("helper.current: every one of %zu checked rows has a verdict at its current key in the sealed ledger\n", checked);
    return ok ? 0 : 1;
}
